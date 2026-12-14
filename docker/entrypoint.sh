#!/bin/bash
# Container entrypoint: run as the calling host user (so files created in the
# mounted repository keep the right owner and ssh finds a passwd entry), and
# install the Wireshark preferences + canxl dissector for tshark/termshark.
set -e

setup_home() {
    local home=$1
    mkdir -p "$home/.config/wireshark" "$home/.local/lib/wireshark/plugins" "$home/.config/termshark" \
             "$home/.dlt/config"
    # dlt-viewer: connect all ECUs of the project (QCXL at the QNX target) on start
    [ -f "$home/.dlt/config/config.ini" ] || printf '[startup]\nautoConnect=1\n' > "$home/.dlt/config/config.ini"
    cp /usr/local/share/canxl/canxl.lua "$home/.local/lib/wireshark/plugins/canxl.lua"
    # DLT from dlt-lite on TCP 3490 (the dlt-daemon port)
    echo 'decode_as_entry: tcp.port,3490,(none),DLT' > "$home/.config/wireshark/decode_as_entries"
    # dark, compact termshark; follow a live pipe
    cat > "$home/.config/termshark/termshark.toml" <<'EOF'
[main]
  dark-mode = true
  packet-colors = true
  auto-scroll = true
EOF
}

if [ "$(id -u)" = 0 ] && [ -n "${CANXL_UID:-}" ] && [ "$CANXL_UID" != 0 ]; then
    getent group "$CANXL_GID" >/dev/null || groupadd -g "$CANXL_GID" canxl
    if ! getent passwd "$CANXL_UID" >/dev/null; then
        useradd -o -u "$CANXL_UID" -g "$CANXL_GID" -d /home/canxl -m -s /bin/bash canxl
    fi
    user=$(getent passwd "$CANXL_UID" | cut -d: -f1)
    home=$(getent passwd "$CANXL_UID" | cut -d: -f6)
    mkdir -p "$home"
    setup_home "$home"
    chown -R "$CANXL_UID:$CANXL_GID" "$home"
    export HOME=$home USER=$user
    # lab mode needs root for the bridge/tap setup; it drops privileges for QEMU itself
    [ "${1:-}" = canxl-lab ] && exec "$@"
    exec setpriv --reuid="$CANXL_UID" --regid="$CANXL_GID" --init-groups "$@"
fi
setup_home "${HOME:-/root}"
exec "$@"
