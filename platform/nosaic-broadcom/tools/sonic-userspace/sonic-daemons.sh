#!/bin/sh
# frr10-fpm.tar.gz comes from $SRC when set (a boot from bootflash), else
# from the TFTP server $TFTP, and only if /opt/frr10 isn't there already.
if [ -n "$SRC" ]; then get() { busybox cp "$SRC/$1" "$2"; }
else get() { busybox tftp -g -r "$1" -l "$2" ${TFTP:?set TFTP or SRC}; }; fi
cd /opt
for d in portsyncd portmgrd intfmgrd neighsyncd coppmgrd; do LD_LIBRARY_PATH=/opt ./$d > /tmp/$d.log 2>&1 & done
[ -x /opt/vlanmgrd ] && { LD_LIBRARY_PATH=/opt ./vlanmgrd > /tmp/vlanmgrd.log 2>&1 & }
# PortChannels (build-lag.sh): teammgrd runs one teamd per PORTCHANNEL,
# teamsyncd reports their state to APPL_DB for orchagent.
for d in teammgrd teamsyncd; do
  [ -x /opt/$d ] && { LD_LIBRARY_PATH=/opt:/opt/team/lib ./$d > /tmp/$d.log 2>&1 & }
done
busybox sleep 10
busybox test -x /opt/frr10/zebra || { get frr10-fpm.tar.gz /tmp/f.tgz && busybox tar xzf /tmp/f.tgz -C /opt; }
busybox sh /opt/frr10/frr-start.sh
# CONFIG_DB-driven BGP (bgpcfgd), when bgpcfgd-py.tar.gz is unpacked in /opt.
[ -x /opt/py/bin/python3.12 ] && busybox sh /opt/py/bgp-start.sh
# Platform monitoring (fans, PSUs, temperatures, system EEPROM).
[ -x /opt/py/bin/python3.12 ] && busybox sh /opt/py/pmon-start.sh
echo DAEMONS_STARTED
