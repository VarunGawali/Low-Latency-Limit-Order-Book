# Low-Latency Limit Order Book

A single-instrument limit order book and matching engine in C++20, with
price-time priority, built to be measured and then optimized step by step.
Python is used for tooling: latency analysis now, WebSocket market-data
streaming later.

> Status: **v0 baseline**. Correct matching, simple standard-library data
> structures. Every later optimization is measured against these numbers.

## Features (v0)

- Limit and market (IOC) orders
- Price-time priority: best price first, FIFO within a price level
- Cancel, plus modify with exchange-style priority rules:
  - same price and smaller size → reduced in place, keeps queue position
  - price change or larger size → cancel/replace, goes to the back of the queue (and may trade)
- Depth snapshots (`depth(side, n)`) for market-data feeds
- 22 GoogleTest cases covering matching, priority, cancel/modify and edge cases
- Per-operation latency benchmark with percentile output and raw CSV

## Design

```
            OrderBook
  ┌──────────────────────────────────┐
  │ bids_: map<Price, PriceLevel, >> │   best bid = bids_.begin()
  │ asks_: map<Price, PriceLevel, <> │   best ask = asks_.begin()
  │ orders_: unordered_map<Id,Order> │   O(1) lookup for cancel/modify
  └──────────────────────────────────┘
  PriceLevel: intrusive doubly linked FIFO of Order*  (head = oldest)
```

| Decision | Why |
|---|---|
| Integer tick prices (`int64`) | Exact comparisons, no floating-point rounding |
| Intrusive linked list per level | O(1) unlink on cancel, no per-node allocation |
| Trades written to a reused vector | No allocation on the hot path after warm-up |
| Single-threaded book | One matching thread per instrument, fed by a queue. No locks in the matcher |

| Operation | Complexity (v0) |
|---|---|
| Add (no cross) | O(log L), where L = number of price levels |
| Cancel | O(1) lookup + O(log L) if the level becomes empty |
| Match | O(log L + fills) |
| Best bid/ask | O(1) |

## Build

Requirements: CMake ≥ 3.20, Ninja, and GCC 11+, Clang 14+ or MSVC 2019+.
Tests fetch GoogleTest automatically.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

On Windows, `scripts\build.bat` does all three steps (it uses MSYS2 GCC if
installed, otherwise MSVC).

## Benchmark

```bash
./build/lob_bench 1000000 latencies.csv
python tools/analyze_latency.py latencies.csv --plot latency.png
```

Workload: 1.2M pre-generated messages (55% passive adds clustered around the
mid price, 35% cancels, 10% aggressive orders), 200k of them for warm-up.
Every operation is timed individually.

### Baseline results (v0)

| op | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|
| add | 200 ns | 300 ns | 600 ns | 900 ns |
| cancel | 400 ns | 600 ns | 800 ns | 1.1 µs |
| aggress | 200 ns | 500 ns | 800 ns | 1.4 µs |

Measured on Windows 11, GCC 13.2 `-O3 -march=native`, with about 200k resting
orders. **Caveats:** the Windows `steady_clock` ticks every 100 ns, so these
values are quantized; the next step is an `rdtsc` timer. The worst case
(about 18 ms) comes from `unordered_map` rehashing and OS scheduling, which is
a target for the memory-arena work below.

## Roadmap

- [x] **v0**: correct price-time matching engine, tests, benchmark harness
- [ ] `rdtsc`-based timing and CPU pinning for accurate tail latency
- [ ] Pre-allocated order pool / memory arena (no `new`/rehash on the hot path)
- [ ] Flat price-level array indexed by tick instead of `std::map`
- [ ] Lock-free SPSC ring buffer between gateway thread and matching thread
- [ ] TCP order-entry gateway (binary protocol) plus end-to-end latency
- [ ] Python WebSocket server streaming depth snapshots and trades
- [ ] `perf stat` cache-miss profiling (Linux) before and after each optimization

## Layout

```
include/lob/   public headers (types, order, events, order_book)
src/           order book implementation and demo
tests/         GoogleTest unit tests
bench/         latency benchmark
tools/         Python analysis scripts
scripts/       build helpers
```
