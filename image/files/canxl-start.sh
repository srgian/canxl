#!/bin/sh
# Control the CAN XL stack.
#
#   canxl-start.sh [start]    start (without SLM: launch the processes directly)
#   canxl-start.sh restart    restart with new settings, e.g.
#                             CANXL_PRIO=10r CANXL_TRACE=0 canxl-start.sh restart
#                             (no variables = back to the defaults)
#   canxl-start.sh stop
#   canxl-start.sh status
#
# With SLM (the default image, mkqnximage --slm=yes) the components canxl-dlt, canxl-dev,
# canxl-rt and canxl-app are defined in /system/etc/slm.cfg (image/snippets/slm.custom)
# and launched through canxl-run.sh, which reads the settings at every launch. SLM restarts
# a component that dies. Persistent settings go in /data/var/etc/settings/canxl; overrides
# from the environment are written to /dev/shmem/canxl.runtime for the next launch.

RUNTIME=/dev/shmem/canxl.runtime
RUN=/system/etc/startup/canxl-run.sh

write_runtime() {
    rm -f $RUNTIME
    [ -n "${CANXL_PRIO-}" ] && echo "CANXL_PRIO=$CANXL_PRIO" >> $RUNTIME
    [ -n "${CANXL_APP_PRIO-}" ] && echo "CANXL_APP_PRIO=$CANXL_APP_PRIO" >> $RUNTIME
    [ -n "${CANXL_TRACE-}" ] && echo "CANXL_TRACE=$CANXL_TRACE" >> $RUNTIME
}

wait_up() {
    waitfor /dev/canxl0 10 >/dev/null 2>&1 || { echo "canxl: /dev/canxl0 did not appear"; exit 1; }
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        [ "$(pidin -p can-consumer -f a 2>/dev/null | grep -c '[0-9]')" -ge 2 ] && return 0
        sleep 0.1
    done
    echo "canxl: the consumers did not start"; exit 1
}

summary() {
    (
        CANXL_PRIO=30f CANXL_APP_PRIO=10r CANXL_TRACE=200
        [ -r /data/var/etc/settings/canxl ] && . /data/var/etc/settings/canxl
        [ -r $RUNTIME ] && . $RUNTIME
        echo "canxl: dev-canxl + consumers started (driver and rt consumer ${CANXL_PRIO:-inherited}," \
             "app consumer $CANXL_APP_PRIO, DLT trace $CANXL_TRACE/s, logs in /data/var/log)"
    )
}

if [ -e /dev/slm ]; then
    case "${1:-start}" in
    start)
        slmctl "start canxl-rt" "start canxl-app" >/dev/null; wait_up; summary ;;
    restart)
        write_runtime
        slmctl "stop canxl-app" "stop canxl-rt" "stop canxl-dev" >/dev/null 2>&1
        slmctl "start canxl-dev" "start canxl-rt" "start canxl-app" >/dev/null
        wait_up; summary ;;
    stop)
        slmctl "stop canxl-app" "stop canxl-rt" "stop canxl-dev" ;;
    status)
        slmctl "active -v" 2>/dev/null | grep canxl ;;
    *)
        sed -n '2,10p' $0; exit 1 ;;
    esac
    exit 0
fi

# ------------------------------------------------------------- without SLM ---
case "${1:-start}" in
stop|restart)
    slay -f -Q can-consumer dev-canxl >/dev/null 2>&1
    for _ in 1 2 3 4 5 6 7 8 9 10; do [ -e /dev/canxl0 ] || break; sleep 0.2; done
    [ "$1" = stop ] && exit 0
    write_runtime ;;
status)
    pidin -f anpl | grep -E 'dlt-lite|dev-canxl|can-consumer'; exit 0 ;;
esac
pidin -p dlt-lite -f a 2>/dev/null | grep -q '[0-9]' || { $RUN dlt-lite & sleep 0.2; }
$RUN dev-canxl &
waitfor /dev/canxl0 10 >/dev/null 2>&1 || { echo "canxl: /dev/canxl0 did not appear"; exit 1; }
$RUN consumer-rt &
$RUN consumer-app &
wait_up; summary
exit 0
