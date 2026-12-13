# nosaic-broadcom: custom SAI for Trident2 / Trident2+

Status: SONiC runs on a Cisco Nexus 3172TQ (BCM56854, Trident II) with
libsai-nosaic: L3 (IPv4/IPv6, ECMP, BGP via bgpcfgd), CoPP, untagged VLANs
with SVIs and FDB learning, and the platform layer (fans, PSUs,
temperatures, system EEPROM, copper port LEDs). The current state, item by
item and with what was verified on hardware, is in
[CHECKLIST.md](CHECKLIST.md). The sections below are the project's running
notes, oldest first.

## License

Our code here (libsai-nosaic, tools, kernel-module build glue, docs) and the
N3172TQ device directory are Apache-2.0. The OpenBCM SDK it builds against
is under Broadcom's license (`OpenBCM/Legal/LICENSE`), and its kernel
modules are GPLv2. A built `libsai.so` contains the SDK. See
[NOTICE](NOTICE) for the details.

## Why this exists

Community SONiC (`platform/broadcom` in the upstream repo) has no device
support for any of the three switches in inventory. Their exact chips are now
confirmed from live hardware (via Broadcom's own `bcm-shell`/`t2usd` diag shell
and `lspci`, not datasheet inference):

| Box | Chip | PCI ID |
|---|---|---|
| Cisco Nexus 3172TQ | `BCM56854_A2` (driver `BCM56850_A0`) | `14e4:b854` |
| Arista 7050TX-64 | `BCM56855_A2` | `14e4:b855` |
| Arista 7050SX2-72Q | `BCM56860_A0` | — |

Community `libsaibcm` also has a documented gap for Trident2+ specifically.
This directory builds a SAI implementation for all three chips against
Broadcom's open-sourced SDK instead.

**This is deliberately independent of the separate `NOSaic` project**
(`nosaic-switch` — a mature, Go-based, non-SONiC NOS that already drives this
exact silicon in production-like conditions via its own `datapath/td2/` daemon
and `switchapi` contract). Option B was chosen over an adapter: no linking
against or IPC with NOSaic's code. `datapath/td2/sdk.c`/`bde.c`/`phy.c` are
read only as reference for known-good attach parameters (e.g. the
`soc_cm_device_create(dev_id, rev_id, bde)` call shape) — never copied or
linked.

## Dependency: OpenBCM

