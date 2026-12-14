"""CAN CC / CAN FD / CAN XL frame model and the cxl wire format.

Mirrors include/canxl/canxl.h. Wire format (big endian, 24 byte header):

    u8 type, u8 flags, u16 len, u32 id, u8 sdt, u8 vcid, u16 rsv, u32 af, u64 ts_ns, data[len]
"""

from __future__ import annotations

import struct
from dataclasses import dataclass, field

TYPE_CC, TYPE_FD, TYPE_XL = 0, 1, 2
TYPE_NAMES = {TYPE_CC: "CC", TYPE_FD: "FD", TYPE_XL: "XL"}
TYPE_BY_NAME = {"cc": TYPE_CC, "fd": TYPE_FD, "xl": TYPE_XL}

F_EFF = 0x01
F_RTR = 0x02
F_BRS = 0x04
F_ESI = 0x08
F_XL_SEC = 0x10
F_XL_RRS = 0x20
F_ECHO = 0x40
F_TX = 0x80

SFF_MASK = 0x7FF
EFF_MASK = 0x1FFFFFFF
CC_MAX_DLEN = 8
FD_MAX_DLEN = 64
XL_MAX_DLEN = 2048
FD_LENGTHS = (0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64)

# CiA 611-1 SDU types
SDT_CONTENT_BASED = 0x01
SDT_CC_FD = 0x03
SDT_ETH_FRAME = 0x04
SDT_ETH_FRAME_EXT = 0x05
SDT_CC = 0x06
SDT_FD = 0x07

WIRE_HDR = struct.Struct(">BBBBIIQI")  # type flags sdt vcid id af ts_ns len (v2: len right before data)
assert WIRE_HDR.size == 24

VCAN_MAGIC = 0x43584C32  # "CXL2" (wire format v2)
VCAN_PORT = 29536


def fd_len_round(n: int) -> int:
    for length in FD_LENGTHS:
        if length >= n:
            return length
    raise ValueError(f"CAN FD payload too long: {n}")


@dataclass
class Frame:
    type: int
    id: int
    data: bytes = b""
    flags: int = 0
    sdt: int = 0
    vcid: int = 0
    af: int = 0
    ts_ns: int = 0
    extra: dict = field(default_factory=dict, compare=False, repr=False)

    # ---- constructors -------------------------------------------------
    @classmethod
    def cc(cls, can_id: int, data: bytes = b"", eff: bool = False, rtr: bool = False) -> "Frame":
        return cls(TYPE_CC, can_id, bytes(data), (F_EFF if eff else 0) | (F_RTR if rtr else 0))

    @classmethod
    def fd(cls, can_id: int, data: bytes = b"", eff: bool = False, brs: bool = True, esi: bool = False) -> "Frame":
        return cls(TYPE_FD, can_id, bytes(data), (F_EFF if eff else 0) | (F_BRS if brs else 0) | (F_ESI if esi else 0))

    @classmethod
    def xl(cls, prio: int, data: bytes, sdt: int = SDT_CONTENT_BASED, vcid: int = 0, af: int = 0,
           sec: bool = False) -> "Frame":
        return cls(TYPE_XL, prio, bytes(data), F_XL_SEC if sec else 0, sdt, vcid, af)

    # ---- validation (same rules as cxl_frame_validate) ----------------
    def validate(self) -> None:
        n = len(self.data)
        if self.type == TYPE_CC:
            if n > CC_MAX_DLEN:
                raise ValueError(f"CAN CC payload {n} > 8")
            if self.flags & (F_BRS | F_ESI | F_XL_SEC | F_XL_RRS):
                raise ValueError("invalid flags for CAN CC")
            self._check_id()
        elif self.type == TYPE_FD:
            if n > FD_MAX_DLEN or fd_len_round(n) != n:
                raise ValueError(f"CAN FD payload length {n} not one of {FD_LENGTHS}")
            if self.flags & (F_RTR | F_XL_SEC | F_XL_RRS):
                raise ValueError("invalid flags for CAN FD")
            self._check_id()
        elif self.type == TYPE_XL:
            if not 1 <= n <= XL_MAX_DLEN:
                raise ValueError(f"CAN XL payload length {n} not in 1..2048")
            if self.flags & (F_EFF | F_RTR | F_BRS | F_ESI):
                raise ValueError("invalid flags for CAN XL")
            if self.id & ~SFF_MASK:
                raise ValueError("CAN XL priority id is 11 bit")
            if not 0 <= self.vcid <= 255 or not 0 <= self.sdt <= 255:
                raise ValueError("sdt/vcid are 8 bit")
        else:
            raise ValueError(f"unknown frame type {self.type}")

    def _check_id(self) -> None:
        mask = EFF_MASK if self.flags & F_EFF else SFF_MASK
        if self.id & ~mask:
            raise ValueError(f"id 0x{self.id:X} exceeds {'29' if self.flags & F_EFF else '11'} bits")

    # ---- wire format ---------------------------------------------------
    def encode(self) -> bytes:
        return WIRE_HDR.pack(self.type, self.flags, self.sdt, self.vcid, self.id, self.af, self.ts_ns,
                             len(self.data)) + self.data

    @classmethod
    def decode(cls, buf: bytes | memoryview) -> "Frame":
        if len(buf) < WIRE_HDR.size:
            raise ValueError("short frame")
        t, flags, sdt, vcid, fid, af, ts, n = WIRE_HDR.unpack_from(buf)
        if n > XL_MAX_DLEN:
            raise ValueError("frame length out of range")
        if len(buf) < WIRE_HDR.size + n:
            raise ValueError("truncated frame payload")
        return cls(t, fid, bytes(buf[WIRE_HDR.size:WIRE_HDR.size + n]), flags, sdt, vcid, af, ts)

    # ---- presentation --------------------------------------------------
    def __str__(self) -> str:
        return self.format()

    def format(self, max_data: int = 32) -> str:
        if self.type == TYPE_XL:
            head = (f"XL prio=0x{self.id:03X} sdt=0x{self.sdt:02X} vcid={self.vcid} af=0x{self.af:08X}"
                    f"{' SEC' if self.flags & F_XL_SEC else ''}")
        else:
            width = 8 if self.flags & F_EFF else 3
            head = (f"{TYPE_NAMES.get(self.type, '??')} id={self.id:0{width}X}"
                    f"{' RTR' if self.flags & F_RTR else ''}{' BRS' if self.flags & F_BRS else ''}"
                    f"{' ESI' if self.flags & F_ESI else ''}")
        shown = self.data[:max_data].hex(" ").upper()
        more = " ..." if len(self.data) > max_data else ""
        return f"{head} len={len(self.data):<4} [{shown}{more}]"


def parse_hex(s: str) -> bytes:
    s = s.replace(" ", "").replace(":", "").replace(".", "")
    if s.startswith(("0x", "0X")):
        s = s[2:]
    return bytes.fromhex(s)
