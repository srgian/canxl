Frames: 1000/s for 4 s per scenario (CC 8 B / FD 64 B / XL 512 B round robin), QNX 8.0 x86_64 in QEMU/KVM with 2 vCPUs, dev-canxl at 30f. Both consumers read the same frames at the same time. Latency = driver RX timestamp -> read() returned in the consumer, measured on QNX. Load `cpu`: `cxl-load` = one busy thread per CPU at priority 10r. Load `cpu+flood`: the same plus one thread per CPU at 10r sending devctl requests to dev-canxl in a loop.

| Scenario | p50 | p99 | p99.9 | max | frames received |
|---|---:|---:|---:|---:|---:|
| idle, real-time consumer 30f | 17 µs | 82 µs | 155 µs | 204 µs | 4000/4000 |
| idle, consumer at app priority 10r | 42 µs | 138 µs | 221 µs | 282 µs | 4000/4000 |
| CPU load, real-time consumer 30f | 7 µs | 21 µs | 52 µs | 86 µs | 4000/4000 |
| CPU load, consumer at app priority 10r | 2.52 s | 4.29 s | 4.29 s | 4.29 s | 4000/4000 |
| CPU load + resmgr flood by 10r clients, real-time consumer 30f | 8 µs | 29 µs | 85 µs | 96 µs | 4000/4000 |
| CPU load + resmgr flood by 10r clients, consumer at app priority 10r | 2.69 s | 4.29 s | 4.29 s | 4.29 s | 4000/4000 |
