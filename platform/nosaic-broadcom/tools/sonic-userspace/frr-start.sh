#!/bin/sh
# Run on the switch: fpmsyncd, then SONiC FRR 10.7.1 (mgmtd, zebra+dplane_fpm_sonic, staticd, bgpd).
B=busybox; cd /opt
$B killall fpmsyncd zebra staticd mgmtd bgpd 2>/dev/null; $B sleep 1
$B test -e /etc/passwd || echo "root:x:0:0:root:/root:/bin/sh" > /etc/passwd
printf "root:x:0:\nfrr:x:0:\nfrrvty:x:0:\n" > /etc/group
$B ip link set lo up; $B ip addr show dev lo | $B grep -q 127.0.0.1 || $B ip addr add 127.0.0.1/8 dev lo
$B mkdir -p /etc/frr /var/run/frr /var/tmp/frr /var/lib/frr
$B cp /opt/frr10/frr.conf /opt/frr10/vtysh.conf /etc/frr/
./redis-cli -s /var/run/redis/redis.sock -n 4 hset "LOGGER|fpmsyncd" LOGOUTPUT STDOUT LOGLEVEL NOTICE >/dev/null
LD_LIBRARY_PATH=/opt ./fpmsyncd > /tmp/fpmsyncd.log 2>&1 &
$B sleep 2
export LD_LIBRARY_PATH=/opt/frr10/lib
F="-d -A 127.0.0.1 -u root -g root"
/opt/frr10/mgmtd $F; $B sleep 2
/opt/frr10/zebra $F -s 90000000 --moduledir /opt/frr10/modules -M dplane_fpm_sonic; $B sleep 3
/opt/frr10/staticd $F; $B sleep 3
/opt/frr10/bgpd $F; $B sleep 2
/opt/frr10/vtysh -b 2>&1 | $B tail -n 3
# vtysh -b does not apply the FPM module lines at boot; set them explicitly.
/opt/frr10/vtysh -c "configure terminal" -c "fpm address 127.0.0.1" -c "no fpm use-next-hop-groups"
$B ps | $B grep -E "zebra|staticd|bgpd|mgmtd|fpmsyncd" | $B grep -v grep
echo FRR""_STARTED
