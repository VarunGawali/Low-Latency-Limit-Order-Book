# Low-Latency Limit Order Book

A single-instrument limit order book and matching engine in C++20, with
price-time priority, built to be measured and then optimized step by step.
Clients connect over TCP with a compact binary protocol. A Python service
streams the live book to browsers over WebSocket.

![Live order book streamed over WebSocket](docs/live-order-book.jpg)

> Status: **v4**. Price levels live in a flat per-tick array of 16-byte
> levels, orders are 32-byte records in a pre-allocated pool linked by 32-bit
> indices, and order lookup goes through a fixed-size open-addressing hash table
> with 8-byte slots, so placing, matching and cancelling never touch the heap. Large arrays
> use 2 MB pages where the OS allows. The engine prefetches the memory of
> commands queued behind the current one. Each version is measured against the
> previous one below, including with hardware counters.

## Features

- Limit and market (IOC) orders
- Price-time priority: best price first, FIFO within a price level
- Cancel, plus modify with exchange-style priority rules:
  - same price and smaller size → reduced in place, keeps queue position
  - price change or larger size → cancel/replace, goes to the back of the queue (and may trade)
- Depth snapshots (`depth(side, n)`) for market-data feeds
- Fixed capacity and price band (`BookConfig`), with pre-trade `BookFull` / `InvalidPrice` rejects
- Lock-free SPSC ring buffer for passing messages between threads
- Threaded pipeline: gateway → matching engine → publisher, connected by SPSC rings, with per-stage latency tracing
- TCP order-entry server (`lob_server`) with a binary protocol, maker/taker fills, cancel-on-disconnect, plus C++ and Python clients
- Market-data feed (snapshot + gap-free sequenced updates) and a Python WebSocket server with conflation and a live depth page
- 82 GoogleTest cases (randomized differential, invariant and loopback-TCP tests) and 12 Python tests, including an end-to-end run against the real server
- Per-operation latency benchmark (fenced `rdtsc`, pinned thread) with percentiles and raw CSV

## Design

```
            OrderBook
  ┌───────────────────────────────────┐
  │ bids_: BookSide                   │   PriceLevel[tick] + bitmap, cached best
  │ asks_: BookSide                   │   (same, best = lowest)
  │ pool_: ObjectPool<Order>          │   all Order storage, allocated once
  │ ids_:  OrderIdMap (Id -> Order*)  │   open addressing, O(1) cancel/modify lookup
  └───────────────────────────────────┘
  PriceLevel: intrusive doubly linked FIFO of Order*  (head = oldest)
```

| Decision | Why |
|---|---|
| Integer tick prices (`int64`) | Exact comparisons, no floating-point rounding |
| Intrusive linked list per level | O(1) unlink on cancel, no per-node allocation |
| [`BookSide`](include/lob/book_side.hpp): flat array, one level per tick in a fixed price band | O(1) level access, no allocation when a new price appears, neighbouring prices share cache lines. Costs 4 MB per side for 2^17 ticks, and out-of-band prices are rejected (like exchange price bands) |
| [`LevelBitmap`](include/lob/level_bitmap.hpp): two-level bitmap of non-empty levels | When the best level empties, the next one is found with `tzcnt`/`lzcnt` and a scan of at most 32 summary words, with no tree |
| [`ObjectPool`](include/lob/object_pool.hpp): one contiguous array plus a free-list stack | No `new`/`delete` per order. Pages are touched at startup, not on the hot path. LIFO reuse hands out cache-warm slots |
| [`OrderIdMap`](include/lob/order_id_map.hpp): linear probing, load ≤ 0.5, Fibonacci hashing | Never rehashes, `{key, value}` share a cache line, backward-shift deletion (no tombstones), so lookups stay fast after millions of cancels |
| Trades written to a reused vector | No allocation on the hot path after warm-up |
| Single-threaded book | One matching thread per instrument, fed by a queue. No locks in the matcher |
| [`SpscRing`](include/lob/spsc_ring.hpp): lock-free single-producer/single-consumer queue | Feeds that matching thread. Plain loads and stores with acquire/release ordering, no CAS. Indices on separate cache lines, and each side caches the other's index |
| Two-stage software prefetch of queued commands ([`MatchingEngine::prefetch_upcoming`](include/lob/matching_engine.hpp)) | A cancel is two dependent DRAM misses (id slot, then Order). The engine `peek`s its input ring: 2d commands ahead it prefetches the id slot, d ahead it reads that (now cached) slot and prefetches the Order or price level. Only hints: results are identical with it off |

