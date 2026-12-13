#!/bin/sh
# Platform monitoring on the switch, the pmon container's job on a stock
# image: create the board's i2c devices (platform-init.sh, Nexus 3172TQ
# only), then run
# thermalctld, psud and syseepromd against the board's sonic_platform
# package (/usr/share/sonic/platform/sonic_platform). They publish to
# STATE_DB: FAN_INFO, TEMPERATURE_INFO, PSU_INFO, EEPROM_INFO.
# Logs: /tmp/<daemon>.out. Needs /opt/py and the device dir (sonic-setup.sh).
B=busybox
export PATH=/opt/py/bin:/usr/bin:$PATH
# The Nexus 3172TQ's i2c devices. The 7050TX-64 has none to create: its
# sensors are on the board controller's SMBus, read by NOSaic's cooling loop
# (a7050tx64-early.sh), and its sonic_platform reads that loop's log.
case $($B sed -n 's/^onie_platform=//p' /host/machine.conf) in
  *cisco_n3172tq*)
    $B sh /opt/py/platform-init.sh > /tmp/platform-init.out 2>&1
    $B cat /tmp/platform-init.out ;;
esac
# pmon_daemon_control.json's skip_<daemon> is honoured, as on a stock image
# (the 7050TX-64 has no system EEPROM support, so it skips syseepromd).
PDC=/usr/share/sonic/platform/pmon_daemon_control.json
for d in thermalctld psud syseepromd; do
    if $B grep -q "\"skip_$d\": *true" $PDC 2>/dev/null; then echo "$d: skipped ($PDC)"; continue; fi
    if [ -f /tmp/$d.pid ]; then
        kill $($B cat /tmp/$d.pid) 2>/dev/null; $B sleep 1; kill -9 $($B cat /tmp/$d.pid) 2>/dev/null
    fi
    $B setsid $d < /dev/null > /tmp/$d.out 2>&1 &
    echo $! > /tmp/$d.pid
done
echo PMON""_STARTED
