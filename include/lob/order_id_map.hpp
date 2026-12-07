#pragma once

#include <cstddef>
#include <cstdint>

#include "lob/huge_alloc.hpp"
#include "lob/order.hpp"
#include "lob/prefetch.hpp"
#include "lob/types.hpp"

namespace lob {

// Fixed-capacity hash map OrderId -> pool index, using open addressing with
// linear probing and 8-byte slots.
//
// Why not std::unordered_map? It allocates a heap node on every insert, chases
// a pointer on every lookup, and occasionally rehashes the whole table (a
// multi-millisecond stall with ~10^5 entries). This map:
//   - allocates once; the table size is a power of two >= 2x max entries, so
//     the load factor stays <= 0.5 and probe sequences stay short
//   - erases with backward-shift deletion: no tombstones, so lookups don't slow
//     down after millions of add/cancel cycles
//
// Why 8-byte slots (v3.1)? Hardware counters showed the table was the main
// source of DRAM misses: sized for 1M orders it had 2M slots x 16 B = 32 MB,
// bigger than the CPU's 24 MB L3, and every operation hits a random slot. A
// slot is now {32-bit hash tag, 32-bit pool index}: 16 MB at the same capacity.
// The full OrderId isn't stored. A lookup compares the tag first, then
// confirms the id in the Order itself, which a cancel/modify reads next anyway.
// The tag is the top 32 bits of the hash, and the slot's home position is
// derived from those bits too, so deletion can relocate entries without ever
// reading their orders.
//
// Requirement: while an id is in the map, orders[index].id must equal it
// (insert after writing the Order; erase before reusing its slot).
class OrderIdMap {
public:
    static constexpr OrderId kEmpty = 0;  // reserved id: never stored

    // `orders` is the order pool's base pointer: indices refer into it.
    OrderIdMap(std::size_t max_entries, const Order* orders)
        : bits_(table_bits(max_entries)),
          slots_(std::size_t{1} << bits_),  // all slots start empty (idx == kNil)
          mask_(slots_.size() - 1),
          tag_shift_(32 - bits_),
          orders_(orders) {}

    // Pool index of `id`, or kNil if absent.
    OrderIdx find(OrderId id) const noexcept {
        const std::uint32_t tag = tag_of(id);
        for (std::size_t i = home_of(tag);; i = (i + 1) & mask_) {
            const Slot s = slots_[i];
            if (s.idx == kNil) return kNil;
            if (s.tag == tag && orders_[s.idx].id == id) return s.idx;
        }
    }

    // Precondition: id not already present, size() < max_entries, and
    // orders[idx].id == id.
    void insert(OrderId id, OrderIdx idx) noexcept {
        const std::uint32_t tag = tag_of(id);
        std::size_t i = home_of(tag);
        while (slots_[i].idx != kNil) i = (i + 1) & mask_;
        slots_[i] = Slot{tag, idx};
        ++size_;
    }

    bool erase(OrderId id) noexcept {
        const std::uint32_t tag = tag_of(id);
        std::size_t hole = home_of(tag);
        for (;; hole = (hole + 1) & mask_) {
            const Slot s = slots_[hole];
            if (s.idx == kNil) return false;
            if (s.tag == tag && orders_[s.idx].id == id) break;
        }
        // Backward-shift: walk the rest of the probe cluster and move back any
        // entry whose home slot is not in (hole, j], so every remaining entry is
        // still reachable from its home without crossing an empty slot. Homes
        // come from the stored tags, so no Order is read here.
        for (std::size_t j = (hole + 1) & mask_; slots_[j].idx != kNil; j = (j + 1) & mask_) {
            const std::size_t h = home_of(slots_[j].tag);
            const bool reachable_without_move = hole <= j ? (hole < h && h <= j) : (hole < h || h <= j);
            if (reachable_without_move) continue;
            slots_[hole] = slots_[j];
            hole = j;
        }
        slots_[hole] = Slot{};
        --size_;
        return true;
    }

    // ---- Prefetch hints (no effect on results, only on timing) ----
    //
    // A lookup is two dependent cache misses: the slot, then the Order it
    // points to. A caller that knows upcoming ids (the engine can see the next
    // commands in its input ring) hides both with a two-stage pipeline:
    //   far ahead:  prefetch_slot(id)    start loading the id's home slot
    //   near ahead: prefetch_order(id)   slot is cached by now: read it and
    //                                    start loading the Order it points to

    void prefetch_slot(OrderId id) const noexcept { prefetch(&slots_[home_of(tag_of(id))]); }

    // Prefetches the Order of every slot in the probe run whose tag matches
    // (almost always exactly one). Ids are not verified: that would mean
    // waiting for the very load being prefetched.
    void prefetch_order(OrderId id) const noexcept {
        const std::uint32_t tag = tag_of(id);
        for (std::size_t i = home_of(tag);; i = (i + 1) & mask_) {
            const Slot s = slots_[i];
            if (s.idx == kNil) return;
            if (s.tag == tag) prefetch(&orders_[s.idx]);
        }
    }

    std::size_t size() const noexcept { return size_; }
    std::size_t table_size() const noexcept { return slots_.size(); }
    std::size_t table_bytes() const noexcept { return slots_.size() * sizeof(Slot); }
    bool large_pages() const noexcept { return slots_.large_pages(); }

private:
    struct Slot {
        std::uint32_t tag = 0;
        OrderIdx      idx = kNil;  // kNil = empty slot
    };
    static_assert(sizeof(Slot) == 8);

    // Smallest power of two >= 2x max_entries (min 16), as a bit count. The
    // home index comes from the 32-bit tag, so tables are capped at 2^32 slots.
    static unsigned table_bits(std::size_t max_entries) noexcept {
        unsigned bits = 4;
        while ((std::size_t{1} << bits) < max_entries * 2 && bits < 32) ++bits;
        return bits;
    }

    // Fibonacci hashing: multiply by 2^64/phi. The top 32 bits are the tag, and
    // the top `bits_` of those pick the home slot. Sequential ids (the common
    // case) spread evenly across the table.
    static std::uint32_t tag_of(OrderId id) noexcept {
        return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> 32);
    }
    std::size_t home_of(std::uint32_t tag) const noexcept { return tag >> tag_shift_; }

    unsigned bits_;
    HugeArray<Slot> slots_;  // large pages when available (see huge_alloc.hpp)
    std::size_t mask_;
    unsigned tag_shift_;
    const Order* orders_;
    std::size_t size_ = 0;
};

}  // namespace lob
