# Why a CAN XL stack for QNX, and why measure it with local consumers

## The problem

CAN is the network that sensors and actuators in a vehicle talk on, and it is not going away:
door and seat modules, brakes, steering, powertrain and cost-sensitive ECUs stay on CAN for
decades, because it is cheap, robust, deterministic and every supplier already builds it.

What changes is how much data it has to carry. **CAN XL** (CiA 610-1, ISO 11898-1:2024) is the
third generation:

| | CAN CC | CAN FD | CAN XL |
|---|---:|---:|---:|
| payload per frame | 8 bytes | 64 bytes | **2048 bytes** |
| data phase bit rate | 1 Mbit/s | 5–8 Mbit/s | **10–20 Mbit/s** |
| extras | | bit rate switch | virtual CAN networks (VCID), SDU types (SDT) that carry Ethernet frames or bundled PDUs, acceptance field, CANsec |

CAN XL controllers and transceivers are arriving now, and software has to be ready before the
vehicles are. QNX runs in more than 275 million vehicles, but its CAN drivers stop at CAN FD. This
project adds a CAN CC/FD/XL stack to QNX 8.0: a resource manager (`dev-canxl`) with a driver
interface for real controllers and transceivers.

## Why QNX fits, and what has to be shown

The applications that consume CAN frames (brake and steering control, powertrain, body functions)
need each frame **on time**, and they share the ECU with diagnostics, logging, updates and security
services. So three questions decide whether a CAN stack is good enough:

1. **How long does a frame take from the bus to the application, in the worst case, while the CPU
   is busy with other work?** QNX is a preemptive, priority-driven microkernel: a thread at a
   higher priority runs as soon as it is ready. Message passing between an application and the
   driver inherits the client's priority, so a real-time application never waits behind a
   low-priority one in the driver.
2. **What happens when a component crashes?** In QNX the driver is an ordinary process (a resource
   manager), not kernel code. It can crash and restart without taking the system down, and **System
   Launch and Monitor** (SLM) restarts whichever process failed.
3. **Can it be observed?** Developers and testers need standard logs and traces, not printf.

The way to answer the first question is to measure where it matters: **in the application**. So
the project's consumer, `can-consumer`, is also its latency probe. For every frame it computes the
time from the driver's RX timestamp to `read()` returning in the application, on the QNX clock.

```
  CAN bus ──▶ controller / virtual bus ──▶ dev-canxl [30f] ──resource manager──▶ can-consumer rt  [30f]
                       │ RX timestamp           (queue, pulse, read reply)  └──▶ can-consumer app [10r]
                       └──────────────────── latency = now − timestamp, in each consumer ──┘
```

Two consumers read the same frames: one at real-time priority (`SCHED_FIFO` 30), one at the default
application priority (10). The difference between them, idle and under load, is what QNX's
scheduling buys. Under full CPU load, the real-time consumer gets every frame with p99 21 µs, while
the application-priority consumer falls up to 4.3 s behind ([LATENCY.md](LATENCY.md)). After a
`kill -9`, SLM brings a consumer back and frames reach it again within 24 ms. When the driver is
killed, the consumers reattach to the restarted driver and frames flow again within 0.1 s.

## Other uses of the same stack

* **Test and validation: a CAN XL bus tap.** The controller in listen-only mode, every frame traced
  to DLT and pcap, viewed in Wireshark, dlt-viewer or the TUI. See the road to hardware in the
  [README](../README.md#road-to-hardware-raspberry-pi-5).
* **Logging and diagnostics.** Frames and latency reports go out as DLT and pcap, formats that
  standard automotive tools read.
* **Latency monitoring in the field.** The consumers' once-per-second DLT reports (p50, p99, max,
  histogram) are a health signal: a supervisor can react when an application starts receiving its
  frames late.
* **A base for applications.** Plain `open/read/write/devctl/poll`, per-session filters by id, frame
  type and CAN XL virtual network, and real-time priorities: an application gets exactly the frames
  it needs, as fast as its priority allows.

## Scope: frames today, signals next

The stack works at the **frame level**: applications receive whole CAN frames, bit-exact, with all
CAN XL fields (priority ID, SDT, VCID, acceptance field, SEC; see [FORMATS.md](FORMATS.md)).
Production ECU software usually works with **signals** ("vehicle speed = 87 km/h"), decoded from
frames using a communication database (DBC or AUTOSAR ARXML). A signal decoding layer in the client
library is on the roadmap, together with a batched and shared-memory read path for very high frame
rates. Full roadmap: [README](../README.md#roadmap).
