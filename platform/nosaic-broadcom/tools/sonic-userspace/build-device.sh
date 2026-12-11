#!/bin/bash
# Pack device/cisco/x86_64-cisco_n3172tq-r0 for the netboot switch
# (sonic-setup.sh unpacks it under /usr/share/sonic/device).
# usage: build-device.sh <out.tar.gz>
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../../.." && pwd)
tar -C "$TOP/device/cisco" --exclude=__pycache__ --exclude="*.pyc" -czf "$1" x86_64-cisco_n3172tq-r0
tar -tzf "$1" | wc -l
