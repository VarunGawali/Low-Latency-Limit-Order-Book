// Per-operation latency benchmark for the order book.
//
// Generates a realistic-ish random message stream (adds clustered around a
// mid price, cancels of live orders, occasional aggressive orders), times
// each operation individually and reports percentiles. Raw samples are
// written to CSV for tools/analyze_latency.py.
//
// Notes on methodology (worth knowing for interviews):
//   - Messages are pre-generated so RNG cost is not measured.
//   - A warm-up phase fills the book and warms caches/allocators.
//   - steady_clock::now() itself costs ~20-30ns; subtract a measured
//     baseline (printed below) or switch to rdtsc for finer resolution.
//   - Tail latency (p99, p99.9, max) matters more than the mean.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "lob/order_book.hpp"

using namespace lob;
using Clock = std::chrono::steady_clock;

namespace {

enum class Op : std::uint8_t { Add, Cancel, Aggress };

struct Msg {
    Op       op;
    OrderId  id;
    Side     side;
    Price    price;
    Quantity qty;
};

std::vector<Msg> generate(std::size_t n, std::uint64_t seed) {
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

double percentile(std::vector<std::int64_t>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const std::size_t idx = static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1));
    return static_cast<double>(sorted[idx]);
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t warmup  = 200'000;
    const std::size_t samples = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
    const std::string csv_path = argc > 2 ? argv[2] : "latencies.csv";

    std::printf("Generating %zu messages...\n", warmup + samples);
    const auto msgs = generate(warmup + samples, 42);

    // Clock overhead baseline.
    std::int64_t clock_ns = 0;
    {
        constexpr int K = 100'000;
        auto t0 = Clock::now();
        for (int i = 0; i < K; ++i) (void)Clock::now();
        clock_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count() / K;
    }

    OrderBook book;
    std::vector<std::int64_t> lat;
    std::vector<Op> ops;
    lat.reserve(samples);
    ops.reserve(samples);

    std::uint64_t sink = 0;  // prevents the optimizer from discarding work
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        const Msg& m = msgs[i];
        const auto t0 = Clock::now();
        ExecResult r;
        switch (m.op) {
            case Op::Add:
            case Op::Aggress: r = book.add_order(m.id, m.side, OrderType::Limit, m.price, m.qty); break;
            case Op::Cancel:  r = book.cancel_order(m.id); break;
        }
        const auto t1 = Clock::now();
        sink += r.filled;
        if (i >= warmup) {
            lat.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            ops.push_back(m.op);
        }
    }

    {
        std::ofstream csv(csv_path);
        csv << "op,ns\n";
        static const char* names[] = {"add", "cancel", "aggress"};
        for (std::size_t i = 0; i < lat.size(); ++i) csv << names[static_cast<int>(ops[i])] << ',' << lat[i] << '\n';
    }

    std::vector<std::int64_t> sorted = lat;
    std::sort(sorted.begin(), sorted.end());
    double mean = 0;
    for (auto v : sorted) mean += static_cast<double>(v);
    mean /= static_cast<double>(sorted.size());

    std::printf("\nOrderBook per-op latency (%zu samples, clock overhead ~%lld ns included)\n",
                sorted.size(), static_cast<long long>(clock_ns));
    std::printf("  mean   %8.0f ns\n", mean);
    std::printf("  p50    %8.0f ns\n", percentile(sorted, 50));
    std::printf("  p90    %8.0f ns\n", percentile(sorted, 90));
    std::printf("  p99    %8.0f ns\n", percentile(sorted, 99));
    std::printf("  p99.9  %8.0f ns\n", percentile(sorted, 99.9));
    std::printf("  max    %8lld ns\n", static_cast<long long>(sorted.back()));
    std::printf("\nResting orders at end: %zu   (checksum %llu)\n", book.order_count(),
                static_cast<unsigned long long>(sink));
    std::printf("Raw samples written to %s\n", csv_path.c_str());
    return 0;
}