| Operation | v0 (`std::map`) | v2 (flat ladder) |
|---|---|---|
| Add (no cross) | O(log L) | O(1) |
| Cancel | O(1) + O(log L) if the level empties | O(1) + O(B/4096) bitmap scan if the best level empties |
| Match | O(log L + fills) | O(levels crossed + fills) |
| Best bid/ask | O(1) | O(1) |

L = number of active price levels, B = band width in ticks.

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

### v1 → v2: flat price-level array

Same method (median of 5 alternating runs), all operations, in ns:

| | mean | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| v1 (`std::map` levels) | 175 | 153 | 278 | 380 | 536 |
| v2 (flat ladder + bitmap) | 165 | 147 | 263 | 355 | 490 |
| change | −6% | −4% | −5% | −7% | −9% |

Per operation (one representative run each), p50 / p99 / p99.9:

| op | v1 | v2 |
|---|---|---|
| add | 138 / 286 / 437 | 141 / 278 / 412 |
| cancel | 239 / 435 / 593 | 182 / 388 / 531 |
| aggress | 145 / 409 / 633 | 146 / 331 / 478 |

**Why the gain is modest:** in this workload only about 100–200 price levels
are active, clustered around the mid price, so v1's `std::map` was a shallow,
cache-hot tree (about 7 levels deep). The flat array mainly helps operations
that create or delete levels: cancels that empty a level (p50 −24%) and
aggressive orders that sweep levels (p99 −19%). Adds that join an existing
level barely change. The structural benefit is that **no operation allocates
any more**, so latency no longer depends on the state of the heap.

The remaining cost is mostly cache misses: about 200k resting orders (one
64-byte cache line each, about 13 MB) plus a 32 MB id table don't fit in cache.
The hardware counters below confirm this.

Measured on Windows 11 (laptop, TSC 2.69 GHz), GCC 13.2 `-O3 -march=native`.
Run-to-run variation is about ±10%, which is about the size of the v1 → v2
change, so the per-operation differences above are the more reliable signal.
Treat all of these as relative results, not absolute claims.

### Hardware counters: v0 → v3.1 (Intel VTune)

Counted on the CPU's performance-monitoring unit (i7-12700H performance core)
with Intel VTune. Each version is built from its own source but with today's
benchmark harness, so all five run identical code apart from the order book.
All five produce the same checksum, so they match orders identically.

VTune counts the whole process, so each version is profiled twice:
`--profile` (generate 1.2M messages, build a fresh book, replay the stream; 10
repetitions) and `--gen-only` (the same, including reading every message, but
without any order operations). The difference, divided by the 12M operations,
is the cost of the order book alone. The process is pinned to one P-core
*before* generating, so both runs count on the same core type (E-cores lack
most cache events). Median of 3 interleaved runs.

| per order operation | v0 | v1 | v2 | v3 | v3.1 | v0 → v3.1 |
|---|---|---|---|---|---|---|
| cycles | 452 | 145 | 91.3 | 88.2 | 92.7 | **−79%** |
| instructions | 654 | 222 | 165 | 171 | 178 | −73% |
| loads | 173 | 64.2 | 47.2 | 51.0 | 52.1 | −70% |
| L1 load misses | 5.10 | 1.48 | 1.15 | 1.12 | 1.11 | **−78%** |
| L2 load misses | 2.26 | 1.11 | 1.08 | 1.08 | 1.11 | **−51%** |
| L3 load misses | 1.52 | 0.97 | 0.96 | 0.91 | 0.89 | −41% † |
| dTLB page walks | 0.90 | 1.07 | 1.06 | 1.03 | 0.98 | +9% † |
| branch mispredicts | 4.01 | 2.22 | 1.03 | 1.02 | 1.04 | −74% |
| IPC | 1.45 | 1.53 | 1.80 | 1.94 | 1.92 | |
| L1 miss rate (of loads) | 2.95% | 2.31% | 2.45% | 2.19% | 2.14% | |

