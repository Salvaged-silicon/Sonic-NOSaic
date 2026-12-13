#!/bin/sh
# Run on the switch after frr-start.sh: CONFIG_DB-driven BGP the SONiC way.
#   1. render bgpd.main.conf.j2 from CONFIG_DB with sonic-cfggen (router bgp
#      <DEVICE_METADATA bgp_asn>, router-id from Loopback0, SONiC's default
#      policies) and load it into the running FRR with vtysh -f;
#   2. start bgpcfgd, which turns BGP_NEIGHBOR (and the other BGP tables)
#      into FRR config as they change.
# Needs /opt/py (bgpcfgd-py.tar.gz). bgpcfgd's log goes to
# /tmp/bgpcfgd.out (the wrapper sends its syslog calls to stderr).
B=busybox
# busybox pkill -f doesn't match python's argv; use the pidfile. bgpcfgd
# ignores SIGTERM while it waits in select(), so follow up with SIGKILL.
if [ -f /tmp/bgpcfgd.pid ]; then
    kill $($B cat /tmp/bgpcfgd.pid) 2>/dev/null; $B sleep 2; kill -9 $($B cat /tmp/bgpcfgd.pid) 2>/dev/null
fi
$B mkdir -p /usr/share/sonic /etc/sonic /usr/bin
$B ln -sfn /opt/py/templates /usr/share/sonic/templates
# constants.yml is sonic-config-engine's test copy; its maximum_paths (514)
# is more than this FRR build accepts. 64 = MAX_ECMP_MEMBER_COUNT here.
$B sed 's/^\( *ipv[46]:\) 514$/\1 64/' /opt/py/constants.yml > /etc/sonic/constants.yml
# bgpcfgd and sonic-cfggen run "vtysh" from PATH.
printf '#!/bin/sh\nLD_LIBRARY_PATH=/opt/frr10/lib exec /opt/frr10/vtysh "$@"\n' > /usr/bin/vtysh
$B chmod +x /usr/bin/vtysh
export PATH=/opt/py/bin:/usr/bin:$PATH
# device_info.get_platform() otherwise looks for machine.conf; sonic-setup.sh
# wrote this board's there.
export PLATFORM=$($B sed -n 's/^onie_platform=//p' /host/machine.conf)

# ConfigDBConnector waits for CONFIG_DB_INITIALIZED (cfg_db.txt sets it);
# bound it so a missing flag fails instead of hanging the console.
$B timeout 60 /opt/py/bin/sonic-cfggen -d -y /etc/sonic/constants.yml \
    -t /usr/share/sonic/templates/bgpd/bgpd.main.conf.j2 > /tmp/bgpd.main.conf 2>/tmp/bgpd.render.err
if $B grep -q "^router bgp" /tmp/bgpd.main.conf; then
    vtysh -f /tmp/bgpd.main.conf > /tmp/bgpd.apply.log 2>&1
    echo "bgpd.main.conf applied ($($B grep -c . /tmp/bgpd.main.conf) lines)"
else
    echo "bgpd.main.conf render failed:"; $B tail -5 /tmp/bgpd.render.err
fi
$B setsid bgpcfgd < /dev/null > /tmp/bgpcfgd.out 2>&1 &
echo $! > /tmp/bgpcfgd.pid
echo BGP""_STARTED
