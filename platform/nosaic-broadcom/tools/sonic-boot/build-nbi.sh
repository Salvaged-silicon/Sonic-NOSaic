#!/bin/bash
# Builds sonic-boot.nbi: the board kernel plus a tiny initrd (a static
# busybox and ./init). Everything else is read from bootflash at boot.
#
# usage: NETBOOT=<tree> build-nbi.sh <out.nbi>
#   NETBOOT   a nosaic-switch-style build tree for cisco-n3172tq, which
#             holds both inputs (the kernel the bde/knet/team modules were
#             built against, and the static busybox from the same build):
#               $NETBOOT/out/images/cisco-n3172tq/netboot/vmlinuz
#               $NETBOOT/.cache/pkg/busybox/x86_64/stage/bin/busybox
#   KERNEL, BUSYBOX   override either path.
set -euo pipefail
OUT=$(realpath -m "${1:?usage: NETBOOT=<tree> build-nbi.sh <out.nbi>}")
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL=${KERNEL:-${NETBOOT:?set NETBOOT or KERNEL and BUSYBOX}/out/images/cisco-n3172tq/netboot/vmlinuz}
BUSYBOX=${BUSYBOX:-$NETBOOT/.cache/pkg/busybox/x86_64/stage/bin/busybox}
file -b "$BUSYBOX" | grep -q "statically linked" || { echo "$BUSYBOX is not static" >&2; exit 1; }
file -b "$KERNEL" | grep -o "version [^ ]*.*UTC [0-9]*" >&2

W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
R=$W/root
mkdir -p "$R"/{bin,dev,proc,sys,tmp,mnt,opt}
cp "$BUSYBOX" "$R/bin/busybox"
ln -s busybox "$R/bin/sh"
install -m 755 "$HERE/init" "$R/init"
(cd "$R" && find . | cpio -o -H newc --owner=0:0 --quiet | gzip -9) > "$W/initrd.img"

(cd "$HERE/../nbi-build" && go build -o "$W/nbi-build" .)
"$W/nbi-build" -kernel "$KERNEL" -initrd "$W/initrd.img" \
    -cmdline "console=ttyS0,9600 rdinit=/init" -out "$OUT"
ls -la "$OUT" >&2
