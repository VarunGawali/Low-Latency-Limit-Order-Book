#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/net/client.hpp"
#include "lob/net/gateway.hpp"
#include "lob/net/protocol.hpp"

using namespace lob;
using namespace lob::net;

namespace {

NetInit g_net;  // Winsock init for the whole test binary
constexpr int kTimeoutMs = 3000;

}  // namespace

// ---------- framing (no sockets) ----------

TEST(Protocol, PeekFrameStates) {
    auto m = make<NewOrderMsg>(MsgType::NewOrder);
    char buf[2 * sizeof m];
    std::memcpy(buf, &m, sizeof m);
    std::memcpy(buf + sizeof m, &m, sizeof m);

    EXPECT_EQ(peek_frame(buf, 3).status, FrameStatus::Incomplete);           // partial header
    EXPECT_EQ(peek_frame(buf, sizeof m - 1).status, FrameStatus::Incomplete);  // partial body
    const Frame f = peek_frame(buf, sizeof buf);                               // two back-to-back
    EXPECT_EQ(f.status, FrameStatus::Ready);
    EXPECT_EQ(f.length, sizeof m);
    EXPECT_EQ(peek_frame(buf + f.length, sizeof buf - f.length).status, FrameStatus::Ready);
}

TEST(Protocol, RejectsUnknownTypeAndWrongLength) {
    Header h{36, static_cast<MsgType>('Z'), 0};
    EXPECT_EQ(peek_frame(reinterpret_cast<const char*>(&h), sizeof h).status, FrameStatus::Invalid);
    Header bad_len{20, MsgType::NewOrder, 0};  // NewOrder must be 36 bytes
    EXPECT_EQ(peek_frame(reinterpret_cast<const char*>(&bad_len), sizeof bad_len).status, FrameStatus::Invalid);
}

// ---------- end-to-end over loopback TCP ----------

class GatewayTest : public ::testing::Test {
protected:
    void SetUp() override {
        to_ = std::make_unique<TcpGateway::ToEngine>();
        from_ = std::make_unique<TcpGateway::FromEngine>();
        GatewayConfig cfg;
        cfg.port = 0;  // ephemeral port: tests can run in parallel
        gw_ = std::make_unique<TcpGateway>(*to_, *from_, cfg);
        ASSERT_TRUE(gw_->listen());
        engine_ = std::make_unique<MatchingEngine>(BookConfig{.max_orders = 1 << 14});
        engine_thread_ = std::thread([this] { engine_->run(*to_, *from_, engine_stop_); });
        gw_thread_ = std::thread([this] { gw_->run(gw_stop_); });
    }

    void TearDown() override {
        gw_stop_ = true;
        if (gw_thread_.joinable()) gw_thread_.join();
        engine_stop_ = true;
        if (engine_thread_.joinable()) engine_thread_.join();
    }

    std::unique_ptr<OrderClient> client() {
        auto c = std::make_unique<OrderClient>();
        EXPECT_TRUE(c->connect("127.0.0.1", gw_->port()));
        return c;
    }

    static ExecReportMsg next_exec(OrderClient& c) {
        ServerMessage m;
        EXPECT_TRUE(c.read(m, kTimeoutMs)) << "timed out waiting for ExecReport";
        EXPECT_EQ(m.type, MsgType::ExecReport);
        return m.exec;
    }

    static FillMsg next_fill(OrderClient& c) {
        ServerMessage m;
        EXPECT_TRUE(c.read(m, kTimeoutMs)) << "timed out waiting for Fill";
        EXPECT_EQ(m.type, MsgType::Fill);
        return m.fill;
    }

    std::unique_ptr<TcpGateway::ToEngine> to_;
    std::unique_ptr<TcpGateway::FromEngine> from_;
    std::unique_ptr<TcpGateway> gw_;
    std::unique_ptr<MatchingEngine> engine_;
    std::atomic<bool> gw_stop_{false}, engine_stop_{false};
    std::thread gw_thread_, engine_thread_;
};

TEST_F(GatewayTest, NewOrderIsAcceptedAndUserRefEchoed) {
    auto c = client();
    ASSERT_TRUE(c->send_new(7, Side::Buy, OrderType::Limit, 100, 10, 0xABCDEF));
    const auto r = next_exec(*c);
    EXPECT_EQ(r.client_order_id, 7u);
    EXPECT_EQ(r.request, 'N');
    EXPECT_EQ(r.status, static_cast<std::uint8_t>(Status::Accepted));
    EXPECT_EQ(r.remaining, 10u);
    EXPECT_EQ(r.user_ref, 0xABCDEFu);
}

TEST_F(GatewayTest, CrossBetweenSessionsSendsFillsToBothSides) {
    auto maker = client();
    auto taker = client();
    maker->send_new(1, Side::Sell, OrderType::Limit, 100, 10);
    ASSERT_EQ(next_exec(*maker).status, static_cast<std::uint8_t>(Status::Accepted));

    taker->send_new(1, Side::Buy, OrderType::Limit, 100, 4);  // same client id, different session: fine
    const auto tf = next_fill(*taker);
    EXPECT_EQ(tf.client_order_id, 1u);
    EXPECT_EQ(tf.liquidity, 'R');
    EXPECT_EQ(tf.qty, 4u);
    EXPECT_EQ(tf.price, 100);
    const auto tr = next_exec(*taker);
    EXPECT_EQ(tr.status, static_cast<std::uint8_t>(Status::Filled));
    EXPECT_EQ(tr.filled, 4u);

    const auto mf = next_fill(*maker);
    EXPECT_EQ(mf.liquidity, 'A');
    EXPECT_EQ(mf.side, 1);
    EXPECT_EQ(mf.match_id, tf.match_id);  // same execution on both sides

    maker->send_cancel(1);
    const auto cr = next_exec(*maker);
    EXPECT_EQ(cr.request, 'X');
    EXPECT_EQ(cr.status, static_cast<std::uint8_t>(Status::Cancelled));
    EXPECT_EQ(cr.remaining, 6u);
}

