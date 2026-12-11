#!/bin/sh
T=${TFTP:?set TFTP to the TFTP server (hwsonic.sh passes it from lab.env)}
cd /opt
for d in portsyncd portmgrd intfmgrd neighsyncd coppmgrd; do LD_LIBRARY_PATH=/opt ./$d > /tmp/$d.log 2>&1 & done
[ -x /opt/vlanmgrd ] && { LD_LIBRARY_PATH=/opt ./vlanmgrd > /tmp/vlanmgrd.log 2>&1 & }
# PortChannels (build-lag.sh): teammgrd runs one teamd per PORTCHANNEL,
# teamsyncd reports their state to APPL_DB for orchagent.
for d in teammgrd teamsyncd; do
  [ -x /opt/$d ] && { LD_LIBRARY_PATH=/opt:/opt/team/lib ./$d > /tmp/$d.log 2>&1 & }
done
busybox sleep 10
busybox test -x /opt/frr10/zebra || { busybox tftp -g -r frr10-fpm.tar.gz -l /tmp/f.tgz $T && busybox tar xzf /tmp/f.tgz -C /opt; }
busybox sh /opt/frr10/frr-start.sh
# CONFIG_DB-driven BGP (bgpcfgd), when bgpcfgd-py.tar.gz is unpacked in /opt.
[ -x /opt/py/bin/python3.12 ] && busybox sh /opt/py/bgp-start.sh
# Platform monitoring (fans, PSUs, temperatures, system EEPROM).
[ -x /opt/py/bin/python3.12 ] && busybox sh /opt/py/pmon-start.sh
echo DAEMONS_STARTED
