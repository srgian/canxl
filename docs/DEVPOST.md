# Devpost submission text

**Category:** Automotive & Mobility
**Bonus:** Best use of QNX-specific Technologies (resource manager, pulses, priority inheritance,
`SCHED_FIFO`, System Launch and Monitor, `mkqnximage`)

---

**Repository:** https://github.com/srgian/canxl  
**Demo video:** https://www.youtube.com/watch?v=XDglmttvVko

## Project name

**canxl: a real-time CAN XL stack for QNX 8.0**

## Tagline

The first CAN XL stack for QNX: classic CAN, CAN FD and 2048-byte CAN XL frames through a QNX
resource manager, with local consumers that prove every frame reaches a real-time application in
microseconds, even under full CPU load.

## Inspiration

CAN XL (CiA 610-1) is the next CAN generation: 2048-byte frames, 10+ Mbit/s, virtual networks and
Ethernet tunnelling. Controllers are arriving now, and software has to be ready before the vehicles
are. QNX runs in more than 275 million vehicles, but its CAN drivers stop at CAN FD.

The applications that read CAN in a vehicle (brakes, steering, powertrain, body) need every frame on
time, while the same ECU runs diagnostics, logging and updates. So the number that matters is the
worst-case delay from the bus to the application, under load, and how fast the stack recovers from a
crash. Those are what QNX is built for, and we set out to measure them in the application rather than
just claim them. (Background: `docs/WHY.md`.)

## What it does

* **`dev-canxl`**: a QNX **resource manager** (`/dev/canxl0`) for classic CAN, CAN FD and CAN XL
  (11-bit priority id, SDT, VCID, acceptance field, SEC, 1–2048 bytes). Applications use plain
  `open/read/write/devctl/poll`. It has per-session queues and filters (id/mask, frame type, XL VCID),
  local delivery between applications, bit timing for all three phases, bus state and statistics.
  Controller and transceiver drivers plug in behind `cxl_driver.h`: a virtual CAN XL bus for QEMU, a
  bridge to existing QNX `dev-can-*` drivers, a memory-mapped CAN XL controller template and a SIC-XL
  transceiver driver.
* **`can-consumer`**: a CAN application that is also the **latency probe**. For every frame it
  measures the time from the driver's RX timestamp to `read()` returning in the application, on the
  QNX clock, and reports p50/p99/max and a histogram to DLT every second. Two instances run under
  SLM and read the same frames: one at real-time priority (`SCHED_FIFO` 30), one at the default
  application priority (10). They survive a driver crash by reattaching to the restarted driver.
* **Supervised by SLM.** QNX's System Launch and Monitor starts the stack in dependency order and
  restarts any process that dies.
* **Observability.** QNX streams **DLT** logs, the latency reports and a frame trace (`dlt-lite`,
  TCP 3490), viewable live in **COVESA dlt-viewer**. QEMU captures the VM's Ethernet traffic to a pcap
  file, decoded by a **Wireshark Lua dissector** (tshark/termshark) and by the TUI.
* **Developer experience.** A single **TUI** (`host/canxl-tools tui`) has five tabs:
  * a live dashboard with the two consumers' latency side by side and a switch that puts CPU load on
    QNX;
  * a frame composer and traffic generator;
  * a Wireshark-style packet view (packet list, detail tree, hex dump);
  * a DLT log view;
  * a one-click real-time benchmark.

  One Docker image holds every host tool, and on Windows/WSL it can also run the QNX VM, so
  `host/canxl-tools lab up` starts the whole setup.

## The real-time result

1000 frames/s of mixed CC/FD/XL traffic. Both consumers read the same frames at the same time.
Busy threads at normal application priority run on every CPU to stand in for "other work on the
same ECU". Latency = driver RX timestamp → `read()` returned in the consumer, measured on QNX:

* **Idle:** real-time consumer p99 82 µs, app-priority consumer p99 138 µs.
* **CPU load, real-time consumer (30f):** p99 **21 µs**, max **86 µs**, 4000/4000 frames.
* **CPU load, app-priority consumer (10r):** p99 **4.29 s**. It receives every frame, but it only
  runs between the load's time slices, reads fewer frames per second than arrive, and falls seconds
  behind. (At 200 frames/s it keeps up, with a p99 of about 12 ms.)
* **CPU load + low-priority clients flooding the driver, real-time consumer:** p99 **29 µs**, max
  **96 µs**.

