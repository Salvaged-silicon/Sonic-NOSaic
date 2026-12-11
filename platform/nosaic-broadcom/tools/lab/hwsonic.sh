#!/bin/bash
# usage: hwsonic.sh <tftp-libsai-name> <logfile> [tail]
# Full SONiC control path on the spare 3172TQ: CONFIG_DB (cfg_db.txt) ->
# portsyncd/portmgrd/intfmgrd/neighsyncd/coppmgrd -> APPL_DB -> orchagent
# -> syncd -> libsai. Daemons log to /tmp/<name>.log on the switch.
L="$(dirname "$0")/lab.env"; [ -f "$L" ] || { echo "missing $L (see lab.env.example)" >&2; exit 2; }
set -a; . "$L"; set +a
LIB=$1; LOG=$2; SENV=${SENV:-}; MODE=${MODE:--z redis_sync}; DAEMONS=${DAEMONS:-swss-daemons1.tar.gz}
R='./redis-cli -s /var/run/redis/redis.sock'
WATCH=${WATCH:-120} timeout 1200 expect -c "
log_user 1
set timeout 100
spawn telnet $CONSOLE_HOST $CONSOLE_PORT_SONIC
expect \"Escape character\"
sleep 1
send \"\003\n\"
sleep 1
send \"busybox stty sane\n\"
sleep 1
send \"cd /opt; busybox tftp -g -r sonic-setup.sh -l /tmp/ss.sh $TFTP_SERVER; TFTP=$TFTP_SERVER busybox sh /tmp/ss.sh $LIB $DAEMONS\r\"
set timeout 240
expect {
  \"SETUP_DONE\" {}
  timeout { puts \"\n==SETUP_TIMEOUT==\"; exit 1 }
}
set timeout 100
send \"$SENV LD_LIBRARY_PATH=/opt ./syncd -u -p /usr/share/sonic/hwsku/sai.profile $MODE &\r\"
expect {
  \"starting main loop\" {}
  timeout { puts \"\n==SYNCD_TIMEOUT==\"; exit 1 }
}
sleep 1
send \"LD_LIBRARY_PATH=/opt ./orchagent -m $SWITCH_MAC $MODE -t 400 -I 0 &\r\"
set timeout 420
expect {
  -re \"terminate called|Segmentation|Aborting orchagent|Aborted\" { puts \"\n==FAILURE_SEEN==\" ; sleep 8; exit 1 }
  \"switched ASIC to APPLY VIEW\" {}
  timeout { puts \"\n==NO_APPLY_VIEW==\"; exit 1 }
}
sleep 3
send \"busybox tftp -g -r sonic-daemons.sh -l /tmp/sd.sh $TFTP_SERVER; TFTP=$TFTP_SERVER busybox sh /tmp/sd.sh\r\"
expect \"DAEMONS_STARTED\"
set timeout \$env(WATCH)
expect {
  -re \"terminate called|Segmentation|Aborting orchagent|Aborted\" { puts \"\n==FAILURE_SEEN==\" ; sleep 8; exit 1 }
  timeout {}
}
puts \"\n==WATCH_DONE==\"
" > "$LOG" 2>&1
grep -v "sal_config_refresh: unknown entry\|BCM848xx: u=0\|sai_metadata_apis_query\|threadFunction: time span [0-9]* ms\|NOSAIC-DIAG: misc_init" "$LOG" | grep -v heartbeat | tail -${3:-40}
