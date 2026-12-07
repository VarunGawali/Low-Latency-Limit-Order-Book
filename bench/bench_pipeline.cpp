// End-to-end latency of the threaded pipeline:
//
//   gateway thread ──SpscRing<Command>──▶ engine thread ──SpscRing<Event>──▶ publisher thread
//     (CPU 2)                               (CPU 4)                            (CPU 6)
//
// The gateway replays the shared synthetic order flow, stamping each command
// with rdtsc just before pushing. The engine stamps when it pops a command and
// when matching finishes. The publisher stamps on receipt of the Exec report.
// That gives a per-command breakdown:
//
//   hop in  = engine pop   - gateway send   (inbound queue + cache-line transfer)
//   match   = engine done  - engine pop     (order book work + event emission)
//   hop out = publish recv - engine done    (outbound queue + transfer)
//
// Timestamps from different cores are only comparable because modern x86 CPUs
// keep an invariant TSC synchronized across cores. The benchmark counts
// negative deltas as a sanity check.
//
// The gateway can pace commands at a fixed rate (latency without queueing) or
// flood (maximum sustained throughput, where latency is mostly queueing delay).
//
// Usage: lob_bench_pipeline [gateway_cpu engine_cpu publisher_cpu] [--high-priority] [--prefetch=N]
//   --prefetch=N  engine look-ahead distance (default MatchingEngine::kDefaultPrefetchDistance, 0 = off)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/spsc_ring.hpp"
#include "lob/timing.hpp"
#include "platform.hpp"
#include "workload.hpp"

using namespace lob;

namespace {

using InRing  = SpscRing<Command, std::size_t{1} << 16>;
using OutRing = SpscRing<Event, std::size_t{1} << 17>;  // trades + exec reports

unsigned g_cpu_gw = 2, g_cpu_eng = 4, g_cpu_pub = 6;
double g_tpn = 1.0;  // TSC ticks per ns

struct Result {
    double achieved_mps = 0;
    std::vector<double> e2e, hop_in, match, hop_out;
    std::uint64_t trades = 0;
    std::uint64_t negative = 0;
    std::uint64_t late_sends = 0;     // gateway woke > 5 us after a send was due
    double max_late_us = 0;
    std::uint64_t engine_stalls = 0;  // > 20 us gap between engine pops while work was queued
};

std::size_t g_prefetch = MatchingEngine::kDefaultPrefetchDistance;

Result run(const std::vector<Command>& cmds, std::size_t warmup, double rate_mps) {
    auto in = std::make_unique<InRing>();
    auto out = std::make_unique<OutRing>();
    auto engine = std::make_unique<MatchingEngine>(BookConfig{.max_orders = std::size_t{1} << 20});
    engine->set_prefetch_distance(g_prefetch);
    std::atomic<bool> stop{false};
    std::atomic<int> ready{0};

    const std::size_t n = cmds.size();
    Result res;
    res.e2e.reserve(n - warmup);
    res.hop_in.reserve(n - warmup);
    res.match.reserve(n - warmup);
    res.hop_out.reserve(n - warmup);

    std::thread eng([&] {
        bench::pin_current_thread(g_cpu_eng);
        ready.fetch_add(1);
        engine->run(*in, *out, stop);
    });

    std::thread pub([&] {
        bench::pin_current_thread(g_cpu_pub);
        ready.fetch_add(1);
        std::size_t execs = 0;
        std::uint64_t prev_out = 0;
        const auto stall_threshold = static_cast<std::uint64_t>(20'000 * g_tpn);
        Event e;
        while (execs < n) {
            if (!out->try_pop(e)) continue;
            if (e.type != EventType::Exec) {
                if (e.type == EventType::Trade) ++res.trades;
                continue;
            }
            const std::uint64_t now = timing::rdtsc();
            // Engine stall: a long gap before this pop even though the command
            // was already queued when the previous one finished.
            if (prev_out != 0 && e.t_client < prev_out && e.t_engine_in - prev_out > stall_threshold) {
                ++res.engine_stalls;
            }
            prev_out = e.t_engine_out;
            if (execs++ < warmup) continue;
            const auto d = [&](std::uint64_t a, std::uint64_t b) {
                const auto diff = static_cast<std::int64_t>(b - a);
                if (diff < 0) ++res.negative;
                return static_cast<double>(diff) / g_tpn;
            };
            res.e2e.push_back(d(e.t_client, now));
            res.hop_in.push_back(d(e.t_client, e.t_engine_in));
            res.match.push_back(d(e.t_engine_in, e.t_engine_out));
            res.hop_out.push_back(d(e.t_engine_out, now));
        }
    });

    // Gateway: this thread.
    bench::pin_current_thread(g_cpu_gw);
    while (ready.load() < 2) {
    }
    const double interval_ticks = rate_mps > 0 ? g_tpn * 1e3 / rate_mps : 0.0;  // ticks between sends
    const std::uint64_t t_start = timing::rdtsc();
    const auto wall0 = std::chrono::steady_clock::now();
    const auto late_threshold = static_cast<std::uint64_t>(5'000 * g_tpn);
    std::uint64_t max_late = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (interval_ticks > 0) {
            const auto due = t_start + static_cast<std::uint64_t>(static_cast<double>(i) * interval_ticks);
            std::uint64_t now = timing::rdtsc();
            while (now < due) now = timing::rdtsc();
            // A descheduled gateway wakes up late and then bursts to catch up.
            // Counting late sends separates OS stalls from pure queueing.
            const std::uint64_t late = now - due;
            if (late > late_threshold) ++res.late_sends;
            max_late = std::max(max_late, late);
        }
        Command c = cmds[i];
        c.t_client = timing::rdtsc();
        while (!in->try_push(c)) {
        }
    }
    stop.store(true, std::memory_order_release);
    eng.join();
    pub.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
    res.achieved_mps = static_cast<double>(n) / secs / 1e6;
    res.max_late_us = static_cast<double>(max_late) / g_tpn / 1e3;
    return res;
}

double pct(std::vector<double>& v, double p) {
    return v[static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size() - 1))];
}

