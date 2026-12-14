#!/usr/bin/env python3
"""Assemble the demo video: cards + recorded scenes cut to the narration, voice, subtitles.

Inputs in build/video: raw.mkv + scenes.json (video/record.py), n_*.wav + lengths.json
(video/tts.py), card_*.png (video/cards.py). Output: build/video/canxl-demo.mp4.
"""
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "build", "video")
PAD = 1.0          # seconds of picture after each narration clip
LEAD = 0.4         # narration starts this long after its scene
BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
RECORDED = ["qnx", "dashboard", "load", "send", "packets", "dlt", "e2e", "latency", "kill"]


def ass_time(t: float) -> str:
    h, rem = divmod(t, 3600)
    m, s = divmod(rem, 60)
    return f"{int(h)}:{int(m):02d}:{s:05.2f}"


def subtitle_chunks(text: str, start: float, dur: float) -> list[tuple[float, float, str]]:
    """Split a narration text into sentence-sized captions timed by character count."""
    parts = [p.strip() for p in re.split(r"(?<=[.!?:])\s+", text) if p.strip()]
    chunks: list[str] = []
    for p in parts:                                   # keep captions short enough for two lines
        while len(p) > 110:
            cut = p.rfind(",", 0, 110)
            cut = cut if cut > 40 else p.rfind(" ", 0, 100)
            chunks.append(p[:cut + 1].strip())
            p = p[cut + 1:].strip()
        chunks.append(p)
    total = sum(len(c) for c in chunks)
    out, t = [], start
    for c in chunks:
        d = dur * len(c) / total
        out.append((t, t + d, c))
        t += d
    return out


def main() -> int:
    lengths = json.load(open(os.path.join(OUT, "lengths.json")))
    marks = json.load(open(os.path.join(OUT, "scenes.json")))
    texts = {s["id"]: s["text"] for s in json.load(open(os.path.join(HERE, "narration.json")))}

    # timeline: (scene id, kind, source, duration)
    title_total = lengths["title"] + LEAD + PAD
    segs = [("title", "card", "card_title.png", 6.0),
            ("arch", "card", "card_arch.png", title_total - 6.0)]
    for sc in RECORDED:
        dur = lengths[sc] + LEAD + PAD
        start = max(0.0, marks[sc] - 0.2)
        span = (marks["e2e_end"] - marks["e2e"]) if sc == "e2e" else dur
        segs.append((sc, "rec", (start, span), dur))
    segs.append(("end", "card", "card_end.png", lengths["end"] + LEAD + PAD))
    segs.append(("build", "card", "card_build.png", lengths["build"] + LEAD + PAD + 1.5))

    args = ["ffmpeg", "-loglevel", "error", "-y", "-i", os.path.join(OUT, "raw.mkv")]
    filters, vlabels = [], []
    n_in = 1
    for i, (sc, kind, src, dur) in enumerate(segs):
        if kind == "card":
            args += ["-loop", "1", "-framerate", "30", "-t", f"{dur:.3f}", "-i", os.path.join(OUT, src)]
            filters.append(f"[{n_in}:v]scale=1920:1080,setsar=1,fps=30,format=yuv420p[v{i}]")
            n_in += 1
        else:
            start, span = src
            speed = span / dur
            f = (f"[0:v]trim=start={start:.3f}:duration={span:.3f},setpts=(PTS-STARTPTS)/{speed:.4f},"
                 f"fps=30,format=yuv420p")
            if speed > 1.05:
                f += (f",drawtext=fontfile={BOLD}:text='▶▶ {speed:.1f}× speed':x=w-tw-40:y=30:fontsize=40:"
                      "fontcolor=white:box=1:boxcolor=0x1a1b26@0.85:boxborderw=14")
            filters.append(f + f"[v{i}]")
        vlabels.append(f"[v{i}]")

    # scene start times in the output
    t, starts = 0.0, {}
    for sc, _k, _s, dur in segs:
        starts.setdefault("title" if sc == "arch" else sc, t)
        t += dur
    total = t

    audio_ids = ["title"] + RECORDED + ["end", "build"]
    a_labels = []
    for j, sc in enumerate(audio_ids):
        args += ["-i", os.path.join(OUT, f"n_{sc}.wav")]
        ms = int((starts[sc] + LEAD) * 1000)
        filters.append(f"[{n_in}:a]aresample=48000,adelay={ms}|{ms}[a{j}]")
        a_labels.append(f"[a{j}]")
        n_in += 1

    # subtitles
    ass = os.path.join(OUT, "subs.ass")
    with open(ass, "w", encoding="utf-8") as f:
        f.write("[Script Info]\nScriptType: v4.00+\nPlayResX: 1920\nPlayResY: 1080\n\n[V4+ Styles]\n"
                "Format: Name, Fontname, Fontsize, PrimaryColour, OutlineColour, BackColour, Bold, "
                "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV\n"
                "Style: Default,DejaVu Sans,40,&H00FFFFFF,&H00000000,&H40261B1A,0,3,12,0,2,180,180,48\n\n"
                "[Events]\nFormat: Layer, Start, End, Style, Text\n")
        for sc in audio_ids:
            for a, b, c in subtitle_chunks(texts[sc], starts[sc] + LEAD, lengths[sc]):
                f.write(f"Dialogue: 0,{ass_time(a)},{ass_time(b)},Default,{c}\n")

    filters.append("".join(vlabels) + f"concat=n={len(segs)}:v=1:a=0,"
                   f"subtitles={ass},fade=t=in:d=0.6,fade=t=out:st={total - 0.8:.2f}:d=0.8[vout]")
    filters.append("".join(a_labels) + f"amix=inputs={len(a_labels)}:normalize=0:duration=longest,"
                   f"apad,atrim=0:{total:.3f},loudnorm=I=-16:TP=-1.5:LRA=11[aout]")
    out = os.path.join(OUT, "canxl-demo.mp4")
    args += ["-filter_complex", ";".join(filters), "-map", "[vout]", "-map", "[aout]",
             "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-c:a", "aac", "-b:a", "160k",
             "-ar", "48000", "-movflags", "+faststart", out]
    subprocess.run(args, check=True)
    print(f"{out}: {total:.1f} s")
    for sc in audio_ids:
        print(f"  {starts[sc]:6.1f}  {sc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
