#!/bin/sh
# Run on the switch: chooses what the vendor loader autoboots, by editing
# its menu, boot/grub/menu.lst.local, on both partitions NX-OS keeps it on
# (sda5 and sda6, which mirror each other).
#   boot-menu.sh show    print both menus
#   boot-menu.sh sonic   autoboot bootflash:/sonic-boot.nbi; NX-OS stays as
#                        the second entry and on the disk
#   boot-menu.sh nxos    put NX-OS's own menu back
# The first "sonic" saves NX-OS's menu as menu.lst.local.nxos beside it;
# "nxos" copies that back. NX-OS also rewrites the menu itself from its boot
# variables when it saves its configuration.
B=busybox
case "$1" in show|sonic|nxos) ;; *) echo "usage: boot-menu.sh show|sonic|nxos"; exit 2 ;; esac
$B mkdir -p /mnt/bm
for n in 5 6; do
    $B mknod -m 660 /dev/sda$n b 8 $n 2>/dev/null
    if [ "$1" = show ]; then $B mount -t ext4 -o ro /dev/sda$n /mnt/bm || exit 1
    else $B mount -t ext4 /dev/sda$n /mnt/bm || exit 1; fi
    M=/mnt/bm/boot/grub/menu.lst.local
    case "$1" in
    sonic)
        [ -f $M.nxos ] || $B cp $M $M.nxos
        { $B grep -v "^title\|^boot" $M.nxos
          echo "title bootflash:/sonic-boot.nbi"
          echo "boot bootflash:/sonic-boot.nbi"
          $B grep "^title\|^boot" $M.nxos; } > $M.new && $B mv $M.new $M ;;
    nxos)
        [ -f $M.nxos ] && $B cp $M.nxos $M ;;
    esac
    echo "== sda$n"; $B cat $M
    $B sync; $B umount /mnt/bm
done
