"""Synthetic order flow for demos: keeps lob_server's book moving.

A drifting fair value; passive limit orders quoted around it on both sides;
cancels of resting orders; occasional aggressive orders that trade.

Usage:
    python marketdata/simulate_flow.py [--host 127.0.0.1] [--port 9000]
                                       [--rate 200] [--mid 10000] [--seconds 0]
"""
from __future__ import annotations

import argparse
import random
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from order_client import OrderClient  # noqa: E402


def main() -> None:
    ap = argparse.ArgumentParser(description="Random order flow for lob_server")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=9000)
    ap.add_argument("--rate", type=float, default=200.0, help="orders per second")
    ap.add_argument("--mid", type=int, default=10_000, help="starting fair value in ticks")
    ap.add_argument("--seconds", type=float, default=0.0, help="stop after N seconds (0 = forever)")
    ap.add_argument("--seed", type=int, default=None)
    args = ap.parse_args()

    rng = random.Random(args.seed)
    client = OrderClient(args.host, args.port)
    live: dict[int, int] = {}   # client order id -> remaining qty
    lock = threading.Lock()
    counts = {"sent": 0, "fills": 0}

    def reader() -> None:
        # Must keep reading: if we stop, the server's output buffer fills and it
        # disconnects us as a slow consumer.
        try:
            while True:
                m = client.read()
                with lock:
                    if m["type"] == "fill":
                        counts["fills"] += 1
                        rem = live.get(m["cl_id"], 0) - m["qty"]
                        if rem <= 0:
                            live.pop(m["cl_id"], None)
                        else:
                            live[m["cl_id"]] = rem
                    elif m["status"] in ("Filled", "Cancelled", "Rejected"):
                        if m["request"] == "N" or m["status"] != "Rejected":
                            live.pop(m["cl_id"], None)
                    elif m["status"] in ("Accepted", "PartiallyFilled", "Modified"):
                        if m["remaining"] > 0:
                            live[m["cl_id"]] = m["remaining"]
        except (ConnectionError, OSError):
            pass

    threading.Thread(target=reader, daemon=True).start()

    fair = float(args.mid)
    next_id = 1
    interval = 1.0 / args.rate
    start = last_report = time.monotonic()
    due = start
    print(f"sending ~{args.rate:.0f} orders/s to {args.host}:{args.port} (Ctrl+C to stop)", flush=True)
    try:
        while not args.seconds or time.monotonic() - start < args.seconds:
            due += interval
            delay = due - time.monotonic()
            if delay > 0:
                time.sleep(delay)

            fair += rng.gauss(0, 0.6)  # random-walk fair value
            mid = round(fair)
            r = rng.random()
            with lock:
                n_live = len(live)
                victim = rng.choice(list(live)) if live and r < 0.40 else None
            if victim is not None and n_live > 20:
                client.cancel(victim)
            elif r < 0.88:
                side = rng.choice(("buy", "sell"))
                offset = 1 + int(abs(rng.gauss(0, 6)))
                price = mid - offset if side == "buy" else mid + offset
                client.new_order(next_id, side, price, rng.choice((1, 2, 5, 10, 20, 50)) * rng.randint(1, 4))
                with lock:
                    live[next_id] = 1  # placeholder until the ExecReport arrives
                next_id += 1
            else:
                side = rng.choice(("buy", "sell"))  # aggressive: crosses a few ticks
                price = mid + 3 if side == "buy" else mid - 3
                client.new_order(next_id, side, price, rng.randint(5, 60))
                next_id += 1
            counts["sent"] += 1

            now = time.monotonic()
            if now - last_report >= 5:
                with lock:
                    print(f"  {counts['sent']} orders sent, {counts['fills']} fills, "
                          f"{len(live)} resting, fair {fair / 100:.2f}", flush=True)
                last_report = now
    except KeyboardInterrupt:
        pass
    finally:
        client.close()  # server cancels our resting orders (cancel-on-disconnect)


if __name__ == "__main__":
    main()
