# Results (committed evidence)

Outputs of runs against the QNX 8.0 target (QEMU/KVM in the Docker lab), so the project can be
assessed without a QNX licence. Re-generate them with the commands shown.

| File | What | Command |
|---|---|---|
| [`e2e.txt`](e2e.txt) | 11/11 end-to-end checks: devctl info, CC/FD/XL bit-exact to a QNX consumer (XL up to 2048 B), random frames, burst, filters, QNX `can-send` + local delivery, DLT + latency reports, consumer priorities, driver stats, capture, **SLM fault recovery** | `host/canxl-tools e2e` |
| [`latency.md`](latency.md) | Real-time benchmark: real-time and app-priority consumers, idle, under CPU load, and with a resource-manager flood (priority inheritance) ([analysis](../LATENCY.md), [raw JSON](../latency-results.json)) | `host/canxl-tools bench` |
| [`sample.pcap`](sample.pcap) | Capture of the VM's Ethernet during the e2e run (ssh removed): the CXL2 virtual bus (CAN XL frames up to 2048 B in fragmented UDP datagrams) and DLT over TCP. Open in Wireshark with [`tools/wireshark/canxl.lua`](../../tools/wireshark/canxl.lua) | QEMU `filter-dump` → `image/vm/output/canxl.pcap` |
| [`tshark.txt`](tshark.txt) | Wireshark decoding the sample: protocol hierarchy, packets of each kind, a 2048-byte CAN XL frame field by field | see the header of the file |
| [`sample.dlt`](sample.dlt) | DLT storage file written on QNX by `dlt-lite` during the e2e run (`/data/var/log/canxl.dlt`), with the consumers' latency reports. Open in dlt-viewer | `host/canxl-tools ssh cat /data/var/log/canxl.dlt` |
| [`dlt-convert.txt`](dlt-convert.txt) | The same file read by COVESA `dlt-convert`: our DLT encoding is understood by the reference tools | `dlt-convert -a sample.dlt` |
| [`fuzz.txt`](fuzz.txt) | libFuzzer (ASan + UBSan) on the frame decoder and the virtual bus receive path | `tests/fuzz/run.sh 300` |
| [`static-analysis.txt`](static-analysis.txt) | cppcheck, `gcc -fanalyzer`, unit tests under AddressSanitizer + UBSan | `tools/static-analysis.sh` |
| [`unit-tests.txt`](unit-tests.txt) | 48 C unit checks, 10 Python tests | `make hosttest`, `python3 -m unittest discover -s tests -p 'test_*.py'` |
