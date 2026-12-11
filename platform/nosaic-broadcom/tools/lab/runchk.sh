#!/bin/bash
# usage: runchk.sh <chk.sh> <log>
L="$(dirname "$0")/lab.env"; [ -f "$L" ] || { echo "missing $L (see lab.env.example)" >&2; exit 2; }
set -a; . "$L"; set +a
timeout 300 expect -c "
log_user 1
set timeout 200
spawn telnet $CONSOLE_HOST $CONSOLE_PORT_SONIC
expect \"Escape character\"
sleep 1
send \"\003\n\"
sleep 1
send \"busybox stty sane\n\"
sleep 1
send \"busybox tftp -g -r $1 -l /tmp/c.sh $TFTP_SERVER; busybox sh /tmp/c.sh\r\"
expect \"CHK_DONE\"
sleep 1
" > "$2" 2>&1
sed -n '/tftp -g -r/,$p' "$2" | grep -v "heartbeat\|threadFunction" | tail -${3:-40}
