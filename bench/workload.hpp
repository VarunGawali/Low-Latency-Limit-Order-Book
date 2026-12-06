#pragma once

// Shared synthetic order flow for the benchmarks. Deterministic for a given
// seed, so every benchmark (and every version being compared) replays exactly
// the same messages.
//
// Mix: 55% passive limit adds clustered around a mid price (normal, sd 15
// ticks), 35% cancels of random live orders (some already filled, which get
// rejected), 10% aggressive limit orders crossing 5 ticks through mid.

#include <cstdint>
#include <cstdlib>
#include <random>
#include <vector>

#include "lob/messages.hpp"
#include "lob/types.hpp"

namespace bench {

using lob::OrderId;
using lob::Price;
using lob::Quantity;
using lob::Side;

enum class Op : std::uint8_t { Add, Cancel, Aggress };

struct Msg {
    Op       op;
    OrderId  id;
    Side     side;
    Price    price;
    Quantity qty;
};

inline std::vector<Msg> generate(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> pct(0, 99);
    std::normal_distribution<double> offset(0.0, 15.0);  // ticks from mid
    std::uniform_int_distribution<Quantity> qty(1, 500);

    constexpr Price mid = 100'000;
    std::vector<Msg> msgs;
    msgs.reserve(n);
    std::vector<OrderId> live;
    live.reserve(n);
    OrderId next_id = 1;

    for (std::size_t i = 0; i < n; ++i) {
        const int r = pct(rng);
        if (r < 55 || live.empty()) {
            // passive add: buys below mid, sells above
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price off = 1 + static_cast<Price>(std::abs(offset(rng)));
            const Price px = side == Side::Buy ? mid - off : mid + off;
            msgs.push_back({Op::Add, next_id, side, px, qty(rng)});
            live.push_back(next_id++);
        } else if (r < 90) {
            // cancel a random (possibly already filled) live order
            std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
            const std::size_t k = pick(rng);
            msgs.push_back({Op::Cancel, live[k], Side::Buy, 0, 0});
            live[k] = live.back();
            live.pop_back();
        } else {
            // aggressive limit order crossing a few ticks
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price px = side == Side::Buy ? mid + 5 : mid - 5;
            msgs.push_back({Op::Aggress, next_id++, side, px, qty(rng)});
        }
    }
    return msgs;
}

inline lob::Command to_command(const Msg& m) {
    lob::Command c;
    c.type  = m.op == Op::Cancel ? lob::CommandType::Cancel : lob::CommandType::New;
    c.side  = m.side;
    c.otype = lob::OrderType::Limit;
    c.qty   = m.qty;
    c.id    = m.id;
    c.price = m.price;
    return c;
}

}  // namespace bench
