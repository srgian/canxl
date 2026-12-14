"""DLT (COVESA Diagnostic Log and Trace) client and decoder (stdlib only).

Connects to a DLT daemon over TCP (port 3490), the same way dlt-viewer does,
and decodes verbose-mode log messages.  Used by the TUI's DLT pane and the
end-to-end test; dlt-viewer can be pointed at the same endpoint.
"""

from __future__ import annotations

import socket
import struct
import time
from dataclasses import dataclass, field

DLT_PORT = 3490
LEVELS = {1: "FATAL", 2: "ERROR", 3: "WARN", 4: "INFO", 5: "DEBUG", 6: "VERB"}

HTYP_UEH, HTYP_MSBF, HTYP_WEID, HTYP_WSID, HTYP_WTMS = 0x01, 0x02, 0x04, 0x08, 0x10

TYPE_BOOL, TYPE_SINT, TYPE_UINT, TYPE_FLOA = 0x10, 0x20, 0x40, 0x80
TYPE_STRG, TYPE_RAWD = 0x200, 0x400
SCOD_HEX = 0x10000


@dataclass
class DltMessage:
    ecu: str
    apid: str
    ctid: str
    level: int
    mcnt: int
    session: int
    tmsp: float  # seconds since target boot
    args: list = field(default_factory=list)
    recv_time: float = 0.0
    verbose: bool = True

    @property
    def level_name(self) -> str:
        return LEVELS.get(self.level, str(self.level))

    @property
    def text(self) -> str:
        out = []
        for a in self.args:
            if isinstance(a, bytes):
                out.append(a.hex(" "))
            else:
                out.append(str(a))
        return " ".join(out)


def _id(b: bytes) -> str:
    return b.split(b"\0", 1)[0].decode("ascii", "replace")


def _args(payload: bytes, count: int, big: bool) -> list:
    e = ">" if big else "<"
    out = []
    off = 0
    for _ in range(count):
        if off + 4 > len(payload):
            break
        ti = struct.unpack_from(e + "I", payload, off)[0]
        off += 4
        tyle = ti & 0x0F
        size = {1: 1, 2: 2, 3: 4, 4: 8, 5: 16}.get(tyle, 0)
        if ti & (TYPE_STRG | TYPE_RAWD):
            ln = struct.unpack_from(e + "H", payload, off)[0]
            off += 2
            data = payload[off:off + ln]
            off += ln
            if ti & TYPE_STRG:
                out.append(data.rstrip(b"\0").decode("utf-8", "replace"))
            else:
                out.append(bytes(data))
        elif ti & TYPE_BOOL:
            out.append(bool(payload[off]))
            off += 1
        elif ti & (TYPE_UINT | TYPE_SINT):
            fmt = {1: "B", 2: "H", 4: "I", 8: "Q"}[size]
            if ti & TYPE_SINT:
                fmt = fmt.lower()
            v = struct.unpack_from(e + fmt, payload, off)[0]
            off += size
            out.append(f"0x{v:x}" if ti & SCOD_HEX else v)
        elif ti & TYPE_FLOA:
            fmt = {4: "f", 8: "d"}.get(size, "d")
            out.append(struct.unpack_from(e + fmt, payload, off)[0])
            off += size
        else:
            break  # unknown type: stop decoding this message
    return out


def decode(buf: bytes) -> tuple[DltMessage | None, int]:
    """Decode one message from the start of buf. Returns (msg, consumed) or (None, 0) if incomplete.

    Never raises: anything that is not a well-formed DLT v1 message is skipped byte by byte until
    the stream is in step again.
    """
    if len(buf) < 4:
        return None, 0
    htyp, ln = buf[0], struct.unpack_from(">H", buf, 2)[0]
    hdr = 4 + 4 * bool(htyp & HTYP_WEID) + 4 * bool(htyp & HTYP_WSID) + 4 * bool(htyp & HTYP_WTMS) \
        + 10 * bool(htyp & HTYP_UEH)
    if (htyp >> 5) & 7 != 1 or ln < hdr:
        return None, 1  # not a DLT v1 header: resync by one byte
    if len(buf) < ln:
        return None, 0
    try:
        return _decode(buf, ln)
    except (struct.error, KeyError, IndexError, ValueError):
        return None, 1


