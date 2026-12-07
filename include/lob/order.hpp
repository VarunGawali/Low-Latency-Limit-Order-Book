#pragma once

#include <cstdint>

#include "lob/types.hpp"

namespace lob {

// Index of an Order in the book's order pool. 32-bit indices instead of
// 64-bit pointers halve the size of every link (4 billion orders is plenty).
using OrderIdx = std::uint32_t;
inline constexpr OrderIdx kNil = ~OrderIdx{0};

// A resting order: exactly 32 bytes, so two share a cache line and none
// straddles one.
//
// v2's Order was 64 bytes (pointer links, a back-pointer to its PriceLevel and
// an unused sequence number). Halving it halves the pool (64 -> 32 MB at 1M
// capacity), so more of the live book fits in cache and fewer pages are needed
// to map it. The level no longer needs a pointer: it is found from side + price
// with an O(1) array index into the price ladder.
//
// Orders at the same price form an intrusive doubly linked list (prev/next),
// so cancel is O(1) once the order is located, with no per-node allocation.
struct alignas(32) Order {
    OrderId  id    = 0;
    Price    price = 0;
    Quantity qty   = 0;     // remaining (open) quantity
    OrderIdx prev  = kNil;
    OrderIdx next  = kNil;
    Side     side  = Side::Buy;
};
static_assert(sizeof(Order) == 32, "Order must stay 32 bytes (two per cache line)");

// All resting orders at one price, in FIFO (time-priority) order: 16 bytes, so
// four levels share a cache line. The price is implied by the level's position
// in the ladder, so it isn't stored.
struct PriceLevel {
    Quantity      total_qty = 0;
    std::uint32_t count     = 0;
    OrderIdx      head      = kNil;  // oldest: next to be filled
    OrderIdx      tail      = kNil;  // newest

    bool empty() const noexcept { return head == kNil; }

    // `orders` is the pool's base pointer: links are indices into it.
    void push_back(Order* orders, OrderIdx i) noexcept {
        Order& o = orders[i];
        o.prev = tail;
        o.next = kNil;
        if (tail != kNil) orders[tail].next = i; else head = i;
        tail = i;
        total_qty += o.qty;
        ++count;
    }

    void remove(Order* orders, OrderIdx i) noexcept {
        Order& o = orders[i];
        if (o.prev != kNil) orders[o.prev].next = o.next; else head = o.next;
        if (o.next != kNil) orders[o.next].prev = o.prev; else tail = o.prev;
        total_qty -= o.qty;
        --count;
        o.prev = o.next = kNil;
    }
};
static_assert(sizeof(PriceLevel) == 16, "PriceLevel must stay 16 bytes (four per cache line)");

}  // namespace lob
