#!/bin/sh
# Builds the nosaic_bde.ko kernel module via the standard out-of-tree kbuild
# entry point - the same idiom platform/broadcom/sonic-platform-modules-accton
# uses against SONiC's own kernel (debian/rules there: `make -C
# $(KERNEL_SRC)/build M=... modules`). Deliberately NOT OpenBCM's own
# per-reference-board Makefiles - see ../../README.md.
#
# KVERSION defaults to the running kernel (smoke-test use); for a real
# Sonic-NOSaic build, pass the target kernel's version:
#   KVERSION=6.12.94-amd64 KERNEL_SRC=/path/to/kernel/build ./build.sh
set -e
cd "$(dirname "$0")"

./link-sources.sh

# For the N3172TQ netboot kernel (6.12.105, built by NOSaic's crosstool-NG
# GCC 15.2; host gcc-13 rejects its -fmin-function-alignment):
#   PATH=~/projects/nosaic-switch/toolchain/x86_64/bin:$PATH \
#   CROSS_COMPILE=x86_64-nosaic-linux-gnu- \
#   KERNEL_SRC=~/projects/nosaic-switch/.cache/pkg/linux/x86_64/src/linux-6.12.105 ./build.sh
KVERSION="${KVERSION:-$(uname -r)}"
KERNEL_SRC="${KERNEL_SRC:-/lib/modules/$KVERSION/build}"

if [ ! -d "$KERNEL_SRC" ]; then
	echo "error: KERNEL_SRC ($KERNEL_SRC) does not exist - install headers for $KVERSION, or pass KERNEL_SRC=..." >&2
	exit 1
fi

make -C "$KERNEL_SRC" M="$(pwd)" modules
