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
//   - Timing uses the CPU timestamp counter (rdtsc, fenced), calibrated
//     against steady_clock. The cost of the timer itself is measured and
//     subtracted from every sample.
//   - The thread is pinned to one core with raised priority to reduce
//     scheduler noise. Remaining spikes are mostly OS interrupts.
//   - Tail latency (p99, p99.9, max) matters more than the mean.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "lob/order_book.hpp"
#include "lob/timing.hpp"
#include "platform.hpp"

using namespace lob;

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

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const std::size_t idx = static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t warmup  = 200'000;
    const std::size_t samples = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
    const std::string csv_path = argc > 2 ? argv[2] : "latencies.csv";

    std::printf("Generating %zu messages...\n", warmup + samples);
    const auto msgs = generate(warmup + samples, 42);

    const bool pinned = bench::pin_current_thread(2);
    const double ticks_per_ns = lob::timing::calibrate_ticks_per_ns();

    // Timer overhead: median of back-to-back reads, subtracted from samples.
    std::uint64_t overhead_ticks = 0;
    {
        std::vector<std::uint64_t> d(100'000);
        for (auto& x : d) {
            const auto a = lob::timing::rdtsc();
            const auto b = lob::timing::rdtsc();
            x = b - a;
        }
        std::sort(d.begin(), d.end());
        overhead_ticks = d[d.size() / 2];
    }

    OrderBook book(BookConfig{.max_orders = std::size_t{1} << 20});  // >= max resting orders this workload reaches
    std::vector<std::uint64_t> ticks;
    std::vector<Op> ops;
    ticks.reserve(samples);
    ops.reserve(samples);

    std::uint64_t sink = 0;  // prevents the optimizer from discarding work
    for (std::size_t i = 0; i < msgs.size(); ++i) {
        const Msg& m = msgs[i];
        const auto t0 = lob::timing::rdtsc();
        ExecResult r;
        switch (m.op) {
            case Op::Add:
            case Op::Aggress: r = book.add_order(m.id, m.side, OrderType::Limit, m.price, m.qty); break;
            case Op::Cancel:  r = book.cancel_order(m.id); break;
        }
        const auto t1 = lob::timing::rdtsc();
        sink += r.filled;
        if (i >= warmup) {
            ticks.push_back(t1 - t0);
            ops.push_back(m.op);
        }
    }

    std::vector<double> lat(ticks.size());
    for (std::size_t i = 0; i < ticks.size(); ++i) {
        const std::uint64_t t = ticks[i] > overhead_ticks ? ticks[i] - overhead_ticks : 0;
        lat[i] = static_cast<double>(t) / ticks_per_ns;
    }

    {
        std::ofstream csv(csv_path);
        csv << "op,ns\n";
        static const char* names[] = {"add", "cancel", "aggress"};
        for (std::size_t i = 0; i < lat.size(); ++i) csv << names[static_cast<int>(ops[i])] << ',' << lat[i] << '\n';
    }

    std::vector<double> sorted = lat;
    std::sort(sorted.begin(), sorted.end());
    double mean = 0;
    for (double v : sorted) mean += v;
    mean /= static_cast<double>(sorted.size());

    std::printf("\nTSC %.3f GHz, timer overhead %.1f ns (subtracted), thread pinned: %s\n", ticks_per_ns,
                static_cast<double>(overhead_ticks) / ticks_per_ns, pinned ? "yes" : "no");
    std::printf("OrderBook per-op latency (%zu samples)\n", sorted.size());
    std::printf("  mean   %8.0f ns\n", mean);
    std::printf("  p50    %8.0f ns\n", percentile(sorted, 50));
    std::printf("  p90    %8.0f ns\n", percentile(sorted, 90));
    std::printf("  p99    %8.0f ns\n", percentile(sorted, 99));
    std::printf("  p99.9  %8.0f ns\n", percentile(sorted, 99.9));
    std::printf("  max    %8.0f ns\n", sorted.back());
    std::printf("\nResting orders at end: %zu   (checksum %llu)\n", book.order_count(),
                static_cast<unsigned long long>(sink));
    std::printf("Raw samples written to %s\n", csv_path.c_str());
    return 0;
}
