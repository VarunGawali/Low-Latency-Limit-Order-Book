#pragma once

#include <cstdint>

namespace lob {

// Prices are integer ticks, never floating point: exact comparison and hashing,
// no rounding drift. Convert to/from decimal only at the system edges.
using OrderId   = std::uint64_t;
using Price     = std::int64_t;
using Quantity  = std::uint32_t;
using SeqNum    = std::uint64_t;  // monotonically increasing arrival sequence (time priority)

enum class Side : std::uint8_t { Buy, Sell };

enum class OrderType : std::uint8_t {
    Limit,   // rests on the book if not fully filled
    Market,  // immediate-or-cancel against any price; remainder is dropped
};

constexpr Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }

}  // namespace lob
