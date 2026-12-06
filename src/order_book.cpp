#include "lob/order_book.hpp"

#include <algorithm>

namespace lob {

namespace {

ExecResult reject(RejectReason r) { return {Status::Rejected, r, 0, 0}; }

template <class Levels>
std::vector<LevelView> collect_depth(const Levels& levels, std::size_t max_levels) {
    std::vector<LevelView> out;
    out.reserve(std::min(max_levels, levels.size()));
    for (const auto& [price, lvl] : levels) {
        if (out.size() == max_levels) break;
        out.push_back({price, lvl.total_qty, lvl.count});
    }
    return out;
}

}  // namespace

// Walk the opposite side from the best price outward, filling against the
// oldest order at each level first. Returns the quantity left unfilled.
template <class Levels, class Crosses>
Quantity OrderBook::match(OrderId taker, Side taker_side, Quantity qty, Levels& book, Crosses crosses) {
    while (qty > 0 && !book.empty()) {
        auto level_it = book.begin();
        PriceLevel& lvl = level_it->second;
        if (!crosses(lvl.price)) break;

        while (qty > 0 && !lvl.empty()) {
            Order* maker = lvl.head;
            const Quantity fill = std::min(qty, maker->qty);
            trades_.push_back({maker->id, taker, lvl.price, fill, taker_side});

            qty           -= fill;
            maker->qty    -= fill;
            lvl.total_qty -= fill;

            if (maker->qty == 0) {
                lvl.remove(maker);
                release(maker);
            }
        }
        if (lvl.empty()) book.erase(level_it);
    }
    return qty;
}

ExecResult OrderBook::add_order(OrderId id, Side side, OrderType type, Price price, Quantity qty) {
    trades_.clear();

    if (id == OrderIdMap::kEmpty) return reject(RejectReason::InvalidId);
    if (qty == 0) return reject(RejectReason::InvalidQuantity);
    if (type == OrderType::Limit && price <= 0) return reject(RejectReason::InvalidPrice);
    if (ids_.find(id) != nullptr) return reject(RejectReason::DuplicateId);
    // Conservative capacity check: done before matching, so a full book
    // rejects even orders that would have filled completely.
    if (type == OrderType::Limit && pool_.available() == 0) return reject(RejectReason::BookFull);

    const bool is_market = type == OrderType::Market;
    Quantity remaining;
    if (side == Side::Buy) {
        remaining = match(id, side, qty, asks_, [&](Price p) { return is_market || p <= price; });
    } else {
        remaining = match(id, side, qty, bids_, [&](Price p) { return is_market || p >= price; });
    }
    const Quantity filled = qty - remaining;

    if (remaining == 0) return {Status::Filled, RejectReason::None, filled, 0};

    if (is_market) {
        // IOC semantics: the unfilled remainder is dropped, never rested.
        if (filled == 0) return reject(RejectReason::NoLiquidity);
        return {Status::PartiallyFilled, RejectReason::None, filled, 0};
    }

    rest(id, side, price, remaining);
    return {filled ? Status::PartiallyFilled : Status::Accepted, RejectReason::None, filled, remaining};
}

ExecResult OrderBook::cancel_order(OrderId id) {
    trades_.clear();

    Order* o = ids_.find(id);
    if (o == nullptr) return reject(RejectReason::UnknownOrder);

    const Quantity open_qty = o->qty;
    unlink(*o);
    release(o);
    return {Status::Cancelled, RejectReason::None, 0, open_qty};
}

ExecResult OrderBook::modify_order(OrderId id, Price new_price, Quantity new_qty) {
    trades_.clear();

    Order* found = ids_.find(id);
    if (found == nullptr) return reject(RejectReason::UnknownOrder);
    if (new_qty == 0) return reject(RejectReason::InvalidQuantity);  // use cancel_order instead
    if (new_price <= 0) return reject(RejectReason::InvalidPrice);

    Order& o = *found;

    // Fast path: pure size reduction keeps the order's place in the queue.
    if (new_price == o.price && new_qty <= o.qty) {
        o.level->total_qty -= (o.qty - new_qty);
        o.qty = new_qty;
        return {Status::Modified, RejectReason::None, 0, new_qty};
    }

    // Cancel + replace: goes to the back of the queue at the new price.
    const Side side = o.side;
    unlink(o);
    release(found);
    return add_order(id, side, OrderType::Limit, new_price, new_qty);
}

void OrderBook::rest(OrderId id, Side side, Price price, Quantity qty) {
    Order* slot = pool_.allocate();  // non-null: checked in add_order
    *slot = Order{id, side, price, qty, next_seq_++, nullptr, nullptr, nullptr};
    ids_.insert(id, slot);
    Order& o = *slot;

    auto place = [&](auto& levels) {
        auto [lvl_it, inserted] = levels.try_emplace(price);
        if (inserted) lvl_it->second.price = price;
        lvl_it->second.push_back(&o);
    };
    if (side == Side::Buy) place(bids_); else place(asks_);
}

void OrderBook::release(Order* o) {
    ids_.erase(o->id);
    pool_.deallocate(o);
}

void OrderBook::unlink(Order& o) {
    PriceLevel* lvl = o.level;
    lvl->remove(&o);
    if (lvl->empty()) {
        if (o.side == Side::Buy) bids_.erase(o.price); else asks_.erase(o.price);
    }
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    if (side == Side::Buy) {
        auto it = bids_.find(price);
        return it == bids_.end() ? 0 : it->second.total_qty;
    }
    auto it = asks_.find(price);
    return it == asks_.end() ? 0 : it->second.total_qty;
}

std::vector<LevelView> OrderBook::depth(Side side, std::size_t max_levels) const {
    return side == Side::Buy ? collect_depth(bids_, max_levels) : collect_depth(asks_, max_levels);
}

}  // namespace lob
