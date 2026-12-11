# Rebuilding `n3172tq-saiNN.nbi`

**This gap is closed.** The tool already lives in this repo, already works,
and is already committed:

```
platform/nosaic-broadcom/tools/nbi-build/   (main.go, nbi.go, go.mod)
```

Everything below this point used to be speculation about reconstructing a
build process from a generic Perl tool. It wasn't the right tool, and that
path is kept only as a dead-end warning at the bottom. Build with the real
one:

## The recipe

```sh
cd platform/nosaic-broadcom/tools/nbi-build
go build

# kernel: the UNSHIMMED bzImage straight out of the netboot build --
# NOT extracted from an already-built .nbi (the shim can't be applied twice,
# and re-running it on an already-shimmed kernel fails loudly: "startup_32
# does not begin as expected").
#
# e.g. out/images/cisco-n3172tq/netboot/vmlinuz from this board's own
# `make netboot BOARD=cisco-n3172tq` build output (nosaic-switch /
# nosaic-gateway / nosaic-n3172tq-verify all produce one at that path).
# Confirm it's the right build with `file`: the embedded version banner
# ("... #1 SMP PREEMPT_DYNAMIC <date>") must match `uname -a` on whatever
# you're trying to reproduce.

./nbi-build \
  -kernel  /path/to/vmlinuz \
  -initrd  /path/to/initrd.img \
  -cmdline "console=ttyS0,9600 rdinit=/init" \
  -out     n3172tq-saiNN.nbi
```

