"""Live pcap follower + protocol decoder for the TUI packet view (stdlib only).

QEMU writes every Ethernet frame of the QNX VM to image/vm/output/canxl.pcap
(-object filter-dump, see image/snippets/qemu_options.custom), so capturing
needs no root and no capture privileges.  This module tails that file and
decodes the protocols of the project:

  the CXL2 virtual CAN bus (udp/29536, with IPv4 reassembly of large CAN XL
  frames), DLT (tcp/3490), plus ARP / ICMP / ssh / other.

Each packet becomes a `Packet` with a one-line summary (like Wireshark's
packet list), a detail tree (list of (depth, text)) and the raw bytes.
"""

from __future__ import annotations

import collections
import os
import socket
import struct
from dataclasses import dataclass, field

from .frame import Frame

PCAP_MAGIC_US = 0xA1B2C3D4
PCAP_MAGIC_NS = 0xA1B23C4D

VCAN_PORT, DLT_PORT = 29536, 3490
DLT_LEVELS = {1: "FATAL", 2: "ERROR", 3: "WARN", 4: "INFO", 5: "DEBUG", 6: "VERBOSE"}


@dataclass
class Packet:
    no: int
    ts: float
    src: str
    dst: str
    proto: str
    length: int
    info: str
    tree: list = field(default_factory=list)  # [(depth, text)]
    raw: bytes = b""


def _ip(b: bytes) -> str:
    return socket.inet_ntoa(b)


def _mac(b: bytes) -> str:
    return ":".join(f"{x:02x}" for x in b)


def _frame_info(body: bytes, tree: list) -> str:
    try:
        f = Frame.decode(body)
        tree.append((1, f"CAN frame: {f.format(max_data=32)}"))
        return f.format(max_data=8)
    except Exception:  # noqa: BLE001
        return "malformed frame"


def _dlt_summary(payload: bytes, tree: list) -> str:
    from .dlt import decode
    msgs = []
    off = 0
    while off < len(payload):
        m, used = decode(payload[off:])
        if not used:
            break
        off += used
        if m:
            msgs.append(m)
            tree.append((1, f"{m.ecu} {m.apid}/{m.ctid} {m.level_name}: {m.text[:120]}"))
    if not msgs:
        return f"DLT stream {len(payload)} bytes"
    first = msgs[0]
    more = f" (+{len(msgs) - 1})" if len(msgs) > 1 else ""
    return f"{first.apid}/{first.ctid} {first.level_name}: {first.text[:80]}{more}"


