#!/usr/bin/env python3
"""End-to-end test of the QNX CAN CC/FD/XL stack running in QEMU.

  host  --vcan-udp-->  dev-canxl /dev/canxl0  -->  can-consumer (QNX)   frames checked bit-exact
  QNX can-send  -->  dev-canxl  --vcan-udp-->  host                     the other direction
  DLT: logs, latency reports and the frame trace of the consumers on TCP 3490 (dlt-viewer protocol).
  Latency: the two SLM-supervised consumers (30f and 10r) report driver RX -> read() latency.
  Fault recovery: SLM restarts a killed consumer or driver; consumers reattach to a new driver.
  Capture: the QEMU pcap of the VM network decodes the virtual bus and DLT.

QNX-side checks run over ssh with the image's key: the test starts can-consumer with -H, which prints
every received frame in wire format, and compares the frames with what the host sent.

Usage: e2e_test.py [--qnx 192.168.122.50] [--burst 1000]
"""

from __future__ import annotations

import argparse
import os
import random
import re
import subprocess
import sys
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from canxl_tools import DEFAULT_QNX_IP, Frame, VCanBus  # noqa: E402
from canxl_tools import qnx  # noqa: E402
from canxl_tools.dlt import DltClient, parse_lat_report  # noqa: E402
from canxl_tools.frame import F_ECHO, F_TX, TYPE_XL  # noqa: E402

results: list[tuple[str, bool, str]] = []


def same(a: Frame, b: Frame) -> bool:
    mask = ~(F_TX | F_ECHO) & 0xFF
    return (a.type, a.id, a.flags & mask, a.data, a.sdt, a.vcid, a.af) == \
           (b.type, b.id, b.flags & mask, b.data, b.sdt, b.vcid, b.af)


def check(name):
    def deco(fn):
        def run(*args):
            t0 = time.monotonic()
            try:
                detail = fn(*args) or ""
                ok = True
            except AssertionError as e:
                ok, detail = False, str(e)
            except Exception as e:  # noqa: BLE001
                ok, detail = False, f"{type(e).__name__}: {e}\n{traceback.format_exc()}"
            results.append((name, ok, detail))
            print(f"[{'PASS' if ok else 'FAIL'}] {name} ({time.monotonic() - t0:.1f}s) {detail}", flush=True)
            return ok
        return run
    return deco


def boundary_frames() -> list[Frame]:
    return [
        Frame.cc(0x000, b""),
        Frame.cc(0x7FF, bytes(range(8))),
        Frame.cc(0x1FFFFFFF, b"\xDE\xAD\xBE\xEF", eff=True),
        Frame.cc(0x123, b"", rtr=True),
        Frame.fd(0x456, bytes(range(12)), brs=True),
        Frame.fd(0x18FF00AA, bytes(range(64)), eff=True, brs=False, esi=True),
        Frame.xl(0x001, b"\x42", sdt=0x01, vcid=0),
        Frame.xl(0x2AA, bytes(i & 0xFF for i in range(1392)), sdt=0x03, vcid=7, af=0x12345678),
        Frame.xl(0x7FF, bytes((i * 7) & 0xFF for i in range(1393)), sdt=0x05, vcid=255, af=0xFFFFFFFF, sec=True),
        Frame.xl(0x100, bytes((i * 13) & 0xFF for i in range(2048)), sdt=0x01, vcid=1, af=0xCAFE),
    ]


def ssh(args, cmd: str, timeout: float = 15):
    return qnx.ssh(args.qnx, cmd, timeout=timeout)


class QnxConsumer:
    """can-consumer started on QNX over ssh; collects its output."""

    def __init__(self, args, opts: str):
        self.p = subprocess.Popen(qnx.ssh_cmd(args.qnx) + [f"can-consumer {opts}"], stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True)
        time.sleep(1.5)  # logged in and attached

    def output(self, timeout: float = 20) -> str:
        try:
            out, _ = self.p.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            out, _ = self.p.communicate()
        return out

    def frames(self, timeout: float = 20) -> list[Frame]:
        out = []
        for line in self.output(timeout).splitlines():
            line = line.strip()
            if re.fullmatch(r"[0-9a-f]{48,}", line):
                out.append(Frame.decode(bytes.fromhex(line)))
        return out