void report(const char* label, Result& r) {
    for (auto* v : {&r.e2e, &r.hop_in, &r.match, &r.hop_out}) std::sort(v->begin(), v->end());
    std::printf("\n%s  (achieved %.2f M cmd/s, %llu trades, %llu negative deltas)\n", label, r.achieved_mps,
                static_cast<unsigned long long>(r.trades), static_cast<unsigned long long>(r.negative));
    std::printf("  gateway late sends (>5us): %llu (max %.0f us), engine stalls (>20us): %llu\n",
                static_cast<unsigned long long>(r.late_sends), r.max_late_us,
                static_cast<unsigned long long>(r.engine_stalls));
    std::printf("  %-10s %8s %8s %8s %8s %10s\n", "", "p50", "p90", "p99", "p99.9", "max");
    const struct { const char* name; std::vector<double>* v; } rows[] = {
        {"end-to-end", &r.e2e}, {"hop in", &r.hop_in}, {"match", &r.match}, {"hop out", &r.hop_out}};
    for (const auto& row : rows) {
        std::printf("  %-10s %8.0f %8.0f %8.0f %8.0f %10.0f\n", row.name, pct(*row.v, 50), pct(*row.v, 90),
                    pct(*row.v, 99), pct(*row.v, 99.9), row.v->back());
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool high_priority = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--high-priority") high_priority = true;
        else if (a.rfind("--prefetch=", 0) == 0) g_prefetch = std::strtoull(argv[i] + 11, nullptr, 10);
    }
    if (high_priority) bench::raise_process_priority();
    if (argc > 3 && argv[1][0] != '-') {
        g_cpu_gw  = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
        g_cpu_eng = static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10));
        g_cpu_pub = static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10));
    }
    g_tpn = timing::calibrate_ticks_per_ns();

    constexpr std::size_t kWarmup = 200'000, kMeasured = 1'000'000;
    const auto msgs = bench::generate(kWarmup + kMeasured, 42);
    std::vector<Command> cmds;
    cmds.reserve(msgs.size());
    for (const auto& m : msgs) cmds.push_back(bench::to_command(m));

    std::printf("Pipeline: gateway CPU %u -> engine CPU %u -> publisher CPU %u, TSC %.3f GHz\n", g_cpu_gw, g_cpu_eng,
                g_cpu_pub, g_tpn);
    std::printf("%zu commands (%zu warm-up), latencies in ns, engine prefetch distance %zu%s\n", cmds.size(),
                kWarmup, g_prefetch, high_priority ? ", process priority HIGH" : "");

    for (double rate : {0.5, 1.0, 2.0}) {
        Result r = run(cmds, kWarmup, rate);
        char label[64];
        std::snprintf(label, sizeof label, "paced %.1f M cmd/s", rate);
        report(label, r);
    }
    Result flood = run(cmds, kWarmup, 0.0);
    report("flood (unpaced)", flood);
    return 0;
}
