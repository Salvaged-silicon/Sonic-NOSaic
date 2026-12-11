#!/bin/bash
# Prepares a boot-from-bootflash set on the TFTP server for
# ../sonic-boot/stage-bootflash.sh to copy onto the switch:
#   sonic-stage.list   the manifest: TFTP name -> bootflash name
#   sonic-site.env     site.env, from lab.env (addresses stay out of git)
#   opt-overlay.tar.gz binaries that replace payload ones in /opt
#   the sonic-boot.nbi given, and the switch-side scripts
# usage: prep-boot.sh <sonic-boot.nbi>
# Which TFTP files make up the set (defaults: what the lab runs today):
#   LIBSAI   libsai .so.gz            DAEMONS  swss daemons tarball
#   ORCH     orchagent payload        OVERLAY  "<tftp .gz>:<name in /opt> ..."
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
L="$HERE/lab.env"; [ -f "$L" ] || { echo "missing $L" >&2; exit 2; }
set -a; . "$L"; set +a
NBI=$(realpath "${1:?usage: prep-boot.sh <sonic-boot.nbi>}")
TF=${TFTP_ROOT:-/srv/tftp}
LIBSAI=${LIBSAI:-libsai-lag2.so.gz}
DAEMONS=${DAEMONS:-swss-daemons1.tar.gz}
ORCH=${ORCH:-orchagent-payload1.tar.gz}
OVERLAY=${OVERLAY:-orchagent-to1.gz:orchagent libsairedis-dbg.so.gz:libsairedis.so.0.0.0}
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT

mkdir "$W/ov"
for o in $OVERLAY; do
    gunzip -c "$TF/${o%%:*}" > "$W/ov/${o#*:}"; chmod 755 "$W/ov/${o#*:}"
done
tar czf "$W/opt-overlay.tar.gz" -C "$W/ov" .

cat > "$W/sonic-site.env" <<EOF
MGMT_IP=${SWITCH_MGMT_IP:?set SWITCH_MGMT_IP in lab.env}
MGMT_GW=${SWITCH_MGMT_GW:-}
SWITCH_MAC=${SWITCH_MAC:?}
LIBSAI=libsai.so.gz
DAEMONS=swss-daemons.tar.gz
EOF

S=$HERE/../sonic-userspace; B=$HERE/../sonic-boot
cat > "$W/sonic-stage.list" <<EOF
sonic-site.env site.env
sai-payload.tar.gz sai-payload.tar.gz
$ORCH orchagent-payload.tar.gz
opt-overlay.tar.gz opt-overlay.tar.gz
$LIBSAI libsai.so.gz
$DAEMONS swss-daemons.tar.gz
l2-payload.tar.gz l2-payload.tar.gz
lag-payload.tar.gz lag-payload.tar.gz
frr10-fpm.tar.gz frr10-fpm.tar.gz
bgpcfgd-py.tar.gz bgpcfgd-py.tar.gz
device-n3172tq.tar.gz device-n3172tq.tar.gz
nosaic_knet.ko nosaic_knet.ko
ip-shim ip-shim
bridge-shim bridge-shim
cfg_db.txt cfg_db.txt
cfg_db.local.txt cfg_db.local.txt
sonic-setup.sh sonic-setup.sh
sonic-daemons.sh sonic-daemons.sh
sonic-start.sh sonic-start.sh
sonic-boot.nbi /sonic-boot.nbi
EOF

sudo cp "$W/opt-overlay.tar.gz" "$W/sonic-site.env" "$W/sonic-stage.list" \
    "$S/sonic-setup.sh" "$S/sonic-daemons.sh" "$S/sonic-start.sh" \
    "$B/stage-bootflash.sh" "$B/boot-menu.sh" "$TF/"
sudo cp "$NBI" "$TF/sonic-boot.nbi"
while read -r f _; do [ -f "$TF/$f" ] || echo "missing on the TFTP server: $f" >&2; done < "$W/sonic-stage.list"
echo "On the switch: busybox tftp -g -r stage-bootflash.sh -l /tmp/s.sh $TFTP_SERVER; TFTP=$TFTP_SERVER busybox sh /tmp/s.sh"
