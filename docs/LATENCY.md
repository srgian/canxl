# Real-time latency: what QNX scheduling buys a CAN application

An application that consumes CAN frames (brake or steering control, powertrain, body functions)
needs each frame **on time**. What matters is the **worst case**, not the average, and the ECU it
runs on also runs other work: diagnostics, logging, updates. The question is whether that other work
can delay CAN frames on their way to the application.

On QNX the answer comes from the priority you give the application. QNX is a preemptive,
priority-driven microkernel: a thread at a higher priority runs as soon as it is ready, no matter
how much lower-priority work is pending. Message passing between an application and the driver
inherits the client's priority, so a real-time application never waits behind a lower-priority one
in the resource manager. The last two scenarios below test exactly that.

## What is measured

```
 host ──UDP──▶ vcan-udp RX thread ──▶ dev-canxl core ──pulse──▶ dispatch thread ──read() reply──▶ can-consumer
                 │ timestamp ts_ns (CLOCK_MONOTONIC)                                               │ now − ts_ns
```

**Latency = driver RX timestamp → `read()` returned in the consumer.** The timestamp is taken when
the `dev-canxl` driver thread receives the frame (`ts_ns`, stamped in `host_rx()` in
`qnx/dev-canxl/main.c`). The consumer subtracts it from `clock_gettime(CLOCK_MONOTONIC)` right after
`read()` returns (`qnx/can-consumer/main.c`, option `-L`). The interval covers the driver core, the
pulse to the resource manager's dispatch thread, the client queue, the message-passing reply to
`read()`, and the consumer thread getting the CPU. Both ends are on the QNX clock, so the Linux host,
the bridge and the virtual NIC do not add noise. Frames sent by local applications are not measured.

Each consumer keeps the last 16384 samples plus a log2 histogram (`cxl_lat_*` in `lib/canxl.c`). It
reports them in two ways:

* **DLT**, once per second, context `LAT`: one `lat name=… sched=… n=… p50=… p99=… max=… hist=…`
  line per consumer. The TUI dashboard draws these live; the e2e test checks them.
* **JSON on exit** (`-j`), used by the benchmark.

## How it was run

`host/latency_bench.py` (also the **Latency** tab of the TUI) runs three load scenarios. `dev-canxl`
runs at `SCHED_FIFO` 30 throughout. For each scenario the benchmark starts **two consumers on QNX at
the same time**, so they measure the very same frames:

* **rt**: `can-consumer -L -p 30f`, a real-time application (`SCHED_FIFO` 30).
* **app**: `can-consumer -L -p 10r`, an application at QNX's default priority (10, round robin).

Both get an 8192-frame RX queue (`-Q 8192`), so a slow consumer falls behind instead of losing
frames. Then the host sends 1000 frames/s for 4 s (CC 8 B, FD 64 B and XL 512 B, round robin), and the
consumers keep reading for 5 s more so a late consumer can catch up. The SLM-supervised consumers
are paused during the run.

* **idle:** nothing else running.
* **CPU load:** `cxl-load` starts one busy thread per CPU at priority 10r, standing in for ordinary
  application work on the same ECU.
* **CPU load + resource-manager flood:** the CPU load, plus `cxl-load -D /dev/canxl0`, which starts
  one more thread per CPU at 10r that sends `devctl` requests to `dev-canxl`, the resource manager
  the consumers read from, in a tight loop.

The consumers are started before the load: under load, logging in and starting a process at a normal
priority is itself slow.

Target: QNX SDP 8.0 x86_64 in QEMU with KVM, 2 vCPUs, 1 GiB, booted in the Docker lab
(`host/canxl-tools lab up`) on a Windows 11 / WSL2 laptop.

## Results

| # | Scenario | p50 | p99 | p99.9 | max | received |
|---|---|---:|---:|---:|---:|---:|
| 1 | idle, real-time consumer 30f | 17 µs | 82 µs | 155 µs | 204 µs | 4000/4000 |
| 2 | idle, consumer at app priority 10r | 42 µs | 138 µs | 221 µs | 282 µs | 4000/4000 |
| 3 | **CPU load, real-time consumer 30f** | 7 µs | **21 µs** | 52 µs | **86 µs** | 4000/4000 |
| 4 | **CPU load, consumer at app priority 10r** | 2.52 s | **4.29 s** | 4.29 s | **4.29 s** | 4000/4000 |
| 5 | **CPU load + resmgr flood by 10r clients, real-time consumer 30f** | 8 µs | **29 µs** | 85 µs | **96 µs** | 4000/4000 |
| 6 | CPU load + resmgr flood by 10r clients, consumer at app priority 10r | 2.69 s | 4.29 s | 4.29 s | 4.29 s | 4000/4000 |

Raw data with histograms: [`latency-results.json`](latency-results.json). Benchmark output:
[`results/latency.md`](results/latency.md).

What the table shows:

1. **Normal priority + load = seconds** (scenario 4). The app-priority consumer only runs when the
   round-robin scheduler gives it a time slice between the load threads at the same priority. Each
   wake-up from `poll()` and each `read()` round trip can wait for a slice, so it reads fewer frames
   per second than arrive: its queue grows, and the last frames are read 4.3 s after they arrived.
   It loses nothing (deep queue), but every frame is late. At a lighter 200 frames/s (the TUI's
   generator) it keeps up, and its p99 is about 12 ms: still longer than a typical 10 ms CAN cycle.
2. **Real-time priority under the same load: p99 21 µs, max 86 µs** (scenario 3), on the same frames
   at the same time. The load threads keep running; QNX simply preempts them whenever a frame is
   ready for the real-time consumer.
3. **Priority inheritance** (scenario 5). Both consumers read through `dev-canxl`, and here that
   resource manager is also kept busy by low-priority clients that are themselves competing with the
   CPU load. Without priority inheritance its dispatch thread would sit at priority 10 behind the busy
   threads, and the real-time consumer would wait for it. QNX instead runs the server at the priority
   of the client it is serving, and boosts it for the driver's RX pulse (30). The real-time consumer
   stays at p99 29 µs, max 96 µs.
4. Under load the real-time consumer is even faster than when idle. When nothing else is running, the
   vCPUs go idle (HLT) and waking a virtual CPU costs tens to hundreds of microseconds in a VM. With
   the CPUs busy, the consumer thread starts at once.
5. No frame was lost in any scenario.

The absolute numbers come from a VM on a laptop (virtual NIC, UDP instead of a CAN controller
interrupt). On real hardware the driver gets the frame from an IRQ thread (see `drv_template.c`) and
the timestamp from the controller, so the measured path starts earlier. The scheduling behaviour
that the table demonstrates is the same.

## Live

The two SLM-supervised consumers (`canxl-rt` at 30f, `canxl-app` at 10r) measure all the time and
report to DLT every second. On the TUI dashboard, switch **CPU load on QNX** on and watch the
app-priority consumer's p99 climb into milliseconds while the real-time consumer's stays in
microseconds.

## Reproduce

```bash
host/canxl-tools bench --md docs/results/latency.md --json docs/latency-results.json   # ~45 s
host/canxl-tools bench --only 2 3                   # just the CPU load and priority-inheritance runs
host/canxl-tools ssh can-consumer -q -L -p 30f -T 10 -j   # one measurement by hand (send frames meanwhile)
```

In the TUI, press `5` and **Run real-time benchmark**.
