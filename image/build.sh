#!/bin/bash
# Build the headless QNX 8.0 x86_64 QEMU image with the CAN XL stack.
#
#   image/build.sh            build binaries + image into image/vm/output
#   QNX_SDP=/path/to/qnx800 image/build.sh
#
# Image settings: static IP 192.168.122.50 on the libvirt NAT bridge virbr0,
# root login over ssh with the key in image/ssh/id_ed25519.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=$ROOT/image/vm
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
IP=${CANXL_QNX:-192.168.122.50}
ARCH=x86_64

if [ -z "${QNX_HOST:-}" ]; then
    # shellcheck disable=SC1091
    source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
fi

make -C "$ROOT" ARCH=$ARCH

# dedicated ssh key for root login on the target
if [ ! -f "$ROOT/image/ssh/id_ed25519" ]; then
    mkdir -p "$ROOT/image/ssh"
    ssh-keygen -q -t ed25519 -N '' -C canxl-qnx -f "$ROOT/image/ssh/id_ed25519"
fi

mkdir -p "$VM/local/snippets"
for f in "$ROOT"/image/snippets/*; do
    sed -e "s|@ROOT@|$ROOT|g" -e "s|@BUILD@|$ROOT/build/$ARCH|g" "$f" > "$VM/local/snippets/$(basename "$f")"
done

cd "$VM"
mkqnximage --noprompt --force \
    --type=qemu \
    --arch=$ARCH \
    --graphics=no \
    --hostname=qnx-canxl \
    --ip="$IP" \
    --cpu=2 \
    --ram=1G \
    --ssh-ident="$ROOT/image/ssh/id_ed25519.pub" \
    --slm=yes \
    --clean

echo
echo "image ready: $VM/output (ifs.bin, disk-qemu.vmdk)"
echo "run it with: image/run.sh   (or make run)"
