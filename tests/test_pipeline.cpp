#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/spsc_ring.hpp"

using namespace lob;

namespace {

Command new_order(OrderId id, Side side, Price px, Quantity qty, OrderType t = OrderType::Limit) {
    Command c;
    c.type = CommandType::New;
    c.id = id;
    c.side = side;
    c.price = px;
    c.qty = qty;
    c.otype = t;
    return c;
}

Command cancel(OrderId id) {
    Command c;
    c.type = CommandType::Cancel;
    c.id = id;
    return c;
}

Command modify(OrderId id, Price px, Quantity qty) {
    Command c;
    c.type = CommandType::Modify;
    c.id = id;
    c.price = px;
    c.qty = qty;
    return c;
}

struct Collector {
    std::vector<Event> events;
    void operator()(const Event& e) { events.push_back(e); }
};

// Everything except the latency timestamps, which differ between runs.
bool same_event(const Event& a, const Event& b) {
    return a.type == b.type && a.status == b.status && a.reason == b.reason && a.side == b.side && a.qty == b.qty &&
           a.remaining == b.remaining && a.id == b.id && a.maker_id == b.maker_id && a.price == b.price &&
           a.seq == b.seq;
}

}  // namespace

// ---------- single-threaded engine semantics ----------

TEST(MatchingEngine, RestingOrderEmitsSingleAcceptedExec) {
    MatchingEngine eng;
    Collector out;
    eng.process(new_order(1, Side::Buy, 100, 10), std::ref(out));
    ASSERT_EQ(out.events.size(), 1u);
    const Event& e = out.events[0];
    EXPECT_EQ(e.type, EventType::Exec);
    EXPECT_EQ(e.status, Status::Accepted);
    EXPECT_EQ(e.id, 1u);
    EXPECT_EQ(e.remaining, 10u);
}

TEST(MatchingEngine, CrossingEmitsTradesBeforeExecWithIncreasingSeq) {
    MatchingEngine eng;
    Collector out;
    eng.process(new_order(1, Side::Sell, 100, 3), std::ref(out));
    eng.process(new_order(2, Side::Sell, 101, 3), std::ref(out));
    out.events.clear();
    eng.process(new_order(3, Side::Buy, 101, 5), std::ref(out));

    ASSERT_EQ(out.events.size(), 3u);
    EXPECT_EQ(out.events[0].type, EventType::Trade);
    EXPECT_EQ(out.events[0].maker_id, 1u);
    EXPECT_EQ(out.events[0].price, 100);
    EXPECT_EQ(out.events[0].qty, 3u);
    EXPECT_EQ(out.events[1].type, EventType::Trade);
    EXPECT_EQ(out.events[1].maker_id, 2u);
    EXPECT_EQ(out.events[1].qty, 2u);
    EXPECT_EQ(out.events[2].type, EventType::Exec);
    EXPECT_EQ(out.events[2].status, Status::Filled);
    EXPECT_EQ(out.events[2].qty, 5u);
    EXPECT_LT(out.events[0].seq, out.events[1].seq);
    EXPECT_LT(out.events[1].seq, out.events[2].seq);
}

TEST(MatchingEngine, CancelAndModifyCommands) {
    MatchingEngine eng;
    Collector out;
    eng.process(new_order(1, Side::Buy, 100, 10), std::ref(out));
    eng.process(modify(1, 100, 4), std::ref(out));
    eng.process(cancel(1), std::ref(out));
    eng.process(cancel(1), std::ref(out));
    ASSERT_EQ(out.events.size(), 4u);
    EXPECT_EQ(out.events[1].status, Status::Modified);
    EXPECT_EQ(out.events[2].status, Status::Cancelled);
    EXPECT_EQ(out.events[2].remaining, 4u);
    EXPECT_EQ(out.events[3].reason, RejectReason::UnknownOrder);
    EXPECT_EQ(eng.processed(), 4u);
}

TEST(MatchingEngine, StampsLatencyTimestampsInOrder) {
    MatchingEngine eng;
    Collector out;
    Command c = new_order(1, Side::Buy, 100, 1);
    c.t_client = timing::rdtsc();
    eng.process(c, std::ref(out));
    const Event& e = out.events.back();
    EXPECT_EQ(e.t_client, c.t_client);
    EXPECT_LE(e.t_client, e.t_engine_in);
    EXPECT_LE(e.t_engine_in, e.t_engine_out);
}

// ---------- threaded pipeline ----------