TEST_F(GatewayTest, ModifyThroughGateway) {
    auto c = client();
    c->send_new(5, Side::Buy, OrderType::Limit, 100, 10);
    next_exec(*c);
    c->send_modify(5, 100, 3);
    const auto r = next_exec(*c);
    EXPECT_EQ(r.request, 'M');
    EXPECT_EQ(r.status, static_cast<std::uint8_t>(Status::Modified));
    EXPECT_EQ(r.remaining, 3u);
}

TEST_F(GatewayTest, DuplicateAndUnknownIdsRejectedLocally) {
    auto c = client();
    c->send_new(1, Side::Buy, OrderType::Limit, 100, 1);
    next_exec(*c);
    c->send_new(1, Side::Buy, OrderType::Limit, 101, 1);
    auto r = next_exec(*c);
    EXPECT_EQ(r.status, static_cast<std::uint8_t>(Status::Rejected));
    EXPECT_EQ(r.reason, static_cast<std::uint8_t>(RejectReason::DuplicateId));

    c->send_cancel(999);
    r = next_exec(*c);
    EXPECT_EQ(r.reason, static_cast<std::uint8_t>(RejectReason::UnknownOrder));
    c->send_modify(999, 100, 1);
    r = next_exec(*c);
    EXPECT_EQ(r.reason, static_cast<std::uint8_t>(RejectReason::UnknownOrder));
}

TEST_F(GatewayTest, ClientIdReusableOnceOrderIsDone) {
    auto c = client();
    c->send_new(3, Side::Buy, OrderType::Limit, 100, 1);
    next_exec(*c);
    c->send_cancel(3);
    ASSERT_EQ(next_exec(*c).status, static_cast<std::uint8_t>(Status::Cancelled));
    c->send_new(3, Side::Sell, OrderType::Limit, 200, 1);
    EXPECT_EQ(next_exec(*c).status, static_cast<std::uint8_t>(Status::Accepted));
}

TEST_F(GatewayTest, ReassemblesMessagesSplitAcrossTcpSegments) {
    auto c = client();
    auto m = make<NewOrderMsg>(MsgType::NewOrder);
    m.client_order_id = 42;
    m.qty = 1;
    m.price = 100;
    const char* p = reinterpret_cast<const char*>(&m);
    for (std::size_t i = 0; i < sizeof m; ++i) {  // one byte per send (TCP_NODELAY: separate segments)
        ASSERT_TRUE(c->send_raw(p + i, 1));
    }
    EXPECT_EQ(next_exec(*c).client_order_id, 42u);

    // ...and several messages coalesced into one write.
    char two[2 * sizeof m];
    m.client_order_id = 43;
    std::memcpy(two, &m, sizeof m);
    m.client_order_id = 44;
    std::memcpy(two + sizeof m, &m, sizeof m);
    ASSERT_TRUE(c->send_raw(two, sizeof two));
    EXPECT_EQ(next_exec(*c).client_order_id, 43u);
    EXPECT_EQ(next_exec(*c).client_order_id, 44u);
}

TEST_F(GatewayTest, MalformedInputDisconnectsOnlyThatSession) {
    auto bad = client();
    auto good = client();
    const Header garbage{36, static_cast<MsgType>('Z'), 0};
    bad->send_raw(&garbage, sizeof garbage);
    ServerMessage m;
    EXPECT_FALSE(bad->read(m, kTimeoutMs));  // server closed the connection

    good->send_new(1, Side::Buy, OrderType::Limit, 100, 1);
    EXPECT_EQ(next_exec(*good).status, static_cast<std::uint8_t>(Status::Accepted));
}

TEST_F(GatewayTest, CancelOnDisconnectRemovesRestingOrders) {
    {
        auto quoter = client();
        quoter->send_new(1, Side::Sell, OrderType::Limit, 100, 5);
        quoter->send_new(2, Side::Sell, OrderType::Limit, 101, 5);
        next_exec(*quoter);
        next_exec(*quoter);
    }  // disconnect

    auto taker = client();
    // The cancels race with our order, so retry briefly until the book is empty.
    bool empty = false;
    for (int attempt = 0; attempt < 50 && !empty; ++attempt) {
        taker->send_new(100 + attempt, Side::Buy, OrderType::Market, 0, 1);
        ServerMessage m;
        do {
            ASSERT_TRUE(taker->read(m, kTimeoutMs));
        } while (m.type != MsgType::ExecReport);  // skip fills if we beat the cancel
        empty = m.exec.reason == static_cast<std::uint8_t>(RejectReason::NoLiquidity);
        if (!empty) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(empty) << "quoter's orders were not cancelled on disconnect";
}

TEST_F(GatewayTest, PipelinedBurstAnsweredInOrder) {
    auto c = client();
    constexpr int N = 10'000;  // stays under the test book's 16k order capacity
    std::thread sender([&] {
        for (int i = 1; i <= N; ++i) {
            const Side side = (i % 2) ? Side::Buy : Side::Sell;
            const Price px = side == Side::Buy ? 100 : 200;  // never cross
            c->send_new(static_cast<std::uint64_t>(i), side, OrderType::Limit, px, 1, static_cast<std::uint64_t>(i));
        }
    });
    for (int i = 1; i <= N; ++i) {
        const auto r = next_exec(*c);
        ASSERT_EQ(r.user_ref, static_cast<std::uint64_t>(i));
        ASSERT_EQ(r.status, static_cast<std::uint8_t>(Status::Accepted));
    }
    sender.join();
}
