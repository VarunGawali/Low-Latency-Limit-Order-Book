#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

// Two-level bitmap over [0, n): which price levels are non-empty.
//
//   l0_: one bit per index        (bit i      = level i is non-empty)
//   l1_: one bit per l0_ word     (bit w      = l0_[w] != 0)
//
// find_ge / find_le locate the nearest set bit at or beyond an index with a
// couple of count-zero instructions (tzcnt/lzcnt) plus a short scan of l1_.
// For n = 2^17 ticks, l1_ is only 32 words, so even the worst case touches a
// handful of cache lines. This is what makes "find the next best price after
// the best level empties" cheap without a tree.
class LevelBitmap {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    explicit LevelBitmap(std::size_t n)
        : n_(n), l0_((n + 63) / 64, 0), l1_((l0_.size() + 63) / 64, 0) {}

    std::size_t size() const noexcept { return n_; }

    bool test(std::size_t i) const noexcept { return (l0_[i >> 6] >> (i & 63)) & 1u; }

    void set(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        l0_[w] |= std::uint64_t{1} << (i & 63);
        l1_[w >> 6] |= std::uint64_t{1} << (w & 63);
    }

    void clear(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        l0_[w] &= ~(std::uint64_t{1} << (i & 63));
        if (l0_[w] == 0) l1_[w >> 6] &= ~(std::uint64_t{1} << (w & 63));
    }

    // Smallest set index >= i, or npos.
    std::size_t find_ge(std::size_t i) const noexcept {
        if (i >= n_) return npos;
        std::size_t w = i >> 6;
        const std::uint64_t bits = l0_[w] & (~std::uint64_t{0} << (i & 63));
        if (bits) return (w << 6) + static_cast<std::size_t>(std::countr_zero(bits));

        ++w;  // first candidate word after w
        if (w >= l0_.size()) return npos;
        std::size_t s = w >> 6;
        std::uint64_t summary = l1_[s] & (~std::uint64_t{0} << (w & 63));
        while (summary == 0) {
            if (++s >= l1_.size()) return npos;
            summary = l1_[s];
        }
        const std::size_t word = (s << 6) + static_cast<std::size_t>(std::countr_zero(summary));
        return (word << 6) + static_cast<std::size_t>(std::countr_zero(l0_[word]));
    }

    // Largest set index <= i, or npos. i >= n is clamped to n - 1.
    std::size_t find_le(std::size_t i) const noexcept {
        if (n_ == 0) return npos;
        if (i >= n_) i = n_ - 1;
        std::size_t w = i >> 6;
        const std::uint64_t bits = l0_[w] & (~std::uint64_t{0} >> (63 - (i & 63)));
        if (bits) return (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(bits));

        if (w == 0) return npos;
        --w;  // first candidate word before the original one
        std::size_t s = w >> 6;
        std::uint64_t summary = l1_[s] & (~std::uint64_t{0} >> (63 - (w & 63)));
        while (summary == 0) {
            if (s == 0) return npos;
            summary = l1_[--s];
        }
        const std::size_t word = (s << 6) + 63 - static_cast<std::size_t>(std::countl_zero(summary));
        return (word << 6) + 63 - static_cast<std::size_t>(std::countl_zero(l0_[word]));
    }

private:
    std::size_t n_;
    std::vector<std::uint64_t> l0_;
    std::vector<std::uint64_t> l1_;
};

}  // namespace lob
