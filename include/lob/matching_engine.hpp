#pragma once

#include <atomic>
#include <cstdint>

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
    explicit MatchingEngine(const BookConfig& cfg = {}) : book_(cfg) {}

    // Apply one command and emit its events: zero or more Trade events, then
    // exactly one Exec event.
    template <class Emit>
    void process(const Command& c, Emit&& emit) {
        const std::uint64_t t_in = timing::rdtsc();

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
            process(c, emit);
        }
    }

    const OrderBook& book() const noexcept { return book_; }
    std::uint64_t processed() const noexcept { return processed_; }

private:
    OrderBook book_;
    std::uint64_t next_seq_ = 0;
    std::uint64_t processed_ = 0;
};

}  // namespace lob
