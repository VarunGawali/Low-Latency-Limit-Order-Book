#pragma once

#include "lob/types.hpp"

namespace lob {

struct Trade {
    OrderId  maker_id;    // resting order
    OrderId  taker_id;    // incoming (aggressing) order
    Price    price;       // always the maker's price
    Quantity qty;
    Side     taker_side;
};

enum class Status : std::uint8_t {
    Accepted,         // rested on the book with no fills
    PartiallyFilled,  // some fills; limit remainder rests, market remainder is dropped
    Filled,           // completely filled
    Cancelled,
    Modified,         // reduced in place, time priority kept
    Rejected,
};

enum class RejectReason : std::uint8_t {
    None,
    InvalidId,        // OrderId 0 is reserved
    DuplicateId,
    InvalidQuantity,
    InvalidPrice,
    UnknownOrder,
    NoLiquidity,  // market order found nothing to trade against
    BookFull,     // order capacity reached
};

struct ExecResult {
    Status       status    = Status::Rejected;
    RejectReason reason    = RejectReason::None;
    Quantity     filled    = 0;
    Quantity     remaining = 0;  // open qty left on the book (or that was cancelled)
};

// One aggregated price level, used for snapshots / market-data streaming.
struct LevelView {
    Price         price;
    Quantity      qty;
    std::uint32_t orders;
};

}  // namespace lob
