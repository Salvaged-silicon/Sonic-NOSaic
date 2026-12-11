#!/bin/sh
# Run on the switch (any Linux booted on it, e.g. the lab netboot): copies
# the boot set from the TFTP server onto bootflash, following the manifest
# sonic-stage.list ("<tftp name> <bootflash name>" per line; names starting
# with / go to bootflash's root, the rest into bootflash:sonic/). Writes
# only those files. Prints STAGE_DONE, or STAGE_FAILED and the file.
#   TFTP   the server
#   LIST   the manifest to follow (default sonic-stage.list)
B=busybox; T=${TFTP:?set TFTP}
$B mknod -m 660 /dev/sda3 b 8 3 2>/dev/null
$B mkdir -p /mnt/bfw
$B mount -t ext4 /dev/sda3 /mnt/bfw || { echo "STAGE_FAILED: mount"; exit 1; }
$B mkdir -p /mnt/bfw/sonic
$B tftp -g -r ${LIST:-sonic-stage.list} -l /tmp/stage.list $T || { echo "STAGE_FAILED: ${LIST:-sonic-stage.list}"; $B umount /mnt/bfw; exit 1; }
rc=0
while read -r src dst; do
    [ -z "$src" ] && continue
    case "$dst" in /*) out=/mnt/bfw$dst ;; *) out=/mnt/bfw/sonic/$dst ;; esac
    if $B tftp -g -r "$src" -l "$out.part" $T && $B mv "$out.part" "$out"; then
        echo "staged $dst $($B md5sum < "$out" | $B cut -c1-32)"
    else
        echo "STAGE_FAILED: $src"; $B rm -f "$out.part"; rc=1; break
    fi
done < /tmp/stage.list
$B sync; $B df -h /mnt/bfw | $B tail -1
$B umount /mnt/bfw
[ $rc = 0 ] && echo STAGE_DONE
