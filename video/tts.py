#!/usr/bin/env python3
"""Synthesize the narration (video/narration.json) with Piper; print each clip's length."""
import json
import os
import subprocess
import sys
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "build", "video")
VOICE = "/opt/piper-voices/en_US-ljspeech-high.onnx"


def main() -> int:
    os.makedirs(OUT, exist_ok=True)
    lengths = {}
    for s in json.load(open(os.path.join(HERE, "narration.json"))):
        wav = os.path.join(OUT, f"n_{s['id']}.wav")
        subprocess.run(["piper", "-m", VOICE, "--length_scale", "0.95", "--sentence_silence", "0.25", "-f", wav],
                       input=s["speech"].encode(), check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with wave.open(wav) as w:
            lengths[s["id"]] = round(w.getnframes() / w.getframerate(), 2)
        print(f"{s['id']:10} {lengths[s['id']]:5.1f} s")
    print(f"total      {sum(lengths.values()):5.1f} s")
    json.dump(lengths, open(os.path.join(OUT, "lengths.json"), "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
