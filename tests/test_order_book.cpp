#include <gtest/gtest.h>

#include "lob/order_book.hpp"

using namespace lob;

namespace {
constexpr auto L = OrderType::Limit;
constexpr auto M = OrderType::Market;
constexpr auto B = Side::Buy;
constexpr auto S = Side::Sell;
}  // namespace

// ---------- resting & validation ----------

TEST(OrderBook, RestsOnEmptyBook) {
    OrderBook book;
    auto r = book.add_order(1, B, L, 100, 10);
    EXPECT_EQ(r.status, Status::Accepted);
    EXPECT_EQ(r.remaining, 10u);
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_FALSE(book.best_ask().has_value());
    EXPECT_TRUE(book.last_trades().empty());
}

TEST(OrderBook, RejectsZeroQuantity) {
    OrderBook book;
    auto r = book.add_order(1, B, L, 100, 0);
    EXPECT_EQ(r.status, Status::Rejected);
    EXPECT_EQ(r.reason, RejectReason::InvalidQuantity);
}

TEST(OrderBook, RejectsNonPositiveLimitPrice) {
    OrderBook book;
    EXPECT_EQ(book.add_order(1, B, L, 0, 10).reason, RejectReason::InvalidPrice);
}

TEST(OrderBook, RejectsDuplicateId) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    auto r = book.add_order(1, S, L, 200, 10);
    EXPECT_EQ(r.reason, RejectReason::DuplicateId);
    EXPECT_EQ(book.order_count(), 1u);
}

TEST(OrderBook, NonCrossingOrdersDoNotTrade) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    book.add_order(2, S, L, 101, 10);
    EXPECT_TRUE(book.last_trades().empty());
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.best_ask(), 101);
}

// ---------- matching ----------

TEST(OrderBook, FullFillAtMakerPrice) {
    OrderBook book;
    book.add_order(1, S, L, 100, 10);
    auto r = book.add_order(2, B, L, 105, 10);  // willing to pay more
    EXPECT_EQ(r.status, Status::Filled);
    ASSERT_EQ(book.last_trades().size(), 1u);
    const Trade& t = book.last_trades()[0];
    EXPECT_EQ(t.maker_id, 1u);
    EXPECT_EQ(t.taker_id, 2u);
    EXPECT_EQ(t.price, 100);  // price improvement goes to the taker
    EXPECT_EQ(t.qty, 10u);
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, PartialFillRestsRemainder) {
    OrderBook book;
    book.add_order(1, S, L, 100, 4);
    auto r = book.add_order(2, B, L, 100, 10);
    EXPECT_EQ(r.status, Status::PartiallyFilled);
    EXPECT_EQ(r.filled, 4u);
    EXPECT_EQ(r.remaining, 6u);
    EXPECT_EQ(book.best_bid(), 100);
    EXPECT_EQ(book.volume_at(B, 100), 6u);
    EXPECT_FALSE(book.best_ask().has_value());
}

TEST(OrderBook, PricePriorityBestPriceFirst) {
    OrderBook book;
    book.add_order(1, S, L, 102, 5);
    book.add_order(2, S, L, 101, 5);
    book.add_order(3, B, L, 102, 5);
    ASSERT_EQ(book.last_trades().size(), 1u);
    EXPECT_EQ(book.last_trades()[0].maker_id, 2u);
    EXPECT_EQ(book.last_trades()[0].price, 101);
}

TEST(OrderBook, TimePriorityFifoAtSamePrice) {
    OrderBook book;
    book.add_order(1, B, L, 100, 5);
    book.add_order(2, B, L, 100, 5);
    book.add_order(3, B, L, 100, 5);
    book.add_order(4, S, L, 100, 7);
    const auto& t = book.last_trades();
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].maker_id, 1u);
    EXPECT_EQ(t[0].qty, 5u);
    EXPECT_EQ(t[1].maker_id, 2u);
    EXPECT_EQ(t[1].qty, 2u);
    EXPECT_EQ(book.volume_at(B, 100), 8u);  // 3 left on #2, 5 on #3
}

TEST(OrderBook, SweepsMultipleLevelsUpToLimit) {
    OrderBook book;
    book.add_order(1, S, L, 100, 5);
    book.add_order(2, S, L, 101, 5);
    book.add_order(3, S, L, 103, 5);
    auto r = book.add_order(4, B, L, 102, 20);
    EXPECT_EQ(r.filled, 10u);
    EXPECT_EQ(r.remaining, 10u);
    EXPECT_EQ(book.best_bid(), 102);
    EXPECT_EQ(book.best_ask(), 103);  // stopped at the limit price
}

// ---------- market orders ----------

