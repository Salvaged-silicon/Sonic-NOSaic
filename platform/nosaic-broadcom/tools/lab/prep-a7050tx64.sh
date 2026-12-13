#!/bin/bash
# Assembles, in a local directory, everything that goes in flash:/sonic/ on an
# Arista 7050TX-64 to boot Sonic-NOSaic from Aboot. Nothing is copied to the
# switch: README.md (../sonic-boot) says how, and that step is deliberate.
#
# usage: prep-a7050tx64.sh <out-dir>
#
# Inputs:
#   lab.env            A7050TX64_MGMT_IP (cidr), A7050TX64_MGMT_GW,
#                      A7050TX64_MGMT_MAC (the management port's MAC: tg3
#                      comes up as 00:10:18:00:00:00 across Aboot's kexec),
#                      A7050TX64_SWITCH_MAC (orchagent -m). Not in git.
#   NOSAIC             a nosaic-switch tree (default: beside this repo's parent):
#                      cmd/nosaic is built from it (static), and
#                      platform/arista-7050tx-64/{board.yml,config/retimer.conf}
#                      are copied. retimer.conf is generated per switch by
#                      NOSaic's tools/mkretimer.sh.
#   TFTP_ROOT          the payloads the 3172TQ boots with (default /srv/tftp):
#                      board-independent userland, shared as-is.
#   SAIPAYLOAD, ORCH, DAEMONS, OVERLAY   as prep-boot.sh (SAIPAYLOAD: see below).
#   NETBOOT_URL        set to http://<host>:<port>[/dir], where <out-dir> will be
#                      served, to also build sonic-netboot.swi: Aboot boots it
#                      with "boot <NETBOOT_URL>/sonic-netboot.swi", and its init
#                      fetches every file from there into RAM instead of
#                      reading flash:/sonic/, so nothing is copied to the switch.
# Generated first, by hand (they carry this switch's wiring and are not in git):
#   device/arista/x86_64-arista_7050tx_64-r0/mk-config.sh <nosaic config dir>
#   ../sonic-userspace/gen-port-cfg.sh <py-payload> a7050tx64
# and libsai-nosaic/libsai.so built from this tree (it must have phybus.c).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
L="$HERE/lab.env"; [ -f "$L" ] || { echo "missing $L" >&2; exit 2; }
set -a; . "$L"; set +a
OUT=$(realpath -m "${1:?usage: prep-a7050tx64.sh <out-dir>}")
NOSAIC=$(cd "${NOSAIC:-$TOP/../../nosaic-switch}" && pwd)
TF=${TFTP_ROOT:-/srv/tftp}
DAEMONS=${DAEMONS:-swss-daemons1.tar.gz}
# The payload the 3172TQ boots from bootflash: all 29 Lua scripts, so both
# redis_sync and redis_async work (CHECKLIST, item 8). The TFTP server's
# plain sai-payload.tar.gz is the older one with 7.
SAIPAYLOAD=${SAIPAYLOAD:-sai-payload-async.tar.gz}
ORCH=${ORCH:-orchagent-payload1.tar.gz}
OVERLAY=${OVERLAY:-orchagent-to1.gz:orchagent libsairedis-dbg.so.gz:libsairedis.so.0.0.0}
S=$HERE/../sonic-userspace; B=$HERE/../sonic-boot
LIBSAI=$HERE/../../libsai-nosaic/libsai.so
NB=$NOSAIC/platform/arista-7050tx-64

# grep without -q: under pipefail an early exit would fail nm with SIGPIPE.
nm "$LIBSAI" 2> /dev/null | grep " T nosaic_phybus_install$" > /dev/null ||
    { echo "$LIBSAI is missing or predates phybus.c; build libsai-nosaic" >&2; exit 1; }
[ -s "$S/cfg_db-a7050tx64.txt" ] || { echo "no cfg_db-a7050tx64.txt: run gen-port-cfg.sh <py> a7050tx64" >&2; exit 1; }
[ -s "$NB/config/retimer.conf" ] || { echo "no $NB/config/retimer.conf: run NOSaic's tools/mkretimer.sh" >&2; exit 1; }

