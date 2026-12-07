// Round-trip latency through the full TCP stack over loopback:
//
//   client sender ─TCP─▶ gateway ─SPSC─▶ engine ─SPSC─▶ gateway ─TCP─▶ client receiver
//      (CPU 6)          (CPU 2)         (CPU 4)                         (CPU 8)
//
// The sender stamps rdtsc into each message's user_ref. The receiver computes
// now - user_ref when the matching ExecReport arrives. Every request gets
// exactly one ExecReport, so every message yields one sample.
//
// Requests are paced open-loop at fixed rates, then flooded to find maximum
// throughput. The gateway always busy-polls. The client receiver runs either
// blocking (sleeps in recv) or busy-polling, and the flood sends either one
// message per send() call or a batch per call. Comparing these shows where
// the time goes: OS thread wake-ups vs. per-syscall cost.
//
// Usage: lob_bench_gateway
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/net/client.hpp"
#include "lob/net/gateway.hpp"
#include "lob/timing.hpp"
#include "platform.hpp"
#include "workload.hpp"

using namespace lob;
using namespace lob::net;

namespace {

constexpr unsigned kCpuGateway = 2, kCpuEngine = 4, kCpuSender = 6, kCpuReceiver = 8;
double g_tpn = 1.0;

struct Result {
    double achieved_kps = 0;  // thousand requests / s
    std::vector<double> rtt_us;
    std::uint64_t fills = 0;
};

Result run(std::uint16_t port, const std::vector<bench::Msg>& msgs, std::size_t warmup, double rate_kps, bool busy,
           std::size_t batch) {
    OrderClient client;
    if (!client.connect("127.0.0.1", port)) {
        std::fprintf(stderr, "connect failed\n");
        std::exit(1);
    }
    if (busy) client.set_busy_poll();
    const std::size_t n = msgs.size();
    Result res;
    res.rtt_us.reserve(n - warmup);

    std::thread receiver([&] {
        bench::pin_current_thread(kCpuReceiver);
        std::size_t execs = 0;
        ServerMessage m;
        while (execs < n && client.read(m)) {
            if (m.type == MsgType::Fill) {
                ++res.fills;
                continue;
            }
            const std::uint64_t now = timing::rdtsc();
            if (execs++ >= warmup) {
                res.rtt_us.push_back(static_cast<double>(now - m.exec.user_ref) / g_tpn / 1e3);
            }
        }
    });

    bench::pin_current_thread(kCpuSender);
    const double interval = rate_kps > 0 ? g_tpn * 1e6 / rate_kps : 0.0;  // ticks between sends
    const std::uint64_t t0 = timing::rdtsc();
    const auto wall0 = std::chrono::steady_clock::now();
    std::vector<char> out;
    out.reserve(batch * kMaxMessageSize);
    std::size_t queued = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (interval > 0) {
            const auto due = t0 + static_cast<std::uint64_t>(static_cast<double>(i) * interval);
            while (timing::rdtsc() < due) {
            }
        }
        const bench::Msg& m = msgs[i];
        const std::uint64_t stamp = timing::rdtsc();
        if (m.op == bench::Op::Cancel) {
            auto c = make<CancelMsg>(MsgType::Cancel);
            c.client_order_id = m.id;
            c.user_ref = stamp;
            const char* b = reinterpret_cast<const char*>(&c);
            out.insert(out.end(), b, b + sizeof c);
        } else {
            auto o = make<NewOrderMsg>(MsgType::NewOrder);
            o.client_order_id = m.id;
            o.side = m.side == Side::Buy ? 0 : 1;
            o.qty = m.qty;
            o.price = m.price;
            o.user_ref = stamp;
            const char* b = reinterpret_cast<const char*>(&o);
            out.insert(out.end(), b, b + sizeof o);
        }
        if (++queued >= batch || i + 1 == n) {  // one send() per `batch` messages
            client.send_raw(out.data(), out.size());
            out.clear();
            queued = 0;
        }
    }
    receiver.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
    res.achieved_kps = static_cast<double>(n) / secs / 1e3;
    return res;  // client disconnects here: its resting orders are cancelled
}

double pct(const std::vector<double>& v, double p) {
    return v[static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size() - 1))];
}

}  // namespace

int main() {
    NetInit net;
    g_tpn = timing::calibrate_ticks_per_ns();

    auto to = std::make_unique<TcpGateway::ToEngine>();
    auto from = std::make_unique<TcpGateway::FromEngine>();
    GatewayConfig cfg;
    cfg.port = 0;
    cfg.idle_poll_ms = 0;  // busy-poll
    TcpGateway gw(*to, *from, cfg);
    if (!gw.listen()) {
        std::fprintf(stderr, "listen failed\n");
        return 1;
    }
    auto engine = std::make_unique<MatchingEngine>(BookConfig{.max_orders = std::size_t{1} << 20});
    std::atomic<bool> gw_stop{false}, eng_stop{false};
    std::thread eng([&] {
        bench::pin_current_thread(kCpuEngine);
        engine->run(*to, *from, eng_stop);
    });
    std::thread gwt([&] {
        bench::pin_current_thread(kCpuGateway);
        gw.run(gw_stop);
    });

    constexpr std::size_t kWarmup = 20'000, kMeasured = 100'000;
    const auto msgs = bench::generate(kWarmup + kMeasured, 42);

    std::printf("TCP loopback round trip: client -> gateway -> engine -> gateway -> client\n");
    std::printf("%zu requests per run (%zu warm-up), TSC %.3f GHz, latencies in microseconds\n\n", msgs.size(),
                kWarmup, g_tpn);
    struct Config {
        const char* label;
        double rate_kps;  // 0 = flood
        bool busy;
        std::size_t batch;
    };
    const Config configs[] = {
        {"blocking  10k/s", 10, false, 1}, {"blocking  50k/s", 50, false, 1},
        {"busy-poll 10k/s", 10, true, 1},  {"busy-poll 50k/s", 50, true, 1},
        {"busy-poll flood", 0, true, 1},   {"busy-poll flood x16", 0, true, 16},
    };
    std::printf("%-22s %10s %8s %8s %8s %8s %9s\n", "client mode / rate", "achieved", "p50", "p90", "p99", "p99.9",
                "max");
    for (const Config& c : configs) {
        Result r = run(gw.port(), msgs, kWarmup, c.rate_kps, c.busy, c.batch);
        std::sort(r.rtt_us.begin(), r.rtt_us.end());
        std::printf("%-22s %8.0fk/s %8.1f %8.1f %8.1f %8.1f %9.1f\n", c.label, r.achieved_kps, pct(r.rtt_us, 50),
                    pct(r.rtt_us, 90), pct(r.rtt_us, 99), pct(r.rtt_us, 99.9), r.rtt_us.back());
        // Each run reuses client order ids; give cancel-on-disconnect a moment to clear the book.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    gw_stop = true;
    gwt.join();
    eng_stop = true;
    eng.join();
    const auto& s = gw.stats();
    std::printf("\ngateway: %llu sessions, %llu requests, %llu local rejects, %llu cancel-on-disconnect\n",
                static_cast<unsigned long long>(s.sessions_accepted), static_cast<unsigned long long>(s.messages_in),
                static_cast<unsigned long long>(s.local_rejects),
                static_cast<unsigned long long>(s.cancel_on_disconnect));
    return 0;
}
