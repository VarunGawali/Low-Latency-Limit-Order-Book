"""Summarize scripts/vtune_compare.ps1 output: hardware events per order operation.

    python tools/vtune_summary.py <vtune-output-dir> [--ops 12000000]

For every run and version: (event count with --profile) - (event count with
--gen-only) = events caused by the order operations alone, divided by the
number of operations. Prints the median across runs and the v0 -> v2 change.
"""
from __future__ import annotations

import argparse
import csv
import re
import statistics
from pathlib import Path

EVENTS = [  # (VTune event, label)
    ("CPU_CLK_UNHALTED.THREAD", "cycles"),
    ("INST_RETIRED.ANY", "instructions"),
    ("MEM_INST_RETIRED.ALL_LOADS", "loads"),
    ("MEM_LOAD_RETIRED.L1_MISS", "L1 load misses"),
    ("MEM_LOAD_RETIRED.L2_MISS", "L2 load misses"),
    ("MEM_LOAD_RETIRED.L3_MISS", "L3 load misses"),
    ("DTLB_LOAD_MISSES.WALK_COMPLETED", "dTLB walks"),
    ("BR_MISP_RETIRED.ALL_BRANCHES", "branch mispredicts"),
]


def read_counts(path: Path) -> dict[str, float]:
    with path.open(newline="", encoding="utf-8-sig") as f:
        for row in csv.DictReader(f):
            if row.get("Process", "").lower().startswith("lob_bench"):
                return {k.split(":", 1)[1]: float(v) for k, v in row.items()
                        if k.startswith("Hardware Event Count:") and v}
    raise ValueError(f"no lob_bench row in {path}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("dir", type=Path)
    ap.add_argument("--ops", type=float, default=12_000_000, help="order operations per --profile run")
    args = ap.parse_args()

    per_op: dict[str, dict[str, list[float]]] = {}  # version -> event -> [per-op value per run]
    for prof in sorted(args.dir.glob("*-profile-*.csv")):
        m = re.fullmatch(r"(v\d+)-profile-(\d+)", prof.stem)
        if m is None:
            continue
        v, run = m.groups()
        gen = args.dir / f"{v}-gen-only-{run}.csv"
        if not gen.exists():
            continue
        full, base = read_counts(prof), read_counts(gen)
        for ev, _ in EVENTS:
            if ev in full and ev in base:
                per_op.setdefault(v, {}).setdefault(ev, []).append((full[ev] - base[ev]) / args.ops)

    versions = sorted(per_op)
    if not versions:
        raise SystemExit("no complete profile/gen-only pairs found")
    med = {v: {ev: statistics.median(xs) for ev, xs in per_op[v].items()} for v in versions}
    runs = {v: len(next(iter(per_op[v].values()))) for v in versions}
    first, last = versions[0], versions[-1]

    print(f"Hardware events per order operation (median of {min(runs.values())}-{max(runs.values())} runs;"
          f" profile minus gen-only, {args.ops:,.0f} ops/run)\n")
    prev = versions[-2] if len(versions) >= 3 else None  # also show the latest step
    header = f"{'event':<20}" + "".join(f"{v:>11}" for v in versions) + f"{first + '->' + last:>12}"
    if prev:
        header += f"{prev + '->' + last:>12}"
    print(header)

    def change(a: float | None, b: float | None) -> str:
        return f"{(b - a) / a * 100:>+11.0f}%" if a and b is not None else f"{'':>12}"

    for ev, label in EVENTS:
        row = f"{label:<20}"
        for v in versions:
            x = med[v].get(ev)
            row += f"{x:>11.3f}" if x is not None else f"{'n/a':>11}"
        row += change(med[first].get(ev), med[last].get(ev))
        if prev:
            row += change(med[prev].get(ev), med[last].get(ev))
        print(row)

    def ratio(v: str, num: str, den: str) -> float | None:
        n, d = med[v].get(num), med[v].get(den)
        return n / d if n is not None and d else None

    print()
    for name, num, den, pct in [("IPC", "INST_RETIRED.ANY", "CPU_CLK_UNHALTED.THREAD", False),
                                ("L1 miss rate", "MEM_LOAD_RETIRED.L1_MISS", "MEM_INST_RETIRED.ALL_LOADS", True),
                                ("L2 miss / L1 miss", "MEM_LOAD_RETIRED.L2_MISS", "MEM_LOAD_RETIRED.L1_MISS", True)]:
        vals = [ratio(v, num, den) for v in versions]
        cells = "".join((f"{x * 100:>10.2f}%" if pct else f"{x:>11.2f}") if x is not None else f"{'n/a':>11}"
                        for x in vals)
        print(f"{name:<20}{cells}")

    # Spread across runs, to judge whether differences are real.
    print("\nrun-to-run spread (max-min as % of median):")
    for ev, label in EVENTS:
        cells = ""
        for v in versions:
            xs = per_op[v].get(ev, [])
            m = statistics.median(xs) if xs else 0
            cells += f"{(max(xs) - min(xs)) / m * 100:>10.1f}%" if xs and m else f"{'n/a':>11}"
        print(f"  {label:<18}{cells}")


if __name__ == "__main__":
    main()
