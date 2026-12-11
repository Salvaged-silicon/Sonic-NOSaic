#!/bin/sh
# Run on the switch from /opt: sonic-setup.sh <libsai.gz> <daemons.tgz>
T=${TFTP:?set TFTP to the TFTP server (hwsonic.sh passes it from lab.env)}
B=busybox; R="./redis-cli -s /var/run/redis/redis.sock"
$B killall fpmsyncd zebra staticd mgmtd portsyncd portmgrd intfmgrd vlanmgrd neighsyncd coppmgrd orchagent syncd 2>/dev/null; $B sleep 3
cd /opt
$B tftp -g -r "$1" -l /opt/libsai.so.gz $T && $B gunzip -f /opt/libsai.so.gz
$B tftp -g -r "$2" -l /tmp/d.tgz $T && $B tar xzf /tmp/d.tgz -C /opt
$B mkdir -p /sbin /usr/sbin; $B tftp -g -r ip-shim -l /sbin/ip $T && $B chmod +x /sbin/ip; $B ln -sf /bin/busybox /sbin/sysctl; $B ln -sf /bin/busybox /bin/echo; $B ln -sf /bin/busybox /bin/grep
$B cp /opt/bash-shim /bin/bash; $B chmod +x /bin/bash
# L2 payload (build-l2.sh): vlanmgrd and the real iproute2 it needs.
$B tftp -g -r l2-payload.tar.gz -l /tmp/l2.tgz $T && $B rm -rf /opt/iproute2 && $B tar xzf /tmp/l2.tgz -C /opt &&
  $B tftp -g -r bridge-shim -l /sbin/bridge $T && $B chmod +x /sbin/bridge
$B mkdir -p /etc/sonic /zmq_swss; $B cp /opt/copp_cfg.json /etc/sonic/
# Platform files, laid out as on a stock image (device-n3172tq.tar.gz is
# device/cisco/x86_64-cisco_n3172tq-r0, packed by build-device.sh). syncd
# runs with -p /usr/share/sonic/hwsku/sai.profile, which names config.bcm.
P=x86_64-cisco_n3172tq-r0; $B mkdir -p /usr/share/sonic/device /host
$B tftp -g -r device-n3172tq.tar.gz -l /tmp/dev.tgz $T && $B rm -rf /usr/share/sonic/device/$P && $B tar xzf /tmp/dev.tgz -C /usr/share/sonic/device
$B ln -sfn /usr/share/sonic/device/$P /usr/share/sonic/platform; $B ln -sfn /usr/share/sonic/device/$P/Nexus-3172TQ /usr/share/sonic/hwsku
printf 'onie_platform=%s\nonie_machine=cisco_n3172tq\nonie_arch=x86_64\n' $P > /host/machine.conf
for n in 0 1 2 3 5 6 7 8 9 10 11 14; do $R -n $n flushdb >/dev/null; done
$R config set notify-keyspace-events AKE >/dev/null
$B tftp -g -r cfg_db.txt -l /tmp/cfg_db.txt $T && $B grep -v "^#" /tmp/cfg_db.txt | $R -n 4 >/dev/null
# Site-specific overlay (switch MAC, addresses): cfg_db.local.txt, kept out
# of the repo (see cfg_db.local.txt.example). Loaded after, so it wins.
$B tftp -g -r cfg_db.local.txt -l /tmp/cfg_db.local.txt $T 2>/dev/null && $B grep -v "^#" /tmp/cfg_db.local.txt | $R -n 4 >/dev/null
for d in portsyncd portmgrd intfmgrd vlanmgrd neighsyncd coppmgrd; do $R -n 4 hset "LOGGER|$d" LOGOUTPUT STDOUT LOGLEVEL NOTICE >/dev/null; done
$B sysctl -w net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding=1
$B rm -f /opt/*.rec
$B tftp -g -r nosaic_knet.ko -l /opt/nosaic_knet.ko $T
$B rmmod nosaic_knet 2>/dev/null; $B insmod /opt/nosaic_knet.ko use_rx_skb=1
$B test -e /dev/linux-bcm-knet || $B mknod /dev/linux-bcm-knet c 122 0
echo SETUP_DONE