rm -rf "$OUT"; mkdir -p "$OUT"
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT

# Userland shared with the 3172TQ, from the TFTP server, renamed as prep-boot.sh does.
for p in "$SAIPAYLOAD":sai-payload.tar.gz "$ORCH":orchagent-payload.tar.gz \
         "$DAEMONS":swss-daemons.tar.gz l2-payload.tar.gz:l2-payload.tar.gz \
         lag-payload.tar.gz:lag-payload.tar.gz frr10-fpm.tar.gz:frr10-fpm.tar.gz \
         bgpcfgd-py.tar.gz:bgpcfgd-py.tar.gz nosaic_knet.ko:nosaic_knet.ko \
         ip-shim:ip-shim bridge-shim:bridge-shim; do
    cp "$TF/${p%%:*}" "$OUT/${p#*:}"
done
mkdir "$W/ov"
for o in $OVERLAY; do
    gunzip -c "$TF/${o%%:*}" > "$W/ov/${o#*:}"; chmod 755 "$W/ov/${o#*:}"
done
tar czf "$OUT/opt-overlay.tar.gz" -C "$W/ov" .

# This board's.
gzip -9c "$LIBSAI" > "$OUT/libsai.so.gz"
"$S/build-device.sh" "$OUT/device-a7050tx64.tar.gz" a7050tx64 > /dev/null
cp "$S/cfg_db-a7050tx64.txt" "$OUT/"
[ -f "$S/cfg_db.local.txt" ] && echo "note: $S/cfg_db.local.txt is the 3172TQ's; not copied. Put this switch's in $OUT/cfg_db.local.txt" >&2
cp "$S/sonic-setup.sh" "$S/sonic-daemons.sh" "$S/sonic-start.sh" "$S/a7050tx64-early.sh" "$OUT/"
(cd "$NOSAIC" && CGO_ENABLED=0 go build -trimpath -o "$OUT/nosaic" ./cmd/nosaic)
cp "$NB/board.yml" "$OUT/nosaic-board.yml"
cp "$NB/config/retimer.conf" "$OUT/nosaic-retimer.conf"
NETBOOT=$NOSAIC "$B/build-swi.sh" "$OUT/sonic-boot.swi" 2> /dev/null
if [ -n "${NETBOOT_URL:-}" ]; then
    NETBOOT=$NOSAIC EXTRA_PARAMS="sonic_src=${NETBOOT_URL%/} sonic_ip=$A7050TX64_MGMT_IP${A7050TX64_MGMT_GW:+ sonic_gw=$A7050TX64_MGMT_GW} sonic_mac=$A7050TX64_MGMT_MAC" \
        "$B/build-swi.sh" "$OUT/sonic-netboot.swi" 2> /dev/null
fi

cat > "$OUT/site.env" <<EOF
MGMT_IP=${A7050TX64_MGMT_IP:?set A7050TX64_MGMT_IP in lab.env}
MGMT_GW=${A7050TX64_MGMT_GW:-}
MGMT_MAC=${A7050TX64_MGMT_MAC:?set A7050TX64_MGMT_MAC in lab.env}
SWITCH_MAC=${A7050TX64_SWITCH_MAC:?set A7050TX64_SWITCH_MAC in lab.env}
LIBSAI=libsai.so.gz
DAEMONS=swss-daemons.tar.gz
EOF

(cd "$OUT" && md5sum * > MD5SUMS)
du -sh "$OUT"
if [ -n "${NETBOOT_URL:-}" ]; then
    echo "Staged in $OUT. Serve it at ${NETBOOT_URL%/}/, then at the Aboot prompt: boot ${NETBOOT_URL%/}/sonic-netboot.swi"
else
    echo "Staged in $OUT. Copy it to the switch's flash:/sonic/ (see sonic-boot/README.md)."
fi
