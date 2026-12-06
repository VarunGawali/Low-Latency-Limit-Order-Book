"""Summarize and plot latency samples produced by lob_bench.

Usage:
    python tools/analyze_latency.py latencies.csv [--plot latency.png]
"""
from __future__ import annotations

import argparse
import csv
import statistics
from collections import defaultdict

PCTS = (50, 90, 99, 99.9)


def percentile(sorted_vals: list[float], p: float) -> float:
    idx = int(p / 100 * (len(sorted_vals) - 1))
    return sorted_vals[idx]


def load(path: str) -> dict[str, list[float]]:
    by_op: dict[str, list[float]] = defaultdict(list)
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            by_op[row["op"]].append(float(row["ns"]))
    by_op["all"] = [v for vals in list(by_op.values()) for v in vals]
    return by_op


def report(by_op: dict[str, list[float]]) -> None:
    header = f"{'op':<9}{'count':>10}{'mean':>9}" + "".join(f"{'p' + str(p):>9}" for p in PCTS) + f"{'max':>10}"
    print(header)
    print("-" * len(header))
    for op in sorted(by_op, key=lambda o: (o == "all", o)):
        vals = sorted(by_op[op])
        row = f"{op:<9}{len(vals):>10}{statistics.fmean(vals):>9.0f}"
        row += "".join(f"{percentile(vals, p):>9.0f}" for p in PCTS)
        row += f"{vals[-1]:>10.0f}"
        print(row)
    print("(all values in nanoseconds)")


def plot(by_op: dict[str, list[float]], out: str) -> None:
    import matplotlib.pyplot as plt  # optional dependency

    fig, ax = plt.subplots(figsize=(9, 5))
    for op, vals in by_op.items():
        if op == "all":
            continue
        cap = percentile(sorted(vals), 99.9)
        ax.hist([v for v in vals if v <= cap], bins=120, alpha=0.55, label=op)
    ax.set_xlabel("latency (ns), clipped at p99.9")
    ax.set_ylabel("count")
    ax.set_yscale("log")
    ax.set_title("Order book per-operation latency")
    ax.legend()
    fig.tight_layout()
    fig.savefig(out, dpi=140)
    print(f"plot written to {out}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--plot", metavar="PNG", help="write a latency histogram (needs matplotlib)")
    args = ap.parse_args()

    by_op = load(args.csv)
    report(by_op)
    if args.plot:
        plot(by_op, args.plot)


if __name__ == "__main__":
    main()
