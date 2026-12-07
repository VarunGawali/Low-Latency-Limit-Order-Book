#include "lob/net/gateway.hpp"

#include <algorithm>
#include <cstring>

#include "lob/timing.hpp"

namespace lob::net {

namespace {

constexpr std::size_t kReadBuffer = 64 * 1024;

std::uint8_t request_code(CommandType c) {
    switch (c) {
        case CommandType::New:    return static_cast<std::uint8_t>(MsgType::NewOrder);
        case CommandType::Cancel: return static_cast<std::uint8_t>(MsgType::Cancel);
        case CommandType::Modify: return static_cast<std::uint8_t>(MsgType::Modify);
    }
    return 0;
}

// Write as much of a session's pending output as the socket accepts.
// Returns false if the connection failed or the backlog exceeds `max_backlog`.
bool flush_out(socket_t sock, std::vector<char>& out, std::size_t& off, std::size_t max_backlog) {
    while (off < out.size()) {
        const long n = send_some(sock, out.data() + off, out.size() - off);
        if (n == -2) break;  // socket buffer full; POLLWRNORM will tell us when to retry
        if (n < 0) return false;
        off += static_cast<std::size_t>(n);
    }
    if (off == out.size()) {
        out.clear();  // keeps capacity: no reallocation on the next burst
        off = 0;
        return true;
    }
    return out.size() - off <= max_backlog;  // slow consumer: drop it
}

}  // namespace

TcpGateway::TcpGateway(ToEngine& to_engine, FromEngine& from_engine, const GatewayConfig& cfg)
    : to_engine_(to_engine), from_engine_(from_engine), cfg_(cfg) {}

TcpGateway::~TcpGateway() {
    for (auto& s : sessions_) {
        if (s->open) close_socket(s->sock);
    }
    for (auto& m : md_sessions_) {
        if (m->open) close_socket(m->sock);
    }
    close_socket(listener_);
    close_socket(md_listener_);
}

bool TcpGateway::listen() {
    listener_ = listen_tcp(cfg_.host, cfg_.port);
    if (listener_ == kInvalidSocket) return false;
    port_ = local_port(listener_);
    if (cfg_.market_data) {
        md_listener_ = listen_tcp(cfg_.host, cfg_.md_port);
        if (md_listener_ == kInvalidSocket) return false;
        md_port_ = local_port(md_listener_);
    }
    return true;
}

void TcpGateway::run(const std::atomic<bool>& stop) {
    std::vector<pollfd_t> fds;
    std::vector<std::uint32_t> owner;     // order-entry session index per fds entry
    std::vector<std::uint32_t> md_owner;  // market-data session index per fds entry
    const auto add_fd = [&fds](socket_t s, bool want_write) {
        pollfd_t p{};
        p.fd = s;
        p.events = POLLRDNORM;
        if (want_write) p.events |= POLLWRNORM;
        fds.push_back(p);
    };

    while (!stop.load(std::memory_order_acquire)) {
        // Layout: [listener, md_listener?, order sessions..., md sessions...]
        fds.clear();
        owner.clear();
        md_owner.clear();
        add_fd(listener_, false);
        const bool md = md_listener_ != kInvalidSocket;
        if (md) add_fd(md_listener_, false);
        const std::size_t first_session = fds.size();
        for (std::uint32_t i = 0; i < sessions_.size(); ++i) {
            const Session& s = *sessions_[i];
            if (!s.open) continue;
            add_fd(s.sock, s.out_off < s.out.size());
            owner.push_back(i);
        }
        const std::size_t first_md = fds.size();
        for (std::uint32_t i = 0; i < md_sessions_.size(); ++i) {
            const MdSession& m = *md_sessions_[i];
            if (!m.open) continue;
            add_fd(m.sock, m.out_off < m.out.size());
            md_owner.push_back(i);
        }

        // Block briefly only when nothing is in flight. While the engine owes
        // us reports we busy-poll so they go out immediately.
        const bool busy = in_flight_ > 0 || cfg_.idle_poll_ms == 0;
        const int ready = poll_sockets(fds.data(), fds.size(), busy ? 0 : cfg_.idle_poll_ms);

        if (ready > 0) {
            if (fds[0].revents & POLLRDNORM) accept_new();
            if (md && (fds[1].revents & POLLRDNORM)) accept_md();
            for (std::size_t k = 0; k < owner.size(); ++k) {
                const std::uint32_t idx = owner[k];
                if (!sessions_[idx]->open) continue;
                if (fds[first_session + k].revents & (POLLRDNORM | POLLHUP | POLLERR)) {
                    if (!read_session(idx)) close_session(idx);
                }
            }
            for (std::size_t k = 0; k < md_owner.size(); ++k) {
                const std::uint32_t idx = md_owner[k];
                if (!md_sessions_[idx]->open) continue;
                if (fds[first_md + k].revents & (POLLRDNORM | POLLHUP | POLLERR)) {
                    // Subscribers never send anything: readable means closed (or junk).
                    char scratch[256];
                    const long n = recv_some(md_sessions_[idx]->sock, scratch, sizeof scratch);
                    if (n != -2) close_md(idx);
                }
            }
        }

        drain_events();
        for (std::uint32_t i = 0; i < sessions_.size(); ++i) {
            Session& s = *sessions_[i];
            if (s.open && s.out_off < s.out.size() && !flush(i)) close_session(i);
        }
        for (std::uint32_t i = 0; i < md_sessions_.size(); ++i) {
            MdSession& m = *md_sessions_[i];
            if (m.open && m.out_off < m.out.size() && !flush_out(m.sock, m.out, m.out_off, cfg_.max_out_buffer)) {
                close_md(i);  // slow subscriber: it must reconnect and take a fresh snapshot
            }
        }
    }
}

void TcpGateway::accept_new() {
    for (;;) {
        const socket_t sock = ::accept(listener_, nullptr, nullptr);
        if (sock == kInvalidSocket) return;  // would block: no more pending connections
        set_nonblocking(sock);
        set_nodelay(sock);
        auto s = std::make_unique<Session>();
        s->sock = sock;
        s->open = true;
        s->in.resize(kReadBuffer);
        sessions_.push_back(std::move(s));
        ++stats_.sessions_accepted;
    }
}

bool TcpGateway::read_session(std::uint32_t idx) {
    Session& s = *sessions_[idx];
    for (;;) {
        const long n = recv_some(s.sock, s.in.data() + s.in_len, s.in.size() - s.in_len);
        if (n == -2) return true;  // drained the socket
        if (n <= 0) return false;  // peer closed or error
        s.in_len += static_cast<std::size_t>(n);

        // TCP is a byte stream: a read can hold several messages, or end in
        // the middle of one. Consume whole frames and keep the remainder.
        std::size_t off = 0;
        for (;;) {
            const Frame f = peek_frame(s.in.data() + off, s.in_len - off);
            if (f.status == FrameStatus::Incomplete) break;
            if (f.status == FrameStatus::Invalid || !handle_message(idx, f.type, s.in.data() + off)) {
                ++stats_.protocol_errors;
                return false;
            }
            ++stats_.messages_in;
            off += f.length;
        }
        if (off > 0) {
            std::memmove(s.in.data(), s.in.data() + off, s.in_len - off);
            s.in_len -= off;
        }
    }
}

bool TcpGateway::handle_message(std::uint32_t idx, MsgType type, const char* msg) {
    Session& s = *sessions_[idx];
    switch (type) {
        case MsgType::NewOrder: {
            const auto m = read_as<NewOrderMsg>(msg);
            if (m.side > 1 || m.order_type > 1) return false;
            const std::uint64_t cl = m.client_order_id;
            if (s.by_client.count(cl) != 0) {
                local_reject(idx, cl, type, RejectReason::DuplicateId, m.user_ref);
                return true;
            }
            const OrderId oid = next_order_id_++;
            const Side side = m.side == 0 ? Side::Buy : Side::Sell;
            s.by_client.emplace(cl, oid);
            live_.emplace(oid, LiveOrder{idx, cl, side, m.qty, 1, false});

            Command c;
            c.type     = CommandType::New;
            c.side     = side;
            c.otype    = m.order_type == 0 ? OrderType::Limit : OrderType::Market;
            c.qty      = m.qty;
            c.id       = oid;
            c.price    = m.price;
            c.user_ref = m.user_ref;
            push_command(c);
            return true;
        }
        case MsgType::Cancel:
        case MsgType::Modify: {
            std::uint64_t cl, ref;
            Command c;
            if (type == MsgType::Cancel) {
                const auto m = read_as<CancelMsg>(msg);
                cl = m.client_order_id;
                ref = m.user_ref;
                c.type = CommandType::Cancel;
            } else {
                const auto m = read_as<ModifyMsg>(msg);
                cl = m.client_order_id;
                ref = m.user_ref;
                c.type = CommandType::Modify;
                c.price = m.price;
                c.qty = m.qty;
            }
            const auto it = s.by_client.find(cl);
            if (it == s.by_client.end()) {
                local_reject(idx, cl, type, RejectReason::UnknownOrder, ref);
                return true;
            }
            LiveOrder& lo = live_.at(it->second);
            ++lo.pending;
            c.id = it->second;
            c.side = lo.side;
            c.user_ref = ref;
            push_command(c);
            return true;
        }
        default:
            return false;  // server-to-client message types are not valid input
    }
}

void TcpGateway::push_command(const Command& c_in) {
    Command c = c_in;
    c.t_client = timing::rdtsc();
    // If the engine is backed up it may itself be waiting on a full outbound
    // ring. Draining events while we wait breaks that cycle (no deadlock).
    while (!to_engine_.try_push(c)) drain_events();
    ++in_flight_;
    ++stats_.commands_sent;
}

std::size_t TcpGateway::drain_events() {
    Event e;
    std::size_t n = 0;
    while (from_engine_.try_pop(e)) {
        on_event(e);
        ++n;
    }
    return n;
}

void TcpGateway::on_event(const Event& e) {
    if (e.type == EventType::Level) {
        md_on_level(e);
        return;
    }
    if (e.type == EventType::Trade) {
        md_on_trade(e);
        send_fill(e.id, e, 'R');        // taker removed liquidity
        send_fill(e.maker_id, e, 'A');  // maker added it
        const auto it = live_.find(e.maker_id);
        if (it != live_.end()) {
            LiveOrder& m = it->second;
            m.remaining -= std::min(m.remaining, e.qty);
            if (m.remaining == 0) {
                m.done = true;
                maybe_forget(e.maker_id);
            }
        }
        return;
    }

    --in_flight_;
    const auto it = live_.find(e.id);
    if (it == live_.end()) return;
    LiveOrder& lo = it->second;
    if (lo.pending > 0) --lo.pending;

    switch (e.status) {
        case Status::Accepted:
        case Status::PartiallyFilled:
        case Status::Modified:
            lo.remaining = e.remaining;
            if (lo.remaining == 0) lo.done = true;  // e.g. partially filled market order
            break;
        case Status::Filled:
        case Status::Cancelled:
            lo.remaining = 0;
            lo.done = true;
            break;
        case Status::Rejected:
            // A rejected new order never existed. A rejected cancel/modify
            // leaves the order as it was.
            if (e.cmd == CommandType::New) lo.done = true;
            break;
    }

    if (sessions_[lo.session]->open) {
        auto r = make<ExecReportMsg>(MsgType::ExecReport);
        r.client_order_id = lo.client_order_id;
        r.request   = request_code(e.cmd);
        r.status    = static_cast<std::uint8_t>(e.status);
        r.reason    = static_cast<std::uint8_t>(e.reason);
        r.filled    = e.qty;
        r.remaining = e.remaining;
        r.user_ref  = e.user_ref;
        enqueue(lo.session, &r, sizeof r);
        ++stats_.exec_reports_out;
    }
    maybe_forget(e.id);
}

void TcpGateway::send_fill(OrderId oid, const Event& t, char liquidity) {
    const auto it = live_.find(oid);
    if (it == live_.end() || !sessions_[it->second.session]->open) return;
    auto f = make<FillMsg>(MsgType::Fill);
    f.client_order_id = it->second.client_order_id;
    f.side      = it->second.side == Side::Buy ? 0 : 1;
    f.liquidity = static_cast<std::uint8_t>(liquidity);
    f.qty       = t.qty;
    f.price     = t.price;
    f.match_id  = t.seq;
    enqueue(it->second.session, &f, sizeof f);
    ++stats_.fills_out;
}

void TcpGateway::maybe_forget(OrderId oid) {
    const auto it = live_.find(oid);
    if (it == live_.end() || !it->second.done || it->second.pending != 0) return;
    Session& s = *sessions_[it->second.session];
    const auto bc = s.by_client.find(it->second.client_order_id);
    if (bc != s.by_client.end() && bc->second == oid) s.by_client.erase(bc);  // client id may be reused now
    live_.erase(it);
}

void TcpGateway::local_reject(std::uint32_t idx, std::uint64_t cl, MsgType request, RejectReason reason,
                              std::uint64_t ref) {
    auto r = make<ExecReportMsg>(MsgType::ExecReport);
    r.client_order_id = cl;
    r.request  = static_cast<std::uint8_t>(request);
    r.status   = static_cast<std::uint8_t>(Status::Rejected);
    r.reason   = static_cast<std::uint8_t>(reason);
    r.user_ref = ref;
    enqueue(idx, &r, sizeof r);
    ++stats_.local_rejects;
    ++stats_.exec_reports_out;
}

void TcpGateway::close_session(std::uint32_t idx) {
    Session& s = *sessions_[idx];
    if (!s.open) return;
    s.open = false;
    close_socket(s.sock);
    s.sock = kInvalidSocket;
    s.in.clear();
    s.in.shrink_to_fit();
    s.out.clear();
    s.out.shrink_to_fit();
    s.out_off = 0;

    // Cancel-on-disconnect. Collect first: pushing commands can drain events,
    // which may erase entries from by_client while we iterate.
    std::vector<OrderId> to_cancel;
    for (const auto& [cl, oid] : s.by_client) {
        const auto it = live_.find(oid);
        if (it != live_.end() && !it->second.done) to_cancel.push_back(oid);
    }
    for (const OrderId oid : to_cancel) {
        const auto it = live_.find(oid);
        if (it == live_.end() || it->second.done) continue;
        ++it->second.pending;
        Command c;
        c.type = CommandType::Cancel;
        c.id = oid;
        c.side = it->second.side;
        push_command(c);
        ++stats_.cancel_on_disconnect;
    }
}

void TcpGateway::enqueue(std::uint32_t idx, const void* msg, std::size_t len) {
    Session& s = *sessions_[idx];
    const char* p = static_cast<const char*>(msg);
    s.out.insert(s.out.end(), p, p + len);
}

bool TcpGateway::flush(std::uint32_t idx) {
    Session& s = *sessions_[idx];
    return flush_out(s.sock, s.out, s.out_off, cfg_.max_out_buffer);
}

// ---------------------------------------------------------------------------
// Market data
// ---------------------------------------------------------------------------

void TcpGateway::accept_md() {
    for (;;) {
        const socket_t sock = ::accept(md_listener_, nullptr, nullptr);
        if (sock == kInvalidSocket) return;
        set_nonblocking(sock);
        set_nodelay(sock);
        auto m = std::make_unique<MdSession>();
        m->sock = sock;
        m->open = true;

        // Snapshot of the current book, tagged with the seq it reflects.
        // The live stream continues at md_seq_ + 1, so there is no gap or overlap.
        auto snap = make<MdSnapshotMsg>(MsgType::MdSnapshot);
        snap.seq = md_seq_;
        snap.levels = static_cast<std::uint32_t>(md_bids_.size() + md_asks_.size());
        const auto put = [&m](const void* p, std::size_t len) {
            const char* b = static_cast<const char*>(p);
            m->out.insert(m->out.end(), b, b + len);
        };
        put(&snap, sizeof snap);
        const auto put_levels = [&](const auto& levels, std::uint8_t side) {
            for (const auto& [price, st] : levels) {
                auto l = make<MdLevelMsg>(MsgType::MdLevel);
                l.seq = md_seq_;
                l.price = price;
                l.qty = st.qty;
                l.orders = st.orders;
                l.side = side;
                put(&l, sizeof l);
            }
        };
        put_levels(md_bids_, 0);
        put_levels(md_asks_, 1);

        md_sessions_.push_back(std::move(m));
        ++stats_.md_subscribers;
    }
}

void TcpGateway::md_on_level(const Event& e) {
    // Keep the gateway's copy of the book current (used for snapshots).
    const auto apply = [&](auto& levels) {
        if (e.qty == 0) levels.erase(e.price);
        else levels[e.price] = LevelState{e.qty, e.remaining};
    };
    if (e.side == Side::Buy) apply(md_bids_); else apply(md_asks_);

    auto l = make<MdLevelMsg>(MsgType::MdLevel);
    l.seq    = ++md_seq_;
    l.price  = e.price;
    l.qty    = e.qty;
    l.orders = e.remaining;
    l.side   = e.side == Side::Buy ? 0 : 1;
    md_broadcast(&l, sizeof l);
}

void TcpGateway::md_on_trade(const Event& e) {
    if (md_listener_ == kInvalidSocket) return;
    auto t = make<MdTradeMsg>(MsgType::MdTrade);
    t.seq       = ++md_seq_;
    t.price     = e.price;
    t.qty       = e.qty;
    t.aggressor = e.side == Side::Buy ? 0 : 1;
    t.match_id  = e.seq;
    md_broadcast(&t, sizeof t);
}

void TcpGateway::md_broadcast(const void* msg, std::size_t len) {
    const char* b = static_cast<const char*>(msg);
    for (auto& m : md_sessions_) {
        if (!m->open) continue;
        m->out.insert(m->out.end(), b, b + len);
        ++stats_.md_messages_out;
    }
}

void TcpGateway::close_md(std::size_t idx) {
    MdSession& m = *md_sessions_[idx];
    if (!m.open) return;
    m.open = false;
    close_socket(m.sock);
    m.sock = kInvalidSocket;
    m.out.clear();
    m.out.shrink_to_fit();
    m.out_off = 0;
}

}  // namespace lob::net
