#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "lob/events.hpp"
#include "lob/object_pool.hpp"
#include "lob/order.hpp"
#include "lob/order_id_map.hpp"
#include "lob/types.hpp"

namespace lob {

// Single-instrument limit order book with price-time priority matching.
//
// v1 design:
//   - bids/asks: std::map<Price, PriceLevel>, best price at begin()
//   - orders live in a fixed-capacity ObjectPool (allocated once at startup)
//   - order lookup: OrderIdMap, an open-addressing table sized up front, so
//     no rehashing and no per-order heap allocation
//   - trades from the most recent call go into a reused vector (no per-call
//     allocation after warm-up)
//
// Capacity is fixed at construction. When the book holds max_orders resting
// orders, new orders are rejected with RejectReason::BookFull (a pre-trade
// capacity check, like an exchange's per-session order limit).
//
// Not thread-safe by design: the intended architecture runs one matching
// thread per book, fed through an SPSC queue (see README roadmap).
class OrderBook {
public:
    static constexpr std::size_t kDefaultCapacity = std::size_t{1} << 16;

    explicit OrderBook(std::size_t max_orders = kDefaultCapacity) : pool_(max_orders), ids_(max_orders) {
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

private:
    using Bids = std::map<Price, PriceLevel, std::greater<Price>>;
    using Asks = std::map<Price, PriceLevel, std::less<Price>>;

    template <class Levels, class Crosses>
    Quantity match(OrderId taker, Side taker_side, Quantity qty, Levels& book, Crosses crosses);

    void rest(OrderId id, Side side, Price price, Quantity qty);
    void unlink(Order& o);
    void release(Order* o);

    Bids bids_;
    Asks asks_;
    ObjectPool<Order> pool_;
    OrderIdMap ids_;
    std::vector<Trade> trades_;
    SeqNum next_seq_ = 0;
};

}  // namespace lob