Run-to-run spread is ≤ 7% for instructions, loads, L1/L2 misses and branch
mispredicts, but 5–20% for cycles. † v0's L3 and TLB counts vary a lot between
runs (29% and 46%), so those two v0 → v3.1 changes are rough. Differences
between v2, v3 and v3.1 are all within the noise.

**What the counters say:**
- **v0 → v1 is the big step.** Replacing `unordered_map` (one heap node per
  order, pointer-chasing buckets, periodic rehash) with the pool plus
  open-addressing map removes about two thirds of all instructions and loads,
  and 71% of L1 misses.
- **Most of the L1 drop is doing less work, some is better locality.** Loads
  fell 70%, L1 misses 78%; the miss rate improved from 2.95% to about 2.1%.
- **v1 → v2 (flat price ladder)** mostly cut branch mispredicts (−54%) and
  instructions (−26%). Tree traversal in `std::map` is branchy; an array index
  isn't.
- **What's left is about one DRAM access per operation.** From v1 on, nearly
  every L1 miss also misses L2 (93–99%) and most go to DRAM. These are
  random accesses into the book's large structures: the id table, the order
  pool, and a cancelled order's queue neighbours. There's no locality for
  caches to exploit.
- **v3 and v3.1 didn't move that number** (all changes within noise):
  - v3 halved `Order` (64 → 32 B, 32-bit index links) and `PriceLevel`
    (32 → 16 B).
  - v3.1 halved the id table (16 → 8-byte slots: a 32-bit hash tag plus a pool
    index, with the full id verified in the `Order`), taking it from 32 MB to
    16 MB, under the 24 MB L3.
  - Both halve memory use, but a random access costs one cache line whatever
    the object size, and the hot data still doesn't fit in cache alongside
    everything else.
- **Measurement lessons along the way:**
  - The process must be pinned before generating input, because E-cores can't
    count most cache events.
  - The baseline must also read the 38 MB input stream. Before that fix, about
    0.3 L1 misses per operation from reading input were charged to the book.
- Large pages are implemented (`huge_alloc.cpp`) but weren't active in these
  runs: Windows needs the "Lock pages in memory" user right.

Reproduce (Windows, VTune installed, elevated PowerShell for the collection):

```powershell
$env:TMPDIR = "$env:LOCALAPPDATA\Temp\lobperf"; $env:BUILD_ONLY = 1; bash scripts/perf_compare.sh
powershell -ExecutionPolicy Bypass -File scripts\vtune_compare.ps1     # run as administrator
python tools\vtune_summary.py "$env:LOCALAPPDATA\Temp\lobperf\lob-perf-compare\vtune"
```

On Linux with PMU access, `scripts/perf_compare.sh` does the same with
in-process `perf_event_open` counters (no VTune needed). WSL2 does **not**
work for this: Hyper-V doesn't expose the PMU to the VM on this CPU (`dmesg`:
"no PMU driver, software events only"), even with `hardwarePerformanceCounters`
enabled.

### v4: prefetching the next commands' memory

The counters above left about one DRAM access per operation: random reads of
the id-table slot and, for cancels, of the `Order` the slot points to (two
*dependent* misses). Shrinking the structures (v3, v3.1) didn't help, so v4
hides the latency instead. The engine already has the upcoming commands in
its input ring, so while processing command *i* it uses
[`SpscRing::peek`](include/lob/spsc_ring.hpp) to look ahead:

- command *i + 2d*: prefetch its id-table slot
- command *i + d*: that slot is cached by now, so read it and prefetch the
  `Order` (cancel/modify) or the price level (new order)

