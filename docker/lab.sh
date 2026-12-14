#!/bin/bash
# canxl-lab - boot the QNX image inside the tools container (runs as root in the container).
#
# Creates the same network the host setup uses - bridge virbr0 192.168.122.1/24 with the
# QNX VM at 192.168.122.50 on a tap port - but inside the container's network namespace.
# QEMU runs as the calling user (files in the mounted repository keep their owner), with KVM
# when /dev/kvm is passed in. The image is the one built on the host by image/build.sh.
set -euo pipefail
ROOT=${CANXL_ROOT:?}
VM=$ROOT/image/vm
OUT=$VM/output
UID_=${CANXL_UID:-0}
GID_=${CANXL_GID:-0}

[ -f "$OUT/ifs.bin" ] || { echo "canxl-lab: no image in $OUT - run 'make image' on the host first" >&2; exit 1; }

ip link add virbr0 type bridge 2>/dev/null || true
ip addr add 192.168.122.1/24 dev virbr0 2>/dev/null || true
ip link set virbr0 up
ip tuntap add dev tap0 mode tap user "$UID_" group "$GID_" 2>/dev/null || true
ip link set tap0 master virbr0
ip link set tap0 up
ip route add 224.0.0.0/4 dev virbr0 2>/dev/null || true

mac=$(sed -n 's/^OPT_MACADDR=//p' "$OUT/options" 2>/dev/null | tr -d "\"'" || true)
mac=${mac:-52:54:00:6e:c0:7a}
cpus=$(sed -n 's/^OPT_CPU=//p' "$OUT/options" 2>/dev/null | tr -d "\"'" || true)
ram=$(sed -n 's/^OPT_RAM=//p' "$OUT/options" 2>/dev/null | tr -d "\"'" || true)
accel=(-cpu max)
groups=(--clear-groups)
if [ -e /dev/kvm ]; then
    accel=(-enable-kvm -cpu host)
    groups=(--groups "$(stat -c %g /dev/kvm)")
fi
extra=()
[ -f "$OUT/build/qemu_options" ] && read -r -a extra < "$OUT/build/qemu_options"

cd "$VM"
rm -f output/qemu.out
cmd=(qemu-system-x86_64 -smp "${cpus:-2}" "${accel[@]}" -m "${ram:-1G}"
     -drive file=output/disk-qemu.vmdk,if=ide,id=drv0
     -netdev tap,id=net0,ifname=tap0,script=no,downscript=no
     -device virtio-net-pci,netdev=net0,mac="$mac"
     -pidfile output/qemu.pid -kernel output/ifs.bin -serial file:output/qemu.out -nographic
     -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 "${extra[@]}")
echo "canxl-lab: ${cmd[*]}"
if [ "$UID_" != 0 ]; then
    exec setpriv --reuid="$UID_" --regid="$GID_" "${groups[@]}" "${cmd[@]}" </dev/null
fi
exec "${cmd[@]}" </dev/null
