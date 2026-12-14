# canxl: a real-time CAN CC / FD / XL stack for QNX 8.0

[![ci](https://github.com/srgian/canxl/actions/workflows/ci.yml/badge.svg)](https://github.com/srgian/canxl/actions/workflows/ci.yml)
[![license: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
· [Demo video (2:56)](https://www.youtube.com/watch?v=XDglmttvVko) · [Devpost text](docs/DEVPOST.md)

A **CAN XL stack** for **QNX SDP 8.0** (x86_64, QEMU/KVM), with local consumers that measure how
fast every frame reaches an application:

* **`dev-canxl`**: a QNX resource manager (`/dev/canxl0`) for **classic CAN, CAN FD and CAN XL**
  (2048-byte frames, SDT, VCID, AF), with a pluggable controller and transceiver driver interface
  ready for real hardware. As far as we know, it is the first CAN XL stack for QNX.
* **`can-consumer`**: a CAN application (filters, `poll()`, logging) that is also the **latency
  probe**. For every frame it measures the time from the driver's RX timestamp to `read()`
  returning in the application, on the QNX clock. Two instances run under SLM and read the same
  frames: one at real-time priority `SCHED_FIFO` 30, one at the default application priority 10.
* **Real time, measured**: under full CPU load the real-time consumer gets every frame with
  p99 **21 µs** (max 86 µs). The application-priority consumer still receives every frame, but up
  to **4.3 s late**. When low-priority clients also flood the driver, the real-time consumer stays
  at p99 29 µs, thanks to priority inheritance ([docs/LATENCY.md](docs/LATENCY.md)).
* **Supervised by SLM**: QNX's System Launch and Monitor starts the stack and restarts a crashed
  process. After `kill -9`, frames reach the consumer again within **24 ms**; when the driver is
  killed, the consumers keep running, reattach to the restarted driver, and frames flow again
  within **0.1 s**.
* **Observability**: **DLT** logs, latency reports and a frame trace streamed from QNX to
  **dlt-viewer**, plus a **pcap** of the VM's Ethernet decoded by a **Wireshark Lua dissector**
  (tshark/termshark).
* **Host tools**: one **TUI** with five tabs:
  * dashboard: the two consumers' latency side by side, live, with a switch for CPU load on QNX;
  * frame composer and traffic generator;
  * Wireshark-style packet view;
  * DLT view;
  * latency benchmark.

  Plus CLIs, an end-to-end test, and a **Docker** image that holds every host tool (and on
  Windows/WSL also runs the QNX VM).

![TUI dashboard](docs/img/tui-dashboard.png)

```
 host / container                                     QNX 8.0 (QEMU, virtio-net, 192.168.122.50)
 ────────────────                                     ───────────────────────────────────────────
 TUI · canxl_client ──UDP 29536 virtual CAN bus──▶ dev-canxl /dev/canxl0  [30f]  resource manager
                     ◀──────── (CXL2 frames) ─────     │ driver: vcan-udp │ iocan │ <your CAN XL HW>
                                                       │ xcvr:   sic-xl (STB/EN/MODE)
                                                       ├──▶ can-consumer rt  [30f]  latency probe ─┐
                                                       ├──▶ can-consumer app [10r]  latency probe ─┤
                                                       └──◀ can-send, your applications            │
 dlt-viewer · TUI ◀────────── DLT TCP 3490 ─────── dlt-lite [12r] ◀── logs, latency reports, ◀────┘
                                                                     frame trace (UDP 3491)
 termshark · TUI ◀── image/vm/output/canxl.pcap ── QEMU filter-dump (every Ethernet frame of the VM)
```

## Why a CAN XL stack for QNX?

CAN XL (CiA 610-1, ISO 11898-1:2024) is the third CAN generation: frames up to **2048 bytes** at
10+ Mbit/s, virtual CAN networks, and SDU types that let a frame carry Ethernet frames or bundled
PDUs. QNX runs in more than 275 million vehicles, but its CAN drivers stop at CAN FD.

The applications that read CAN in a vehicle (brakes, steering, powertrain, body) need every frame
**on time**, while the same ECU runs diagnostics, logging and updates. So the number that matters
is the **worst-case delay from the bus to the application**, under load, and how fast the stack
recovers from a crash. Those are what QNX is built for, and what this project measures with its
local consumers. Full explanation: [docs/WHY.md](docs/WHY.md).

## Quick start

Full instructions, including Windows + WSL2 + Docker Desktop, are in **[docs/SETUP.md](docs/SETUP.md)**.

```bash
source ~/qnx800/qnxsdp-env.sh   # QNX SDP 8.0 (QNX Everywhere), toolchain qcc -Vgcc_ntox86_64
make image                      # cross-compile + mkqnximage (headless x86_64 QEMU image)

# Windows/WSL2 + Docker Desktop (no sudo needed): QNX VM + all tools in one container
docker/build.sh && host/canxl-tools lab up
# ... or Linux with libvirt's virbr0: VM on the host
make run

host/canxl-tools tui            # the TUI
host/canxl-tools e2e            # 11 end-to-end checks
host/canxl-tools bench          # real-time latency benchmark
host/canxl-tools dlt-viewer     # COVESA dlt-viewer, connected to QNX
host/canxl-tools capture        # termshark on the live capture (or: capture tshark)
host/canxl-tools ssh can-consumer -t xl -x 16   # watch CAN XL frames on QNX
```

`host/canxl-tools` runs each tool natively when it is installed, and otherwise in the `canxl-host`
Docker image (inside the lab container when that is running).

## The TUI

| Key | Tab | What |
|---|---|---|
| `1` | Dashboard | frame counters and rates; latency of the real-time (30f) and app-priority (10r) consumers on QNX side by side (p50/p99/max, histograms, 60 s sparklines), from their DLT reports; **CPU load** switch that starts `cxl-load` on QNX; live feed of the frames the real-time consumer received, with their latency |
| `2` | Send | the generator starts **on** (200 frames/s; `tui --stopped` for a quiet bus); compose CC / FD / XL frames (id, data or pattern length, EFF/BRS/SEC, SDT/VCID/AF); random burst; generator at N frames/s; every frame QNX puts on the virtual bus |
| `3` | Packets | Wireshark-style list / detail tree / hex dump of the VM's network: CXL2 virtual bus frames (with IPv4 reassembly of large XL frames), DLT, ssh, ARP. Filters such as `vbus`, `dlt`, `xl`, `vcid=2`, `!ssh`. Starts at the newest packets and shows up to 150 rows/s (`p` pauses to inspect); `w` opens termshark for the whole capture |
| `4` | DLT | live DLT stream from QNX (apps `CXLD`, `CRT`, `CAPP`, `DLTL`; contexts `DRV MAIN LAT FRM`), level and text filters. `v` opens dlt-viewer |
| `5` | Latency | one-click benchmark: both consumers idle, under CPU load, and under CPU load plus a resource-manager flood; table and log-scale chart |

| Packets | Latency |
|---|---|
| ![packets](docs/img/tui-packets.png) | ![latency](docs/img/tui-latency.png) |

## Real-time results

1000 frames/s of CC/FD/XL for 4 s per scenario. `dev-canxl` runs at 30f. Both consumers read the same
frames at the same time. CPU load = one busy thread per CPU at the default application priority 10;
resmgr flood = one more thread per CPU at 10 sending `devctl` requests to `dev-canxl` in a loop.
Latency is measured on QNX, from the driver RX timestamp to `read()` returning in the consumer:

| Scenario | p50 | p99 | p99.9 | max | received |
|---|---:|---:|---:|---:|---:|
| idle, real-time consumer 30f | 17 µs | 82 µs | 155 µs | 204 µs | 4000/4000 |
| idle, consumer at app priority 10r | 42 µs | 138 µs | 221 µs | 282 µs | 4000/4000 |
| CPU load, real-time consumer 30f | 7 µs | **21 µs** | 52 µs | **86 µs** | 4000/4000 |
| CPU load, consumer at app priority 10r | 2.52 s | **4.29 s** | 4.29 s | **4.29 s** | 4000/4000 |
| CPU load + resmgr flood by 10r clients, real-time consumer 30f | 8 µs | **29 µs** | 85 µs | **96 µs** | 4000/4000 |
| CPU load + resmgr flood by 10r clients, consumer at app priority 10r | 2.69 s | 4.29 s | 4.29 s | 4.29 s | 4000/4000 |

Under load the app-priority consumer only runs when the round-robin scheduler gives it a time
slice between the load threads, so it reads fewer frames per second than arrive and its queue
grows. At the TUI's 200 frames/s it keeps up, but its p99 rises to about 12 ms. Method, analysis
(including why the last rows demonstrate priority inheritance): **[docs/LATENCY.md](docs/LATENCY.md)**.

## Supervision and fault recovery (SLM)

The image boots under QNX **System Launch and Monitor** (`mkqnximage --slm=yes`). The CAN stack is
four SLM components ([`image/snippets/slm.custom`](image/snippets/slm.custom)), launched through
[`canxl-run.sh`](image/files/canxl-run.sh), which reads the settings at every launch:

```
canxl-dlt (dlt-lite) ──▶ canxl-dev (dev-canxl, waits for /dev/canxl0) ──▶ canxl-rt  (can-consumer -N rt  -p 30f, stateless dependency)
                                                                    └──▶ canxl-app (can-consumer -N app -p 10r, stateless dependency)
```

* A component that dies is restarted by SLM (`<SLM:repair>restart</SLM:repair>`).
* The consumers depend on the driver *statelessly*: when `dev-canxl` restarts, they keep running,
  notice the lost driver within 100 ms (a `devctl` probe, because a dead resource manager does not
  wake `poll()`), and reattach to the new `/dev/canxl0` with their filters and queue size.
* `slmctl "active -v"` lists the components; `canxl-start.sh restart|stop|status` wraps `slmctl`.

Measured by `host/canxl-tools e2e` (`kill -9`, frames sent every 10 ms until the real-time consumer
traces one again in DLT):

| Killed | Recovered by | Frames reach the consumer again after |
|---|---|---:|
| `can-consumer` (rt) | SLM restart | **24 ms** |
| `dev-canxl` | SLM restart; both consumers keep running and reattach | **88 ms** |

Limit: SLM allows 2 automatic restarts per component per minute (`slm -R` default in mkqnximage).

## Writing a CAN application

Applications use plain POSIX calls on `/dev/canxl0`; one `read()` returns one frame, one `write()`
sends one. Condensed from `qnx/can-consumer/main.c`:

```c
int fd = cxl_open("/dev/canxl0", O_RDWR | O_NONBLOCK);
struct cxl_filter f = {.id = 0x100, .mask = 0x7F0, .types = 1u << CXL_TYPE_XL};
cxl_set_filters(fd, &f, 1);                  /* devctl: per-session acceptance filter */
cxl_set_sched("30f");                        /* SCHED_FIFO 30 for this thread */
struct pollfd p = {.fd = fd, .events = POLLIN};
static struct cxl_frame fr;
while (poll(&p, 1, -1) > 0) {
    while (cxl_read(fd, &fr) > 0) {
        uint64_t latency_ns = cxl_now_ns() - fr.ts_ns;   /* driver RX -> here */
        /* ... */
    }
}
```

## Components

| Path | What |
|---|---|
| `include/canxl/canxl.h`, `lib/canxl.c` | Unified frame struct (CC/FD/XL), validation, big-endian wire format, devctl API, client library, scheduling and latency statistics helpers |
| `include/canxl/dlt.h`, `lib/dlt.c` | Minimal DLT producer (verbose mode, storage header) |
| `qnx/dev-canxl/` | Resource manager `/dev/canxlN`: per-open client queues, acceptance filters (id/mask, type, VCID), local delivery between applications, select/poll, stats, `-p` scheduling, DLT logging |
| `qnx/dev-canxl/cxl_driver.h` | **Driver interface** for controller and transceiver drivers |
| `qnx/dev-canxl/drv_vcan_udp.c` | Virtual CC/FD/XL bus over UDP. QNX is the hub, so all peers see all frames |
| `qnx/dev-canxl/drv_iocan.c` | Bridge to existing QNX `dev-can-*` drivers (CC/FD, raw mode) |
| `qnx/dev-canxl/drv_template.c` | Skeleton for a memory-mapped CAN XL controller (IRQ thread, TX FIFO, bit timing) |
| `qnx/dev-canxl/xcvr_sic_xl.c` | SIC / SIC XL transceiver (STB, EN, MODE/FAST-mode pins); simulated in QEMU |
| `qnx/can-consumer/` | Consumer application and **latency probe**: filters, `poll()`, per-frame latency (driver RX → `read()`), DLT reports and frame trace, JSON summary, driver loss detection and reattach |
| `qnx/can-send/` | Sender application |
| `qnx/dlt-lite/` | DLT collector: local UDP ingest → TCP 3490 for dlt-viewer, replay ring, `.dlt` file |
| `qnx/cxl-load/` | Load generator for the real-time experiments: busy threads, or a devctl flood of the resource manager (`-D`) |
| `image/` | `build.sh` (mkqnximage), `run.sh`, snippets (files, SLM components, boot hook, QEMU pcap capture), `canxl-run.sh`, `canxl-start.sh` |
| `host/canxl-tools` | Entry point for every host tool (native or Docker, lab mode) |
| `host/canxl_tui.py` | The TUI (Textual) |
| `host/canxl_tools/` | Python library: frames, virtual bus, DLT client and latency-report parser, pcap decoder, ssh helpers |
| `host/canxl_client.py` | Virtual-bus CLI: send, generate, listen, SocketCAN bridge |
| `host/e2e_test.py`, `host/latency_bench.py` | End-to-end test (11 checks), real-time benchmark (3 load scenarios × 2 consumers) |
| `tests/` | C unit tests, Python unit tests, `fuzz/` (libFuzzer harnesses + seed corpus generator) |
| `tools/static-analysis.sh`, `.github/workflows/ci.yml` | Static analysis + sanitizers; CI |
| `tools/wireshark/canxl.lua` | Wireshark/tshark/termshark dissector for the CXL2 virtual bus |
| `tools/dlt/canxl.dlp.in` | dlt-viewer project (ECU `QCXL`, apps and contexts) |
| `docker/` | Host-tools image (Textual, tshark/termshark, dlt-viewer, QEMU), lab mode, video tooling |
| `video/` | Automated demo video pipeline (recording, narration, editing) |
| `docs/` | [WHY](docs/WHY.md), [SETUP](docs/SETUP.md), [LATENCY](docs/LATENCY.md), [PORTING_HW_DRIVER](docs/PORTING_HW_DRIVER.md), [FORMATS](docs/FORMATS.md), [DEVPOST](docs/DEVPOST.md), [VIDEO_SCRIPT](docs/VIDEO_SCRIPT.md) |

## How it uses QNX 8.0

| QNX feature | Where |
|---|---|
| Resource manager: `resmgr_attach`, `iofunc_*`, `dispatch_*`, read/write/devctl/notify/unblock handlers | `qnx/dev-canxl/main.c` |
| Custom `devctl` (`__DIOT`/`__DIOF`): filters, stats, info, bit timing, mode, RX queue | `include/canxl/canxl.h`, `lib/canxl.c` |
| Pulses from the driver RX thread to the dispatch thread (`pulse_attach`, `MsgSendPulse`) | `qnx/dev-canxl/main.c` (`host_rx`, `rx_pulse`) |
| IRQ thread pattern for hardware (`InterruptAttachEvent`, `InterruptWait`) | `qnx/dev-canxl/drv_template.c` |
| Real-time scheduling (`SCHED_FIFO`), priority inheritance through message passing (measured) | `lib/canxl.c` (`cxl_set_sched`), `qnx/can-consumer/` (`-p`, `-L`), `qnx/cxl-load/` (`-D` flood), `docs/LATENCY.md` |
| System Launch and Monitor: components, stateless dependencies, waitfor, repair; `slmctl` | `image/snippets/slm.custom`, `image/files/canxl-run.sh`, `image/files/canxl-start.sh` |
| Fault isolation: driver and applications in separate processes, reattach after a driver restart | `qnx/can-consumer/main.c` (probe + reattach) |
| io-sock networking (virtual bus, DLT over TCP) | `qnx/dev-canxl/drv_vcan_udp.c`, `qnx/dlt-lite/` |
| io-can bridge for `dev-can-*` | `qnx/dev-canxl/drv_iocan.c` |
| `mkqnximage` image (`--slm=yes`) with custom snippets; `waitfor`, `slay`, `pidin`, `sysctl` | `image/`, `image/files/` |

Target: QNX SDP 8.0, `x86_64`, `mkqnximage --type=qemu`, QEMU with KVM. Toolchain: `qcc -Vgcc_ntox86_64`.

## Virtual CAN bus and frame format

In QEMU the CAN bus is simulated over UDP port 29536: each datagram is the magic `CXL2` followed by
one frame in the canxl wire format v2 (big endian, 24-byte header + data):
`u8 type (0 CC, 1 FD, 2 XL) | u8 flags | u8 sdt | u8 vcid | u32 id | u32 af | u64 ts_ns | u32 len | data[len]`.
Flags: `0x01` EFF, `0x02` RTR, `0x04` BRS, `0x08` ESI, `0x10` XL-SEC, `0x20` XL-RRS. QNX is the hub:
every peer sees every frame. Details and the SocketCAN mapping: [docs/FORMATS.md](docs/FORMATS.md).

## DLT

Every process logs to DLT through `lib/dlt.c`, which sends complete DLT v1 messages to `dlt-lite`
on `127.0.0.1:3491`. `dlt-lite` serves them on **TCP 3490** (the dlt-daemon port), replays recent
history to a client that connects later (the frame trace in its own ring), and writes
`/data/var/log/canxl.dlt`.

| APID | Contexts |
|---|---|
| `CXLD` dev-canxl | `INIT`, `DRV` (driver, transceiver, bus state) |
| `CRT` can-consumer rt (30f) | `INIT`, `MAIN` (lifecycle, driver loss, reattach), `LAT` (latency report every second), `FRM` (frame trace with each frame's latency) |
| `CAPP` can-consumer app (10r) | `INIT`, `MAIN`, `LAT` |
| `DLTL` dlt-lite | `MAIN` |

A latency report is one line per consumer per second, e.g.
`lat name=rt sched=30f n=1000 p50=7.1 p99=21.4 p999=52.0 max=86.0 avg=8.3 cc=333 fd=333 xl=334 drop=0 dev_drop=0 clients=3 attached=1 hist=…`
(microseconds). The TUI dashboard and the e2e test read them. The frame trace is rate limited
(`CANXL_TRACE`, default 200 frames/s). `dlt-lite` runs at priority 12: below the real-time CAN
path (30), so tracing never delays it, and above ordinary application load (10), so the reports
still arrive when the CPU is saturated. View it with `host/canxl-tools dlt-viewer` (project
`tools/dlt/canxl.dlp.in`, auto-connect), `host/canxl-tools dlt-receive`, or the TUI's DLT tab.

## Hardware readiness

On real hardware, put the overrides in `/data/var/etc/settings/canxl`:

```sh
CANXL_DRIVER="iocan:dev=/dev/can1,sff_shift=18,fd=1"     # an existing QNX dev-can-* driver, or your CAN XL driver
CANXL_XCVR="sic-xl:stb=/dev/gpio/12/value,en=/dev/gpio/13/value,mode=/dev/gpio/14/value"
CANXL_DEV_OPTS="-b 500000 -f 2000000 -X 10000000"
CANXL_PRIO=30f                                            # real-time priority of dev-canxl + the rt consumer
```

Bit timing (nominal, FD data, XL data and XL PWM), controller modes (listen-only, loopback, TMS),
bus state and statistics already go through the devctl API. See `docs/PORTING_HW_DRIVER.md`.

### Road to hardware: Raspberry Pi 5

Everything above the driver interface (resource manager, consumers, latency measurement, DLT,
SLM, host tools) runs unchanged on real hardware. The planned path:

| Step | Hardware | What is needed | Status |
|---|---|---|---|
| 0 | QNX 8.0 in QEMU/KVM, virtual CAN XL bus | nothing | **done**, verified by `e2e` and `bench` |
| 1 | Raspberry Pi 5 + SPI CAN FD board (e.g. MCP2518FD) | a driver from `drv_template.c` (SPI + GPIO IRQ), or an existing `dev-can-*` driver via `drv_iocan.c` | next; CAN CC/FD only |
| 2 | Raspberry Pi 5 + CAN XL controller (e.g. Bosch X_CAN on an FPGA) + SIC XL transceiver (e.g. NXP TJA1465) | a driver for the controller; the transceiver uses the existing `sic-xl` layer | when CAN XL controllers are available |

On hardware the same consumers measure the latency from the controller's RX interrupt to the
application. The same setup also makes a **CAN XL bus tap**: the controller in listen-only mode
(`CXL_MODE_LISTEN_ONLY`), with every frame traced to DLT and visible in dlt-viewer or the TUI. That
is a test and validation tool for CAN XL networks, needed before CAN XL vehicles reach production.

## Tests and quality evidence

All outputs are committed in **[docs/results/](docs/results/)**, so they can be checked without a QNX licence.

* `host/canxl-tools e2e`: 11 end-to-end checks against the running QNX target
  ([output](docs/results/e2e.txt)):
  * device info through devctl;
  * CC/FD/XL boundary frames received **bit-exact** by a QNX consumer (XL up to 2048 B);
  * 200 random frames in order, bit-exact;
  * a 1000-frame burst with no loss (about 9500 frames/s);
  * acceptance filters (type + VCID, id/mask);
  * QNX `can-send` to the host, and local delivery to QNX consumers;
  * DLT history, latency reports and live frame trace;
  * priorities and latency reports of the two consumers;
  * driver statistics;
  * pcap capture decoding (virtual bus with IPv4 reassembly, DLT);
  * **SLM fault recovery** after `kill -9` of a consumer and of the driver.
* `make hosttest`: 48 unit checks of the portable C code. `python3 -m unittest discover -s tests`:
  host library (wire format, SocketCAN mapping, DLT and latency reports, pcap reassembly).
* **Fuzzing** (`tests/fuzz/run.sh`, libFuzzer + ASan + UBSan): the frame decoder and the virtual
  bus receive path (datagram → validation → DLT trace), the code that handles untrusted network
  input ([results](docs/results/fuzz.txt)).
* **Static analysis** (`tools/static-analysis.sh`): cppcheck, `gcc -fanalyzer` and the unit tests under
  AddressSanitizer + UBSan, all without findings ([output](docs/results/static-analysis.txt)).
* **Standard tools read our output**: [`sample.pcap`](docs/results/sample.pcap) decoded by tshark
  ([text](docs/results/tshark.txt)); [`sample.dlt`](docs/results/sample.dlt) read by COVESA
  `dlt-convert` ([text](docs/results/dlt-convert.txt)). Open them in Wireshark or dlt-viewer.
* **CI** ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)): unit tests, sanitizers, static
  analysis, 60 s of fuzzing per target, Python tests, shell checks and the Docker image build on
  every push. The QNX build itself needs the licensed SDP and runs locally.

## Known limits

* The virtual bus is UDP with no flow control. A burst far above real CAN XL capacity can overflow
  socket buffers; that loss is counted by QNX (`netstat -s`).
* In QEMU the RX timestamp is taken when the driver thread receives the UDP datagram. On hardware it
  comes from the controller (or the IRQ thread), so the measured path starts earlier.
* A consumer computes its percentiles over the last 16384 frames and sorts its 1-second window once
  per report (about 1000 values at 1000 frames/s), inside its own loop.
* `canxl_client.py bridge <iface>` (SocketCAN ↔ virtual bus, including CAN XL on Linux ≥ 6.2) has
  not been tested here: the WSL kernel has no `vcan` module.
* `drv_template.c` refuses to start until its register accesses are implemented
  (`HW_TEMPLATE_IMPLEMENTED`). `drv_iocan.c` is untested without a `dev-can-*` driver.
* No CANsec (CiA 613-2) yet: the SDT values and the `SEC` flag are carried through unchanged.

## Roadmap

**1. Real hardware** (details in [Road to hardware](#road-to-hardware-raspberry-pi-5))
* Raspberry Pi 5 with an SPI CAN FD board: a driver from `drv_template.c`, or an existing
  `dev-can-*` driver through `drv_iocan.c`. The latency benchmark is repeated there with the
  controller's hardware RX timestamps.
* CAN XL when controllers are available (e.g. Bosch X_CAN on an FPGA) with a SIC XL transceiver
  driven by the existing `sic-xl` layer.
* Test the SocketCAN bridge (`canxl_client.py bridge`) with a CAN XL-capable adapter on a Linux host,
  so the host tools can send onto a real bus.

**2. A faster and richer application interface**
* Read several frames per call (one message pass for a batch), and a shared-memory RX ring for
  very high frame rates.
* Signal decoding from a DBC/ARXML database in the client library, so applications get typed
  signals instead of raw frames.
* CANsec for CAN XL frames, and AUTOSAR E2E checks in the client library.

**3. Products on the same stack**
* A CAN XL **bus tap** for test and validation: listen-only controller, every frame traced to DLT
  and pcap, viewed in Wireshark, dlt-viewer or the TUI.
* Latency monitoring in the field: the consumers' DLT reports as a health signal for supervision.

**4. Closing the known limits**
* Percentile computation outside the consumer's frame loop.
* TUI: show the generator state, and warn when another sender is on the bus.

## License

MIT, see [LICENSE](LICENSE). QNX SDP is licensed separately by BlackBerry QNX; this repository
contains no QNX binaries.
