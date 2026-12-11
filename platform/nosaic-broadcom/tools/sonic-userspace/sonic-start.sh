#!/bin/sh
# Run on the switch from /opt, after sonic-setup.sh: starts syncd, then
# orchagent once syncd is in its main loop, then the other daemons
# (sonic-daemons.sh) once orchagent has switched the ASIC to the apply view.
# The same sequence hwsonic.sh drives over the console, for a boot with no
# one watching (../sonic-boot/init).
#   SWITCH_MAC   required: orchagent -m
#   MODE         default "-z redis_sync"
#   SRC / TFTP   passed on to sonic-daemons.sh
# Logs: /tmp/syncd.log, /tmp/orchagent.log. Prints SONIC_STARTED, or
# SONIC_START_FAILED and the reason.
B=busybox
MAC=${SWITCH_MAC:?set SWITCH_MAC}
MODE=${MODE:--z redis_sync}
cd /opt

# wait_for <log> <pattern> <seconds>: 0 when it appears, 1 on a crash, 2 on timeout.
wait_for() {
    i=0
    while [ $i -lt "$3" ]; do
        $B grep -q "$2" "$1" 2>/dev/null && return 0
        $B grep -qE "terminate called|Segmentation|Aborting orchagent|Aborted" "$1" 2>/dev/null && return 1
        i=$((i + 2)); $B sleep 2
    done
    return 2
}

# Each runs on a pty (busybox script): its logger writes to stdout, which
# into a plain file is block-buffered and would hold back the lines waited
# for here. On the console (hwsonic.sh) that pty is the serial line.
run() { log=$1; shift; $B script -q -f -c "$*" "$log" < /dev/null > /dev/null 2>&1 & }

$B script -q -c true /dev/null < /dev/null > /dev/null 2>&1 || {
    echo "SONIC_START_FAILED: no pty for busybox script (is /dev/pts mounted?)"; exit 1; }
export LD_LIBRARY_PATH=/opt
run /tmp/syncd.log ./syncd -u -p /usr/share/sonic/hwsku/sai.profile $MODE
if ! wait_for /tmp/syncd.log "starting main loop" 300; then
    echo "SONIC_START_FAILED: syncd did not reach its main loop (/tmp/syncd.log)"; exit 1
fi
echo "SONIC-START: syncd up"

run /tmp/orchagent.log ./orchagent -m "$MAC" $MODE -t 400 -I 0
if ! wait_for /tmp/orchagent.log "switched ASIC to APPLY VIEW" 600; then
    echo "SONIC_START_FAILED: orchagent did not reach APPLY VIEW (/tmp/orchagent.log)"; exit 1
fi
echo "SONIC-START: orchagent up"

$B sleep 3
$B sh /opt/sonic-daemons.sh > /tmp/sonic-daemons.log 2>&1
$B grep -q DAEMONS_STARTED /tmp/sonic-daemons.log || {
    echo "SONIC_START_FAILED: sonic-daemons.sh (/tmp/sonic-daemons.log)"; exit 1; }
echo SONIC_STARTED
