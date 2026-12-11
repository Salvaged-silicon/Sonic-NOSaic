#!/bin/sh
# Instantiate the N3172TQ's platform i2c devices; the board has no device tree
# or ACPI description of them. Same parts and locations as NOSaic's board.yml
# (nosaic-switch/platform/cisco-n3172tq/board.yml):
#   i801 SMBus -> PCA9548 mux @0x70
#     channel 0: ADT7462 @0x58 (4 temps + 4 fans), 24c512 IDPROM @0x52
#     channel 2: PSU2 PMBus @0x5b;  channel 3: PSU1 PMBus @0x5b
# Not created, deliberately: the PSU FRU EEPROMs @0x53 (size unknown) and the
# PCA9539 expanders (QSFP control lines, bit map unknown -- never drive them).
#
# The netboot kernel has pca954x and at24 built in; adt7462, pmbus_core and
# pmbus are modules (from NOSaic's kernel tree, same build), loaded from
# $MODDIR because the image has no /lib/modules.
#
# Idempotent. Prints one line per device; exit 1 if any device has no driver
# bound (created-but-unbound means the sensor silently doesn't exist).
SYS=/sys/bus/i2c/devices
MODDIR=${MODDIR:-/opt/py/modules}
B=busybox
rc=0

parent=
for a in /sys/bus/i2c/devices/i2c-*; do
    # The name carries the I/O base: "SMBus I801 adapter at efa0".
    case "$($B cat "$a/name" 2>/dev/null)" in
        "SMBus I801 adapter"*) parent=${a##*i2c-}; break ;;
    esac
done
[ -n "$parent" ] || { echo "platform-init: no SMBus I801 adapter" >&2; exit 1; }

load() { # module; built-in or already loaded is fine
    $B grep -q "^$1 " /proc/modules && return 0
    $B modprobe "$1" 2>/dev/null && return 0
    [ -f "$MODDIR/$1.ko" ] && $B insmod "$MODDIR/$1.ko" && return 0
    return 0   # built in, or missing: new() reports an unbound device
}
new() { # bus addr(hex, 2 digits) driver note
    if [ ! -e "$SYS/$1-00$2" ]; then
        echo "$3 0x$2" > "$SYS/i2c-$1/new_device" 2>/dev/null ||
            { echo "platform-init: FAILED to add $3 at 0x$2 on i2c-$1 ($4)" >&2; rc=1; return 1; }
    fi
    if [ -e "$SYS/$1-00$2/driver" ]; then
        echo "platform-init: $4: $3 at 0x$2 on i2c-$1"
    else
        echo "platform-init: $4: $3 at 0x$2 on i2c-$1 has NO DRIVER BOUND" >&2; rc=1; return 1
    fi
}
chan() { # mux channel -> adapter number
    l=$($B readlink -f "$SYS/$parent-0070/channel-$1" 2>/dev/null) && echo "${l##*i2c-}"
}

# The mux first, set to disconnect when idle. Otherwise the channel last used
# stays connected to the parent bus, and a driver with a detect() routine
# (adt7462 has one) finds the chip on the PARENT bus and binds it there
# (0-0058) -- where its reads depend on whichever channel happens to be
# selected, and where it blocks creating the real device on channel 0.
# Seen on the switch, 2026-12-11.
new "$parent" 70 pca9548 "board mux" || exit 1
echo -2 > "$SYS/$parent-0070/idle_state" 2>/dev/null ||
    echo "platform-init: could not set mux idle_state to disconnect" >&2
if [ -e "$SYS/$parent-0058" ]; then
    # A stray parent-bus ADT7462 from an earlier detect: unloading the driver
    # removes auto-detected clients.
    $B rmmod adt7462 2>/dev/null
fi

for m in adt7462 pmbus_core pmbus; do load $m; done
c0=$(chan 0); c2=$(chan 2); c3=$(chan 3)
[ -n "$c0" ] && [ -n "$c2" ] && [ -n "$c3" ] || { echo "platform-init: mux channels missing" >&2; exit 1; }
new "$c0" 58 adt7462 "temperatures + fans"
new "$c0" 52 24c512 "system IDPROM"
new "$c3" 5b pmbus "PSU1"
new "$c2" 5b pmbus "PSU2"
if [ -e "$SYS/$parent-0058" ]; then
    echo "platform-init: ADT7462 also bound on the parent bus (i2c-$parent) -- check the mux idle_state" >&2
    rc=1
fi
exit $rc