`-cmdline` is only the *base* command line -- `rdinit=/init` for our minimal
test initrd, or the board's real `console=.../ignore_loglevel/memmap=.../
iomem=relaxed` line for a full NOSaic boot. The tool unconditionally appends
its own `earlyprintk=serial,ttyS0,9600 nokaslr` to whatever you pass (see
`nbiWrapperCmdline` in `nbi.go`) -- both are required for this loader (see
"Why this exists" below), so don't pass them yourself or they'll appear
twice.

Then:

```sh
sudo cp n3172tq-saiNN.nbi /srv/tftp/
```

```
loader> debug 3
loader> boot tftp://<tftp-server>/n3172tq-saiNN.nbi
```

**Confirmed on real hardware 2026-12-10** (run89): kernel booted to
`Run /init`, and the full `sai_test` suite passed including the port-53
bring-up and the port-53-specific bridge/VLAN/FDB round-trip that this
rebuild existed to validate:

```
SAI-TEST-RESULT: OK (switch created)
SAI-PORT-TEST-RESULT: OK
SAI-PORT49-BRINGUP-RESULT: OK
SAI-PORT53-BRINGUP-RESULT: OK
SAI-DEFAULT-BRIDGE-TEST-RESULT: OK
SAI-DEFAULT-VLAN-TEST-RESULT: OK
SAI-DEFAULT-FDB-TEST-RESULT: OK
SAI-PORT53-BRIDGE-TEST-RESULT: OK
SAI-PORT53-VLAN-TEST-RESULT: OK
SAI-PORT53-FDB-TEST-RESULT: OK
SAI-L3-TEST-RESULT: OK
SAI-HOSTIF-TEST-RESULT: OK
SAI-STP-TEST-RESULT: OK
```

## The initrd

Ordinary gzip'd `cpio` (`newc`), nothing hardware-specific about it. Repack
with `opt/{config.bcm,libsai.so,nosaic_bde.ko,nosaic_user_bde.ko,sai_test}`
staged under a root tree:

```sh
cd initrd_root && find . | cpio -o -H newc 2>/dev/null | gzip -9 > ../initrd_saiNN.img
```

## Why this exists: Cisco's loader isn't a normal mknbi consumer

`nbi-build`'s own doc comment and `nbi.go` carry the full reasoning; the
short version, for anyone tempted to reach for a generic tool instead:

- The loader parses **at most 4** segment descriptors (a 5th reads past
  where it stops looking and comes back as garbage -- `Load Address Range
  Check Failed`), and it does its own Linux boot sequence
  (`rom_loader_linux_boot`), so it needs none of `mknbi-linux`'s real-mode
  stub, params segment, or vendorinfo segment. Exactly 3 segments: vtag 17
  (boot sector, **exactly** 512 bytes), vtag 20 (kernel body, tail-padded),
  vtag 21 (initrd, optional).
- The kernel command line isn't carried in any container segment at all --
  the loader builds its own `boot_params` and points `cmd_line_ptr` at a
  command line of its own making, which can't be influenced from outside.
  `nbi-build` patches a small position-independent shim into the kernel
  image's own `startup_32` padding (between the 32-bit entry and
  `startup_64`'s mandatory 0x200 offset) that overwrites `cmd_line_ptr`
  itself, before the kernel ever reads it. This is also why `earlyprintk=`
  and `nokaslr` are non-negotiable: without `earlyprintk=` the decompressor's
  console is VGA-only, so any failure before the kernel's own serial driver
  attaches is completely silent; with KASLR on, the kernel's randomized
  physical placement can land on top of where the loader already put the
  initrd.
- `efi_loader_signature` at `boot_params+0x1c0`: the loader writes `"EL64"`
  there but never writes the matching `efi_systab_hi`, so the kernel's own
  EFI RSDP lookup walks half a pointer. The shim zeroes that field.

## The loader's TFTP client silently corrupts anything past ~32 MiB

**Found 2026-12-10, building a syncd/redis/saiplayer-enabled image (~94 MiB
total).** The image boots, the kernel runs fine, but files inside the initrd
start going missing with no error: `insmod: not found`, then
`libsai.so: cannot open shared object file` for `sai_test` itself -- a file
that was present and working in every smaller build. Reproduced three times
in a row on the exact same file (two retries, same corruption), which rules
out one-off packet loss.

A packet capture of the loader's TFTP fetch (`tcpdump port 69`, read with
`tshark -Y tftp`) shows the client requesting and getting OACK'd on
`blksize=512` -- plain RFC 1350, 16-bit block numbers, no large-block
extension -- and shows every block through the end of the file correctly
acknowledged, Wireshark's reconstructed block count climbing past 65535
with no gap. The transport layer looks clean. The likely bug is one level
up: the loader almost certainly computes each block's destination address
as `block_number_on_wire * 512` without correcting for the 16-bit wraparound
at block 65536 (**exactly 32 MiB = 65536 * 512**), so every block after the
first wrap gets written back near the start of the load buffer instead of
appended -- overwriting, not corrupting in place, which is why the kernel
and the *start* of the initrd (early in cpio order: `/dev`, `/bin`, the
original `sai_test`-only payload) still comes up fine while anything added
later in the archive (new library/binary copies, done after the original
image was staged) silently loses its bytes.

**Practical ceiling: keep the combined kernel + initrd `.nbi` safely under
32 MiB.** This was never hit before because every prior image (`sai75`
through `sai88-v2`, ~24-38 MiB) happened to fit. It was hit immediately on
the first image built to carry `syncd` + `redis-server` + `saiplayer` +
their shared-library closure, which is ~94 MiB uncompressed/packed --
nearly 3x over.

**Scoping OpenBCM's build to Trident II only: tried properly, ruled out
empirically, 2026-12-10.** `libsai.so` is ~98 MiB stripped because
`platform/nosaic-broadcom/libsai-nosaic/Makefile` links *every* `.a`
OpenBCM's `unix-linux-64` build produces (~90 archives: Katana, Herc,
Humv, Scorpion, Saber2, Triumph/2/3, Titan/2, XGS4/5, etc.) -- but
several of those (`triumph2`/`titan`/`katana`/`enduro` at least) are
already-confirmed genuine shared-code prerequisites of the Trident II
driver (see README.md), not a scoping oversight, so whole libraries can't
just be dropped. Rebuilt the *entire* SDK with
`-ffunction-sections -fdata-sections` (persisted in
`OpenBCM/sdk-6.5.27/make/Make.local`, which also needed the GCC13
`-Wno-error` list moved into it -- see that file and README.md) plus
`-Wl,--gc-sections` on libsai-nosaic's final link, this time with every
input file section-granular, not just our own 14 sources. Stripped
result: 98,665,272 bytes without it vs. 98,458,392 with it -- 0.2%, not
the order of magnitude needed. Read `src/bcm/dispatch.c` to find out why
rather than just accept the number: every chip family's function address
goes into one always-live static dispatch array, so the linker can never
treat any of it as dead code, at any granularity -- it's how OpenBCM's
runtime chip dispatch is built, not a missing flag. Shrinking it further
would mean excluding whole chip families' dispatch-table entries at the
generated-source level -- real modification of vendored code, which this
project's own convention (see the main repo README's "Read theirs by
file:line; do not copy from it") argues against doing lightly.

**So: anything that needs syncd/redis/saiplayer on real hardware needs a
transfer path other than baking it into the `.nbi`'s initrd.**

## Solved, 2026-12-10: stage the big payload on bootflash, boot a tiny NBI

The loader's `boot` command accepts `[<device>:][<partition>:]<path>` with
`device` one of `bootflash: | slot0: | usb1: | usb2:`, not just
`tftp://<server>/<file>` (`help boot` at the `loader>` prompt). That looked
like an easy fix -- stage the ~94 MiB combined image on `bootflash:` and
`boot bootflash:n3172tq-sai89.nbi` instead of over TFTP -- but it hit the
**identical** corruption, byte-for-byte: an md5sum of the file taken from
inside the booted (corrupted) Linux, by mounting bootflash's own ext2
partition (`/dev/sda3`, see below) and reading it back with the kernel's
own block I/O, matched the source file exactly. So the bug isn't in the
loader's TFTP client specifically -- it's in whatever single internal
routine the loader uses to copy an NBI segment into RAM, called by both
the TFTP path and the local-storage path alike. There is no way to get
a single NBI over ~32 MiB into this loader's boot path, full stop,
regardless of source.

