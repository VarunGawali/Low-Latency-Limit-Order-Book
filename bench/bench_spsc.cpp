// Inter-thread queue benchmark: lock-free SpscRing vs. the same ring guarded
// by a std::mutex.
//
//   throughput: producer pushes N messages as fast as possible, consumer pops
//               them. Reports million messages per second.
//   latency:    ping-pong over two queues. Thread A stamps rdtsc and pushes,
//               thread B pops and pushes it back, A pops and stamps again.
//               One-way latency = round trip / 2. Measuring a round trip on
//               one core avoids depending on TSC sync between cores.
//
// Both threads busy-spin (no sleeping) and are pinned to separate physical
// cores. Usage: lob_bench_spsc [producer_core] [consumer_core]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

#include "lob/spsc_ring.hpp"
#include "lob/timing.hpp"
#include "mutex_ring.hpp"
#include "platform.hpp"

namespace {

struct Msg {  // 32 bytes, about the size of a compact order message
    std::uint64_t seq;
    std::uint64_t tsc;
    std::uint64_t a;
    std::uint64_t b;
};

constexpr std::size_t kCap = 4096;
using Spsc  = lob::SpscRing<Msg, kCap>;
using Mutex = bench::MutexRing<Msg, kCap>;

unsigned g_pc = 2, g_cc = 4;  // logical CPUs for the two threads
double g_ticks_per_ns = 1.0;

template <class Q>
double throughput_mps(std::uint64_t n) {
    auto q = std::make_unique<Q>();
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::uint64_t sink = 0;

    std::thread consumer([&] {
        bench::pin_current_thread(g_cc);
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) {
        }
        Msg m;
        for (std::uint64_t i = 0; i < n;) {
            if (q->try_pop(m)) {
                sink += m.seq;
                ++i;
            }
        }
    });
    std::thread producer([&] {
        bench::pin_current_thread(g_pc);
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) {
        }
        for (std::uint64_t i = 0; i < n; ++i) {
            const Msg m{i, 0, i, i};
            while (!q->try_push(m)) {
            }
        }
    });

    while (ready.load() < 2) {
    }
    const auto t0 = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (sink != n * (n - 1) / 2) std::fprintf(stderr, "checksum mismatch!\n");
    return static_cast<double>(n) / secs / 1e6;
}

template <class Q>
std::vector<double> pingpong_one_way_ns(std::uint64_t n, std::uint64_t warmup) {
    auto ping = std::make_unique<Q>();
    auto pong = std::make_unique<Q>();
    std::vector<std::uint64_t> rtt(n);

    std::thread echo([&] {
        bench::pin_current_thread(g_cc);
        Msg m;
        for (std::uint64_t i = 0; i < n + warmup; ++i) {
            while (!ping->try_pop(m)) {
            }
            while (!pong->try_push(m)) {
            }
        }
    });
    std::thread origin([&] {
        bench::pin_current_thread(g_pc);
        Msg m{};
        for (std::uint64_t i = 0; i < n + warmup; ++i) {
            const std::uint64_t t0 = lob::timing::rdtsc();
            m.seq = i;
            while (!ping->try_push(m)) {
            }
            while (!pong->try_pop(m)) {
            }
            const std::uint64_t t1 = lob::timing::rdtsc();
            if (i >= warmup) rtt[i - warmup] = t1 - t0;
        }
    });
    origin.join();
    echo.join();

    std::vector<double> ns(n);
    for (std::uint64_t i = 0; i < n; ++i) ns[i] = static_cast<double>(rtt[i]) / 2.0 / g_ticks_per_ns;
    std::sort(ns.begin(), ns.end());
    return ns;
}

double pct(const std::vector<double>& sorted, double p) {
    return sorted[static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1))];
}

double median3(double a, double b, double c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }

template <class Q>
void run(const char* name) {
    constexpr std::uint64_t kMsgs = 20'000'000;
    const double t1 = throughput_mps<Q>(kMsgs);
    const double t2 = throughput_mps<Q>(kMsgs);
    const double t3 = throughput_mps<Q>(kMsgs);

    const auto lat = pingpong_one_way_ns<Q>(1'000'000, 50'000);
    std::printf("%-6s  %8.1f M msg/s   one-way p50 %6.0f  p90 %6.0f  p99 %6.0f  p99.9 %7.0f  max %9.0f ns\n", name,
                median3(t1, t2, t3), pct(lat, 50), pct(lat, 90), pct(lat, 99), pct(lat, 99.9), lat.back());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) g_pc = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
    if (argc > 2) g_cc = static_cast<unsigned>(std::strtoul(argv[2], nullptr, 10));
    g_ticks_per_ns = lob::timing::calibrate_ticks_per_ns();

    std::printf("Queue benchmark: %zu-slot ring, %zu-byte messages, threads on CPUs %u -> %u, TSC %.3f GHz\n", kCap,
                sizeof(Msg), g_pc, g_cc, g_ticks_per_ns);
    std::printf("(throughput = median of 3 x 20M msgs; latency = 1M ping-pongs, one-way = RTT/2)\n\n");
    run<Spsc>("spsc");
    run<Mutex>("mutex");
    return 0;
}
