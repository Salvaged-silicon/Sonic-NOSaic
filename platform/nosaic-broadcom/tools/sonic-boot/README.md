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
