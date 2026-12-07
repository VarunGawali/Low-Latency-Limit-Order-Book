"""Binary market-data feed from lob_server: parsing and book reconstruction.

Wire format (little-endian, packed; see include/lob/net/protocol.hpp):
    'S' Snapshot {seq, n} followed by n Level messages (the book as of seq)
    'L' Level    {seq, price, qty, orders, side}   qty == 0 -> level removed
    'T' Trade    {seq, price, qty, aggressor, match_id}
Live messages carry consecutive sequence numbers, so a gap means data was lost.

Nothing here does I/O. The asyncio feed connection lives in ws_server.py, so
this module can be unit-tested on plain bytes.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field
from typing import NamedTuple, Union

HEADER = struct.Struct("<HBB")         # length, type, reserved
SNAPSHOT = struct.Struct("<HBBQII")    # 20 bytes
LEVEL = struct.Struct("<HBBQqIIB3x")   # 32 bytes
TRADE = struct.Struct("<HBBQqIB3xQ")   # 36 bytes

_SIZES = {ord("S"): SNAPSHOT.size, ord("L"): LEVEL.size, ord("T"): TRADE.size}

BID, ASK = 0, 1


class Snapshot(NamedTuple):
    seq: int
    levels: int


class Level(NamedTuple):
    seq: int
    side: int     # BID / ASK
    price: int
    qty: int      # 0 = removed
    orders: int


class Trade(NamedTuple):
    seq: int
    price: int
    qty: int
    aggressor: int  # 0 = buy, 1 = sell
    match_id: int


Message = Union[Snapshot, Level, Trade]


class ProtocolError(Exception):
    """The byte stream is corrupt; the connection should be dropped."""


class GapError(Exception):
    """A sequence number was skipped; the book can't be trusted. Resubscribe."""


def parse_frames(buf: bytes | bytearray) -> tuple[list[Message], int]:
    """Decode every complete message at the start of `buf`.

    Returns (messages, bytes_consumed). Leftover bytes are a partial message:
    keep them and append the next read (TCP doesn't preserve boundaries).
    """
    out: list[Message] = []
    off, n = 0, len(buf)
    while n - off >= HEADER.size:
        length, mtype, _ = HEADER.unpack_from(buf, off)
        want = _SIZES.get(mtype)
        if want is None or length != want:
            raise ProtocolError(f"bad frame type={mtype} length={length} at offset {off}")
        if n - off < want:
            break
        if mtype == ord("L"):
            _, _, _, seq, price, qty, orders, side = LEVEL.unpack_from(buf, off)
            out.append(Level(seq, side, price, qty, orders))
        elif mtype == ord("T"):
            _, _, _, seq, price, qty, aggressor, match_id = TRADE.unpack_from(buf, off)
            out.append(Trade(seq, price, qty, aggressor, match_id))
        else:
            _, _, _, seq, levels, _ = SNAPSHOT.unpack_from(buf, off)
            out.append(Snapshot(seq, levels))
        off += want
    return out, off


@dataclass
class Book:
    """Order book rebuilt from the feed: snapshot first, then live updates."""

    bids: dict[int, tuple[int, int]] = field(default_factory=dict)  # price -> (qty, orders)
    asks: dict[int, tuple[int, int]] = field(default_factory=dict)
    seq: int = 0
    ready: bool = False          # snapshot fully received
    _pending_levels: int = 0     # snapshot levels still to come

    def apply(self, msg: Message) -> Message | None:
        """Apply one message. Returns it if it changed live state, else None.

        Raises GapError if a live message's seq isn't exactly seq + 1.
        """
        if isinstance(msg, Snapshot):
            self.bids.clear()
            self.asks.clear()
            self.seq = msg.seq
            self._pending_levels = msg.levels
            self.ready = msg.levels == 0
            return None

        if self._pending_levels > 0:  # still inside the snapshot
            if not isinstance(msg, Level) or msg.seq != self.seq:
                raise ProtocolError("snapshot interrupted")
            self._set(msg)
            self._pending_levels -= 1
            self.ready = self._pending_levels == 0
            return None

        if not self.ready:
            raise ProtocolError("live message before snapshot")
        if msg.seq != self.seq + 1:
            raise GapError(f"expected seq {self.seq + 1}, got {msg.seq}")
        self.seq = msg.seq
        if isinstance(msg, Level):
            self._set(msg)
        return msg

    def _set(self, lvl: Level) -> None:
        side = self.bids if lvl.side == BID else self.asks
        if lvl.qty == 0:
            side.pop(lvl.price, None)
        else:
            side[lvl.price] = (lvl.qty, lvl.orders)

    def top(self, depth: int) -> tuple[list[list[int]], list[list[int]]]:
        """Best `depth` levels per side as [[price, qty, orders], ...], best first."""
        bids = sorted(self.bids.items(), key=lambda kv: -kv[0])[:depth]
        asks = sorted(self.asks.items(), key=lambda kv: kv[0])[:depth]
        return ([[p, q, o] for p, (q, o) in bids], [[p, q, o] for p, (q, o) in asks])