[`prefetch_upcoming`](include/lob/matching_engine.hpp) does this in the engine,
and `lob_bench --prefetch=N` does the same over the benchmark's message array.
The hints change no state, and every distance produces the same checksum and
event stream (tested).

**Per-operation latency** (fenced `rdtsc` per operation, median of 5
interleaved runs, ns):

| | mean | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| no prefetch | 440 | 379 | 651 | 967 | 1,382 |
| d = 2 (default) | 311 | 271 | 420 | 815 | 1,335 |
| d = 4 | 347 | 305 | 448 | 885 | 1,410 |
| d = 8 | 325 | 283 | 429 | 847 | 1,330 |
| change at d = 2 | **−29%** | **−28%** | **−35%** | −16% | −3% |

By operation (one run, d = 8, p50 / p99 / p99.9 in ns): cancel 569 / 935 /
1,384 → **297 / 547 / 822**; add 365 / 572 / 996 → 257 / 510 / 740; aggressive
orders unchanged (429 → 446 p50). Aggressors touch the opposite side's best level
and the resting makers at its head, which aren't prefetched.

**Hardware counters** (VTune, same method as above, per operation, median of
3 runs):

| | no prefetch | d = 2 | d = 4 | d = 8 |
|---|---|---|---|---|
| cycles | 90.3 | 87.5 | 92.8 | 95.7 |
| instructions | 188 | 229 | 229 | 230 |
| L1 load misses | 1.04 | ≈ 0 | ≈ 0 | ≈ 0 |
| L2 load misses | 1.09 | ≈ 0 | ≈ 0 | ≈ 0 |
| L3 load misses | 0.73 | ≈ 0 | ≈ 0 | ≈ 0 |
| dTLB page walks | 0.88 | 0.86 | 0.86 | 0.88 |
| branch mispredicts | 1.03 | 1.32 | 1.49 | 1.49 |

("≈ 0": within ±0.2 of zero after subtracting the gen-only baseline.)

