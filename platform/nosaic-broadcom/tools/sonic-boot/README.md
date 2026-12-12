# sonic-boot: SONiC from bootflash, across reboots

The lab flow (`../lab/hwsonic.sh`) netboots a test image and then drives
SONiC up over the console, with every payload fetched by TFTP. A power cycle
loses all of it. This directory makes the switch come back by itself:

```
power on -> vendor loader -> menu.lst.local -> boot bootflash:/sonic-boot.nbi
  -> init: mount bootflash read-only, eth0 from site.env, unpack payloads
  -> sonic-setup.sh (SRC=bootflash:sonic/) -> sonic-start.sh
  -> syncd -> orchagent (APPLY VIEW) -> swss daemons, teamd, FRR, bgpcfgd, pmon
```

NX-OS stays on the disk, untouched: SONiC lives in `bootflash:sonic/` and
`bootflash:/sonic-boot.nbi`, and the only file outside them that changes is
the loader's menu, which `boot-menu.sh nxos` puts back.

## Files

| File | Runs on | What it does |
|---|---|---|
| `init` | switch | The NBI's `/init`. Mounts `/dev/sda3` (bootflash) read-only, reads `sonic/site.env`, configures eth0, unpacks `sai-payload` to `/`, the orchagent payload, bgpcfgd's Python and `opt-overlay` to `/opt`, loads the BDE modules, starts redis, then runs `sonic-setup.sh` and `sonic-start.sh` with `SRC=/mnt/bf/sonic`. Leaves a shell on the console. |
| `build-nbi.sh <out.nbi>` | build host | Kernel plus an initrd of a static busybox and `init`, packed by `../nbi-build`. `NETBOOT` names the build tree that holds both inputs (the kernel the modules were built for). About 16 MB, under the loader's ~32 MiB NBI limit. |
| `stage-bootflash.sh` | switch | Copies the files named in `sonic-stage.list` from the TFTP server to bootflash (`/name` = bootflash root, else `sonic/`), printing an md5 per file. Writes nothing else. |
| `boot-menu.sh show\|sonic\|nxos` | switch | Edits `boot/grub/menu.lst.local` on sda5 and sda6 (NX-OS keeps two copies). `sonic` saves NX-OS's menu as `menu.lst.local.nxos` the first time and puts `sonic-boot.nbi` first, NX-OS second; `nxos` copies the saved menu back. |
| `../lab/prep-boot.sh <nbi>` | build host | Writes `sonic-stage.list`, `sonic-site.env` (from `lab.env`: `SWITCH_MGMT_IP`, `SWITCH_MGMT_GW`, `SWITCH_MAC`) and `opt-overlay.tar.gz` to the TFTP server, with the NBI and scripts. |
| `../sonic-userspace/sonic-start.sh` | switch | syncd, then orchagent once syncd is in its main loop, then `sonic-daemons.sh` once orchagent reaches APPLY VIEW. Prints `SONIC_STARTED` or `SONIC_START_FAILED: <why>`. |

`sonic-setup.sh` and `sonic-daemons.sh` read from `$SRC` when it is set and
from `$TFTP` otherwise, so the lab flow is unchanged.

`opt-overlay.tar.gz` holds binaries that replace a payload's: by default the
orchagent and `libsairedis.so.0.0.0` the lab has run since the sairedis
timeout fix (`orchagent-to1.gz`, `libsairedis-dbg.so.gz`). Checked against
the running switch: every other file in its `/opt` matched a payload.

## What a start with no console needed

Three things the lab flow got from earlier hand steps or from the console,
found on the first unattended boot:

- **Soname links.** The orchagent payload ships `libswsscommon.so.0.0.0`
  etc. but no `libswsscommon.so.0`, so the loader took the older copy
  sai-payload installs in `/lib` and syncd failed a symbol lookup
  (`swss::Logger::linkToDbNative`). `init` makes the links in `/opt`.
- **Logger output.** swss's Logger has one output per process, and every
  component linked to `CONFIG_DB` `LOGGER|<name>` sets it. syncd links one
  per SAI API, each defaulting to SYSLOG, so its log moved to syslog right
  after startup and "starting main loop" never appeared. `sonic-setup.sh`
  now writes `LOGGER|syncd`, `LOGGER|orchagent` and every
  `LOGGER|SAI_API_*` (names from `libsaimetadata`) as STDOUT first.
- **A tty.** Into a file, stdout is block-buffered. `sonic-start.sh` runs
  syncd and orchagent under `busybox script` on a pty, which needs
  `/dev/pts`, so `init` mounts devpts.

## Install