def send_paced(bus: VCanBus, frames: list[Frame], every: int = 50, pause: float = 0.005) -> None:
    for i, f in enumerate(frames):
        bus.send(f)
        if i % every == every - 1:
            time.sleep(pause)  # the virtual bus is UDP (no flow control)


def lat_reports(msgs) -> dict[str, dict]:
    """Latest 'lat name=... k=v' report of each consumer."""
    out = {}
    for m in msgs:
        r = parse_lat_report(m.text) if m.ctid == "LAT" else None
        if r:
            out[r["name"]] = r
    return out


# ----------------------------------------------------------------- tests
@check("dev-canxl resource manager: device info via devctl")
def t_info(args, bus):
    r = ssh(args, "can-consumer -i")
    out = r.stdout
    assert r.returncode == 0, out + r.stderr
    assert "vcan-udp" in out and "CC FD XL" in out and "sic-xl" in out, out
    clients = re.search(r"clients\s+(\d+)", out)
    assert clients and int(clients.group(1)) >= 3, f"expected the two SLM consumers + us: {out}"
    return f"backend vcan-udp, transceiver sic-xl, CC/FD/XL, {clients.group(1)} client sessions"


@check("host -> QNX consumer: CC/FD/XL boundary frames bit-exact (XL up to 2048 B)")
def t_boundary(args, bus):
    frames = boundary_frames()
    c = QnxConsumer(args, f"-H -E -n {len(frames)} -T 10")
    send_paced(bus, frames)
    got = c.frames()
    assert len(got) == len(frames), f"received {len(got)}/{len(frames)}"
    for i, (a, b) in enumerate(zip(frames, got)):
        assert same(a, b), f"frame {i} differs:\n sent {a}\n got  {b}"
    return f"{len(frames)} frames: CC 0/8 B, EFF, RTR, FD 12/64 B BRS/ESI, XL 1/1392/1393/2048 B SDT/VCID/AF/SEC"


@check("host -> QNX consumer: 200 random frames in order, bit-exact")
def t_random(args, bus):
    from canxl_client import random_frame  # noqa: PLC0415
    rnd = random.Random(7)
    frames = [random_frame([0, 1, 2], rnd) for _ in range(200)]
    c = QnxConsumer(args, f"-H -E -n {len(frames)} -T 15")
    send_paced(bus, frames)
    got = c.frames()
    assert len(got) == len(frames), f"received {len(got)}/{len(frames)}"
    bad = [i for i, (a, b) in enumerate(zip(frames, got)) if not same(a, b)]
    assert not bad, f"{len(bad)} frames differ, first at {bad[0]}"
    return f"{len(frames)} frames ({sum(len(f.data) for f in frames)} bytes) identical and in order"


@check("burst: frames delivered to a QNX consumer without loss")
def t_burst(args, bus):
    from canxl_client import random_frame  # noqa: PLC0415
    rnd = random.Random(99)
    frames = [random_frame([0, 1, 2], rnd) for _ in range(args.burst)]
    c = QnxConsumer(args, f"-q -E -Q 8192 -n {len(frames)} -T 20")
    t0 = time.monotonic()
    send_paced(bus, frames)
    dt = time.monotonic() - t0
    out = c.output()
    m = re.search(r"received (\d+) frames", out)
    assert m and int(m.group(1)) == len(frames), f"consumer: {out.strip()}"
    payload = sum(len(f.data) for f in frames)
    return f"{len(frames)} frames in {dt:.2f}s ({len(frames) / dt:.0f} fr/s, {payload / dt / 1024:.0f} kB/s), 0 lost"


