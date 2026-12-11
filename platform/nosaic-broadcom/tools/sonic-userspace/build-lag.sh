#!/bin/bash
# Builds lag-payload.tar.gz: what SONiC's PortChannels need on the switch.
#   team/bin   teamd, teamdctl (libteam 1.31 + this tree's src/libteam/patch
#              series, the same patches a stock SONiC image carries: teammgrd
#              passes their -L/-r/-w options)
#   team/lib   libteam, libteamdctl and every non-libc library those need
#   team/ko    team.ko and its mode modules (kernel-modules/team), because
#              the board's kernel has CONFIG_NET_TEAM unset
#   teammgrd, teamsyncd   from src/sonic-swss
#
# usage: KERNEL_SRC=<linux-6.12.105 build tree> CROSS_COMPILE=<its toolchain prefix> \
#        build-lag.sh <out.tar.gz>
# Build-host packages: libdaemon-dev libjansson-dev libnl-3-dev
# libnl-genl-3-dev libnl-route-3-dev libnl-cli-3-dev, autoconf, libtool.
set -euo pipefail
OUT=$(realpath -m "${1:?usage: build-lag.sh <out.tar.gz>}")
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
SWSS=$TOP/src/sonic-swss
KMOD=$TOP/platform/nosaic-broadcom/kernel-modules/team
LIBTEAM_VERSION=1.31
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT

# libteam + SONiC's patches
curl -fsSL -o "$W/libteam.tgz" \
    "https://github.com/jpirko/libteam/archive/refs/tags/v$LIBTEAM_VERSION.tar.gz"
tar xzf "$W/libteam.tgz" -C "$W"
LT=$W/libteam-$LIBTEAM_VERSION
grep -v '^#' "$TOP/src/libteam/patch/series" | while read -r p; do
    [ -n "$p" ] && patch -d "$LT" -p1 -s < "$TOP/src/libteam/patch/$p"
done
(cd "$LT" && ./autogen.sh && ./configure --prefix=/usr --sysconfdir=/etc \
    --localstatedir=/var --disable-static && make -j"$(nproc)") >"$W/libteam.log" 2>&1 ||
    { tail -20 "$W/libteam.log" >&2; exit 1; }

# teammgrd, teamsyncd
make -C "$SWSS/cfgmgr" teammgrd >/dev/null
make -C "$SWSS/teamsyncd" teamsyncd >/dev/null

# team.ko and modes
"$KMOD/build.sh" >/dev/null

P=$W/pkg; mkdir -p "$P/team/bin" "$P/team/lib" "$P/team/ko"
cp "$LT/teamd/.libs/teamd" "$LT/utils/.libs/teamdctl" "$P/team/bin/"
cp -L "$LT/libteam/.libs/libteam.so.5" "$LT/libteamdctl/.libs/libteamdctl.so.0" "$P/team/lib/"
cp "$KMOD"/*.ko "$P/team/ko/"
cp "$SWSS/cfgmgr/.libs/teammgrd" "$SWSS/teamsyncd/.libs/teamsyncd" "$P/"
for b in "$P/team/bin/teamd" "$P/team/bin/teamdctl" "$P/teamsyncd"; do
    LD_LIBRARY_PATH="$P/team/lib" ldd "$b" | awk '$3 ~ /^\// {print $3}'
done | sort -u | while read -r l; do
    case "${l##*/}" in
        libc.so*|libm.so*|libdl.so*|libpthread.so*|librt.so*|ld-linux*|libstdc++*|libgcc_s*) ;;
        libteam.so*|libteamdctl.so*) ;;
        libswsscommon.so*|libhiredis.so*) ;;   # already in /opt (swss payload)
        *) cp -L "$l" "$P/team/lib/" ;;
    esac
done
ls "$P/team/lib" >&2

tar czf "$OUT" -C "$P" team teammgrd teamsyncd
ls -la "$OUT" >&2
