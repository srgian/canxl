#!/usr/bin/env python3
"""canxl TUI - one terminal UI for the QNX CAN CC/FD/XL stack.

Tabs
  1 Dashboard  frame rates and the latency of the two local consumers on QNX (real-time 30f and
               application priority 10r) side by side, measured on QNX; CPU load switch; frame feed
  2 Send       build CC / FD / XL frames and send them on the virtual CAN bus; random traffic
               generator; frames QNX puts on the bus
  3 Packets    Wireshark-style packet list / detail tree / hex dump of the VM's network
               (QEMU writes it to image/vm/output/canxl.pcap; no capture privileges needed)
  4 DLT        live DLT log + frame trace from QNX (same stream dlt-viewer shows)
  5 Latency    real-time benchmark: the two consumers, idle, under CPU load, and with a
               low-priority flood of the resource manager

The dashboard is fed by DLT: every second each consumer logs a latency report (context LAT),
and the real-time consumer traces received frames with their latency (context FRM).

Keys: 1-5 tabs, p pause packets, c clear, w open termshark, v open dlt-viewer, q quit

Usage: canxl_tui.py [--qnx 192.168.122.50] [--pcap image/vm/output/canxl.pcap]
"""

from __future__ import annotations

import argparse
import collections
import functools
import os
import random
import shutil
import struct
import subprocess
import sys
import threading
import time
from argparse import Namespace

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)

from rich.text import Text  # noqa: E402
from textual import on, work  # noqa: E402
from textual.app import App, ComposeResult  # noqa: E402
from textual.binding import Binding  # noqa: E402
from textual.css.query import NoMatches  # noqa: E402
from textual.containers import Horizontal, Vertical, VerticalScroll  # noqa: E402
from textual.widgets import (Button, DataTable, Footer, Header, Input, Label, RichLog, Select,  # noqa: E402
                             Sparkline, Static, Switch, TabbedContent, TabPane, Tree)

from canxl_tools import DEFAULT_QNX_IP, Frame, VCanBus, parse_hex  # noqa: E402
from canxl_tools import qnx as qnx_ssh  # noqa: E402
from canxl_tools.dlt import DltClient, parse_lat_report  # noqa: E402
from canxl_tools.frame import F_EFF, F_XL_SEC, TYPE_CC, TYPE_FD, TYPE_XL  # noqa: E402
from canxl_tools.pcap import PcapFollower, hexdump  # noqa: E402

TYPE_STYLE = {TYPE_CC: "bold cyan", TYPE_FD: "bold green", TYPE_XL: "bold magenta"}
TYPE_LABEL = {TYPE_CC: "CC", TYPE_FD: "FD", TYPE_XL: "XL"}
PROTO_STYLE = {"CANXL-VBUS": "magenta", "DLT": "cyan", "SSH": "dim", "ARP": "dim", "IGMP": "dim", "ICMP": "blue"}
LEVEL_STYLE = {"FATAL": "bold white on red", "ERROR": "bold red", "WARN": "yellow", "INFO": "green",
               "DEBUG": "dim cyan", "VERB": "dim"}
MAX_ROWS = 1000    # rows kept per live table
VIEW_RATE = 150    # rows/s added to a visible table; faster traffic shows the latest (pause to inspect)
TRIM_SLACK = 3000  # a visible table may grow this far over MAX_ROWS before a rebuild (~20 s at VIEW_RATE)


class LiveTable:
    """A DataTable fed with a stream of rows, cheap enough for thousands of rows per second.

    Textual's DataTable is slow at remove_row (~1 ms per row with 1500 rows), so instead of
    trimming row by row the table is rebuilt from a ring of the last MAX_ROWS rows once it has
    grown TRIM_SLACK rows too long. Nothing is rendered while the table's tab is hidden: the
    ring keeps collecting and the table is rebuilt when the tab is shown.
    """

    def __init__(self, selector: str, pane: str):
        self.selector = selector
        self.pane = pane
        self.rows: collections.deque = collections.deque(maxlen=MAX_ROWS)   # (cells, key)
        self.dirty = False
        self.buf: collections.deque = collections.deque(maxlen=MAX_ROWS)    # not yet rendered
        self.budget = float(VIEW_RATE)      # token bucket: rows that may be added now
        self.t_budget = time.monotonic()

    def _table(self, app) -> DataTable:
        return app.query_one(self.selector, DataTable)

    def push(self, rows: list) -> None:
        """Queue rows; cheap, may be called at any rate. flush() renders them."""
        self.rows.extend(rows)
        self.buf.extend(rows)

    def flush(self, app) -> None:
        """Render queued rows. Called at a fixed low rate: every add_row re-lays out the screen."""
        if not self.buf:
            return
        rows = list(self.buf)
        self.buf.clear()
        if app.query_one(TabbedContent).active != self.pane:
            self.dirty = True
            return
        now = time.monotonic()
        self.budget = min(float(VIEW_RATE), self.budget + (now - self.t_budget) * VIEW_RATE)
        self.t_budget = now
        n = min(len(rows), int(self.budget))
        if n <= 0 and not self.dirty:
            return                           # kept in the ring, shown by a later rebuild
        self.budget -= n
        table = self._table(app)
        show = rows[-n:] if n else []
        if self.dirty or table.row_count + len(show) > MAX_ROWS + TRIM_SLACK:
            self.rebuild(app)
            return
        follow = table.row_count == 0 or table.cursor_row >= table.row_count - 3
        for cells, key in show:
            table.add_row(*cells, key=key)
        if follow:
            table.move_cursor(row=table.row_count - 1, animate=False)

    def rebuild(self, app) -> None:
        self.dirty = False
        self.buf.clear()
        table = self._table(app)
        table.clear()
        for cells, key in self.rows:
            table.add_row(*cells, key=key)
        if table.row_count:
            table.move_cursor(row=table.row_count - 1, animate=False)

    def reset(self, app, rows: list) -> None:
        """Replace everything, e.g. after a filter change."""
        self.rows.clear()
        self.buf.clear()
        self.rows.extend(rows[-MAX_ROWS:])
        if app.query_one(TabbedContent).active == self.pane:
            self.rebuild(app)
        else:
            self.dirty = True


