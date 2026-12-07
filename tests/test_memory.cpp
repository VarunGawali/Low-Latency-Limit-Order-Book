#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

#include "lob/huge_alloc.hpp"
#include "lob/object_pool.hpp"
#include "lob/order.hpp"
#include "lob/order_book.hpp"
#include "lob/order_id_map.hpp"

using namespace lob;

// ---------- ObjectPool ----------

TEST(ObjectPool, AllocatesUpToCapacityThenReturnsNull) {
    ObjectPool<int> pool(3);
    std::set<int*> seen;
    for (int i = 0; i < 3; ++i) {
        int* p = pool.allocate();
        ASSERT_NE(p, nullptr);
        seen.insert(p);
    }
    EXPECT_EQ(seen.size(), 3u);  // distinct slots
    EXPECT_EQ(pool.allocate(), nullptr);
    EXPECT_EQ(pool.in_use(), 3u);
}

TEST(ObjectPool, ReusesMostRecentlyFreedSlot) {
    ObjectPool<int> pool(4);
    int* a = pool.allocate();
    int* b = pool.allocate();
    pool.deallocate(a);
    EXPECT_EQ(pool.allocate(), a);  // LIFO: cache-warm slot first
    (void)b;
}

TEST(ObjectPool, IndexRoundTripsToPointer) {
    ObjectPool<Order> pool(100);
    Order* a = pool.allocate();
    Order* b = pool.allocate();
    EXPECT_EQ(pool.base() + pool.index_of(a), a);
    EXPECT_EQ(pool.base() + pool.index_of(b), b);
    EXPECT_NE(pool.index_of(a), pool.index_of(b));
    EXPECT_LT(pool.index_of(b), 100u);
}

// ---------- HugeArray / large pages ----------

TEST(HugeArray, ZeroInitializedAndWritableAcrossPages) {
    HugeArray<std::uint64_t> arr((std::size_t{8} << 20) / sizeof(std::uint64_t));  // 8 MB: large-page sized
    for (std::size_t i = 0; i < arr.size(); i += 4096) EXPECT_EQ(arr[i], 0u);
    for (std::size_t i = 0; i < arr.size(); ++i) arr[i] = i;
    EXPECT_EQ(arr[arr.size() - 1], arr.size() - 1);
    // large_pages() may be true or false depending on OS settings; both are valid.
}

TEST(HugeArray, PriceLevelsDefaultToEmpty) {
    HugeArray<PriceLevel> levels(1000);
    EXPECT_TRUE(levels[0].empty());
    EXPECT_TRUE(levels[999].empty());
    EXPECT_EQ(levels[500].count, 0u);
}

TEST(Layout, OrderAndLevelAreCacheFriendly) {
    EXPECT_EQ(sizeof(Order), 32u);       // two per cache line
    EXPECT_EQ(alignof(Order), 32u);      // never straddles a line
    EXPECT_EQ(sizeof(PriceLevel), 16u);  // four per cache line
}

// ---------- OrderIdMap ----------

// The map stores pool indices and verifies ids against the Orders, so each
// test keeps a small "pool" of Orders whose ids it sets before inserting.

TEST(OrderIdMap, InsertFindErase) {
    std::vector<Order> pool(8);
    OrderIdMap m(8, pool.data());
    pool[3].id = 1;
    pool[5].id = 2;
    m.insert(1, 3);
    m.insert(2, 5);
    EXPECT_EQ(m.find(1), 3u);
    EXPECT_EQ(m.find(2), 5u);
    EXPECT_EQ(m.find(3), kNil);
    EXPECT_TRUE(m.erase(1));
    EXPECT_FALSE(m.erase(1));
    EXPECT_EQ(m.find(1), kNil);
    EXPECT_EQ(m.find(2), 5u);
    EXPECT_EQ(m.size(), 1u);
}

TEST(OrderIdMap, TableIsAtLeastTwiceCapacityWithEightByteSlots) {
    std::vector<Order> pool(1);
    OrderIdMap m(1000, pool.data());
    EXPECT_GE(m.table_size(), 2000u);
    EXPECT_EQ(m.table_size() & (m.table_size() - 1), 0u);  // power of two
    EXPECT_EQ(m.table_bytes(), m.table_size() * 8);       // half of v3's 16-byte slots
}