**What this shows:**
- **The demand misses are gone.** The book's own loads no longer start cache
  misses: the line is either already in L1 or on its way (a load that finds
  its line still arriving counts as a fill-buffer hit, not a miss, so "≈ 0"
  doesn't mean every wait is hidden). The DRAM traffic still happens, but it
  starts a few commands earlier. TLB walks don't change because the
  prefetches do the walks.
- **Latency improves, throughput mostly doesn't.** In the profile run
  (operations back to back, unfenced), cycles per operation barely move. The
  out-of-order core was already overlapping one operation's DRAM miss with
  the next operations' work. The hints add ~40 instructions and ~0.3
  mispredicts per operation, which eats most of what's saved. When each operation is
  measured on its own (fenced `rdtsc`), nothing overlaps, every miss is paid
  in full, and that's where prefetching pays: about −30% mean/p50.
  A matching engine cares about the second case: the latency of each order.
- **It needs a backlog.** With an empty input ring there is nothing to look
  ahead at, so a lone order arriving at an idle engine gets no benefit. It
  helps exactly when commands queue up, which is when latency grows. In the
  threaded pipeline under load (`lob_bench_pipeline --prefetch=0` vs `2`,
  2 runs) the engine's per-command time fell from p50 ~610–700 ns to
  ~460–490 ns and p90 ~1.0–1.1 µs to ~0.7 µs, and sustained throughput rose
  from 0.72–0.82 to 0.84–0.88 M commands/s.
- **Longer distances don't help.** d = 2 did as well as or better than 4 and
  8 on every measure. Larger distances add instructions and mispredicts
  without removing more misses, and they need a deeper backlog in the ring.
- **Check the generated code.** GCC 13 at `-O2`/`-O3` silently deleted every
  `__builtin_prefetch` in the benchmark loop: the first VTune run showed no
  change at all, and `objdump` showed no `prefetcht0` instructions.
  [`prefetch.hpp`](include/lob/prefetch.hpp) now uses an `asm volatile`
  `prefetcht0` that the compiler can't remove.

These runs were on the same laptop but on a different day from the tables
above, and absolute latencies were ~2x higher throughout (no-prefetch p50
379 ns vs 147 ns for v2 earlier), most likely a different power/frequency
state. Only compare numbers within one table. Reproduce:

```powershell
$env:TMPDIR = "$env:LOCALAPPDATA\Temp\lobperf"; $env:BUILD_ONLY = 1; bash scripts/perf_compare.sh   # v3 = prefetch off, v4 = on
powershell -ExecutionPolicy Bypass -File scripts\vtune_compare.ps1 -Versions v3,v4                  # as administrator
python tools\vtune_summary.py "$env:LOCALAPPDATA\Temp\lobperf\lob-perf-compare\vtune"
```

## Inter-thread queue: lock-free SPSC vs. mutex

```bash
./build/lob_bench_spsc 2 4      # producer CPU, consumer CPU
```

[`SpscRing`](include/lob/spsc_ring.hpp) is compared against
[`MutexRing`](bench/mutex_ring.hpp): the same ring buffer, storage and API,
with every operation taking a `std::mutex`. Any difference comes purely from
synchronization. Setup: a 4096-slot ring of 32-byte messages, two
busy-spinning threads pinned to different physical P-cores.

- **Throughput:** the producer floods 20M messages (median of 3).
- **Latency:** 1M ping-pongs over two queues. One-way latency is half the
  round trip, timed with `rdtsc` on one core, so no cross-core clock sync is
  needed.

Median of 3 runs on CPUs 2 → 4:

| | throughput | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| mutex | 5.6 M msg/s | 781 ns | 1,193 ns | 3,750 ns | 10.9 µs |
| **SPSC (lock-free)** | **14.1 M msg/s** | **260 ns** | **298 ns** | **317 ns** | 1.5 µs |
| improvement | 2.5× | 3× | 4× | **12×** | 7× |

**What the numbers show:**
- The biggest win is in the **tail**. Under contention the mutex makes the
  other thread wait (and on Windows can put it to sleep), so p99 lands in
  microseconds. The lock-free ring's p99 stays within about 20% of its
  median.
- About 230 ns one-way is the cost of moving cache lines between two P-cores
  on this laptop, not the cost of the queue code. With both threads on
  **hyperthreads of the same core** (CPUs 2 and 3, which share L1/L2), the
  same ring does **82 M msg/s at 70 ns one-way**. On a server CPU with a
  faster interconnect, cross-core numbers would be lower.
- Ring throughput varies (13–29 M msg/s across runs) because in a flood test
  the consumer keeps catching up to the producer, so the index cache line
  bounces on almost every message. Batching publishes would amortize that.

Correctness: single-threaded semantics tests, a layout test that keeps the
indices on separate cache lines, and a 5M-message two-thread stress test (run
50× in a row) that checks order and detects torn reads. ThreadSanitizer isn't
available on MinGW, so running the stress test under TSan on Linux is a
to-do.

## Threaded pipeline: gateway → engine → publisher

```
gateway thread ──SpscRing<Command>──▶ engine thread ──SpscRing<Event>──▶ publisher thread
   (CPU 2)                              (CPU 4)                           (CPU 6)
```

- [`MatchingEngine`](include/lob/matching_engine.hpp) owns the `OrderBook`
  and is the only thread that touches it. `process()` turns one
  [`Command`](include/lob/messages.hpp) into zero or more `Trade` events
  followed by exactly one `Exec` report. `run()` is the spin loop between the
  two rings. It applies backpressure (waits) when the outbound ring is full,
  never drops events, and drains the inbound ring before stopping.
- Messages are fixed-size and trivially copyable (32-byte commands, 80-byte
  events), so a ring slot copy is a `memcpy`.
- Tested by running 200k commands through real threads and tiny 64-slot rings
  (constant backpressure on both hops) and checking that the event stream
  matches single-threaded processing **field for field**. The test passed 30
  repeats in a row.

```bash
./build/lob_bench_pipeline [gateway_cpu engine_cpu publisher_cpu] [--high-priority]
```

The gateway replays the shared order flow at a fixed rate (or floods it), and
three `rdtsc` stamps per command give a per-stage breakdown. The TSC is
synchronized across cores on modern x86, and no run produced a negative
cross-core delta.

Paced at 1M commands/s, process priority HIGH, in ns:

| stage | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|
| hop in (gateway → engine) | 279 | 352 | 28,002 | 112,954 |
| match (book + event emission) | 202 | 391 | 496 | 670 |
| hop out (engine → publisher) | 291 | 347 | 3,568 | 53,948 |
| **end-to-end** | **802** | **1,023** | 41,085 | 115,514 |

Maximum sustained throughput (flood): **about 2.7M commands/s**, limited by
the engine. Each command costs about 200 ns of matching plus about 170 ns of
cross-core queue traffic on the engine's side.

**What this shows:**
- **The median is dominated by communication, not matching.** Two cross-core
  hops (about 280 ns each) cost more than the order book work (about 200 ns).
  Placing threads on cores that share cache, or merging stages, matters more
  than further tuning the book.
- **The tail is the operating system.** Matching p99 stays around 500 ns, but
  end-to-end p99 is tens of µs. The benchmark's diagnostics show why:
  - the gateway thread logs thousands of late sends (descheduled for up to
    about 700 µs, then bursting to catch up)
  - the engine almost never stalls (≤ 6 gaps over 20 µs per run)
  - one OS hiccup delays *every* command queued behind it, which is why a
    pipeline's tail is much worse than the per-operation numbers suggest
- **Process priority helps a lot:** across runs, end-to-end p99 is
  40–480 µs at normal priority and 28–73 µs at `HIGH_PRIORITY_CLASS`.
  Outbound-hop p99 drops about 10×.
- **Measurement note:** the SPSC ping-pong benchmark above is closed-loop, so
  a stall only delays one sample there ("coordinated omission"). This
  open-loop, paced benchmark exposes stalls. Latency here is measured from the
  *actual* send time, so gateway stalls are counted separately as late sends,
  not folded into end-to-end latency.

Production systems remove most of this tail with dedicated cores (Linux
`isolcpus`/`nohz_full`, IRQ affinity, real-time scheduling). None of that is
available on a Windows laptop, so these tail numbers are an upper bound.

## TCP order entry

```bash
./build/lob_server 9000                        # gateway + engine; Ctrl+C to stop
python tools/order_client.py 127.0.0.1 9000    # demo: rest, sweep two levels, fills to both sides, cancel
```

```
client ─TCP─▶ gateway thread ─SPSC─▶ engine thread ─SPSC─▶ gateway thread ─TCP─▶ client
```

**Protocol** ([`protocol.hpp`](include/lob/net/protocol.hpp)): fixed-size,
packed, little-endian binary messages, similar in spirit to NASDAQ OUCH. Every
message starts with `{u16 length, u8 type}`, so the receiver can split the TCP
byte stream into messages.

| direction | message | bytes |
|---|---|---|
| client → server | `N` NewOrder, `X` Cancel, `M` Modify | 36 / 20 / 36 |
| server → client | `E` ExecReport (exactly one per request), `F` Fill (one per execution, sent to each side) | 32 / 36 |

**Gateway** ([`gateway.cpp`](src/gateway.cpp)): one thread runs a
non-blocking `poll` loop. It is the only producer of the engine's input ring
and the only consumer of its output ring, so both stay single-producer/
single-consumer. What it handles:
- **Client order ids**: each session uses its own ids, which the gateway maps
  to engine-wide ids. A duplicate id, or a cancel/modify of an unknown id, is
  rejected locally without reaching the engine.
- **Fills to both sides**: the resting order gets `liquidity = A` (added), the
  aggressor gets `R` (removed), and both carry the same `match_id`.
- **Cancel-on-disconnect**: a dropped session's resting orders are cancelled,
  so a crashed client doesn't leave stale quotes in the book.
- **Robustness**: a malformed message drops only that session. A client that
  stops reading is cut off once 4 MB of output is queued. If the engine backs
  up, the gateway keeps draining engine events while it waits, so the two
  threads can't deadlock.
- `TCP_NODELAY` on both ends. Nagle's algorithm would otherwise hold small
  messages back to batch them, adding milliseconds.

Tests ([`test_gateway.cpp`](tests/test_gateway.cpp)) run real sockets on an
OS-assigned port: fills to both sessions, modify, local rejects, id reuse,
**messages split one byte per TCP segment** and coalesced into one write, a
malformed session not affecting others, cancel-on-disconnect, and a
10k-order pipelined burst answered in order. All of this passed 20 repeats in
a row.

### Round-trip latency over loopback

```bash
./build/lob_bench_gateway
```

The client stamps `rdtsc` into `user_ref`, and the gateway echoes it on the
ExecReport. 100k measured requests per run of the shared order flow. The
gateway busy-polls, and all threads are pinned. Two runs, in µs:

| client mode | throughput | p50 | p90 | p99 |
|---|---|---|---|---|
| blocking receive, paced 10k/s | 10k/s | 53 | ~415 | ~1,400 |
| **busy-poll receive**, paced 10k/s | 10k/s | **40** | **50** | 255–305 |
| blocking, flood, 1 message per `send()` | ~105k/s | – | – | – |
| busy-poll, flood, **16 messages per `send()`** | **710–780k/s** | 98–108 | 170–210 | ~1,600 |

**Where the time goes:**
- **The kernel TCP stack sets the floor.** About 40 µs round trip at best,
  against about 0.8 µs for the same path through in-process rings. The engine
  is not the limit; it sustains 2.7M commands/s.
- **Thread wake-ups dominate the tail.** A receiver that sleeps in `recv()`
  pays the OS wake-up on every message (p90 about 415 µs). Busy-polling cuts
  p90 to 50 µs.
- **System-call cost caps throughput.** One `send()` per message saturates at
  about 105k requests/s. Batching 16 messages per call gives about 750k/s with
  the same gateway, so per-call kernel overhead is the bottleneck.
- **Trade-off found along the way:** with busy-poll on, a sender thread and a
  receiver thread spinning on the same socket contend inside the Windows
  kernel. Unbatched sender throughput dropped to about 40k/s. A production
  client would use one thread doing non-blocking I/O for both directions.

This is why trading firms use kernel-bypass networking (Solarflare
Onload/`ef_vi`, DPDK) for order entry. Linux loopback is also typically
several times faster than Windows'.

## Market data: WebSocket order book streaming

```bash
./build/lob_server 9000                          # orders on 9000, market-data feed on 9001
python marketdata/ws_server.py                   # binary feed -> WebSocket, http://127.0.0.1:8765
python marketdata/simulate_flow.py --rate 300    # synthetic order flow to watch
```

```
engine ─Level/Trade events─▶ gateway ─binary feed (TCP)─▶ ws_server.py ─JSON (WebSocket)─▶ browsers
         (every changed level)   (book copy, snapshots,     (rebuilds book,
                                  sequence numbers)          conflates every 100 ms)
```

**Engine** ([`matching_engine.hpp`](include/lob/matching_engine.hpp)): with
`publish_levels` on, every command emits a `Level` event for each price level
it changed, carrying the level's new total quantity and order count. That
includes the maker levels a sweep consumed, the level a cancelled order left,
and both the old and new levels of a modify. A test rebuilds the book purely
from these events over 100k random commands and compares it level for level
with the engine's real book. It's off by default, so pure matching benchmarks
don't pay for it.

**Feed** ([`protocol.hpp`](include/lob/net/protocol.hpp), served by the
gateway on a second port): a subscriber first receives `Snapshot{seq, n}` and
`n` level messages, then a live stream of `Level` and `Trade` messages with
**consecutive sequence numbers**. The gateway keeps its own copy of the levels
from the event stream, so snapshots never touch the engine thread. Tests
verify there is no gap or overlap between snapshot and stream: a subscriber
joining after 3,000 orders ends up with exactly the same book as one that
watched from the start. A subscriber that falls behind is disconnected and
must resubscribe for a fresh snapshot.

**WebSocket server** ([`ws_server.py`](marketdata/ws_server.py), asyncio and
`websockets`):
- [`feed.py`](marketdata/feed.py) parses the binary feed with `struct` and
  rebuilds the book. A sequence gap or corrupt frame triggers a reconnect and a
  fresh snapshot, and every browser gets the new snapshot.
- **Conflation**: the engine can change a level thousands of times a second,
  but a screen only needs the latest state. Changes collect in a dict keyed by
  `(side, price)` (last write wins) and go out as one batch per interval.
  Trades are events, not state, so they are never merged.
- New browsers get a full snapshot, then batches. Slow browsers can't stall
  the others (`websockets.broadcast` never blocks).
- It also serves the live page ([`static/index.html`](marketdata/static/index.html)):
  a depth ladder with cumulative-size bars, markers on changed levels, spread
  and mid, a trades tape, and live engine-updates vs. sent-after-conflation
  counters.

In the demo above (300 orders/s), the engine produced about 280 level
updates/s and about 180/s were sent after 100 ms conflation. The saving grows
with update rate, because more changes to the same level fall inside each
interval.

Tests ([`test_marketdata.py`](marketdata/test_marketdata.py), stdlib
`unittest`) cover the parser at every possible TCP split point, snapshot/live
and gap handling, and conflation semantics. They also include an
**end-to-end test** that starts the real `lob_server`, sends orders over the
binary order protocol and checks what a WebSocket client receives:

```bash
LOB_SERVER=build/lob_server python -m unittest discover -s marketdata -v
```

## Roadmap

- [x] **v0**: correct price-time matching engine, tests, benchmark harness
- [x] `rdtsc`-based timing and CPU pinning for accurate tail latency
- [x] **v1**: pre-allocated order pool and open-addressing id map (no `new`/rehash for orders)
- [x] **v2**: flat price-level array plus two-level bitmap instead of `std::map` (no allocation on any path)
- [x] Lock-free SPSC ring buffer, benchmarked against a mutex-guarded ring
- [x] Threaded pipeline: gateway → SPSC → matching engine → SPSC → publisher, with per-stage latency tracing
- [ ] Re-run the pipeline on Linux with isolated cores to separate OS jitter from engine latency
- [x] TCP order-entry gateway: binary protocol, `lob_server`, C++/Python clients, round-trip benchmark
- [x] Market-data feed plus Python WebSocket server streaming depth and trades, with conflation and a live page
- [x] Hardware-counter profiling of v0–v3 (Intel VTune; Linux `perf_event_open` script ready)
- [x] **v3**: 32-byte `Order` with index links, 16-byte `PriceLevel`, large-page allocator (half the memory; no measurable speedup)
- [x] **v3.1**: 8-byte tagged-index id-table slots, 32 → 16 MB (half the memory; no measurable speedup)
- [ ] Measure with large pages enabled (needs the "Lock pages in memory" right on Windows, or Linux)
- [x] **v4**: two-stage software prefetch of queued commands (id slot, then order/level): demand cache misses ≈ 0, per-operation latency −29% mean / −28% p50 / −35% p90
- [ ] Prefetch for aggressive orders too (the resting makers at the opposite best level)

## Layout

```
include/lob/      order book, memory structures, SPSC ring, matching engine
include/lob/net/  wire protocol, sockets, TCP gateway, client
src/              order book, gateway, lob_server, demo
tests/            GoogleTest unit and integration tests
bench/            order book, queue, pipeline and TCP benchmarks
marketdata/       Python feed parser, WebSocket server, live page, order-flow simulator, tests
tools/            Python order-entry client and latency analysis
docs/             screenshots
scripts/       build helpers
```
