#pragma once

#include <cstddef>

#include "lob/huge_alloc.hpp"
#include "lob/level_bitmap.hpp"
#include "lob/order.hpp"
#include "lob/types.hpp"

namespace lob {

// One side of the book as a flat array of price levels, one slot per tick in
// a fixed price band [min_price, max_price].
//
// Why not std::map<Price, PriceLevel>? A map allocates a tree node whenever a
// new price level appears, and finding a level is O(log L) pointer chasing
// through nodes scattered across the heap. Here a level is levels_[price -
// min_price]: no allocation ever, O(1) access, and nearby prices (where almost
// all activity happens) sit in nearby memory.
//
// The cost is memory proportional to the band width, not the number of active
// levels (2^17 ticks * 16 B = 2 MB per side: one large page), and prices
// outside the band are rejected, much like exchange price bands /
// limit-up-limit-down. A level's price is implied by its index, so it isn't
// stored.
//
// best_ is cached, so best price is O(1). When the best level empties, the
// LevelBitmap finds the next non-empty level.
class BookSide {
public:
    static constexpr std::size_t npos = LevelBitmap::npos;

    BookSide(Side side, Price min_price, Price max_price)
        : is_bid_(side == Side::Buy),
          min_(min_price),
          levels_(static_cast<std::size_t>(max_price - min_price + 1)),
          bits_(levels_.size()) {}

    bool in_band(Price p) const noexcept {
        return p >= min_ && p < min_ + static_cast<Price>(levels_.size());
    }

    // Precondition: in_band(p).
    PriceLevel& at(Price p) noexcept { return levels_[index(p)]; }
    const PriceLevel& at(Price p) const noexcept { return levels_[index(p)]; }

    bool empty() const noexcept { return best_ == npos; }
    PriceLevel& best_level() noexcept { return levels_[best_]; }
    Price best_price() const noexcept { return price_of(best_); }

    // Call when the level at p goes from empty to non-empty.
    void level_activated(Price p) noexcept {
        const std::size_t i = index(p);
        bits_.set(i);
        if (best_ == npos || (is_bid_ ? i > best_ : i < best_)) best_ = i;
    }

    // Call when the level at p goes from non-empty to empty.
    void level_deactivated(Price p) noexcept {
        const std::size_t i = index(p);
        bits_.clear(i);
        if (i == best_) best_ = next_worse(i);
    }

    // Visit up to max_levels non-empty levels, best first: f(price, level).
    template <class F>
    void for_each_level(std::size_t max_levels, F&& f) const {
        std::size_t i = best_;
        for (std::size_t n = 0; n < max_levels && i != npos; ++n) {
            f(price_of(i), levels_[i]);
            i = next_worse(i);
        }
    }

    bool large_pages() const noexcept { return levels_.large_pages(); }

private:
    std::size_t index(Price p) const noexcept { return static_cast<std::size_t>(p - min_); }
    Price price_of(std::size_t i) const noexcept { return min_ + static_cast<Price>(i); }

    // Next non-empty level strictly worse than i (lower for bids, higher for asks).
    std::size_t next_worse(std::size_t i) const noexcept {
        if (is_bid_) return i == 0 ? npos : bits_.find_le(i - 1);
        return bits_.find_ge(i + 1);
    }

    bool is_bid_;
    Price min_;
    HugeArray<PriceLevel> levels_;
    LevelBitmap bits_;
    std::size_t best_ = npos;
};

}  // namespace lob