def frame_cells(f: Frame) -> tuple:
    t = Text(TYPE_LABEL.get(f.type, "?"), style=TYPE_STYLE.get(f.type, ""))
    ident = f"0x{f.id:03X}" + ("x" if f.flags & F_EFF else "")
    xl = f"sdt={f.sdt:02X} vcid={f.vcid}" if f.type == TYPE_XL else ""
    data = f.data[:16].hex(" ") + (" …" if len(f.data) > 16 else "")
    return t, ident, str(len(f.data)), xl, data


def fmt_us(v: float) -> str:
    """Microseconds, readable from 1 µs to seconds."""
    if v >= 100000:
        return f"{v / 1e6:.2f} s"
    if v >= 10000:
        return f"{v / 1e3:.1f} ms"
    return f"{v:,.0f} µs" if v >= 100 else f"{v:.1f} µs"


CONSUMERS = (("rt", "real-time consumer", "green"), ("app", "app-priority consumer", "yellow"))
HIST_LABELS = ["<2µs", "2µs", "4µs", "8µs", "16µs", "32µs", "64µs", "128µs", "256µs", "512µs", "1ms", "2ms",
               "4ms", "8ms", "16ms", "≥32ms"]


parse_lat = parse_lat_report


def guarded(fn):
    """Periodic UI callbacks: ignore calls that race with shutdown (widgets already gone)."""
    import functools

    @functools.wraps(fn)
    def wrapper(self, *a, **kw):
        if self._stop.is_set():
            return None
        try:
            return fn(self, *a, **kw)
        except NoMatches:
            return None
    return wrapper


class Card(Static):
    """A dashboard tile: title, big value, sub line."""

    def __init__(self, title: str, id: str, accent: str = "cyan"):
        super().__init__(id=id, classes="card")
        self.title_text = title
        self.accent = accent
        self.border_title = title

    def set(self, value: str, sub: str = "") -> None:
        t = Text(value, style=f"bold {self.accent}")
        if sub:
            t.append("\n" + sub, style="dim")
        self.update(t)


