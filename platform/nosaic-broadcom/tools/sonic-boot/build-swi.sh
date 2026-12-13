#!/bin/bash
# Builds sonic-boot.swi for the Arista 7050TX-64: the same kernel and the same
# tiny initrd (a static busybox and ./init) as build-nbi.sh, packed as the SWI
# Arista's bootloader (Aboot) boots. Everything else is read from flash:/sonic/
# at boot, as on the Nexus 3172TQ.
#
# usage: NETBOOT=<tree> build-swi.sh <out.swi>
#   NETBOOT   a nosaic-switch build tree. NOSaic builds ONE x86_64 kernel for
#             every board (recipes/linux), so the 3172TQ's netboot kernel --
#             the one kernel-modules/ is built against -- boots here too:
#               $NETBOOT/out/images/cisco-n3172tq/netboot/vmlinuz
#               $NETBOOT/.cache/pkg/busybox/x86_64/stage/bin/busybox
#   KERNEL, BUSYBOX   override either path.
#   EXTRA_PARAMS      appended to the kernel command line; a netboot SWI
#                     carries init's sonic_src=/sonic_ip=/sonic_gw=/sonic_mac=
#                     here (see init, and ../lab/prep-a7050tx64.sh).
#
# The SWI format is NOSaic's (internal/boot/aboot.go), read off two EOS SWIs:
# a zip, every member STORED, `version` first; Aboot runs `boot0`, which
# kexecs the kernel. boot0 below is written for this tool. How to boot it
# without changing what the switch boots by default is in README.md.
set -euo pipefail
OUT=$(realpath -m "${1:?usage: NETBOOT=<tree> build-swi.sh <out.swi>}")
HERE=$(cd "$(dirname "$0")" && pwd)
KERNEL=${KERNEL:-${NETBOOT:?set NETBOOT or KERNEL and BUSYBOX}/out/images/cisco-n3172tq/netboot/vmlinuz}
BUSYBOX=${BUSYBOX:-$NETBOOT/.cache/pkg/busybox/x86_64/stage/bin/busybox}
command -v zip > /dev/null || { echo "build-swi.sh needs zip" >&2; exit 1; }
file -b "$BUSYBOX" | grep -q "statically linked" || { echo "$BUSYBOX is not static" >&2; exit 1; }
file -b "$KERNEL" | grep -o "version [^ ]*.*UTC [0-9]*" >&2

W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
R=$W/root
mkdir -p "$R"/{bin,dev,proc,sys,tmp,mnt,opt}
cp "$BUSYBOX" "$R/bin/busybox"
ln -s busybox "$R/bin/sh"
install -m 755 "$HERE/init" "$R/init"
(cd "$R" && find . | cpio -o -H newc --owner=0:0 --quiet | gzip -9) > "$W/sonic-initrd"
cp "$KERNEL" "$W/sonic-kernel"

# The board's kernel arguments, NOSaic's for this board (board.yml
# kernel_params) less its userspace-BDE DMA reservation, which the kernel BDE
# used here does not need. iomem=relaxed is required: libsai-nosaic maps the
# board controller's MDIO accelerators through /dev/mem (phybus.c), and the
# kernel refuses that mapping without it -- silently, as dark copper ports.
# sonic_board= tells ../sonic-boot/init which board this is.
echo "console=ttyS0,9600n8 panic=10 reboot=p iomem=relaxed rdinit=/init sonic_board=a7050tx64${EXTRA_PARAMS:+ $EXTRA_PARAMS}" \
    > "$W/kernel-params"

cat > "$W/boot0" <<'BOOT0'
#!/bin/sh
# Sonic-NOSaic stage 0 for Aboot (build-swi.sh). Aboot runs this from inside
# the SWI and exports swipath (it is not an argument); its job is to kexec
# our kernel, since Aboot is already running a kernel of its own.
set -e
: "${swipath:=$0}"
echo "Sonic-NOSaic boot for the Arista 7050TX-64"
rm -f /tmp/sonic-kernel /tmp/sonic-initrd /tmp/kernel-params
if [ -d "$swipath" ]; then
    cp "$swipath/sonic-kernel" "$swipath/sonic-initrd" "$swipath/kernel-params" /tmp/
else
    unzip -oq "$swipath" sonic-kernel sonic-initrd kernel-params -d /tmp
fi
CMDLINE=$(cat /tmp/kernel-params)
echo "Sonic-NOSaic: cmdline: $CMDLINE"
kexec --load /tmp/sonic-kernel --initrd=/tmp/sonic-initrd --append="$CMDLINE"

# "boot --testonly <swi>": everything above proved the SWI unpacks and the
# kernel stages; return to the Aboot prompt without jumping.
[ -z "${testonly}" ] || { echo "Sonic-NOSaic: staged, not booting (testonly)"; exit 0; }

# As the vendor's boot0 does, and after the testonly exit so a dry run
# leaves the port as it found it: bringing the management port up makes
# Aboot's tg3 copy the MAC from the board controller into the NIC, and
# bringing it down stops the NIC DMA-ing into memory the next kernel owns.
ip link set "${NETDEV:-ma1}" up 2>/dev/null || true
ip link set "${NETDEV:-ma1}" down 2>/dev/null || true
sync
kexec --exec
BOOT0
chmod 755 "$W/boot0"

# Aboot's own fields, as NOSaic sets them. BLESSED=1 lets an unsigned SWI
# boot. SWI_VERSION is parsed by Aboot as an EOS version and refused below
# 4.14.7, so it carries a value that passes and is not a real EOS release.
# SWI_MAX_HWEPOCH=1 is NOSaic's default; this board's epoch is unread, and a
# wrong value is a visible refusal, not a hang.
cat > "$W/version" <<EOF
BLESSED=1
SWI_VERSION=4.99.0
SWI_RELEASE=sonic-nosaic
SWI_FLAVOR=DEFAULT
SWI_VARIANT=US
SWI_MAX_HWEPOCH=1
SONIC_NOSAIC_BOARD=a7050tx64
EOF

rm -f "$OUT"
(cd "$W" && zip -0 -q -X "$OUT" version boot0 sonic-kernel sonic-initrd kernel-params)
ls -la "$OUT" >&2
