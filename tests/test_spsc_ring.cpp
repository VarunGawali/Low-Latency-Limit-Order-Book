#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <thread>

#include "lob/spsc_ring.hpp"

using namespace lob;

// ---------- single-threaded semantics ----------

TEST(SpscRing, EmptyPopFails) {
    SpscRing<int, 4> q;
    int v = 0;
    EXPECT_FALSE(q.try_pop(v));
    EXPECT_EQ(q.size_approx(), 0u);
}

TEST(SpscRing, FillsToExactCapacity) {
    SpscRing<int, 4> q;
    for (int i = 0; i < 4; ++i) EXPECT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99));  // all 4 slots usable, no wasted slot
    EXPECT_EQ(q.size_approx(), 4u);
}

TEST(SpscRing, FifoOrderAcrossManyWraparounds) {
    SpscRing<int, 8> q;
    int next_in = 0, next_out = 0;
    for (int round = 0; round < 10'000; ++round) {
        const int burst = round % 8 + 1;
        for (int k = 0; k < burst; ++k) ASSERT_TRUE(q.try_push(next_in++));
        int v;
        for (int k = 0; k < burst; ++k) {
            ASSERT_TRUE(q.try_pop(v));
            ASSERT_EQ(v, next_out++);
        }
        ASSERT_FALSE(q.try_pop(v));
    }
}

TEST(SpscRing, IndicesLiveOnSeparateCacheLines) {
    // Guards the false-sharing layout: two hot indices + the slot array.
    EXPECT_GE(sizeof(SpscRing<char, 2>), 3 * kCacheLine);
    EXPECT_EQ(alignof(SpscRing<char, 2>), kCacheLine);
}

// ---------- concurrent producer / consumer ----------

// A message whose fields must stay consistent: a torn or stale slot read
// (missing acquire/release) would break the check = ~seq relation or the
// strict sequence.
struct Msg {
    std::uint64_t seq;
    std::uint64_t check;
    std::uint64_t pad[2];
};

TEST(SpscRing, ConcurrentTransferIsCompleteOrderedAndUntorn) {
    constexpr std::uint64_t N = 5'000'000;
    auto q = std::make_unique<SpscRing<Msg, 1024>>();  // small ring: forces constant full/empty races

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < N; ++i) {
            const Msg m{i, ~i, {i, i}};
            while (!q->try_push(m)) {
            }
        }
    });

    std::uint64_t expected = 0;
    bool ok = true;
    Msg m{};
    while (expected < N) {
        if (!q->try_pop(m)) continue;
        if (m.seq != expected || m.check != ~expected || m.pad[0] != expected || m.pad[1] != expected) {
            ok = false;
            break;
        }
        ++expected;
    }
    if (!ok) {
        // Drain so the producer can finish before we report.
        while (expected < N) {
            if (q->try_pop(m)) ++expected;
        }
    }
    producer.join();

    EXPECT_TRUE(ok) << "corrupt or out-of-order message near seq " << expected;
    EXPECT_FALSE(q->try_pop(m));
}
