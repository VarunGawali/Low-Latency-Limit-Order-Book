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
//   - --prefetch=N (default 2, 0 = off) issues prefetch hints for the
//     messages N and 2N ahead while processing the current one, as the
//     matching engine does with commands queued in its input ring. The cost
//     of issuing them is inside each timed operation.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "lob/order_book.hpp"
#include "lob/timing.hpp"
#include "perf_counters.hpp"
#include "platform.hpp"
#include "workload.hpp"

// Constructor arguments for the book. Overridable so scripts/perf_compare.sh
// can build this same harness against older OrderBook versions:
//   v0: (empty)    v1: std::size_t{1} << 20    v2+: the default below
#ifndef LOB_BOOK_ARGS
#define LOB_BOOK_ARGS BookConfig{.max_orders = std::size_t{1} << 20}
#endif

using namespace lob;

namespace {

using bench::generate;
using bench::Msg;
using bench::Op;

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const std::size_t idx = static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size() - 1));
    return sorted[idx];
}

}  // namespace

// Older OrderBook versions (built by scripts/perf_compare.sh) have no
// large_pages(); report "n/a" for them.
template <class Book>
const char* large_pages_status(const Book& b) {
    if constexpr (requires { b.large_pages(); }) return b.large_pages() ? "yes" : "no";
    else return "n/a";
}

// Prefetch hints for upcoming messages (see MatchingEngine::prefetch_upcoming).
// Older OrderBook versions (built by scripts/perf_compare.sh) have no hints:
// for them this is a no-op and prefetch is reported as "n/a".
// Overridable so scripts/perf_compare.sh can build a no-prefetch baseline.
#ifndef LOB_PREFETCH
#define LOB_PREFETCH 2
#endif
constexpr std::size_t kDefaultPrefetch = LOB_PREFETCH;

template <class Book>
constexpr bool has_prefetch = requires(const Book& b) { b.prefetch_id(OrderId{}); };

template <class Book>
inline void prefetch_ahead(const Book& book, const std::vector<Msg>& msgs, std::size_t i, std::size_t d) {
    if constexpr (has_prefetch<Book>) {
        if (d == 0) return;
        if (i + 2 * d < msgs.size()) book.prefetch_id(msgs[i + 2 * d].id);
        if (i + d < msgs.size()) {
            const Msg& n = msgs[i + d];
            if (n.op == Op::Cancel) book.prefetch_order(n.id);
            else book.prefetch_level(n.side, n.price);
        }
    }
}

template <class Book>
std::string prefetch_status(std::size_t d) {
    if constexpr (has_prefetch<Book>) return d == 0 ? "off" : std::to_string(d);
    else return "n/a";
}

// Profiling mode for external profilers (VTune, perf stat) that count the whole
// process. Runs only what matters: generate the messages once, then for each
// repetition build a fresh book and replay the stream through it. No latency
// timing, calibration or CSV output, which would add noise.
//   --profile          generation + book construction + all order operations
//   --gen-only         identical, but skips the order operations
// counts(--profile) - counts(--gen-only) = cost of the order operations alone.
//
// --gen-only still streams through every message (reading the same fields the
// book would): the message array is ~38 MB, so reading it costs memory
// traffic of its own, and the baseline must include it so the subtraction
// leaves only the book's work.
volatile std::uint64_t g_stream_sink = 0;

int run_profile(const std::vector<Msg>& msgs, int reps, bool gen_only, std::size_t pf) {
    std::uint64_t sink = 0;
    const char* large = "n/a";
    for (int rep = 0; rep < reps; ++rep) {
        OrderBook book{LOB_BOOK_ARGS};
        large = large_pages_status(book);
        if (gen_only) {
            std::uint64_t x = 0;
            for (const Msg& m : msgs) {
                x += m.id ^ static_cast<std::uint64_t>(m.price) ^ m.qty ^ static_cast<std::uint64_t>(m.op) ^
                     static_cast<std::uint64_t>(m.side);
            }
            g_stream_sink = x;  // volatile store: the compiler can't drop the reads
        } else {
            for (std::size_t i = 0; i < msgs.size(); ++i) {
                const Msg& m = msgs[i];
                prefetch_ahead(book, msgs, i, pf);
                ExecResult r;
                switch (m.op) {
                    case Op::Add:
                    case Op::Aggress: r = book.add_order(m.id, m.side, OrderType::Limit, m.price, m.qty); break;
                    case Op::Cancel:  r = book.cancel_order(m.id); break;
                }
                sink += r.filled;
            }
        }
        sink += book.order_count();
    }
    std::printf("PROFILE mode=%s reps=%d ops=%zu large_pages=%s prefetch=%s checksum=%llu\n",
                gen_only ? "gen-only" : "full", reps,
                gen_only ? std::size_t{0} : msgs.size() * static_cast<std::size_t>(reps), large,
                prefetch_status<OrderBook>(pf).c_str(), static_cast<unsigned long long>(sink));
    return 0;
}