// Runs gateway -> engine thread -> publisher thread through real SpscRings and
// checks the published event stream is identical to processing the same
// commands single-threaded. Small rings force constant backpressure on both
// hops, including the engine blocking on a full outbound ring.
TEST(Pipeline, ThreadedOutputMatchesSingleThreadedReference) {
    std::mt19937_64 rng(5);
    std::vector<Command> cmds;
    OrderId next = 1;
    for (int i = 0; i < 200'000; ++i) {
        const int r = static_cast<int>(rng() % 100);
        const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
        const Price px = 1000 + static_cast<Price>(rng() % 21) - 10;
        const Quantity q = 1 + static_cast<Quantity>(rng() % 20);
        if (r < 60 || next == 1) cmds.push_back(new_order(next++, side, px, q));
        else if (r < 85) cmds.push_back(cancel(1 + rng() % (next - 1)));
        else if (r < 95) cmds.push_back(modify(1 + rng() % (next - 1), px, q));
        else cmds.push_back(new_order(next++, side, 0, q, OrderType::Market));
    }

    MatchingEngine ref;
    Collector expected;
    for (const auto& c : cmds) ref.process(c, std::ref(expected));

    auto in = std::make_unique<SpscRing<Command, 64>>();
    auto out = std::make_unique<SpscRing<Event, 64>>();
    MatchingEngine eng;
    std::atomic<bool> stop{false};
    std::vector<Event> got;
    got.reserve(expected.events.size());

    std::thread engine_thread([&] { eng.run(*in, *out, stop); });
    std::thread publisher([&] {
        Event e;
        while (got.size() < expected.events.size()) {
            if (out->try_pop(e)) got.push_back(e);
        }
    });
    for (const auto& c : cmds) {
        while (!in->try_push(c)) {
        }
    }
    stop.store(true, std::memory_order_release);
    engine_thread.join();
    publisher.join();

    EXPECT_EQ(eng.processed(), cmds.size());
    ASSERT_EQ(got.size(), expected.events.size());
    for (std::size_t i = 0; i < got.size(); ++i) {
        ASSERT_TRUE(same_event(got[i], expected.events[i])) << "first mismatch at event " << i;
    }
    Event extra;
    EXPECT_FALSE(out->try_pop(extra));  // nothing beyond the expected stream
}

TEST(Pipeline, EngineStopsWhenStoppedWithEmptyRing) {
    SpscRing<Command, 8> in;
    SpscRing<Event, 8> out;
    MatchingEngine eng;
    std::atomic<bool> stop{true};
    eng.run(in, out, stop);  // must return immediately
    EXPECT_EQ(eng.processed(), 0u);
}

// With the whole command stream queued up front, run() can look the full
// prefetch distance ahead on every command. Prefetching is only a hint, so the
// output must match the single-threaded reference exactly, at any distance.
TEST(Pipeline, PrefetchDistanceDoesNotChangeOutput) {
    std::mt19937_64 rng(9);
    std::vector<Command> cmds;
    OrderId next = 1;
    for (int i = 0; i < 3000; ++i) {
        const int r = static_cast<int>(rng() % 100);
        const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
        const Price px = 1000 + static_cast<Price>(rng() % 21) - 10;
        const Quantity q = 1 + static_cast<Quantity>(rng() % 20);
        if (r < 55 || next == 1) cmds.push_back(new_order(next++, side, px, q));
        else if (r < 80) cmds.push_back(cancel(1 + rng() % (next - 1)));
        else if (r < 95) cmds.push_back(modify(1 + rng() % (next - 1), px, q));
        else cmds.push_back(new_order(next++, side, 0, q, OrderType::Market));
    }
    cmds.push_back(cancel(999'999));          // unknown id
    cmds.push_back(new_order(next, Side::Buy, 5'000'000, 1));  // out of band price

    MatchingEngine ref;
    Collector expected;
    for (const auto& c : cmds) ref.process(c, std::ref(expected));

    for (std::size_t d : {0u, 1u, 4u, 16u, 5000u}) {
        auto in = std::make_unique<SpscRing<Command, 4096>>();
        auto out = std::make_unique<SpscRing<Event, 16384>>();
        for (const auto& c : cmds) ASSERT_TRUE(in->try_push(c));
        MatchingEngine eng;
        eng.set_prefetch_distance(d);
        std::atomic<bool> stop{true};
        eng.run(*in, *out, stop);  // drains the ring, then returns

        Event e;
        std::size_t i = 0;
        while (out->try_pop(e)) {
            ASSERT_LT(i, expected.events.size());
            ASSERT_TRUE(same_event(e, expected.events[i])) << "distance " << d << ", event " << i;
            ++i;
        }
        EXPECT_EQ(i, expected.events.size()) << "distance " << d;
    }
}
