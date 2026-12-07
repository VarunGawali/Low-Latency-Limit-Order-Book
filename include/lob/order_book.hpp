#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "lob/book_side.hpp"
#include "lob/events.hpp"
#include "lob/object_pool.hpp"
#include "lob/order.hpp"
#include "lob/order_id_map.hpp"
#include "lob/types.hpp"

namespace lob {

// Single-instrument limit order book with price-time priority matching.
//
// v2 design:
//   - bids/asks: BookSide, a flat array with one PriceLevel per tick in a fixed
//     price band, plus a bitmap of non-empty levels to find the next best price
//   - orders live in a fixed-capacity ObjectPool (allocated once at startup)
//   - order lookup: OrderIdMap, an open-addressing table sized up front, so
//     no rehashing and no per-order heap allocation
//   - trades from the most recent call go into a reused vector (no per-call
//     allocation after warm-up)
//
// Capacity and price band are fixed at construction. Limit prices outside
// [min_price, max_price] are rejected with InvalidPrice. When the book holds
// max_orders resting orders, new orders are rejected with BookFull (a
// pre-trade capacity check, like an exchange's per-session order limit).
//
// Not thread-safe by design: the intended architecture runs one matching
// thread per book, fed through an SPSC queue (see README roadmap).
struct BookConfig {
    Price       min_price  = 1;
    Price       max_price  = Price{1} << 17;       // 131,072 ticks per side (4 MB)
    std::size_t max_orders = std::size_t{1} << 16;
};

class OrderBook {
public:
    explicit OrderBook(const BookConfig& cfg = {})
        : bids_(Side::Buy, cfg.min_price, cfg.max_price),
          asks_(Side::Sell, cfg.min_price, cfg.max_price),
          pool_(cfg.max_orders),
          ids_(cfg.max_orders) {
        trades_.reserve(64);
    }

    ExecResult add_order(OrderId id, Side side, OrderType type, Price price, Quantity qty);
    ExecResult cancel_order(OrderId id);

    // Same price and qty <= current: reduce in place, keep time priority.
    // Anything else (price change or qty increase): cancel + replace, which
    // loses priority and may cross the spread and trade immediately.
    ExecResult modify_order(OrderId id, Price new_price, Quantity new_qty);

    // Trades produced by the most recent add/modify call.
    const std::vector<Trade>& last_trades() const noexcept { return trades_; }

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;
    Quantity volume_at(Side side, Price price) const;
    std::vector<LevelView> depth(Side side, std::size_t max_levels) const;
    std::size_t order_count() const noexcept { return ids_.size(); }
    std::size_t capacity() const noexcept { return pool_.capacity(); }
    bool contains(OrderId id) const noexcept { return ids_.find(id) != nullptr; }

    // Where a resting order sits, for market-data bookkeeping. False if unknown.
    bool locate(OrderId id, Side& side, Price& price) const noexcept {
        const Order* o = ids_.find(id);
        if (o == nullptr) return false;
        side = o->side;
        price = o->price;
        return true;
    }

    // Aggregate state of one price level (qty 0 / orders 0 if empty or out of band).
    LevelView level(Side side, Price price) const noexcept {
        const BookSide& b = side == Side::Buy ? bids_ : asks_;
        if (!b.in_band(price)) return {price, 0, 0};
        const PriceLevel& l = b.at(price);
        return {price, l.total_qty, l.count};
    }

private:
    template <class Crosses>
    Quantity match(OrderId taker, Side taker_side, Quantity qty, BookSide& book, Crosses crosses);

    BookSide& side_of(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }

    void rest(OrderId id, Side side, Price price, Quantity qty);
    void unlink(Order& o);
    void release(Order* o);

    BookSide bids_;
    BookSide asks_;
    ObjectPool<Order> pool_;
    OrderIdMap ids_;
    std::vector<Trade> trades_;
    SeqNum next_seq_ = 0;
};

}  // namespace lob
