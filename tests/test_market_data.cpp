#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/net/client.hpp"
#include "lob/net/gateway.hpp"

using namespace lob;
using namespace lob::net;

namespace {

NetInit g_md_net;
constexpr int kTimeoutMs = 3000;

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

struct Sink {
    std::vector<Event> all;
    void operator()(const Event& e) { all.push_back(e); }
    std::vector<Event> levels() const {
        std::vector<Event> out;
        for (const auto& e : all) {
            if (e.type == EventType::Level) out.push_back(e);
        }
        return out;
    }
};

void expect_level(const Event& e, Side side, Price px, Quantity qty, std::uint32_t orders) {
    EXPECT_EQ(e.type, EventType::Level);
    EXPECT_EQ(e.side, side);
    EXPECT_EQ(e.price, px);
    EXPECT_EQ(e.qty, qty);
    EXPECT_EQ(e.remaining, orders);
}

}  // namespace

// ---------- engine Level events ----------

TEST(EngineLevels, DisabledByDefault) {
    MatchingEngine eng;
    Sink s;
    eng.process(new_order(1, Side::Buy, 100, 10), std::ref(s));
    EXPECT_TRUE(s.levels().empty());
}

TEST(EngineLevels, RestingOrderUpdatesItsLevelBeforeExec) {
    MatchingEngine eng({}, true);
    Sink s;
    eng.process(new_order(1, Side::Buy, 100, 10), std::ref(s));
    ASSERT_EQ(s.all.size(), 2u);
    expect_level(s.all[0], Side::Buy, 100, 10, 1);
    EXPECT_EQ(s.all[1].type, EventType::Exec);  // Exec is always last
    EXPECT_LT(s.all[0].seq, s.all[1].seq);
}

TEST(EngineLevels, PartialCrossShrinksMakerLevel) {
    MatchingEngine eng({}, true);
    Sink s;
    eng.process(new_order(1, Side::Sell, 100, 10), std::ref(s));
    s.all.clear();
    eng.process(new_order(2, Side::Buy, 100, 4), std::ref(s));
    ASSERT_EQ(s.all.size(), 3u);
    EXPECT_EQ(s.all[0].type, EventType::Trade);
    expect_level(s.all[1], Side::Sell, 100, 6, 1);
    EXPECT_EQ(s.all[2].type, EventType::Exec);
}

TEST(EngineLevels, SweepRemovesLevelsAndRestsRemainder) {
    MatchingEngine eng({}, true);
    Sink s;
    eng.process(new_order(1, Side::Sell, 100, 5), std::ref(s));
    eng.process(new_order(2, Side::Sell, 101, 5), std::ref(s));
    s.all.clear();
    eng.process(new_order(3, Side::Buy, 102, 12), std::ref(s));
    const auto lv = s.levels();
    ASSERT_EQ(lv.size(), 3u);
    expect_level(lv[0], Side::Sell, 100, 0, 0);  // removed
    expect_level(lv[1], Side::Sell, 101, 0, 0);  // removed
    expect_level(lv[2], Side::Buy, 102, 2, 1);   // remainder rests
}

TEST(EngineLevels, CancelAndModifyReportOldAndNewLevels) {
    MatchingEngine eng({}, true);
    Sink s;
    eng.process(new_order(1, Side::Buy, 100, 10), std::ref(s));
    eng.process(new_order(2, Side::Buy, 100, 5), std::ref(s));

    s.all.clear();
    eng.process(cancel(1), std::ref(s));
    ASSERT_EQ(s.levels().size(), 1u);
    expect_level(s.levels()[0], Side::Buy, 100, 5, 1);

    s.all.clear();
    eng.process(modify(2, 100, 3), std::ref(s));  // in-place reduce
    ASSERT_EQ(s.levels().size(), 1u);
    expect_level(s.levels()[0], Side::Buy, 100, 3, 1);

    s.all.clear();
    eng.process(modify(2, 98, 3), std::ref(s));  // move to another price
    const auto lv = s.levels();
    ASSERT_EQ(lv.size(), 2u);
    expect_level(lv[0], Side::Buy, 100, 0, 0);
    expect_level(lv[1], Side::Buy, 98, 3, 1);
}

