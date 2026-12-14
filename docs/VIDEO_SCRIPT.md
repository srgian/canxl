# Demo video script (≤ 3:00)

The video is produced automatically from the running lab by `video/make-video.sh`: a live session
on a virtual X display (real terminal, TUI and dlt-viewer, driven by xdotool and the TUI's
`--control` FIFO) recorded by ffmpeg, narration from `video/narration.json` spoken by Piper TTS
(LJSpeech voice, public-domain dataset), burned-in subtitles, title, architecture and end cards.
Published: https://www.youtube.com/watch?v=XDglmttvVko. Output: `build/video/canxl-demo.mp4` (under 3:00, ending with a build-and-run card). The table below is the shot list; the exact narration is in `video/narration.json`.

Rules from Devpost: under 3 minutes, public on YouTube, show the project running on the device it
was built for (QNX 8.0 in QEMU), no third-party trademarks or copyrighted music. Record the terminal
at 1920×1080 with a large font (≈ 16 pt). No music, or a royalty-free track you made yourself.

**Before recording**
- `host/canxl-tools lab up` (or `make run`), then `host/canxl-tools tui` in a maximised terminal.
- Have `host/canxl-tools dlt-viewer` ready in a second window.
- Run the benchmark once beforehand so the Latency tab already shows results; re-run it live if there is time.
- Restart the stack before recording so the counters start at 0: `host/canxl-tools ssh /system/etc/startup/canxl-start.sh restart`.

| Scene | Screen | Narration (spoken) |
|---|---|---|
| title | Title card "canxl: a real-time CAN XL stack for QNX 8.0", then the architecture diagram from the README | "CAN XL is the next generation of CAN, with frames up to 2 KB. QNX runs in millions of cars, but it has no CAN XL support. So we built a real-time CAN XL stack on QNX 8.0, with local consumers that measure how fast every frame reaches an application." |
| qnx | Terminal: `host/canxl-tools ssh 'uname -sr; pidin -f anpl \| grep -E "dev-canxl\|can-consumer\|dlt-lite"; slmctl "active -v" \| grep canxl'` | "This is QNX 8.0 in QEMU with KVM. dev-canxl is our resource manager at /dev/canxl0. Two consumers read the same frames: one at real-time priority 30 FIFO, one at the default application priority 10. System Launch and Monitor supervises them all." |
| dashboard | TUI: generator on in **Send** (200 frames/s), back to the **Dashboard** | "Random classic CAN, CAN FD and CAN XL frames go onto the bus. Each consumer measures, inside QNX, the time from the driver's receive timestamp to its read call. Both are in microseconds." |
| load | Dashboard: switch **CPU load on QNX** on | "Now we load every CPU with busy threads at normal application priority. The consumer at that same priority falls behind: its p99 climbs into milliseconds. The real-time consumer doesn't notice." |
| send | **Send**: XL, length 2048, VCID 2, Send | "Frames can be composed by hand too, like this 2048-byte CAN XL frame." |
| packets | **Packets**: filter `xl`, last row, detail tree and hex | "QEMU captures the VM's Ethernet, so we get Wireshark-style decoding with no capture privileges." |
| dlt | dlt-viewer with live messages (CXLD, CRT, CAPP; LAT and FRM) | "QNX streams DLT logs, the consumers' latency reports and a frame trace, and the standard COVESA DLT Viewer shows them live." |
| e2e | Terminal: `host/canxl-tools e2e` (sped up) | "Eleven end-to-end checks pass, from bit-exact 2 KB frames and filters to latency reports and crash recovery." |
| latency | **Latency** tab: table and log-scale chart | "Under full CPU load, the app-priority consumer gets its frames up to 4 seconds late. The real-time consumer gets every frame with p99 21 µs. Even when low-priority clients flood the driver, priority inheritance keeps it at 29 µs." |
| kill | Terminal: `slay -s KILL dev-canxl` while the dashboard keeps updating | "If the driver crashes, System Launch and Monitor restarts it, both consumers reattach, and frames flow again within a tenth of a second." |
| end | End card: road to hardware | "Real hardware plugs in behind one driver interface. Next: a Raspberry Pi 5, CAN FD now, CAN XL when controllers arrive, and a CAN XL bus tap for test engineers." |
| build | Build-and-run card | "To try it: install QNX SDP 8.0 from QNX Everywhere and run make image; one command boots it with every tool in Docker. All open source." |
