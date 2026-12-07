"""Tests for the market-data pipeline.

    python -m unittest discover -s marketdata -v

The end-to-end test starts a real lob_server. Point LOB_SERVER at the binary
(e.g. build/lob_server.exe); it is skipped otherwise.
"""
from __future__ import annotations

import asyncio
import json
import os
import socket
import subprocess
import sys
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))

from feed import (LEVEL, SNAPSHOT, TRADE, Book, GapError, Level, ProtocolError,  # noqa: E402
                  Snapshot, Trade, parse_frames)
from ws_server import Hub  # noqa: E402


def snap(seq: int, n: int) -> bytes:
    return SNAPSHOT.pack(SNAPSHOT.size, ord("S"), 0, seq, n, 0)


def lvl(seq: int, side: int, price: int, qty: int, orders: int = 1) -> bytes:
    return LEVEL.pack(LEVEL.size, ord("L"), 0, seq, price, qty, orders, side)


def trd(seq: int, price: int, qty: int, aggressor: int = 0, match_id: int = 1) -> bytes:
    return TRADE.pack(TRADE.size, ord("T"), 0, seq, price, qty, aggressor, match_id)


class ParseTests(unittest.TestCase):
    def test_struct_sizes_match_cpp(self):
        self.assertEqual((SNAPSHOT.size, LEVEL.size, TRADE.size), (20, 32, 36))

    def test_every_split_point_decodes_identically(self):
        stream = snap(5, 1) + lvl(5, 0, 100, 7) + trd(6, 101, 3) + lvl(7, 1, 101, 0, 0)
        expected, used = parse_frames(stream)
        self.assertEqual(used, len(stream))
        for cut in range(len(stream) + 1):  # TCP may split anywhere
            buf = bytearray(stream[:cut])
            got, used = parse_frames(buf)
            del buf[:used]
            buf += stream[cut:]
            rest, used2 = parse_frames(buf)
            self.assertEqual(got + rest, expected, f"cut at {cut}")
            self.assertEqual(used2, len(buf))

    def test_decoded_fields(self):
        msgs, _ = parse_frames(lvl(9, 1, -5, 12, 3) + trd(10, 250, 4, 1, 77))
        self.assertEqual(msgs[0], Level(seq=9, side=1, price=-5, qty=12, orders=3))
        self.assertEqual(msgs[1], Trade(seq=10, price=250, qty=4, aggressor=1, match_id=77))

    def test_corrupt_frame_raises(self):
        with self.assertRaises(ProtocolError):
            parse_frames(b"\x20\x00Z\x00" + b"\x00" * 28)


class BookTests(unittest.TestCase):
    def feed(self, book: Book, data: bytes):
        msgs, _ = parse_frames(data)
        return [book.apply(m) for m in msgs]

    def test_snapshot_then_live(self):
        b = Book()
        self.feed(b, snap(10, 2) + lvl(10, 0, 99, 5) + lvl(10, 1, 101, 8))
        self.assertTrue(b.ready)
        self.assertEqual(b.seq, 10)
        self.feed(b, lvl(11, 0, 99, 0, 0) + lvl(12, 0, 98, 4))
        self.assertEqual(b.top(5), ([[98, 4, 1]], [[101, 8, 1]]))

    def test_gap_detected(self):
        b = Book()
        self.feed(b, snap(10, 0))
        with self.assertRaises(GapError):
            self.feed(b, lvl(12, 0, 99, 5))

    def test_live_before_snapshot_rejected(self):
        with self.assertRaises(ProtocolError):
            self.feed(Book(), lvl(1, 0, 99, 5))

    def test_top_sorted_best_first(self):
        b = Book()
        self.feed(b, snap(0, 4) + lvl(0, 0, 97, 1) + lvl(0, 0, 99, 1) + lvl(0, 1, 103, 1) + lvl(0, 1, 101, 1))
        bids, asks = b.top(2)
        self.assertEqual([p for p, *_ in bids], [99, 97])
        self.assertEqual([p for p, *_ in asks], [101, 103])