TEST(EngineLevels, RejectedCommandsEmitNoLevels) {
    MatchingEngine eng({}, true);
    Sink s;
    eng.process(cancel(42), std::ref(s));
    eng.process(new_order(1, Side::Buy, 100, 0), std::ref(s));  // zero qty
    EXPECT_TRUE(s.levels().empty());
}

// Rebuilding the book purely from Level events must reproduce the engine's
// actual book after any sequence of commands.
TEST(EngineLevels, LevelStreamReconstructsBookUnderRandomFlow) {
    MatchingEngine eng({}, true);
    std::map<Price, std::pair<Quantity, std::uint32_t>> bids, asks;
    auto apply = [&](const Event& e) {
        if (e.type != EventType::Level) return;
        auto& m = e.side == Side::Buy ? bids : asks;
        if (e.qty == 0) m.erase(e.price);
        else m[e.price] = {e.qty, e.remaining};
    };
    std::mt19937_64 rng(9);
    OrderId next = 1;
    for (int i = 0; i < 100'000; ++i) {
        const int r = static_cast<int>(rng() % 100);
        const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
        const Price px = 1000 + static_cast<Price>(rng() % 31) - 15;
        const Quantity q = 1 + static_cast<Quantity>(rng() % 20);
        Command c;
        if (r < 55 || next == 1) c = new_order(next++, side, px, q);
        else if (r < 80) c = cancel(1 + rng() % (next - 1));
        else if (r < 95) c = modify(1 + rng() % (next - 1), px, q);
        else c = new_order(next++, side, 0, q, OrderType::Market);
        eng.process(c, apply);
    }
    const auto check = [&](Side side, const auto& m) {
        const auto depth = eng.book().depth(side, 10'000);
        ASSERT_EQ(depth.size(), m.size());
        for (const auto& lvl : depth) {
            const auto it = m.find(lvl.price);
            ASSERT_NE(it, m.end()) << "missing level " << lvl.price;
            EXPECT_EQ(it->second.first, lvl.qty);
            EXPECT_EQ(it->second.second, lvl.orders);
        }
    };
    check(Side::Buy, bids);
    check(Side::Sell, asks);
}

// ---------- market-data feed over TCP ----------

class FeedTest : public ::testing::Test {
protected:
    void SetUp() override {
        to_ = std::make_unique<TcpGateway::ToEngine>();
        from_ = std::make_unique<TcpGateway::FromEngine>();
        GatewayConfig cfg;
        cfg.port = 0;
        cfg.market_data = true;
        cfg.md_port = 0;
        gw_ = std::make_unique<TcpGateway>(*to_, *from_, cfg);
        ASSERT_TRUE(gw_->listen());
        engine_ = std::make_unique<MatchingEngine>(BookConfig{.max_orders = 1 << 14}, true);
        engine_thread_ = std::thread([this] { engine_->run(*to_, *from_, engine_stop_); });
        gw_thread_ = std::thread([this] { gw_->run(gw_stop_); });
    }
    void TearDown() override {
        gw_stop_ = true;
        if (gw_thread_.joinable()) gw_thread_.join();
        engine_stop_ = true;
        if (engine_thread_.joinable()) engine_thread_.join();
    }

    // Reads the initial snapshot into `book`; returns its seq.
    struct Book {
        std::map<Price, std::pair<Quantity, std::uint32_t>> bids, asks;
        std::uint64_t seq = 0;
        std::uint64_t trades = 0;
        bool gap = false;
        void apply(const MdLevelMsg& l) {
            auto& m = l.side == 0 ? bids : asks;
            if (l.qty == 0) m.erase(l.price);
            else m[l.price] = {l.qty, l.orders};
        }
    };
    static Book subscribe(MarketDataClient& md) {
        Book b;
        MdMessage m;
        EXPECT_TRUE(md.read(m, kTimeoutMs));
        EXPECT_EQ(m.type, MsgType::MdSnapshot);
        b.seq = m.snapshot.seq;
        for (std::uint32_t i = 0; i < m.snapshot.levels; ++i) {
            EXPECT_TRUE(md.read(m, kTimeoutMs));
            EXPECT_EQ(m.type, MsgType::MdLevel);
            b.apply(m.level);
        }
        return b;
    }
    // Apply one live message, checking the sequence has no gaps.
    static bool step(MarketDataClient& md, Book& b) {
        MdMessage m;
        if (!md.read(m, kTimeoutMs)) return false;
        const std::uint64_t seq = m.type == MsgType::MdLevel ? m.level.seq : m.trade.seq;
        if (seq != b.seq + 1) b.gap = true;
        b.seq = seq;
        if (m.type == MsgType::MdLevel) b.apply(m.level);
        else ++b.trades;
        return true;
    }

    std::unique_ptr<TcpGateway::ToEngine> to_;
    std::unique_ptr<TcpGateway::FromEngine> from_;
    std::unique_ptr<TcpGateway> gw_;
    std::unique_ptr<MatchingEngine> engine_;
    std::atomic<bool> gw_stop_{false}, engine_stop_{false};
    std::thread gw_thread_, engine_thread_;
};

TEST_F(FeedTest, SnapshotThenGapFreeLiveStream) {
    OrderClient oc;
    ASSERT_TRUE(oc.connect("127.0.0.1", gw_->port()));
    ServerMessage r;
    oc.send_new(1, Side::Buy, OrderType::Limit, 99, 10);
    oc.send_new(2, Side::Sell, OrderType::Limit, 101, 7);
    ASSERT_TRUE(oc.read(r, kTimeoutMs));
    ASSERT_TRUE(oc.read(r, kTimeoutMs));

    MarketDataClient md;
    ASSERT_TRUE(md.connect("127.0.0.1", gw_->md_port()));
    Book b = subscribe(md);
    ASSERT_EQ(b.bids.size(), 1u);
    ASSERT_EQ(b.asks.size(), 1u);
    EXPECT_EQ(b.bids.at(99).first, 10u);
    EXPECT_EQ(b.asks.at(101).first, 7u);

    oc.send_new(3, Side::Buy, OrderType::Limit, 101, 3);  // trade 3 @ 101
    MdMessage m;
    ASSERT_TRUE(md.read(m, kTimeoutMs));
    ASSERT_EQ(m.type, MsgType::MdTrade);
    EXPECT_EQ(m.trade.seq, b.seq + 1);
    EXPECT_EQ(m.trade.price, 101);
    EXPECT_EQ(m.trade.qty, 3u);
    EXPECT_EQ(m.trade.aggressor, 0);
    ASSERT_TRUE(md.read(m, kTimeoutMs));
    ASSERT_EQ(m.type, MsgType::MdLevel);
    EXPECT_EQ(m.level.seq, b.seq + 2);
    EXPECT_EQ(m.level.price, 101);
    EXPECT_EQ(m.level.qty, 4u);
}

// A subscriber that joins late must end up with exactly the same book as one
// that watched from the start: snapshot + stream line up with no gap/overlap.
TEST_F(FeedTest, LateJoinerSnapshotMatchesEarlyJoinersBook) {
    MarketDataClient early;
    ASSERT_TRUE(early.connect("127.0.0.1", gw_->md_port()));
    Book eb = subscribe(early);

    OrderClient oc;
    ASSERT_TRUE(oc.connect("127.0.0.1", gw_->port()));
    std::mt19937_64 rng(3);
    constexpr int N = 3000;
    std::thread sender([&] {
        for (int i = 1; i <= N; ++i) {
            const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price px = 1000 + static_cast<Price>(rng() % 21) - 10;
            if (i > 10 && rng() % 4 == 0) oc.send_cancel(1 + rng() % static_cast<std::uint64_t>(i - 1));
            else oc.send_new(static_cast<std::uint64_t>(i), side, OrderType::Limit, px, 1 + rng() % 9);
        }
    });
    std::thread drain_acks([&] {  // keep the order session's output flowing
        ServerMessage r;
        int execs = 0;
        while (execs < N && oc.read(r, kTimeoutMs)) {
            if (r.type == MsgType::ExecReport) ++execs;
        }
    });
    sender.join();
    drain_acks.join();

    MarketDataClient late;
    ASSERT_TRUE(late.connect("127.0.0.1", gw_->md_port()));
    const Book lb = subscribe(late);

    while (eb.seq < lb.seq) ASSERT_TRUE(step(early, eb)) << "early subscriber stalled at seq " << eb.seq;
    EXPECT_EQ(eb.seq, lb.seq);
    EXPECT_FALSE(eb.gap);
    EXPECT_GT(eb.trades, 0u);
    EXPECT_EQ(eb.bids, lb.bids);
    EXPECT_EQ(eb.asks, lb.asks);
}
