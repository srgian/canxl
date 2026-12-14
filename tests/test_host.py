#!/usr/bin/env python3
"""Unit tests of the host-side Python library (stdlib unittest, no QNX needed).

    python3 -m unittest discover -s tests -p 'test_*.py'
"""
import os
import struct
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.join(ROOT, "host"))

from canxl_client import sc_decode, sc_encode  # noqa: E402
from canxl_tools import Frame  # noqa: E402
from canxl_tools import dlt, pcap  # noqa: E402
from canxl_tools.frame import F_XL_SEC, WIRE_HDR  # noqa: E402


class WireFormat(unittest.TestCase):
    def test_v2_layout(self):
        f = Frame.xl(0x2A5, bytes(range(10)), sdt=0x05, vcid=7, af=0xDEADBEEF, sec=True)
        b = f.encode()
        self.assertEqual(WIRE_HDR.size, 24)
        self.assertEqual(b[:4], bytes([2, F_XL_SEC, 0x05, 7]))
        self.assertEqual(struct.unpack(">I", b[4:8])[0], 0x2A5)
        self.assertEqual(struct.unpack(">I", b[8:12])[0], 0xDEADBEEF)
        self.assertEqual(struct.unpack(">I", b[20:24])[0], 10)   # length right before the data
        self.assertEqual(b[24:], bytes(range(10)))

    def test_round_trip_all_types(self):
        for f in (Frame.cc(0x7FF, b"\x01" * 8), Frame.cc(0x1FFFFFFF, b"", eff=True, rtr=True),
                  Frame.fd(0x123, bytes(64), brs=True, esi=True), Frame.xl(0x1, bytes(2048), vcid=255)):
            self.assertEqual(Frame.decode(f.encode()).encode(), f.encode())

    def test_rejects_bad_lengths(self):
        b = bytearray(Frame.xl(0x1, b"\x00").encode())
        struct.pack_into(">I", b, 20, 4096)
        with self.assertRaises(ValueError):
            Frame.decode(bytes(b) + bytes(4096))
        with self.assertRaises(ValueError):
            Frame.decode(Frame.cc(1, b"\x01\x02").encode()[:-1])

    def test_validation(self):
        with self.assertRaises(ValueError):
            Frame.cc(0x800, b"").validate()
        with self.assertRaises(ValueError):
            Frame(1, 0x10, bytes(13)).validate()   # FD length 13 is not a DLC length


class SocketCan(unittest.TestCase):
    def test_mapping_round_trip(self):
        frames = [Frame.cc(0x123, b"\x01\x02"), Frame.cc(0x1234567, b"", eff=True, rtr=True),
                  Frame.fd(0x55, bytes(12), brs=True, esi=True),
                  Frame.xl(0x2A5, bytes(100), sdt=4, vcid=9, af=0xCAFE, sec=True)]
        for f in frames:
            self.assertEqual(sc_decode(sc_encode(f)).encode(), f.encode())


