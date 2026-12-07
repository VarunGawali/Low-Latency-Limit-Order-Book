#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "lob/huge_alloc.hpp"

namespace lob {

// Fixed-capacity pool of T, allocated once up front (in large pages when the
// OS allows, see huge_alloc.hpp).
//
// allocate()/deallocate() are a pop/push on a free-list stack: O(1), no heap
// calls, no locks. All memory is pre-faulted at construction, so page faults
// happen at startup instead of on the hot path. Reuse is LIFO, so the most
// recently freed (cache-warm) slot is handed out next.
//
// Slots can also be addressed by 32-bit index (index_of / base), which is how
// orders link to each other inside a price level.
//
// Single-threaded by design, like the OrderBook that owns it.
template <class T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t capacity) : slots_(capacity) {
        free_.reserve(capacity);
        for (std::size_t i = capacity; i-- > 0;) free_.push_back(static_cast<std::uint32_t>(i));
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    // Returns nullptr when the pool is exhausted. The slot holds whatever the
    // previous user left there; callers must assign every field.
    T* allocate() noexcept {
        if (free_.empty()) return nullptr;
        T* p = &slots_[free_.back()];
        free_.pop_back();
        return p;
    }

    void deallocate(T* p) noexcept { free_.push_back(index_of(p)); }

    std::uint32_t index_of(const T* p) const noexcept { return static_cast<std::uint32_t>(p - slots_.data()); }
    T* base() noexcept { return slots_.data(); }
    const T* base() const noexcept { return slots_.data(); }

    std::size_t capacity() const noexcept { return slots_.size(); }
    std::size_t available() const noexcept { return free_.size(); }
    std::size_t in_use() const noexcept { return slots_.size() - free_.size(); }
    bool large_pages() const noexcept { return slots_.large_pages(); }

private:
    HugeArray<T> slots_;               // contiguous storage, never resized: pointers stay valid
    std::vector<std::uint32_t> free_;  // stack of free slot indices (capacity reserved up front)
};

}  // namespace lob
