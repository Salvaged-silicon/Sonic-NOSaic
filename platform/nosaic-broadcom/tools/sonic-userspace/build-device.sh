#!/bin/bash
# Pack a board's device/ directory for the switch (sonic-setup.sh unpacks it
# under /usr/share/sonic/device).
# usage: build-device.sh <out.tar.gz> [board]
#   board  n3172tq (default) or a7050tx64. The 7050TX-64's generated files
#          (port_config.ini, config.bcm, platform.json) must exist first:
#          device/arista/x86_64-arista_7050tx_64-r0/mk-config.sh.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
case ${2:-n3172tq} in
  n3172tq)   V=cisco;  P=x86_64-cisco_n3172tq-r0;    SKU=Nexus-3172TQ ;;
  a7050tx64) V=arista; P=x86_64-arista_7050tx_64-r0; SKU=Arista-7050TX-64 ;;
  *) echo "unknown board ${2}" >&2; exit 1 ;;
esac
for f in "$P/$SKU/port_config.ini" "$P/$SKU/sai.profile" "$P/platform.json"; do
    [ -s "$TOP/device/$V/$f" ] || { echo "missing device/$V/$f (generated? see mk-config.sh)" >&2; exit 1; }
done
bcm=$(sed -n 's|^SAI_INIT_CONFIG_FILE=/usr/share/sonic/hwsku/||p' "$TOP/device/$V/$P/$SKU/sai.profile")
[ -s "$TOP/device/$V/$P/$SKU/$bcm" ] || { echo "missing device/$V/$P/$SKU/$bcm" >&2; exit 1; }
tar -C "$TOP/device/$V" --exclude=__pycache__ --exclude="*.pyc" \
    --exclude=mk-config.sh --exclude=platform-chassis.json --exclude=.gitignore \
    -czf "$1" "$P"
tar -tzf "$1" | wc -l
