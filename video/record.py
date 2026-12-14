#!/usr/bin/env python3
"""Record the live part of the demo video on a virtual X display.

Runs in the canxl-video image with the lab's network (docker run --network container:canxl-lab).
Real windows (xfce4-terminal with the TUI, a shell, dlt-viewer) are driven by xdotool and by the
TUI's --control FIFO; ffmpeg records the display. Scene start times go to scenes.json, and
video/edit.py cuts each scene to the length of its narration.
"""
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
OUT = os.path.join(ROOT, "build", "video")
DISPLAY = ":99"
QNX = os.environ.get("CANXL_QNX", "192.168.122.50")
FIFO = os.path.join(OUT, "tui.ctl")
LEN = json.load(open(os.path.join(OUT, "lengths.json")))
ENV = dict(os.environ, DISPLAY=DISPLAY, TERM="xterm-256color", COLORTERM="truecolor")
procs: list[subprocess.Popen] = []
marks: dict[str, float] = {}
t_rec = 0.0


def sh(*cmd, check=False, **kw):
    return subprocess.run(list(cmd), env=ENV, check=check, capture_output=True, text=True, **kw)


def bg(*cmd, **kw):
    p = subprocess.Popen(list(cmd), env=ENV, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **kw)
    procs.append(p)
    return p


def wid_of(pid: int, timeout=20.0) -> str:
    deadline = time.time() + timeout
    while time.time() < deadline:
        r = sh("xdotool", "search", "--onlyvisible", "--pid", str(pid))
        if r.stdout.strip():
            return r.stdout.split()[-1]
        time.sleep(0.3)
    raise RuntimeError(f"no window for pid {pid}")


def activate(wid: str):
    sh("xdotool", "windowactivate", "--sync", wid)
    sh("xdotool", "windowraise", wid)
    time.sleep(0.3)


def type_text(text: str, delay_ms=45):
    sh("xdotool", "type", "--delay", str(delay_ms), text)


def key(*keys):
    sh("xdotool", "key", *keys)


_ctl = None


def tui(step: dict):
    """Send one UI step. One writer stays open for the whole session: reopening the FIFO per step
    can lose a step when it races with the reader seeing end-of-file."""
    global _ctl
    if _ctl is None:
        for _ in range(100):
            try:
                _ctl = os.fdopen(os.open(FIFO, os.O_WRONLY | os.O_NONBLOCK), "w")
                break
            except OSError:            # ENXIO: the TUI has not opened its end yet
                time.sleep(0.1)
        else:
            raise RuntimeError("the TUI is not reading its control FIFO (crashed?)")
    _ctl.write(json.dumps(step) + "\n")
    _ctl.flush()


def mark(scene: str):
    marks[scene] = time.monotonic() - t_rec
    print(f"{marks[scene]:7.2f}  {scene}", flush=True)


def hold(scene: str, extra=1.5):
    """Wait until the scene has run for its narration length plus a margin."""
    end = t_rec + marks[scene] + LEN[scene] + extra
    while time.monotonic() < end:
        time.sleep(0.05)


def terminal(name: str, cmd: list[str], geometry=None, fullscreen=True, size=12) -> str:
    args = ["xfce4-terminal", "--disable-server", "--hide-menubar", "--hide-toolbar", "--hide-scrollbar",
            f"--title={name}", f"--font=JetBrains Mono {size}", f"--working-directory={ROOT}"]
    if fullscreen:
        args.append("--fullscreen")
    if geometry:
        args.append(f"--geometry={geometry}")
    p = bg(*args, "-x", *cmd)
    return wid_of(p.pid)


def setup_home():
    home = os.environ["HOME"]
    os.makedirs(f"{home}/.dlt/config", exist_ok=True)
    with open(f"{home}/.dlt/config/config.ini", "w") as f:
        f.write("[startup]\nautoConnect=1\n")
    term = f"{home}/.config/xfce4/terminal"
    os.makedirs(term, exist_ok=True)
    with open(f"{term}/terminalrc", "w") as f:
        f.write("[Configuration]\nColorBackground=#1a1b26\nColorForeground=#c0caf5\nColorCursor=#c0caf5\n"
                "ColorPalette=#15161e;#f7768e;#9ece6a;#e0af68;#7aa2f7;#bb9af7;#7dcfff;#a9b1d6;"
                "#414868;#f7768e;#9ece6a;#e0af68;#7aa2f7;#bb9af7;#7dcfff;#c0caf5\n"
                "MiscCursorBlinks=FALSE\nMiscBordersDefault=FALSE\nScrollingBar=TERMINAL_SCROLLBAR_NONE\n"
                "MiscMenubarDefault=FALSE\nMiscToolbarDefault=FALSE\nMiscConfirmClose=FALSE\n"
                "TitleMode=TERMINAL_TITLE_HIDE\n")
    with open(f"{home}/.bashrc", "w") as f:
        f.write(f"cd {ROOT}\nPS1='\\[\\e[1;34m\\]canxl\\[\\e[0m\\] \\$ '\nexport CANXL_QNX={QNX}\n"
                )


def wait_e2e(limit=150.0):
    """Wait until the e2e test started in the shell window has exited."""
    t0 = time.time()
    seen = False
    while time.time() - t0 < limit:
        time.sleep(0.5)
        running = sh("pgrep", "-f", "e2e_test.py").returncode == 0
        if running:
            seen = True
        elif seen or time.time() - t0 > 20:
            time.sleep(2.5)
            return
    print("e2e did not finish in time", flush=True)