`OpenBCM/` is a git submodule of [bisdn/OpenBCM](https://github.com/bisdn/OpenBCM),
a community-maintained mirror/continuation of Broadcom's open-sourced StrataXGS
SDK. **Do not vendor its contents into this repo's own history** — it's ~22GB
across ten bundled SDK release snapshots (`sdk-6.5.16` through `sdk-6.5.27`,
plus a DNX-specific tree); only the submodule pointer belongs in our git
history.

Confirmed directly from the cloned source (not just the README's device list):

- `sdk-6.5.27/include/soc/devids.h` defines both chips:
  - `BCM56850_DEVICE_ID 0xb850` — Trident2 (A0/A1/A2 revisions)
  - `BCM56860_DEVICE_ID 0xb860` — Trident2+ (A0/A1 revisions)
- Both chips share one driver: `src/soc/esw/trident2.c` (848K, with 241
  TD2+-specific code paths) and `src/bcm/esw/trident2/` (3.8M: `l2.c`, `l3.c`,
  `vlan.c`, `cosq.c` [QoS], `field.c` [ACL/TCAM], `trunk.c` [LAG],
  `multicast.c`, etc.) — this maps closely onto the SAI API categories listed
  below, which is a good sign for feasibility.
- **Target SDK version: `sdk-6.5.27`** (the newest bundled snapshot). Confirmed
  this covers the exact silicon in hand: `devids.h` explicitly defines
  `BCM56854_DEVICE_ID 0xb854` (with `_A2_REV_ID 3`), `BCM56855_DEVICE_ID
  0xb855`, and `BCM56860_DEVICE_ID 0xb860` — not just the generic Trident2
  family label.

## Integration contract with sonic-sairedis (confirmed from source)

Read directly from `src/sonic-sairedis/syncd/` and `configure.ac` in this repo:

- `syncd` links a single library via `-lsai` (`configure.ac` line ~225,
  `Makefile.am` `SAILIB=-lsai`). It must be named/discoverable as `libsai.so`.
- `configure.ac` (~line 261) hard-fails the build if the library doesn't
  export `sai_query_api_version`.
- `VendorSai::VendorSai()` (`syncd/VendorSai.cpp`) wires up a `sai_global_apis_t`
  struct at construction time requiring these exported C symbols at minimum:
  `sai_api_initialize`, `sai_api_query`, `sai_api_uninitialize`,
  `sai_query_api_version`, `sai_object_type_query`, `sai_switch_id_query`,
  `sai_log_set`, `sai_query_attribute_capability`,
  `sai_query_attribute_enum_values_capability`,
  `sai_object_type_get_availability`, `sai_query_stats_capability` — plus a
  few conditionally-compiled ones (`sai_bulk_object_clear_stats`,
  `sai_bulk_object_get_stats`, `sai_query_stats_st_capability`,
  `sai_tam_telemetry_get_data`) depending on which `HAVE_SAI_*` feature
  macros the pinned SAI header version (`src/sonic-sairedis/SAI`, pinned to
  `v1.19`) defines. **This is more than the two-symbol minimum assumed during
  planning — scope Phase 3 accordingly.**
- `sai_api_query()` is then called per-`SAI_API_*` category to fill in each
  feature's function table (`sai_switch_api_t`, `sai_vlan_api_t`, etc.).

### Minimum viable API category set (Phase 3 target)

Switch, Port, VLAN, Bridge, FDB, Virtual Router, Router Interface, Route,
Neighbor, Next Hop, Next Hop Group, LAG, Host Interface, STP, Policer,
Buffer, QoS Map/Scheduler/WRED, ACL. Everything else (MACsec, SRv6, DTEL,
PoE, TWAMP, ...) should return `SAI_STATUS_NOT_SUPPORTED` explicitly.

## Layout

```
platform/nosaic-broadcom/
  OpenBCM/              # submodule: OpenBCM SDK (sdk-6.5.27) with our fixes
  libsai-nosaic/        # the SAI: src/ (one file per SAI API, phybus.c), test/ (hardware harness, smoke test)
  libsai-nosaic/scdmdio/ # GPL-2.0: the Arista SCD's MDIO protocol, from NOSaic (7050TX-64 copper)
  ci/                   # check.sh: the fast CI checks, runnable locally
  kernel-modules/bde/   # builds BDE and KNET as nosaic_bde/nosaic_user_bde/nosaic_knet.ko
  tools/nbi-build/      # netboot image builder for the 3172TQ loader
  tools/sonic-boot/     # boot from flash: init, NBI (3172TQ) and Aboot SWI (7050TX-64) builders
  tools/sonic-userspace/ # SONiC payload build and bring-up scripts
  tools/lab/            # console drivers (hwsonic.sh, runchk.sh), boot staging (prep-*.sh)
  docs/                 # nbi-build, syncd dev build, retimer capture
  config-capture/       # config.bcm and port map for the N3172TQ
  CHECKLIST.md          # current status, item by item
  NOTICE                # licensing
```

## Changes and CI

Changes go to `master` through pull requests. `.github/workflows/ci.yml`
runs on each one, and on pushes to `master`:

- **check**: `ci/check.sh`, run the same way locally. Shell syntax
  (dash for the busybox scripts, bash for the rest), shellcheck errors,
  platform Python compiles, device JSON parses, `nbi-build` vets and
  builds, and the lab-only files aren't tracked.
- **libsai builds and loads**: fetches only `sdk-6.5.27` from the OpenBCM
  fork, builds the SDK's static libraries (cached on the OpenBCM commit),
  compiles and links `libsai.so` and `test/sai_test`, checks the entry
  points syncd resolves, and runs `make smoke` (`test/smoke.c`): load the
  library, initialize, and query every SAI API, with no hardware.

Hardware testing stays manual (`tools/lab`). A PR that changes behaviour on
the switch should say what was run there.

## Next steps

See "Next up" in [CHECKLIST.md](CHECKLIST.md): LAG, a reboot-durable image,
ACL and QoS, and the remaining platform pieces (QSFP control, chassis LEDs).
The sections below are the project's dated notes, kept as a record of how
each piece was found and fixed. Some describe states that were later
resolved; CHECKLIST.md is the current truth.

### Build-system finding (tried, documented, not yet solved)

A real build attempt (`systems/linux/user/gts-5_10`) failed, and the failure
is informative, not incidental:

- OpenBCM's per-reference-platform targets (`gts-5_10`, `x86-generic-2_6`,
  etc.) each hardcode Broadcom's own internal CI toolchain
  (`XLR_TOOLS_BASE ?= /projects/ntsw-tools/linux/xlr-510`, cross-compiler
  `x86_64-broadcom-linux-gnu-gcc`) and a matching pre-built kernel source
  checkout for the KNET module build. That toolchain/kernel pair is not
  public and isn't in this repo — these targets are not drop-in buildable
  on a generic dev machine. (The literal error hit, `cc1: error: code model
  kernel does not support PIC mode`, is just the symptom of `make` silently
  falling back to the host's stock gcc 13 after failing to find the
  nonexistent cross-compiler, with kernel-module flags (`-mcmodel=kernel`)
  that gcc 13's defaults conflict with — chasing that specific error is a
  dead end.)
- **Also confirmed concretely**: `gts-5_10`'s chip list defines
  `-DNO_BCM_56860_A0` (Trident2+ explicitly excluded) while leaving
  56850/51/52/53/54/55 (our TD2 chips) enabled — i.e. per-reference-board
  targets carry their *own* opinion of which chips to include, inherited
  from whatever board that target was originally for. We cannot borrow one
  of these targets wholesale for either TD2 or TD2+ and trust its chip list.
- **Recommended path (not yet started)**: don't fight OpenBCM's
  per-platform Makefiles. Write our own minimal build rules — compiling the
  relevant `src/` SDK sources and the BDE kernel-module sources
  (`systems/bde/linux/kernel/*.c`) directly against whatever kernel
  `src/sonic-linux-kernel` builds for Sonic-NOSaic, with an explicit,
  deliberate `-DBCM_*`/`-UNO_BCM_*` chip list for exactly `BCM56850/51/52/
  53/54/55_A0..A2` and `BCM56860/61_A0` — nothing inherited. This mirrors
  how `platform/broadcom/saibcm-modules` already builds a kernel module
  against SONiC's own kernel rather than Broadcom's internal one; it's the
  standard SONiC pattern, not a new technique.

### Kernel-compatibility check (good news)

Sonic-NOSaic's kernel (`src/sonic-linux-kernel`, pinned commit `966f3fa`)
targets **Linux 6.12.94**. Checked whether OpenBCM's BDE/KNET kernel-module
code has been ported that far forward: `grep`ing `systems/bde/linux/kernel/`
and `systems/linux/kernel/modules/` for `KERNEL_VERSION(6,x,x)` guards finds
compatibility code up through `KERNEL_VERSION(6,11,0)` — one minor version
behind our target, not a multi-year gap. Low risk; worth a real build
attempt against 6.12 headers before assuming any porting work is needed.

### Phase 2, part 1: BDE kernel module — ✅ builds clean

Wrote our own kbuild wrapper at `kernel-modules/bde/` (not OpenBCM's own
per-board Makefiles — see above) for the Broadcom Device Enumerator (BDE)
module: `linux-kernel-bde.c`, `linux_dma.c`, `linux_shbde.c`, `mpool.c`,
`shbde_iproc.c`, `shbde_mdio.c`, `shbde_pci.c`, `gmodule.c` (symlinked from
OpenBCM by `link-sources.sh`, never copied/committed — `.gitignore`d).
Chip scope is `-DBCM_ALL_CHIPS` rather than a hand-picked per-chip list,
sidestepping the whole NO_BCM_* per-board curation problem; narrow later
if image size matters.

Real build, not assumed: compiled via the standard out-of-tree kbuild entry
point (`make -C <kernel>/build M=$(pwd) modules`) in a disposable container
against real Linux **6.1.0-57-amd64** headers (Debian bookworm's
`linux-headers-amd64`) — close to, not identical to, our actual target
(sonic-linux-kernel's 6.12.94). Result: all 7 sources compiled with zero
errors; the only issue was one missing object (`gmodule.c`, which defines
`gprintk`/`pprintf` that the BDE code calls into) at the link stage, fixed
by adding it to `nosaic_bde-objs`. Final artifact: `nosaic_bde.ko`,
1,281,952 bytes. No sandbox/toolchain fights, no Broadcom-internal paths —
this is the fix the earlier `gts-5_10` finding called for, now verified.

**Not yet done**: building against the *actual* 6.12.94 headers
(`src/sonic-linux-kernel` isn't initialized/built yet — that's a separate,
heavier task), and loading/probing the module against real PCI hardware
(deferred — build/code readiness only for now). The userspace
SDK side (`soc_init`/`bcm_init`, needed before any SAI code) hasn't been
attempted yet either — that's the next piece.

### Important finding: BCM56860_A0 is deprecated-by-default in sdk-6.5.27

Tracked the `NO_BCM_56860_A0` flag to its real source (`make/Make.config`
line ~161-170): it's **not** board-specific as first suspected — it comes
from a flat, universal `DEPRECATED_CHIP_NAMES` list that every OpenBCM
build target includes via `-DNO_$(chipname)`, regardless of platform.
`BCM_56860_A0` is the sole Trident2+ entry in that list (the rest are
unrelated early/withdrawn steppings of other chip families).

Compared against the oldest bundled snapshot, `sdk-6.5.16`: there,
`BCM_56860_A0 = 1` is actively enabled by default (and listed in
`PHYMOD_CHIP_NAMES`/`PORTMOD_CHIP_NAMES`) — not deprecated. So somewhere
between 6.5.16 and 6.5.27, upstream dropped default support for the **A0
stepping specifically** (plausible: A0 is typically an early/limited
engineering stepping, superseded by A1 in most shipped boards). This
matters directly: our Arista 7050SX2-72Q's chip was read as exactly
`BCM56860_A0` (no newer revision confirmed in hand).

**The code itself is still present** in 6.5.27 — `devids.h` still defines
`BCM56860_A0_REV_ID`, and the deprecation is a soft preprocessor exclusion
(`#ifndef NO_BCM_56860_A0` guards), not a code deletion. **Planned fix**:
override it in our own build, not OpenBCM's vendored `Make.config` —
filter `BCM_56860_A0` out of `DEPRECATED_CHIP_NAMES` (or just don't pass
through whatever generates that one flag) at our own build-invocation
level when targeting the TD2+ box specifically. Staying on 6.5.27 for
everything (rather than dropping to the much older 6.5.16) keeps years of
unrelated bug/kernel-compat fixes. Not yet implemented — noting it now so
it isn't lost; relevant when Phase 6 (TD2+ track) starts, not blocking the
TD2 (Cisco box) track at all.

### Userspace SDK build — ✅ builds, and a real diag-shell binary runs

Running plain `make` (not `ALL_CHIPS=1` — that pulled in an unrelated
`sdklt` submodule dependency that doesn't exist in this snapshot and isn't
relevant to Trident2/2+ at all; plain `make` lets `Make.config`'s existing
auto-detection set `ESW_CHIPS=1` correctly on its own) for OpenBCM's default
`unix-linux-64` host target does compile the generic userspace SDK
out-of-the-box, no per-reference-board toolchain problems. Two real
findings along the way, plus one build-system trap worth documenting:

**Scoped the chip list.** The default build compiles every chip family
OpenBCM supports (Firebolt6, Greyhound, Trident3, Tomahawk3, ...), which is
both slow and a much larger surface for the GCC-version `-Werror` mismatches
below. Added `make/Make.local` (gitignored by OpenBCM's own convention,
never committed — see that file's own comment for the exact two lines:
`BCM_PTL_SPT=1` and `BCM_56850_A0=1`, OpenBCM's documented
`make/Make.local.template` mechanism). Confirmed via the actual compiler
invocations that `-DBCM_ALL_CHIPS` is gone and the right `-DNO_BCM_*`
excludes remain. Families like `triumph2`/`titan`/`katana`/`enduro` still
compile — confirmed via `src/bcm/esw/Makefile`'s `ifdef BCM_56850_A0` block
that these are genuine shared-code prerequisites of the Trident2 driver,
not a scoping failure.

**`make/Make.local`'s full required content, since it's gitignored and
not committed** (reconstruct this exactly if it's ever lost -- a clean
`make clean && make` without it fails partway through on a GCC13-vs-2015
`-Werror`, see below, and produces every chip family, not just Trident2):

```make
BCM_PTL_SPT = 1
BCM_56850_A0 = 1
CFGFLAGS += -DPTRS_ARE_64BITS -DLONGS_ARE_64BITS -DPHYS_ADDRS_ARE_64BITS
CFGFLAGS += -DSW_RX_LOS_FLAP_CHECK
CFGFLAGS += -fPIC
CFGFLAGS += -ffunction-sections -fdata-sections
BCM_EXTRA_CC_CFLAGS += \
  -Wno-error=enum-int-mismatch -Wno-error=array-parameter= \
  -Wno-error=address -Wno-error=unused-value -Wno-error=unused-function \
  -Wno-error=cpp -Wno-error=array-bounds -Wno-error=strict-overflow \
  -Wno-error=unused-but-set-variable -Wno-error=unused-variable \
  -Wno-error=maybe-uninitialized -Wno-error=aggressive-loop-optimizations \
  -Wno-error=sizeof-pointer-div -Wno-error=memset-elt-size \
  -Wno-error=stringop-overflow -Wno-error=stringop-overread \
  -Wno-error=use-after-free -Wno-error=dangling-pointer \
  -Wno-error=format-truncation -Wno-error=incompatible-pointer-types
CFGFLAGS += -DINCLUDE_KNET
```

(The `INCLUDE_KNET` line was added 2026-12-11 for KNET host netdevs -- see
CHECKLIST.md Phase 4. That file's own comments explain each line's reasoning in full; this is
just so the content survives if the file itself doesn't.) The
`BCM_EXTRA_CC_CFLAGS` block was previously a one-off
`make BCM_EXTRA_CC_CFLAGS="..."` command-line override, not persisted
anywhere -- lost on 2026-12-10's first clean rebuild attempt (tried to add
`-ffunction-sections`/`-fdata-sections` to shrink `libsai.so` for the
netboot-size problem below; the rebuild failed on `src/soc/common/counter.c`'s
`-Werror=address` because the override wasn't there to begin with). Moved
into the file itself so this doesn't recur.

**Tried and empirically ruled out: shrinking `libsai.so` via dead-code
elimination.** `libsai-nosaic/Makefile` links every `.a` this build
produces (~90 archives covering every chip family, triggered by the real
cross-family prerequisites just above) into one ~98 MiB-stripped shared
object -- nearly 3x the Cisco N3172TQ netboot loader's ~32 MiB TFTP
ceiling (see `docs/nbi-build.md`). Tried `-ffunction-sections
-fdata-sections` on this build plus `-Wl,--gc-sections` on libsai-nosaic's
final link: stripped output was 98,665,272 bytes without it vs.
98,458,392 with it -- 0.2%, not the order-of-magnitude hoped for.
Confirmed why by reading `src/bcm/dispatch.c`: its per-chip-family
dispatch arrays take every chip family's function address into one
always-live static table, so the linker can never treat any of it as
dead code, at any section granularity -- it's how OpenBCM's runtime chip
dispatch works, not a missing flag. The `-ffunction-sections
-fdata-sections` line stays in `Make.local` above (harmless, stripped
size is a wash either way) since reverting it costs a full rebuild for no
behavioral change. Actually shrinking `libsai.so` further would mean
excluding whole chip families' dispatch-table entries at the
generated-source level -- real surgery on vendored code, not a build
flag -- or moving the big payload out-of-band instead; see
`CHECKLIST.md`'s "Next up."

**The `-m32` flag is legacy PLI protocol compatibility, not chip-related.**
`make/Makefile.unix-linux-64` defaults to `-m32` on x86_64 with an explicit
comment: 64-bit mode would compile but "malloc() can return values >32 bits
and the PLISIM protocol only supports 32-bit addresses." PLISIM is
Broadcom's old hardware co-simulation protocol (driving the ASIC model over
a 32-bit-pointer wire format), unrelated to our actual processor bitness or
chip family. We don't use PLI simulation at all — real hardware, driven via
the genuinely-64-bit BDE kernel module over real PCI — so this is safe to
leave as-is; it only constrains the userspace SDK/diag-shell build, not the
kernel module (which already builds at full 64-bit, see above).

**GCC 13 vs. ~2015-era vendor code**: the SDK's own `make/Makefile.unix-common`
sets `-Wall -Werror` unconditionally, and a long tail of individual files
trip newer GCC diagnostics that weren't errors (or didn't exist) on
whatever compiler this code last shipped against — `enum-int-mismatch`,
`array-parameter=`, `unused-but-set-variable`, `incompatible-pointer-types`,
etc. Same category of problem `kernel-modules/bde/Makefile` already had to
work around for the kernel module; fixed the same way, via the SDK's own
`BCM_EXTRA_CC_CFLAGS` extension point (`make/Makefile.unix-common:53`), not
by patching vendor code. Two genuinely missing (not just newer-GCC-pickier)
dependencies also needed installing: `linux-libc-dev:i386` (32-bit kernel
headers — `libc6-dev-i386` alone doesn't provide `asm/errno.h`) and
`libcjson-dev`/`libcjson-dev:i386` (`src/appl/diag/ledproc.c`'s JSON
parsing; the 64-bit runtime `libcjson1` was present but not the 32-bit dev
headers/lib the `-m32` build needs).

**Plain `make` only builds libraries, not an executable — and the Makefile
that normally links one has the same unportable-per-platform problem the
kernel module build already worked around.** `make`'s default target
(`subdirs = src include ...`) produces ~90 `.a` static libraries under
`build/unix-linux-64/` and stops — there's no bare top-level target that
links a runnable diag shell. The actual diag-shell entry point
(`int main()` in `systems/linux/user/common/socdiag.c`) is normally linked
by that same directory's `Makefile`, but that Makefile's default target
*also* rebuilds the BDE kernel module as a side effect, via the same
hardcoded Broadcom-internal cross-toolchain path (`/projects/ntsw-tools/...`)
documented in the build-system finding above, and — even after forcing
`CROSS_COMPILE=` empty to fall back to host gcc — the exact same
`-mcmodel=kernel` + modern-GCC-PIE-by-default conflict
(`cc1: error: code model kernel does not support PIC mode`) that
`kernel-modules/bde/` was written specifically to avoid. Rather than make
that Makefile work, wrote `OpenBCM/build-diagshell.sh`: compiles
`socdiag.c` plus the handful of files it actually needs (the userspace BDE
glue `systems/bde/linux/user/linux-user-bde.c`; `systems/bde/linux/shared/mpool.c`
for `mpool_*`; `systems/bde/pli/verinet.c` for three `pli_*` command stubs
that the prebuilt `libdiag.a` references unconditionally, deliberately
*without* `-DPLISIM` since we're driving real silicon, not a simulator; two
small stub `.c` files for `sal_config_init_defaults` (board-specific
EEPROM defaults we don't have) and `dmac_init`/`intr_init`/`intr_set_vector`
(PLI DMA/interrupt emulation `verinet.c` calls into — real implementations
drag in a socket-based emulation protocol and collide with
`linux-user-bde.o`'s own `intr_int_context`, and are moot since we're not
simulating) — directly against the `.a` libraries `make` already built,
with `-Wl,--start-group/--end-group` to resolve the libraries' circular
references. Confirmed it's a real, working diag shell, not just a linker
success: `bcm.diagshell -c "exit"` prints the genuine "Broadcom Command
Monitor" banner and exits cleanly. (No hardware attached in this build
environment, so "No attached units" is expected here — the real test is on
the Cisco box, after the BDE module rebuild below.)

### Major finding: the bootability question is already answered, by NOSaic

The separate NOSaic project has already booted a custom Linux
environment on this *exact* chassis (the Cisco Nexus 3172TQ, same model, same
`BCM56854_A2` die), repeatedly, since 2026-09-18. Option B (this project's own
decision) keeps us off NOSaic's SAI-equivalent code (`datapath/td2`,
`switchapi`) — but the boot-path and platform-topology knowledge below is a
different layer entirely, platform engineering rather than SAI, and there is
no reason to re-derive it from scratch when `nosaic-switch`'s
`platform/cisco-n3172tq/` already has it, measured on hardware, with the
reasoning written down. Source: `~/projects/nosaic-switch/platform/cisco-n3172tq/`
(`board.yml`, `docs/hardware.md`, `docs/install.md`) and
`internal/imgbuild/nbi.go`.

**This box has no ONIE.** It shipped NX-OS. Cisco's own `loader>` (a
customized GRUB2 built as a PE32+ EFI app, living in BIOS flash, not on
disk) boots *only* a specific `mknbi-linux` NBI container shape — our own
earlier worry about whether the loader would chainload an arbitrary kernel
was the right worry, and the answer on this hardware is: not directly, no.

**Two separate, both-proven boot paths exist, and neither is ONIE:**

1. **Netboot (non-destructive, for testing)** — via the vendor loader's own
   TFTP client: `loader> boot tftp://<server>/<image>.nbi`. The loader
   accepts only a specific four-descriptor NBI shape and gets several things
   about it wrong in ways that silently reset the board; `nbi.go`'s
   `buildNBI()` works around all of them (exact 512-byte boot sector segment,
   tail-padding the kernel segment past `(setup_sects+1)*512` so the loader's
   own params page doesn't land inside the kernel's live `.data`, a hand
   assembled 32-bit shim patched into the boot code to fix the loader's
   `efi_loader_signature`/`cmd_line_ptr` writes, a sector of slack on the
   last segment, `nokaslr` because physical KASLR decompresses over where the
   loader already placed the initrd). **`buildNBI` takes a plain bzImage +
   initrd and does not care what's inside them** — it is reusable as-is for
   a SONiC kernel+initrd, not just NOSaic's. This is the fast, safe way to
   test a Sonic-NOSaic kernel on real hardware without touching the disk.
2. **Install (persistent, unattended across reboots)** — the kernel becomes
   a `CONFIG_EFI_STUB` PE32+ binary at `\EFI\BOOT\BOOTX64.EFI` on a **DOS**
   (not GPT) partition table's EFI System Partition, with a `startup.nsh`
   carrying the command line. The firmware's own boot manager ignores UEFI
   `BootOrder`/`BootNext` (measured: a set `BootNext` survives a boot
   unconsumed) and always runs the vendor loader first — so the trick is
   making the loader's *own* autoboot line fail on purpose (only possible on
   a DOS table, where the loader can't resolve `bootflash:`), which makes the
   loader exit back to the firmware's boot manager, which then reads a
   one-shot CMOS record to the EFI shell → `startup.nsh` → kernel. A
   `boot_rearm` script re-writes that CMOS record on every boot so it keeps
   working. Measured 138s from `reboot` to ping, unattended, no console
   interaction. **There is no secure boot and no hardware root of trust on
   this board at all** (checked four ways) — so this is a packaging problem,
   not a signing problem.

**Required kernel config, read directly off this board** (applies to any
kernel we boot here, SONiC's included): `CONFIG_EFI_STUB=y`,
`CONFIG_USB_STORAGE=y` and `CONFIG_USB_EHCI_HCD=y` **built in, not modules**
(the disk is behind the PCH's EHCI/USB controller at `00:1d.0`, not SATA —
root can't come from a module that needs a mounted root to load),
`CONFIG_IGB=y` for the mgmt NIC (an `8086:0438` DH8900CC — `e1000e`/`tg3`
don't cover it; `x86_64_defconfig` already has `IGB` and `USB_STORAGE`,
which is the only reason this isn't a kernel patch), plus
`CONFIG_I2C_I801`, `CONFIG_I2C_MUX_PCA954x`, `CONFIG_GPIOLIB` (not set by any
x86 defconfig), `CONFIG_HWMON`, `adt7462` and `pmbus` and `gpio-pca953x` as
modules, for the board's environmental sensors (all ordinary i2c parts behind
a PCA9548 mux at `0x70` on the PCH's i801 SMBus — Cisco's CCTRL, which the
vendor kernel module reaches instead, is a *software* abstraction over the
same bus, not a separate chip we can't reach).

**Kernel command line this board needs**, on top of whatever else:
`console=ttyS0,9600n8 earlyprintk=serial,ttyS0,9600 nokaslr ignore_loglevel
iomem=relaxed memmap=64M$0xb0000000` (`iomem=relaxed` so `CONFIG_STRICT_DEVMEM`
doesn't silently refuse a userspace `/dev/mem` DMA-pool mapping; the `memmap`
reservation is sized off this board's own e820 — usable RAM ends at
`0xbf791fff`, nothing until `0x100000000` — not copied from a different
board's PCI hole, which silently all-ones-reads and defeats a DMA pool's own
NULL check instead of failing loudly).

**Phase 2's actual go/no-go risk is already retired, by this same chip.**
NOSaic's own `nosd-td2` (OpenBCM-based, same base SDK as this project, same
`BCM56854_A2`) runs this exact silicon through the standard SDK bring-up —
`soc_reset_init`, `soc_misc_init`, `soc_mmu_init`, `bcm_attach`, `bcm_init` —
successfully, with all 48 copper ports and all six 40G cages up, and has
carried real traffic (LAG, RSTP, ACLs, QinQ) against the other lab switches.
We are not reusing that code (Option B stands), but it means the open
question in Phase 2 — "can OpenBCM actually drive this exact die on this
exact board" — already has a measured "yes," which changes Phase 2 from a
go/no-go experiment into a known-working target to re-derive our own
attach/init call sequence against (`soc_cm_device_create(dev_id, rev_id,
bde)` and friends — see the plan's own note on this).

**Board facts worth carrying over directly** (measured on the hardware, not
guessed, and apply to any image we boot here): PCI topology — ASIC at
`02:00.0` (`14e4:b854`, BAR0 `0xc4800000`), mgmt NIC `igb` at `01:00.1`
(MAC read per-unit, not assumed — NOSaic's board.yml names
`b4:de:31:3f:a5:c0` for *its* unit; ours will differ), a second genuine
`8086:0438` at `01:00.2` that goes nowhere (`igb` binds it anyway — don't
assume kernel interface naming), and two `8086:0436` "Null Device" functions
that aren't ports at all and claim no driver. PHYs: 48× BCM84848 (10GBASE-T,
MDIO addresses swapped in pairs — xe0↔1, xe2↔3) and one BCM84328 per 40G
cage (retimed, not direct-attach — no SerDes tuning needed, unlike the
Arista boards). Lane numbering skips 17–20 and 33–44; cage masters are 77,
81, 97, 101, 105, 109. None of this is guessable and all of it would need
re-measuring from scratch without this reference.

### Netboot smoke test: a from-scratch kernel boots on the real hardware

Done, and confirmed on the real spare Nexus 3172TQ, not just in theory.

Built a Linux 6.12.94 kernel from vanilla kernel.org source (not yet
integrated into `sonic-linux-kernel`'s Debian packaging — that's still
pending), configured with `x86_64_defconfig` plus a fragment covering every
board requirement NOSaic's `board.yml` documents (EFI_STUB, USB
storage/EHCI built in rather than modules since the disk is behind USB, not
SATA, `igb` for the mgmt NIC, the i2c/mux/gpio/hwmon sensor stack, serial
console). It needed one patch carried over from NOSaic's own kernel tree,
`0002-x86-boot-reload-the-data-segments-at-startup_32.patch`: this loader's
32-bit handoff trampoline sets only CS via a far jump and never writes
DS/ES/SS, which kernels since v5.x no longer defensively reload on their
own — without the patch this is a silent triple-fault with zero console
output, not something you'd diagnose from a bad boot log.

Wrapped the resulting bzImage plus a minimal busybox initramfs into the
loader's required NBI container format using a small new tool,
`tools/nbi-build/`, adapted directly from NOSaic's own
`internal/imgbuild/nbi.go` (same license, reused as boot/platform
infrastructure rather than SAI/datapath code — consistent with Option B).
That file documents the NBI format itself (1024-byte header, segment vtags,
the binary shim patched into the kernel's startup code to fix
`efi_loader_signature` and `cmd_line_ptr`, both of which this loader's
handoff gets wrong).

Netbooted it for real over TFTP via the loader's own `boot tftp://...`
command, console-driven end to end. One real wrinkle along the way: the
loader keeps its own IP configuration in CMOS, independent of anything NX-OS
sets, and it was already configured — just to the wrong address for this
particular unit (`<dhcp-assigned-ip>`, apparently left over/stale). The management
switch in this lab (`nms4610`, an AS4610-54T) gives every front-panel port
its own subnet, and this unit's mgmt0 is on a port whose mapping had never
been established. Found it the same way every other port in that map was
found — not via link/carrier state (which this switch always reports as up,
even on empty ports) but via `whichport.sh` watching `rx_packets` move
during a power cycle: `ge22` moved, twice, independently, nothing else
unaccounted-for did, and `ge22` already carried `<mgmt-gw>/24` on
`nms4610` itself. Set the loader to `<loader-ip>/24` / gw `<mgmt-gw>`, and
the TFTP transfer went from `Connection refused` (reply couldn't route back)
to serving the file cleanly.

Confirmed from the console capture: kernel came up, correctly identified
the ASIC on the PCI bus (`0000:02:00.0 0x14e4:0xb854`), the eUSB disk
enumerated with its expected partitions, and the smoke-test init script's
own marker printed — `N3172TQ-NETBOOT-SMOKETEST reached userspace OK` —
before dropping to an interactive shell.

This retires Phase 2's last real unknown at the boot/platform layer: a
kernel built outside NOSaic's own tree, patched and configured from
NOSaic's measured board facts rather than copied wholesale, now provably
boots on this exact chassis via this exact loader's netboot path. What's
left before Phase 2 is actually done is the OpenBCM userspace SDK bring-up
itself (`bcm_attach`/`bcm_init` against our own init sequence, not
NOSaic's) running on top of this now-proven-bootable kernel.

### BDE kernel module rebuilt against the real target kernel — ✅ done

Reran `kernel-modules/bde/build.sh` against the actual target tree this
time (`KVERSION=6.12.94 KERNEL_SRC=.../linux-6.12.94`, a fully configured
and built kernel source tree, not just headers) instead of the 6.1.0
Debian-headers smoke test from the section above. One new warning this
specific kernel's `.config` promotes to `-Werror` that the 6.1.0 headers
build didn't: `-Wmissing-prototypes` on `strtok`/`kmalloc_giant`/
`kfree_giant` (three old-style K&R-ish definitions in the OpenBCM BDE
source with no prototype in scope — real, harmless, same class of
toolchain-strictness drift as every other `-Werror` fix in this file).
Added `-Wno-error=missing-prototypes` to the module's own `ccflags-y`, same
pattern as the existing `-Wno-declaration-after-statement`. Builds clean:
`nosaic_bde.ko`, 198,144 bytes. Confirmed it's genuinely built for this
kernel, not just "didn't error": `modinfo` reports
`vermagic: 6.12.94 SMP preempt mod_unload` (exact match) and its PCI alias
table includes `pci:v000014E4d0000B854sv*sd*bc*sc*i*` — our Cisco box's
exact chip.

### Phase 2's go/no-go check, run for real: BDE attach succeeds against the live chip

Packaged `bcm.diagshell` plus the BDE kernel modules into the
already-proven-bootable netboot initramfs and ran them on the spare Cisco
box. This took five netboot round-trips, each hitting a real, distinct bug
— worth recording all of them, since each is a genuine gap in going from
"the SDK compiles" to "the SDK actually drives this exact board":

1. **Probing was disabled by default.** `bcm.diagshell` reported "Boot
   flags: Probe NOT performed / No attached units" on the first real
   attempt. Root cause: the whole userspace SDK was compiled with
   `-DPLISIM` (needed elsewhere — see the `-m32` note above), and
   `src/sal/core/unix/boot.c`'s `sal_boot_flags_get()` defaults to
   `BOOT_F_PLISIM | BOOT_F_NO_PROBE` whenever `PLISIM` was defined at
   compile time, unless overridden. Fix: `SOC_BOOT_FLAGS=0` in the
   environment before launching the diag shell — a documented runtime
   override, no rebuild needed.
2. **`/dev/linux-user-bde` isn't an alias.** With probing enabled, the
   next failure was `/sbin/insmod: not found` / `ERROR: PCI SOC device
   probe failed`. The userspace BDE library
   (`systems/bde/linux/user/linux-user-bde.c`, linked into
   `bcm.diagshell`) opens *two* device paths before anything else works:
   `/dev/linux-user-bde` (mmap) then `/dev/linux-kernel-bde` (ioctls). We
   first assumed these were two names for the same device and aliased
   them (same major/minor) — wrong. `/dev/linux-user-bde` is backed by a
   genuinely separate kernel module,
   `systems/bde/linux/user/kernel/linux-user-bde.c` (major 126, name
   literally `"linux-user-bde"`), which implements the actual `LUBDE_*`
   ioctl dispatch (version, DMA pool, PCI config read/write) and depends
   on `lkbde_*` symbols `EXPORT_SYMBOL`'d from `linux-kernel-bde.c`
   (major 127, our original `nosaic_bde.ko` — which has *no* `.ioctl`
   hook of its own at all; it only does PCI enable/iProc register
   access). Fixed by adding a second `obj-m` target,
   `nosaic_user_bde.ko`, to `kernel-modules/bde/Makefile` (same kbuild
   pass as `nosaic_bde.ko`, so modpost resolves the cross-module
   `lkbde_*` symbols automatically — no `KBUILD_EXTRA_SYMBOLS` dance
   needed) and symlinking the real source via `link-sources.sh`, renamed
   to `linux-user-bde-kmod.c` to avoid colliding with the identically-named
   userspace source already linked into `bcm.diagshell`. Confirmed via
   `modinfo nosaic_user_bde.ko`: `depends: nosaic_bde`. Load order on the
   box: `nosaic_bde.ko` then `nosaic_user_bde.ko`; device nodes
   `c 127 0` and `c 126 0` respectively.
3. **One more `-Werror=missing-prototypes` hit** (`dump_interrupt_regs`
   in the newly-added kernel-side source) — same toolchain-drift category
   as every other fix in this file, same `ccflags-y` fix.
4. **Real probe succeeded** (`linux-user-bde: new probed device unit 0
   dev_no 0 _ndevices 1`) but DMA setup then failed:
   `mmap failed: Operation not permitted`, with the kernel logging
   `range 0x0-0x2000000 outside DMA pool 0x3800000-0x5800000` — i.e.
   userspace asked to map physical address 0 when the real pool was at
   `0x3800000`. Root cause, found by reading the actual ioctl struct:
   `lubde_ioctl_t` (`systems/bde/linux/user/kernel/linux-user-bde.h`) has
   a `bde_kernel_addr_t p0` field *before* the `dx` union that carries
   the DMA pool's physical base address back to userspace. That field's
   size depends on `SAL_BDE_32BIT_USER_64BIT_KERNEL` (or `PTRS_ARE_64BITS`)
   — 8 bytes if either is defined, 4 otherwise. Our kernel module build
   defines `PTRS_ARE_64BITS` (it's genuinely 64-bit — built via plain
   kbuild against the real target kernel); our `-m32` userspace build
   defined neither, so `p0` was 4 bytes there instead of 8, shifting
   every field *after* it (including the pool base address returned by
   `LUBDE_GET_DMA_INFO`) to the wrong byte offset. Fields *before* `p0`
   (like the pool size, which came through correctly as 32MB) were
   unaffected — which is exactly the lopsided symptom observed. OpenBCM
   provides `SAL_BDE_32BIT_USER_64BIT_KERNEL` for precisely this 32-bit-
   userspace-against-64-bit-kernel pairing; added it to
   `OpenBCM/build-diagshell.sh`'s flags and rebuilt.
5. **Fifth attempt: BDE attach succeeds completely, against the real
   chip.** `bcm.diagshell`'s own output: `DMA pool size: 33554432 bytes`
   (32MB, correct) and — the actual result —

   ```
   BDE dev 0 (PCI), Dev 0xb854, Rev 0x03, Chip BCM56854_A2, Driver BCM56850_A0
   ```

   This is a genuine, hardware-confirmed identification: our own,
   independently-built (Option B) OpenBCM userspace SDK, talking over
   real PCI/DMA via our own kernel modules, correctly reads back this
   exact chip's vendor/device/revision ID and resolves it to the right
   driver — on the real spare Cisco Nexus 3172TQ, not a simulation.

**One layer further, and still open**: `soc_attach` (the SOC-level
attach, above BDE) then fails — `soc_info_config: Port config error !!`,
from `soc_trident2_port_config_init()` in `src/soc/esw/trident2.c`. This
is a different, higher-level problem: there is no `config.bcm` at all
(`sal_config_refresh: cannot read file: config.bcm` was logged from the
very first line of every attempt above), so none of the per-board port
configuration variables this function expects are set, and the function
also does live register reads (e.g.
`soc_trident2_max_frequency_get`) that could independently fail this
early in bring-up. Not yet root-caused to the specific sub-step that
returns the error. **This is the next concrete task**, not a surprise:
every real OpenBCM deployment supplies a `config.bcm`; we have not
written one yet.

**Where this leaves Phase 2's own exit criterion** ("can OpenBCM
actually drive this exact die on this exact board," at the BDE layer):
**yes, confirmed independently** — not just inherited from NOSaic's own
prior success with the same SDK/chip (see below), but freshly re-derived
against our own from-scratch build, our own kernel modules, our own
boot path, Option B intact throughout. The remaining `soc_attach`/
`config.bcm` gap is real work, but it's SOC-level configuration, not a
repeat of the attach question.

## `soc_attach` resolved: Phase 2's go/no-go gate is now fully closed

Root-caused by source-level instrumentation of
`soc_trident2_port_config_init()` (temporary `fprintf` tracing, since
removed): the "Port config error" was not a bug anywhere, just the
documented, by-design consequence of zero configured ports. The
function's own logic:

```c
if (port_count[0] == 0 && port_count[1] == 0) {
    if (SOC_CONTROL(unit)->soc_flags & SOC_F_ATTACHED) {
        rv = SOC_E_FAIL;
    }
}
```

`SOC_F_ATTACHED` is already set earlier in `soc_attach()`'s own
sequence, even on a first-ever attach — so with no `config.bcm` at all,
every port's `portmap_parse()` correctly, harmlessly returns
`SOC_E_NOT_FOUND`, `port_count[0]`/`port_count[1]` both stay zero, and
this check turns that into a hard failure. The fix was never a code
change: it was supplying a real `config.bcm`.

A real one — not a guessed one. Guessing was explicitly ruled out: this
exact board's physical lane numbering and PHY MDIO addressing are
irregular (documented in detail in the sibling `nosaic-switch` project,
which drives this same chip family in production), and a wrong port map
"satisfies every bandwidth rule the chip enforces while reaching none of
the right sockets" with no error to catch it.

**Resolved by capturing the real one, live, from this exact spare
unit.** The spare box still had its original vendor NX-OS intact
(confirmed with the operator — this unit was never touched by the
`nosaic-switch`/NOSaic project). Procedure, for reference:

1. Standard Cisco NX-OS password recovery: power-cycle to `loader>`,
   `cmdline recoverymode=1` + `boot bootflash:/<kickstart image>` to
   reach `switch(boot)#`, `configure terminal` + `admin-password
   <new password>` (not `username admin password ...` — that command
   doesn't exist in this limited recovery config mode; `admin-password`
   is the real one, found via `?`).
   **Pitfall**: after setting it, do **not** `reload`. That re-enters
   the loader and discards the one-time recovery auth before the
   system image ever boots — two full cycles of "Login incorrect"
   confirmed this the hard way. The correct next command, in the same
   session, is `load bootflash:/<same image>` — it boots straight into
   the full system without resetting the loader.
2. Logged in as `admin`, `configure terminal` → `feature bash-shell` →
   `run bash sudo su` for a root shell on the live system (not recovery
   mode — this has the real SDK daemon running).
3. Found the real vendor shell at `/isan/bin/bcm-sdk-shell` (not
   `bcm-shell`, which also exists but is a different binary) and ran
   `config show` — a read-only dump of the live SDK's entire config.bcm
   equivalent, 72 ports, ~17KB over the 9600-baud console (took a few
   minutes to fully stream; capturing it needs one continuous console
   connection, since reconnecting mid-stream loses whatever was sent
   while nobody was listening).
4. Ran the capture through `nosaic-switch`'s own
   `tools/mkportmap.sh --stdin`, which collapses the vendor's 72-port
   view into NOSaic's 54-port convention (each 40G cage as one port)
   and converts the per-port keys into `config.bcm` form. Result
   matched the documented lane pattern exactly (copper at 13-16,
   21-32, 45-76; cage masters at 77/81/97/101/105/109) — strong
   independent confirmation the capture and conversion are both
   correct for this specific unit.

Saved under `config-capture/`: the raw `config show` capture and the
generated port map, both dated and named for this specific spare unit
(`n3172tq-spare`). `config-capture/config.bcm` is the file actually
used for the test below — the real captured port map plus the global
(non-port-keyed) ASIC properties from `nosaic-switch`'s own
vendor-derived `asic.conf` reference, with NOSaic-daemon-specific
entries (its `tap_*` bridging config) deliberately left out to keep
Sonic-NOSaic independent, per Option B.

**Result, with `config.bcm` in place and a fresh netboot**:

```
NOSAIC-DBG: after port loop: rv=0 port_count[0]=36 port_count[1]=18 soc_flags=0x1
NOSAIC-DBG: bandwidth_validate returned 0 (Ok)
0:soc_attach: INFO:TABLE DMA setting 1
0:soc_attach: INFO:TSLAM DMA setting 1
SOC unit 0 attached to PCI device BCM56854_A2
BCM-ATTACH-RESULT: OK (BCM56854 attached)
```

54 ports (36 + 18 across the two pipes), matching the captured map
exactly; `rv=0` throughout. `soc_attach` — not just BDE-level chip
identification — now succeeds against the real chip with a real,
board-correct configuration.

Two harmless loose ends, not blocking: a handful of `phy_84848_<n>`
keys log `sal_config_refresh: unknown entry` (the attach proceeds
regardless — this diag-shell build doesn't register that particular
property name, and it isn't one `portmap_parse()` or
`port_config_init()` actually consume); and the smoke-test's own
`ps`/`show` diag-shell commands report `PortStat: Error: bcm ports not
initialized`, because that test script only exercises `soc_attach`, not
the higher `bcm_init()` port-bring-up layer — a separate, later step.

**Also used, built standalone for this**: `tools/nbi-build/`, a small
Go CLI adapted (with permission, Apache-2.0, attributed in the source)
from the same owner's `nosaic-switch` project's NBI-packaging code —
needed because this board's loader only accepts Cisco's specific NBI
container shape. This is boot-image packaging, unrelated to the
SAI/SDK work itself; reusing it doesn't touch Option B's independence
of the actual switch-control stack.

**Cleaned up**: the `NOSAIC-DBG` `fprintf` instrumentation has been
removed from `trident2.c` (restored from the pre-instrumentation copy
taken before Round 1, diffed to confirm the only changes were the
instrumentation itself — no legitimate lines touched). Rebuilt,
relinked, and re-verified against the real chip with a fresh netboot:
`soc_attach` still succeeds cleanly, `SOC unit 0 attached to PCI device
BCM56854_A2`, with no debug output at all.

**Still outstanding**: the spare unit's NX-OS admin password was reset
during this work but never persisted to `startup-config` (the `copy
running-config startup-config` attempt failed with "system not ready"
after the expedited `load`-not-`reload` boot path) — if the box is
rebooted back into NX-OS, password recovery will likely need to be
redone.

**Phase 2 is now fully closed.** Next: Phase 3, a minimal custom SAI
against this same OpenBCM build.

## Phase 3 — minimal custom SAI: `create_switch()` succeeds on real hardware

New tree: `libsai-nosaic/`. `src/sai_entry.c` implements
`sai_api_initialize`/`sai_api_query`/`sai_object_type_query`/
`sai_switch_id_query`/`sai_log_set` (the symbols `VendorSai` requires,
per the plan above); `src/sai_switch.c` implements `create_switch`,
translating it into the same `bcm_*` attach/init sequence Phase 2's diag
shell proved out (`soc_attach` → `soc_misc_init` → `soc_mmu_init` →
`bcm_init`), against the exact `config.bcm` captured from the real unit.
Built as `-m32 -shared -fPIC libsai.so` (same `-m32`/32-bit-userspace
constraint as the diag shell, same reason — see the PLISIM note above),
exercised by a tiny standalone harness (`test/main.c` → `sai_test`,
no `syncd` involved) that calls `sai_api_initialize` then
`create_switch`, matching this phase's documented exit criterion.

First netboot attempts against the real chip hit a real schan-NAK flood
during attach and aborted. Chasing it down took several more netboot
round-trips, each a genuine finding:

1. **Misdiagnosed location, corrected by more patient log capture.** The
   first (truncated) capture looked like the flood started inside
   `soc_misc_init()`. Added `sal_printf` trace points through
   `_soc_trident2_misc_init()`'s substeps (`mem_scan_stop`,
   `parity_enable`, `alpm_cache_check`, `ser_log_init`, `tcam_ser_init`,
   `ser_enable_all`, `port_mapping_init`, `tdm_init`) and let a netboot
   run to completion without interrupting it. Every substep printed
   cleanly — `misc_init()` was never the problem. The real first failure
   is the very first operation of the *next* stage, `soc_mmu_init()`: a
   bulk SBUS-DMA register-array read of `SOURCE_TRUNK_MAP.ipipe0`
   (`_cmicm_sbusdma_reg_array_read`), which fails with a hardware SBUS
   NACK and leaves the chip NAK-flooding every subsequent SCHAN op.
2. **Root cause: PCI bus mastering was never enabled.** This exactly
   matches a symptom NOSaic's own `datapath/td2/bde.c` documents for this
   exact board: with no platform HAL/SCD driver to do it ahead of time,
   `pci_enable_device()` in `linux-kernel-bde.c`'s `_pci_probe()` only
   grants I/O/memory decode, never DMA — plain register reads keep
   working (all `soc_attach()`/`misc_init()` needs), masking the gap
   until the first real SBUS-DMA table operation. Fixed by calling
   `pci_set_master(dev)` in the same spot `lkbde_cpu_pci_register()`
   already does this for the unrelated DNX CPU-PCI path (see that
   function, same file) — the main ESW/XGS probe path just never had it.
   A confirmation `gprintk` proved the fix actually takes effect on this
   board: `PCI_COMMAND before pci_set_master=0x0002 after=0x0006` (the
   bus-master bit, `0x4`, is now set). With this in place the
   `SOURCE_TRUNK_MAP` SBUS-DMA read succeeds and the NAK flood is gone.
   (An earlier attempt at this same fix, writing the raw `PCI_COMMAND`
   register directly instead of calling `pci_set_master()`, was tried
   and judged not to help — reached at a time when the failure's actual
   location was still misdiagnosed as #1 above, so that negative result
   doesn't actually contradict this one; `pci_set_master()` additionally
   updates the kernel's own bus-mastering bookkeeping, not just the raw
   register, which the direct write skipped.)
3. **Separate, non-blocking finding: a real kernel OOPS in
   `nosaic_user_bde.ko`.** `insmod`ing this module (the character-device
   ioctl driver backing the userspace `linux-user-bde.c` BDE library,
   major 126) during the same boot took a page fault inside
   `_devices_init()` (`systems/bde/linux/user/kernel/linux-user-bde.c`),
   dereferencing a bogus small pointer value read from a struct field.
   The crashing `insmod` was killed by the kernel (Oops, not panic) and
   the rest of the boot proceeded unaffected. **Root-caused and worked
   around — see "The `nosaic_user_bde.ko` OOPS: a probe-completion
   race, not a logic bug" further down.**
4. **Packaging gap: missing `libgcc_s.so.1`.** With the DMA fix in place,
   `sai_test` ran dramatically further — through `bcm_esw_port_init()`
   and the rest of `_bcm_modules_init()` — before aborting with
   `libgcc_s.so.1 must be installed for pthread_exit to work`. The
   32-bit initramfs's `/lib/i386-linux-gnu/` had `libc.so.6`/`libm.so.6`
   but not this glibc-internal unwinder dependency, only pulled in at
   actual `pthread_exit()` time (one of the SDK's own worker threads
   exiting), which is why nothing earlier in the run surfaced it. Fixed
   by copying the host's own `/usr/lib/i386-linux-gnu/libgcc_s.so.1`
   (same 32-bit ABI) into the initramfs.

**Result, with both fixes in place and a fresh netboot:**

```
Sonic-NOSaic: PCI_COMMAND before pci_set_master=0x0002 after=0x0006
...
0:bcm_esw_port_init: Warning: Failed to set cpu0 port default TPID: Entry not found
...
create_switch: 0 (switch_id=0x2100000000000000)
SAI-TEST-RESULT: OK (switch created)
sai_object_type_query(switch_id): 33 (want 33)
sai_switch_id_query(switch_id): 0x2100000000000000 (want same)
```

`soc_attach()` → `misc_init()` → `mmu_init()` → `bcm_esw_port_init()` →
`create_switch()` all complete on the real Nexus 3172TQ, and the two
other required-by-`VendorSai` query functions round-trip correctly
against the resulting switch object. The `cpu0 port default TPID`
warning is non-fatal (logged, attach proceeds) and not yet investigated
further.

**Next**: expand `libsai-nosaic` to the rest of Phase 3's core API set
(port, vlan, bridge, fdb, …) per the plan, still unit-tested standalone
without `syncd`.

## The `nosaic_user_bde.ko` OOPS: a probe-completion race, not a logic bug

Carried forward as an open, non-blocking item since Phase 2 (#3 above).
Root-caused this round.

**Where it crashes, precisely.** `_devices_init()`
(`systems/bde/linux/user/kernel/linux-user-bde.c`) does, for each
mem-mapped device:

```c
if (BDE_DEV_MEM_MAPPED(ctrl->dev_type)) {
    ctrl->enabled = 0;
    ctrl->ba = lkbde_get_dev_virt(d);
}
...
readl(ctrl->ba + CMICE_DEV_REV_ID) == 0) {
    ctrl->isr = (isr_f)_cmicm_interrupt;
}
```

`lkbde_get_dev_virt()` is `EXPORT_SYMBOL`'d by the *other* module,
`nosaic_bde.ko` (`systems/bde/linux/kernel/linux-kernel-bde.c`), and
just returns `_devices[d].bde_dev.base_address` — the kernel virtual
address `ioremap()` returned when `nosaic_bde.ko`'s own PCI probe
callback mapped the chip's BAR. That `readl` is a pure interrupt-
handler-selection heuristic (choosing `_cmic_interrupt` vs.
`_cmicm_interrupt`); it is irrelevant to every SAI operation exercised
so far, since nothing in this scaffold yet uses this module's KNET/
interrupt path — register-level SAI calls go entirely through
`nosaic_bde.ko`'s own `/dev/linux-kernel-bde` ioctls.

**Why it's a race, confirmed experimentally rather than by inspection
alone.** `insmod nosaic_bde.ko` returns `rc=0` before `insmod
nosaic_user_bde.ko` is even run, which looked at first like it should
rule out a probe-ordering race — PCI probe runs synchronously inside
`pci_register_driver()` for an already-present device. But two things
pointed the other way: the `-DPTRS_ARE_64BITS` truncation theory this
investigation started with didn't hold (`kernel-modules/bde/Makefile`
already defines it for both modules, so `sal_vaddr_t` is correctly
64-bit on both sides), and `ctrl->ba` is read via a cross-module
exported symbol with **no synchronization of any kind** — no lock, no
barrier, nothing enforcing that whatever `nosaic_bde.ko`'s probe wrote
is visible to `nosaic_user_bde.ko`'s init a moment later, even if the
write already logically happened.

That was tested directly: a single temporary `gprintk()` inserted
right after `ctrl->ba = lkbde_get_dev_virt(d);` in the OpenBCM
submodule (never committed — reverted with `git checkout --` once
done) made the crash disappear across two repeat netboot rounds, just
by perturbing timing — a printk takes an internal lock, which acts as
a memory barrier and costs real wall-clock time, both of which a pure
logic bug would be indifferent to. Confirmed with no vendor-source
changes at all: adding a plain `sleep 1` between `insmod
/opt/nosaic_bde.ko` and `insmod /opt/nosaic_user_bde.ko` in the
initramfs init script also makes the OOPS disappear, reproducibly.

**This is diagnosed, not upstream-fixed.** The real fix belongs in
OpenBCM's own probe-readiness synchronization between these two
modules, which is out of scope here. Our workaround is the one-second
delay between the two `insmod` calls. It has nowhere to land as
committed code in this repo yet — the initramfs init script that does
the `insmod`ing is netboot test-harness scaffolding, built by hand in
the scratchpad for each hardware round, not a tracked template; when
a real init sequence for this module pair exists (Phase 4+, under
`syncd`/boot integration), the one-second delay (or a real
readiness check — e.g. polling for `nosaic_bde.ko`'s own sysfs device
node to appear — would be more principled than a fixed sleep) belongs
there.

## Phase 3 continued — port/vlan/fdb round-trips: exit criterion met

Added `sai_port.c` (`SAI_API_PORT`), `sai_vlan.c` (`SAI_API_VLAN`),
`sai_fdb.c` (`SAI_API_FDB`) to `libsai-nosaic/`, each translating into the
same real `bcm_*` calls the OpenBCM diag shell itself uses
(`bcm_port_enable/speed/link_status_*`, `bcm_vlan_create/destroy`,
`bcm_vlan_port_add/remove`, `bcm_l2_addr_add/get/delete`). Two scope
decisions worth being explicit about, both documented at the top of the
files they affect: `create_port`/`remove_port` don't call any
`bcm_port_create()` (there isn't one for this fixed-port-model chip --
Phase 2/3 already established `bcm_init()` brings up exactly config.bcm's
port map) -- "create" here means claiming a real front-panel port and
applying `SAI_PORT_ATTR_SPEED` to it, nothing more; and
`SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID`/`SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID`
accept a raw `SAI_OBJECT_TYPE_PORT` object id instead of a real bridge
port, since `SAI_API_BRIDGE` doesn't exist yet -- default-1Q bridging
only, matching what's actually been exercised on hardware so far.
(Superseded a round later, below: `SAI_API_BRIDGE` now exists and this
workaround is gone.)
`test/main.c` grew matching round-trip tests for each category, each
printing its own `SAI-<CATEGORY>-TEST-RESULT: OK/FAILED` marker
independent of the overall `SAI-PHASE3-RESULT` (which still means only
"switch created", unchanged, since the netboot init script's grep keys
off it).

First hardware run: `SAI_API_PORT` passed outright -- `PORT_NUMBER`/
`PORT_LIST` enumerated exactly 54 ports (matching the captured port map
exactly, again), and `get`/`set_port_attribute` round-tripped
`ADMIN_STATE`/`SPEED`/`OPER_STATUS` correctly. `create_vlan(100)` failed
with `BCM_E_EXISTS` ("Entry exists"), which also skipped the
vlan-member/FDB tests nested under it (test harness gating, not a
separate FDB bug). Root cause, found by adding a `bcm_errmsg()`-printing
diagnostic and then reading `bcm_xgs3_vlan_table_init()`
(`src/bcm/esw/firebolt/vlan.c`): the exact same `SAL_BOOT_PLISIM` class of
bug Phase 2 already hit and fixed for the diag shell (see the
`sal_boot_flags_get()` note above), just not yet applied to this test's
own init script. `bcm_init()`'s VLAN subsystem init logs `"SIMULATION:
skipped VLAN table clear (assuming hardware did it)"` and skips the real
`VLAN_TABm`/`VLAN_MPLSm` hardware clear whenever `SAL_BOOT_PLISIM` is set
-- true by default the moment the SDK is compiled with `-DPLISIM` (needed
elsewhere for the `-m32` pointer-width reason, unrelated to actually
simulating anything) unless the `SOC_BOOT_FLAGS` environment variable
overrides it. The diag shell's own launch already sets
`SOC_BOOT_FLAGS=0`; this test's init script never did, so on real,
never-actually-cleared-by-anything-else hardware, stale `VALIDf` bits
left over in `VLAN_TABm` made `bcm_vlan_create()` on an in-range vid look
like it already existed. Fixed by adding the same `SOC_BOOT_FLAGS=0`
export to this init script, right before launching `sai_test`.

**Result, with the fix in place and a fresh netboot** -- every category
passes, `"SIMULATION: skipped VLAN table clear"` no longer appears in the
log at all (confirming the real clear now runs):

```
SAI-TEST-RESULT: OK (switch created)
SAI-PORT-TEST-RESULT: OK
create_vlan(100): 0
create_vlan_member: 0
remove_vlan_member: 0
create_fdb_entry(02:00:00:00:00:01): 0
get_fdb_entry_attribute(BRIDGE_PORT_ID): 0
remove_fdb_entry: 0
remove_vlan(100): 0
SAI-VLAN-TEST-RESULT: OK
SAI-FDB-TEST-RESULT: OK
```

**Phase 3's documented exit criterion -- "standalone SAI unit tests
(switch/port/vlan/fdb create + get/set attribute round-trips) pass
without syncd involved" -- is now met**, on the real Nexus 3172TQ, not a
mock. (The `nosaic_user_bde.ko` `_devices_init` OOPS from the section
above is now root-caused -- see "a probe-completion race, not a logic
bug" -- and didn't block anything here either way.)

## Phase 3 continued — `SAI_API_BRIDGE`: real bridge ports replace the raw-port workaround

VLAN/FDB's "accept a raw `SAI_OBJECT_TYPE_PORT` oid instead of a real
bridge port" simplification (above) is gone: `sai_bridge.c` now
implements `SAI_API_BRIDGE` for real, and `sai_vlan.c`/`sai_fdb.c` were
updated to require an actual `SAI_OBJECT_TYPE_BRIDGE_PORT` object in
their `BRIDGE_PORT_ID` attributes, matching real SAI exactly instead of
working around it.

Scope, same default-1Q-only boundary as before, just moved up a layer:
there is exactly one bridge object -- the implicit default 1Q bridge
every switch has, exposed via `SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID`
(wired up in `sai_switch.c`); `create_bridge` rejects any attempt to
make another one, since real SAI's own `@condition` annotations in
`saibridge.h` say a plain `SAI_BRIDGE_PORT_TYPE_PORT` bridge port's
`BRIDGE_ID` isn't even settable at create time (only `SUB_PORT`/
`1D_ROUTER`/`TUNNEL`/... types need it) -- exactly the type orchagent
creates for a base front-panel port, and the only one this scaffold
supports; every other bridge port type returns
`SAI_STATUS_NOT_SUPPORTED`. The bridge port object id itself is a 1:1
wrapper carrying the same real bcm port number `sai_port.c`'s own
`SAI_OBJECT_TYPE_PORT` oid does, so `sai_vlan.c`/`sai_fdb.c` recover the
port with no separate lookup table.

`test/main.c`'s vlan/fdb test now creates a real bridge port first
(`create_bridge_port` with `TYPE=PORT`, `PORT_ID=`the first port out of
`SAI_SWITCH_ATTR_PORT_LIST`), round-trips its attributes
(`get_bridge_port_attribute`/`set_bridge_port_attribute` on
`ADMIN_STATE`), and passes that bridge port id into vlan-member and FDB
entry creation exactly where the raw port oid went before. Also fixed
along the way: the FDB test's gating on VLAN creation succeeding is a
real dependency (FDB entries are keyed by `{mac, bv_id}`, and
`bv_id` has to be a vlan that actually exists in hardware) -- but the
harness used to print a plain `FAILED` for a test that never actually
ran. It now prints `SAI-FDB-TEST-RESULT: SKIPPED (vlan not created)` in
that case instead, so a real failure and a skip read differently.

**Result, same real hardware, fresh netboot** -- `SAI_API_BRIDGE`'s own
round-trip passes alongside everything from the section above, with no
`<-- FAILED` anywhere in the log:

```
SAI-PORT-TEST-RESULT: OK
sai_api_query(SAI_API_BRIDGE): 0
create_bridge_port: 0
get_bridge_port_attribute(TYPE/PORT_ID/ADMIN_STATE): 0
set_bridge_port_attribute(ADMIN_STATE=true): 0
create_vlan(100): 0
create_vlan_member: 0
...
remove_bridge_port: 0
SAI-BRIDGE-TEST-RESULT: OK
SAI-VLAN-TEST-RESULT: OK
SAI-FDB-TEST-RESULT: OK
```

## Phase 3 continued — basic IPv4 routing: VR, router interface, neighbor, next hop, route

Five more categories, forming the chain orchagent drives for ordinary
IPv4 unicast routing: `sai_virtual_router.c` (`SAI_API_VIRTUAL_ROUTER`),
`sai_router_interface.c` (`SAI_API_ROUTER_INTERFACE`), `sai_neighbor.c`
(`SAI_API_NEIGHBOR`), `sai_next_hop.c` (`SAI_API_NEXT_HOP`), and
`sai_route.c` (`SAI_API_ROUTE`).

Scope, consistent with everything above: IPv4 only; router interfaces
are `SAI_ROUTER_INTERFACE_TYPE_VLAN` only (this chip's `bcm_l3_intf_t`
has no physical-port field at all -- a routed *port* is really a
single-port VLAN under the hood in every Broadcom SAI, not built here);
a next hop can only be created once its matching neighbor already
exists, since the real chip's egress object (`bcm_l3_egress_t`) needs a
resolved `{vlan, mac}` up front and the neighbor's own L3 host-table row
is the only place that comes from (the same kind of real dependency
`sai_fdb.c`'s vlan-scoping already has); and a route's `NEXT_HOP_ID` can
only be a plain next hop, not a next-hop-group/router-interface/port.
`sai_virtual_router.c` is pure id bookkeeping -- OpenBCM's `bcm_vrf_t`
is just an `int` tag carried directly by `bcm_l3_intf_t`/`bcm_l3_host_t`/
`bcm_l3_route_t`, no `bcm_vrf_create()` of its own exists.

**Four real findings getting this chain to actually pass, each found by
reading OpenBCM source after a generic hardware failure**, in the order
hit:

1. `create_router_interface` → `bcm_l3_intf_create` → `BCM_E_PARAM`.
   `_bcm_esw_l3_intf_create()` (`src/bcm/esw/l3.c`) hard-rejects an
   all-zero `l3a_mac_addr`. Our test set the MAC via a separate
   `set_router_interface_attribute` call *after* create, so create
   itself got all zeros. Real SAI's own spec defaults
   `SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS` from the owning virtual
   router's `SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS` -- fixed by having
   `sai_virtual_router.c` default a freshly created VRF's own
   `SRC_MAC_ADDRESS` to a fixed non-zero placeholder instead of
   all-zero, and `sai_router_interface.c` inherit it at create time
   when the caller doesn't supply one.
2. `set_router_interface_attribute` → `bcm_l3_intf_create` with
   `BCM_L3_WITH_ID` → `BCM_E_EXISTS`. The same `_bcm_esw_l3_intf_create`
   treats `WITH_ID` alone, on an id that already exists, as a duplicate
   create -- updating in place needs `BCM_L3_REPLACE` too.
3. `create_next_hop` → `bcm_l3_egress_create` → `BCM_E_DISABLED`
   ("Operation disabled"). `bcm_xgs3_l3_egress_create()`
   (`src/bcm/esw/firebolt/l3.c`) requires
   `BCM_XGS3_L3_EGRESS_MODE_ISSET(unit)`, a mode `bcm_init()` does not
   turn on by itself -- fixed by calling `bcm_switch_control_set(unit,
   bcmSwitchL3EgressMode, 1)` once in `do_attach()` right after
   `bcm_init()` succeeds.

**Result, same real hardware, fresh netboot** -- every category from
port through route passes, zero `<-- FAILED` lines in the whole log:

```
SAI-PORT-TEST-RESULT: OK
SAI-BRIDGE-TEST-RESULT: OK
SAI-VLAN-TEST-RESULT: OK
SAI-FDB-TEST-RESULT: OK
create_virtual_router: 0
create_router_interface: 0
set_router_interface_attribute(SRC_MAC_ADDRESS): 0
create_neighbor_entry(10.10.10.2): 0
get_neighbor_entry_attribute(DST_MAC_ADDRESS): 0
create_next_hop(10.10.10.2): 0
create_route_entry(10.10.10.0/24): 0
get_route_entry_attribute(NEXT_HOP_ID): 0
remove_route_entry: 0
remove_next_hop: 0
remove_neighbor_entry: 0
remove_router_interface: 0
remove_vlan(200): 0
remove_virtual_router: 0
SAI-L3-TEST-RESULT: OK
```

**Nine SAI categories now pass standalone on real hardware**: switch,
port, bridge, vlan, fdb, virtual-router, router-interface, neighbor,
next-hop, route. Still open, carried forward:
`next-hop-group`/`lag`/`hostif`/`stp`/`policer`/`buffer`/qos/`acl` not
started.

## Phase 3 continued — `SAI_API_HOSTIF`: real traps, bookkeeping netdevs

`sai_hostif.c` implements the whole `sai_hostif_api_t` table: hostif,
hostif_table_entry, hostif_trap_group, hostif_trap. Two different scope
levels in one file:

- **hostif_trap_group and hostif_trap are real hardware state.** A
  trap group is just a CPU COS queue number; a trap programs
  `bcm_rx_cosq_mapping_set()` to steer a given `bcm_rx_reasons_t` bit
  at that queue, read back via `bcm_rx_cosq_mapping_get()` for
  round-trip testing the same way every other category here is tested
  (no live traffic needed or available in this harness). Only the
  trap types with an unambiguous, direct reason-code match are wired
  up -- `STP`, `ARP_REQUEST`/`ARP_RESPONSE`, `DHCP` -- everything else
  returns `SAI_STATUS_NOT_SUPPORTED` rather than guess at a
  field-processor rule or multi-reason combination nothing here can
  verify.
- **hostif and hostif_table_entry are pure SAI-level bookkeeping.**
  There is no KNET kernel module in this scaffold yet (only the BDE
  modules Phase 2 built), so there's no real Linux netdev behind a
  "host interface" -- `create_hostif` validates and stores the SAI
  object, round-tripped through get/set, with no actual packet
  delivery to a kernel interface. Building that is a separate,
  real subsystem this library doesn't have yet, not a shortcut taken
  by guessing at KNET's contract.

**One real finding, same discovery method as every fix above** (a
generic hardware failure, a `bcm_errmsg()` diagnostic added at the
call site, then reading OpenBCM source for the real cause):
`create_hostif_trap(STP)` failed `BCM_E_PARAM` (`rv=-4`) at
`bcm_rx_cosq_mapping_set()`. `bcmRxReasonStp` is a real SAI-adjacent
enum value, but this chip's own CPU-COS-mapping key table
(`_bcm_trident2_cpu_cos_map_key` in `src/bcm/esw/rx.c`, selected via
`SOC_IS_TD2_TT2`) doesn't contain it -- that reason is only used by an
unrelated Triumph3 egress-pipe table. `bcmRxReasonBpdu`
("PROTOCOL_BPDU") is the one Trident2 actually has, and is what real
STP BPDU frames are tagged with on this silicon. Fixed by mapping
`SAI_HOSTIF_TRAP_TYPE_STP` to `bcmRxReasonBpdu` instead.

**Result, same real hardware, fresh netboot** -- the whole hostif
chain passes, zero `<-- FAILED` anywhere in the log:

```
sai_api_query(SAI_API_HOSTIF): 0
create_hostif_trap_group: 0
create_hostif_trap(STP): 0
get_hostif_trap_attribute(PACKET_ACTION/TRAP_GROUP): 0
create_hostif(eth0): 0
set_hostif_attribute(OPER_STATUS=true): 0
get_hostif_attribute(NAME): 0
create_hostif_table_entry: 0
get_hostif_table_entry_attribute(TRAP_ID): 0
remove_hostif_table_entry: 0
remove_hostif: 0
remove_hostif_trap: 0
remove_hostif_trap_group: 0
SAI-HOSTIF-TEST-RESULT: OK
```

**Ten SAI categories now pass standalone on real hardware**: switch,
port, bridge, vlan, fdb, virtual-router, router-interface, neighbor,
next-hop, route, hostif. Still open, carried forward: KNET (real
netdevs/packet I/O), `next-hop-group`/`lag`/`stp`/`policer`/`buffer`/
qos/`acl` not started.

## Phase 3 continued — `SAI_API_STP`: a clean 1:1 match, first try

`sai_stp.c` implements `sai_stp_api_t` (STP instances and per-port
state) as a direct translation onto OpenBCM's own Spanning Tree Group
(STG) module -- `bcm_stg_create`/`destroy` for the instance,
`bcm_stg_stp_set`/`get` for a port's state within it. Unlike
`sai_hostif.c`'s two-tier scope, this is a clean 1:1 match end to end:
OpenBCM's STG concept *is* what `SAI_OBJECT_TYPE_STP` models, nothing
narrowed or deferred. The one piece of software bookkeeping is
`SAI_STP_ATTR_PORT_LIST` -- OpenBCM's STG API has no "list every port
configured in this group" query (`bcm_stg_stp_set/get` take an
explicit port and don't require any VLAN-membership relationship at
all), so which bridge ports have an SAI-level `STP_PORT` object in a
given instance is tracked here purely to answer that one attribute;
the state itself always comes from `bcm_stg_stp_get()`, never a shadow
copy.

**First hardware round passed outright** -- no diagnostic round
needed, the only case so far in Phase 3's L3-and-up work:

```
sai_api_query(SAI_API_STP): 0
create_stp: 0
get_stp_attribute(BRIDGE_ID): 0
create_stp_port(FORWARDING): 0
get_stp_port_attribute(STATE): 0
set_stp_port_attribute(STATE=BLOCKING): 0
get_stp_port_attribute(STATE) (after set): 0
get_stp_attribute(PORT_LIST): 0
remove_stp_port: 0
remove_stp: 0
SAI-STP-TEST-RESULT: OK
```

**Eleven SAI categories now pass standalone on real hardware**:
switch, port, bridge, vlan, fdb, virtual-router, router-interface,
neighbor, next-hop, route, hostif, stp. Next: either round out more of
Phase 3's core category list
before moving on, or start Phase 4 (wiring into
`syncd`/`sonic-sairedis`) with what exists now -- not yet decided.

## Real link training: the 48 copper ports come up, the six QSFP cages don't yet

Every category above was validated with `create_port`/`get`/`set`
round-trips against the SDK -- never against a real cabled link
partner. This section is the first time that changed: a second spare
N3172TQ, cabled port-for-port (QSFP 49 to QSFP 49, copper 7/17/27/37
to a spare Arista 7050TX-64's matching ports), both boxes running
real, independent, mature switch software on the far end
(`nosaic-switch`, not simulated). The question for each link: does
`SAI_PORT_ATTR_OPER_STATUS` actually read `UP` against something real,
not just that every call returns success.

**Copper (BCM84848, 10GBASE-T): fixed, confirmed on real hardware.**
`nosaic_set_port_attribute`'s generic `SAI_PORT_ATTR_SPEED` handler
only ever called `bcm_port_speed_set()` -- never touched
autonegotiation. All four cabled copper ports (7, 17, 27, 37) stayed
`OPER_STATUS=DOWN` for a full 20s poll with every SAI call reporting
success and no error anywhere, while the far end (a different,
already-working `nosaic-switch` box) showed the same four ports
genuinely linked against this board's *default* OS. `nosaic-switch`'s
own `datapath/td2/phy.c` already has the answer, stated as plainly as
a comment gets: *"10GBASE-T has no way to bring a link up without
[autonegotiation] -- a port left with autoneg off is a port that will
never link, to anything, for ever, and it presents as a dead cable: no
carrier, no speed, no error."* Their own file also settles a question
that mattered here -- whether this board needs their custom i2c-bus
PHY driver hookup at all: `datapath/td2/phybus.c` states "a board with
no `scd_pci` -- the Nexus 3172TQ, whose PHYs are on the ASIC's own
MDIO and belong to the SDK" -- so on this specific board (unlike their
Arista boards) `bcm_port_probe`'s normal attach-time binding already
reaches the BCM84848s via `config.bcm`'s `port_phy_addr_<n>`; only the
explicit autoneg-enable call was missing. Fixed by adding
`bcm_port_autoneg_set(unit, p, 1)` to the `SPEED` handler for every
port that is not one of the six QSFP cages (`nosaic_port_is_copper_84848`).

**Result, real hardware, both ends real NOSaic/Sonic-NOSaic code**:

```
sai_api_initialize: 0
sai_api_query(SAI_API_SWITCH): 0
sai_api_query(SAI_API_PORT): 0
port7 oid: ...   port 7 set_port_attribute(SPEED=10000): 0
port17 oid: ...  port 17 set_port_attribute(SPEED=10000): 0
port27 oid: ...  port 27 set_port_attribute(SPEED=10000): 0
port37 oid: ...  port 37 set_port_attribute(SPEED=10000): 0
...
COPPER-LINK-RESULT port 7: UP
COPPER-LINK-RESULT port 17: UP
COPPER-LINK-RESULT port 27: UP
COPPER-LINK-RESULT port 37: UP
```

All four came up within the 20s poll window (27 and 37 within 3-4s,
7 and 17 by 19s) -- the first real, cabled, far-end-verified link this
project has brought up end to end.

**QSFP (BCM84328 retimer, 40G, DAC-cabled): still open.** Several real,
confirmed-fixed bugs were found and corrected along the way by diffing
this board's `config.bcm` against `nosaic-switch`'s own live, working
copy for this exact board model (`/etc/nosaic/portmap.conf`,
`retimer.conf`, `portmode.conf`):

- Only each cage's *primary* lane was declared in `portmap_<n>.0=`,
  `phy_84328_<n>`, `phy_aux_voltage_enable_<n>` and
  `serdes_fiber_pref_<n>` -- the three subsidiary lanes of every
  4-lane cage (e.g. 50-52 for cage 49) were entirely undeclared, so
  (quoting `nosaic-switch`'s own comment on this exact bug) "the SDK
  had no idea physical lanes 78-80 belong to port 49's 40G group, so
  the port was formed from one lane out of four." Fixed: all 24
  lane-ports across the six cages now carry all four properties.
- `port_phy_addr_xe<n>` (the SOC-port-name form) is tried before
  `port_phy_addr_<n>` (the logical-port form) by
  `soc_property_port_get_str()`, and `nosaic-switch` found this
  resolved two of their six cages to the wrong retimer MDIO address
  entirely. Fixed by replacing the ambiguous `xe`-keyed entries for
  the cage address range with explicit logical-port-keyed ones.
- The retimer's cage-enable bit (vendor register `1.0xc8e4` bit 15)
  and the autoneg-disable/interface settling have to happen *before*
  `bcm_port_enable_set`, not after -- ported into
  `nosaic_phy_cage_enable()`, called from the `SPEED` handler.

Each of these is individually confirmed correct: the retimer's
firmware broadcast-download genuinely completes (`GP_REG_4=0x600d`,
firmware revID `0x29`, all six cages), the cage-enable bit sets and
reads back correctly, and the raw per-lane signal-detect register
(`1.0xc877`) reads `0x001f` (all four lanes) even before any of our
code runs. Despite all of that, port 49 has never read
`OPER_STATUS=UP` across many netboot rounds -- and critically, **the
far end's own port 49, under its own mature, already-correct
`nosaic-switch` code, is down too** (`nosaic show ports` on the
reference box). Every other cage on each box that has ever been
checked links fine. Forcing `BCM_PORT_IF_CR4` instead of the SDK's
default `SR4` was tried and ruled out -- `nosaic-switch`'s own `sdk.c`
states SR4 is correct here ("what this board's own
`serdes_fiber_pref` says the cages are...none of these is ours to
second-guess") and forcing CR4 alone did not produce a link either.

**Update: "a bad cable or a faulty cage" (the earlier leading
suspicion above) is no longer the operating theory** -- a cable
reseat changed nothing, and several real, concrete findings since have
moved this well past "maybe it's just hardware":

- **A real, confirmed mutual-TX-squelch deadlock.** `phy84328.c`'s own
  comment on `_phy_84328_micro_tx_squelch_enable`: *"The microcode
  automatically squelches tx in 1.c066[10] when opposite side has no
  link. Setting 1.ca18[7] disables the microcode from squelching."*
  This is **on by default** during ordinary link bring-up -- the only
  place the driver itself ever clears it is the PRBS test-pattern
  path. Two sides that each refuse to transmit until they see the
  other's link, when neither can see the other's link *because*
  neither is transmitting, is a real deadlock. Disabling bit 7 of
  register `0xca18` on both ends (bypassing the driver directly, since
  no public SAI/BCM call reaches it) produced the first genuine,
  reproducible, bidirectional change this port pair has ever shown:
  the far end's firmware-reported signal detect now correctly tracks
  whether real signal is arriving from us, rather than reading `0x0000`
  regardless.
- **A documented register-read trap that invalidated a lot of earlier
  evidence.** `nosaic-switch`'s own `datapath/td2/phy.c` states, from
  their own prior investigation: raw MIIM reads of register `1.10`
  (PMD signal detect) return `0x0000` *even on a linked, traffic-
  passing cage* -- "the driver simply does not serve 1.10 from the
  wire." The correct value requires reading through the bound driver
  (`soc_phyctrl_reg_read`), not raw `soc_miimc45_read`. Every `1.10`
  reading taken via the raw path anywhere in this investigation,
  before this was found, was this exact documented non-answer, not
  real evidence either way.
- **Real levers tried and ruled out for the remaining asymmetry.**
  With squelch disabled on both ends (confirmed persistent) and the
  far end now confirmed receiving good signal from us, **our own RX
  side still never reports lock** -- raw per-lane energy (`0xc877`)
  stays present throughout, but the true-path `1.10` read never
  catches up. Tried against this specific symptom, each via the SDK's
  own public API, none changing it: an explicit RX CDR sequencer
  restart (`BCM_PORT_PHY_CONTROL_RX_SEQ_TOGGLE`); a full admin-state
  flap; and applying the retimer equalization values captured from two
  cages on this same board that *do* link (cages 65 and 69, identical
  values on both: `0xc80e=0x0202`, `0xc876=0x0001`, `0xc87c=0xffb1`) to
  port 49 on both ends, confirmed stuck via register read-back.
- **The chip does real adaptive receive training, and it's reachable,
  but not yet read out successfully.** `phy84328.c`'s
  `_phy_84328_diag_dsc` (dispatched publicly via
  `soc_phyctrl_diag_ctrl(..., PHY_DIAG_CTRL_DSC)`) reports, per lane:
  VGA gain, peaking-filter setting, all 5 DFE tap bins, slicer target/
  offsets, and the frequency/clock-phase training integrators -- i.e.
  whether the adaptive equalizer is doing anything at all, not just
  whether CDR locked. Wiring it into the diagnostic test and calling it
  live produced no visible output at any of 7 call sites, with the
  rest of the test running normally around each one -- not yet
  explained; the leading theory is output lost to the serial console
  during a long MDIO-heavy stall, not the call itself failing.

Net: our RX never locking, while the far end's RX now demonstrably
does lock onto real signal from us once squelch is disabled, is a real
and still-unexplained asymmetry -- the actual open question, not cable
condition or an un-poked driver bug.

**Update, after the netboot fix above made repeated, reliable test
runs possible: the DSC readout finally worked, and it reframes the
problem again.** Across two clean back-to-back boots, `_phy_84328_diag_dsc`
printed its live table at all 7 call sites (the "no visible output"
problem above turned out to simply be that no build containing this
call had ever booted reliably until the NBI header was fixed -- not a
dropped-output mystery; the call works fine). What it shows:

- The **SYS side** (TD2 ASIC <-> retimer, a few millimeters of
  on-board trace) shows real, active adaptation: VGA gain moved off
  its power-up default (`0047` -> `0032`), the slicer target moved
  (`0175` -> `0150`), the clock-phase integrator moved (`032` ->
  `036`), and the per-lane slicer offset fields (PE/ZE/ME/PO/ZO/MO)
  are non-zero and differ per lane -- this is a chip that is actively
  training on that side.
- The **LINE side** (the external DAC cable to the far end) reads
  *exactly* its power-up defaults -- every field, every lane -- at
  all 6 LINE-side checkpoints taken across the test (before, after
  every admin/squelch/rxseq action, and at t=0/15/30/45s). It never
  once shows any adaptation activity, the whole run.
- Re-kicking `BCM_PORT_PHY_CONTROL_RX_SEQ_TOGGLE` every 5 seconds
  during the 60s poll (instead of only twice, up front) changed
  nothing -- confirmed, two full runs. Reading the driver's own
  software-RX-LOS state machine (`_phy_84328_sw_rx_los_check`)
  explains why this was never going to work: its `RESET` state only
  advances when `rx_seq_done` is *already* true. If CDR has never
  locked even once, there is no retry path in the driver itself that
  recovers from that -- it is not a software timing problem.

Taken together with the earlier finding that **the far end's own port
49, under its own mature, otherwise-working `nosaic-switch` code, is
down too**: this now looks like a symmetric failure of the LINE-side
receive path on *both* boxes against *this specific cable/cage pair*,
while every other cage on each box, and the SYS-side internal path on
this one, work normally. That pattern -- both ends' external path
dead, both ends' internal path fine -- points back toward the
physical layer (the specific DAC cable, or the specific cage pair)
more than it points at software on either end, the earlier cable
*reseat* finding nothing notwithstanding (a reseat rules out a loose
connection, not a bad or wrong-spec cable). **Not yet tried: swapping
in a different DAC cable, or testing port 49 against a different port
on the far end**, to separate "this cable" from "this port" as the
common factor.

Reconfirmed live and independently this session, read-only, without
touching the far end's running `nosd` (15h43m uptime, a real production-
adjacent box, not idle/stale): `nosaic show ports` there shows
`eth1_49  up  down  40000` -- admin up, oper down, exactly mirroring
this side -- while `nosaic show lldp` shows real, working neighbors on
`eth1_31`, `eth1_32` and `eth1_54`. That box's link-forming logic is
demonstrably fine elsewhere; port 49 specifically is the outlier on
both ends. This is new, fresh confirmation of the symmetric-failure
picture, not a restatement of the earlier `nosaic show ports` finding.

**Eleven SAI categories still pass; one new real-hardware milestone**:
a cabled link, both ends independent real code, reads `UP`. QSFP
cage bring-up carries forward as open work.

### Netboot build gotcha: "Vendor info too big" was a malformed NBI header, not a flaky loader check -- root cause found and fixed

The theory below this heading in earlier revisions of this file --
that the loader's vendor-info check is simply flaky, unrelated to
image content -- was wrong, and is kept here struck through only as a
record of the dead end. The real cause: **our `.nbi` headers had the
wrong "last segment" flag and garbage bytes sitting in an unused
fourth descriptor slot**, and the loader's segment parser (reverse
engineered independently, on this same hardware, in the separate
`cisco-re` project -- `tools/nbi_build.py` and
`devices/n3k-3172tq/notes/bootloader.md` on its `n3172tq-recon`
branch) **parses at most four segment descriptors and reads a missing
one from beyond the header it kept, as garbage.** Whether that garbage
happens to look like an oversized vendor-info field (our
"Vendor info too big"), a bad load address, or nothing at all is a
function of whatever bytes were sitting there -- which is exactly why
the failure rate looked random and untied to content or size no
matter what we varied.

Confirmed directly: dumping the header of `n3172tq-sai52.nbi` (an
early build that *did* boot reliably) shows its last real segment
(`vtag 21`) correctly flagged `0x04` and a cleanly-zeroed unused fourth
descriptor. Every build from `sai53` onward -- however they actually
got built; that process predates this note and wasn't left as a
script -- has that same segment's flag at `0x00` and non-zero garbage
in the fourth slot. That matches the loader's documented behavior
exactly: with no "last segment" marker, it keeps reading past the real
data into whatever follows, and what follows is undefined.

The fix: this repo already has its own correct NBI builder, ported
with permission from `nosaic-switch`'s `internal/imgbuild/nbi.go` --
`tools/nbi-build/` (`main.go`, `nbi-build` binary). It emits exactly
the shape Cisco's own images use (boot-sector segment, kernel-body
segment, optional initrd segment, each one tail-padded and sector-
aligned per the comments in that file) and correctly marks the true
last segment with flag `0x04`, leaving every unused descriptor slot
zeroed. **Always rebuild through this tool -- `./nbi-build -kernel
<bzImage> -initrd <initrd.img> -cmdline "..." -out <out.nbi>` -- never
by hand-patching a header or reusing one byte-copied from a previous
build.** Rebuilding the current round's kernel+initramfs through it
produced `n3172tq-sai61.nbi`, which booted clean, twice in a row, with
no loader error at all -- full Linux boot, BDE/PHY init for all 54
ports, and the port-49 diagnostic ran to completion both times. Where
dozens of consecutive retries of the malformed `sai53`-`sai60` images
had failed, this was 2/2.

One practical consequence worth flagging for future rounds: the actual
shell/script that built `sai53` through `sai60` wasn't preserved, so
there's no fix to apply to it -- the fix is to stop using it and build
exclusively through `tools/nbi-build/` from here on.

### A second QSFP cage, with a real fiber link, surfaces a different
### failure: real RX adaptation, but a persistent LOCAL fault

The lab re-cabled the faceplate's "port 50" QSFP cage (bcm port 53
per `portmap_53.0=81:40` -- a separate physical 40G cage from port
49's, not one of its subsidiary lanes, despite the similar numbering)
with a real fiber 40G optic on both this box and the far end. Link
lights showed green on both sides before any software test ran.

(A detour first: "port 50" was initially misread as bcm port 50 --
`portmap_50.0=78:10:i`, one of cage 49's *subsidiary lane* placeholder
declarations, there only so the SDK's flex-port bookkeeping knows
lanes 78-80 belong to port 49's bonded group, not an independently
usable port. Enabling it for real (dropping the `:i` flag) tripped the
SDK's own flex-port bandwidth-coverage check in
`soc_trident2_port_portmap_parse` -- "Port 49 bandwidth 10 Gb is not
enough to cover flex port for port 51/52" -- resolved by also removing
the still-`:i` lanes 51/52 from the declaration entirely. That got bcm
port 50 to attach cleanly, but it tested the wrong physical port: it
stayed down, with the exact same frozen-at-defaults LINE-side DSC
signature as port 49, which briefly looked like it ruled out "bad DAC
cable" -- interesting in isolation, but moot once the real port was
identified, and reverted in full before the real test. config.bcm is
back to its original, committed state; `git diff` against HEAD on it
is empty.)

The real test, on bcm port 53: dramatically different from every
port-49 capture to date.

- `interface=28 (SR4, fiber)` -- the SDK auto-detects the fiber optic
  correctly.
- The standard signal-detect path (`1.10`, both the raw MIIM read and
  the driver-bound read) reads `0x0000` before admin-up and flips to
  `0x001f` (all 4 lanes) within seconds of admin-up -- the exact
  "microcode starts reporting once cage-enable and unsquelch line up"
  behavior documented from the far end's own working cages. Port 49's
  LINE side never once did this, in any round.
- The DSC table, which stayed frozen at bare power-up defaults on port
  49's LINE side for the entire investigation, **moves** here: PPM
  (the frequency-offset integrator) picks up real non-zero, per-lane-
  distinct values; VGA drops from the default `0047` to `0032`;
  `SL_TRGT` moves from `0175` to `0150`; the PE/ZE/ME/PO/ZO/MO
  equalizer taps pick up real, changing, per-lane values across
  successive reads (e.g. lane 0's `PO` moving `-2` to `15` between two
  captures seconds apart). This is a retimer actively adapting to a
  real incoming optical signal -- something that never happened on
  port 49's LINE side even once.
- `bcm_port_resource_get` and `bcm_port_pmd_rx_lock_status_get` both
  return `BCM_E_UNAVAIL` on this board/driver combination, same as
  previously found for port 49 -- not useful here either.
- `bcm_port_fault_get` (not tried on port 49) tells a clear story:
  `flags=0x1`, `local=1 remote=0`, on every single poll across a full
  90-second window with zero change. **LOCAL fault, not remote** --
  this device considers its own receive path faulted, continuously,
  the entire time, even while the analog layer is clearly receiving
  and adapting to something real.

Net: this is a different failure mode from port 49's, and a more
specific one. The analog/PMD layer is unambiguously healthy here --
real signal, real per-lane adaptation. The block is downstream of
that, at whatever layer `LOCAL_FAULT` actually represents for this
PHY (most likely PCS block-lock / 4-lane alignment across the bonded
40G link, possibly a lane-order or polarity mismatch rather than a
signal-quality one, though that's not yet confirmed against source).
config.bcm has no explicit lane-map/polarity overrides for any port on
this board, including the 48 copper ports that do work, so there's no
existing working example on this config to diff against yet.

Not yet done: reading `phy84328.c`'s fault/PCS-lock reporting path to
find out exactly what condition sets `LOCAL_FAULT` for this part
(narrows "lane alignment" from a guess to a confirmed mechanism, or
rules it out); checking whether the far end's own port shows a
matching or different fault state at the same time (its `nosaic` CLI
exposes no fault/PHY diagnostic, so this would need another way in,
same open question left from the port-49 far-end investigation).

## Far end, stock NX-OS: same port, same cable, same optics -- links up

That "another way in" for the far end: netbooted the far box's own stock
Cisco NX-OS kickstart/system image (`n3100-compact.7.0.3.I7.9.bin`) instead
of NOSaic, independent of anything in this repo or in `nosaic-switch`, to
settle whether the LOCAL_FAULT above is a hardware/cabling/optics problem
or a software one.

Under stock NX-OS, `Eth1/53` (NX-OS's own numbering for this same
faceplate "port 50" cage) comes up `connected`, full-duplex, 40G, transceiver
`QSFP-40G-SR-BD` -- the identical optic model installed on the near box's
matching port -- with `show interface eth1/53 transceiver details` and
real, incrementing TX byte/packet counters (not just a status flag) over a
sustained observation window.

This is the same cable and the same two optics this whole investigation has
been looking at from the near side. Stock NX-OS proves both ends of the
physical layer -- fiber, connectors, transceivers -- are good. The LOCAL_FAULT
seen above is therefore not a hardware condition: it is specific to what our
own SAI/datapath bring-up does with this port that NX-OS's driver does not.
That reframes the open question from "find what sets LOCAL_FAULT" to "find
what NX-OS's bring-up does differently for this cage" -- retimer (BCM84328)
programming and lane polarity/mapping are the leading candidates, since
`config.bcm` on this board has no explicit polarity/lane-map override for
any port, including the 48 copper ports that do work.
`config/generated/polarity.conf` (checked into `config-backups` for this
board) has not yet been compared against what NX-OS actually programs into
the retimer for this cage -- that comparison is the natural next step.

## Port 49 under the same stock NX-OS: also links up -- overturns the hardware theory

Port 49's own investigation (above) had settled, after real effort to rule
out software on both ends, on "this looks like the physical layer (the DAC
cable, or this cage pair) more than software" -- because the symmetric
failure held under *two independent, mature codebases*: ours, and the far
box's own `nosaic-switch`, which gets everything else right on this exact
board. That was the strongest evidence for a hardware fault anywhere in this
investigation.

Booted the same far box into the same stock NX-OS image again, this time with
the original DAC cable on port 49 left exactly as `nosaic-switch` had it
cabled. `Eth1/49` comes up `connected`, full-duplex, 40G, admin+oper both up,
`show interface ethernet1/49` showing real counters on both directions (52 RX
/ 31 TX packets, mostly multicast -- LLDP/CDP-shaped traffic, not a bare
status flag) and only one link flap total since boot. The transceiver reads
back correctly too: `QSFP-40G-CR4`, Arista `QSFP-40G-PDAC1M`, a 1m passive
DAC -- exactly the cable this whole port-49 investigation has been about.

This overturns the hardware conclusion. The DAC cable and both cages are
fine. What's left is a second, independent confirmation that whatever is
wrong is in software -- and a harder question than port 53's, since here
*two separately-written* codebases (this repo's SAI and `nosaic-switch`'s
own `datapath/td2` driver) both fail on this exact port/cable pair the same
way (RX never locks, LINE-side DSC stuck at defaults on both ends) while
NX-OS succeeds. That is more consistent with both codebases sharing a gap
specific to **DAC/copper (CR4) cages** -- as opposed to port 53's fiber
(SR4) cage, which is a different interface mode on the same BCM84328 retimer
-- than with two unrelated bugs that happen to look identical. Worth
comparing against `nosaic-switch`'s own `phy84328.c` CR4-specific paths
(squelch, equalization, interface-mode selection) once the SR4 polarity
question above is settled, rather than treating the two cages as the same
bug.

## Both root causes found and fixed in `nosaic-switch`; both apply to us too

Dug into `nosaic-switch`'s own `datapath/td2` instead of guessing further
against the SAI directly, since it shares the exact same OpenBCM/BCM84328
situation and had already independently failed the same two ways. Both
root causes turned out to be real, specific, and fixed on real hardware --
and both are things this SAI will need too, since it drives the same part.

**Port 49 (CR4/DAC).** The chip defaults every 40G cage to SR4 at attach,
and the old bring-up code only corrected a cage that *wasn't* already
reporting some 40G interface -- SR4 passed that check, so a DAC-wired cage
stayed SR4 forever. Confirmed live against this board's own stock NX-OS:
same cage, same cable, reads back CR4 there and links. Fix: an explicit
per-port override (nosaic-switch's `qsfp_cr4_<port>` config property) that
requests CR4 even when the chip is already "satisfied" with SR4, for
cages a board declares as DAC-wired. Second half of the same bug: the
BCM84328's cage-enable register bit 15 is SR4/optical-only -- live NX-OS
capture shows it clear on a linked CR4 cage, set on a linked SR4 one --
and the old code set it unconditionally on every 40G cage. Both fixed in
`nosaic-switch` commit `td2: a DAC-cabled 40G cage needs CR4, and the
enable bit is SR4-only`. Confirmed on real hardware: the boot log now
reads `interface 28 -> CR4`, and the tap interface shows `carrier=1` with
real outgoing traffic where it previously never trained at all.

**Port 53 (SR4/fiber), the LOCAL_FAULT from the section above.** Root
cause found in `phy84328.c` itself: `_phy_84328_sw_rx_los_check()` is
supposed to tell the MAC to stop reporting `LOCAL_FAULT` once CDR locks --
specifically so an ordinary bring-up doesn't get mistaken for a fault --
but that whole sequence is compiled out unless `SW_RX_LOS_FLAP_CHECK` is
defined, and no platform the SDK ships defines it by default (confirmed by
grepping the whole SDK tree). Nothing was ever silently relying on this;
a board that needs it has to ask, and apparently NX-OS's own build does.
Fixed in `nosaic-switch` commit `openbcm: build with SW_RX_LOS_FLAP_CHECK`.
Confirmed on real hardware: after the rebuild, the same cage's tap
interface shows `carrier=1` on boot, where it had never linked once
across many prior rounds.

**Why this matters here, not just there.** Neither fix is `nosaic-switch`-
specific logic -- the CR4 override is a config fact about this board's
cabling, and the fault-suppression define is a straight OpenBCM/BCM84328
SDK build flag. This SAI links against the same OpenBCM headers and will
need the same `ADD_TO_CFLAGS` define when its own build is set up, and the
same "don't trust the chip's SR4 default on a DAC cage" + "bit 15 is
SR4-only" logic wherever it does its own 40G cage bring-up. Worth carrying
both forward directly rather than rediscovering them against this SAI's
own, separately-written port code.

## Both fixes landed in `sai_port.c`/`sai_switch.c`, but port 49 still didn't
## link on the SAI's own last real-hardware test

Ported all three findings into this SAI's own production code (not just the
test harness): `nosaic_phy_cage_fix_interface()` (CR4 override, from the
section above), `nosaic_phy_cage_tune()` (per-cage retimer tuning, read from
`retimer_84328_<port>_<reg>` config properties the same way `nosaic-switch`'s
own `mkretimer.sh` captures them), and -- in `sai_switch.c`'s `do_attach()`
-- `bcm_linkscan_enable_set()` plus `bcm_linkscan_mode_set_pbm(...,
BCM_LINKSCAN_MODE_HW)`, ported from `nosaic-switch`'s own `sdk.c` comment
("EVERY PORT NEEDS A LINKSCAN MODE, AND THIS IS THE CALL THAT MAKES TRANSMIT
WORK"): with no linkscan mode set, `bcm_port_link_status_get()` -- what
`SAI_PORT_ATTR_OPER_STATUS` reads -- takes a software path that reads back
DOWN even with real signal detect on the wire, and transmit itself is gated
on the same linkscan bitmap.

All three fixes were already in the source when the last real-hardware test
(`n3172tq-sai73.nbi`, built 2026-12-08 22:27 -- confirmed by file mtimes,
14 seconds apart) ran. Port 49 still never linked: `PORT49-LINK-RESULT: DOWN`
after the full 60s poll, PMA `pma.status1` reading no receive link the whole
time, and the PCS/XS-layer registers (`pcs.status1`, `pcs.baser.stat1`,
`xs.status1`, etc.) reading `0xffff` throughout -- the same "nothing answers
at that register" pattern as an unaddressed PHY, not a training failure.

That test (`test_port49_clean.c`) brought up port 49 **alone**. `nosd-td2`
brings up all six QSFP cages in one pass -- every cage's interface/speed/
retimer settled first, *then* every cage admin-enabled -- before any cage is
individually exercised. Hypothesis: isolating one port in the SAI test skips
whatever that full six-cage pass does that a single `SAI_PORT_ATTR_SPEED` +
`SAI_PORT_ATTR_ADMIN_STATE` pair on port 49 alone does not. Built
`test_port49_allcages.c`, mirroring that two-pass shape (speed-and-retimer
for all six cages, then admin-enable for all six), polling only port 49's
real `SAI_PORT_ATTR_OPER_STATUS` afterward. Packaged as
`n3172tq-sai74.nbi` via `tools/nbi-build` (never hand-patch the NBI header --
see the netboot section below for why that tool exists at all).

**Result, run on real hardware (once the netboot issue below was fixed):**
all six cages' `SPEED` and `ADMIN_STATE` calls completed cleanly in the
right order (`cage 49/53/57/61/65/69: set_port_attribute(SPEED...)`, then
the same six for `ADMIN_STATE`), and port 49 was then polled alone for 60s
-- `PORT49-LINK-RESULT: DOWN`, exit 1. Same symptom as the isolated-port
test: PMA `pma.status1=0x0000` (no receive link) and every PCS/XS register
still `0xffff` the entire time, cage-enable bit 15 correctly clear (`0x0cc4`,
bit15=0 -- right for CR4). **The all-cages hypothesis is disproven.**
Whatever is missing for port 49 is not "some other cage has to be brought
up first" -- `nosd-td2`'s bring-up shape is now ruled out as the
difference between it and this SAI on this exact link. The remaining gap
is something else this SAI's bring-up path doesn't do that `nosd-td2`'s
does, not yet identified.

## Netbooting the spare box: "Failed to download image" was a wrong loader
## IP, not a TFTP or host-networking problem

Re-running **the same, previously-working** `n3172tq-sai73.nbi` on the spare
box's loader (`boot tftp://<tftp-server>/...`) started failing with
`error: Failed to download image.` after ~65 TFTP RRQ retries (vendor
`in.tftpd` logs show a brand-new RRQ from the chassis every ~4s, never a
single DATA block) -- a much stronger failure than the one successful
historical run's dot-count (65 vs 12), and reproduced identically for the
new `sai74.nbi` too. Chased this down two wrong paths before finding the
real one:

- **Not the TFTP server.** A local `curl tftp://127.0.0.1/...` on the lab
  host pulled the full file cleanly every time.
- **Not this host's own networking/Tailscale.** `tailscaled` had in fact
  died on the lab host (dead since some earlier point, state left behind by
  a prior process) and got restarted + `tailscale up --accept-routes` was
  re-applied -- a real fix worth having, but **it did not change the
  symptom at all**, which was the tell that it was never the actual cause:
  the lab's Tailscale subnet routes (`table 52`) don't carry any `10.10.x.x`
  route in the first place, so they were never on the path to the loader.

**The real cause:** the lab's out-of-band network
(`../../../../lab/design/oob-network.md`) gives every AS4610 (`nms4610`)
front-panel port its own routed `/24` -- `ge`*N* is `10.10.`*N*`.0/24`,
gateway `10.10.`*N*`.1` -- with **no bridged/broadcast domain anywhere**,
and that design doc says plainly: *"DHCP does not cross a routed port... 
Decide before first install."* It was never decided. Whatever IP the
loader's DHCP client picks (observed: `<dhcp-assigned-ip>`, from some other,
unrelated address pool) puts it on the wrong subnet/gateway for the port
it's actually cabled to, so the TFTP server's DATA replies have nowhere
correct to route back to -- hence "request arrives, reply never does,
client retries from scratch," identical for every `.nbi` tried.

**Fix:** give the loader a static IP in the *actual* subnet for the port
it's plugged into, before the `boot` command:

```
loader> set ip <loader-ip> 255.255.255.0
loader> set gw <mgmt-gw>
loader> boot tftp://<tftp-server>/n3172tq-sai74.nbi
```

The spare box's boot/mgmt NIC is AS4610 front panel 18 (per
`lab/access/devices.md`'s cabling note) -- `<mgmt-subnet>` is what the
per-port OOB scheme (`lab/tools/addr.py ge18`) gives for that panel number,
and it's now **confirmed empirically, not inferred**: this exact `set ip`/
`set gw` pair against `<loader-ip>`/`<mgmt-gw>` is what made
`n3172tq-sai74.nbi` download and boot, after plain DHCP had failed
identically on both a brand-new image and a previously-proven-good one.
(Earlier, 2026-12-06, a different cage's netboot hit this same "Failed to
download image" symptom and was worked around the same way, but against a
different, never-conclusively-confirmed subnet guess, `10.10.22.x` -- the
front-panel-to-`ge`-port map on this switch has no general rule, confirmed
dead ends and all, in `lab/reference/as4610-port-map.md`. Front-panel 18 and
its subnet are now the one point on that map that's actually nailed down
for this specific box via a real boot success, not a traffic-counter
correlation.) Traffic-counter correlation (`lab/tools/whichport.sh`) was
tried first and repeatedly came back inconclusive for this port either way
-- every candidate `ge`/`xe` netdev showed the same small counts whether the
spare box was powered on or fully off, i.e. ambient lab noise, not signal.
Trying the candidate static IP directly against a real boot attempt settled
it in one try where counter-watching had not settled it at all.
