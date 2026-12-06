#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "lob/types.hpp"

namespace lob {

struct Order;

// Fixed-capacity hash map OrderId -> Order*, using open addressing with
// linear probing.
//
// Why not std::unordered_map? It allocates a heap node on every insert, chases
// a pointer on every lookup, and occasionally rehashes the whole table (a
// multi-millisecond stall with ~10^5 entries). This map:
//   - allocates once; the table size is a power of two >= 2x max entries, so
//     the load factor stays <= 0.5 and probe sequences stay short
//   - stores {key, value} together, so a hit usually costs one cache line
//   - erases with backward-shift deletion: no tombstones, so lookups don't slow
//     down after millions of add/cancel cycles
//
// OrderId 0 is reserved as the empty-slot marker.
class OrderIdMap {
public:
    static constexpr OrderId kEmpty = 0;

    explicit OrderIdMap(std::size_t max_entries) {
        std::size_t cap = 16;
        unsigned bits = 4;
        while (cap < max_entries * 2) {
            cap <<= 1;
            ++bits;
        }
        slots_.assign(cap, Slot{kEmpty, nullptr});
        mask_ = cap - 1;
        shift_ = 64 - bits;
    }

    Order* find(OrderId id) const noexcept {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            const Slot& s = slots_[i];
            if (s.key == id) return s.value;
            if (s.key == kEmpty) return nullptr;
        }
    }

    // Precondition: id != kEmpty, id not already present, size() < max_entries.
    void insert(OrderId id, Order* value) noexcept {
        std::size_t i = home(id);
        while (slots_[i].key != kEmpty) i = (i + 1) & mask_;
        slots_[i] = Slot{id, value};
        ++size_;
    }

    bool erase(OrderId id) noexcept {
        std::size_t hole = home(id);
        while (slots_[hole].key != id) {
            if (slots_[hole].key == kEmpty) return false;
            hole = (hole + 1) & mask_;
        }
        // Backward-shift: walk the rest of the probe cluster and move back any
        // entry whose home slot is not in (hole, j], so every remaining key is
        // still reachable from its home without crossing an empty slot.
        for (std::size_t j = (hole + 1) & mask_; slots_[j].key != kEmpty; j = (j + 1) & mask_) {
            const std::size_t h = home(slots_[j].key);
            const bool reachable_without_move = hole <= j ? (hole < h && h <= j) : (hole < h || h <= j);
            if (reachable_without_move) continue;
            slots_[hole] = slots_[j];
            hole = j;
        }
        slots_[hole] = Slot{kEmpty, nullptr};
        --size_;
        return true;
    }

    std::size_t size() const noexcept { return size_; }
    std::size_t table_size() const noexcept { return slots_.size(); }

private:
    struct Slot {
        OrderId key;
        Order*  value;
    };

    // Fibonacci hashing: multiply by 2^64/phi and keep the top bits. Spreads
    // sequential ids (the common case) evenly across the table.
    std::size_t home(OrderId id) const noexcept {
        return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
    }

    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    unsigned shift_ = 0;
    std::size_t size_ = 0;
};

}  // namespace lob
