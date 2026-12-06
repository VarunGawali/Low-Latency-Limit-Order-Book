#pragma once

#include <array>
#include <cstddef>
#include <mutex>

// Benchmark baseline: the same bounded ring as lob::SpscRing, but every
// operation takes a std::mutex. Storage and API are identical, so the
// difference in results comes purely from synchronization.
namespace bench {

template <class T, std::size_t Capacity>
class MutexRing {
    static_assert((Capacity & (Capacity - 1)) == 0);

public:
    bool try_push(const T& value) {
        std::lock_guard<std::mutex> lock(mu_);
        if (head_ - tail_ == Capacity) return false;
        slots_[head_++ & (Capacity - 1)] = value;
        return true;
    }

    bool try_pop(T& out) {
        std::lock_guard<std::mutex> lock(mu_);
        if (head_ == tail_) return false;
        out = slots_[tail_++ & (Capacity - 1)];
        return true;
    }

private:
    std::mutex mu_;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::array<T, Capacity> slots_{};
};

}  // namespace bench