class CanxlTui(App):
    TITLE = "canxl"
    SUB_TITLE = "QNX 8.0  CAN CC / FD / XL stack"
    CSS = """
    Screen { background: $surface; }
    #status { height: 1; padding: 0 1; background: $panel; color: $text; }
    .card { border: round $primary; height: 6; width: 1fr; padding: 0 1; content-align: center middle; }
    #cards1, #cards2 { height: 6; }
    #flow { height: 5; border: round $secondary; padding: 0 1; }
    #load-box { border: round $error; height: 6; width: 1fr; padding: 0 1; }
    #load-box Horizontal { height: auto; }
    #load-box Label { margin: 1 1 0 0; }
    .spark-box { border: round $primary; height: 6; width: 1fr; padding: 0 1; }
    Sparkline { height: 3; }
    #hist { border: round $primary; width: 64; padding: 0 1; }
    #feed { border: round $primary; }
    #dash-bottom { height: 1fr; }
    #send-form { width: 64; border: round $primary; padding: 0 1; }
    #send-form Label { margin-top: 0; color: $text-muted; }
    #send-form Horizontal { height: auto; }
    #send-form Vertical { height: auto; }
    #send-form Input { width: 1fr; }
    .sw { height: auto; width: auto; margin-right: 2; }
    .sw Label { margin: 1 1 0 0; }
    #send-buttons Button { margin-right: 1; }
    #buslog, #sendlog { border: round $primary; }
    #pk-top { height: 3; }
    #pk-filter, #dlt-filter { width: 1fr; }
    #pk-table { height: 2fr; }
    #dlt-table { height: 1fr; }   /* fill the pane and scroll, so the newest rows stay visible */
    #pk-bottom { height: 1fr; }
    #pk-tree { width: 1fr; border: round $primary; }
    #pk-hex { width: 1fr; border: round $primary; }
    #dlt-top { height: 3; }
    #dlt-level { width: 24; }
    #lat-top { height: 3; }
    #lat-table { height: auto; max-height: 10; }
    #lat-chart { border: round $primary; height: auto; padding: 0 1; }
    #lat-log { border: round $primary; height: 1fr; }
    #lat-note { padding: 0 1; color: $text-muted; }
    """

    BINDINGS = [
        Binding("1", "tab('dash')", "Dashboard"),
        Binding("2", "tab('send')", "Send"),
        Binding("3", "tab('packets')", "Packets"),
        Binding("4", "tab('dlt')", "DLT"),
        Binding("5", "tab('latency')", "Latency"),
        Binding("p", "pause", "Pause pkts"),
        Binding("c", "clear", "Clear"),
        Binding("w", "termshark", "termshark"),
        Binding("v", "dltviewer", "dlt-viewer"),
        Binding("q", "quit", "Quit"),
    ]

    def __init__(self, args):
        super().__init__()
        self.args = args
        self.qnx = args.qnx
        self.bus: VCanBus | None = None
        self.dlt = DltClient(args.qnx)
        self.pcap = PcapFollower(args.pcap)
        self.packets: collections.deque = collections.deque(maxlen=20000)
        self.pk_paused = False
        self.pk_filter = ""
        self.pk_rows = 0
        # decoded by the reader thread, rendered by the UI; maxlen drops the oldest if the UI lags
        self.pk_pending: collections.deque = collections.deque(maxlen=MAX_ROWS)
        self.pk_view = LiveTable("#pk-table", "packets")
        self.dlt_view = LiveTable("#dlt-table", "dlt")
        self.pk_last_no = 0     # reader thread: detects a new capture file (VM restarted)
        self.dlt_msgs: collections.deque = collections.deque(maxlen=20000)
        self.dlt_filter = ""
        self.dlt_min_level = 6
        self.rx_counts = [0, 0, 0]
        self.p99_hist = {n: collections.deque([0.0] * 60, maxlen=60) for n, _, _ in CONSUMERS}
        self.lat: dict = {}          # consumer name -> latest report
        self.lat_seen: dict = {}     # consumer name -> monotonic time of the latest report
        self.load_proc = None        # cxl-load started from the dashboard
        self.gen_timer = None
        self.gen_stop: threading.Event | None = None
        self.gen_rnd = random.Random()
        self.gen_sent = 0
        self.bench_running = False
        self._dlt_retry = 0.0
        self._stop = threading.Event()

    # ------------------------------------------------------------- layout
    def compose(self) -> ComposeResult:
        yield Header(show_clock=True)
        yield Static(id="status")
        with TabbedContent(initial="dash"):
            with TabPane("Dashboard", id="dash"):
                with Horizontal(id="cards1"):
                    yield Card("CAN CC", "c-cc", "cyan")
                    yield Card("CAN FD", "c-fd", "green")
                    yield Card("CAN XL", "c-xl", "magenta")
                    yield Card("real-time consumer (QNX)", "c-rt", "green")
                    yield Card("app-priority consumer (QNX)", "c-app", "yellow")
                with Horizontal(id="cards2"):
                    with Vertical(classes="spark-box", id="sp-rt-box"):
                        yield Label("real-time consumer: p99 µs (last 60 s)")
                        yield Sparkline(list(self.p99_hist["rt"]), summary_function=max, id="sp-rt")
                    with Vertical(classes="spark-box", id="sp-app-box"):
                        yield Label("app-priority consumer: p99 µs (last 60 s)")
                        yield Sparkline(list(self.p99_hist["app"]), summary_function=max, id="sp-app")
                    with Vertical(id="load-box"):
                        with Horizontal():
                            yield Label("CPU load on QNX")
                            yield Switch(False, id="load-on")
                        yield Static("cxl-load: a busy thread per CPU at the default priority 10r", id="load-note")
                    yield Card("drops / client sessions", "c-drop", "red")
                yield Static(id="flow")
                with Horizontal(id="dash-bottom"):
                    yield Static(id="hist")
                    yield RichLog(id="feed", max_lines=400, markup=False, wrap=False)
            with TabPane("Send", id="send"):
                with Horizontal():
                    with VerticalScroll(id="send-form"):
                        yield Label("Frame type")
                        yield Select([("CAN CC (classic)", "cc"), ("CAN FD", "fd"), ("CAN XL", "xl")],
                                     value="xl", allow_blank=False, id="f-type")
                        yield Label("Identifier (CC/FD 11/29 bit, XL 11-bit priority)")
                        yield Input("0x123", id="f-id")
                        yield Label("Data (hex) — or leave empty and set a length")
                        yield Input("", placeholder="11 22 33 44", id="f-data")
                        with Horizontal():
                            with Vertical():
                                yield Label("Length (pattern fill)")
                                yield Input("64", id="f-len")
                            with Vertical():
                                yield Label("Count")
                                yield Input("1", id="f-count")
                        with Horizontal():
                            with Vertical():
                                yield Label("XL SDT")
                                yield Input("0x01", id="f-sdt")
                            with Vertical():
                                yield Label("XL VCID")
                                yield Input("0", id="f-vcid")
                            with Vertical():
                                yield Label("XL AF")
                                yield Input("0x0", id="f-af")
                        with Horizontal():
                            with Horizontal(classes="sw"):
                                yield Label("EFF")
                                yield Switch(False, id="f-eff")
                            with Horizontal(classes="sw"):
                                yield Label("BRS")
                                yield Switch(True, id="f-brs")
                            with Horizontal(classes="sw"):
                                yield Label("XL SEC")
                                yield Switch(False, id="f-sec")
                        yield Label("Path: host → virtual CAN bus → dev-canxl → consumers on QNX")
                        with Horizontal(id="send-buttons"):
                            yield Button("Send", variant="primary", id="b-send")
                            yield Button("Random burst ×100", id="b-burst")
                        yield Label("Traffic generator (random CC/FD/XL on the virtual bus)")
                        with Horizontal():
                            yield Input("200", id="g-rate")
                            with Horizontal(classes="sw"):
                                yield Label("frames/s  on")
                                yield Switch(False, id="g-on")
                    with Vertical():
                        yield RichLog(id="sendlog", max_lines=500, markup=False)
                        yield RichLog(id="buslog", max_lines=500, markup=False)
            with TabPane("Packets", id="packets"):
                with Horizontal(id="pk-top"):
                    yield Input(placeholder="filter: vbus, dlt, xl, 0x123, vcid=2, !ssh … "
                                            "(p pause, w termshark)", id="pk-filter")
                yield DataTable(id="pk-table", zebra_stripes=True, cursor_type="row")
                with Horizontal(id="pk-bottom"):
                    yield Tree("packet", id="pk-tree")
                    yield Static(id="pk-hex")
            with TabPane("DLT", id="dlt"):
                with Horizontal(id="dlt-top"):
                    yield Input(placeholder="filter: CRT, CAPP, CXLD, FRM, LAT, text …", id="dlt-filter")
                    yield Select([("all levels", 6), ("≤ DEBUG", 5), ("≤ INFO", 4), ("≤ WARN", 3), ("≤ ERROR", 2)],
                                 value=6, allow_blank=False, id="dlt-level")
                yield DataTable(id="dlt-table", zebra_stripes=True, cursor_type="row")
            with TabPane("Latency", id="latency"):
                with Horizontal(id="lat-top"):
                    yield Button("Run real-time benchmark (~45 s)", variant="warning", id="b-bench")
                    yield Static(" two consumers on QNX, real-time 30f and app priority 10r, read the same frames: "
                                 "idle, CPU load, CPU load + a low-priority flood of the resource manager", id="lat-note")
                yield DataTable(id="lat-table", zebra_stripes=True)
                yield Static(id="lat-chart")
                yield RichLog(id="lat-log", max_lines=300, markup=True)
        yield Footer()

    def on_mount(self) -> None:
        try:
            self.theme = "tokyo-night"
        except Exception:  # noqa: BLE001
            pass
        self.query_one("#pk-table", DataTable).add_columns("No.", "Time", "Source", "Destination", "Protocol",
                                                           "Len", "Info")
        self.query_one("#dlt-table", DataTable).add_columns("time", "ECU", "APID", "CTID", "level", "message")
        self.query_one("#lat-table", DataTable).add_columns("scenario", "sched", "load", "p50", "p99",
                                                            "p99.9", "max", "received")
        for cid in ("c-cc", "c-fd", "c-xl", "c-rt", "c-app", "c-drop"):
            self.query_one(f"#{cid}", Card).set("—", "waiting for DLT reports")
        self.query_one("#load-box").border_title = "load"
        self.query_one("#hist", Static).border_title = "latency histogram, last second (QNX)"
        self.query_one("#feed", RichLog).border_title = ("frames received by the real-time consumer on QNX "
                                                         "(DLT frame trace, with latency)")
        self._draw_flow()
        self.query_one("#pk-tree", Tree).border_title = "details"
        self.query_one("#pk-hex", Static).border_title = "bytes"
        self.query_one("#lat-chart", Static).border_title = "p99 latency, driver RX → read() in the consumer (log scale)"
        self.query_one("#lat-log", RichLog).border_title = "benchmark log"
        self.query_one("#sendlog", RichLog).border_title = "sent"
        self.query_one("#buslog", RichLog).border_title = "virtual CAN bus: frames from QNX and other peers"
        self._load_saved_bench()
        self._open_clients()
        self.set_interval(0.05, self._tick_bus)
        self.set_interval(0.25, self._tick_dlt)
        self.set_interval(0.3, self._tick_pcap)
        self.set_interval(1.0, self._tick_status)
        self.set_interval(0.5, self._flush_tables)
        if not getattr(self.args, "stopped", False) and self.bus:
            # traffic from the start, so the dashboard shows the consumers working (--stopped: quiet bus)
            self.query_one("#g-on", Switch).value = True   # -> _gen_toggle starts the generator
        self.pcap_reader()
        if getattr(self.args, "control", None):
            self._control_reader(self.args.control)

    # ---------------------------------------------------------------- demo
    @work(thread=True, group="control")
    def _control_reader(self, path: str) -> None:
        """Remote-control the UI, one JSON step per line, e.g. {"do": "set", "id": "f-type", "value": "xl"}.

        Used to record the demo video. Steps: tab <value> | set <id> <value> (Input/Select/Switch)
        | type <id> <value> (one character at a time) | press <id> (Button) | last <id> (table
        cursor to the last row) | action <value> (a key-binding action such as "pause").
        """
        import json
        while not self._stop.is_set():
            with open(path) as f:          # a FIFO: blocks until the writer opens it
                for line in f:
                    if line.strip():
                        self.call_from_thread(self._demo_step, json.loads(line))
    @guarded
    def _demo_step(self, st: dict) -> None:
        do, wid = st["do"], st.get("id", "")
        if do == "tab":
            self.action_tab(st["value"])
        elif do == "set":
            self.query_one(f"#{wid}").value = st["value"]
        elif do == "type":
            text = st["value"]
            for i in range(1, len(text) + 1):
                self.set_timer(0.12 * i, functools.partial(self._demo_step,
                                                           {"do": "set", "id": wid, "value": text[:i]}))
        elif do == "press":
            self.query_one(f"#{wid}", Button).press()
        elif do == "last":
            table = self.query_one(f"#{wid}", DataTable)
            table.focus()
            if table.row_count:
                table.move_cursor(row=table.row_count - 1, animate=False)
        elif do == "action":
            getattr(self, f"action_{st['value']}")()

    @guarded
    def _flush_tables(self) -> None:
        for view in (self.pk_view, self.dlt_view):
            view.flush(self)

    def _open_clients(self) -> None:
        try:
            self.bus = VCanBus(self.qnx)
            self.bus.sock.setblocking(False)
            self.bus.keepalive(force=True)
        except OSError as e:
            self.notify(f"virtual CAN bus: {e}", severity="error")
        self.dlt.connect(timeout=1.0)

    # ------------------------------------------------------------ actions
    def action_tab(self, tab: str) -> None:
        self.query_one(TabbedContent).active = tab

    def action_pause(self) -> None:
        self.pk_paused = not self.pk_paused
        self.notify("packet capture view " + ("paused" if self.pk_paused else "resumed"))

    def action_clear(self) -> None:
        tab = self.query_one(TabbedContent).active
        if tab == "packets":
            self.packets.clear()
            self.pk_pending.clear()
            self.pk_view.reset(self, [])
            self.pk_rows = 0
        elif tab == "dlt":
            self.dlt_msgs.clear()
            self.dlt_view.reset(self, [])
        else:
            self.query_one("#feed", RichLog).clear()

    def action_termshark(self) -> None:
        tool = shutil.which("termshark") or shutil.which("tshark")
        if not tool:
            self.notify("termshark/tshark not installed (use the docker image: host/canxl-tools tui)",
                        severity="warning")
            return
        cmd = [os.path.join(HERE, "canxl-tools"), "capture"]
        if not os.path.exists(cmd[0]):
            cmd = [tool, "-r", self.args.pcap]
        with self.suspend():
            subprocess.run(cmd)

    def action_dltviewer(self) -> None:
        tool = os.path.join(HERE, "canxl-tools")
        if not shutil.which("dlt-viewer"):
            self.notify("dlt-viewer not installed (use the docker image) - or connect any DLT viewer to "
                        f"{self.qnx}:3490", severity="warning")
            return
        subprocess.Popen([tool, "dlt-viewer"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                         start_new_session=True)
        self.notify(f"dlt-viewer started, ECU QCXL at {self.qnx}:3490")

    @on(TabbedContent.TabActivated)
    def _tab_activated(self, ev: TabbedContent.TabActivated) -> None:
        table_id = {"dlt": "#dlt-table", "packets": "#pk-table"}.get(ev.pane.id or "")
        for view in (self.pk_view, self.dlt_view):
            if view.pane == ev.pane.id and view.dirty:
                view.rebuild(self)
        if table_id:
            table = self.query_one(table_id, DataTable)
            if table.row_count:
                table.move_cursor(row=table.row_count - 1, animate=False)

    # ------------------------------------------------------------ bus + DLT
    @guarded
    def _tick_bus(self) -> None:
        if self.bus:
            self._drain_bus()

    def _drain_bus(self) -> None:
        log = None
        for _ in range(200):
            try:
                data, _src = self.bus.sock.recvfrom(65535)
            except (BlockingIOError, OSError):
                break
            if len(data) > 4 and data[:4] == b"CXL2":
                try:
                    f = Frame.decode(memoryview(data)[4:])
                except ValueError:
                    continue
                log = log or self.query_one("#buslog", RichLog)
                t = Text(time.strftime("%H:%M:%S "))
                t.append(TYPE_LABEL.get(f.type, "?"), style=TYPE_STYLE.get(f.type, ""))
                t.append(" " + f.format(max_data=24))
                log.write(t)
        try:
            self.bus.keepalive()
        except OSError:
            pass

    def _on_dlt(self, msgs: list) -> None:
        """Dashboard data: consumer latency reports (LAT) and the real-time consumer's frame trace (FRM)."""
        feed = None
        updated = False
        for m in msgs:
            if m.ctid == "LAT":
                r = parse_lat(m.text)
                if r and r["name"] in self.p99_hist:
                    self.lat[r["name"]] = r
                    self.lat_seen[r["name"]] = time.monotonic()
                    self.p99_hist[r["name"]].append(r["p99"] if r["n"] else 0.0)
                    if r["name"] == "rt":
                        for i, k in enumerate(("cc", "fd", "xl")):
                            self.rx_counts[i] += r[k]
                    updated = True
            elif m.ctid == "FRM" and m.apid == "CRT" and len(m.args) >= 2:
                feed = feed or self.query_one("#feed", RichLog)
                hdr = str(m.args[1])
                lat = next((str(a).split("=", 1)[1] for a in m.args if str(a).startswith("latency_us=")), "")
                line = Text(f"{m.tmsp:10.4f} ", style="dim")
                kind = hdr[:2]
                line.append(f"{kind:2}", style={"CC": "bold cyan", "FD": "bold green", "XL": "bold magenta"}.get(kind, ""))
                line.append(" " + hdr[2:].strip() + " ")
                if lat:
                    line.append(f"{float(lat):7.1f} µs", style="green")
                data = next((a for a in m.args[2:] if isinstance(a, bytes)), b"")
                if data:
                    line.append("  " + data[:16].hex(" ") + (" …" if len(data) > 16 else ""), style="dim")
                feed.write(line)
        if updated:
            self._draw_dash()

    def _draw_dash(self) -> None:
        rt, app = self.lat.get("rt"), self.lat.get("app")
        if rt:
            rates = (rt["cc"], rt["fd"], rt["xl"])
            for cid, i in (("c-cc", 0), ("c-fd", 1), ("c-xl", 2)):
                self.query_one(f"#{cid}", Card).set(f"{self.rx_counts[i]:,}", f"{rates[i]:,} frames/s")
            self.query_one("#c-drop", Card).set(f"{rt['dev_drop']:,}", f"{rt['clients']} sessions on /dev/canxl0")
        for name, cid in (("rt", "c-rt"), ("app", "c-app")):
            r = self.lat.get(name)
            if not r:
                continue
            if r["n"]:
                self.query_one(f"#{cid}", Card).set(f"p99 {fmt_us(r['p99'])}",
                                                    f"p50 {fmt_us(r['p50'])}  max {fmt_us(r['max'])}  [{r['sched']}]")
            else:
                self.query_one(f"#{cid}", Card).set("—", f"no frames in the last second  [{r['sched']}]")
            self.query_one(f"#sp-{name}", Sparkline).data = list(self.p99_hist[name])
        self._draw_hist(rt, app)
        self._draw_flow()

    def _draw_hist(self, rt: dict | None, app: dict | None) -> None:
        hr = (rt or {}).get("hist") or [0] * 16
        ha = (app or {}).get("hist") or [0] * 16
        tr, ta = sum(hr) or 1, sum(ha) or 1
        used = [i for i in range(16) if hr[i] or ha[i]]
        first, last = (min(used), max(used)) if used else (2, 8)
        t = Text()
        t.append(f"{'':>6} {'rt ' + (rt or {}).get('sched', ''):<24} {'app ' + (app or {}).get('sched', ''):<24}\n",
                 style="bold")
        for i in range(max(0, first - 1), min(16, last + 2)):
            t.append(f"{HIST_LABELS[i]:>6} ", style="dim")
            for h, tot, style in ((hr, tr, "green"), (ha, ta, "yellow")):
                pct = 100.0 * h[i] / tot
                bar = "█" * max(1 if h[i] else 0, int(16 * h[i] / tot))
                t.append(f"{bar:<16}", style=style)
                t.append(f"{pct:5.1f}%  ", style="dim")
            t.append("\n")
        self.query_one("#hist", Static).update(t)

    def _draw_flow(self) -> None:
        rt, app = self.lat.get("rt", {}), self.lat.get("app", {})
        rate = sum(rt.get(k, 0) for k in ("cc", "fd", "xl"))
        t = Text()
        t.append(" host ", style="bold reverse")
        t.append(f" ─CXL2/udp {rate:,} fr/s─▶ ", style="magenta")
        t.append(" dev-canxl [30f] ", style="bold reverse magenta")
        t.append(" /dev/canxl0 ", style="dim")
        t.append("─┬▶ ", style="white")
        t.append(f" can-consumer rt [{rt.get('sched', '?')}] ", style="bold reverse green")
        t.append(f"  p99 {fmt_us(rt['p99'])}" if rt.get("n") else "", style="green")
        t.append("\n" + " " * 52 + "└▶ ", style="white")
        t.append(f" can-consumer app [{app.get('sched', '?')}] ", style="bold reverse yellow")
        t.append(f"  p99 {fmt_us(app['p99'])}" if app.get("n") else "", style="yellow")
        t.append("\n      QNX 8.0 resource manager · latency = driver RX timestamp → read() returned in the consumer, "
                 "measured on QNX", style="dim")
        self.query_one("#flow", Static).update(t)

    # ---------------------------------------------------------------- load
    @on(Switch.Changed, "#load-on")
    def _load_toggle(self, ev: Switch.Changed) -> None:
        self._set_load(ev.value)

    @work(thread=True, exclusive=True, group="load")
    def _set_load(self, on_: bool) -> None:
        if on_:
            if self.load_proc is None:
                self.load_proc = qnx_ssh.ssh_bg(self.qnx, "cxl-load -p 10r -d 600")
            msg = "CPU load on: one busy thread per CPU at 10r"
        else:
            if self.load_proc is not None:
                qnx_ssh.ssh(self.qnx, "slay -f -Q cxl-load", timeout=10)
                self.load_proc.wait(timeout=10)
                self.load_proc = None
            msg = "CPU load off"
        self.call_from_thread(self.notify, msg)

    # ---------------------------------------------------------------- send
    def _val(self, wid: str) -> str:
        return self.query_one(f"#{wid}", Input).value.strip()

    def _build_frame(self) -> Frame:
        typ = self.query_one("#f-type", Select).value
        cid = int(self._val("f-id") or "0", 0)
        data = parse_hex(self._val("f-data")) if self._val("f-data") else b""
        if not data and self._val("f-len"):
            n = int(self._val("f-len"), 0)
            data = bytes((i * 7 + 1) & 0xFF for i in range(n))
        eff = self.query_one("#f-eff", Switch).value
        if typ == "cc":
            return Frame.cc(cid, data[:8], eff=eff)
        if typ == "fd":
            from canxl_tools import fd_len_round
            n = fd_len_round(min(len(data), 64))
            return Frame.fd(cid, data[:n].ljust(n, b"\0"), eff=eff, brs=self.query_one("#f-brs", Switch).value)
        f = Frame.xl(cid, data or b"\0", sdt=int(self._val("f-sdt") or "1", 0),
                     vcid=int(self._val("f-vcid") or "0", 0), af=int(self._val("f-af") or "0", 0))
        if self.query_one("#f-sec", Switch).value:
            f.flags |= F_XL_SEC
        return f

    @on(Button.Pressed, "#b-send")
    def _send(self) -> None:
        log = self.query_one("#sendlog", RichLog)
        try:
            f = self._build_frame()
            f.validate()
            count = max(1, int(self._val("f-count") or "1"))
        except Exception as e:  # noqa: BLE001
            self.notify(f"invalid frame: {e}", severity="error")
            return
        for _ in range(count):
            self.bus.send(f)
        t = Text(time.strftime("%H:%M:%S "))
        t.append(f"bus ×{count} ", style="magenta")
        t.append(f.format(max_data=24))
        log.write(t)

    @on(Button.Pressed, "#b-burst")
    def _burst(self) -> None:
        from canxl_client import random_frame
        for _ in range(100):
            self.bus.send(random_frame([TYPE_CC, TYPE_FD, TYPE_XL], self.gen_rnd))
        self.query_one("#sendlog", RichLog).write(Text(time.strftime("%H:%M:%S ") + "random burst ×100 CC/FD/XL",
                                                       style="magenta"))

    @on(Switch.Changed, "#g-on")
    def _gen_toggle(self, ev: Switch.Changed) -> None:
        if self.gen_stop:
            self.gen_stop.set()
            self.gen_stop = None
            self.gen_timer = None
        if ev.value:
            try:
                rate = max(1.0, float(self._val("g-rate")))
            except ValueError:
                rate = 200.0
            self._gen_rate = rate
            self.gen_stop = threading.Event()
            self.gen_timer = True
            self._generator(rate, self.gen_stop)
            self.query_one("#sendlog", RichLog).write(Text(f"generator on: {rate:.0f} frames/s", style="yellow"))
        else:
            self.query_one("#sendlog", RichLog).write(Text(f"generator off ({self.gen_sent} frames)",
                                                           style="yellow"))

    @work(thread=True, group="generator")
    def _generator(self, rate: float, stop: threading.Event) -> None:
        """Evenly paced random CC/FD/XL traffic from its own thread (the UI loop would send in bursts)."""
        from canxl_client import random_frame
        interval = 1.0 / rate
        with VCanBus(self.qnx) as bus:
            t_next = time.perf_counter()
            while not stop.is_set() and not self._stop.is_set():
                bus.send(random_frame([TYPE_CC, TYPE_FD, TYPE_XL], self.gen_rnd))
                self.gen_sent += 1
                t_next += interval
                delay = t_next - time.perf_counter()
                if delay > 0:
                    stop.wait(delay)
                elif delay < -0.5:
                    t_next = time.perf_counter()  # fell far behind: do not catch up with a burst

    # -------------------------------------------------------------- packets
    def _pk_match(self, p) -> bool:
        flt = self.pk_filter
        if not flt:
            return True
        alias = {"vbus": "canxl-vbus", "can": "canxl"}
        neg = flt.startswith("!")
        flt = flt.lstrip("!")
        flt = alias.get(flt, flt)
        hay = f"{p.proto} {p.src} {p.dst} {p.info}".lower()
        return (flt not in hay) if neg else (flt in hay)

    def _pk_row(self, p) -> tuple:
        ts = p.ts - (self.pcap.t0 or p.ts)
        return (str(p.no), f"{ts:10.4f}", p.src, p.dst, Text(p.proto, style=PROTO_STYLE.get(p.proto, "")),
                str(p.length), p.info[:160])

    @work(thread=True, exclusive=True, group="pcap")
    def pcap_reader(self) -> None:
        """Read and decode the capture off the UI thread.

        The capture grows without limit (every Ethernet frame of the VM), so a large unread part is
        skipped by seeking over it: at start-up, after a pause, or if decoding falls behind.
        """
        while not self._stop.is_set():
            if self.pk_paused:
                self._stop.wait(0.3)
                continue
            try:
                self.pcap.skip_backlog(keep=MAX_ROWS)
                new = self.pcap.poll(limit=500)
            except (OSError, struct.error, ValueError):
                new = []
            if new:
                if new[0].no <= self.pk_last_no:
                    self.pk_pending.append(None)      # capture restarted: UI clears the view
                self.pk_last_no = new[-1].no
                self.pk_pending.extend(new)
            else:
                self._stop.wait(0.2)

    @guarded
    def _tick_pcap(self) -> None:
        if self.pk_paused or not self.pk_pending:
            return
        new = []
        while self.pk_pending:
            try:
                p = self.pk_pending.popleft()
            except IndexError:
                break
            if p is None:                      # new capture file
                new.clear()
                self.packets.clear()
                self.pk_view.reset(self, [])
                continue
            new.append(p)
        self.packets.extend(new)
        self.pk_view.push([(self._pk_row(p), str(p.no)) for p in new if self._pk_match(p)])

    def _pk_rebuild(self) -> None:
        self.pk_view.reset(self, [(self._pk_row(p), str(p.no)) for p in self.packets if self._pk_match(p)])

    @on(Input.Changed, "#pk-filter")
    def _pk_filter_changed(self, ev: Input.Changed) -> None:
        self.pk_filter = ev.value.strip().lower()
        self._pk_rebuild()

    @on(DataTable.RowHighlighted, "#pk-table")
    def _pk_selected(self, ev: DataTable.RowHighlighted) -> None:
        if ev.row_key is None or ev.row_key.value is None:
            return
        no = int(ev.row_key.value)
        pkt = next((p for p in reversed(self.packets) if p.no == no), None)
        if not pkt:
            return
        tree = self.query_one("#pk-tree", Tree)
        tree.clear()
        tree.root.set_label(Text(f"#{pkt.no} {pkt.proto}  {pkt.length} bytes", style="bold"))
        stack = [tree.root]
        for depth, text in pkt.tree:
            parent = stack[min(depth, len(stack) - 1)]
            node = parent.add(text, expand=True)
            del stack[depth + 1:]
            stack.append(node)
        tree.root.expand_all()
        self.query_one("#pk-hex", Static).update(Text(hexdump(pkt.raw[:1024]), style="dim"))

    # ------------------------------------------------------------------ DLT
    @guarded
    def _tick_dlt(self) -> None:
        if not self.dlt.sock:
            if time.monotonic() > self._dlt_retry:
                self._dlt_retry = time.monotonic() + 3.0
                self.dlt.connect(timeout=0.3)
            return
        msgs = self.dlt.poll()
        if not msgs:
            return
        self._on_dlt(msgs)
        self.dlt_msgs.extend(msgs)
        self.dlt_view.push([(self._dlt_row(m), None) for m in msgs[-MAX_ROWS:] if self._dlt_match(m)])

    def _dlt_match(self, m) -> bool:
        if m.level and m.level > self.dlt_min_level:
            return False
        if self.dlt_filter:
            return self.dlt_filter in f"{m.apid} {m.ctid} {m.level_name} {m.text}".lower()
        return True

    @staticmethod
    def _dlt_row(m) -> tuple:
        return (f"{m.tmsp:10.4f}", m.ecu, m.apid, m.ctid, Text(m.level_name, style=LEVEL_STYLE.get(m.level_name, "")),
                m.text[:200])

    def _dlt_refilter(self) -> None:
        self.dlt_view.reset(self, [(self._dlt_row(m), None) for m in self.dlt_msgs if self._dlt_match(m)])

    @on(Input.Changed, "#dlt-filter")
    def _dlt_filter_changed(self, ev: Input.Changed) -> None:
        self.dlt_filter = ev.value.strip().lower()
        self._dlt_refilter()

    @on(Select.Changed, "#dlt-level")
    def _dlt_level_changed(self, ev: Select.Changed) -> None:
        self.dlt_min_level = int(ev.value)
        self._dlt_refilter()

    # -------------------------------------------------------------- status
    @guarded
    def _tick_status(self) -> None:
        now = time.monotonic()
        t = Text()
        live = [n for n, _, _ in CONSUMERS if now - self.lat_seen.get(n, -99) < 3.0]
        t.append("● " if live else "○ ", style="bold green" if live else "bold red")
        t.append(f"QNX {self.qnx}  ")
        for name, _, style in CONSUMERS:
            ok = name in live
            r = self.lat.get(name, {})
            t.append(f"{name} {r.get('sched', '')} ", style=style if ok else "dim")
            t.append("● " if ok else "○ ", style="green" if ok else "red")
        if self.load_proc is not None:
            t.append("│ CPU load ON ", style="bold red")
        t.append("│ DLT ", style="dim")
        t.append("● " if self.dlt.sock else "○ ", style="green" if self.dlt.sock else "red")
        t.append(f"{self.dlt.received:,} ", style="dim")
        t.append("│ pcap ", style="dim")
        ok = self.pcap.available
        t.append("● " if ok else "○ ", style="green" if ok else "red")
        t.append(f"{self.pcap.no:,} pkts" + (" (paused)" if self.pk_paused else ""), style="dim")
        if self.gen_timer:
            t.append(f" │ generator {self._gen_rate:.0f}/s", style="yellow")
        self.query_one("#status", Static).update(t)

    # -------------------------------------------------------------- latency
    def _load_saved_bench(self) -> None:
        import json
        for path in (os.path.join(REPO, "docs", "latency-results.json"), os.path.join(REPO, "build", "latency.json")):
            if os.path.exists(path):
                try:
                    data = json.load(open(path))
                    self._show_bench(data["results"], source=os.path.relpath(path, REPO))
                except Exception:  # noqa: BLE001
                    pass
                return

    def _show_bench(self, results: list, source: str = "") -> None:
        table = self.query_one("#lat-table", DataTable)
        table.clear()
        for r in results:
            lt = r["lat_us"]
            bad = lt["p99"] > 1000
            table.add_row(r["scenario"], r["sched"], r["load"], fmt_us(lt["p50"]),
                          Text(fmt_us(lt["p99"]), style="bold red" if bad else "bold green"),
                          fmt_us(lt["p999"]), fmt_us(lt["max"]), f"{r['received']}/{r['frames']}")
        import math
        t = Text()
        top = max((r["lat_us"]["p99"] for r in results), default=1)
        for r in results:
            v = r["lat_us"]["p99"]
            w = max(1, int(50 * math.log10(max(v, 1.0)) / math.log10(max(top, 100.0))))
            style = "red" if v > 1000 else "green"
            t.append(f"{r['scenario'][:62]:<62} ", style="dim")
            t.append("█" * w, style=style)
            t.append(f" {fmt_us(v)}\n", style="bold " + style)
        if source:
            t.append(f"\n(results from {source})", style="dim")
        self.query_one("#lat-chart", Static).update(t)

    @on(Button.Pressed, "#b-bench")
    def _bench_pressed(self) -> None:
        if self.bench_running:
            return
        self.bench_running = True
        self.query_one("#b-bench", Button).disabled = True
        if self.gen_stop:  # other traffic would mix into the measurement
            self.query_one("#g-on", Switch).value = False   # -> _gen_toggle stops the generator
            self.query_one("#lat-log", RichLog).write("[yellow]generator stopped for the benchmark[/yellow]")
        self.run_bench()

    @work(thread=True, group="bench")
    def run_bench(self) -> None:
        import contextlib
        import io
        import json

        import latency_bench as lb
        log = self.query_one("#lat-log", RichLog)
        a = Namespace(qnx=self.qnx, rate=1000.0, seconds=4.0)
        results = []
        from canxl_tools import qnx
        if self.load_proc is not None:
            self.call_from_thread(self.query_one("#load-on", Switch).__setattr__, "value", False)
            time.sleep(2.0)
        try:
            qnx.consumers(self.qnx, start=False)
            for label, load in lb.LOADS:
                self.call_from_thread(log.write, f"[bold]▶ {label}[/bold]")
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    rs = lb.run_load(a, label, load)
                results.extend(rs)
                if rs and rs[0].get("foreign"):
                    self.call_from_thread(log.write, f"[yellow]   {rs[0]['foreign']} frames from other senders were "
                                                     "on the bus; the statistics include them[/yellow]")
                for r in rs:
                    lt = r["lat_us"]
                    self.call_from_thread(log.write, f"   {r['consumer']:3} {r['sched']:>4}: p50 {fmt_us(lt['p50'])}  "
                                                     f"p99 {fmt_us(lt['p99'])}  max {fmt_us(lt['max'])}  "
                                                     f"({r['received']}/{r['frames']} frames)")
                self.call_from_thread(self._show_bench, list(results))
            os.makedirs(os.path.join(REPO, "build"), exist_ok=True)
            with open(os.path.join(REPO, "build", "latency.json"), "w") as f:
                json.dump({"rate": a.rate, "seconds": a.seconds, "results": results}, f, indent=2)
            self.call_from_thread(log.write, "[green]done - saved build/latency.json[/green]")
        except Exception as e:  # noqa: BLE001
            self.call_from_thread(log.write, f"[red]benchmark failed: {e}[/red]")
        finally:
            try:
                qnx.consumers(self.qnx, start=True)
            except Exception:  # noqa: BLE001
                pass
            self.call_from_thread(self._bench_done)

    def _bench_done(self) -> None:
        self.bench_running = False
        self.query_one("#b-bench", Button).disabled = False

    def on_unmount(self) -> None:
        self._stop.set()
        if self.load_proc is not None:  # never leave the load running on QNX
            try:
                qnx_ssh.ssh(self.qnx, "slay -f -Q cxl-load", timeout=5)
            except Exception:  # noqa: BLE001
                pass
        try:
            if self.bus:
                self.bus.close()
        except Exception:  # noqa: BLE001
            pass
        self.dlt.close()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--qnx", default=os.environ.get("CANXL_QNX", DEFAULT_QNX_IP))
    ap.add_argument("--pcap", default=os.environ.get("CANXL_PCAP",
                                                     os.path.join(REPO, "image", "vm", "output", "canxl.pcap")))
    ap.add_argument("--stopped", action="store_true",
                    help="start with the traffic generator off (default: on, 200 frames/s)")
    ap.add_argument("--control", help="FIFO with JSON UI steps, one per line (used to record the demo video)")
    a = ap.parse_args()
    CanxlTui(a).run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