def main() -> int:
    global t_rec
    os.makedirs(OUT, exist_ok=True)
    setup_home()
    if os.path.exists(FIFO):
        os.unlink(FIFO)
    os.mkfifo(FIFO)

    bg("Xvfb", DISPLAY, "-screen", "0", "1920x1080x24", "-nolisten", "tcp")
    time.sleep(1.5)
    bg("openbox")
    time.sleep(1.0)

    # stack counters from zero, image defaults (30f, DLT trace on)
    print(sh(os.path.join(ROOT, "host", "canxl-tools"), "ssh",
             "/system/etc/startup/canxl-start.sh restart", timeout=60).stdout.strip())

    p = bg(os.path.join(ROOT, "host", "canxl-tools"), "dlt-viewer")
    w_dlt = wid_of(p.pid, timeout=30)
    sh("wmctrl", "-i", "-r", w_dlt, "-b", "add,maximized_vert,maximized_horz")
    w_kill = terminal("kill", ["bash"], geometry="80x8+860+700", fullscreen=False, size=15)
    w_sh = terminal("shell", ["bash"], size=16)
    w_tui = terminal("tui", ["python3", os.path.join(ROOT, "host", "canxl_tui.py"), "--qnx", QNX, "--stopped",
                             "--control", FIFO])
    time.sleep(6)                      # TUI connects, subscribes, loads saved benchmark results
    tui({"do": "tab", "value": "dash"})
    activate(w_sh)
    key("ctrl+l")
    time.sleep(1)

    rec = subprocess.Popen(["ffmpeg", "-loglevel", "error", "-y", "-f", "x11grab", "-video_size", "1920x1080",
                            "-framerate", "30", "-draw_mouse", "0", "-i", DISPLAY, "-c:v", "libx264",
                            "-preset", "ultrafast", "-crf", "16", "-pix_fmt", "yuv420p",
                            os.path.join(OUT, "raw.mkv")], env=ENV, stdin=subprocess.PIPE)
    t_rec = time.monotonic()
    time.sleep(1.0)

    # 1. QNX: processes, priorities, SLM components
    mark("qnx")
    type_text("host/canxl-tools ssh 'uname -sr; pidin -f anpl | grep -E \"dev-canxl|can-consumer|dlt-lite\"; "
              "slmctl \"active -v\" | grep canxl'")
    key("Return")
    hold("qnx")

    # 2. dashboard: generator on, both consumers in microseconds
    activate(w_tui)
    mark("dashboard")
    tui({"do": "tab", "value": "send"})
    time.sleep(1.2)
    tui({"do": "set", "id": "g-rate", "value": "200"})
    time.sleep(0.6)
    tui({"do": "set", "id": "g-on", "value": True})
    time.sleep(2.0)
    tui({"do": "tab", "value": "dash"})
    hold("dashboard")

    # 3. CPU load on QNX: the 10r consumer falls behind, the 30f one does not
    mark("load")
    tui({"do": "set", "id": "load-on", "value": True})
    hold("load", extra=3.0)
    tui({"do": "set", "id": "load-on", "value": False})
    time.sleep(2.0)

    # 4. a 2048-byte XL frame composed by hand
    mark("send")
    tui({"do": "tab", "value": "send"})
    time.sleep(0.6)
    tui({"do": "set", "id": "f-type", "value": "xl"})
    tui({"do": "set", "id": "f-data", "value": ""})
    tui({"do": "type", "id": "f-len", "value": "2048"})
    time.sleep(0.6)
    tui({"do": "type", "id": "f-vcid", "value": "2"})
    time.sleep(1.0)
    tui({"do": "press", "id": "b-send"})
    hold("send")

    # 5. packets: a CAN XL frame decoded
    mark("packets")
    tui({"do": "tab", "value": "packets"})
    time.sleep(0.8)
    tui({"do": "type", "id": "pk-filter", "value": "xl"})
    time.sleep(1.6)
    tui({"do": "action", "value": "pause"})
    time.sleep(0.3)
    tui({"do": "last", "id": "pk-table"})
    hold("packets")

    # 6. dlt-viewer, live
    mark("dlt")
    activate(w_dlt)
    hold("dlt", extra=1.0)
    tui({"do": "set", "id": "g-on", "value": False})   # e2e needs a quiet bus
    tui({"do": "action", "value": "pause"})            # resume the packet view
    tui({"do": "set", "id": "pk-filter", "value": ""})

    # 7. end-to-end test (runs ~40 s; edit.py speeds it up)
    activate(w_sh)
    key("ctrl+l")
    time.sleep(0.4)
    mark("e2e")
    type_text("host/canxl-tools e2e", delay_ms=35)
    key("Return")
    wait_e2e()
    marks["e2e_end"] = time.monotonic() - t_rec

    # 8. latency results
    activate(w_tui)
    key("5")                            # a real keypress: the Latency tab binding
    tui({"do": "tab", "value": "latency"})
    mark("latency")
    hold("latency", extra=0.5)

    # 9. kill the driver while traffic flows
    tui({"do": "set", "id": "g-on", "value": True})
    tui({"do": "tab", "value": "dash"})
    time.sleep(3.0)
    mark("kill")
    activate(w_kill)
    type_text("host/canxl-tools ssh 'slay -s KILL dev-canxl; sleep 1; pidin -f anpl | grep -E \"dev-canxl|can-con\"'",
              delay_ms=30)
    key("Return")
    hold("kill", extra=2.5)
    tui({"do": "set", "id": "g-on", "value": False})
    time.sleep(0.5)

    rec.communicate(b"q")
    json.dump(marks, open(os.path.join(OUT, "scenes.json"), "w"), indent=1)
    print("recorded", os.path.join(OUT, "raw.mkv"))
    for p in reversed(procs):
        p.terminate()
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
