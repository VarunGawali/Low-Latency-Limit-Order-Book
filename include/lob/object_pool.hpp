#pragma once

#include <cstddef>
#include <vector>

namespace lob {

// Fixed-capacity pool of T, allocated once up front.
//
// allocate()/deallocate() are a pop/push on a free-list stack: O(1), no heap
// calls, no locks. Constructing the pool value-initializes every slot, which
// also touches every page, so page faults happen at startup instead of on the
// hot path. Reuse is LIFO, so the most recently freed (cache-warm) slot is
// handed out next.
//
// Single-threaded by design, like the OrderBook that owns it.
template <class T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t capacity) : slots_(capacity) {
        free_.reserve(capacity);
        for (std::size_t i = capacity; i-- > 0;) free_.push_back(&slots_[i]);
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    // Returns nullptr when the pool is exhausted. The slot holds whatever the
    // previous user left there; callers must assign every field.
    T* allocate() noexcept {
        if (free_.empty()) return nullptr;
        T* p = free_.back();
        free_.pop_back();
        return p;
    }

    void deallocate(T* p) noexcept { free_.push_back(p); }

    std::size_t capacity() const noexcept { return slots_.size(); }
    std::size_t available() const noexcept { return free_.size(); }
    std::size_t in_use() const noexcept { return slots_.size() - free_.size(); }

private:
    std::vector<T> slots_;   // contiguous storage; never resized, so pointers stay valid
    std::vector<T*> free_;   // stack of free slots (capacity reserved up front)
};

}  // namespace lob
