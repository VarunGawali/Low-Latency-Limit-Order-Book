#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "lob/messages.hpp"
#include "lob/order_book.hpp"
#include "lob/timing.hpp"

namespace lob {

// Runs one OrderBook on one thread. Commands arrive through an inbound ring,
// results leave through an outbound ring:
//
//   gateway ──SpscRing<Command>──▶ MatchingEngine ──SpscRing<Event>──▶ publisher
//
// The book is touched by exactly one thread, so the matching logic needs no
// locks. The rings are the only synchronization, and each has exactly one
// producer and one consumer.
//
// process() holds the logic and emits events through a callback, so it can be
// tested single-threaded. run() is the thread loop that connects it to rings.
class MatchingEngine {
public:
    // Chosen by sweeping bench/bench_order_book.cpp --prefetch=N (see README).
    static constexpr std::size_t kDefaultPrefetchDistance = 2;

    // publish_levels: also emit a Level event for every price level a command
    // changes (market data). Off by default, so pure matching benchmarks don't
    // pay for it.
    explicit MatchingEngine(const BookConfig& cfg = {}, bool publish_levels = false)
        : book_(cfg), publish_levels_(publish_levels) {
        touched_.reserve(64);
    }

    // Apply one command and emit its events in this order: zero or more Trade
    // events, zero or more Level events (if enabled), then exactly one Exec.
    template <class Emit>
    void process(const Command& c, Emit&& emit) {
        const std::uint64_t t_in = timing::rdtsc();

        // Market data: a cancel/modify changes the level the order sat at
        // before, so record it before the book forgets it.
        touched_.clear();
        if (publish_levels_ && c.type != CommandType::New) {
            Side s;
            Price p;
            if (book_.locate(c.id, s, p)) touch(s, p);
        }

        ExecResult r;
        switch (c.type) {
            case CommandType::New:    r = book_.add_order(c.id, c.side, c.otype, c.price, c.qty); break;
            case CommandType::Cancel: r = book_.cancel_order(c.id); break;
            case CommandType::Modify: r = book_.modify_order(c.id, c.price, c.qty); break;
        }

        for (const Trade& t : book_.last_trades()) {
            Event e;
            e.type     = EventType::Trade;
            e.side     = t.taker_side;
            e.qty      = t.qty;
            e.id       = t.taker_id;
            e.maker_id = t.maker_id;
            e.price    = t.price;
            e.seq      = next_seq_++;
            emit(e);
            if (publish_levels_) touch(opposite(t.taker_side), t.price);  // maker's level shrank
        }

        if (publish_levels_) {
            Side s;
            Price p;
            if (book_.locate(c.id, s, p)) touch(s, p);  // where the order rests now (new or moved)
            for (const auto& [side, price] : touched_) {
                const LevelView v = book_.level(side, price);
                Event l;
                l.type      = EventType::Level;
                l.side      = side;
                l.price     = price;
                l.qty       = v.qty;
                l.remaining = v.orders;
                l.seq       = next_seq_++;
                emit(l);
            }
        }

        Event x;
        x.type         = EventType::Exec;
        x.status       = r.status;
        x.reason       = r.reason;
        x.side         = c.side;
        x.cmd          = c.type;
        x.user_ref     = c.user_ref;
        x.qty          = r.filled;
        x.remaining    = r.remaining;
        x.id           = c.id;
        x.seq          = next_seq_++;
        x.t_client     = c.t_client;
        x.t_engine_in  = t_in;
        x.t_engine_out = timing::rdtsc();
        emit(x);
        ++processed_;
    }

    // Thread loop. Spins on the inbound ring until `stop` is set and the ring
    // is drained. If the outbound ring is full the engine waits for the
    // publisher (backpressure). It never drops events.
    template <class InRing, class OutRing>
    void run(InRing& in, OutRing& out, const std::atomic<bool>& stop) {
        auto emit = [&out](const Event& e) {
            while (!out.try_push(e)) {
            }
        };
        Command c;
        for (;;) {
            if (!in.try_pop(c)) {
                if (!stop.load(std::memory_order_acquire)) continue;
                // stop was set after the producer's last push (release/acquire),
                // so one more pop is enough to catch anything still in the ring.
                if (!in.try_pop(c)) break;
            }
            if constexpr (requires { in.peek(0); }) {
                if (prefetch_distance_ != 0) prefetch_upcoming(in);
            }
            process(c, emit);
        }
    }

    // How many commands ahead run() prefetches (0 = off). Only matters when
    // commands queue up: with an empty ring there is nothing to look ahead at.
    void set_prefetch_distance(std::size_t d) noexcept { prefetch_distance_ = d; }
    std::size_t prefetch_distance() const noexcept { return prefetch_distance_; }

    // Prefetch hints for commands queued behind the current one: a two-stage
    // pipeline (see OrderIdMap). At 2d ahead, start loading the command's
    // id-table slot. At d ahead that slot is cached, so read it and start
    // loading the resting Order (cancel/modify) or the target level (new).
    // By the time a command is processed, its memory is (ideally) in L1.
    template <class InRing>
    void prefetch_upcoming(const InRing& in) const noexcept {
        const std::size_t d = prefetch_distance_;
        if (const Command* far = in.peek(2 * d - 1)) book_.prefetch_id(far->id);
        if (const Command* near = in.peek(d - 1)) {
            if (near->type == CommandType::New) book_.prefetch_level(near->side, near->price);
            else book_.prefetch_order(near->id);
        }
    }

    const OrderBook& book() const noexcept { return book_; }
    std::uint64_t processed() const noexcept { return processed_; }

private:
    void touch(Side s, Price p) {
        for (const auto& [ts, tp] : touched_) {
            if (ts == s && tp == p) return;  // each level reported once per command
        }
        touched_.emplace_back(s, p);
    }

    OrderBook book_;
    bool publish_levels_;
    std::size_t prefetch_distance_ = kDefaultPrefetchDistance;
    std::vector<std::pair<Side, Price>> touched_;  // levels changed by the current command
    std::uint64_t next_seq_ = 0;
    std::uint64_t processed_ = 0;
};

}  // namespace lob