// Two different ids whose 32-bit hash tags collide must still be told apart:
// the map has to fall back to comparing the id stored in the Order.
TEST(OrderIdMap, DistinguishesIdsWithCollidingTags) {
    const auto tag = [](OrderId id) {  // same formula as OrderIdMap::tag_of
        return static_cast<std::uint32_t>((id * 0x9E3779B97F4A7C15ull) >> 32);
    };
    // Birthday search: ~2^16 random ids are enough to expect a 32-bit collision.
    std::unordered_map<std::uint32_t, OrderId> seen;
    std::mt19937_64 rng(1);
    OrderId a = 0, b = 0;
    for (int i = 0; i < 2'000'000 && a == 0; ++i) {
        const OrderId id = rng() | 1;
        const auto [it, fresh] = seen.emplace(tag(id), id);
        if (!fresh && it->second != id) {
            a = it->second;
            b = id;
        }
    }
    ASSERT_NE(a, 0u) << "no tag collision found";
    ASSERT_EQ(tag(a), tag(b));

    std::vector<Order> pool(4);
    OrderIdMap m(4, pool.data());
    pool[0].id = a;
    m.insert(a, 0);
    EXPECT_EQ(m.find(b), kNil);  // same tag, different id: not found
    EXPECT_FALSE(m.erase(b));
    pool[1].id = b;
    m.insert(b, 1);
    EXPECT_EQ(m.find(a), 0u);
    EXPECT_EQ(m.find(b), 1u);
    EXPECT_TRUE(m.erase(a));
    EXPECT_EQ(m.find(b), 1u);
}

