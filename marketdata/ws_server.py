"""WebSocket market-data server: lob_server's binary feed -> JSON for browsers.

    lob_server ──binary TCP feed──▶ ws_server.py ──WebSocket JSON──▶ browsers
      (port 9001)                    (rebuilds book,       (http://localhost:8765)
                                      conflates)

Usage:
    python marketdata/ws_server.py [--feed 127.0.0.1:9001] [--port 8765]
                                   [--interval-ms 100]

Conflation: the engine can change a level thousands of times a second, but a
browser only needs the *latest* state of each level per screen refresh. The
hub collects changes into a dict keyed by (side, price), overwriting older
values, and publishes one batch every --interval-ms. Trades are events, not
state, so they are never merged (a batch carries up to MAX_TRADES of them and
the total count). Each client gets a full snapshot on connect, then batches.
If the feed drops or shows a sequence gap, the server reconnects, takes a fresh
snapshot, and pushes a new snapshot to every client.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import time
from collections import deque
from http import HTTPStatus
from pathlib import Path

from websockets.asyncio.server import ServerConnection, broadcast, serve
from websockets.datastructures import Headers
from websockets.http11 import Request, Response

try:  # works both as `python marketdata/ws_server.py` and as a package import
    from feed import Book, GapError, Level, ProtocolError, Snapshot, Trade, parse_frames
except ImportError:  # pragma: no cover
    from .feed import Book, GapError, Level, ProtocolError, Snapshot, Trade, parse_frames

STATIC = Path(__file__).with_name("static")
MAX_TRADES = 200     # per published batch
RECENT_TRADES = 50   # sent with each snapshot


class Hub:
    """Feed -> book -> conflated batches. No I/O, so it can be unit-tested."""

    def __init__(self) -> None:
        self.book = Book()
        self.dirty: dict[tuple[int, int], tuple[int, int]] = {}  # (side, price) -> (qty, orders)
        self.trades: list[dict] = []
        self.trade_count = 0
        self.recent: deque[dict] = deque(maxlen=RECENT_TRADES)
        self.resync = False           # a new snapshot arrived: clients need it
        self.feed_msgs = 0            # counters for the stats panel
        self.level_updates = 0
        self.levels_published = 0

    def on_message(self, msg) -> None:
        was_ready = self.book.ready
        changed = self.book.apply(msg)  # may raise GapError / ProtocolError
        self.feed_msgs += 1
        if isinstance(msg, Snapshot) or (not was_ready and self.book.ready):
            # Snapshot started or completed: deltas collected so far are obsolete.
            self.dirty.clear()
            self.trades.clear()
            self.trade_count = 0
            self.resync = self.book.ready
            return
        if isinstance(changed, Level):
            self.level_updates += 1
            self.dirty[(changed.side, changed.price)] = (changed.qty, changed.orders)  # last write wins
        elif isinstance(changed, Trade):
            t = {"price": changed.price, "qty": changed.qty,
                 "side": "buy" if changed.aggressor == 0 else "sell",
                 "id": changed.match_id, "ts": time.time()}
            self.trade_count += 1
            if len(self.trades) < MAX_TRADES:
                self.trades.append(t)
            self.recent.append(t)

    def snapshot_json(self) -> str:
        bids, asks = self.book.top(10_000)
        return json.dumps({"type": "snapshot", "seq": self.book.seq,
                           "bids": bids, "asks": asks, "trades": list(self.recent)})

    def take_batch(self) -> str | None:
        """Pending changes as one JSON message (or None), then reset them."""
        if not self.book.ready or (not self.dirty and not self.trades):
            return None
        levels = [[side, price, qty, orders] for (side, price), (qty, orders) in self.dirty.items()]
        self.levels_published += len(levels)
        msg = json.dumps({"type": "update", "seq": self.book.seq, "levels": levels,
                          "trades": self.trades, "trade_count": self.trade_count})
        self.dirty = {}
        self.trades = []
        self.trade_count = 0
        return msg


# ---------------------------------------------------------------------------
# asyncio glue
# ---------------------------------------------------------------------------

class MarketDataServer:
    def __init__(self, feed_host: str, feed_port: int, interval_ms: int) -> None:
        self.feed_host, self.feed_port = feed_host, feed_port
        self.interval = interval_ms / 1000
        self.hub = Hub()
        self.clients: set[ServerConnection] = set()
        self.ws_msgs = 0
        self.feed_connected = False

    async def feed_loop(self) -> None:
        """Connect to lob_server's feed, reconnecting with backoff."""
        backoff = 0.2
        while True:
            try:
                reader, writer = await asyncio.open_connection(self.feed_host, self.feed_port)
            except OSError:
                await asyncio.sleep(backoff)
                backoff = min(backoff * 2, 5.0)
                continue
            print(f"feed connected to {self.feed_host}:{self.feed_port}", flush=True)
            self.feed_connected, backoff = True, 0.2
            buf = bytearray()
            try:
                while chunk := await reader.read(1 << 16):
                    buf += chunk
                    msgs, used = parse_frames(buf)
                    del buf[:used]
                    for m in msgs:
                        self.hub.on_message(m)
                    if self.hub.resync:  # fresh snapshot: push it to everyone now
                        self.hub.resync = False
                        self._send_all(self.hub.snapshot_json())
            except (GapError, ProtocolError) as e:
                print(f"feed error: {e}; resubscribing", flush=True)
            except OSError as e:
                print(f"feed connection lost: {e}", flush=True)
            finally:
                self.feed_connected = False
                writer.close()
            await asyncio.sleep(backoff)

    async def publish_loop(self) -> None:
        while True:
            await asyncio.sleep(self.interval)
            batch = self.hub.take_batch()
            if batch is not None:
                self._send_all(batch)

    async def stats_loop(self) -> None:
        last = (time.monotonic(), 0, 0, 0, 0)
        while True:
            await asyncio.sleep(1.0)
            now = time.monotonic()
            t0, f0, w0, l0, p0 = last
            dt = now - t0
            h = self.hub
            self._send_all(json.dumps({
                "type": "stats",
                "feed_msgs_per_s": round((h.feed_msgs - f0) / dt),
                "ws_msgs_per_s": round((self.ws_msgs - w0) / dt),
                "level_updates_per_s": round((h.level_updates - l0) / dt),   # from the engine
                "levels_sent_per_s": round((h.levels_published - p0) / dt),  # after conflation
                "clients": len(self.clients),
                "feed_connected": self.feed_connected,
                "seq": h.book.seq,
            }))
            last = (now, h.feed_msgs, self.ws_msgs, h.level_updates, h.levels_published)

    def _send_all(self, message: str) -> None:
        if self.clients:
            broadcast(self.clients, message)  # never blocks; slow clients are skipped/closed
            self.ws_msgs += len(self.clients)

    async def handler(self, ws: ServerConnection) -> None:
        if self.hub.book.ready:
            await ws.send(self.hub.snapshot_json())
        self.clients.add(ws)
        try:
            await ws.wait_closed()
        finally:
            self.clients.discard(ws)

    def process_request(self, connection: ServerConnection, request: Request) -> Response | None:
        """Serve the page over plain HTTP. /ws upgrades to WebSocket."""
        path = request.path.split("?", 1)[0]
        if path == "/ws":
            return None
        if path in ("/", "/index.html"):
            body = (STATIC / "index.html").read_bytes()
            headers = Headers([("Content-Type", "text/html; charset=utf-8"),
                               ("Content-Length", str(len(body))),
                               ("Cache-Control", "no-store")])
            return Response(HTTPStatus.OK.value, "OK", headers, body)
        return connection.respond(HTTPStatus.NOT_FOUND, "not found\n")


async def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--feed", default="127.0.0.1:9001", help="lob_server market-data host:port")
    ap.add_argument("--host", default="127.0.0.1", help="interface for the web server")
    ap.add_argument("--port", type=int, default=8765, help="web/WebSocket port")
    ap.add_argument("--interval-ms", type=int, default=100, help="conflation interval")
    args = ap.parse_args()

    feed_host, feed_port = args.feed.rsplit(":", 1)
    srv = MarketDataServer(feed_host, int(feed_port), args.interval_ms)
    async with serve(srv.handler, args.host, args.port, process_request=srv.process_request):
        print(f"open http://{args.host}:{args.port}  (feed {args.feed}, "
              f"conflation {args.interval_ms} ms)", flush=True)
        await asyncio.gather(srv.feed_loop(), srv.publish_loop(), srv.stats_loop())


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
