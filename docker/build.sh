#!/bin/bash
# Build the host-tools image (TUI, tshark/termshark, dlt-viewer, QEMU for lab mode).
#   docker/build.sh [extra docker build args]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${CANXL_IMAGE:-canxl-host:latest}
exec docker build -f "$ROOT/docker/Dockerfile" -t "$IMAGE" "$@" "$ROOT"