```sh
# build host
NETBOOT=<netboot tree> tools/sonic-boot/build-nbi.sh /tmp/sonic-boot.nbi
tools/lab/prep-boot.sh /tmp/sonic-boot.nbi
# switch, from any Linux booted on it (the lab netboot)
busybox tftp -g -r stage-bootflash.sh -l /tmp/s.sh <tftp>; TFTP=<tftp> busybox sh /tmp/s.sh
busybox tftp -g -r boot-menu.sh -l /tmp/m.sh <tftp>; busybox sh /tmp/m.sh sonic
```

To try the image before changing the menu, catch the loader with Ctrl-L
during POST and type `boot bootflash:/sonic-boot.nbi`.

## Getting out

- **Skip autostart once:** press Enter within 5 s of
  `SONIC-BOOT: autostart in 5 s` on the console; you get a shell with
  bootflash mounted and redis running.
- **Skip it every boot:** create `bootflash:sonic/noautostart`.
- **Back to NX-OS:** `boot-menu.sh nxos` from SONiC's shell, or at the
  loader (Ctrl-L during POST) `boot bootflash:/n3100-compact.7.0.3.I7.9.bin`.
  NX-OS rewrites the menu itself whenever it saves its configuration.

## Arista 7050TX-64 (Aboot)

The same `init`, booted by Aboot from a SWI instead of by the NX-OS loader
from an NBI. `build-swi.sh` packs the same kernel (NOSaic builds one x86_64
kernel for every board, so the modules in `kernel-modules/` load on both)
and the same initrd, and adds `sonic_board=a7050tx64` to the kernel command
line. `init` reads that: it mounts Aboot's flash (`/dev/sda1`, FAT, read
only) instead of NX-OS's bootflash, and runs `flash:/sonic/a7050tx64-early.sh`
before the BDE modules load (the board controller holds the switch chip in
reset until then; see `../sonic-userspace/a7050tx64-early.sh`).

Everything lives in `flash:/sonic/`, beside the EOS and NOSaic images.
Nothing else on the flash changes, and `boot-config` is never written:
booting SONiC is something done at the Aboot prompt.

**Not yet run on the switch.**

### Build and stage

```sh
# Once per switch: its wiring (see device/arista/x86_64-arista_7050tx_64-r0/README.md)
device/arista/x86_64-arista_7050tx_64-r0/mk-config.sh <nosaic>/platform/arista-7050tx-64/config
platform/nosaic-broadcom/tools/sonic-userspace/gen-port-cfg.sh <py-payload> a7050tx64
# libsai with phybus.c
make -C platform/nosaic-broadcom/libsai-nosaic
# Everything for flash:/sonic/, in a local directory, with MD5SUMS
platform/nosaic-broadcom/tools/lab/prep-a7050tx64.sh <out-dir>
```

`prep-a7050tx64.sh` needs `A7050TX64_MGMT_IP`, `A7050TX64_MGMT_GW`,
`A7050TX64_MGMT_MAC` and `A7050TX64_SWITCH_MAC` in `../lab/lab.env`. The
management MAC has to be stated: across Aboot's kexec, tg3 comes up as
`00:10:18:00:00:00`. The directory is about 250 MB; the flash has about 1.3
GB free beside the two EOS images and NOSaic.

Copy the directory's contents to `/mnt/flash/sonic/` from whatever runs on
the switch (NOSaic and EOS both mount the flash there), then check
`md5sum -c MD5SUMS` in that directory.

### Or netboot it, writing nothing to the switch

```sh
NETBOOT_URL=http://<build-host>:8899 platform/nosaic-broadcom/tools/lab/prep-a7050tx64.sh <out-dir>
python3 -m http.server 8899 --bind <build-host> --directory <out-dir>
```

and at the Aboot prompt, `boot http://<build-host>:8899/sonic-netboot.swi`.
That SWI's kernel command line carries `sonic_src=`, `sonic_ip=`, `sonic_gw=`
and `sonic_mac=`: `init` brings the management port up from them, fetches
every file in `MD5SUMS` (but the SWIs) into RAM, checks them, and never
mounts the flash. About 240 MB of the switch's 3.8 GB; the unpacked tarballs
are deleted again.

### Boot it

At the Aboot prompt (Ctrl-C during `Press Control-C now to enter Aboot
shell`):

```
Aboot# boot --testonly flash:/sonic/sonic-boot.swi   # stages, does not jump
Aboot# boot flash:/sonic/sonic-boot.swi
```

### Getting out

A power cycle, or `reboot`, returns to whatever `boot-config` names (NOSaic
on the lab unit): nothing here changed it. The same autostart escapes work
as on the 3172TQ: Enter within 5 s, or `flash:/sonic/noautostart`.

Never run `recover` or `fullrecover` at the Aboot prompt: they wipe the
switch to factory defaults, and nothing here needs undoing that way.
