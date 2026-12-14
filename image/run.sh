#!/bin/bash
# Run the QNX CAN XL image in QEMU.
#
#   image/run.sh            headless (background), serial console -> image/vm/output/qemu.out
#   image/run.sh --console  foreground with the serial console on this terminal (Ctrl-A X quits)
#   image/run.sh --stop     stop the VM
#   image/run.sh --ssh [cmd] ssh into the target as root
#
# Networking: virtio-net attached to the libvirt NAT bridge virbr0 (192.168.122.0/24),
# so host and QNX share one Ethernet segment.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=$ROOT/image/vm
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
IP=${CANXL_QNX:-192.168.122.50}
SSH=(ssh -i "$ROOT/image/ssh/id_ed25519" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
     -o LogLevel=ERROR -o ConnectTimeout=3 "root@$IP")

if [ -z "${QNX_HOST:-}" ]; then
    # shellcheck disable=SC1091
    source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
fi

if [ ! -f "$VM/output/ifs.bin" ]; then
    echo "no image yet - run image/build.sh first" >&2
    exit 1
fi
cd "$VM"

case "${1:-}" in
--stop)
    mkqnximage --stop
    exit 0
    ;;
--console)
    exec mkqnximage --run
    ;;
--ssh)
    shift
    exec "${SSH[@]}" "$@"
    ;;
"")
    ;;
*)
    sed -n '2,12p' "$0"
    exit 1
    ;;
esac

# QEMU inherits the launcher's stdio: keep it off our pipes so callers don't hang.
mkqnximage --run=-h </dev/null >"$VM/output/run.log" 2>&1 || { cat "$VM/output/run.log"; exit 1; }
grep -i -E 'warning|error|kvm' "$VM/output/run.log" || true
echo -n "waiting for QNX at $IP "
for _ in $(seq 1 120); do
    if "${SSH[@]}" true 2>/dev/null; then
        echo " up"
        "${SSH[@]}" 'uname -a; pidin -f an | grep -E "dev-canxl|can-consumer|dlt-lite"' || true
        echo
        echo "console log : $VM/output/qemu.out"
        echo "ssh         : image/run.sh --ssh"
        echo "send frames : host/canxl_client.py send xl 0x100 --len 64"
        echo "TUI         : host/canxl-tools tui"
        exit 0
    fi
    echo -n "."
    sleep 1
done
echo " timeout - check $VM/output/qemu.out" >&2
exit 1
