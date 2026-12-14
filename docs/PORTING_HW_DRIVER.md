# Porting dev-canxl to a real CAN controller and transceiver

`dev-canxl` separates the **core** (resource manager `/dev/canxlN`, per-client
queues, filters, statistics, local echo) from the **controller driver** and the
**transceiver driver**. Applications (`can-consumer`, `can-send`, your own code)
never change when the hardware changes; only the driver passed with `-d` and
`-x` does.

```
 can-consumer / can-send / apps     open/read/write/devctl/poll on /dev/canxl0
            |
   dev-canxl core  (qnx/dev-canxl/main.c)
            |  struct cxl_driver_ops          qnx/dev-canxl/cxl_driver.h
   controller driver   vcan-udp | iocan | template -> your driver
            |  struct cxl_xcvr_ops
   transceiver driver  sic-xl (STB/EN/MODE pins)   -> your driver
            |
   CAN SIC / SIC XL transceiver ===== bus
```

## Choose a path

| Hardware | Path |
|---|---|
| Controller already supported by a QNX `dev-can-*` driver (CC, FD) | Start the vendor driver in raw-frame mode, then `dev-canxl -d iocan:dev=/dev/can1,sff_shift=18[,fd=1]`. No code needed. CAN XL is not possible through io-can. |
| Memory-mapped CAN XL (or FD) IP: Bosch X_CAN, an FPGA core, M_CAN | Copy `drv_template.c`, fill in the `HW:` parts and register the driver in `drivers.c`. |
| SPI controller (e.g. MCP2518FD) | Same as above, but replace `mmap_device_memory`/`in32` with SPI transfers (`/dev/spiN`) and use a GPIO interrupt. |

## Controller driver contract (`struct cxl_driver_ops`)

| Callback | Context | Must do |
|---|---|---|
| `init(priv, host, opts, caps)` | startup | Parse `key=value,...` options (`cxl_opt_next`), map registers, reset the IP, read version. Report what the IP supports in `*caps` (`CXL_CAP_CC/FD/XL/LISTEN/LOOPBACK/BITTIMING`). Do **not** go bus-on. |
| `set_bittiming(priv, bt)` | startup + devctl | Program nominal, FD-data and XL-data phases, TDC, and XL PWM (short/long/offset). If `brp == 0`, derive the segments from `bitrate` and `sample_pt` (per mille) and your core clock. |
| `start(priv)` | startup | Start the IRQ thread (attach the interrupt *in that thread*), then go bus-on. |
| `send(priv, frame)` | dispatch thread | Write the frame to the TX FIFO and return `0`, or `EAGAIN` when it is full. Never wait for arbitration. Frames arrive validated: CC ≤8 B, FD valid DLC length, XL 1–2048 B with an 11-bit priority. |
| `host->rx(ctx, frame)` | your IRQ thread | Call it once per received frame. The core copies the frame. Fill `ts_ns` from the HW timestamp if available. |
| `host->state(ctx, CXL_STATE_*)` | your IRQ thread | Report error-warning, error-passive and bus-off transitions. |
| `host->bus_error(ctx, flags)` | your IRQ thread | Count protocol errors. |
| `set_mode(priv, CXL_MODE_*)` | devctl | Listen-only, internal loopback, FD non-ISO, XL transceiver-mode-switching (TMS). |
| `get_state`, `stop`, `fini` | | Self-explanatory. |

Frame field mapping for CAN XL controllers:

| `struct cxl_frame` | CAN XL field |
|---|---|
| `id` (11 bit) | Priority ID |
| `sdt` | SDU type (SDT) |
| `vcid` | Virtual CAN network ID (VCID) |
| `af` | Acceptance field (AF, 32 bit) |
| `flags & CXL_F_XL_SEC` | SEC bit |
| `len` (1..2048) | DLC + 1 |

## Transceiver driver contract (`struct cxl_xcvr_ops`)

CAN XL above roughly 2 Mbit/s data rate needs an SIC XL transceiver with a
**FAST mode** (PWM-coded data phase). The controller usually toggles the
transceiver MODE pin per frame (TMS). Software only enables or disables it:

* `set_mode(NORMAL | STANDBY | SLEEP | LISTEN_ONLY)` drives the STB and EN pins (or SPI registers on transceivers that have them). The core calls `NORMAL` before `start()` and `STANDBY` on shutdown.
* `set_xl_fast(enable)` is called when an application sets `CXL_MODE_XL_TMS`.

`xcvr_sic_xl.c` writes the pins through any path, such as a GPIO resource
manager node:

```
dev-canxl -d mydrv:base=0x40080000,irq=78,clock=80000000 \
          -x sic-xl:stb=/dev/gpio/12/value,en=/dev/gpio/13/value,mode=/dev/gpio/14/value
```

## Board bring-up checklist

1. Enable the controller clock and pinmux in the startup/BSP (or your driver's `init`).
2. In `init`, read back the IP version register to prove the register mapping.
3. Use internal loopback first (`CXL_MODE_LOOPBACK`, then `can-send` and `can-consumer`): no bus or transceiver is needed.
4. Connect two nodes and run at 500 kbit/s nominal in CC only. Then enable FD with BRS, then XL. Verify TDC at high data rates.
5. Put the overrides in `/data/var/etc/settings/canxl` (`CANXL_DRIVER`, `CANXL_XCVR`, `CANXL_DEV_OPTS`) so the image boots with the real driver. The applications stay unchanged, and the consumers then measure the latency from the controller to the application.
6. For production: run `dev-canxl` with the minimal abilities it needs (`procmgr_ability`: `io`, `interrupt`, `mem_phys`) under a security policy, and drop root.