@check("QNX can-consumer: acceptance filters on type + VCID and on id/mask")
def t_filters(args, bus):
    c1 = QnxConsumer(args, "-n 3 -t xl -V 2 -x 4 -E -T 10")
    c2 = QnxConsumer(args, "-n 2 -f 0x140:0x7F0 -x 4 -E -T 10")
    bus.send(Frame.cc(0x111, b"\x01"))
    for i in range(3):
        bus.send(Frame.xl(0x20 + i, bytes([i]) * 50, vcid=2))
        bus.send(Frame.xl(0x30 + i, bytes([i]) * 50, vcid=1))
    bus.send(Frame.cc(0x13F, b"\x02"))
    bus.send(Frame.cc(0x145, b"\x03"))
    bus.send(Frame.fd(0x14A, bytes(8)))
    out1, out2 = c1.output(), c2.output()
    l1 = [ln for ln in out1.splitlines() if ln.startswith("(") and " XL " in ln]
    assert len(l1) == 3 and all("vcid=2" in ln for ln in l1), f"type/VCID consumer:\n{out1}"
    l2 = [ln for ln in out2.splitlines() if ln.startswith("(")]
    assert len(l2) == 2 and "id=145" in l2[0] and "id=14A" in l2[1], f"id/mask consumer:\n{out2}"
    return "XL vcid=2: 3/3 frames, others filtered; id 0x140/0x7F0: 0x145 + 0x14A, 0x13F filtered"


@check("QNX can-send -> virtual bus -> host, and local delivery to QNX consumers")
def t_qnx_send(args, bus):
    bus.keepalive(force=True)
    time.sleep(0.2)
    while bus.recv(timeout=0.05):
        pass
    local = QnxConsumer(args, "-n 3 -e -x 2 -T 10")
    r = ssh(args, "can-send xl 0x77 -V 2 -s 3 -a 0xABCD -l 600 && can-send fd 0x123 -b 00112233445566778899AABB "
                  "&& can-send cc -e 0x1234567 0102")
    assert r.returncode == 0, r.stdout + r.stderr
    got = [bus.recv(timeout=2) for _ in range(3)]
    assert all(got), f"received {sum(map(bool, got))}/3: {r.stdout}"
    assert got[0].type == TYPE_XL and len(got[0].data) == 600 and got[0].vcid == 2 and got[0].af == 0xABCD
    assert got[1].type == 1 and got[1].data == bytes.fromhex("00112233445566778899AABB")
    assert got[2].id == 0x1234567 and got[2].flags & 1
    out = local.output()
    lines = [ln for ln in out.splitlines() if ln.startswith("(")]
    assert len(lines) == 3 and all("<local>" in ln for ln in lines), f"local consumer:\n{out}"
    return "XL 600 B, FD 12 B, CC EFF received on the host and by a local consumer (marked <local>)"


@check("DLT: QNX logs, latency reports and live frame trace on TCP 3490")
def t_dlt(args, bus):
    d = DltClient(args.qnx)
    assert d.connect(), f"connect {args.qnx}:3490: {d.error}"
    time.sleep(0.5)
    msgs = d.poll()  # replay of recent history
    apps = {m.apid for m in msgs}
    assert {"CXLD", "CRT", "CAPP"} <= apps, f"history apps {apps}"
    time.sleep(1.1)  # let the trace rate limiter refill
    ids = (0x5A1, 0x5A2, 0x5A3)
    bus.send(Frame.cc(ids[0], b"\xDE\xAD"))
    bus.send(Frame.fd(ids[1], bytes(range(16))))
    bus.send(Frame.xl(ids[2], bytes(100), vcid=3))
    deadline = time.monotonic() + 3
    seen: dict[int, str] = {}
    while time.monotonic() < deadline and len(seen) < 3:
        for m in d.poll():
            if m.apid == "CRT" and m.ctid == "FRM":
                t = m.text.lower()
                for i in ids:
                    if i not in seen and (f"id={i:x} " in t or f"prio=0x{i:03x}" in t):
                        found = re.findall(r"latency_us=([\d.]+)", t)
                        seen[i] = found[0] if found else ""
        time.sleep(0.05)
    d.close()
    assert len(seen) == 3, f"frame traces seen for {[hex(i) for i in seen]}"
    assert all(seen.values()), "frame trace without latency"
    return (f"{len(msgs)} history messages ({', '.join(sorted(apps))}); CC/FD/XL traced live by the real-time "
            f"consumer, latency {' / '.join(seen[i] for i in ids)} us")