TEST(OrderBook, MarketOrderSweepsAnyPrice) {
    OrderBook book;
    book.add_order(1, B, L, 100, 5);
    book.add_order(2, B, L, 90, 5);
    auto r = book.add_order(3, S, M, 0, 8);
    EXPECT_EQ(r.status, Status::Filled);
    EXPECT_EQ(book.volume_at(B, 90), 2u);
}

TEST(OrderBook, MarketOrderRemainderIsDropped) {
    OrderBook book;
    book.add_order(1, S, L, 100, 3);
    auto r = book.add_order(2, B, M, 0, 10);
    EXPECT_EQ(r.status, Status::PartiallyFilled);
    EXPECT_EQ(r.filled, 3u);
    EXPECT_EQ(r.remaining, 0u);
    EXPECT_FALSE(book.best_bid().has_value());  // never rests
    EXPECT_FALSE(book.contains(2));
}

TEST(OrderBook, MarketOrderOnEmptyBookRejected) {
    OrderBook book;
    EXPECT_EQ(book.add_order(1, B, M, 0, 10).reason, RejectReason::NoLiquidity);
}

// ---------- cancel ----------

TEST(OrderBook, CancelRemovesOrderAndEmptyLevel) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    auto r = book.cancel_order(1);
    EXPECT_EQ(r.status, Status::Cancelled);
    EXPECT_EQ(r.remaining, 10u);
    EXPECT_FALSE(book.best_bid().has_value());
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, CancelMiddleOfQueuePreservesOthers) {
    OrderBook book;
    book.add_order(1, S, L, 100, 1);
    book.add_order(2, S, L, 100, 2);
    book.add_order(3, S, L, 100, 3);
    book.cancel_order(2);
    EXPECT_EQ(book.volume_at(S, 100), 4u);
    book.add_order(4, B, L, 100, 4);
    const auto& t = book.last_trades();
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0].maker_id, 1u);
    EXPECT_EQ(t[1].maker_id, 3u);
}

TEST(OrderBook, CancelUnknownOrFilledOrderRejected) {
    OrderBook book;
    EXPECT_EQ(book.cancel_order(42).reason, RejectReason::UnknownOrder);
    book.add_order(1, S, L, 100, 5);
    book.add_order(2, B, L, 100, 5);
    EXPECT_EQ(book.cancel_order(1).reason, RejectReason::UnknownOrder);
}

// ---------- modify ----------

TEST(OrderBook, ModifyReduceKeepsTimePriority) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    book.add_order(2, B, L, 100, 10);
    auto r = book.modify_order(1, 100, 4);
    EXPECT_EQ(r.status, Status::Modified);
    EXPECT_EQ(book.volume_at(B, 100), 14u);
    book.add_order(3, S, L, 100, 4);
    ASSERT_EQ(book.last_trades().size(), 1u);
    EXPECT_EQ(book.last_trades()[0].maker_id, 1u);  // still first in line
}

TEST(OrderBook, ModifyIncreaseLosesTimePriority) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    book.add_order(2, B, L, 100, 10);
    book.modify_order(1, 100, 15);
    book.add_order(3, S, L, 100, 5);
    ASSERT_EQ(book.last_trades().size(), 1u);
    EXPECT_EQ(book.last_trades()[0].maker_id, 2u);
}

TEST(OrderBook, ModifyPriceMovesLevel) {
    OrderBook book;
    book.add_order(1, B, L, 100, 10);
    book.modify_order(1, 98, 10);
    EXPECT_EQ(book.volume_at(B, 100), 0u);
    EXPECT_EQ(book.volume_at(B, 98), 10u);
    EXPECT_EQ(book.best_bid(), 98);
}

TEST(OrderBook, ModifyAcrossSpreadTrades) {
    OrderBook book;
    book.add_order(1, S, L, 101, 5);
    book.add_order(2, B, L, 100, 5);
    auto r = book.modify_order(2, 101, 5);
    EXPECT_EQ(r.status, Status::Filled);
    ASSERT_EQ(book.last_trades().size(), 1u);
    EXPECT_EQ(book.order_count(), 0u);
}

TEST(OrderBook, ModifyUnknownRejected) {
    OrderBook book;
    EXPECT_EQ(book.modify_order(9, 100, 1).reason, RejectReason::UnknownOrder);
}

// ---------- snapshots ----------

TEST(OrderBook, DepthIsSortedBestFirst) {
    OrderBook book;
    book.add_order(1, B, L, 99, 1);
    book.add_order(2, B, L, 101, 2);
    book.add_order(3, B, L, 100, 3);
    book.add_order(4, B, L, 100, 4);
    auto d = book.depth(B, 2);
    ASSERT_EQ(d.size(), 2u);
    EXPECT_EQ(d[0].price, 101);
    EXPECT_EQ(d[1].price, 100);
    EXPECT_EQ(d[1].qty, 7u);
    EXPECT_EQ(d[1].orders, 2u);
}