class Dlt(unittest.TestCase):
    def test_lat_report(self):
        r = dlt.parse_lat_report("lat name=rt sched=30f n=1000 p50=9.1 p99=27.0 p999=60.2 max=91.0 avg=11.2 "
                                 "cc=333 fd=333 xl=334 drop=0 dev_drop=2 clients=3 attached=1 hist=0,0,12,900,88")
        self.assertEqual((r["name"], r["sched"], r["n"], r["p99"], r["xl"], r["dev_drop"]), ("rt", "30f", 1000, 27.0, 334, 2))
        self.assertEqual(r["hist"], [0, 0, 12, 900, 88])
        self.assertIsNone(dlt.parse_lat_report("consumer started"))
        self.assertIsNone(dlt.parse_lat_report("lat name=x n=oops"))

    def test_decode_verbose(self):
        # message as built by lib/dlt.c: string "hi", uint32 hex 0x123, raw AA BB CC
        hdr = bytes([0x3D, 7, 0, 52]) + b"QCXL" + struct.pack(">II", 0x01020304, 0x0A0B0C0D)
        ext = bytes([0x01 | (4 << 4), 3]) + b"CRT\0FRM\0"
        args = (struct.pack("<IH", 0x00008200, 3) + b"hi\0" + struct.pack("<II", 0x00010043, 0x123)
                + struct.pack("<IH", 0x400, 3) + b"\xAA\xBB\xCC")
        m, used = dlt.decode(hdr + ext + args)
        self.assertEqual(used, 52)
        self.assertEqual((m.ecu, m.apid, m.ctid, m.level_name, m.session), ("QCXL", "CRT", "FRM", "INFO", 0x01020304))
        self.assertEqual(m.args, ["hi", "0x123", b"\xAA\xBB\xCC"])

    def test_resync_after_partial_message(self):
        """A stream that starts in the middle of a message (e.g. after a reconnect) must not raise."""
        hdr = bytes([0x3D, 7, 0, 36]) + b"QCXL" + struct.pack(">II", 1, 2)
        ext = bytes([0x01 | (4 << 4), 1]) + b"CRT\0MAIN"
        good = hdr + ext + struct.pack("<IH", 0x00008200, 4) + b"abc\0"
        self.assertEqual(len(good), 36)
        # tail of a message whose args claim more than there is, then two good messages
        stream = good[20:] + bytes([0x3D, 1, 0, 30]) + bytes(26) + good + good
        msgs, off = [], 0
        while off < len(stream):
            m, used = dlt.decode(stream[off:])
            if not used:
                break
            off += used
            if m:
                msgs.append(m)
        self.assertGreaterEqual(len(msgs), 2)
        self.assertEqual(msgs[-1].args, ["abc"])


class Pcap(unittest.TestCase):
    def test_vbus_and_reassembly(self):
        f = Frame.xl(0x5C5, bytes(1800), vcid=1)
        udp_payload = b"CXL2" + f.encode()
        ip_payload = struct.pack(">HHHH", 40000, 29536, 8 + len(udp_payload), 0) + udp_payload
        eth = bytes(6) + bytes(6) + b"\x08\x00"

        def ip(off, more, chunk):
            h = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(chunk), 0x1234, (0x2000 if more else 0) | off // 8,
                            64, 17, 0, bytes([10, 0, 0, 1]), bytes([10, 0, 0, 2]))
            return eth + h + chunk
        frags: dict = {}
        p1 = pcap.decode_packet(1, 0.0, ip(0, True, ip_payload[:1480]), frags)
        p2 = pcap.decode_packet(2, 0.0, ip(1480, False, ip_payload[1480:]), frags)
        self.assertIn("reassembly pending", p1.info)
        self.assertEqual(p2.proto, "CANXL-VBUS")
        self.assertIn("prio=0x5C5", p2.info)
        self.assertIn("reassembled from 2", p2.info)

    def test_skip_backlog(self):
        """A large unread capture is skipped by seeking; the last `keep` packets are still decoded."""
        import tempfile
        rec = bytes(60)  # one minimal Ethernet frame
        with tempfile.NamedTemporaryFile(suffix=".pcap", delete=False) as f:
            f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
            for i in range(1000):
                f.write(struct.pack("<IIII", 100 + i, 0, len(rec), len(rec)) + rec)
            f.write(struct.pack("<IIII", 2000, 0, len(rec), len(rec)) + rec[:10])  # incomplete record
            path = f.name
        fol = tail = pcap.PcapFollower(path)
        try:
            self.assertTrue(fol._open())
            self.assertEqual(fol.skip_backlog(keep=10, min_bytes=0), 990)
            got = fol.poll(limit=100)
            self.assertEqual([p.no for p in got], list(range(991, 1001)))
            self.assertEqual(fol.t0, 100.0)
            self.assertEqual(fol.skip_backlog(keep=10, min_bytes=0), 0)  # nothing complete left
            tail = pcap.PcapFollower(path, start_at_end=True)
            self.assertEqual(tail.poll(), [])
            self.assertEqual(tail.no, 1000)
        finally:
            for fl in (fol, tail):
                if fl.f is not None:
                    fl.f.close()
            os.unlink(path)


if __name__ == "__main__":
    unittest.main()
