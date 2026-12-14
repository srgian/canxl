#!/usr/bin/env python3
"""Render the still cards of the demo video (title, architecture, end) as 1920x1080 PNGs."""
import os
import re
import sys

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "video")
W, H = 1920, 1080
BG, FG, DIM, ACC, ACC2, GOOD = "#1a1b26", "#c0caf5", "#7f88b5", "#7aa2f7", "#bb9af7", "#9ece6a"
SANS = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
SANS_B = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
MONO = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"


def font(path, size):
    return ImageFont.truetype(path, size)


def centered(d, y, text, f, fill):
    w = d.textlength(text, font=f)
    d.text(((W - w) / 2, y), text, font=f, fill=fill)


def title():
    im = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(im)
    d.rectangle([0, H - 12, W, H], fill=ACC)
    centered(d, 300, "canxl", font(SANS_B, 150), FG)
    centered(d, 500, "A real-time CAN XL stack for QNX 8.0", font(SANS, 54), ACC)
    centered(d, 600, "classic CAN · CAN FD · 2048-byte CAN XL  →  real-time applications", font(SANS, 38), DIM)
    centered(d, 820, "QNX SDP 8.0 · QEMU/KVM · resource manager · SCHED_FIFO · SLM · DLT", font(SANS, 32), DIM)
    im.save(os.path.join(OUT, "card_title.png"))


def architecture():
    readme = open(os.path.join(ROOT, "README.md"), encoding="utf-8").read()
    m = re.search(r"```\n( host / container.*?)```", readme, re.S)
    lines = m.group(1).rstrip("\n").split("\n")
    im = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(im)
    centered(d, 90, "Architecture", font(SANS_B, 60), FG)
    size = 26
    f = font(MONO, size)
    while max(d.textlength(line, font=f) for line in lines) > W - 120:
        size -= 1
        f = font(MONO, size)
    width = max(d.textlength(line, font=f) for line in lines)
    x0, y = (W - width) / 2, 260
    for i, line in enumerate(lines):
        color = DIM if i == 1 else (ACC if i == 0 else FG)
        d.text((x0, y), line, font=f, fill=color)
        y += size * 1.55
    centered(d, H - 150, "every arrow is real traffic you will see in this video", font(SANS, 30), DIM)
    im.save(os.path.join(OUT, "card_arch.png"))


def end():
    im = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(im)
    d.rectangle([0, H - 12, W, H], fill=ACC)
    centered(d, 120, "What's next", font(SANS_B, 70), FG)
    rows = [
        ("done", GOOD, "QNX 8.0 in QEMU/KVM: CAN CC / FD / XL, latency measured end to end"),
        ("1", ACC, "Raspberry Pi 5 + SPI CAN FD board: CAN CC/FD on real hardware"),
        ("2", ACC, "CAN XL controller + SIC XL transceiver, behind the same driver interface"),
        ("3", ACC2, "CAN XL bus tap for test engineers: listen-only, DLT + pcap"),
        ("4", ACC2, "Signal decoding from DBC/ARXML, AUTOSAR E2E, CANsec"),
    ]
    f, fb = font(SANS, 40), font(SANS_B, 40)
    y = 300
    for tag, color, text in rows:
        d.rounded_rectangle([250, y - 6, 400, y + 52], radius=12, outline=color, width=3)
        tw = d.textlength(tag, font=fb)
        d.text((325 - tw / 2, y), tag, font=fb, fill=color)
        d.text((440, y), text, font=f, fill=FG)
        y += 100
    centered(d, 860, "Open source, MIT licence · github.com/srgian/canxl", font(SANS, 36), DIM)
    im.save(os.path.join(OUT, "card_end.png"))


def build():
    im = Image.new("RGB", (W, H), BG)
    d = ImageDraw.Draw(im)
    d.rectangle([0, H - 12, W, H], fill=ACC)
    centered(d, 90, "Build and run it yourself", font(SANS_B, 66), FG)
    steps = [
        ("1", "QNX SDP 8.0 (free via QNX Everywhere) + toolchain",
         ["source ~/qnx800/qnxsdp-env.sh", "make image        # qcc -Vgcc_ntox86_64 + mkqnximage → QEMU image"]),
        ("2", "Boot QNX in QEMU/KVM with every host tool, in Docker (no sudo)",
         ["docker/build.sh && host/canxl-tools lab up"]),
        ("3", "Use it",
         ["host/canxl-tools tui    |  e2e  |  bench  |  dlt-viewer  |  capture"]),
    ]
    f, fm, fb = font(SANS, 38), font(MONO, 34), font(SANS_B, 40)
    y = 240
    for tag, label, cmds in steps:
        d.rounded_rectangle([170, y - 4, 240, y + 52], radius=12, outline=ACC, width=3)
        tw = d.textlength(tag, font=fb)
        d.text((205 - tw / 2, y), tag, font=fb, fill=ACC)
        d.text((280, y + 2), label, font=f, fill=FG)
        y += 66
        box_h = 20 + 50 * len(cmds)
        d.rounded_rectangle([280, y, W - 170, y + box_h], radius=10, fill="#15161e")
        for i, c in enumerate(cmds):
            d.text((310, y + 14 + 50 * i), "$ " + c, font=fm, fill=GOOD)
        y += box_h + 40
    centered(d, 860, "github.com/srgian/canxl · full instructions in docs/SETUP.md · MIT licence",
             font(SANS, 32), DIM)
    im.save(os.path.join(OUT, "card_build.png"))


if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    title()
    architecture()
    end()
    build()
    print("cards written to", OUT)
