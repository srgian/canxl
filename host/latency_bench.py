#!/usr/bin/env python3
"""Real-time latency benchmark: CAN frame delivery to local consumers on QNX.

The QNX driver dev-canxl runs at a real-time priority (30f). For each load
scenario, two local consumers are started on QNX at the same time and read the
same frames from /dev/canxl0:

  rt   can-consumer at SCHED_FIFO 30   (a real-time application)
  app  can-consumer at 10r             (the default application priority)

The host sends frames on the virtual CAN bus at a fixed rate:

  host --vcan-udp--> dev-canxl [30f] --resource manager--> can-consumer rt [30f]
                                                     \\---> can-consumer app [10r]

Each consumer measures, for every frame, the time from the driver's RX
timestamp to the moment read() returned in the consumer (both on the QNX
monotonic clock, so the host and the virtual network do not add noise), and
prints a JSON summary when it exits.

Load scenarios (cxl-load on QNX, at the default application priority 10r):
  none       idle system
  cpu        one busy thread per CPU
  cpu+flood  the same, plus one thread per CPU flooding dev-canxl with devctl
             requests (priority inheritance: the driver serves those at 10, but
             the real-time consumer's reads at 30)

The SLM-supervised consumers (canxl-rt, canxl-app) are paused during the run.

Usage: latency_bench.py [--qnx IP] [--rate 1000] [--seconds 4] [--json out.json] [--md out.md]
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from canxl_tools import DEFAULT_QNX_IP, Frame, VCanBus  # noqa: E402
from canxl_tools import qnx  # noqa: E402

LOADS = [
    ("idle", None),
    ("CPU load", "cpu"),
    ("CPU load + resmgr flood by 10r clients", "cpu+flood"),
]
CONSUMERS = [("rt", "30f"), ("app", "10r")]
LOAD_CMD = {
    "cpu": "cxl-load -p 10r -d {d}",
    "cpu+flood": "cxl-load -p 10r -d {d} & cxl-load -p 10r -D /dev/canxl0 -d {d}",
}
DRAIN = 5  # seconds the consumers keep reading after the last frame (a late consumer catches up)


def make_frame(seq: int, nonce: bytes = bytes(4)) -> Frame:
    """Benchmark frame: 4-byte sequence number and a per-run nonce, CC 8 B / FD 64 B / XL 512 B."""
    tag = struct.pack(">I", seq) + nonce
    kind = seq % 3
    if kind == 0:
        return Frame.cc(0x100 + (seq % 0x80), tag)
    if kind == 1:
        return Frame.fd(0x200 + (seq % 0x80), tag + bytes(56))
    return Frame.xl(0x300 + (seq % 0x80), tag + bytes(504), vcid=2)


def scenario_name(load_label: str, name: str) -> str:
    who = "real-time consumer 30f" if name == "rt" else "consumer at app priority 10r"
    return f"{load_label}, {who}"


def run_load(a, label: str, load: str | None) -> list[dict]:
    print(f"\n== {label}", flush=True)
    measure = int(a.seconds) + DRAIN + 2
    # consumers first: under load, logging in and starting a process at a normal priority is slow
    cmd = " & ".join(f"can-consumer -q -L -E -N {n} -p {s} -Q 8192 -T {measure} -j 2>/dev/null"
                     for n, s in CONSUMERS) + " & wait"
    probe = qnx.ssh_bg(a.qnx, cmd, capture=True)
    time.sleep(1.0)  # consumers attached
    loader = None
    if load:
        loader = qnx.ssh_bg(a.qnx, LOAD_CMD[load].format(d=measure + 3))
        time.sleep(1.0)

    nonce = os.urandom(4)
    foreign = 0
    n = int(a.rate * a.seconds)
    with VCanBus(a.qnx) as bus:
        bus.keepalive(force=True)
        interval = 1.0 / a.rate
        t_next = time.perf_counter()
        for seq in range(n):
            bus.send(make_frame(seq, nonce))
            t_next += interval
            while True:  # other senders on the bus would be measured too: count them
                remaining = t_next - time.perf_counter()
                if remaining <= 0:
                    break
                if bus.recv(timeout=min(remaining, 0.002)) is not None:
                    foreign += 1
    out, _ = probe.communicate(timeout=measure + 20)
    if loader:
        qnx.ssh(a.qnx, "slay -f -Q cxl-load")
        loader.wait(timeout=10)

    by_name = {}
    for line in out.splitlines():
        line = line.strip()
        if line.startswith("{"):
            r = json.loads(line)
            by_name[r["name"]] = r
    results = []
    for name, _sched in CONSUMERS:
        r = by_name.get(name)
        if not r:
            raise SystemExit(f"consumer {name} returned no result")
        res = {
            "scenario": scenario_name(label, name), "consumer": name, "sched": r["sched"],
            "load": load or "none", "frames": n, "received": r["count"], "foreign": foreign,
            "lat_us": {k: r[f"{k}_us"] for k in ("min", "avg", "p50", "p90", "p99", "p999", "max")},
            "hist": r["hist"],
        }
        lt = res["lat_us"]
        print(f"   {name:3s} {r['sched']:>4s}: p50 {lt['p50']:10.1f} us  p99 {lt['p99']:10.1f} us  "
              f"p99.9 {lt['p999']:10.1f} us  max {lt['max']:10.1f} us  ({r['count']}/{n} frames)", flush=True)
        results.append(res)
    if foreign:
        print(f"   WARNING: {foreign} frames from other senders were on the bus during the run "
              "(stop the TUI generator); the statistics include them", flush=True)
    return results


def fmt_us(v: float) -> str:
    if v >= 100000:
        return f"{v / 1e6:.2f} s"
    if v >= 10000:
        return f"{v / 1e3:.1f} ms"
    return f"{v:.0f} µs"


def markdown(results: list[dict], a) -> str:
    lines = [
        f"Frames: {a.rate:.0f}/s for {a.seconds:.0f} s per scenario (CC 8 B / FD 64 B / XL 512 B round robin), "
        "QNX 8.0 x86_64 in QEMU/KVM with 2 vCPUs, dev-canxl at 30f. Both consumers read the same frames at "
        "the same time. Latency = driver RX timestamp -> read() returned in the consumer, measured on QNX. "
        "Load `cpu`: `cxl-load` = one busy thread per CPU at priority 10r. Load `cpu+flood`: the same plus one "
        "thread per CPU at 10r sending devctl requests to dev-canxl in a loop.",
        "",
        "| Scenario | p50 | p99 | p99.9 | max | frames received |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for r in results:
        lt = r["lat_us"]
        lines.append(f"| {r['scenario']} | {fmt_us(lt['p50'])} | {fmt_us(lt['p99'])} | {fmt_us(lt['p999'])} | "
                     f"{fmt_us(lt['max'])} | {r['received']}/{r['frames']} |")
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qnx", default=DEFAULT_QNX_IP)
    ap.add_argument("--rate", type=float, default=1000.0, help="frames per second")
    ap.add_argument("--seconds", type=float, default=4.0, help="sending time per scenario")
    ap.add_argument("--only", type=int, nargs="*", help="run only these load scenarios (1-based)")
    ap.add_argument("--json", help="write results as JSON")
    ap.add_argument("--md", help="write a markdown table")
    a = ap.parse_args()
    if not qnx.have_key():
        print(f"ssh key {qnx.SSH_KEY} missing (build the image first)", file=sys.stderr)
        return 1
    loads = [s for i, s in enumerate(LOADS, 1) if not a.only or i in a.only]
    qnx.consumers(a.qnx, start=False)
    try:
        results = [r for s in loads for r in run_load(a, *s)]
    finally:
        qnx.consumers(a.qnx, start=True)
    md = markdown(results, a)
    print("\n" + md)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"rate": a.rate, "seconds": a.seconds, "results": results}, f, indent=2)
    if a.md:
        with open(a.md, "w") as f:
            f.write(md)
    return 0


if __name__ == "__main__":
    sys.exit(main())
