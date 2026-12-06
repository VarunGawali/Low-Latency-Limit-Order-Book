#include <gtest/gtest.h>

#include <iterator>
#include <random>
#include <set>

#include "lob/book_side.hpp"
#include "lob/level_bitmap.hpp"
#include "lob/order_book.hpp"

using namespace lob;

// ---------- LevelBitmap ----------

TEST(LevelBitmap, EmptyFindsNothing) {
    LevelBitmap b(1000);
    EXPECT_EQ(b.find_ge(0), LevelBitmap::npos);
    EXPECT_EQ(b.find_le(999), LevelBitmap::npos);
}

TEST(LevelBitmap, FindsAcrossWordAndSummaryBoundaries) {
    LevelBitmap b(1 << 17);
    b.set(5);
    b.set(64 * 64 * 7 + 3);   // several summary words away
    b.set((1 << 17) - 1);     // last index
    EXPECT_EQ(b.find_ge(0), 5u);
    EXPECT_EQ(b.find_ge(6), 64u * 64 * 7 + 3);
    EXPECT_EQ(b.find_ge(64 * 64 * 7 + 4), (1u << 17) - 1);
    EXPECT_EQ(b.find_le((1 << 17) - 2), 64u * 64 * 7 + 3);
    EXPECT_EQ(b.find_le(64 * 64 * 7 + 2), 5u);
    EXPECT_EQ(b.find_le(4), LevelBitmap::npos);
    b.clear(5);
    EXPECT_EQ(b.find_ge(0), 64u * 64 * 7 + 3);
}

// Differential test against std::set. Random sets/clears at varying density,
// with queries at random points, exercise every branch of the two-level search.
TEST(LevelBitmap, MatchesStdSetUnderRandomOps) {
    constexpr std::size_t n = 20'000;  // not a multiple of 64: tests the ragged tail
    LevelBitmap b(n);
    std::set<std::size_t> ref;
    std::mt19937_64 rng(3);
    for (int step = 0; step < 100'000; ++step) {
        const std::size_t i = rng() % n;
        if (rng() % 2) {
            b.set(i);
            ref.insert(i);
        } else {
            b.clear(i);
            ref.erase(i);
        }
        const std::size_t q = rng() % n;
        auto ge = ref.lower_bound(q);
        ASSERT_EQ(b.find_ge(q), ge == ref.end() ? LevelBitmap::npos : *ge) << "step " << step;
        auto gt = ref.upper_bound(q);
        ASSERT_EQ(b.find_le(q), gt == ref.begin() ? LevelBitmap::npos : *std::prev(gt)) << "step " << step;
        if (step == 50'000) {  // thin out to a sparse set for the second half
            for (std::size_t k = 0; k < n; ++k) {
                if (k % 997 != 0) {
                    b.clear(k);
                    ref.erase(k);
                }
            }
        }
    }
}

// ---------- BookSide ----------

TEST(BookSide, BidBestIsHighestAndRecoversAfterEmptying) {
    BookSide bids(Side::Buy, 1, 100'000);
    bids.level_activated(500);
    bids.level_activated(90'000);
    bids.level_activated(20);
    EXPECT_EQ(bids.best_price(), 90'000);
    bids.level_deactivated(90'000);  // far jump down to the next level
    EXPECT_EQ(bids.best_price(), 500);
    bids.level_deactivated(500);
    bids.level_deactivated(20);
    EXPECT_TRUE(bids.empty());
}

TEST(BookSide, AskBestIsLowest) {
    BookSide asks(Side::Sell, 1, 100'000);
    asks.level_activated(700);
    asks.level_activated(300);
    EXPECT_EQ(asks.best_price(), 300);
    asks.level_deactivated(700);  // non-best removal leaves best alone
    EXPECT_EQ(asks.best_price(), 300);
}

TEST(BookSide, BandEdgesAreInclusive) {
    BookSide side(Side::Buy, 10, 20);
    EXPECT_FALSE(side.in_band(9));
    EXPECT_TRUE(side.in_band(10));
    EXPECT_TRUE(side.in_band(20));
    EXPECT_FALSE(side.in_band(21));
}

// ---------- OrderBook with a price band ----------

TEST(OrderBookBand, RejectsLimitOrdersOutsideBand) {
    OrderBook book(BookConfig{.min_price = 100, .max_price = 200});
    EXPECT_EQ(book.add_order(1, Side::Buy, OrderType::Limit, 99, 1).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(book.add_order(2, Side::Sell, OrderType::Limit, 201, 1).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(book.add_order(3, Side::Buy, OrderType::Limit, 100, 1).status, Status::Accepted);
    EXPECT_EQ(book.add_order(4, Side::Sell, OrderType::Limit, 200, 1).status, Status::Accepted);
}

TEST(OrderBookBand, OutOfBandModifyLeavesOrderUntouched) {
    OrderBook book(BookConfig{.min_price = 100, .max_price = 200});
    book.add_order(1, Side::Buy, OrderType::Limit, 150, 10);
    EXPECT_EQ(book.modify_order(1, 500, 10).reason, RejectReason::InvalidPrice);
    EXPECT_TRUE(book.contains(1));
    EXPECT_EQ(book.volume_at(Side::Buy, 150), 10u);
    EXPECT_EQ(book.volume_at(Side::Buy, 500), 0u);  // out of band reads as empty
}

TEST(OrderBookBand, SweepAcrossWideGapsFindsEachLevel) {
    OrderBook book;  // default band [1, 131072]
    book.add_order(1, Side::Sell, OrderType::Limit, 10, 1);
    book.add_order(2, Side::Sell, OrderType::Limit, 50'000, 1);
    book.add_order(3, Side::Sell, OrderType::Limit, 131'072, 1);
    auto r = book.add_order(4, Side::Buy, OrderType::Market, 0, 3);
    EXPECT_EQ(r.status, Status::Filled);
    const auto& t = book.last_trades();
    ASSERT_EQ(t.size(), 3u);
    EXPECT_EQ(t[0].price, 10);
    EXPECT_EQ(t[1].price, 50'000);
    EXPECT_EQ(t[2].price, 131'072);
    EXPECT_FALSE(book.best_ask().has_value());
}

TEST(OrderBookBand, DepthSkipsEmptyTicks) {
    OrderBook book;
    book.add_order(1, Side::Buy, OrderType::Limit, 1000, 1);
    book.add_order(2, Side::Buy, OrderType::Limit, 10, 2);
    book.add_order(3, Side::Buy, OrderType::Limit, 70'000, 3);
    auto d = book.depth(Side::Buy, 10);
    ASSERT_EQ(d.size(), 3u);
    EXPECT_EQ(d[0].price, 70'000);
    EXPECT_EQ(d[1].price, 1000);
    EXPECT_EQ(d[2].price, 10);
}
