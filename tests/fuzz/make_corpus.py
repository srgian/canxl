#!/usr/bin/env python3
"""Seed corpora for the fuzzers: valid frames and virtual bus datagrams."""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "host"))
from canxl_tools import Frame  # noqa: E402
from canxl_tools.frame import VCAN_MAGIC  # noqa: E402

out = sys.argv[1]
frames = [Frame.cc(0x123, b"\x11\x22"), Frame.cc(0x1FFFFFFF, b"", eff=True, rtr=True),
          Frame.fd(0x456, bytes(range(64)), brs=True), Frame.xl(0x2A5, bytes(range(256)) * 8, sdt=4, vcid=7, af=1),
          Frame.xl(0x1, b"\x00")]


def put(sub, name, data):
    d = os.path.join(out, sub)
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, name), "wb").write(data)


magic = struct.pack(">I", VCAN_MAGIC)
for i, f in enumerate(frames):
    put("wire", f"frame{i}", f.encode())
    put("vbus", f"datagram{i}", magic + f.encode())
put("vbus", "keepalive", magic)
print(f"seed corpora written to {out}")
