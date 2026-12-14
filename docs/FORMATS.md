# Formats and standards

What on the wire is standard, what is project-specific, and how the project-specific parts map
to the standards.

| Layer | Format | Status |
|---|---|---|
| CAN frame contents | ISO 11898-1:2024 / CiA 610-1 (CAN XL), CiA 611-1 (SDU types) | **standard**: all fields carried and validated |
| Application interface | POSIX `open/read/write/devctl/poll` on `/dev/canxlN`, `struct cxl_frame` | **project-defined**: [`include/canxl/canxl.h`](../include/canxl/canxl.h) |
| Logging, latency reports, frame trace | COVESA / AUTOSAR DLT v1 (verbose mode), TCP 3490, `.dlt` storage format | **standard**: read by dlt-viewer, dlt-tools, Wireshark |
| Capture | pcap (Ethernet) | **standard** |
| Virtual CAN bus `CXL2` (UDP 29536) | project-defined wire format v2 | **simulation only**: replaces the physical bus in QEMU; not used with real hardware |

There is no single standard for carrying raw CAN frames as bytes over IP. Linux SocketCAN's
structs are an API (host byte order, three different structs), vendor tools each have their own
formats, and IEEE 1722 ACF is the closest network standard. The virtual bus only stands in for
the physical CAN bus inside QEMU, so a small, fully specified project format is enough; the host
tools, the Wireshark dissector and the SocketCAN bridge all implement it.

## CAN frame fields

| CiA 610-1 / ISO 11898-1 field | canxl field | Notes |
|---|---|---|
| CC/FD identifier (11-bit base, 29-bit extended), IDE | `id`, flag `EFF` (0x01) | |
| CC RTR | flag `RTR` (0x02) | |
| FD BRS, ESI | flags `BRS` (0x04), `ESI` (0x08) | FD lengths limited to the 16 DLC values |
| XL priority identifier (PID, 11 bit) | `id` | |
| XL RRS, SEC | flags `XL-RRS` (0x20), `XL-SEC` (0x10) | |
| XL SDT (8 bit) | `sdt` | CiA 611-1 values, see below |
| XL VCID (8 bit) | `vcid` | |
| XL AF (32 bit) | `af` | |
| XL DLC (11 bit, length − 1) | `len` (bytes, 1..2048) | the driver converts to/from DLC |

CiA 611-1 SDU types (`include/canxl/canxl.h`, same table as Wireshark's built-in `canxl.sdu_type`):
`0x01` content-based addressing, `0x03` CAN CC/FD, `0x04` IEEE 802.3 MAC frame, `0x05` IEEE 802.3
MAC frame extended, `0x06` CAN CC, `0x07` CAN FD, `0x08` CiA 611-2 multi-PDU, `0x09` AUTOSAR
multi-PDU, `0x0A` CiA 613-2 CANsec key agreement. (Before this revision `0x05` was wrongly
labelled as plain Ethernet tunnelling; `0x04` is the plain MAC-frame type.)

## Wire format version 2

Used on the virtual bus (after the 4-byte magic `CXL2`) and by the test tools (`can-consumer -H`
prints it as hex). Big endian, 24-byte header, no padding:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | `type`: 0 CC, 1 FD, 2 XL |
| 1 | 1 | `flags`: 0x01 EFF, 0x02 RTR, 0x04 BRS, 0x08 ESI, 0x10 XL-SEC, 0x20 XL-RRS |
| 2 | 1 | `sdt` (XL) |
| 3 | 1 | `vcid` (XL) |
| 4 | 4 | `id`: CC/FD identifier or XL priority id |
| 8 | 4 | `af` (XL) |
| 12 | 8 | `ts_ns`: QNX driver RX timestamp (CLOCK_MONOTONIC); 0 when sent by a peer |
| 20 | 4 | `len`: number of data bytes |
| 24 | len | `data` |

A datagram of only the 4-byte magic is a keepalive: it registers a listen-only peer on the bus.

**Change from version 1:** v1 had a `u16 len` at offset 2, separated from the data. v2 moves a 32-bit
length right in front of the data; the magic changed from `CXL1` to `CXL2`, so a v1 peer is ignored.

Implementations: `lib/canxl.c` (`cxl_wire_encode/decode`), `host/canxl_tools/frame.py`,
`tools/wireshark/canxl.lua`, with unit tests that check the byte layout and fuzzing of the decoder.

## The application view: `struct cxl_frame`

`read()` on `/dev/canxlN` returns one frame as `struct cxl_frame` truncated to 24 + `len` bytes
(host byte order, see `include/canxl/canxl.h`). The driver fills `ts_ns` with its RX timestamp, which
is what the consumers' latency measurement uses. Two flags exist only on received frames:
`0x40` ECHO (a frame this session sent) and `0x80` TX (a frame sent by an application on this node).

## DLT latency report

Each measuring consumer logs one verbose DLT message per second, application `CRT` / `CAPP`,
context `LAT`, as a single string of `key=value` pairs (latencies in microseconds):

```
lat name=rt sched=30f n=1000 p50=7.1 p99=21.4 p999=52.0 max=86.0 avg=8.3 cc=333 fd=333 xl=334
    drop=0 dev_drop=0 clients=3 attached=1 hist=0,0,12,903,70,12,3,0,0,0,0,0,0,0,0,0
```

`n` frames measured in the interval; `cc/fd/xl` frames received per type; `drop` frames this session
lost to a full queue, `dev_drop` for all sessions; `hist` the log2 histogram (bucket i:
[2^i, 2^(i+1)) µs). Parser: `parse_lat_report()` in `host/canxl_tools/dlt.py`.

The frame trace (context `FRM`) carries `"RX"`, the frame header as text, `"latency_us=…"` and the
first 64 data bytes as raw data.

## Mapping to Linux SocketCAN

`canxl_client.py bridge <iface>` converts between the virtual bus and a SocketCAN interface:

| canxl | SocketCAN |
|---|---|
| CC: `id`, `EFF`, `RTR` | `struct can_frame`: `can_id` with `CAN_EFF_FLAG` (bit 31), `CAN_RTR_FLAG` (bit 30) |
| FD: `id`, `EFF`, `BRS`, `ESI` | `struct canfd_frame`: `can_id`, `flags` = `CANFD_FDF` \| `CANFD_BRS` (0x01) \| `CANFD_ESI` (0x02) |
| XL: `id`, `vcid` | `struct canxl_frame.prio`: priority in bits 10..0, VCID in bits 23..16 |
| XL: `SEC`, `RRS` | `flags` = `CANXL_XLF` (0x80) \| `CANXL_SEC` (0x01) \| `CANXL_RRS` (0x02) |
| XL: `sdt`, `af`, `len`, `data` | `sdt`, `af`, `len`, `data` |

## Related standards for later work

* **IEEE 1722 (AVTP) ACF**: the AVTP Control Format has CAN and CAN Brief messages for raw CAN
  over automotive Ethernet. It would replace the project-defined virtual bus format for a bus tap that
  streams frames to a PC. (We have not checked the status of CAN XL support in the 1722 amendments.)
* **Signal decoding**: production ECU software works with signals decoded from frames using a
  communication database (DBC/ARXML). A decoding layer in the client library is on the roadmap.
* **CANsec (CiA 613-2), AUTOSAR E2E**: not implemented. The SDT values and the `SEC` flag are
  carried through unchanged.