@check("real-time: priorities and latency reports of the two consumers")
def t_latency(args, bus):
    ps = ssh(args, "pidin -f anpl | grep -E 'dev-canxl|can-consumer'").stdout
    prios = re.findall(r"can-consumer\s+(\d+[fr])", ps)
    assert "30f" in prios and "10r" in prios, f"consumer priorities: {ps}"
    assert re.search(r"dev-canxl\s+30f", ps), f"driver not real-time: {ps}"
    d = DltClient(args.qnx)
    assert d.connect(), d.error
    d.poll()
    for i in range(300):
        bus.send(Frame.cc(0x600 + (i % 16), b"\x01"))
        time.sleep(0.003)
    deadline = time.monotonic() + 3
    rep = {}
    while time.monotonic() < deadline and not (rep.get("rt", {}).get("n") and rep.get("app", {}).get("n")):
        rep.update(lat_reports(d.poll()))
        time.sleep(0.1)
    d.close()
    for name, sched in (("rt", "30f"), ("app", "10r")):
        r = rep.get(name)
        assert r and r["sched"] == sched and r["n"] > 0, f"no report from {name}: {rep}"
        assert 0 < r["p50"] <= r["p99"] <= r["max"], r
    return "; ".join(f"{n} {rep[n]['sched']}: {rep[n]['n']:.0f} frames/s, p50 {rep[n]['p50']:.0f} us, "
                     f"p99 {rep[n]['p99']:.0f} us" for n in ("rt", "app"))


def _pid(args, name: str) -> list[int]:
    r = ssh(args, f"pidin -p {name} -f a", timeout=10)
    return sorted(int(x) for x in r.stdout.split() if x.isdigit())


def _rt_pid(args) -> int | None:
    r = ssh(args, "slmctl \"active -v\" 2>/dev/null | grep canxl-rt", timeout=10)
    nums = [int(x) for x in r.stdout.split() if x.isdigit()]
    return nums[-1] if nums else None


def _probe(d: DltClient, bus: VCanBus, ident: int, timeout: float) -> float | None:
    """Send a CC frame every 10 ms until the real-time consumer traces one; returns when it was seen."""
    deadline = time.monotonic() + timeout
    tag = f"id={ident:x} "
    while time.monotonic() < deadline:
        bus.send(Frame.cc(ident, b"\x5a"))
        t_end = time.monotonic() + 0.01
        while time.monotonic() < t_end:
            for m in d.poll():
                if m.apid == "CRT" and m.ctid == "FRM" and tag in m.text.lower():
                    return time.monotonic()
            time.sleep(0.002)
    return None


