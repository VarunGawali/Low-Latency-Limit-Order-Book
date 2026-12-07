#include "lob/order_book.hpp"

#include <algorithm>

namespace lob {

namespace {

ExecResult reject(RejectReason r) { return {Status::Rejected, r, 0, 0}; }

}  // namespace

// Walk the opposite side from the best price outward, filling against the
// oldest order at each level first. Returns the quantity left unfilled.
template <class Crosses>
Quantity OrderBook::match(OrderId taker, Side taker_side, Quantity qty, BookSide& book, Crosses crosses) {
    Order* const base = orders();
    while (qty > 0 && !book.empty()) {
        PriceLevel& lvl = book.best_level();
        const Price px = book.best_price();
        if (!crosses(px)) break;

        while (qty > 0 && !lvl.empty()) {
            const OrderIdx mi = lvl.head;
            Order* maker = base + mi;
            const Quantity fill = std::min(qty, maker->qty);
            trades_.push_back({maker->id, taker, px, fill, taker_side});

            qty           -= fill;
            maker->qty    -= fill;
            lvl.total_qty -= fill;

            if (maker->qty == 0) {
                lvl.remove(base, mi);
                release(maker);
            }
        }
        if (lvl.empty()) book.level_deactivated(px);
    }
    return qty;
}

ExecResult OrderBook::add_order(OrderId id, Side side, OrderType type, Price price, Quantity qty) {
    trades_.clear();

    if (id == OrderIdMap::kEmpty) return reject(RejectReason::InvalidId);
    if (qty == 0) return reject(RejectReason::InvalidQuantity);
    if (type == OrderType::Limit && !bids_.in_band(price)) return reject(RejectReason::InvalidPrice);
    if (ids_.find(id) != kNil) return reject(RejectReason::DuplicateId);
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

    Order* o = find_order(id);
    if (o == nullptr) return reject(RejectReason::UnknownOrder);

    const Quantity open_qty = o->qty;
    unlink(*o);
    release(o);
    return {Status::Cancelled, RejectReason::None, 0, open_qty};
}

ExecResult OrderBook::modify_order(OrderId id, Price new_price, Quantity new_qty) {
    trades_.clear();

    Order* found = find_order(id);
    if (found == nullptr) return reject(RejectReason::UnknownOrder);
    if (new_qty == 0) return reject(RejectReason::InvalidQuantity);  // use cancel_order instead
    // Validate before touching the book: a rejected modify must leave the
    // original order resting untouched.
    if (!bids_.in_band(new_price)) return reject(RejectReason::InvalidPrice);

    Order& o = *found;

    // Fast path: pure size reduction keeps the order's place in the queue.
    if (new_price == o.price && new_qty <= o.qty) {
        side_of(o.side).at(o.price).total_qty -= (o.qty - new_qty);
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
    Order* o = pool_.allocate();  // non-null: checked in add_order
    o->id    = id;
    o->price = price;
    o->qty   = qty;
    o->side  = side;
    ids_.insert(id, pool_.index_of(o));  // after o->id is written

    BookSide& book = side_of(side);
    PriceLevel& lvl = book.at(price);
    const bool was_empty = lvl.empty();
    lvl.push_back(orders(), pool_.index_of(o));  // sets prev/next
    if (was_empty) book.level_activated(price);
}

void OrderBook::release(Order* o) {
    ids_.erase(o->id);
    pool_.deallocate(o);
}

// The level is found from side + price (an array index), not a stored pointer:
// that is what lets Order fit in 32 bytes.
void OrderBook::unlink(Order& o) {
    BookSide& book = side_of(o.side);
    PriceLevel& lvl = book.at(o.price);
    lvl.remove(orders(), pool_.index_of(&o));
    if (lvl.empty()) book.level_deactivated(o.price);
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.best_price();
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.best_price();
}

Quantity OrderBook::volume_at(Side side, Price price) const {
    const BookSide& book = side == Side::Buy ? bids_ : asks_;
    return book.in_band(price) ? book.at(price).total_qty : 0;
}

std::vector<LevelView> OrderBook::depth(Side side, std::size_t max_levels) const {
    std::vector<LevelView> out;
    const BookSide& book = side == Side::Buy ? bids_ : asks_;
    book.for_each_level(max_levels, [&](Price price, const PriceLevel& lvl) {
        out.push_back({price, lvl.total_qty, lvl.count});
    });
    return out;
}

}  // namespace lob
