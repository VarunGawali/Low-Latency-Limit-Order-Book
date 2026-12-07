#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "lob/messages.hpp"
#include "lob/net/protocol.hpp"
#include "lob/net/socket.hpp"
#include "lob/spsc_ring.hpp"

namespace lob::net {

struct GatewayConfig {
    const char*   host         = "127.0.0.1";
    std::uint16_t port         = 9000;     // 0 = let the OS pick (tests)
    int           idle_poll_ms = 1;        // poll timeout when no work is in flight; 0 = always busy-poll
    std::size_t   max_out_buffer = 4u << 20;  // disconnect clients that stop reading (slow consumer)

    // Market-data feed. Needs an engine constructed with publish_levels = true.
    bool          market_data = false;
    std::uint16_t md_port     = 9001;      // 0 = let the OS pick (tests)
};

struct GatewayStats {
    std::uint64_t sessions_accepted = 0;
    std::uint64_t messages_in       = 0;
    std::uint64_t commands_sent     = 0;
    std::uint64_t exec_reports_out  = 0;
    std::uint64_t fills_out         = 0;
    std::uint64_t local_rejects     = 0;  // answered by the gateway without reaching the engine
    std::uint64_t protocol_errors   = 0;  // sessions dropped for malformed input
    std::uint64_t cancel_on_disconnect = 0;
    std::uint64_t md_subscribers    = 0;
    std::uint64_t md_messages_out   = 0;  // per subscriber, so N subscribers count N times
};

// TCP order-entry gateway. One thread runs a non-blocking poll loop that:
//   1. accepts sessions and reads their messages (protocol.hpp)
//   2. translates them into engine Commands and pushes them onto the inbound ring
//   3. pops engine Events from the outbound ring and routes ExecReports and
//      Fills back to the owning sessions (both maker and taker get a Fill)
//
// Order identity: clients use their own client_order_id, unique per session.
// The gateway assigns engine-wide OrderIds and keeps the mapping. Requests
// that can be answered locally (duplicate id, cancel/modify of an unknown id)
// never reach the engine.
//
// Cancel-on-disconnect: when a session closes, its resting orders are
// cancelled, as on most exchanges, so a crashed client doesn't leave stale
// quotes in the book.
//
// The gateway thread is the single producer of the inbound ring and the single
// consumer of the outbound ring, which keeps both rings SPSC.
//
// Market data (optional): the gateway keeps its own copy of the book's levels,
// built from the engine's Level events. A new feed subscriber first gets a
// snapshot of that copy, then the live stream of Level/Trade messages.
class TcpGateway {
public:
    using ToEngine   = SpscRing<Command, std::size_t{1} << 16>;
    using FromEngine = SpscRing<Event, std::size_t{1} << 17>;

    TcpGateway(ToEngine& to_engine, FromEngine& from_engine, const GatewayConfig& cfg = {});
    ~TcpGateway();
    TcpGateway(const TcpGateway&) = delete;
    TcpGateway& operator=(const TcpGateway&) = delete;

    bool listen();                      // bind + listen (both ports); false on failure
    std::uint16_t port() const noexcept { return port_; }
    std::uint16_t md_port() const noexcept { return md_port_; }
    void run(const std::atomic<bool>& stop);
    const GatewayStats& stats() const noexcept { return stats_; }

private:
    struct Session {
        socket_t sock = kInvalidSocket;
        bool open = false;
        std::vector<char> in;
        std::size_t in_len = 0;
        std::vector<char> out;
        std::size_t out_off = 0;
        std::unordered_map<std::uint64_t, OrderId> by_client;  // client_order_id -> engine OrderId
    };

    // Gateway-side view of an order. Kept until the order is finished AND no
    // request for it is still in flight, so every ExecReport can be routed.
    struct LiveOrder {
        std::uint32_t session;
        std::uint64_t client_order_id;
        Side          side;
        Quantity      remaining = 0;
        std::uint32_t pending = 0;  // requests sent to the engine, not yet answered
        bool          done = false;
    };

    void accept_new();
    bool read_session(std::uint32_t idx);       // false = close it
    bool handle_message(std::uint32_t idx, MsgType type, const char* msg);
    void close_session(std::uint32_t idx);
    void push_command(const Command& c);
    std::size_t drain_events();
    void on_event(const Event& e);
    void send_fill(OrderId oid, const Event& trade, char liquidity);
    void maybe_forget(OrderId oid);
    void local_reject(std::uint32_t idx, std::uint64_t cl, MsgType request, RejectReason r, std::uint64_t ref);
    void enqueue(std::uint32_t idx, const void* msg, std::size_t len);
    bool flush(std::uint32_t idx);              // false = close it

    // ---- market data ----
    struct MdSession {
        socket_t sock = kInvalidSocket;
        bool open = false;
        std::vector<char> out;
        std::size_t out_off = 0;
    };
    struct LevelState {
        Quantity qty;
        std::uint32_t orders;
    };
    void accept_md();
    void md_on_level(const Event& e);
    void md_on_trade(const Event& e);
    void md_broadcast(const void* msg, std::size_t len);
    void close_md(std::size_t idx);

    ToEngine& to_engine_;
    FromEngine& from_engine_;
    GatewayConfig cfg_;
    socket_t listener_ = kInvalidSocket;
    std::uint16_t port_ = 0;

    socket_t md_listener_ = kInvalidSocket;
    std::uint16_t md_port_ = 0;
    std::vector<std::unique_ptr<MdSession>> md_sessions_;
    std::map<Price, LevelState, std::greater<Price>> md_bids_;  // best (highest) first
    std::map<Price, LevelState> md_asks_;                       // best (lowest) first
    std::uint64_t md_seq_ = 0;

    std::vector<std::unique_ptr<Session>> sessions_;
    std::unordered_map<OrderId, LiveOrder> live_;
    OrderId next_order_id_ = 1;
    std::uint64_t in_flight_ = 0;  // commands pushed minus Exec reports received
    GatewayStats stats_;
};

}  // namespace lob::net
