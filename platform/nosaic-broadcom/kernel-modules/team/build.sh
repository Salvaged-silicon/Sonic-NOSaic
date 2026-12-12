#!/bin/sh
# Builds team.ko and its mode modules against the switch's kernel tree.
# usage: KERNEL_SRC=/path/to/linux-6.12.105 ./build.sh
set -e
cd "$(dirname "$0")"
: "${KERNEL_SRC:?set KERNEL_SRC to the build tree of the switch kernel}"
cp "$KERNEL_SRC"/drivers/net/team/*.c "$KERNEL_SRC"/drivers/net/team/*.h .
# CROSS_COMPILE: the toolchain the kernel was built with, e.g.
# <nosaic-n3172tq-verify>/toolchain/x86_64/bin/x86_64-nosaic-linux-gnu-
make -C "$KERNEL_SRC" M="$(pwd)" CONFIG_NET_TEAM=m ${CROSS_COMPILE:+CROSS_COMPILE=$CROSS_COMPILE} modules
