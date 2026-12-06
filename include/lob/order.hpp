#pragma once

#include "lob/types.hpp"

namespace lob {

struct PriceLevel;

// A resting order. Orders at the same price form an intrusive doubly linked
// list (prev/next), so cancel-by-id is O(1) once the order is located, with no
// extra allocation per list node.
struct Order {
    OrderId     id    = 0;
    Side        side  = Side::Buy;
    Price       price = 0;
    Quantity    qty   = 0;      // remaining (open) quantity
    SeqNum      seq   = 0;      // arrival order, for audit/debugging
    Order*      prev  = nullptr;
    Order*      next  = nullptr;
    PriceLevel* level = nullptr;
};

// All resting orders at one price, in FIFO (time-priority) order.
struct PriceLevel {
    Price         price     = 0;
    Quantity      total_qty = 0;
    std::uint32_t count     = 0;
    Order*        head      = nullptr;  // oldest: next to be filled
    Order*        tail      = nullptr;  // newest

    bool empty() const noexcept { return head == nullptr; }

    void push_back(Order* o) noexcept {
        o->prev  = tail;
        o->next  = nullptr;
        o->level = this;
        if (tail) tail->next = o; else head = o;
        tail = o;
        total_qty += o->qty;
        ++count;
    }

    void remove(Order* o) noexcept {
        if (o->prev) o->prev->next = o->next; else head = o->next;
        if (o->next) o->next->prev = o->prev; else tail = o->prev;
        total_qty -= o->qty;
        --count;
        o->prev = o->next = nullptr;
        o->level = nullptr;
    }
};

}  // namespace lob
