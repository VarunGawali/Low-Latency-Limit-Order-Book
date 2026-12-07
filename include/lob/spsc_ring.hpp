#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace lob {

// Cache line size on x86. (std::hardware_destructive_interference_size exists
// but GCC warns that its value can change between compiler versions, which
// would silently change this type's layout.)
inline constexpr std::size_t kCacheLine = 64;

// Bounded, lock-free, wait-free single-producer / single-consumer ring buffer.
//
// Exactly one thread may call try_push and exactly one (other) thread may
// call try_pop. Under that contract no locks or read-modify-write atomics
// (CAS, fetch_add) are needed, only plain loads and stores with
// acquire/release ordering:
//
//   producer: write slot, then head_.store(release)   -- publishes the slot
//   consumer: head_.load(acquire), then read slot     -- sees the slot's data
//   (and the mirror image for tail_, which hands the slot back for reuse)
//
// Layout/performance details:
//   - head_ and tail_ sit on separate cache lines, so the two threads don't
//     invalidate each other's line on every operation (false sharing).
//   - Each side keeps a private cached copy of the other side's index and
//     re-reads the shared atomic only when the cache says full/empty. In
//     steady state this removes most cross-core cache-line transfers.
//   - Indices increase monotonically and are masked on access (Capacity is a
//     power of two), so full vs. empty needs no extra flag or wasted slot.
//     A 64-bit index would take centuries to wrap.
template <class T, std::size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>, "slots are copied by value; keep messages trivially copyable");

public:
    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    static constexpr std::size_t capacity() noexcept { return Capacity; }

    // Producer thread only. Returns false if the ring is full.
    bool try_push(const T& value) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);  // we are the only writer
        if (head - tail_cache_ == Capacity) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head - tail_cache_ == Capacity) return false;
        }
        slots_[head & kMask] = value;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only. Returns false if the ring is empty.
    bool try_pop(T& out) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);  // we are the only writer
        if (tail == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) return false;
        }
        out = slots_[tail & kMask];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only. The k-th element after the next one to pop
    // (k = 0 is the next one), or nullptr if it isn't known to be queued.
    // Lets the consumer look ahead without popping, e.g. to prefetch what
    // upcoming messages will touch. The pointer stays valid until the consumer
    // pops past that element: the producer never overwrites unpopped slots.
    //
    // Deliberately sees only elements the consumer already knows about (its
    // cached head, refreshed by try_pop when it runs dry). Re-reading the
    // shared head here would pull the producer's cache line across cores on
    // every call, which costs more than a missed prefetch.
    const T* peek(std::size_t k) const noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (head_cache_ - tail <= k) return nullptr;
        return &slots_[(tail + k) & kMask];
    }

    // Approximate when called while the other thread is active.
    std::size_t size_approx() const noexcept {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }

private:
    static constexpr std::size_t kMask = Capacity - 1;

    // Producer-owned line: written by the producer, read by the consumer when
    // its cache runs dry.
    alignas(kCacheLine) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_ = 0;  // producer's last-seen tail_

    // Consumer-owned line.
    alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_ = 0;  // consumer's last-seen head_

    alignas(kCacheLine) std::array<T, Capacity> slots_{};
};

}  // namespace lob
