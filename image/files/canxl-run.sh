#!/bin/sh
# canxl-run.sh <dlt-lite|dev-canxl|consumer-rt|consumer-app>
#
# Launch wrapper used by SLM (image/snippets/slm.custom). It reads the settings and
# then exec's the program, so SLM supervises the real process (same pid) and restarts
# it when it dies.
#
# Settings, later ones win:
#   built-in defaults below
#   /data/var/etc/settings/canxl     persistent, e.g. real hardware drivers
#   /dev/shmem/canxl.runtime         temporary, written by 'canxl-start.sh restart'

LOG=/data/var/log
mkdir -p $LOG

CANXL_DRIVER="vcan-udp:port=29536"
CANXL_XCVR="sic-xl"
CANXL_DEV_OPTS="-b 500000 -f 2000000 -X 10000000"
CANXL_PRIO=30f        # real-time priority of dev-canxl and of the real-time consumer
CANXL_APP_PRIO=10r    # priority of the application-level consumer (the QNX default)
CANXL_TRACE=200       # frames/s traced to DLT by the real-time consumer (0 = off)
[ -r /data/var/etc/settings/canxl ] && . /data/var/etc/settings/canxl
[ -r /dev/shmem/canxl.runtime ] && . /dev/shmem/canxl.runtime

PRIO_ARG=""
[ -n "$CANXL_PRIO" ] && PRIO_ARG="-p $CANXL_PRIO"

case "$1" in
dlt-lite)
    # below the real-time CAN path (30) on purpose, so tracing never delays it; above ordinary
    # application load (10), so the latency reports still reach the host when the CPU is saturated
    exec dlt-lite -P 12 -f $LOG/canxl.dlt </dev/null >$LOG/dlt-lite.log 2>&1 ;;
dev-canxl)
    # deep socket buffers for the UDP virtual bus (no flow control)
    sysctl -w kern.ipc.maxsockbuf=16777216 >/dev/null
    XCVR_ARG=""
    [ -n "$CANXL_XCVR" ] && XCVR_ARG="-x $CANXL_XCVR"
    exec dev-canxl -n canxl0 -d $CANXL_DRIVER $XCVR_ARG $CANXL_DEV_OPTS $PRIO_ARG -v \
        </dev/null >>$LOG/dev-canxl.log 2>&1 ;;
consumer-rt)
    # latency probe at the real-time priority, with the DLT frame trace
    exec can-consumer -q -L -E -N rt $PRIO_ARG -r $CANXL_TRACE -Q 8192 \
        </dev/null >/dev/null 2>>$LOG/$1.log ;;
consumer-app)
    # the same probe at the normal application priority, for comparison
    exec can-consumer -q -L -E -N app -p $CANXL_APP_PRIO -Q 8192 \
        </dev/null >/dev/null 2>>$LOG/$1.log ;;
*)
    echo "usage: $0 dlt-lite|dev-canxl|consumer-rt|consumer-app" >&2
    exit 1 ;;
esac