The last row shows **priority inheritance**: the resource manager the consumer reads from is kept
busy by low-priority clients, yet the real-time consumer is not delayed, because QNX runs the server
at the priority of the client it serves. On the dashboard you can watch it live: switch the CPU load
on and the app-priority consumer's p99 climbs into milliseconds while the real-time one stays in
microseconds. Full method and raw data: `docs/LATENCY.md`.

## Fault recovery

The image boots under QNX **System Launch and Monitor (SLM)**, which supervises the CAN stack.
Killing the real-time consumer with `kill -9`: SLM restarts it and frames reach it again after
**24 ms**. Killing the driver: SLM restarts it, and the consumers (separate processes) keep running,
notice the loss with a `devctl` probe and reattach. Frames reach them again after **88 ms**. Both are
checked by the end-to-end test.

## How we built it (QNX evidence)

Everything runs on **QNX SDP 8.0, x86_64, in QEMU (KVM)**. It is built with `qcc -Vgcc_ntox86_64`
and packaged with **`mkqnximage`**. Where to look:

* **Resource manager** (`resmgr_attach`, `iofunc_*`, `dispatch_*`, `_RESMGR_*` handlers for
  read/write/devctl/notify/unblock): `qnx/dev-canxl/main.c` (`main()`, `io_read`, `io_write`,
  `io_devctl`, `io_notify`).
* **Custom `devctl` commands** (`__DIOT/__DIOF`): `include/canxl/canxl.h` (`CXL_DEVCTL_*`),
  `lib/canxl.c`.
* **Pulses** from the driver RX thread to the dispatch thread (`pulse_attach`, `MsgSendPulse`):
  `qnx/dev-canxl/main.c` (`host_rx`, `rx_pulse`).
* **Interrupt handling pattern** for real controllers (`InterruptAttachEvent`, an IRQ thread):
  `qnx/dev-canxl/drv_template.c`.
* **Real-time scheduling** (`SCHED_FIFO`/`SCHED_RR` via `pthread_setschedparam`) and **priority
  inheritance** in message passing, measured in the application: `lib/canxl.c` (`cxl_set_sched`,
  `cxl_lat_*`), `qnx/can-consumer/main.c` (`-p`, `-L`), `qnx/cxl-load/` (`-D` flood),
  `docs/LATENCY.md`.
* **System Launch and Monitor**: components, stateless dependencies, `waitfor`, `repair restart`,
  `slmctl`: `image/snippets/slm.custom`, `image/files/canxl-run.sh`, `image/files/canxl-start.sh`.
* **Microkernel fault isolation**: driver crash detected by a `devctl` probe, consumers reattach:
  `qnx/can-consumer/main.c`.
* **Bridge to QNX `io-can`** (`dev-can-*`) drivers: `qnx/dev-canxl/drv_iocan.c`.
* **Image**: `mkqnximage --slm=yes` with snippets (`slm.custom`, `system_files.custom`,
  `post_start.custom`, `qemu_options.custom`): `image/build.sh`, `image/snippets/`.
* **QNX tools** in the boot and control scripts: `slay`, `waitfor`, `pidin`, `sysctl`, `slmctl`
  (`image/files/`). Their output (`pidin -f anpl` priorities `30f`/`10r`, `slmctl "active -v"`,
  the DLT stream) is in the demo video and in `docs/results/`.

Verification: `host/canxl-tools e2e` runs 11 end-to-end checks against the running QNX target,
including CC/FD/XL frames up to 2048 bytes received bit-exact by a QNX consumer, filters, DLT
latency reports, consumer priorities and SLM fault recovery. `make hosttest` runs 48 unit checks.
The network-facing decoders are fuzzed with libFuzzer under ASan/UBSan, the C code passes cppcheck
and `gcc -fanalyzer`, and CI runs all of it on every push. Every output, plus a sample capture and
DLT log that Wireshark and dlt-viewer open directly, is committed in `docs/results/`. Formats and
standards conformance are documented in `docs/FORMATS.md`.

## How we used AI

The project was built by one developer working with an AI coding agent (Claude Code), with the agent
driving a real QNX target throughout rather than just generating code.

* **Division of work.** The human set the goal, the scope and the priorities, and made the design
  calls: Docker instead of host installs, SLM supervision, priority inheritance as the thing to
  prove, latency measured in local applications, which standards to follow. The agent wrote most of
  the C, Python and shell code, and the documentation.