def decode_packet(no: int, ts: float, data: bytes, frags: dict | None = None) -> Packet:
    """frags: per-capture IPv4 reassembly state (PcapFollower passes one); None = no reassembly."""
    tree: list = []
    if len(data) < 14:
        return Packet(no, ts, "?", "?", "?", len(data), "runt", tree, data)
    eth_type = struct.unpack_from(">H", data, 12)[0]
    tree.append((0, f"Ethernet {_mac(data[6:12])} -> {_mac(data[0:6])} type 0x{eth_type:04x}"))
    if eth_type == 0x0806 and len(data) >= 42:
        op = struct.unpack_from(">H", data, 20)[0]
        spa, tpa = _ip(data[28:32]), _ip(data[38:42])
        info = f"Who has {tpa}? Tell {spa}" if op == 1 else f"{spa} is at {_mac(data[22:28])}"
        tree.append((0, f"ARP {info}"))
        return Packet(no, ts, _mac(data[6:12]), _mac(data[0:6]), "ARP", len(data), info, tree, data)
    if eth_type <= 1500:
        info = "Spanning Tree (bridge)" if data[0:6] == b"\x01\x80\xc2\x00\x00\x00" else "802.3 LLC"
        return Packet(no, ts, _mac(data[6:12]), _mac(data[0:6]), "STP" if "Span" in info else "LLC", len(data),
                      info, tree, data)
    if eth_type == 0x86DD:
        return Packet(no, ts, _mac(data[6:12]), _mac(data[0:6]), "IPv6", len(data), "IPv6", tree, data)
    if eth_type != 0x0800 or len(data) < 34:
        return Packet(no, ts, _mac(data[6:12]), _mac(data[0:6]), f"0x{eth_type:04x}", len(data), "", tree, data)
    ihl = (data[14] & 0x0F) * 4
    proto = data[23]
    src, dst = _ip(data[26:30]), _ip(data[30:34])
    total = struct.unpack_from(">H", data, 16)[0]
    frag = struct.unpack_from(">H", data, 20)[0]
    tree.append((0, f"IPv4 {src} -> {dst} proto {proto} len {total}"))
    l4 = data[14 + ihl:14 + total]
    if frag & 0x3FFF:  # MF set or offset > 0
        ipid = struct.unpack_from(">H", data, 18)[0]
        off = (frag & 0x1FFF) * 8
        more = bool(frag & 0x2000)
        if frags is None:
            return Packet(no, ts, src, dst, "IPv4", len(data), f"fragment id=0x{ipid:04x} off={off}", tree, data)
        key = (src, dst, ipid, proto)
        st = frags.setdefault(key, {"parts": {}, "total": None, "hdr": data[:14 + ihl], "n": 0})
        st["parts"][off] = l4
        st["n"] += 1
        if not more:
            st["total"] = off + len(l4)
        if len(frags) > 256:  # drop stale state
            frags.pop(next(iter(frags)))
        total = st["total"]
        if total is not None and sum(len(v) for v in st["parts"].values()) >= total:
            payload = b"".join(st["parts"][o] for o in sorted(st["parts"]))[:total]
            frags.pop(key, None)
            hdr = bytearray(st["hdr"])
            struct.pack_into(">H", hdr, 16, ihl + len(payload))
            struct.pack_into(">H", hdr, 20, 0)
            pkt = decode_packet(no, ts, bytes(hdr) + payload, None)
            pkt.length = len(data)
            pkt.info = f"{pkt.info}  [reassembled from {st['n']} IP fragments]"
            pkt.tree.insert(2, (0, f"IPv4 reassembled: {st['n']} fragments, {len(payload)} bytes"))
            pkt.raw = bytes(hdr) + payload
            return pkt
        return Packet(no, ts, src, dst, "IPv4", len(data), f"fragment id=0x{ipid:04x} off={off} (reassembly pending)",
                      tree, data)
    if proto == 17 and len(l4) >= 8:
        sp, dp, ulen = struct.unpack_from(">HHH", l4, 0)
        payload = l4[8:ulen]
        tree.append((0, f"UDP {sp} -> {dp} len {ulen}"))
        s, d = f"{src}:{sp}", f"{dst}:{dp}"
        if VCAN_PORT in (sp, dp):
            if payload[:4] == b"CXL2":
                if len(payload) == 4:
                    return Packet(no, ts, s, d, "CANXL-VBUS", len(data), "keepalive", tree, data)
                info = _frame_info(payload[4:], tree)
                return Packet(no, ts, s, d, "CANXL-VBUS", len(data), info, tree, data)
        return Packet(no, ts, s, d, "UDP", len(data), f"{sp} -> {dp} len {ulen - 8}", tree, data)
    if proto == 6 and len(l4) >= 20:
        sp, dp = struct.unpack_from(">HH", l4, 0)
        seq, ack = struct.unpack_from(">II", l4, 4)
        doff = (l4[12] >> 4) * 4
        flags = l4[13]
        fl = "".join(n for b, n in ((0x02, "S"), (0x10, "A"), (0x08, "P"), (0x01, "F"), (0x04, "R")) if flags & b)
        payload = l4[doff:]
        tree.append((0, f"TCP {sp} -> {dp} [{fl}] seq={seq} ack={ack} len={len(payload)}"))
        s, d = f"{src}:{sp}", f"{dst}:{dp}"
        if DLT_PORT in (sp, dp) and payload:
            return Packet(no, ts, s, d, "DLT", len(data), _dlt_summary(payload, tree), tree, data)
        name = "SSH" if 22 in (sp, dp) else "TCP"
        return Packet(no, ts, s, d, name, len(data), f"{sp} -> {dp} [{fl}] len={len(payload)}", tree, data)
    if proto == 1 and len(l4) >= 2:
        names = {0: "Echo reply", 8: "Echo request", 3: "Destination unreachable"}
        return Packet(no, ts, src, dst, "ICMP", len(data), names.get(l4[0], f"type {l4[0]}"), tree, data)
    if proto == 2:
        return Packet(no, ts, src, dst, "IGMP", len(data), "membership", tree, data)
    return Packet(no, ts, src, dst, f"IP/{proto}", len(data), "", tree, data)


