#!/bin/sh
# sonic-proof.sh: one-screen summary showing SONiC driving the switch's
# ASIC (N3172TQ or 7050TX-64) through libsai-nosaic. Prints no addresses or MACs, so the output
# can be shared. Run on the switch: busybox sh sonic-proof.sh
R="/opt/redis-cli -s /var/run/redis/redis.sock"
B=busybox
md() { $R -n 4 hget "DEVICE_METADATA|localhost" "$1"; }

$B clear
echo "=== SONiC on $(md hwsku)  [$(md platform)] ==="
echo "kernel $($B uname -r), up $($B uptime | $B sed 's/.*up *//; s/, *load.*//')"
echo
echo "ASIC on PCI:"
for id in b854:BCM56854 b855:BCM56855; do
    $B grep -i "14e4${id%%:*}" /proc/bus/pci/devices |
        $B awk -v d="${id%%:*}" -v c="${id#*:}" '{print "  14e4:" d "  Broadcom " c " (Trident II), driver " $NF}'
done
echo "SAI:"
echo "  syncd -> libsai.so (libsai-nosaic on OpenBCM)"
echo "  config: $($B basename "$($B sed -n 's/^SAI_INIT_CONFIG_FILE=//p' /usr/share/sonic/hwsku/sai.profile)")"
echo "  ASIC_DB switch objects: $($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_SWITCH:*' | $B wc -l)"
echo
echo "SONiC processes:"
PS=$($B ps | $B grep -v grep)
line="  "
for p in redis-server syncd orchagent portsyncd neighsyncd fpmsyncd vlanmgrd zebra bgpd bgpcfgd thermalctld psud syseepromd; do
    echo "$PS" | $B grep -qw "$p" && line="$line$p  "
done
echo "$line" | $B fold -s -w 74 | $B sed '2,$s/^/  /'
echo
up=0; total=0; ups=""
for k in $($R -n 0 keys 'PORT_TABLE:Ethernet*' | $B sort -t t -k 3 -n); do
    total=$((total + 1))
    if [ "$($R -n 0 hget "$k" oper_status)" = up ]; then
        up=$((up + 1)); ups="$ups ${k#PORT_TABLE:}@$(($($R -n 0 hget "$k" speed) / 1000))G"
    fi
done
echo "Ports (APPL_DB): $up of $total oper up"
echo "$ups" | $B fold -s -w 74 | $B sed 's/^ *//; s/^/  /'
echo
v4=$($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_ROUTE_ENTRY:*' | $B grep -vc '::\|fe80')
v6=$($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_ROUTE_ENTRY:*' | $B grep -c '::\|fe80')
echo "Programmed into the ASIC via SAI (ASIC_DB):"
# Includes the entries SONiC always programs (0.0.0.0/0, ::/0, fe80::/10).
echo "  routes: $v4 IPv4, $v6 IPv6 (SONiC's defaults included)   neighbors: $($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_NEIGHBOR_ENTRY:*' | $B wc -l)"
echo "  router interfaces: $($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_ROUTER_INTERFACE:*' | $B wc -l)   host interfaces: $($R -n 1 keys 'ASIC_STATE:SAI_OBJECT_TYPE_HOSTIF:*' | $B wc -l)"
echo
# FRR's table also holds the management port's routes (eth0), which the
# ASIC never sees, so its count doesn't match the ASIC_DB one.
mgmt=$(/usr/bin/vtysh -c 'show ip route' | $B grep -E '^[A-Z]' | $B grep -c 'eth0')
echo "FRR: $(/usr/bin/vtysh -c 'show version' | $B head -1 | $B cut -d' ' -f1-2), routes: $(/usr/bin/vtysh -c 'show ip route summary' | $B awk '/^Totals/{print $2}') IPv4, $mgmt of them on the management port"
echo
echo "Platform (STATE_DB, via sonic_platform and pmon):"
echo "  fans: $($R -n 6 keys 'FAN_INFO|*' | $B wc -l)   PSUs: $($R -n 6 keys 'PSU_INFO|*' | $B wc -l)   board temp sensors: $($R -n 6 keys 'TEMPERATURE_INFO|*' | $B wc -l)"
echo "  ASIC temperature: max $($R -n 6 hget ASIC_TEMPERATURE_INFO maximum_temperature) C, average $($R -n 6 hget ASIC_TEMPERATURE_INFO average_temperature) C"