int main(int argc, char** argv) {
    // Positional: [samples] [csv_path]; flags anywhere: --profile, --gen-only, --reps=N, --prefetch=N
    std::vector<std::string> pos;
    bool profile = false, gen_only = false;
    int reps = 10;
    std::size_t pf = kDefaultPrefetch;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--profile") profile = true;
        else if (a == "--gen-only") profile = gen_only = true;
        else if (a.rfind("--reps=", 0) == 0) reps = std::atoi(a.c_str() + 7);
        else if (a.rfind("--prefetch=", 0) == 0) pf = std::strtoull(a.c_str() + 11, nullptr, 10);
        else pos.push_back(a);
    }
    const std::size_t warmup  = 200'000;
    const std::size_t samples = !pos.empty() ? std::strtoull(pos[0].c_str(), nullptr, 10) : 1'000'000;
    const std::string csv_path = pos.size() > 1 ? pos[1] : "latencies.csv";

    // Pin BEFORE generating messages. On hybrid CPUs (P-cores + E-cores) an
    // unpinned thread may generate on an E-core, whose counters lack most cache
    // events, which would skew the profile-minus-gen-only subtraction.
    const bool pinned = bench::pin_current_thread(2);

    std::printf("Generating %zu messages...\n", warmup + samples);
    const auto msgs = generate(warmup + samples, 42);
    if (profile) return run_profile(msgs, reps, gen_only, pf);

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

    OrderBook book{LOB_BOOK_ARGS};  // capacity >= max resting orders this workload reaches
    std::vector<std::uint64_t> ticks;
    std::vector<Op> ops;
    ticks.reserve(samples);
    ops.reserve(samples);
    bench::PerfCounters counters;

    std::uint64_t sink = 0;  // prevents the optimizer from discarding work
    const auto apply = [&](const Msg& m) {
        ExecResult r;
        switch (m.op) {
            case Op::Add:
            case Op::Aggress: r = book.add_order(m.id, m.side, OrderType::Limit, m.price, m.qty); break;
            case Op::Cancel:  r = book.cancel_order(m.id); break;
        }
        sink += r.filled;
    };

    for (std::size_t i = 0; i < warmup; ++i) {
        prefetch_ahead(book, msgs, i, pf);
        apply(msgs[i]);
    }

    counters.start();  // hardware counters cover the measured loop only
    for (std::size_t i = warmup; i < msgs.size(); ++i) {
        const Msg& m = msgs[i];
        const auto t0 = lob::timing::rdtsc();
        prefetch_ahead(book, msgs, i, pf);
        apply(m);
        const auto t1 = lob::timing::rdtsc();
        ticks.push_back(t1 - t0);
        ops.push_back(m.op);
    }
    counters.stop();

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
    // Hardware counters, normalized per operation (also printed as
    // machine-readable "PERF name value" lines for scripts/perf_compare.sh).
    const auto readings = counters.read();
    if (counters.any_available()) {
        std::printf("\nHardware counters, measured loop only (per operation):\n");
        const double n = static_cast<double>(samples);
        for (const auto& r : readings) {
            if (r.available) {
                std::printf("  %-18s %10.2f%s\n", r.name, r.value / n, r.multiplexed ? "  (multiplexed, scaled)" : "");
            } else {
                std::printf("  %-18s %10s\n", r.name, "n/a");
            }
        }
        for (const auto& r : readings) {
            if (r.available) std::printf("PERF %s %.0f\n", r.name, r.value);
        }
        std::printf("PERF ops %zu\n", samples);
    } else {
        std::printf("\nHardware counters: unavailable on this platform/VM\n");
    }

    std::printf("\nResting orders at end: %zu   (checksum %llu)   large pages: %s   prefetch: %s\n",
                book.order_count(), static_cast<unsigned long long>(sink), large_pages_status(book),
                prefetch_status<OrderBook>(pf).c_str());
    std::printf("Raw samples written to %s\n", csv_path.c_str());
    return 0;
}
