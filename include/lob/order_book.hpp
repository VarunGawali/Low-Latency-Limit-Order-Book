#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "lob/events.hpp"
#include "lob/order.hpp"
#include "lob/types.hpp"

namespace lob {

// Single-instrument limit order book with price-time priority matching.
//
// v0 design (baseline to benchmark against before optimizing):
//   - bids/asks: std::map<Price, PriceLevel>, best price at begin()
//   - order lookup: std::unordered_map<OrderId, Order> (node-based, so Order*
//     stays valid while the order lives)
//   - trades from the most recent call go into a reused vector (no per-call
//     allocation after warm-up)
//
// Not thread-safe by design: the intended architecture runs one matching
// thread per book, fed through an SPSC queue (see README roadmap).
class OrderBook {
public:
    OrderBook() { trades_.reserve(64); }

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
    std::size_t order_count() const noexcept { return orders_.size(); }
    bool contains(OrderId id) const { return orders_.count(id) != 0; }

private:
    using Bids = std::map<Price, PriceLevel, std::greater<Price>>;
    using Asks = std::map<Price, PriceLevel, std::less<Price>>;

    template <class Levels, class Crosses>
    Quantity match(OrderId taker, Side taker_side, Quantity qty, Levels& book, Crosses crosses);

    void rest(OrderId id, Side side, Price price, Quantity qty);
    void unlink(Order& o);

    Bids bids_;
    Asks asks_;
    std::unordered_map<OrderId, Order> orders_;
    std::vector<Trade> trades_;
    SeqNum next_seq_ = 0;
};

}  // namespace lob
