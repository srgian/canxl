#!/usr/bin/env python3
"""Virtual CAN CC / FD / XL client for the QNX dev-canxl virtual bus.

Examples:
  canxl_client.py send cc 0x123 11223344
  canxl_client.py send cc 0x1ABCDE00 DEADBEEF --eff
  canxl_client.py send fd 0x456 00112233445566778899AABB --brs
  canxl_client.py send xl 0x100 --len 1500 --sdt 1 --vcid 2 --af 0xCAFE
  canxl_client.py send cc 0x200 00 --count 100 --interval 0.01
  canxl_client.py gen --types cc,fd,xl --rate 200 --duration 10
  canxl_client.py listen                      # frames sent on the bus by QNX / other peers
  canxl_client.py bridge vcan0                # SocketCAN <-> QNX virtual bus (Linux)
  canxl_client.py shell                       # interactive prompt
"""

from __future__ import annotations

import argparse
import os
import random
import shlex
import socket
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from canxl_tools import DEFAULT_QNX_IP, Frame, VCanBus, fd_len_round, parse_hex  # noqa: E402
from canxl_tools.frame import TYPE_BY_NAME, TYPE_CC, TYPE_FD, TYPE_XL  # noqa: E402


def int0(s: str) -> int:
    return int(s, 0)


def build_frame(a) -> Frame:
    data = parse_hex(a.data) if a.data else b""
    if a.len is not None:
        data = data + bytes(i & 0xFF for i in range(len(data), a.len))
        data = data[:a.len]
    t = TYPE_BY_NAME[a.type]
    if t == TYPE_CC:
        return Frame.cc(a.id, data, eff=a.eff, rtr=a.rtr)
    if t == TYPE_FD:
        if len(data) != fd_len_round(len(data)):
            padded = fd_len_round(len(data))
            print(f"note: padding FD payload {len(data)} -> {padded} bytes", file=sys.stderr)
            data = data + bytes(padded - len(data))
        return Frame.fd(a.id, data, eff=a.eff, brs=a.brs, esi=a.esi)
    return Frame.xl(a.id, data or b"\x00", sdt=a.sdt, vcid=a.vcid, af=a.af, sec=a.sec)


def cmd_send(bus: VCanBus, a) -> int:
    f = build_frame(a)
    try:
        f.validate()
    except ValueError as e:
        print(f"invalid frame: {e}", file=sys.stderr)
        return 1
    first = f.data[0] if f.data else 0
    for i in range(a.count):
        if a.count > 1 and f.data:
            f.data = bytes([(first + i) & 0xFF]) + f.data[1:]
        bus.send(f)
        if a.interval and i + 1 < a.count:
            time.sleep(a.interval)
    print(f"sent {a.count} x {f.format()}")
    return 0


def random_frame(types: list[int], rnd: random.Random) -> Frame:
    t = rnd.choice(types)
    if t == TYPE_CC:
        eff = rnd.random() < 0.3
        cid = rnd.getrandbits(29 if eff else 11)
        return Frame.cc(cid, rnd.randbytes(rnd.randint(0, 8)), eff=eff)
    if t == TYPE_FD:
        eff = rnd.random() < 0.3
        cid = rnd.getrandbits(29 if eff else 11)
        n = rnd.choice((0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64))
        return Frame.fd(cid, rnd.randbytes(n), eff=eff, brs=rnd.random() < 0.8)
    n = rnd.choice((1, 8, 64, 256, 512, 1024, 1500, 2048))
    return Frame.xl(rnd.getrandbits(11), rnd.randbytes(n), sdt=rnd.choice((0x01, 0x03, 0x05)),
                    vcid=rnd.randint(0, 3), af=rnd.getrandbits(32))


