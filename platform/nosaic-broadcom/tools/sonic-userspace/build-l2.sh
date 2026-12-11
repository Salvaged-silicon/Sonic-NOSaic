#!/bin/bash
# build-l2.sh <out.tar.gz>
#
# L2 payload for the netboot image: vlanmgrd from the in-tree sonic-swss
# build, plus the build host's iproute2 (ip, bridge) and the non-glibc
# libraries they link. vlanmgrd drives the kernel side of VLANs with
# "ip link add Bridge type bridge", "bridge vlan add ... self", Vlan<N>
# subinterfaces and vlan_filtering, none of which busybox ip has.
#
# Unpacks into /opt: /opt/vlanmgrd and /opt/iproute2/{ip,bridge,lib/}.
# /sbin/ip (ip-shim) and /sbin/bridge (bridge-shim) use them when present.
set -euo pipefail
OUT=$(realpath -m "${1:?usage: build-l2.sh <out.tar.gz>}")
HERE=$(cd "$(dirname "$0")" && pwd)
SWSS=$(cd "$HERE/../../../../src/sonic-swss" && pwd)
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT

make -C "$SWSS/cfgmgr" vlanmgrd >/dev/null
cp "$SWSS/cfgmgr/.libs/vlanmgrd" "$W/vlanmgrd"

mkdir -p "$W/iproute2/lib"
IP=$(command -v ip); BR=$(command -v bridge)
cp "$IP" "$W/iproute2/ip"; cp "$BR" "$W/iproute2/bridge"
# Everything they link except glibc itself, which the image already has.
for b in "$IP" "$BR"; do
    ldd "$b" | awk '$3 ~ /^\// {print $3}'
done | sort -u | while read -r l; do
    case "${l##*/}" in
        libc.so*|libm.so*|libdl.so*|libpthread.so*|librt.so*|ld-linux*) ;;
        *) cp -L "$l" "$W/iproute2/lib/" ;;
    esac
done
"$IP" -V >&2
ls "$W/iproute2/lib" >&2

tar czf "$OUT" -C "$W" vlanmgrd iproute2
ls -la "$OUT" >&2