class PcapFollower:
    """Incrementally reads new packets from a growing pcap file."""

    def __init__(self, path: str, start_at_end: bool = False):
        self.path = path
        self.f = None
        self.no = 0
        self.ns = False
        self.endian = "<"
        self.t0: float | None = None
        self.start_at_end = start_at_end
        self.ino = None
        self.frags: dict = {}

    def _open(self) -> bool:
        try:
            f = open(self.path, "rb")
        except OSError:
            return False
        hdr = f.read(24)
        if len(hdr) < 24:
            f.close()
            return False
        magic = struct.unpack("<I", hdr[:4])[0]
        if magic in (PCAP_MAGIC_US, PCAP_MAGIC_NS):
            self.endian = "<"
        else:
            magic = struct.unpack(">I", hdr[:4])[0]
            self.endian = ">"
        self.ns = magic == PCAP_MAGIC_NS
        self.f = f
        self.ino = os.fstat(f.fileno()).st_ino
        self.no = 0
        self.t0 = None
        if self.start_at_end:
            self.skip_backlog(keep=0, min_bytes=0)
        return True

    def skip_backlog(self, keep: int, min_bytes: int = 4 << 20) -> int:
        """Jump ahead so that at most `keep` unread packets remain.

        Reads only the 16-byte record headers and seeks over the data, so a capture of hundreds of
        MB is skipped in seconds instead of being decoded. Numbering stays consistent. Does nothing
        if less than `min_bytes` is unread. Returns the number of packets skipped.
        """
        if self.f is None:
            return 0
        size = os.fstat(self.f.fileno()).st_size
        start = self.f.tell()
        if size - start < min_bytes:
            return 0
        no0 = self.no
        ring: collections.deque = collections.deque(maxlen=max(keep, 1))
        pos = start
        while True:
            pos = self.f.tell()
            rec = self.f.read(16)
            if len(rec) < 16:
                break
            sec, frac, incl, _orig = struct.unpack(self.endian + "IIII", rec)
            if pos + 16 + incl > size:
                break
            if self.t0 is None:
                self.t0 = sec + frac / (1e9 if self.ns else 1e6)
            ring.append((pos, self.no))
            self.no += 1
            self.f.seek(incl, os.SEEK_CUR)
        if keep and ring:
            pos, self.no = ring[0]  # re-read the last `keep` packets normally
        self.f.seek(pos)            # otherwise: right after the last complete record
        self.frags.clear()
        return self.no - no0

    def _read_one(self, skip: bool = False):
        pos = self.f.tell()
        rec = self.f.read(16)
        if len(rec) < 16:
            self.f.seek(pos)
            return None
        sec, frac, incl, _orig = struct.unpack(self.endian + "IIII", rec)
        data = self.f.read(incl)
        if len(data) < incl:
            self.f.seek(pos)
            return None
        ts = sec + frac / (1e9 if self.ns else 1e6)
        if self.t0 is None:
            self.t0 = ts
        self.no += 1
        if skip:
            return True
        return decode_packet(self.no, ts, data, self.frags)

    def poll(self, limit: int = 2000) -> list[Packet]:
        if self.f is None and not self._open():
            return []
        # file recreated (VM restarted)?
        try:
            if os.stat(self.path).st_ino != self.ino:
                self.f.close()
                self.f = None
                if not self._open():
                    return []
        except OSError:
            return []
        out = []
        while len(out) < limit:
            p = self._read_one()
            if p is None:
                break
            out.append(p)
        return out

    @property
    def available(self) -> bool:
        return os.path.exists(self.path)


def hexdump(data: bytes, width: int = 16) -> str:
    lines = []
    for i in range(0, len(data), width):
        chunk = data[i:i + width]
        hx = " ".join(f"{b:02x}" for b in chunk)
        asc = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{i:04x}  {hx:<{width * 3}}  {asc}")
    return "\n".join(lines)