def cmd_gen(bus: VCanBus, a) -> int:
    types = [TYPE_BY_NAME[t] for t in a.types.split(",")]
    rnd = random.Random(a.seed)
    period = 1.0 / a.rate if a.rate > 0 else 0
    end = time.monotonic() + a.duration if a.duration else None
    sent = [0, 0, 0]
    nbytes = 0
    t0 = next_t = time.monotonic()
    try:
        while (a.count is None or sum(sent) < a.count) and (end is None or time.monotonic() < end):
            f = random_frame(types, rnd)
            bus.send(f)
            sent[f.type] += 1
            nbytes += len(f.data)
            if a.verbose:
                print(f.format(16))
            if period:
                next_t += period
                delay = next_t - time.monotonic()
                if delay > 0:
                    time.sleep(delay)
    except KeyboardInterrupt:
        pass
    dt = time.monotonic() - t0
    print(f"generated CC={sent[0]} FD={sent[1]} XL={sent[2]} ({sum(sent) / dt:.0f} frames/s, "
          f"{nbytes / dt / 1024:.1f} kB/s payload) in {dt:.1f}s")
    return 0


def cmd_listen(bus: VCanBus, a) -> int:
    bus.keepalive(force=True)
    print(f"listening on virtual bus via {bus.remote[0]}:{bus.remote[1]} (Ctrl-C to stop)")
    n = 0
    try:
        while a.count is None or n < a.count:
            bus.keepalive()
            f = bus.recv(timeout=1.0)
            if f is None:
                continue
            n += 1
            print(f"{time.strftime('%H:%M:%S')} {f.format(a.max_data)}")
    except KeyboardInterrupt:
        pass
    return 0


# --------------------------------------------------------- SocketCAN bridge
CAN_RAW_FD_FRAMES = 5
CAN_RAW_XL_FRAMES = 7
CAN_EFF_FLAG, CAN_RTR_FLAG = 0x80000000, 0x40000000
CANFD_BRS, CANFD_ESI, CANFD_FDF = 0x01, 0x02, 0x04
CANXL_XLF, CANXL_SEC, CANXL_RRS = 0x80, 0x01, 0x02


def sc_decode(buf: bytes) -> Frame | None:
    if len(buf) == 16:
        can_id, n = struct.unpack_from("=IB", buf)
        eff = bool(can_id & CAN_EFF_FLAG)
        return Frame.cc(can_id & (0x1FFFFFFF if eff else 0x7FF), buf[8:8 + n], eff=eff,
                        rtr=bool(can_id & CAN_RTR_FLAG))
    if len(buf) == 72:
        can_id, n, flags = struct.unpack_from("=IBB", buf)
        eff = bool(can_id & CAN_EFF_FLAG)
        return Frame.fd(can_id & (0x1FFFFFFF if eff else 0x7FF), buf[8:8 + n], eff=eff,
                        brs=bool(flags & CANFD_BRS), esi=bool(flags & CANFD_ESI))
    if len(buf) >= 13:
        prio, flags, sdt, n, af = struct.unpack_from("=IBBHI", buf)
        if flags & CANXL_XLF:
            f = Frame.xl(prio & 0x7FF, buf[12:12 + n], sdt=sdt, vcid=(prio >> 16) & 0xFF, af=af,
                         sec=bool(flags & CANXL_SEC))
            if flags & CANXL_RRS:
                f.flags |= 0x20  # XL-RRS
            return f
    return None


def sc_encode(f: Frame) -> bytes:
    if f.type == TYPE_CC:
        cid = f.id | (CAN_EFF_FLAG if f.flags & 0x01 else 0) | (CAN_RTR_FLAG if f.flags & 0x02 else 0)
        return struct.pack("=IBBBB", cid, len(f.data), 0, 0, 0) + f.data.ljust(8, b"\0")
    if f.type == TYPE_FD:
        cid = f.id | (CAN_EFF_FLAG if f.flags & 0x01 else 0)
        flags = CANFD_FDF | (CANFD_BRS if f.flags & 0x04 else 0) | (CANFD_ESI if f.flags & 0x08 else 0)
        return struct.pack("=IBBBB", cid, len(f.data), flags, 0, 0) + f.data.ljust(64, b"\0")
    flags = CANXL_XLF | (CANXL_SEC if f.flags & 0x10 else 0) | (CANXL_RRS if f.flags & 0x20 else 0)
    return struct.pack("=IBBHI", f.id | (f.vcid << 16), flags, f.sdt, len(f.data), f.af) + f.data


