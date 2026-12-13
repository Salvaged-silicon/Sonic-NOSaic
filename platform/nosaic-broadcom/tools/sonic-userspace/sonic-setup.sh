#!/bin/sh
# Run on the switch from /opt: sonic-setup.sh <libsai.gz> <daemons.tgz>
# Files come from the TFTP server $TFTP (the lab flow, hwsonic.sh), or from
# the local directory $SRC when it is set (a boot from bootflash, see
# ../sonic-boot).
B=busybox; R="./redis-cli -s /var/run/redis/redis.sock"
if [ -n "$SRC" ]; then
  get() { $B cp "$SRC/$1" "$2"; }
else
  T=${TFTP:?set TFTP to the TFTP server (hwsonic.sh passes it from lab.env), or SRC to a local directory}
  get() { $B tftp -g -r "$1" -l "$2" $T; }
fi
D="fpmsyncd zebra staticd mgmtd bgpd vtysh portsyncd portmgrd intfmgrd vlanmgrd teammgrd teamsyncd neighsyncd coppmgrd orchagent syncd"
$B killall $D 2>/dev/null
# bgpcfgd is python (busybox pkill -f can't see its argv) and ignores
# SIGTERM; earlier restarts left one per run behind. Find it in /proc.
for p in /proc/[0-9]*; do case "$($B tr '\0' ' ' < $p/cmdline 2>/dev/null)" in *bgpcfgd*) kill -9 ${p#/proc/} 2>/dev/null;; esac; done
$B killall teamd 2>/dev/null; for t in /sys/class/net/PortChannel*; do [ -e "$t" ] && $B ip link del "${t##*/}"; done
# zebra can take several seconds to exit; a survivor holds its pidfile and
# the new zebra refuses to start. Wait, then force.
i=0; while [ $i -lt 10 ] && $B pidof $D > /dev/null; do $B sleep 1; i=$((i+1)); done
$B killall -9 $D 2>/dev/null; $B sleep 1
cd /opt
get "$1" /opt/libsai.so.gz && $B gunzip -f /opt/libsai.so.gz
get "$2" /tmp/d.tgz && $B tar xzf /tmp/d.tgz -C /opt
$B mkdir -p /sbin /usr/sbin; get ip-shim /sbin/ip && $B chmod +x /sbin/ip; $B ln -sf /bin/busybox /sbin/sysctl; $B ln -sf /bin/busybox /bin/echo; $B ln -sf /bin/busybox /bin/grep
$B cp /opt/bash-shim /bin/bash; $B chmod +x /bin/bash
# L2 payload (build-l2.sh): vlanmgrd and the real iproute2 it needs.
get l2-payload.tar.gz /tmp/l2.tgz && $B rm -rf /opt/iproute2 && $B tar xzf /tmp/l2.tgz -C /opt &&
  get bridge-shim /sbin/bridge && $B chmod +x /sbin/bridge
# LAG payload (build-lag.sh): teamd/teamdctl behind /usr/bin wrappers (the
# paths teammgrd runs), teammgrd, teamsyncd, and the team kernel modules.
get lag-payload.tar.gz /tmp/lag.tgz && $B rm -rf /opt/team && $B tar xzf /tmp/lag.tgz -C /opt && {
  $B mkdir -p /usr/bin /var/run/teamd /var/warmboot/teamd
  for t in teamd teamdctl; do printf '#!/bin/sh\nLD_LIBRARY_PATH=/opt/team/lib exec /opt/team/bin/%s "$@"\n' $t > /usr/bin/$t; $B chmod +x /usr/bin/$t; done
  for m in team team_mode_loadbalance team_mode_roundrobin team_mode_activebackup team_mode_broadcast team_mode_random; do
    $B grep -q "^$m " /proc/modules || $B insmod /opt/team/ko/$m.ko; done; }
$B mkdir -p /etc/sonic /zmq_swss; $B cp /opt/copp_cfg.json /etc/sonic/
# Platform files, laid out as on a stock image (device-<board>.tar.gz is the
# board's device/ directory, packed by build-device.sh). syncd runs with
# -p /usr/share/sonic/hwsku/sai.profile, which names config.bcm. BOARD comes
# from the boot image (../sonic-boot/init); unset is the Nexus 3172TQ.
case ${BOARD:-n3172tq} in
  a7050tx64) P=x86_64-arista_7050tx_64-r0; SKU=Arista-7050TX-64; M=arista_7050tx_64; CFG=cfg_db-a7050tx64.txt ;;
  *)         P=x86_64-cisco_n3172tq-r0;    SKU=Nexus-3172TQ;     M=cisco_n3172tq;    CFG=cfg_db.txt ;;
esac
$B mkdir -p /usr/share/sonic/device /host
get device-${BOARD:-n3172tq}.tar.gz /tmp/dev.tgz && $B rm -rf /usr/share/sonic/device/$P && $B tar xzf /tmp/dev.tgz -C /usr/share/sonic/device
$B ln -sfn /usr/share/sonic/device/$P /usr/share/sonic/platform; $B ln -sfn /usr/share/sonic/device/$P/$SKU /usr/share/sonic/hwsku
printf 'onie_platform=%s\nonie_machine=%s\nonie_arch=x86_64\n' $P $M > /host/machine.conf
for n in 0 1 2 3 5 6 7 8 9 10 11 14; do $R -n $n flushdb >/dev/null; done
$R config set notify-keyspace-events AKE >/dev/null
get $CFG /tmp/cfg_db.txt && $B grep -v "^#" /tmp/cfg_db.txt | $R -n 4 >/dev/null
# Site-specific overlay (switch MAC, addresses): cfg_db.local.txt, kept out
# of the repo (see cfg_db.local.txt.example). Loaded after, so it wins.
get cfg_db.local.txt /tmp/cfg_db.local.txt 2>/dev/null && $B grep -v "^#" /tmp/cfg_db.local.txt | $R -n 4 >/dev/null
for d in syncd orchagent portsyncd portmgrd intfmgrd vlanmgrd teammgrd teamsyncd neighsyncd coppmgrd; do $R -n 4 hset "LOGGER|$d" LOGOUTPUT STDOUT LOGLEVEL NOTICE >/dev/null; done
# swss's Logger has one output per process, and every component it links
# sets it. syncd links one per SAI API, defaulting to SYSLOG, so unless those
# exist as STDOUT first its log switches to syslog right after startup.
for a in $($B strings /opt/libsaimetadata.so.0.0.0 | $B grep -xE 'SAI_API_[A-Z0-9_]+' | $B sort -u); do
    $R -n 4 hset "LOGGER|$a" LOGOUTPUT STDOUT LOGLEVEL SAI_LOG_LEVEL_NOTICE >/dev/null; done
$B sysctl -w net.ipv4.ip_forward=1 net.ipv6.conf.all.forwarding=1
$B rm -f /opt/*.rec
get nosaic_knet.ko /opt/nosaic_knet.ko
$B rmmod nosaic_knet 2>/dev/null; $B insmod /opt/nosaic_knet.ko use_rx_skb=1
$B test -e /dev/linux-bcm-knet || $B mknod /dev/linux-bcm-knet c 122 0
echo SETUP_DONE