@check("fault recovery: SLM restarts a killed consumer / driver; consumers reattach")
def t_recovery(args, bus):
    r = ssh(args, "slmctl \"active -v\" 2>/dev/null | grep -c canxl", timeout=10)
    assert r.stdout.strip() not in ("", "0"), "stack is not supervised by SLM (image built without --slm=yes?)"
    d = DltClient(args.qnx)
    assert d.connect(), d.error
    d.poll()
    assert _probe(d, bus, 0x5F0, 3), "no frames before the test"
    out = []

    # 1) the real-time consumer dies: SLM restarts it
    old = _rt_pid(args)
    ssh(args, f"kill -9 {old}", timeout=10)
    t_kill = time.monotonic()
    t_back = _probe(d, bus, 0x5F1, 10)
    new = _rt_pid(args)
    assert t_back, "frames did not reach the consumer again after kill -9"
    assert new and new != old, f"consumer pid {old} -> {new}: not restarted"
    out.append(f"rt consumer killed -> restarted by SLM (pid {old}->{new}), frames again after "
               f"{(t_back - t_kill) * 1000:.0f} ms")

    # 2) the driver dies: SLM restarts it; both consumers keep running and reattach
    old_dev, cons = _pid(args, "dev-canxl"), _pid(args, "can-consumer")
    ssh(args, "slay -f -s KILL dev-canxl", timeout=10)
    t_kill = time.monotonic()
    bus.keepalive(force=True)
    t_back = _probe(d, bus, 0x5F2, 10)
    d.close()
    assert t_back, "frames did not resume after killing dev-canxl"
    new_dev = _pid(args, "dev-canxl")
    assert new_dev and new_dev != old_dev, "dev-canxl not restarted"
    assert _pid(args, "can-consumer") == cons, "consumers restarted, expected them to reattach"
    log = ssh(args, "grep reattached /data/var/log/consumer-rt.log | tail -1", timeout=10).stdout.strip()
    out.append(f"dev-canxl killed -> restarted by SLM (pid {old_dev[0]}->{new_dev[0]}), consumers kept running "
               f"and {log.split(']: ')[-1] if log else 'reattached'}; frames again after "
               f"{(t_back - t_kill) * 1000:.0f} ms")
    return "; ".join(out)


@check("capture: QEMU pcap decodes the virtual bus and DLT")
def t_capture(args, bus):
    from canxl_tools.pcap import PcapFollower  # noqa: PLC0415
    path = os.environ.get("CANXL_PCAP", os.path.join(HERE, "..", "image", "vm", "output", "canxl.pcap"))
    assert os.path.exists(path), f"{path} missing (image built without the qemu_options snippet?)"
    pf = PcapFollower(path, start_at_end=True)
    pf.poll()
    d = DltClient(args.qnx)
    d.connect()
    time.sleep(1.1)
    bus.send(Frame.xl(0x5C5, bytes(1800), vcid=1))  # 1800 B: IPv4 fragments on the 1500 B MTU
    time.sleep(1.0)
    d.poll()
    d.close()
    pk = pf.poll(100000)
    vb = [p for p in pk if p.proto == "CANXL-VBUS" and "prio=0x5C5" in p.info]
    dl = [p for p in pk if p.proto == "DLT"]
    assert vb, "virtual bus frame not in capture"
    assert dl, "no DLT in capture"
    return f"{len(pk)} packets: XL 1800 B virtual bus frame (reassembled) + {len(dl)} DLT packets decoded"


@check("driver statistics via devctl")
def t_stats(args, bus):
    out = ssh(args, "can-consumer -i").stdout
    rx = re.search(r"rx frames\s+CC (\d+)\s+FD (\d+)\s+XL (\d+).*?(\d+) dropped", out)
    assert rx, out
    cc, fd, xl, dropped = map(int, rx.groups())
    assert cc and fd and xl, out
    return f"rx CC {cc}, FD {fd}, XL {xl}, {dropped} dropped by slow sessions"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qnx", default=os.environ.get("CANXL_QNX", DEFAULT_QNX_IP))
    ap.add_argument("--burst", type=int, default=1000)
    ap.add_argument("--no-capture", action="store_true", help="skip the pcap capture check")
    args = ap.parse_args()
    if not qnx.have_key():
        print(f"ssh key {qnx.SSH_KEY} missing (build the image first)")
        return 2
    if ssh(args, "true", timeout=10).returncode != 0:
        print("QNX not reachable over ssh - is the VM running? (host/canxl-tools lab up, or image/run.sh)")
        return 2

    with VCanBus(args.qnx) as bus:
        bus.keepalive(force=True)
        for t in (t_info, t_boundary, t_random, t_burst, t_filters, t_qnx_send, t_dlt, t_latency, t_stats):
            t(args, bus)
        if not args.no_capture:
            t_capture(args, bus)
        t_recovery(args, bus)  # last: restarts the driver, which resets its statistics

    failed = [n for n, ok, _ in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