def cmd_bridge(bus: VCanBus, a) -> int:
    import select

    s = socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW)
    s.setsockopt(socket.SOL_CAN_RAW, CAN_RAW_FD_FRAMES, 1)
    try:
        s.setsockopt(socket.SOL_CAN_RAW, CAN_RAW_XL_FRAMES, 1)
    except OSError:
        print("note: kernel without CAN XL support, bridging CC/FD only", file=sys.stderr)
    s.bind((a.iface,))
    bus.keepalive(force=True)
    print(f"bridging SocketCAN {a.iface} <-> QNX virtual bus {bus.remote[0]}:{bus.remote[1]}")
    try:
        while True:
            bus.keepalive()
            r, _, _ = select.select([s, bus.sock], [], [], 1.0)
            if s in r:
                f = sc_decode(s.recv(4096))
                if f:
                    bus.send(f)
            if bus.sock in r:
                f = bus.recv(timeout=0)
                if f:
                    s.send(sc_encode(f))
    except KeyboardInterrupt:
        return 0


def cmd_shell(bus: VCanBus, a) -> int:
    parser = make_parser()
    print("canxl shell - e.g. 'send xl 0x10 --len 100', 'gen --count 10', 'quit'")
    while True:
        try:
            line = input("canxl> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            return 0
        if line in ("quit", "exit"):
            return 0
        if not line:
            continue
        try:
            sub = parser.parse_args(shlex.split(line))
            if sub.cmd in ("shell", "bridge", "listen"):
                print("not available inside the shell")
                continue
            sub.func(bus, sub)
        except SystemExit:
            pass
        except Exception as e:  # keep the shell alive
            print(f"error: {e}")


def make_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--qnx", default=os.environ.get("CANXL_QNX", DEFAULT_QNX_IP), help="QNX target IP")
    p.add_argument("--port", type=int, default=29536, help="vcan-udp port on QNX")
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("send", help="send one or more frames")
    s.add_argument("type", choices=("cc", "fd", "xl"))
    s.add_argument("id", type=int0, help="CAN id (CC/FD) or XL priority id")
    s.add_argument("data", nargs="?", default="", help="hex payload, e.g. 11223344 or '11 22 33'")
    s.add_argument("--len", type=int, help="payload length (pads with a counter pattern)")
    s.add_argument("--eff", action="store_true", help="29-bit extended id (CC/FD)")
    s.add_argument("--rtr", action="store_true", help="remote frame (CC)")
    s.add_argument("--brs", action="store_true", help="bit rate switch (FD)")
    s.add_argument("--esi", action="store_true", help="error state indicator (FD)")
    s.add_argument("--sdt", type=int0, default=0x01, help="SDU type (XL)")
    s.add_argument("--vcid", type=int0, default=0, help="virtual CAN network id (XL)")
    s.add_argument("--af", type=int0, default=0, help="acceptance field (XL)")
    s.add_argument("--sec", action="store_true", help="simple extended content (XL)")
    s.add_argument("--count", type=int, default=1)
    s.add_argument("--interval", type=float, default=0.0, help="seconds between frames")
    s.set_defaults(func=cmd_send)

    g = sub.add_parser("gen", help="generate random traffic")
    g.add_argument("--types", default="cc,fd,xl")
    g.add_argument("--rate", type=float, default=100.0, help="frames/s (0 = as fast as possible)")
    g.add_argument("--count", type=int)
    g.add_argument("--duration", type=float)
    g.add_argument("--seed", type=int)
    g.add_argument("-v", "--verbose", action="store_true")
    g.set_defaults(func=cmd_gen)

    li = sub.add_parser("listen", help="print frames sent on the bus by QNX / other peers")
    li.add_argument("--count", type=int)
    li.add_argument("--max-data", type=int, default=32)
    li.set_defaults(func=cmd_listen)

    b = sub.add_parser("bridge", help="bridge a Linux SocketCAN interface (vcan0, can0) to the QNX bus")
    b.add_argument("iface")
    b.set_defaults(func=cmd_bridge)

    sh = sub.add_parser("shell", help="interactive prompt")
    sh.set_defaults(func=cmd_shell)
    return p


def main() -> int:
    a = make_parser().parse_args()
    with VCanBus(a.qnx, a.port) as bus:
        return a.func(bus, a)


if __name__ == "__main__":
    sys.exit(main())
