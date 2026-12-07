#!/usr/bin/env bash
# Compare hardware-counter profiles of the order book across versions.
#
#   scripts/perf_compare.sh [runs]          (default 5 runs per version)
#
# For each version (v0 = std::map + unordered_map, v1 = pool + open-addressing
# map, v2 = flat price ladder, v3 = 32-byte orders, 8-byte id slots, large
# pages, v4 = v3 + prefetching the next commands' memory), this exports that commit's order-book source (or the checkout),
# compiles TODAY's benchmark harness against it (same workload, same timing,
# same counters), runs it `runs` times, and prints the median of each counter
# per operation.
#
# Counters come from perf_event_open inside the benchmark, around the measured
# loop only (see bench/perf_counters.hpp). Needs Linux with the PMU visible to
# user space: kernel.perf_event_paranoid <= 2 (the script checks).
#
# Env: CXX (default g++), CXXFLAGS (default -O3 -march=native), KEEP=1 keeps
# the work dir, BUILD_ONLY=1 just builds $WORK/v*/lob_bench and stops
# (used by scripts/vtune_compare.ps1 on Windows).
set -euo pipefail

RUNS="${1:-5}"
CXX="${CXX:-g++}"
CXXFLAGS="${CXXFLAGS:--O3 -march=native}"
ROOT="$(git rev-parse --show-toplevel)"
WORK="${TMPDIR:-/tmp}/lob-perf-compare"
cd "$ROOT"

VERSIONS=(v0 v1 v2 v3 v4)
# WORKTREE = the current checkout, including uncommitted changes.
declare -A COMMIT=([v0]=fb569f5 [v1]=278a758 [v2]=0fb0429 [v3]=WORKTREE [v4]=WORKTREE)
# Constructor arguments per version (see LOB_BOOK_ARGS in bench/bench_order_book.cpp).
declare -A BOOK_ARGS=([v0]="" [v1]="std::size_t{1} << 20" [v2]="__default__" [v3]="__default__" [v4]="__default__")
# Extra defines: v3 is today's code with prefetching off (identical to the v3.1
# commit otherwise), so v3 -> v4 isolates the prefetch hints.
declare -A EXTRA_DEFS=([v3]="-DLOB_PREFETCH=0")

LIBS=()
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) LIBS+=(-ladvapi32) ;; esac  # large-page privilege calls

if [[ -r /proc/sys/kernel/perf_event_paranoid ]]; then
    paranoid=$(cat /proc/sys/kernel/perf_event_paranoid)
    echo "kernel.perf_event_paranoid = $paranoid"
    if (( paranoid > 2 )); then
        echo "  -> counters will be blocked for normal users. Run:"
        echo "     sudo sysctl kernel.perf_event_paranoid=2"
    fi
fi

rm -rf "$WORK"
mkdir -p "$WORK"

HARNESS=(bench/bench_order_book.cpp bench/perf_counters.hpp bench/platform.hpp bench/workload.hpp)
SUPPORT=(include/lob/timing.hpp include/lob/messages.hpp)  # added to old trees only if missing

for v in "${VERSIONS[@]}"; do
    dir="$WORK/$v"
    mkdir -p "$dir"
    if [[ "${COMMIT[$v]}" == WORKTREE ]]; then
        cp -r include src "$dir/"
    else
        git archive "${COMMIT[$v]}" include src | tar -x -C "$dir"
    fi
    mkdir -p "$dir/bench"
    for f in "${HARNESS[@]}"; do cp "$f" "$dir/bench/"; done
    for f in "${SUPPORT[@]}"; do [[ -e "$dir/$f" ]] || cp "$f" "$dir/$f"; done

    defs=()
    if [[ "${BOOK_ARGS[$v]}" != "__default__" ]]; then
        defs+=("-DLOB_BOOK_ARGS=${BOOK_ARGS[$v]}")
    fi
    [[ -n "${EXTRA_DEFS[$v]:-}" ]] && defs+=("${EXTRA_DEFS[$v]}")
    srcs=("$dir/src/order_book.cpp")
    [[ -e "$dir/src/huge_alloc.cpp" ]] && srcs+=("$dir/src/huge_alloc.cpp")  # v3+
    echo "building $v (${COMMIT[$v]})"
    # shellcheck disable=SC2086
    "$CXX" -std=c++20 $CXXFLAGS -DNDEBUG -I"$dir/include" -I"$dir/bench" "${defs[@]}" \
        "$dir/bench/bench_order_book.cpp" "${srcs[@]}" -o "$dir/lob_bench" "${LIBS[@]}"
done

if [[ "${BUILD_ONLY:-0}" == 1 ]]; then
    for v in "${VERSIONS[@]}"; do echo "built: $WORK/$v/lob_bench"; done
    exit 0
fi

for r in $(seq 1 "$RUNS"); do          # interleave versions so drift affects all equally
    for v in "${VERSIONS[@]}"; do
        echo "run $r/$RUNS: $v"
        "$WORK/$v/lob_bench" 1000000 /dev/null > "$WORK/$v/run$r.txt"
    done
done

python3 - "$WORK" "$RUNS" "${VERSIONS[@]}" <<'PY'
import re, statistics, sys
work, runs, versions = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
data = {}  # version -> metric -> [values per op]
for v in versions:
    m = {}
    for r in range(1, runs + 1):
        text = open(f"{work}/{v}/run{r}.txt").read()
        perf = dict((k, float(x)) for k, x in re.findall(r"^PERF (\S+) (\S+)$", text, re.M))
        ops = perf.pop("ops", None)
        for k, x in perf.items():
            m.setdefault(k, []).append(x / ops)
        for name in ("p50", "p99", "p99.9"):
            hit = re.search(rf"^\s+{re.escape(name)}\s+(\d+) ns", text, re.M)
            if hit:
                m.setdefault(f"{name} latency (ns)", []).append(float(hit.group(1)))
    data[v] = {k: statistics.median(xs) for k, xs in m.items()}

if not any(k for v in data for k in data[v] if "latency" not in k):
    print("\nNo hardware counters were available (VM without PMU access, or perf_event_paranoid > 2).")
metrics = []
for v in versions:
    for k in data[v]:
        if k not in metrics:
            metrics.append(k)
first, last = versions[0], versions[-1]
print(f"\nMedian of {runs} runs, per operation (counters cover the measured loop only)\n")
print(f"{'metric':<24}" + "".join(f"{v:>12}" for v in versions) + f"{first + '->' + last:>12}")
for k in metrics:
    row = f"{k:<24}"
    for v in versions:
        x = data[v].get(k)
        row += f"{x:>12.2f}" if x is not None else f"{'n/a':>12}"
    a, b = data[first].get(k), data[last].get(k)
    row += f"{(b - a) / a * 100:>+11.0f}%" if a and b is not None else f"{'':>12}"
    print(row)
ipc = {v: data[v]["instructions"] / data[v]["cycles"] for v in versions
       if "instructions" in data[v] and "cycles" in data[v]}
if ipc:
    print(f"{'IPC':<24}" + "".join(f"{ipc.get(v, float('nan')):>12.2f}" for v in versions))
for v in versions:
    if "L1d-load-misses" in data[v] and "L1d-loads" in data[v]:
        print(f"{v} L1d miss rate: {data[v]['L1d-load-misses'] / data[v]['L1d-loads'] * 100:.2f}%")
PY

[[ "${KEEP:-0}" == 1 ]] || rm -rf "$WORK"