The fix that actually works: keep the **booted** `.nbi` tiny (kernel +
a minimal initrd with just `busybox`/`sh`, the kernel modules, `sai_test`,
and `config.bcm` -- no `libsai.so`, no `syncd`/`saiplayer`/`redis`, no
`.so` closure), and have that minimal `init` pull the big payload in
*after* boot, straight off bootflash's own storage, via the kernel's own
SCSI/block-device driver -- never through the loader's NBI mechanism at
all:

```sh
# init, before insmod'ing the BDE modules or running sai_test:
busybox mknod -m 660 /dev/sda3 b 8 3   # bootflash's ext-fs partition
busybox mkdir -p /mnt/bf
# ext4, not ext2: repeated abrupt power cycles leave this filesystem's
# journal dirty, needing recovery on mount. -t ext2 refuses that outright
# (EINVAL, no kernel log at all); -t ext4 does the recovery automatically
# even for a read-only mount request. The kernel's own block-device
# enumeration also takes a couple seconds after boot -- retry rather than
# assume /dev/sda3 is ready immediately.
i=0
while [ $i -lt 15 ]; do
    busybox mount -t ext4 -o ro /dev/sda3 /mnt/bf 2>/dev/null && break
    i=$((i+1)); busybox sleep 1
done
busybox tar -xzf /mnt/bf/sai-payload.tar.gz -C /
# sai_test's RUNPATH is $ORIGIN/.. ($ORIGIN=/opt, so /) -- it looks for
# libsai.so at /, not /opt/libsai.so. Confirmed via readelf -d.
busybox ln -sf /opt/libsai.so /libsai.so
```

Getting the payload tarball onto bootflash in the first place still needs
a transfer that isn't the loader's: use NX-OS's own `copy tftp:
bootflash:` (its TFTP client is a completely separate implementation from
the loader's, unaffected by this bug -- confirmed by copying both the
~94 MiB combined image and the ~78 MiB payload tarball this way and
matching sizes/checksums every time). One catch: NX-OS's `mgmt0` may be
configured with a gateway that isn't actually live on this port's VLAN
(this unit's came up as `<dhcp-assigned-ip>/24` via `<other-gw>`, unreachable) --
check `ping <gw> vrf management` first; the loader's own `show gw`/`show
ip` report the subnet that *is* routed to the build host, and
reconfiguring `mgmt0` to match (same physical port, independent IP
config between the loader and NX-OS) fixes it.

```
switch# copy tftp://<build-host>/n3172tq-sai90-small.nbi bootflash:n3172tq-sai90-small.nbi vrf management
switch# copy tftp://<build-host>/sai-payload.tar.gz bootflash:sai-payload.tar.gz vrf management
```
```
loader> boot tftp://<build-host>/n3172tq-sai90-small.nbi
```
(The now-tiny NBI is small enough to boot over TFTP directly again --
bootflash staging is only needed for the big payload tarball.)

**Confirmed on real hardware 2026-12-10**: full `sai_test` suite passes
end to end with this split -- `SAI-TEST-RESULT: OK`, both port bring-ups,
default and port53 bridge/VLAN/FDB, L3, hostif, STP,
`NOSAIC-INIT-TEST-EXIT=0` -- after also fixing a second, unrelated bug
this split boot path exposed: see the `sal_boot_flags_set(0)` fix and
comment in `libsai-nosaic/src/sai_switch.c`'s `do_attach()` (chip memory
was never being cleared before SER got enabled, because this build's
`-DPLISIM` made the SDK think it was running in simulation).

## Dead end, kept as a warning: `mknbi-insieme` is the wrong tool

Cisco's `/isan/bin/mknbi-insieme` (a vendored copy of Ken Yap's GPL
`mknbi-linux`, extracted into `cisco-re`'s reverse-engineering tree) looks
like an obvious candidate -- the first bytes of every working `.nbi` even
carry its version string, `mknbi-linux-1.2-6` (both tools write that same
tag into the header; `nbi-build` does it for loader-compatibility reasons,
not because it's actually that code). Building with it directly produces an
image the loader's own TFTP boot path rejects outright:

```
error: ERROR: No signature, md5sum found
```

Cisco's loader checks for an image built in the exact 3-or-4-segment shape
above; the generic tool's 5-6 segment, params-segment-based output doesn't
match it, regardless of what's passed as `--vendorinfo=`. Don't spend time
on `--append=` vs `--param=` or vendorinfo file contents down this path --
the whole segment layout is the problem, not any one flag.
