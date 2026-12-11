#!/bin/sh
# Platform monitoring on the switch, the pmon container's job on a stock
# image: create the board's i2c devices (platform-init.sh), then run
# thermalctld, psud and syseepromd against the board's sonic_platform
# package (/usr/share/sonic/platform/sonic_platform). They publish to
# STATE_DB: FAN_INFO, TEMPERATURE_INFO, PSU_INFO, EEPROM_INFO.
# Logs: /tmp/<daemon>.out. Needs /opt/py and the device dir (sonic-setup.sh).
B=busybox
export PATH=/opt/py/bin:/usr/bin:$PATH
$B sh /opt/py/platform-init.sh > /tmp/platform-init.out 2>&1
$B cat /tmp/platform-init.out
for d in thermalctld psud syseepromd; do
    if [ -f /tmp/$d.pid ]; then
        kill $($B cat /tmp/$d.pid) 2>/dev/null; $B sleep 1; kill -9 $($B cat /tmp/$d.pid) 2>/dev/null
    fi
    $B setsid $d < /dev/null > /tmp/$d.out 2>&1 &
    echo $! > /tmp/$d.pid
done
echo PMON""_STARTED
