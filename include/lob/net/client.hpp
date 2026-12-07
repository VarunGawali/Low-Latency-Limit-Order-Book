#pragma once

#include <cstdint>
#include <cstring>

#include "lob/net/protocol.hpp"
#include "lob/net/socket.hpp"
#include "lob/types.hpp"

namespace lob::net {

// Splits a TCP byte stream into protocol frames. Shared by both clients.
class FramedSocket {
public:
    FramedSocket() = default;
    ~FramedSocket() { close(); }
    FramedSocket(const FramedSocket&) = delete;
    FramedSocket& operator=(const FramedSocket&) = delete;

    bool connect(const char* host, std::uint16_t port) {
        sock_ = connect_tcp(host, port);
        return sock_ != kInvalidSocket;
    }
    void close() {
        close_socket(sock_);
        sock_ = kInvalidSocket;
    }
    bool connected() const noexcept { return sock_ != kInvalidSocket; }

    // Busy-poll mode: the socket becomes non-blocking and reads spin on recv
    // instead of sleeping in the kernel. That avoids the OS wake-up latency on
    // every message, at the cost of a fully busy core.
    bool set_busy_poll() { return set_nonblocking(sock_); }

    bool send_raw(const void* data, std::size_t len) {
        const char* p = static_cast<const char*>(data);
        while (len > 0) {
            const long n = send_some(sock_, p, len);
            if (n == -2) continue;  // busy-poll mode: kernel buffer full, retry
            if (n <= 0) return false;
            p += n;
            len -= static_cast<std::size_t>(n);
        }
        return true;
    }

    // Next complete frame: on success `data` points at `f.length` bytes, valid
    // until the next call. timeout_ms < 0 blocks indefinitely. Returns false
    // on timeout, disconnect, or a malformed stream.
    bool next_frame(Frame& f, const char*& data, int timeout_ms) {
        for (;;) {
            f = peek_frame(buf_ + off_, len_ - off_);
            if (f.status == FrameStatus::Invalid) return false;
            if (f.status == FrameStatus::Ready) {
                data = buf_ + off_;
                off_ += f.length;
                return true;
            }
            if (off_ > 0) {  // compact, then wait for more bytes
                std::memmove(buf_, buf_ + off_, len_ - off_);
                len_ -= off_;
                off_ = 0;
            }
            if (timeout_ms >= 0) {
                pollfd_t p{};
                p.fd = sock_;
                p.events = POLLRDNORM;
                if (poll_sockets(&p, 1, timeout_ms) <= 0) return false;
            }
            const long n = recv_some(sock_, buf_ + len_, sizeof(buf_) - len_);
            if (n == -2) continue;  // busy-poll mode: nothing yet, spin
            if (n <= 0) return false;
            len_ += static_cast<std::size_t>(n);
        }
    }

private:
    socket_t sock_ = kInvalidSocket;
    char buf_[16 * 1024];
    std::size_t off_ = 0;
    std::size_t len_ = 0;
};

// One message from the order-entry server: check `type`, then read `exec` or `fill`.
struct ServerMessage {
    MsgType       type = MsgType::ExecReport;
    ExecReportMsg exec{};
    FillMsg       fill{};
};

// Simple blocking order-entry client (TCP_NODELAY on). Sending and receiving
// may happen on two different threads (one sender, one reader).
class OrderClient : public FramedSocket {
public:
    bool send_new(std::uint64_t cl, Side side, OrderType type, Price price, Quantity qty, std::uint64_t ref = 0) {
        auto m = make<NewOrderMsg>(MsgType::NewOrder);
        m.client_order_id = cl;
        m.side       = side == Side::Buy ? 0 : 1;
        m.order_type = type == OrderType::Limit ? 0 : 1;
        m.qty        = qty;
        m.price      = price;
        m.user_ref   = ref;
        return send_raw(&m, sizeof m);
    }

    bool send_cancel(std::uint64_t cl, std::uint64_t ref = 0) {
        auto m = make<CancelMsg>(MsgType::Cancel);
        m.client_order_id = cl;
        m.user_ref = ref;
        return send_raw(&m, sizeof m);
    }

    bool send_modify(std::uint64_t cl, Price price, Quantity qty, std::uint64_t ref = 0) {
        auto m = make<ModifyMsg>(MsgType::Modify);
        m.client_order_id = cl;
        m.price    = price;
        m.qty      = qty;
        m.user_ref = ref;
        return send_raw(&m, sizeof m);
    }

    bool read(ServerMessage& out, int timeout_ms = -1) {
        Frame f;
        const char* p;
        if (!next_frame(f, p, timeout_ms)) return false;
        out.type = f.type;
        if (f.type == MsgType::ExecReport) out.exec = read_as<ExecReportMsg>(p);
        else if (f.type == MsgType::Fill) out.fill = read_as<FillMsg>(p);
        else return false;
        return true;
    }
};

// One message from the market-data feed.
struct MdMessage {
    MsgType       type = MsgType::MdLevel;
    MdSnapshotMsg snapshot{};
    MdLevelMsg    level{};
    MdTradeMsg    trade{};
};

// Market-data feed subscriber: the first message is a Snapshot followed by its
// Level messages, then the live stream.
class MarketDataClient : public FramedSocket {
public:
    bool read(MdMessage& out, int timeout_ms = -1) {
        Frame f;
        const char* p;
        if (!next_frame(f, p, timeout_ms)) return false;
        out.type = f.type;
        switch (f.type) {
            case MsgType::MdSnapshot: out.snapshot = read_as<MdSnapshotMsg>(p); return true;
            case MsgType::MdLevel:    out.level = read_as<MdLevelMsg>(p); return true;
            case MsgType::MdTrade:    out.trade = read_as<MdTradeMsg>(p); return true;
            default:                  return false;
        }
    }
};

}  // namespace lob::net
