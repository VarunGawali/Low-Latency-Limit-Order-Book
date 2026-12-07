"""Minimal Python client for lob_server's binary order-entry protocol.

Shows the protocol is language-agnostic: messages are fixed-size,
little-endian, packed structs (see include/lob/net/protocol.hpp).

Usage:
    python tools/order_client.py [host] [port]      # runs a short demo

Or import it:
    from order_client import OrderClient
    c = OrderClient("127.0.0.1", 9000)
    c.new_order(1, "buy", 100, 10)
    print(c.read())
"""
from __future__ import annotations

import socket
import struct
import sys

# struct formats ('<' = little-endian, no padding), matching protocol.hpp
HEADER = struct.Struct("<HBB")                 # length, type, reserved
NEW_ORDER = struct.Struct("<HBBQBBHIqQ")       # 36 bytes
CANCEL = struct.Struct("<HBBQQ")               # 20 bytes
MODIFY = struct.Struct("<HBBQIIqQ")            # 36 bytes
EXEC_REPORT = struct.Struct("<HBBQBBBBIIQ")    # 32 bytes
FILL = struct.Struct("<HBBQBBHIqQ")            # 36 bytes

STATUS = ["Accepted", "PartiallyFilled", "Filled", "Cancelled", "Modified", "Rejected"]
REASON = ["None", "InvalidId", "DuplicateId", "InvalidQuantity", "InvalidPrice",
          "UnknownOrder", "NoLiquidity", "BookFull"]


class OrderClient:
    def __init__(self, host: str = "127.0.0.1", port: int = 9000) -> None:
        self.sock = socket.create_connection((host, port))
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)  # no Nagle delay
        self.buf = b""

    def new_order(self, cl_id: int, side: str, price: int, qty: int,
                  market: bool = False, ref: int = 0) -> None:
        self.sock.sendall(NEW_ORDER.pack(NEW_ORDER.size, ord("N"), 0, cl_id,
                                         0 if side == "buy" else 1, 1 if market else 0,
                                         0, qty, price, ref))

    def cancel(self, cl_id: int, ref: int = 0) -> None:
        self.sock.sendall(CANCEL.pack(CANCEL.size, ord("X"), 0, cl_id, ref))

    def modify(self, cl_id: int, price: int, qty: int, ref: int = 0) -> None:
        self.sock.sendall(MODIFY.pack(MODIFY.size, ord("M"), 0, cl_id, qty, 0, price, ref))

    def read(self) -> dict:
        """Block until one server message arrives; return it as a dict."""
        while True:
            if len(self.buf) >= HEADER.size:
                length, mtype, _ = HEADER.unpack_from(self.buf)
                if len(self.buf) >= length:
                    msg, self.buf = self.buf[:length], self.buf[length:]
                    return self._decode(chr(mtype), msg)
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("server closed the connection")
            self.buf += chunk

    @staticmethod
    def _decode(mtype: str, msg: bytes) -> dict:
        if mtype == "E":
            _, _, _, cl, req, st, rs, _, filled, rem, ref = EXEC_REPORT.unpack(msg)
            return {"type": "exec", "cl_id": cl, "request": chr(req), "status": STATUS[st],
                    "reason": REASON[rs], "filled": filled, "remaining": rem, "ref": ref}
        if mtype == "F":
            _, _, _, cl, side, liq, _, qty, price, match = FILL.unpack(msg)
            return {"type": "fill", "cl_id": cl, "side": "buy" if side == 0 else "sell",
                    "liquidity": "maker" if chr(liq) == "A" else "taker",
                    "qty": qty, "price": price, "match_id": match}
        raise ValueError(f"unknown message type {mtype!r}")

    def close(self) -> None:
        self.sock.close()


def demo(host: str, port: int) -> None:
    maker, taker = OrderClient(host, port), OrderClient(host, port)

    print("maker: sell 10 @ 100 and 5 @ 101")
    maker.new_order(1, "sell", 100, 10)
    maker.new_order(2, "sell", 101, 5)
    print("  ", maker.read())
    print("  ", maker.read())

    print("taker: buy 12 @ 101 (sweeps two levels)")
    taker.new_order(1, "buy", 101, 12)
    for _ in range(3):  # 2 fills + exec report
        print("  ", taker.read())
    print("maker receives its fills:")
    for _ in range(2):
        print("  ", maker.read())

    print("maker: cancel the rest of order 2")
    maker.cancel(2)
    print("  ", maker.read())
    maker.close()
    taker.close()


if __name__ == "__main__":
    demo(sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1",
         int(sys.argv[2]) if len(sys.argv) > 2 else 9000)
