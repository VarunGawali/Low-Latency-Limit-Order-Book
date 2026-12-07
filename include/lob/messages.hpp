#pragma once

#include <cstdint>
#include <type_traits>

#include "lob/events.hpp"
#include "lob/types.hpp"

namespace lob {

// Wire-level messages passed between pipeline threads through SpscRings.
// Both are fixed-size and trivially copyable: no pointers, no strings, so a
// ring slot copy is a plain memcpy and the same structs could be sent over a
// socket unchanged.

enum class CommandType : std::uint8_t { New, Cancel, Modify };

// Gateway -> matching engine.
struct Command {
    CommandType   type   = CommandType::New;
    Side          side   = Side::Buy;
    OrderType     otype  = OrderType::Limit;
    Quantity      qty    = 0;     // New: size; Modify: new size
    OrderId       id     = 0;
    Price         price  = 0;     // New: limit price; Modify: new price
    std::uint64_t t_client = 0;   // TSC when the gateway sent it (latency tracing)
    std::uint64_t user_ref = 0;   // opaque client tag, echoed on the Exec report
};

enum class EventType : std::uint8_t {
    Trade,  // one per fill, emitted before the Exec report of the same command
    Exec,   // exactly one per command: final status of that command
    Level,  // market data: a price level's new aggregate state (only if enabled)
};

// Matching engine -> publisher.
//
// Level events reuse fields: side + price identify the level, qty is its new
// total quantity and remaining its order count (both 0 = level removed).
struct Event {
    EventType     type      = EventType::Exec;
    Status        status    = Status::Rejected;   // Exec only
    RejectReason  reason    = RejectReason::None; // Exec only
    Side          side      = Side::Buy;          // taker side for trades
    CommandType   cmd       = CommandType::New;   // Exec only: which command this answers
    Quantity      qty       = 0;                  // Trade: fill size; Exec: total filled
    Quantity      remaining = 0;                  // Exec: open qty after the command
    OrderId       id        = 0;                  // Exec: the command's order; Trade: taker
    OrderId       maker_id  = 0;                  // Trade only
    Price         price     = 0;                  // Trade only
    std::uint64_t seq       = 0;                  // engine-wide event sequence number
    std::uint64_t user_ref  = 0;                  // Exec only: echoed from the Command

    // Latency tracing (TSC ticks), copied onto the Exec report.
    std::uint64_t t_client     = 0;
    std::uint64_t t_engine_in  = 0;  // engine popped the command
    std::uint64_t t_engine_out = 0;  // engine finished matching it
};

static_assert(std::is_trivially_copyable_v<Command>);
static_assert(std::is_trivially_copyable_v<Event>);

}  // namespace lob