// Randomized differential test against std::unordered_map. Small table +
// heavy churn forces long probe clusters and lots of backward-shift deletes.
TEST(OrderIdMap, MatchesReferenceUnderRandomChurn) {
    constexpr std::size_t kMax = 512;
    std::vector<Order> pool(kMax);
    OrderIdMap m(kMax, pool.data());
    std::unordered_map<OrderId, OrderIdx> ref;
    std::vector<OrderIdx> free_slots;
    for (std::size_t i = kMax; i-- > 0;) free_slots.push_back(static_cast<OrderIdx>(i));
    std::vector<OrderId> live;
    std::mt19937_64 rng(7);
    OrderId next = 1;

    for (int step = 0; step < 200'000; ++step) {
        const bool do_insert = live.empty() || (!free_slots.empty() && (rng() % 100) < 55);
        if (do_insert) {
            const OrderId id = (rng() % 3 == 0) ? next++ : (rng() % 1'000'000) + 1;  // mix of sequential and random
            if (ref.count(id)) continue;
            const OrderIdx slot = free_slots.back();
            free_slots.pop_back();
            pool[slot].id = id;  // the map's contract: the Order carries its id
            m.insert(id, slot);
            ref[id] = slot;
            live.push_back(id);
        } else {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            ASSERT_TRUE(m.erase(id));
            free_slots.push_back(ref.at(id));
            ref.erase(id);
            live[k] = live.back();
            live.pop_back();
        }
        if (step % 1000 == 0) {
            ASSERT_EQ(m.size(), ref.size());
            for (const auto& [id, slot] : ref) ASSERT_EQ(m.find(id), slot) << "id " << id;
        }
        ASSERT_EQ(m.find(1'000'000'007), kNil);
    }
}

// Prefetch hints must be safe for any id (present, absent, reserved 0) and
// must not change the map.
TEST(OrderIdMap, PrefetchHintsAreHarmless) {
    std::vector<Order> pool(16);
    OrderIdMap m(16, pool.data());
    for (OrderIdx i = 0; i < 10; ++i) {
        pool[i].id = 100 + i;
        m.insert(100 + i, i);
    }
    for (OrderId id : {OrderId{0}, OrderId{100}, OrderId{105}, OrderId{12345}, ~OrderId{0}}) {
        m.prefetch_slot(id);
        m.prefetch_order(id);
    }
    EXPECT_EQ(m.size(), 10u);
    for (OrderIdx i = 0; i < 10; ++i) EXPECT_EQ(m.find(100 + i), i);
}

TEST(OrderBookPrefetch, HintsAcceptAnyInput) {
    OrderBook book(BookConfig{.min_price = 1, .max_price = 1000, .max_orders = 8});
    book.add_order(1, Side::Buy, OrderType::Limit, 100, 5);
    book.prefetch_id(1);
    book.prefetch_id(42);
    book.prefetch_order(1);
    book.prefetch_order(42);
    book.prefetch_level(Side::Buy, 100);
    book.prefetch_level(Side::Sell, 0);        // out of band: ignored
    book.prefetch_level(Side::Sell, 1 << 30);  // out of band: ignored
    EXPECT_EQ(book.order_count(), 1u);
    EXPECT_EQ(book.volume_at(Side::Buy, 100), 5u);
}

// ---------- OrderBook capacity ----------

TEST(OrderBookCapacity, RejectsReservedIdZero) {
    OrderBook book(BookConfig{.max_orders = 4});
    EXPECT_EQ(book.add_order(0, Side::Buy, OrderType::Limit, 100, 1).reason, RejectReason::InvalidId);
}

TEST(OrderBookCapacity, RejectsWhenFullAndRecoversAfterCancel) {
    OrderBook book(BookConfig{.max_orders = 2});
    EXPECT_EQ(book.add_order(1, Side::Buy, OrderType::Limit, 100, 1).status, Status::Accepted);
    EXPECT_EQ(book.add_order(2, Side::Buy, OrderType::Limit, 99, 1).status, Status::Accepted);
    EXPECT_EQ(book.add_order(3, Side::Buy, OrderType::Limit, 98, 1).reason, RejectReason::BookFull);
    book.cancel_order(1);
    EXPECT_EQ(book.add_order(3, Side::Buy, OrderType::Limit, 98, 1).status, Status::Accepted);
}

TEST(OrderBookCapacity, FilledOrdersReturnSlotsToPool) {
    OrderBook book(BookConfig{.max_orders = 1});
    for (OrderId id = 1; id <= 1000; id += 2) {
        ASSERT_EQ(book.add_order(id, Side::Sell, OrderType::Limit, 100, 5).status, Status::Accepted);
        ASSERT_EQ(book.add_order(id + 1, Side::Buy, OrderType::Market, 0, 5).status, Status::Filled);
    }
    EXPECT_EQ(book.order_count(), 0u);
}

// Random message stream; after every step the book's aggregate views must
// agree with its order count, and the book must never be crossed.
TEST(OrderBookCapacity, InvariantsHoldUnderRandomFlow) {
    OrderBook book(BookConfig{.max_orders = 4096});
    std::mt19937_64 rng(11);
    std::vector<OrderId> ids;
    OrderId next = 1;
    for (int step = 0; step < 50'000; ++step) {
        const int r = static_cast<int>(rng() % 100);
        if (r < 50 || ids.empty()) {
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price px = 1000 + static_cast<Price>(rng() % 21) - 10;
            book.add_order(next, side, OrderType::Limit, px, 1 + static_cast<Quantity>(rng() % 50));
            ids.push_back(next++);
        } else if (r < 85) {
            const std::size_t k = rng() % ids.size();
            book.cancel_order(ids[k]);
            ids[k] = ids.back();
            ids.pop_back();
        } else {
            const std::size_t k = rng() % ids.size();
            book.modify_order(ids[k], 1000 + static_cast<Price>(rng() % 21) - 10, 1 + static_cast<Quantity>(rng() % 50));
        }

        if (step % 97 == 0) {
            std::size_t counted = 0;
            for (const auto& lvl : book.depth(Side::Buy, 1000)) counted += lvl.orders;
            for (const auto& lvl : book.depth(Side::Sell, 1000)) counted += lvl.orders;
            ASSERT_EQ(counted, book.order_count());
            if (book.best_bid() && book.best_ask()) {
                ASSERT_LT(*book.best_bid(), *book.best_ask());
            }
        }
    }
}
