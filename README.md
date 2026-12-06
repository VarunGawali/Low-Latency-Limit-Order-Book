# Low-Latency Limit Order Book

A single-instrument limit order book and matching engine in C++20, with
price-time priority, built to be measured and then optimized step by step.
Python is used for tooling: latency analysis now, WebSocket market-data
streaming later.

> Status: **v1**. Orders live in a pre-allocated pool and are looked up
> through a fixed-size open-addressing hash map, so the hot path makes no
> heap allocations for orders. Measured against the v0 baseline below.

## Features

- Limit and market (IOC) orders
- Price-time priority: best price first, FIFO within a price level
- Cancel, plus modify with exchange-style priority rules:
  - same price and smaller size → reduced in place, keeps queue position
  - price change or larger size → cancel/replace, goes to the back of the queue (and may trade)
- Depth snapshots (`depth(side, n)`) for market-data feeds
- Fixed capacity with a pre-trade `BookFull` reject
- 31 GoogleTest cases, including randomized differential and invariant tests
- Per-operation latency benchmark (fenced `rdtsc`, pinned thread) with percentiles and raw CSV

## Design

```
            OrderBook
  ┌───────────────────────────────────┐
  │ bids_: map<Price, PriceLevel, >>  │   best bid = bids_.begin()
  │ asks_: map<Price, PriceLevel, <>  │   best ask = asks_.begin()
  │ pool_: ObjectPool<Order>          │   all Order storage, allocated once
  │ ids_:  OrderIdMap (Id -> Order*)  │   open addressing, O(1) cancel/modify lookup
  └───────────────────────────────────┘
  PriceLevel: intrusive doubly linked FIFO of Order*  (head = oldest)
```

| Decision | Why |
|---|---|
| Integer tick prices (`int64`) | Exact comparisons, no floating-point rounding |
| Intrusive linked list per level | O(1) unlink on cancel, no per-node allocation |
| [`ObjectPool`](include/lob/object_pool.hpp): one contiguous array plus a free-list stack | No `new`/`delete` per order. Pages are touched at startup, not on the hot path. LIFO reuse hands out cache-warm slots |
| [`OrderIdMap`](include/lob/order_id_map.hpp): linear probing, load ≤ 0.5, Fibonacci hashing | Never rehashes, `{key, value}` share a cache line, backward-shift deletion (no tombstones), so lookups stay fast after millions of cancels |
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
mid price, 35% cancels, 10% aggressive orders), 200k of them for warm-up,
ending with about 200k resting orders. Every operation is timed on its own
with a fenced `rdtsc` calibrated against `steady_clock`, and the timer's own
cost (about 22 ns) is subtracted. The benchmark thread is pinned to one core
at raised priority.

### v0 → v1: object pool + open-addressing id map

Median of 5 runs each, with v0 and v1 run alternately to cancel out machine
drift. All operations, in ns:

| | mean | p50 | p90 | p99 | p99.9 | max |
|---|---|---|---|---|---|---|
| v0 (`unordered_map<Id, Order>`) | 284 | 204 | 498 | 743 | 1,013 | 17.8 ms |
| v1 (pool + `OrderIdMap`) | 184 | 157 | 278 | 378 | 532 | 0.42 ms |
| change | −35% | −23% | −44% | **−49%** | **−47%** | **42× lower** |

Per operation (one representative run each):

| op | v0 p50 / p99 / p99.9 | v1 p50 / p99 / p99.9 |
|---|---|---|
| add | 154 / 539 / 741 | 156 / 295 / 436 |
| cancel | 366 / 815 / 1,020 | 208 / 427 / 582 |
| aggress | 158 / 813 / 1,304 | 163 / 405 / 637 |

**Interpretation:**
- The ~18 ms worst case in v0 was `unordered_map` rehashing all ~10⁵ nodes
  during an `add`. v1 never rehashes, and its remaining sub-ms spikes are OS
  interrupts.
- Cancel benefits most (p50 −43%): v0 frees a heap node and walks a bucket
  chain, while v1 does a probe within one cache line plus a free-list push.
- Median `add` barely changes. The improvement is in the tail, which is what
  matters for a matching engine.

Measured on Windows 11 (laptop, TSC 2.69 GHz), GCC 13.2 `-O3 -march=native`.
Run-to-run variation is about ±10%. Treat these as relative results, not
absolute claims.

## Roadmap

- [x] **v0**: correct price-time matching engine, tests, benchmark harness
- [x] `rdtsc`-based timing and CPU pinning for accurate tail latency
- [x] **v1**: pre-allocated order pool and open-addressing id map (no `new`/rehash for orders)
- [ ] Flat price-level array indexed by tick instead of `std::map` (removes the last per-level allocation)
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