def _decode(buf: bytes, ln: int) -> tuple[DltMessage, int]:
    htyp, mcnt = buf[0], buf[1]
    off = 4
    ecu = ""
    session = 0
    tmsp = 0
    if htyp & HTYP_WEID:
        ecu = _id(buf[off:off + 4])
        off += 4
    if htyp & HTYP_WSID:
        session = struct.unpack_from(">I", buf, off)[0]
        off += 4
    if htyp & HTYP_WTMS:
        tmsp = struct.unpack_from(">I", buf, off)[0]
        off += 4
    apid = ctid = ""
    level = 0
    verbose = False
    nargs = 0
    if htyp & HTYP_UEH:
        msin, nargs = buf[off], buf[off + 1]
        apid, ctid = _id(buf[off + 2:off + 6]), _id(buf[off + 6:off + 10])
        off += 10
        verbose = bool(msin & 1)
        if ((msin >> 1) & 7) == 0:  # LOG
            level = msin >> 4
    payload = buf[off:ln]
    args = _args(payload, nargs, bool(htyp & HTYP_MSBF)) if verbose else [bytes(payload)]
    return DltMessage(ecu, apid, ctid, level, mcnt, session, tmsp / 10000.0, args, time.time(), verbose), ln


class DltClient:
    """Non-blocking TCP client: call poll() regularly, it returns new messages."""

    def __init__(self, host: str, port: int = DLT_PORT):
        self.host, self.port = host, port
        self.sock: socket.socket | None = None
        self.buf = b""
        self.error = ""
        self.received = 0

    def connect(self, timeout: float = 2.0) -> bool:
        try:
            s = socket.create_connection((self.host, self.port), timeout=timeout)
            s.setblocking(False)
            self.sock = s
            self.buf = b""  # never glue a partial message of the old connection to the new stream
            self.error = ""
            return True
        except OSError as e:
            self.error = str(e)
            self.sock = None
            return False

    def close(self):
        if self.sock:
            self.sock.close()
        self.sock = None

    def poll(self, max_bytes: int = 1 << 20) -> list[DltMessage]:
        if not self.sock:
            return []
        try:
            while len(self.buf) < max_bytes:
                chunk = self.sock.recv(65536)
                if not chunk:
                    self.error = "connection closed"
                    self.close()
                    break
                self.buf += chunk
        except BlockingIOError:
            pass
        except OSError as e:
            self.error = str(e)
            self.close()
        out = []
        while True:
            m, used = decode(self.buf)
            if not used:
                break
            self.buf = self.buf[used:]
            if m:
                out.append(m)
        self.received += len(out)
        return out


def parse_lat_report(text: str) -> dict | None:
    """Latency report of a can-consumer (DLT context LAT), one per consumer per second:

    'lat name=rt sched=30f n=1000 p50=9.1 p99=27.0 p999=60.2 max=91.0 avg=11.2 cc=333 fd=333 xl=334
     drop=0 dev_drop=0 clients=3 attached=1 hist=0,0,12,...'   (latencies in microseconds)
    """
    if not text.startswith("lat "):
        return None
    kv = dict(p.split("=", 1) for p in text.split()[1:] if "=" in p)
    try:
        out: dict = {k: float(kv[k]) for k in ("n", "p50", "p99", "p999", "max", "avg")}
        for k in ("cc", "fd", "xl", "drop", "dev_drop", "clients", "attached"):
            out[k] = int(kv.get(k, 0))
        out["hist"] = [int(x) for x in kv.get("hist", "").split(",") if x]
        out["name"], out["sched"] = kv["name"], kv.get("sched", "?")
        return out
    except (KeyError, ValueError):
        return None


def read_dlt_file(path: str) -> list[DltMessage]:
    """Read a .dlt storage file (as written by dlt-lite -f)."""
    data = open(path, "rb").read()
    out, off = [], 0
    while off + 16 <= len(data):
        if data[off:off + 4] != b"DLT\x01":
            off += 1
            continue
        m, used = decode(data[off + 16:])
        if not used:
            break
        if m:
            m.recv_time = struct.unpack_from("<I", data, off + 4)[0] + struct.unpack_from("<I", data, off + 8)[0] / 1e6
            out.append(m)
        off += 16 + used
    return out