* **Closed loop on the real target.** The agent built the image with `qcc`/`mkqnximage`, booted QNX
  in QEMU/KVM, ran the end-to-end tests, benchmarks, fuzzers and static analysis itself, and read
  `pidin`, `slmctl`, DLT and pcap output to fix what failed. Several problems were only found this way:
  * a `poll()` that never woke after the resource manager died, fixed with a `devctl` probe and
    reattach;
  * a first priority-inheritance benchmark that did not actually stress anything, redesigned to
    combine CPU load with a flood of the driver;
  * the DLT collector at priority 8 starving under application load, so the latency reports stopped
    exactly when they were most interesting; it now runs at 12, still far below the real-time path;
  * benchmark consumers attaching seconds late under load, because logging in and starting a
    process at normal priority is itself slowed down; they now start before the load.
* **Human review where it mattered.** Questions from the human led to real corrections. "Why not
  Wireshark's built-in CAN XL dissector?" led to the Lua dissector being renamed and documented.
  "Are our formats standard?" led to the SDT values being aligned with CiA 611-1.
* **Evidence over claims.** Every number in this write-up comes from a run committed in
  `docs/results/`, so judges can check it without trusting either of us.

Our takeaway: an AI agent is most useful on embedded and RTOS work when it can run the target and
measure. That is the same reason the consumers measure their own latency.

## Challenges we ran into

* **CAN XL has no QNX driver model**, and `io-can` stops at CAN FD, so we wrote a resource manager
  with a driver interface that fits real CAN XL controllers (TX FIFO, IRQ thread, three bit timings,
  transceiver FAST-mode switching).
* **Measuring latency honestly.** Host-side round trips in a VM mix in the host's own jitter, so the
  consumers measure on QNX, from the driver's RX timestamp to `read()`, on one monotonic clock.
* **A dead resource manager does not wake `poll()`**, so the consumers probe the driver every 100 ms
  and reattach after a restart.
* **Docker Desktop networking.** Containers cannot see the WSL distro's bridge, so the "lab"
  container runs QEMU with KVM inside, on a private bridge shared with the tools.

## Accomplishments we're proud of

* As far as we know, this is the first CAN XL stack for QNX, and it works end to end with
  2048-byte frames.
* A real-time result that matters to automotive use, on the same frames at the same time: under CPU
  load an application at normal priority falls seconds behind, while a real-time application gets
  every frame with p99 21 µs, unchanged when low-priority clients flood the driver.
* Standard tools work with it unchanged: dlt-viewer shows the logs and latency reports, and Wireshark
  decodes the traffic.
* Kill a component with `kill -9` and frames flow again after 24 ms, thanks to SLM supervision.

## What we learned

QNX's message passing with priority inheritance makes a layered design (driver → resource manager →
application) cost almost nothing at real-time priority: a real-time reader sees microseconds even
when the same server is flooded by low-priority clients. The microkernel separation also gives fault
isolation: the driver, the applications and the logger are separate processes, and each can be
restarted without rebooting.

## What's next

The stack is complete and verified on QNX 8.0 in QEMU today. Everything that touches hardware sits
behind the driver and transceiver interfaces, so the next step is the **Raspberry Pi 5**, one of the
QNX Everywhere targets:

1. **CAN CC/FD on the Pi 5 now.** The Pi has no CAN controller, so add an SPI CAN FD board
   (e.g. MCP2518FD). Write its driver from `drv_template.c` (SPI transfers and a GPIO interrupt, see
   `docs/PORTING_HW_DRIVER.md`), or reuse an existing QNX `dev-can-*` driver through `drv_iocan.c`.
   No change to the applications or the host tools, and the consumers then measure the latency from
   the controller's interrupt to the application.
2. **CAN XL when controllers reach the market.** For example, a Bosch X_CAN IP core on an FPGA board
   connected to the Pi, with a SIC XL transceiver (e.g. NXP TJA1465) driven by our existing `sic-xl`
   layer (STB/EN/mode pins, FAST-mode switching).

The same stack also makes a second product: a **CAN XL bus tap** for test and validation engineers.
The controller runs in listen-only mode (already part of the driver API), and every frame is traced
to DLT and pcap, shown on a laptop with tools engineers already use (Wireshark, dlt-viewer) or with
our TUI. Engineers will need tools like this before CAN XL vehicles reach series production, and
QNX's deterministic timestamps and fault recovery suit a measurement device.

Further work:

* A batched read (several frames per message) and a shared-memory RX ring for very high frame rates.
* Signal decoding from a DBC/ARXML database in the client library, so applications get typed signals.
* CANsec for CAN XL frames and AUTOSAR E2E checks.

## Built with

QNX SDP 8.0 · QNX Momentics toolchain (qcc) · mkqnximage · QEMU/KVM · C11 · Python 3 · Textual ·
COVESA dlt-viewer / dlt-daemon tools · Wireshark (tshark, termshark, Lua) · Docker · Claude Code (AI coding agent)
