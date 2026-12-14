#!/usr/bin/env bash
# Produce the demo video (build/video/canxl-demo.mp4) from the running lab, end to end:
#   narration (Piper TTS) -> cards -> live recording on a virtual display -> edit + subtitles.
# Needs: the lab running (host/canxl-tools lab up) and the canxl-host image (docker/build.sh).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
docker image inspect canxl-video >/dev/null 2>&1 || docker build -f docker/Dockerfile.video -t canxl-video .
run() { docker run --rm -u ubuntu -e HOME=/tmp/vhome -v "$ROOT:$ROOT" -w "$ROOT" "$@"; }
run canxl-video python3 video/tts.py
run canxl-video python3 video/cards.py
run --name canxl-rec --network container:canxl-lab canxl-video python3 -u video/record.py
run canxl-video python3 video/edit.py