class ConflationTests(unittest.TestCase):
    def hub_with_snapshot(self) -> Hub:
        h = Hub()
        for m in parse_frames(snap(0, 1) + lvl(0, 0, 100, 10))[0]:
            h.on_message(m)
        self.assertTrue(h.resync)
        h.resync = False
        return h

    def test_repeated_updates_to_one_level_send_only_the_last(self):
        h = self.hub_with_snapshot()
        for seq, qty in enumerate([9, 8, 7, 3], start=1):
            h.on_message(Level(seq, 0, 100, qty, 1))
        batch = json.loads(h.take_batch())
        self.assertEqual(batch["levels"], [[0, 100, 3, 1]])  # 4 engine updates -> 1 sent
        self.assertEqual(h.level_updates, 4)
        self.assertIsNone(h.take_batch())  # nothing pending after a flush

    def test_trades_are_never_merged(self):
        h = self.hub_with_snapshot()
        h.on_message(Trade(1, 100, 2, 0, 11))
        h.on_message(Trade(2, 100, 2, 0, 12))
        batch = json.loads(h.take_batch())
        self.assertEqual([t["id"] for t in batch["trades"]], [11, 12])
        self.assertEqual(batch["trade_count"], 2)

    def test_new_snapshot_discards_pending_deltas_and_flags_resync(self):
        h = self.hub_with_snapshot()
        h.on_message(Level(1, 0, 100, 5, 1))
        for m in parse_frames(snap(50, 1) + lvl(50, 1, 200, 1))[0]:
            h.on_message(m)
        self.assertTrue(h.resync)
        self.assertIsNone(h.take_batch())
        snapshot = json.loads(h.snapshot_json())
        self.assertEqual((snapshot["bids"], snapshot["asks"]), ([], [[200, 1, 1]]))


# ---------------------------------------------------------------------------
# End to end: lob_server -> feed -> ws_server -> WebSocket client
# ---------------------------------------------------------------------------

def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_port(port: int, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"port {port} never opened")


@unittest.skipUnless(os.environ.get("LOB_SERVER"), "set LOB_SERVER to the lob_server binary")
class EndToEndTest(unittest.TestCase):
    def setUp(self):
        self.order_port, self.md_port, self.ws_port = free_port(), free_port(), free_port()
        self.proc = subprocess.Popen([os.environ["LOB_SERVER"], str(self.order_port),
                                      "--md-port", str(self.md_port)],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_for_port(self.order_port)

    def tearDown(self):
        self.proc.kill()
        self.proc.wait()

    def test_orders_appear_on_websocket(self):
        asyncio.run(asyncio.wait_for(self._scenario(), timeout=20))

    async def _scenario(self):
        from websockets.asyncio.client import connect
        from websockets.asyncio.server import serve

        from order_client import OrderClient
        from ws_server import MarketDataServer

        srv = MarketDataServer("127.0.0.1", self.md_port, interval_ms=50)
        async with serve(srv.handler, "127.0.0.1", self.ws_port, process_request=srv.process_request):
            tasks = [asyncio.create_task(srv.feed_loop()), asyncio.create_task(srv.publish_loop())]
            try:
                while not srv.hub.book.ready:
                    await asyncio.sleep(0.02)

                async with connect(f"ws://127.0.0.1:{self.ws_port}/ws") as ws:
                    first = json.loads(await ws.recv())
                    self.assertEqual(first["type"], "snapshot")

                    oc = OrderClient("127.0.0.1", self.order_port)
                    oc.new_order(1, "sell", 10_050, 30)
                    oc.new_order(2, "buy", 9_950, 20)
                    oc.new_order(3, "buy", 10_050, 12)  # trades 12 against the ask

                    asks, bids, trades = {}, {}, []
                    while asks.get(10_050) != 18 or bids.get(9_950) != 20 or not trades:
                        m = json.loads(await ws.recv())
                        if m["type"] != "update":
                            continue
                        for side, price, qty, _ in m["levels"]:
                            (bids if side == 0 else asks)[price] = qty
                        trades += m["trades"]
                    self.assertEqual((trades[0]["price"], trades[0]["qty"], trades[0]["side"]),
                                     (10_050, 12, "buy"))

                # A client joining now gets the current book in its snapshot.
                async with connect(f"ws://127.0.0.1:{self.ws_port}/ws") as late:
                    s = json.loads(await late.recv())
                    self.assertIn([10_050, 18, 1], s["asks"])
                    self.assertIn([9_950, 20, 1], s["bids"])
                oc.close()
            finally:
                for t in tasks:
                    t.cancel()


if __name__ == "__main__":
    unittest.main()
