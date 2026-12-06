#include <gtest/gtest.h>

#include <random>
#include <set>
#include <unordered_map>
#include <vector>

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

// ---------- OrderIdMap ----------

TEST(OrderIdMap, InsertFindErase) {
    OrderIdMap m(8);
    Order a, b;
    m.insert(1, &a);
    m.insert(2, &b);
    EXPECT_EQ(m.find(1), &a);
    EXPECT_EQ(m.find(2), &b);
    EXPECT_EQ(m.find(3), nullptr);
    EXPECT_TRUE(m.erase(1));
    EXPECT_FALSE(m.erase(1));
    EXPECT_EQ(m.find(1), nullptr);
    EXPECT_EQ(m.find(2), &b);
    EXPECT_EQ(m.size(), 1u);
}

TEST(OrderIdMap, TableIsAtLeastTwiceCapacity) {
    OrderIdMap m(1000);
    EXPECT_GE(m.table_size(), 2000u);
    EXPECT_EQ(m.table_size() & (m.table_size() - 1), 0u);  // power of two
}

// Randomized differential test against std::unordered_map. Small table +
// heavy churn forces long probe clusters and lots of backward-shift deletes.
TEST(OrderIdMap, MatchesReferenceUnderRandomChurn) {
    constexpr std::size_t kMax = 512;
    OrderIdMap m(kMax);
    std::unordered_map<OrderId, Order*> ref;
    std::vector<Order> storage(kMax);
    std::vector<OrderId> live;
    std::mt19937_64 rng(7);
    OrderId next = 1;

    for (int step = 0; step < 200'000; ++step) {
        const bool do_insert = live.empty() || (live.size() < kMax && (rng() % 100) < 55);
        if (do_insert) {
            const OrderId id = (rng() % 3 == 0) ? next++ : (rng() % 1'000'000) + 1;  // mix of sequential and random
            if (ref.count(id)) continue;
            Order* v = &storage[live.size()];
            m.insert(id, v);
            ref[id] = v;
            live.push_back(id);
        } else {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            ASSERT_TRUE(m.erase(id));
            ref.erase(id);
            live[k] = live.back();
            live.pop_back();
        }
        if (step % 1000 == 0) {
            ASSERT_EQ(m.size(), ref.size());
            for (const auto& [id, v] : ref) ASSERT_EQ(m.find(id), v) << "id " << id;
        }
        ASSERT_EQ(m.find(1'000'000'007), nullptr);
    }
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
