# Sonic-NOSaic: where this actually stands

A running checklist against the original phase plan, kept honest against what
has actually been run on real hardware -- not just written and compiled.
Update this file when a phase's status changes; don't let it drift the way
`hardware.md` did.

Legend: ✅ confirmed on real hardware · 🔶 written/compiles, not yet
hardware-validated · ⬜ not started · 🚧 gated on something else below

## Phase 0 — Ground truth on the hardware
✅ Done. Cisco Nexus 3172TQ, `BCM56854_A2` (`14e4:b854`), driver
`BCM56850_A0` (Trident II). Confirmed live via `bcm-shell`/`t2usd`, not
inferred.

## Phase 1 — Fork and scaffold Sonic-NOSaic
✅ Done. Repo forked, OpenBCM vendored under `platform/nosaic-broadcom/`,
stock Broadcom path left untouched as a reference.

## Phase 2 — OpenBCM bring-up on the spare box (SDK only, no SAI)
✅ Done. Extensive direct `bcm-shell`/diagnostic-shell use this project
across many sessions: port bring-up, register reads, retimer/lane-map
captures, all through native `bcm_*` calls with no SAI involved.

## Phase 3 — Minimal custom SAI against OpenBCM
🔶 **Substantially implemented, partially hardware-validated.** This is
where almost all of the recent work has gone.

**Implemented in `libsai-nosaic/src/`:**
- ✅ Switch (`sai_switch.c`) -- attach, `PORT_LIST`/`PORT_NUMBER` (the
  72-vs-54-port subsidiary-lane bug is fixed), linkscan.
- ✅ Port (`sai_port.c`) -- speed/admin-state/oper-status, per-cage retimer
  tuning, CR4/SR4 interface fixup. Confirmed live on **both** of this
  board's cage types: port 49 (DAC/CR4) and port 53/front-panel-50
  (SR-BD/SR4).
- ✅ Bridge/VLAN/FDB (`sai_bridge.c`/`sai_vlan.c`/`sai_fdb.c`) --
  create/get/set/remove round-trips confirmed on real hardware on **both**
  the default port and port 53/front-panel-50 specifically
  (`SAI-PORT53-BRIDGE-TEST-RESULT`/`-VLAN-`/`-FDB-TEST-RESULT: OK`, run89).
- ✅ L3 (`sai_virtual_router.c`/`sai_router_interface.c`/`sai_route.c`/
  `sai_neighbor.c`/`sai_next_hop.c`) -- `SAI-L3-TEST-RESULT: OK` on real
  hardware (run88).
- ✅ Hostif (`sai_hostif.c`) -- `SAI-HOSTIF-TEST-RESULT: OK` (run88);
  traps, KNET netdevs and per-trap CPU queues under SONiC (2026-12-11
  updates below).
- ✅ Next-hop groups / ECMP (`sai_next_hop_group.c`), RTAG7 hashing;
  spread, failover and recovery tested (2026-12-11).
- ✅ Policer (`sai_policer.c`) -- CoPP only, as CPU-queue shapers, with
  the approximations listed in its 2026-12-11 update.
- ✅ IPv6 neighbours, next hops, routes and IP2ME (2026-12-11).
- ✅ STP (`sai_stp.c`) -- `SAI-STP-TEST-RESULT: OK` (run88).
- ✅ Mandatory global entry points syncd needs unconditionally
  (`sai_entry.c`: `api_initialize`/`api_query`/`sai_object_type_query`/
  `sai_switch_id_query`/`sai_log_set`/capability queries/
  `sai_query_api_version`).

**Not implemented at all yet (status refreshed 2026-12-11):**
- ✅ LAG (2026-12-11, `sai_lag.c`; see item 6 under "Next up").
- ✅ ACL, ingress (2026-12-11, `sai_acl.c`; see item 8 under "Next up").
- 🔶 Buffer (2026-12-11, `sai_qos.c`): pools/profiles/PGs as SAI objects;
  only queue profiles reach hardware (see item 8).
- ✅ QoS: queues, scheduler groups, schedulers, WRED, DSCP/DOT1P/TC maps
  (2026-12-11, `sai_qos.c`; see item 8).
- ⬜ Mirror, sFlow, tunnels, and everything else outside the core set

Per the original plan, everything outside this core set should return
`SAI_STATUS_NOT_SUPPORTED` explicitly rather than being silently unimplemented.
**Verified 2026-12-10**, by reading both sides: `sai_api_query`
(`sai_entry.c`) returns `SAI_STATUS_NOT_IMPLEMENTED` with a NULL method
table for every category outside the implemented list (LAG/ACL/policer/
buffer/QoS included), and `VendorSai::apiInitialize`
(`sonic-sairedis/syncd/VendorSai.cpp:108-121`) only logs a
`SWSS_LOG_NOTICE` when `sai_metadata_apis_query` reports failed categories
-- it does not fail `apiInitialize` or refuse to start. Confirmed from the
actual caller, not just our own comment's claim about it.

## Phase 4 — Wire into syncd / sonic-sairedis, first SONiC boot
✅ **Done for L3 on real hardware (status refreshed 2026-12-11).** syncd,
orchagent, SONiC's swss daemons, FRR (zebra/staticd/bgpd via fpmsyncd)
and bgpcfgd all run on the N3172TQ. CONFIG_DB-driven L3 forwards in
hardware (IPv4/IPv6, ECMP, eBGP), with CoPP. Details are in the dated
updates under "Next up" item 3. Since done: async mode (`-z redis_async`,
item 8), L2/VLAN/LAG through SONiC and a reboot-durable image (item 7).
Original Phase 4 notes follow.

 `syncd` -- built unmodified from this repo's own
`src/sonic-sairedis`, linked against `libsai-nosaic.so` -- starts cleanly,
completes `apiInitialize` (confirming `sai_query_api_version`'s 11902
against sairedis's own pinned headers, live, not just at `./configure`
time), runs a cold hard reinit, and sits in its normal main loop. Full
log and reproduction steps in
[`docs/syncd-devbuild.md`](docs/syncd-devbuild.md).
The chip-driving path is proven too, same session: used `saiplayer`
(sonic-sairedis's own ASIC_DB replay tool, speaking the exact protocol
`orchagent` would) to send a real `create_switch` request through redis to
`syncd`, which called into `libsai-nosaic`'s actual `create_switch`. It
returned `SAI_STATUS_FAILURE` -- correctly: our library's own stderr shows
OpenBCM failing to find `config.bcm`/attach to a TD2 chip, because there is
none on this x86 dev machine. Same failure `test/main.c` would hit here.
The pipeline itself (`saiplayer` -> `ASIC_DB` -> `syncd` ->
`libsai-nosaic`) is confirmed wired correctly end to end.

**Confirmed on the Nexus 3172TQ itself, 2026-12-10.** The full dependency
chain (`libswsscommon.so`, `redis-server`, lua scripts, `syncd`) is now
packaged into the netboot payload and runs on real hardware. The real
`create_switch()` call, driven through the real `syncd` pipeline the same
way `orchagent` would drive it, returns `SAI_STATUS_SUCCESS` end-to-end on
real hardware -- full writeup, root cause (a 60s client-side sairedis
timeout shorter than this chip's ~100s+ real attach time, not a SAI bug),
and fix in item 2 below. This phase's go/no-go is met.

## Phase 5 — Platform port for the real device
🔶 **Ports, SDK config and environmentals done and verified on hardware
(2026-12-11), plus ASIC temperature and copper port LEDs in libsai-nosaic.
QSFP control, chassis LEDs and watchdog are not: neither NOSaic nor cisco-re
has their register/bit maps (see the cross-check below).**
`device/cisco/x86_64-cisco_n3172tq-r0/` (its README has the details):

- **Device directory.** HWSKU `Nexus-3172TQ`:
  - `port_config.ini`, `hwsku.json`, `platform.json`;
  - `sai.profile` → `td2-n3172tq-48x10G+6x40G.config.bcm`;
  - `installer.conf` (ttyS0 9600), `pmon_daemon_control.json`;
  - a `sonic_platform` package.
  - `device/cisco/.gitignore` ignores everything (upstream generates staging
    links there); it now has an exception for this directory.
- **Ports from the device directory.**
  - `sonic-cfggen -k Nexus-3172TQ -p port_config.ini` reproduces the 54
    hand-written PORT entries exactly (lanes, speed, alias, index).
  - `gen-port-cfg.sh` now generates cfg_db.txt's PORT block that way.
  - Breakout lists only `1x10G`/`1x40G`, the modes that run on hardware.
- **config.bcm via sai.profile.**
  - libsai-nosaic now reads `SAI_INIT_CONFIG_FILE` through syncd's
    `profile_get_value` (`sal_config_file_set`), falling back to
    `./config.bcm`.
  - Verified: with `/opt/config.bcm` moved aside, syncd `-p
    /usr/share/sonic/hwsku/sai.profile` logged that path, and the full stack
    reached APPLY VIEW. Daemons, FRR and bgpcfgd started; no crash in 120 s.
  - The file is byte-identical to the one used before (md5 `685b7a38…`).
    `/opt/config.bcm` was put back afterwards.
- **Environmentals: `sonic_platform` + pmon daemons, on hardware.**
  - `platform-init.sh` creates the i2c devices NOSaic's board.yml
    describes. thermalctld, psud and syseepromd run against
    `sonic_platform` and fill STATE_DB:
    - 4 fans (FanTray1-4), present, 6% duty: the firmware default since
      boot; nothing changes it.
    - Temperatures 18.5-23.8 °C, with the vendor thresholds.
    - PSU2: 12.0 V, 17.2 A, 206 W. PSU1 present, 0 V input, not power-good:
      correct, because both supplies are fitted but only one has AC plugged
      in (checked at the rack, 2026-12-11). An earlier version of this entry called PSU1
      "the known-dead supply". That came from NOSaic's note about its own
      unit, wrongly applied to this spare.
    - EEPROM_INFO: 13 TLVs, checksum valid. Serial and base MAC match the
      unit's label (not recorded here); the base MAC is 8 below the one
      SONiC's DEVICE_METADATA uses.
  - Restarting the daemons leaves exactly one copy of each (pidfiles).
  - Found on the way:
    - The netboot kernel has `pca954x` and `at24` built in, but `adt7462`
      and `pmbus` only as modules, and the image has no `/lib/modules`. The
      bundle carries them from NOSaic's kernel tree (vermagic-checked; no
      MODVERSIONS).
    - Loading adt7462 made its detect() find the chip on the PARENT bus
      (`0-0058`) through whatever mux channel was left connected. That
      blocked the real device on channel 0, and its reads would follow the
      mux. Fixed with the mux's `idle_state` = -2 (disconnect), set before
      loading the module.
    - The adapter is named "SMBus I801 adapter at efa0", so it's matched by
      prefix.
    - The generic pmbus driver reports the PSU's output V and I 10× high
      (120 V × 174 A vs 208 W measured), so psu.py divides by 10. Not
      root-caused.
    - The IDPROM offsets NOSaic measured on one unit (unit A) match
      this second unit exactly. That's the corroboration NOSaic's todo.md
      asked for.
    - syseepromd needs the full TlvInfo decoder API. `Eeprom` now
      subclasses `TlvInfoDecoder` and builds a TlvInfo image, with a real
      CRC, from the decoded IDPROM.
- **Not done:**
  - Transceivers: QSFP presence, reset, LPMode and EEPROM are unknown on
    this board (see NOSaic todo.md). No Sfp objects; xcvrd skipped.
  - Chassis/system LEDs, QSFP port LEDs; watchdog; reboot cause; fan
    direction.
  - No thermal policy or fan control. The fans stay at firmware duty.
  - `sonic-utilities` (`show platform ...`) isn't on the switch; checked
    through STATE_DB directly.
  - No platform kernel-module package. platform-init.sh does what a
    `sonic-platform-modules-*` package's init would.
  - Not reboot-durable yet: everything is TFTP'd after boot, as before.
- **Cross-checked against cisco-re** (`~/projects/cisco-re`, branch
  `n3172tq-recon`, `devices/n3k-3172tq/notes/platform_access.md`; the default
  checkout doesn't have the notes):
  - PSU bays: channel 2 = bay 2, channel 3 = bay 1. NX-OS's own inventory had
    bay 1 "fail/not-powered-up" and bay 2 at 504 W, so the plugged-in supply
    is bay 2, matching psu.py's labels.
  - ADT7462: temp1 = local die, temp2-4 = D1 Front-Left, D2 Front-Right,
    D3 Back. Matches thermal.py.
  - The QSFP control map is still open there too.
    - The PCA9539s are found and read: 0x75 on channel 1; 0x74 and 0x76 on
      channel 5.
    - NX-OS answers "not present" without any i2c access, so presence is a
      GPIO line, probably on those expanders.
    - The vendor's i2c goes through CCTRL ioctls on `/dev/pfmcmn` and can't
      be traced with strace.
    - The bit map isn't known. The notes say not to probe the expanders by
      writing; correlate with NX-OS instead.
  - Chassis LEDs: board control is EPLD/FPGA registers behind the PLX
    PCI9030. NX-OS's register-finding path reads 0 BARs on this board, so
    the offsets aren't known.
  - Port LEDs: the ASIC/SDK drives them. On this board the copper ones are
    BCM84848 PHY register 1.0xa83b (NOSaic datapath/td2/phy.c: lit only on
    link AND a real speed, since copper reports link with no cable).
- **ASIC temperature, done (libsai-nosaic, 2026-12-11).**
  - `SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS`, `TEMP_LIST`, `MAX_TEMP`
    and `AVERAGE_TEMP` come from `bcm_switch_temperature_monitor_get`
    (0.1 C → C).
  - TD2 has 9 monitors (TOP_PVTMON_RESULT_0..8). NOSaic's `mon[8]` drops
    the ninth; libsai asks for up to 16.
  - cfg_db.txt enables orchagent's poller (`ASIC_SENSORS`, 30 s).
  - Verified: STATE_DB `ASIC_TEMPERATURE_INFO` has temperature_0..8 at
    32-35 C, maximum 36, average 34.
- **Copper port LEDs, done (libsai-nosaic, 2026-12-11).**
  - Ported from NOSaic phy.c: the mode registers 1.0xa82c/a82f/a835 are set
    to 0x0020 at port bring-up, then 1.0xa83b is written 0x4924 (dark) or
    0x4922 (lit) through `soc_phyctrl_reg_write`.
  - The linkscan callback updates it, writing only on a change. Lit means
    link up and, for copper, a speed above 0.
  - Verified:
    - All 48 read back 0x4924 after setup.
    - Ports 7/17/27/37 lit (read-back 0x4922) when they linked.
    - Ethernet16 admin-down → port 17 dark, then admin-up → lit.
    - Not checked by eye at the rack.
  - libsai doesn't show NOSaic's phantom "Link Up with Speed 0M" on uncabled
    copper: only the 6 cabled ports are oper-up with all 54 admin-up.
- **Correction to the bgpcfgd entry ("syslog didn't work here"):** partly my
  own doing.
  - bgp-start.sh used to start a second busybox syslogd. Each one replaced
    `/dev/log`, and killing them left the image's syslogd without its
    socket. That caused the "Logging error / Bad file descriptor"
    tracebacks.
  - Restarting the image's syslogd fixed those, but a Python
    `syslog.syslog()` still doesn't reach `/var/log/messages` (cause not
    found). So the stderr redirect stays, now as `py-daemon` for all the
    Python daemons.

## Phase 5b — Second TD2 board: Arista 7050TX-64
✅ **Built 2026-12-12; runs on the switch, netbooted, 2026-12-12/13.**
Copper, all four QSFP cages, L2/L3, IPv6, BGP, LAG with failover,
environmentals and the panel LEDs all tested on hardware. The results are at
the end of this section. Same silicon family as
the 3172TQ (BCM56855_A2 on the `BCM56850_A0` driver) and the same BCM84848
copper PHYs, so libsai's object layer and the whole SONiC userland carry
over unchanged. Everything board-specific is ported from NOSaic, which runs
this board (`nosaic-switch/platform/arista-7050tx-64`). What was built:

- **libsai, the copper PHY bus** (`libsai-nosaic/src/phybus.c`, from NOSaic's
  `datapath/td2/phybus.c` and `phy.c`). The 48 BCM84848s are on the Arista
  SCD's MDIO accelerators, not the chip's. With `scd_pci` in config.bcm,
  libsai maps the SCD (`/dev/mem`, needs `iomem=relaxed`), installs
  `phy_i2c_bus_func_hook_set` before `bcm_attach`, scans for the PHYs'
  `0x600d`, binds their driver with `bcm_port_probe` after `bcm_init`, and
  polls (4 PHY reads a second, NOSaic's budget) to set each linked port's
  MAC interface to its negotiated speed (SGMII ≤ 2.5G, XFI above). A no-op
  without `scd_pci`, so the 3172TQ is untouched.
- **libsai, port types from config.bcm**, not port numbers: a cage is a
  front-panel port whose `portmap_<p>` speed is 40; the BCM84328 handling
  needs `phy_84328_<p>`; copper is `phy_84848_<p>` or `phy_bus_i2c_<p>`.
  Same answers as before on the 3172TQ.
- **The transfer protocol** (`libsai-nosaic/scdmdio/`) is NOSaic's,
  byte-for-byte, and GPL-2.0 (ported from Arista's driver). NOTICE and its
  README record that a built libsai.so now carries it.
- **Device directory** `device/arista/x86_64-arista_7050tx_64-r0`. The
  config.bcm, `port_config.ini` and `platform.json` are generated per switch
  by `mk-config.sh` from NOSaic's board config and are gitignored, as NOSaic
  treats this board's wiring (`ci/check.sh` enforces it). `sonic_platform`
  reports temperatures and fan duty from NOSaic's cooling loop's log and PSU
  presence from one SCD register, never touching the SMBus beside the loop.
- **Boot**: `tools/sonic-boot/build-swi.sh` packs the same kernel and initrd
  as the NBI into an Aboot SWI with `sonic_board=a7050tx64`; `init` mounts
  Aboot's flash and runs `a7050tx64-early.sh` (NOSaic's CLI: release the
  chip and repeater, program the repeater, enable cage TX, start the
  cooling loop) before the BDE loads. `sonic-setup.sh`, `bgp-start.sh`,
  `pmon-start.sh`, `gen-port-cfg.sh`, `build-device.sh` take the board, with
  the 3172TQ as the default; its generated `cfg_db.txt` and device tarball
  came out identical. `tools/lab/prep-a7050tx64.sh` assembles flash:/sonic/
  locally (254 MB).

Checked off the switch: libsai builds with no new warnings and the smoke
test passes; `mk-config.sh` gives 52 ports; the SWI unpacks with every
member stored; `check.sh` passes.

**On the switch, 2026-12-12/13.**

Boot:
- Netbooted from Aboot (`boot http://…/sonic-netboot.swi`; the payloads go
  to RAM and are checked with md5sum; the flash is never mounted read-write).
- `boot-config` is untouched, so a reboot returns to NOSaic.
- Aboot is caught through the console with a `holdInAboot` file on flash,
  removed straight away.
- create_switch takes about 7 minutes, most of it the PHY firmware.

Far end: the spare 3172TQ under SONiC; for Et51, the NOSaic 3172TQ.

- **Copper.** Every cabled port links at its negotiated speed (10G, or 1G
  where the far end is 1G); uncabled ports stay down. Three libsai fixes,
  all from tests here:
  - The BCM84848s report "Link Up, 0M" on every idle port. Only a link
    with a real speed counts. Un-matching comes from the poll's own sweep,
    not the linkscan callback, which used to flap ports every ~15 s
    (4eaf7dda1).
  - A disabled copper port is down. The SDK kept reporting the PHY's link
    after `enable_set(0)`, so a shut LAG member stayed up in orchagent
    (f001eea77).
  - The poll's round robin skipped ports. Every idle port spends a read on
    its false link, so the walk never reached 12 of 48 ports: Et7 never
    linked, and Et17/Et27 failed on some boots although their PHYs were
    linked at 10G (141cbded9). `echo <ports> > /tmp/nosaic-phydump` logs a
    PHY's clause-45 status, read-only.
- **QSFP cages.** All four up at 40G:
  - Et49/50/52 run BiDi optics (SR4, no autoneg, the default).
  - Et51 runs a DAC to the NOSaic 3172TQ's Eth1/51, set up via site.bcm:
    `qsfp_cr4_57=1` and `phy_an_c73_57..60.0=1`. NOSaic's port map, copied
    from EOS, turns clause-73 autoneg off on every cage lane. Without it the
    DAC fell back to clause 37 at 1000 Mb and never heard the far end.
  - mk-config now replaces board keys with site keys, because the SDK
    ignores a duplicate config key (d3318a14b).
  - The NOSaic end needed `qsfp_cr4_57 = 1` in its portmode.conf.
  - Pings: 200/200 one way and 50/50 the other.
- **LEDs.** The copper LEDs follow a real link (on the PHYs). The cage lamps
  are SCD registers at 0xa000; libsai now drives them (a9bbec032).
  Confirmed on the panel 2026-12-13.
- **L3.**
  - IPv4 transit through the 7050: 400/400 and jumbo frames to 9000 B.
  - IPv6 neighbour discovery and transit: 200/200 plus 8000 B frames.
  - Routed in hardware: the 7050 kernel's ForwDatagrams stayed flat.
- **L2.** Untagged VLAN across two copper ports with an SVI: 200/200
  bridged, MACs learned in hardware, the SVI reachable from both sides.
- **BGP.** iBGP to the spare. One route each way was installed in both
  ASICs; loopback to loopback answered 25/25.
- **LAG.** LACP PortChannel on Et17 + Et27 carried traffic on both
  members. Shutting Et27 under load lost 3 to 29 of 600 pings per address,
  and it rejoined within 5 s.
- **Environmentals.** pmon reports:
  - temperatures: four board sensors, and the ASIC's nine;
  - both fan trays: presence, status and speed (cooling is NOSaic's loop);
  - PSU presence and status only.
- **ACL and QoS (2026-12-13).** The 3172TQ's tests, rerun with the 7050 as
  the switch under test and the spare 3172TQ as the traffic source. Traffic
  entered on Et17 (Ethernet16) and was routed out Et37 (Ethernet36) to a
  netns on the spare. All CONFIG_DB-driven, runtime only, removed
  afterwards.
  - Found first: the 7050's config.bcm had no `bcm_num_cos=8` (only the
    3172TQ's had it), so the SDK ran 4 classes. mk-config now emits it, and
    libsai logged "8 classes per port".
  - ACL, an ingress L3 table:
    - DROP ICMP from the spare on Ethernet16: 5/5 → 0/5, both to the switch
      and routed through it. The rule's counter read exactly 10.
    - Port scoping with a /24 rule: Ethernet16 only, Ethernet36 only and
      both each dropped exactly the traffic entering the bound port.
      Rebinding live worked.
    - Priority: FORWARD for the spare at 200 over the /24 DROP at 100 let
      the spare through while the netns stayed dropped.
    - L4_DST_PORT_RANGE 33434-33534 dropped UDP traceroute probes. Moved to
      40000-40100 (ASIC_DB `40000,40100`), the same probes passed.
    - L3V6: DROP ICMPv6 from the spare: 5/5 → 0/5, counter 5, and 5/5 again
      once removed.
    - Teardown left no ACL objects and both ports unbound.
  - QoS, on Ethernet36's egress queues:
    - DSCP 46 → TC 5 → queue 6: all 30 DSCP-46 probes counted in queue 6.
      Queues 4-7 work only with `bcm_num_cos=8`.
    - Queue 0 shaped to 256 kbit/s: RTT 0.18 ms avg → up to 24 s, with no
      drops (the default queue limit is a static 12.5 MB).
    - Plus a 20 KB static buffer profile: the SDK read back shared 19968
      (was 12500592), RTT capped at 1.08 s, and 1157 drops were counted.
    - WRED instead (green 10-40 KB, p100): read back 10192-40144 bytes,
      1150 drops counted. Peak RTT was 3.9 s, against 1.04 s on the 3172TQ;
      not looked into.
    - Port shaper at 256 kbit/s with the queue unshaped: RTT up to 21 s.
    - Teardown restored the read-back defaults (DRR weight 1, no shaper,
      WRED off, maps default). 0 orchagent ERR lines since boot.
  - The 7050's console sometimes lost a long typed command line without an
    error (cause not found). The test steps then ran as short scripts the
    switch fetched over HTTP.

Not done or not tested here:
- ACL REDIRECT, LAG binding and the other gaps listed under item 8 (as on
  the 3172TQ).
- QSFP module EEPROM and xcvrd; NOSaic's board file gives the EEPROM buses
  (SMBus accelerator 1, buses 0–3, 0x50).
- PSU voltage, current and power.
- Fan airflow direction.
- syncd also reads the 3172TQ's `/opt/config.bcm` from the shared payload
  before the 7050's own file. It is harmless (loading the 7050's file
  replaces that set entirely: the 3172TQ's `qsfp_cr4_49` did not survive),
  but the 7050 payload shouldn't ship it.

## Phase 6 — TD2+ track (Arista 7050SX2)
🚧 Gated on Phase 2-5 landing solidly for TD2 first, per the original plan.
Hardware is in hand (confirmed earlier), not touched since.

## Phase 7 — Before any production cutover
⬜ Not started, correctly -- gated on everything above.

---

## Next up, in order

1. ~~Blocked, found 2026-12-10: the loader's TFTP client corrupts anything
   past ~32 MiB.~~ **Resolved 2026-12-10, same day.** Chip-scoping
   OpenBCM's build was tried properly and ruled out (stripped `libsai.so`
   only went from 98,669,400 to 98,665,272 bytes with
   `-ffunction-sections`/`--gc-sections` -- OpenBCM's per-chip-family
   dispatch tables keep everything always-live, confirmed via
   `src/bcm/dispatch.c`). Tried booting the big combined image straight
   off `bootflash:` instead of TFTP -- hit the **identical** corruption,
   byte-for-byte (md5sum matched from inside the booted Linux), proving
   the bug is in the loader's own NBI segment-copy routine, not its TFTP
   client specifically, and that no single NBI over ~32 MiB can ever boot
   here regardless of source. Actual fix: keep the **booted** NBI tiny
   (kernel + busybox + `sai_test` + kernel modules, no `libsai.so`/
   `syncd`/`saiplayer`/`redis`), and have its `init` pull the big payload
   in after boot straight off bootflash's own ext4 partition via the
   kernel's own block driver -- never through the loader's NBI mechanism
   at all. Getting the payload tarball onto bootflash in the first place
   uses NX-OS's own `copy tftp: bootflash:` (a separate implementation,
   unaffected). Full recipe in `docs/nbi-build.md`'s "Solved, 2026-12-10:
   stage the big payload on bootflash, boot a tiny NBI."

   This split boot also exposed a second, unrelated bug, now fixed:
   `bcm_attach` was hitting a flood of genuine SBUS parity errors because
   this build's unconditional `-DPLISIM` made the SDK think it was
   running in simulation and skip clearing chip memory before enabling
   SER. Fixed in `libsai-nosaic/src/sai_switch.c`'s `do_attach()` via
   `sal_boot_flags_set(0)`. **Confirmed on real hardware 2026-12-10: full
   `sai_test` suite passes end to end** -- switch/port/port49/port53
   bring-up, default and port53 bridge/VLAN/FDB, L3, hostif, STP, exit 0,
   zero parity/SER errors.
2. **Resolved, 2026-12-10: root cause of `create_switch.rec`'s
   `SAI_STATUS_FAILURE` via `saiplayer` found and confirmed fixed.** (The
   lane-map-validation theory logged earlier the same day was a dead
   end -- see below.)

   First got `swss`/`syncd` logging actually visible in this environment:
   `swss::Logger` defaults to syslog output, which silently no-ops here
   (no syslog daemon in this minimal busybox image). Fixed by pre-setting
   `HSET 'LOGGER|syncd' LOGLEVEL NOTICE LOGOUTPUT STDOUT` in CONFIG_DB
   (redis db 4) *before* starting `syncd`, matching
   `swss::Logger::linkToDbNative("syncd")`'s lookup -- and running `syncd`
   with its stdout attached directly to the console tty (no `>
   file`/`| tee`, both of which switch libc to full buffering since
   `isatty()` is false for either, making live output look "frozen" for
   minutes at a time even though the process is actually running).

   With real logging visible, the actual mechanism became clear by
   reading `saiplayer/SaiPlayer.cpp`'s `performNotifySyncd()`: the `a|
   APPLY_VIEW` line in the `.rec` triggers a client-side `set(SWITCH,
   NULL, SAI_REDIS_SWITCH_ATTR_NOTIFY_SYNCD=APPLY_VIEW)` call that blocks
   on a synchronous redis-channel round trip, capped by
   `lib/sairedis.h`'s `SAI_REDIS_DEFAULT_SYNC_OPERATION_RESPONSE_TIMEOUT`
   -- **60 seconds, hardcoded**. This chip's real `do_attach()` (serial
   48-port MDIO probe in `bcm_attach`/`bcm_init`) consistently takes
   90-150+ seconds on this hardware. So saiplayer's wait times out and
   reports `SAI_STATUS_FAILURE` *while `syncd`'s real `create_switch()`
   call is still running in the background* -- which is exactly what the
   "instant second failure" observation already proved: the real call
   does succeed, it just doesn't finish inside saiplayer's 60s window.

   `SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT` is the
   documented client-side override for this -- but it turns out `.rec`
   text files can't reference it at all: confirmed live that
   `sai_deserialize_attr_id()` is purely name-based against generated SAI
   metadata, and this redis-extension attribute has no metadata entry
   (`invalid attr id: SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT`).
   So this specific fix is a dead end for `saiplayer`'s plain `.rec`
   replay mechanism, not a bug in our library.

   Worth noting for Phase 4/5: this is a **real, production-relevant**
   gotcha, not just a test-tooling quirk. `orchagent` (`saihelper.cpp`)
   already raises this same timeout to 8 (or 16) minutes before creating
   the switch -- but only when `getenv("platform")` matches one of a
   handful of known slow-attach vendors (Mellanox/Innovium/Marvell-PRST).
   Our platform isn't in that gate, so real `orchagent` would hit this
   exact 60s ceiling too, unless that gate is extended or the
   `platform` env var is set to satisfy it, when Phase 4 starts.

   **Confirmed fixed, real hardware**: wrote a small standalone harness,
   `tools/saiplayer-tests/test_create_switch_redis.cpp`, linked directly
   against the same static libs `saiplayer` itself links
   (`lib/libSaiRedis.a`, `syncd/libSyncd.a`, `meta/.libs/libsaimeta*.a`
   from `src/sonic-sairedis`), that calls the real C++ `SaiInterface` API
   directly: raises `SAI_REDIS_SWITCH_ATTR_SYNC_OPERATION_RESPONSE_TIMEOUT`
   to 300000ms *before* the `INIT_VIEW`/create/`APPLY_VIEW` sequence
   (mirroring `saihelper.cpp`'s own fix), then replays the same sequence
   `create_switch.rec` does. Transferred to the Nexus over the network
   directly via `busybox tftp` (bringing `eth0` up with a static IP +
   default route, much faster than restaging the whole netboot payload
   through NX-OS for a single new binary) and run against a freshly
   restarted `syncd`. Result, full console capture: `create_switch: 0
   switch_id=0x21000000000000` -- **`SAI_STATUS_SUCCESS`**, after
   `do_attach complete` prints (the full ~100s+ MDIO probe), with no
   timeout. This is the actual go/no-go confirmation Phase 4 needed: the
   real `create_switch()` call, driven through the real `syncd` pipeline
   exactly as `orchagent` would drive it, succeeds end-to-end on real
   hardware.

   One rough edge remains in this *harness* (not in `syncd`/the SAI call
   itself): the follow-up `APPLY_VIEW` notify returned `-1` rather than
   `0`. Likely cause, not yet root-caused: the harness's hand-rolled
   `INIT_VIEW`/`APPLY_VIEW` sequencing doesn't fully match
   `saiplayer`'s own state handling (`Syncd::isInitViewMode()` gates on
   both a client-driven flag and `syncd`'s own
   `m_commandLineOptions->m_enableTempView`), and a second run against
   the same long-lived `syncd` left `INIT_VIEW` itself failing too --
   consistent with view-mode state that doesn't reset cleanly across
   repeated runs in this simplified reimplementation. Since the
   create-switch call itself is what mattered for this phase's go/no-go
   and it's now confirmed clean, this sequencing wrinkle is logged as a
   known gap in the test harness, not pursued further for now.
3. ✅ (L3; see the Phase 4 status) Once `syncd` drives real hardware: bring up `orchagent`/`swss` on the
   Nexus, validate `show interfaces`/a VLAN/a static route end-to-end in a
   lab topology -- the plan's definition of "SONiC running, even in a
   limited sense."

   **Progress, 2026-12-10**: `orchagent` now builds and links from this
   repo's `src/sonic-swss` against our vendored `sonic-sairedis`/
   `sonic-swss-common`. Needed: a new `NOSAIC_NO_DASH` build guard
   (Microsoft's DASH/SmartSwitch orchestration pulls in a
   `sonic-dash-api` protobuf submodule we don't vendor and don't need for
   TD2 L2/L3 validation -- confirmed its only runtime consumer,
   `DpuOrchDaemon`, is only instantiated when CONFIG_DB's switch_type is
   "dpu"), `libyaml-cpp-dev`/`libjemalloc-dev`, and 68 `CFG_*_TABLE_NAME`
   macros that `common/cfg_schema.h` only ever contains when built from
   real YANG models (`gen_cfg_schema.py`) we don't vendor -- added
   directly to `sonic-swss-common/common/schema.h` instead, since
   `cfg_schema.h` itself is a `BUILT_SOURCES`/`FORCE` autotools target
   regenerated (and wiped) on every build.

   Local dev-machine sanity test (`orchagent` + `syncd`, both on this x86
   box, no real chip, talking over a real local redis instance -- not
   hardware) turned up something that needs resolving on hardware, not
   here: `orchagent`'s `initSaiRedis()` → `set_switch_attribute(NOTIFY_SYNCD
   = INIT_VIEW)` sometimes gets back `SAI_STATUS_FAILURE` within
   microseconds, and sometimes hangs for the full client timeout, with no
   reliable pattern found across many repeated runs. Ruled out, with
   direct evidence for each: (a) *not* `ClientServerSai`'s client/server
   role split -- `SAI_REDIS_KEY_ENABLE_CLIENT` unset is upstream's
   documented default and correctly resolves to a `Sai`/
   `RedisRemoteSaiInterface` instance that talks to the real external
   `syncd`, confirmed by reading `lib/ClientServerSai.cpp`/`ServerSai.cpp`
   and cross-checking against the live upstream source; (b) *not*
   `-z redis_async` vs `redis_sync` mode selection, reproduced the failure
   in both; (c) *not* a stray second process -- `ps -ef` during the
   failure showed exactly one `syncd` and one `redis-server`; (d) *not* a
   wrong redis channel/db -- `redis-cli monitor` during a failing run
   showed the real `ASIC_STATE_CHANNEL@1`/`GETRESPONSE_CHANNEL@1` pub/sub
   round trip actually happening, correctly addressed; (e) *not*
   `syncd`'s main `Select` loop processing it -- a live `gdb` breakpoint
   on `Syncd::run()`'s `processEvent()` call site never fired during a
   run that nonetheless got an instant `SAI_STATUS_FAILURE` back. (f)
   genuinely tied to `syncd`'s presence, not a pure client-side bug --
   confirmed by killing `syncd` outright and re-running the identical
   client call: without `syncd` alive at all, `notifySyncd(INIT_VIEW)`
   correctly *hangs* for the full timeout instead of failing instantly,
   proving something `syncd`-side really is answering, from a code path
   this session didn't manage to pin down before concluding further
   local chasing had hit diminishing returns.

   Separately and repeatably confirmed: `syncd`'s own startup (vendor SAI
   `apiInitialize` → OpenBCM attach-path probing, no real chip present on
   this dev box) has real run-to-run timing variance here -- sometimes
   reaching its main loop in a couple of seconds, sometimes still stuck
   probing 35+ seconds in. That variance is itself a plausible
   contributor to the `INIT_VIEW` flakiness above (a request landing
   while `syncd` is mid-attach-retry rather than in its steady-state
   loop), and is specific to a no-hardware dev box -- real hardware's
   attach timing is already well-characterized (90-150s, consistently)
   from item 2 above.

   **Update 2026-12-10, on hardware -- both mysteries above explained:**
   - *The "unlocated code path" in (f)* is `Syncd::processEventInShutdownWaitMode`.
     After any `create_switch` that throws during `SaiSwitch` construction,
     syncd enters shutdown-wait mode and answers every later request with an
     immediate `SAI_STATUS_FAILURE`, outside the `processEvent()` call site
     the breakpoint was on. On the dev box (no chip), every orchagent run
     after the first one hit a syncd already in that mode.
   - *The "startup timing variance" is not real.* `swss::Logger::linkToDb`
     defaults each `LOGGER|SAI_API_*` key's LOGOUTPUT to SYSLOG, which flips
     the whole process's logger to syslog right after the first
     `saiLoglevelNotify` line. With no syslogd, output just stops, so syncd
     *looks* hung while it's actually sitting idle in its main loop. Fix:
     set LOGOUTPUT STDOUT on every `LOGGER|*` key in CONFIG_DB first, and
     keep stdout on a tty (Logger uses unflushed `vprintf`).

   **Hardware result (spare N3172TQ, rebuilt syncd/sairedis/swss-common/
   orchagent, `-z redis_sync` on both sides, orchagent `-t 400`):**
   orchagent → INIT_VIEW → `create_switch` → real chip attach (~119 s, all
   48 BCM848xx PHYs init, `do_attach complete`) → syncd discovery (54
   ports, 1 VR, 1 bridge, 54 bridge ports) → `SaiSwitch` constructor.
   Killing syncd and re-attaching works without a reboot. Async mode
   doesn't work here: orchagent's first post-create GET runs under the
   default 60 s timeout while the attach is still in progress.
   libsai-nosaic gaps found so far, in the order syncd/orchagent hit them:
   `SAI_PORT_ATTR_HW_LANE_LIST` (added -- read from config.bcm `portmap_N`
   via `soc_property_port_get_str`, *not* `SOC_INFO()`, whose layout
   doesn't match libsai's build defines and returned garbage), then
   `SAI_SWITCH_ATTR_SRC_MAC_ADDRESS` get (next). Expect more switch-level
   get/set coverage to be needed before orchagent reaches port init.

   **Update 2026-12-10, later — orchagent passes APPLY_VIEW on hardware.**
   One batch of libsai-nosaic changes, driven by an audit of every SAI call
   orchagent makes before APPLY_VIEW:
   - switch get: SRC_MAC (also captured at create and settable),
     CPU_PORT (port handle 0), DEFAULT_VLAN_ID, DEFAULT_STP_INST_ID,
     DEFAULT_TRAP_GROUP, ACL_ENTRY_MIN/MAX_PRIORITY (1/16383)
   - switch create/set: notify pointers are stored (PORT_STATE_CHANGE,
     FDB_EVENT, SHUTDOWN_REQUEST) or accepted
   - software-only LOOPBACK router interfaces
   - VLAN MEMBER_LIST get (real `bcm_vlan_port_get` membership) and a
     working `get_vlan_member_attribute`
   - port: zero queues, priority groups and scheduler groups, with empty
     lists (QoS objects aren't modelled yet)
   - "soft" routes: DROP routes and routes to the CPU port (including IPv6
     ::/0 and link-local) are only tracked, not programmed
   - hostif: a WILDCARD/NETDEV_PHYSICAL_PORT table entry is kept as
     bookkeeping; TTL_ERROR traps map to `bcmRxReasonTtl1`
   - Makefile: every object now depends on `sai_nosaic_internal.h`. A
     stale `sai_entry.o` with the old `g_nosaic_switch` size had silently
     overwritten `g_sal_initialized` and broken attach.

   Result (`-z redis_sync`, `-t 400`):
   - orchagent gets through create_switch, the SRC_MAC/VR GETs, the loopback
     RIF, PortsOrch (all 54 ports with the correct config.bcm lanes, default
     bridge ports removed), AclOrch, RouteOrch and PBH.
   - APPLY_VIEW is accepted and orchagent then sits in its main loop with
     no abort over a 7-minute watch.
   - Environment fixes the busybox image needed: `mkdir /zmq_swss` (P4Orch
     ZMQ endpoint). Non-fatal: the `/usr/share/swss/*.lua` counter scripts
     are missing.
   - Unexplained, did not reproduce: one run aborted in PortsOrch init with
     "get response returned 0 values". It went away once the switch's
     `libsairedis.so` was replaced with a fresh build (which also logs the
     failing GET's key if this happens again). The old copy may simply
     have been stale.
   - Async mode remains unusable: syncd dies on `set_counter_group`, which
     the image's Lua script doesn't know. (Fixed 2026-12-12, see item 8.)

   **Update 2026-12-11 — ports come up under SONiC on hardware.**
   With no portsyncd on the image, 54 APPL_DB `PORT_TABLE` entries were
   injected using the producer-state protocol: `SADD PORT_TABLE_KEY_SET`,
   `HSET _PORT_TABLE:<name>`, `PUBLISH PORT_TABLE_CHANNEL@0`. Lanes are
   the config.bcm ones libsai reports. After that come `PortConfigDone`
   and then `PortInitDone`.
   - orchagent creates all 54 ports and their hostifs (bookkeeping only,
     no KNET netdevs yet), then sets speed, MTU and admin-up.
   - The bug this exposed: orchagent only SETs speed/admin when they differ
     from what it reads back. bcm_init() leaves every port enabled at its
     config.bcm speed, so the four copper ports and all six QSFP cages never
     got a SET, and their bring-up (copper autoneg, cage CR4/retimer
     enable), which lived only in the SPEED setter, never ran.
   - Fixes:
     - ports are disabled at attach (the SAI default is admin-down)
     - bring-up moved into a helper that runs after a speed change, or
       before admin-up if it hasn't run since the last one
   - Added:
     - port MTU set/get (`bcm_port_frame_max_*`), OPER_SPEED,
       AUTO_NEG_MODE, SUPPORTED_SPEED (copper 1G/10G, cage 40G)
     - switch MAX_STP_INSTANCE
     - linkscan → `PORT_STATE_CHANGE` (`bcm_linkscan_register`; the
       callback re-reads link status through the API rather than trusting
       `bcm_port_info_t`'s layout)
   - The port-49 PHY dump on every OPER_STATUS read is now opt-in
     (`NOSAIC_PHY_DUMP_PORT`).
   - Result, two runs:
     - zero failed SAI calls
     - real linkscan notifications bring Ethernet6/16/26/36 (copper, BCM
       ports 7/17/27/37) up at 10G and Ethernet48/52 (cages 49/53) up at
       40G
     - STATE_DB shows speed, supported_speeds and host_tx_ready
     - The other 48 ports stay down, as expected: they're unplugged in
       the lab.

   **Update 2026-12-11 — KNET host netdevs working on hardware.**
   - Kernel: OpenBCM's bcm-knet now builds for the target kernel (6.12.105)
     as `nosaic_knet.ko`, in the same kbuild pass as the BDE modules
     (`kernel-modules/bde/`).
     - It needed two source fixes, committed in the OpenBCM submodule:
       `sfp_port` was used but never declared, and the DPP untagged-bit
       test had an operator-precedence bug.
     - It must be loaded with **`use_rx_skb=1`**. With the default (0), the
       kernel waits for the userspace BCM RX API to post RX buffers, which
       libsai never does: `/proc/bcm/knet/dma` showed every RX channel at
       `free 0 / run 0`, and zero packets arrived. SONiC's Broadcom builds
       load it the same way.
     - The device node is `/dev/linux-bcm-knet`, char 122/0.
   - SDK: rebuilt with `-DINCLUDE_KNET` (in `Make.local`; README updated).
     libsai-nosaic's Makefile carries the same define and links
     `bcm-knet-kcom.c`.
   - libsai:
     - `soc_knet_config()` runs before attach when the device node exists.
       After that, `soc_dma_attach()`/`bcm_init()` do the KNET init and
       `bcm_knet_init()` (a catch-all filter to the RX API, plus linkscan
       driving netif carrier).
     - A PORT hostif becomes a TRACKED, TX_LOCAL_PORT netif with the switch
       MAC, plus an ingress-port filter that delivers to it.
     - Stale netifs from an earlier run are destroyed at attach.
     - KNET failures are logged and the hostif falls back to bookkeeping,
       rather than failing (which would abort orchagent).
     - KNET mode is tracked in libsai's own state, not `SOC_KNET_MODE()`
       (that reads `soc_control_t`; same layout trap as `SOC_INFO`).
   - Result:
     - orchagent's 54 hostifs are 54 real `Ethernet*` netdevs.
     - Carrier follows link (6 up, the rest down).
     - LLDP from the far ends arrives on exactly the right netdev:
       Ethernet6/16/26/36 ← et7/17/27/37, Ethernet48/52 ←
       eth1_49/eth1_50. KNET reports all RX as "filter to netif".
     - IPv6 link-local ping over Ethernet6 and Ethernet16 gets 3/3 replies
       at about 0.5 ms.
     - Over Ethernet48/52, neighbour discovery reaches REACHABLE, so TX
       and RX both work, but the far end doesn't answer ICMP echo.

   **Update 2026-12-11 — hardware L3 forwarding through SONiC's config
   path.**
   - libsai: routed ports, a CPU punt path, and real neighbours/next hops.
     The recipe follows nosaic-switch's l3sync.c and tapbridge.c, which
     already route on this silicon.
     - **TYPE_PORT router interfaces.**
       - The L3 interface sits on a VLAN of its own, 4000+port, with the
         port untagged, the CPU a member, the port out of VLAN 1 and its
         PVID moved.
       - MY_STATION entries: one per router MAC, plus the 01:00:5e/24 and
         33:33/16 multicast pair, created once.
     - **Punt path.** A single L2TOCPU egress object on a CPU-only
       VLAN-4094 interface.
       - IP2ME /32 routes become host entries pointing at it.
       - Connected subnets (routes to a RIF) become DEFIP "glean" routes
         pointing at it.
       - IPv6 IP2ME/connected routes stay software-only for now.
     - **Neighbours** were broken for egress mode. They passed an L3
       interface id to `bcm_l3_host_add`, but with `L3EgressMode` on that
       field must be an egress object. Each neighbour now gets its own
       egress object {intf, vlan, port, MAC} plus a host entry, tracked in a
       table.
     - **Next hops** had no port in their egress object. They now take the
       MAC and port from that table.
     - **Route next-hop change** failed with BCM_E_EXISTS, so the chip kept
       the old next hop while orchagent logged an error. Now uses
       `BCM_L3_REPLACE`.
   - Test on hardware. Interfaces, neighbours and the route were injected
     into APPL_DB by hand: this image runs none of intfmgrd, neighsyncd or
     fpmsyncd.
     - Ethernet6 is 198.51.100.114/29 ↔ the 7050TX's et7 (.113).
       Ethernet16 is .122/29 ↔ its et17 (.121).
     - ARP and ping work both ways on both links. From the 7050TX, SONiC's
       own addresses answer 3/3 through the IP2ME host entries.
     - Transit: route 198.51.100.144/29 via a neighbour on Ethernet16. The
       neighbour is .126 with a MAC nothing terminates, so the 7050TX's chip
       floods the routed frame to its kernel, where it can be captured.
     - The 7050TX sent ICMP out et7 via a runtime-only route. All 5 frames
       came back on et17 with source MAC = SONiC's router MAC, destination
       MAC = the next hop's MAC, and TTL 64→63.
     - SONiC's kernel has `ip_forward=0` and no route for that prefix, so the
       chip routed them, port 7 → port 17.
   - **Two-way transit between two independent hosts.**
     - Subnets were picked outside everything in the fabric's OSPF table.
     - Ethernet48 is 198.51.100.153/29 ↔ the NOSaic 3172TQ's eth1_49
       (.154), a 40G routed port on VLAN 4049.
     - Ethernet6 stays .114 ↔ the 7050TX's et7 (.113).
     - Each far end got a runtime route to the other subnet via SONiC.
       Neither FRR covers these subnets, so nothing entered OSPF.
     - 7050TX → 3172TQ: 5/5 replies. 3172TQ → 7050TX: 5/5 replies with
       ttl=63, about 0.7 ms.
     - traceroute shows the 3172TQ at hop 2 and SONiC silent at hop 1 (no
       TTL-exceeded generation yet).
     - SONiC's KNET RX barely moved, which matches background LLDP only.
     - Far-end config removed afterwards.
   - Not yet:
     - Glean routes aren't tested, since nothing produced connected-subnet
       routes without fpmsyncd.
     - SONiC doesn't send ICMP TTL-exceeded (no TTL trap configured).
     - Port stats (`get_port_stats` returns NOT_IMPLEMENTED).
     - IPv6 neighbours.

   **Update 2026-12-11 — port counters.**
   - `get_port_stats`, `get_port_stats_ext` and `clear_port_stats` are
     implemented. They map 38 SAI port stats onto the chip's SNMP MIB
     counters through `bcm_stat_get`/`bcm_stat_clear_single`.
   - `sai_query_stats_capability(PORT)` reports the same list.
   - With `FLEX_COUNTER_TABLE|PORT` enabled, syncd polls 23 of them per port
     into COUNTERS_DB. On Ethernet6, 20 link-local pings showed up as 21
     unicast out and 22 in (pings plus ND).
   - Runtime gotcha: the image's redis starts with
     `notify-keyspace-events ""`.
     - So orchagent never sees a CONFIG_DB change made after it starts. That
       includes flexcounterorch, which is why the counter group stayed
       disabled.
     - SONiC's own redis.conf has `AKE`. The run recipe now sets it with
       `config set` before syncd starts. The image's init should carry it.

   **Update 2026-12-11 — CoPP traps.**
   - Hostif traps now turn on the chip's copy-to-CPU switch controls:
     - TTL_ERROR → `L3UcTtlErrToCpu` (+ `L3UcastTtl1ToCpu`)
     - ARP request/reply → `ArpRequestToCpu`/`ArpReplyToCpu`
     - ND → `NdPktToCpu`
     - DHCP → `DhcpPktToCpu`
   - The controls are released when the last trap of that type is removed.
   - Some types are accepted because the CPU already gets them by
     construction:
     - IP2ME, BGP and BGPV6: IP2ME host entries.
     - NEIGHBOR_MISS: glean routes.
     - LLDP, LACP and STP: reserved multicast.
     - UDLD: the routed-port VLAN flood, with the CPU as a member.
   - Other trap types stay NOT_SUPPORTED. That matters because
     orchagent aborts on a failed trap create.
   - Test: SONiC's always-enabled copp_cfg groups plus lldp/bgp, injected
     as APPL_DB COPP_TABLE.
     - The policer fields were left out: there's no SAI_API_POLICER yet.
     - orchagent created all 10 traps.
     - With `ip_forward=1` on SONiC (as real SONiC runs), traceroute from
       the 7050TX to the 3172TQ answers at hop 1 from SONiC's 198.51.100.114,
       where it used to be silent.
     - 50/50 transit pings still went entirely through the chip: KNET RX
       was unchanged across them.
   - Not done:
     - Trap actions other than TRAP/COPY.
     - Per-trap CPU queues for types without an rx reason.
     - Policers (CoPP rate limits).
     - IPv6 IP2ME in hardware.

   **Update 2026-12-11 — CoPP policers.**
   - New `SAI_API_POLICER` (sai_policer.c). A policer bound to a trap
     group shapes that group's CPU queue through the CPU port's MMU shaper
     (`bcm_cosq_port_bandwidth_set`, packet mode for PACKETS meters).
   - The queue's rate is the sum of the CIRs of the policed groups on it.
   - Approximations, stated in the file header:
     - The rate is per queue, not per group.
     - It shapes rather than colour-meters: PIR/PBS/MODE/colour actions are
       stored only.
     - A trap whose type has no rx reason lands in CPU queue 0. That
       includes IP2ME: the hardware showed its punts take the default
       group's rate, not the ip2me group's.
   - Test: SONiC's copp_cfg policer values were injected (default 600 pps,
     queue4 6000+600, queue3 300, queue1 6000). orchagent created all five
     and the shapers programmed.
   - The 7050TX pinged SONiC's IP2ME address 300 times at about 100/s:
     - default group at 600 pps: 300/300;
     - lowered to 20 pps: 143/300 (52% loss);
     - restored to 600: 300/300.

   **Update 2026-12-11 — SONiC's own control plane, no hand-written APPL_DB.**
   - Running: portsyncd, portmgrd, intfmgrd, neighsyncd, coppmgrd, and
     SONiC's FRR 10.7.1 (mgmtd, zebra with `dplane_fpm_sonic`, staticd)
     feeding fpmsyncd.
   - The only input is a CONFIG_DB seed (ports, two routed interfaces,
     features).
   - Recipe, scripts and the image gaps found are in
     `tools/sonic-userspace/` (README.md, `build-routing.sh`).
   - Verified on hardware:
     - intfmgrd/portmgrd put the addresses, MTU 9100 and admin-up on the
       KNET netdevs.
     - coppmgrd's defaults reached orchagent, and the CPU-queue shapers
       were programmed.
     - Neighbours: the 7050TX pinged SONiC (5/5); the kernel's ARP entry
       went through neighsyncd to APPL_DB, then a neighbour and next hop in
       the ASIC.
     - Connected routes: kernel → zebra → `dplane_fpm_sonic` → fpmsyncd →
       ROUTE_TABLE → glean routes in hardware.
     - Glean: 7050TX → 3172TQ transit to a host SONiC had never resolved
       went 10/10, first packet included. That packet was punted, the
       kernel ARPed, and neighsyncd installed the host.
     - Without the glean route, the same test lost every packet: the
       destination hit the default route, which drops.
     - FRR static route `198.51.100.160/29 via .154`: staticd → zebra →
       fpmsyncd → orchagent → DEFIP to the next hop. 20/20 pings to the
       3172TQ's loopback, and traceroute shows SONiC at hop 1.
   - libsai fix found on the way:
     - orchagent changes routes in place (the default route goes
       DROP → next hop+FORWARD → DROP, via separate or bulk sets of
       PACKET_ACTION and NEXT_HOP_ID). sai_route.c only allowed a
       next-hop change on a plain route and returned NOT_IMPLEMENTED,
       which orchagent treats as fatal.
     - sai_route.c now records every route's action and next hop, and
       moves hardware to match after each create or set.
     - DROP is a discard DEFIP entry. TRAP, and CPU routes shorter than
       /32, are DEFIP entries to the punt egress.
   - Not done:
     - ~~ECMP~~ done, see the next update.
     - IPv6 routes in hardware (recorded only).
     - Loopback interfaces: busybox `ip` has no `type dummy`.
     - BGP/OSPF with the fabric. That needs the lab owner's say-so: it would
       peer with live OSPF area 0.

   **Update 2026-12-11 — ECMP on hardware.** New `sai_next_hop_group.c`:
   SAI next hop groups and members become `bcm_l3_egress_ecmp_*` objects;
   routes to a group are DEFIP entries with `BCM_L3_MULTIPATH`.
   - Design:
     - The hardware group exists only while the SAI group has members.
       TD2 keeps the group size as count-1, so an "empty" hardware group
       would still forward to the first slot. A route to a memberless group
       is a discard; sai_route.c moves routes onto or off the group when its
       hardware object appears or goes away.
     - Each membership change rewrites the member list in one
       `bcm_l3_egress_ecmp_create(REPLACE|WITH_ID)`. WEIGHT is done by
       repeating a member (TD2 has no per-member weight), up to 64 paths.
     - An ECMP DEFIP entry is its own hardware kind in sai_route.c, so moving
       a route between one next hop and a group deletes and re-adds it.
     - Switch attrs: NUMBER_OF_ECMP_GROUPS 256, MAX_ECMP_MEMBER_COUNT 64.
       syncd runs without `-l`, so orchagent's bulk member creates fall back
       to single creates; no bulk API needed.
   - Hashing: bcm_init leaves TD2's legacy multipath hash on. With it,
     every flow from one source took one member, even with
     `ECMP_HASH_USE_DIP` set (tried; 6 destinations, one link, three runs).
     sai_switch.c now turns on RTAG7 (`BCM_HASH_CONTROL_ECMP_ENHANCE`) over
     the IPv4 5-tuple, CRC32, following the SDK's
     `examples/xgs/helix5/rtag7/l3_rtag7_ecmp.c`.
   - Verified on hardware (SONiC's own stack, FRR static
     `198.51.100.168/29` via .113 on Ethernet6 and .121 on Ethernet16, both
     7050TX links; traffic from the NOSaic 3172TQ via Ethernet48 to six
     addresses .169–.174 on the 7050TX's lo):
     - orchagent builds the group (empty, then 2 members); the SDK reads
       back both members.
     - Spread: 120/120 delivered, 7050TX rx et7 +62 / et17 +60.
     - Ethernet16 admin down: orchagent moves the route to the single next
       hop .113 and deletes the group; 120/120, all on et7.
     - Ethernet16 back up: group rebuilt (same ECMP id), route moved back,
       120/120, 62/62.
     - A route starting on one next hop and moving to the group once the
       second neighbor resolved also worked.
   - Lab gotcha: a static route next hop given without an interface
     re-resolves through the management default route (eth0) when its
     interface goes down. fpmsyncd then sends an eth0 next hop, and
     orchagent removes the route from the ASIC (by design), so the traffic
     is dropped. Bind static next hops to their interface
     (`ip route P NH EthernetX`).
   - Not exercised: a route left pointing at a group whose last member is
     removed. orchagent always moves routes off a group before removing its
     members, so the discard path is untested on hardware.
   - All test addresses and routes on the 7050TX and the NOSaic 3172TQ were
     removed afterwards; the static routes were removed from SONiC's FRR.
     cfg_db.txt now also configures Ethernet16 (198.51.100.122/29).

   **Update 2026-12-11 — eBGP on hardware.** frr-start.sh now starts
   bgpd as well. Test, with the lab owner's OK for a temporary BGP instance on the
   7050TX (runtime only, test link only, no redistribution into OSPF):
   - SONiC AS 65100 (.114, Ethernet6) ↔ 7050TX AS 65001 (.113, et7).
     SONiC advertised its connected 198.51.100.152/29; the 7050TX advertised
     198.51.100.168/29 (.169/29 on its lo).
   - Session Established in under 25 s; the BGP control traffic reaches
     bgpd through the IP2ME punt path and CoPP's BGP trap.
   - The learned 168/29 went bgpd → zebra → fpmsyncd (protocol 0xba) →
     orchagent → DEFIP to the next hop.
   - Traffic using only BGP-learned routes, both ways: NOSaic 3172TQ →
     .169 20/20; 7050TX (from .169) → .154 20/20, and traceroute shows
     SONiC at hop 1.
   - Withdrawal: `no network` on the 7050TX removed the route from
     ROUTE_TABLE and the ASIC; traffic then hit the default drop (0/5).
   - 152/29 never appeared in the 7050TX's OSPF database.
   - Config went in through vtysh, not CONFIG_DB: bgpcfgd (SONiC's
     CONFIG_DB → FRR BGP translator) isn't part of this image yet.
   - All of it was removed afterwards: `no router bgp` on both sides, the
     7050TX's lo address, and the NOSaic 3172TQ's .154 and route.

   **Update 2026-12-11 — CPU queue per trap type.** Before this, every trap
   type without its own rx reason (IP2ME, BGP, LACP, LLDP, UDLD, glean)
   landed in CPU queue 0 and shared the default group's shaper.
   - BGP/BGPv6 (TCP port 179, src or dst), LACP and LLDP (EtherType) and
     UDLD (dst MAC) get ingress field-processor entries whose only action is
     `bcmFieldActionCosQCpuNew` = the trap group's queue. Forwarding is
     unchanged.
   - IP2ME and glean: tried two ways that failed first, recorded so they
     aren't retried:
     - CPU_COS_MAP by rx reason: a probe mapping NHOP, L2CPU, L3DST_MISS,
       MY_STATION, IP_OPTIONS, DLF and FFP to spare queues caught none of
       100 IP2ME pings.
     - FP `DstL3Egress` (the punt egress object): matched nothing.
     What works: sai_route.c puts an L3 lookup class on punting entries
     (1 = IP2ME host entries and TRAP/CPU routes, 2 = glean routes), and FP
     `DstClassL3` entries map each class to its trap group's queue. The BGP
     entries have a higher priority, so BGP to the router's own address
     takes the BGP queue. Glean routes also use their own punt egress
     object (from the DstL3Egress attempt; harmless, kept).
   - libsai now answers `sai_query_attribute_enum_values_capability` for
     trap types. Without it copporch used its fixed default list, which
     lacks NEIGHBOR_MISS, so the glean trap was never created.
   - Debug aid: `NOSAIC_CPUQ_STATS=1` in syncd's environment writes CPU
     queues 0–15's out/drop counts to /tmp/nosaic_cpuq every 5 s.
   - Verified on hardware with SONiC's default copp_cfg.json: 100 IP2ME
     pings → q1 (+100); 10 TCP/179 connects → q4 (+10); 20 pings to an
     unresolved host (glean) → q1 (+20); LLDP → q3; LACP/BGP group on q4;
     q0 unchanged.
   - Not tested: that a flood into one queue leaves the others alone. The
     shapers were verified per queue earlier; busybox ping can't produce
     more than q1's 6800 pps.

   **Update 2026-12-11 — IPv6 in hardware.** Neighbors, next hops and
   routes now take IPv4 or IPv6 (a shared `nosaic_ip_t`; BCM_L3_IP6 host
   entries and DEFIP routes). /128 to the CPU is an IP2ME host entry, as
   /32 is.
   - Verified on hardware (CONFIG_DB now gives Ethernet6
     2001:db8:112::114/64 and Ethernet48 :152::153/64):
     - orchagent's v6 routes all reach the ASIC: ::/0, both /64s (glean),
       both /128s (IP2ME), fe80::/10.
     - IP2ME: 7050TX → ::114 5/5.
     - Cold glean transit 7050TX → NOSaic 3172TQ (::155, never resolved
       before): 20/20, first packet included; neighsyncd installed the
       neighbor.
     - traceroute6 shows SONiC at hop 1.
     - FRR `ipv6 route ... Ethernet48`: DEFIP to the next hop, 20/20.
     - BGPv6 TCP/179 SYNs to ::114 land in CPU queue 4 (the TCP/179 field
       entries match IPv6 too).
   - Found on the way: sonic-setup.sh only enabled IPv4 forwarding. With
     IPv6 forwarding off, the kernel dropped punted glean packets instead
     of resolving them, and sent no hop-limit errors. It now sets
     `net.ipv6.conf.all.forwarding=1` too (real SONiC sets it via sysctl).
   - Not tested: IPv6 ECMP (same code path as IPv4), and IPv6 prefixes
     longer than /64 other than /128 IP2ME (they need TD2's 128-bit LPM
     table; config.bcm enables 256 entries).
   - Mistake in the lab, now cleaned up: the NOSaic 3172TQ runs OSPFv3 on
     its lo, so the test address 2001:db8:160::1/128 I put there was
     advertised into the fabric's OSPFv3 for a few minutes, until I removed
     the address. Its OSPFv2 uses network statements, so the earlier IPv4
     lo test address (198.51.100.161) did not leak. All IPv6 test addresses
     and routes on both far ends and in SONiC's FRR were removed, and both
     OSPFv3 databases were checked clean.

   Next: bgpcfgd for CONFIG_DB-driven BGP.

   **Update 2026-12-11 — bgpcfgd: BGP from CONFIG_DB.** SONiC's bgpcfgd now
   runs on the switch, so BGP config comes from CONFIG_DB (DEVICE_METADATA
   bgp_asn, LOOPBACK_INTERFACE Loopback0, BGP_NEIGHBOR) the way it does on a
   stock image, not from hand-typed vtysh.
   - The image has no Python. `build-bgpcfgd.sh` packs the build host's
     Python 3.12 with bgpcfgd, sonic-cfggen, the in-tree swsscommon
     binding, the docker-fpm-frr templates and their libraries (48 MB
     compressed). `bgp-start.sh` renders `bgpd.main.conf.j2` from CONFIG_DB,
     loads it with `vtysh -f`, and starts bgpcfgd. `sonic-daemons.sh` runs it
     when `/opt/py` is present.
   - What it took:
     - The swsscommon Python binding lacked every CFG_*_TABLE_NAME. It
       predated schema.h's hand-added macros; and the SWIG wrapper doesn't
       depend on headers, so it has to be removed to regenerate.
     - Four more macros bgpcfgd and sonic-cfggen use (BGP_NEIGHBOR,
       BGP_INTERNAL_NEIGHBOR, DEVICE_NEIGHBOR_METADATA, MGMT_INTERFACE)
       were added to schema.h.
     - CONFIG_DB_INITIALIZED in cfg_db.txt; ConfigDBConnector waits for it
       forever.
     - `ip-shim` for intfmgrd's Loopback commands, which busybox ip rejects.
     - maximum-paths: the constants.yml used is sonic-config-engine's test
       copy, with 514; this FRR build rejects it, so bgp-start uses 64
       (= MAX_ECMP_MEMBER_COUNT).
     - bgpcfgd logs only to syslog, which didn't work here; its wrapper
       prints to stderr instead.
   - Test, same approved setup as the eBGP test (7050TX AS 65001, runtime
     only, et7 only, no redistribution):
     - Loopback0 198.51.100.185/32, confirmed absent from the 7050TX's routes
       and OSPF database first.
     - One `HSET BGP_NEIGHBOR|198.51.100.113 asn 65001 ...` in CONFIG_DB.
       bgpcfgd rendered the stock PEER_V4 peer group and route-maps, and
       the session was Established in under 40 s.
     - 168/29 from the 7050TX reached ROUTE_TABLE and the ASIC.
     - SONiC's Loopback0 /32 reached the 7050TX via BGP. From .169: ping
       20/20; traceroute reaches .185 at hop 1.
     - `DEL BGP_NEIGHBOR|198.51.100.113` removed the neighbor from FRR and
       168/29 from ROUTE_TABLE and the ASIC. No tracebacks in the bgpcfgd
       log.
     - Afterwards the 7050TX's BGP instance and lo address were removed.
       SONiC keeps `router bgp 65100` with no neighbors, from cfg_db.txt.
   - Not covered: BGP_PEER_RANGE/dynamic peers, BGP_MONITORS, and the
     bbr/allow-list/tsa managers. They load but weren't exercised. No
     Python daemons other than bgpcfgd.
   - Not durable yet: `/opt/py` is on the RAM image, so it has to be
     TFTP'd after each boot (48 MB). Staging it on bootflash like the other
     big payloads would fix that.

   **Housekeeping 2026-12-11.** Committed working-tree changes that every
   hardware run since Phase 4 already depended on:
   - OpenBCM `Make.local`: 64-bit, `-fPIC`, KNET and the GCC 13 warning list.
   - sairedis: a failed GET logs the key and attributes.
   - orchagent: in async mode the extended sairedis timeout now stays in
     place until the first switch GET (the async failure noted under Phase
     4). That orchagent binary is the one deployed, but every run used
     `-z redis_sync`, so async is still unverified.
   - The console/TFTP lab drivers (`hwsonic.sh`, `runchk.sh`,
     `nos3172.exp`) are now in `tools/lab/` with a README.

   Left untracked on purpose: the `.libs/` build outputs in sonic-swss,
   and the `swss -> common` symlink in sonic-swss-common, which the
   out-of-tree builds use for `#include <swss/...>`.
4. 🔶 Phase 5 (platform port): device directory, ports, sai.profile,
   environmentals, ASIC temperature and copper port LEDs done. What's left
   needs reverse engineering first (item 9). See the Phase 5 section.
5. 🔶 L2 through SONiC. **Untagged VLANs, SVIs, FDB learning and flush done
   and verified on hardware (2026-12-11).** Not yet tested: tagged members,
   MAC moves, ageing by timer, and STP through SONiC.
   - Setup: Vlan100 with Ethernet26 (7050TX et27) and Ethernet52 (NOSaic
     3172TQ eth1_50) untagged, SVI 198.51.100.193/29. Far-end test
     addresses .194 (et27) and .195 (eth1_50) were runtime-only and removed
     afterwards.
   - Results:
     - Bridged: 7050TX ↔ NOSaic 3172TQ across Vlan100, 0% loss, ~0.6 ms
       (hardware forwarding).
     - SVI: ARP and ping to .193 from both sides.
     - Routed into and out of the VLAN: NOSaic 3172TQ → .113 (7050TX et7)
       via the SVI, with the reply routed back into Vlan100 to a VLAN
       neighbour. Traceroute shows .193 as hop 1.
     - FDB: learned MACs reach ASIC_DB and STATE_DB `FDB_TABLE` with the
       right port, type dynamic.
     - Teardown (remove SVI, members, VLAN): ASIC back to VLAN 1 only, PVIDs
       back to 1, FDB_TABLE empty, Vlan100 netdev gone, ports still up.
   - Userspace (tools/sonic-userspace):
     - `build-l2.sh` packs vlanmgrd plus the build host's iproute2 `ip` and
       `bridge` with their non-glibc libraries (`l2-payload.tar.gz`, 5 MB).
       vlanmgrd needs bridge types, vlan_filtering and `bridge vlan`, which
       busybox lacks.
     - `ip-shim` uses the real `ip` when it's present; `bridge-shim` is new.
     - `sonic-setup.sh` fetches the payload and `nosaic_knet.ko`;
       `sonic-daemons.sh` starts vlanmgrd.
     - The switch kernel already has bridge, VLAN filtering, 802.1Q and
       dummy built in.
   - libsai-nosaic fixes, each found by this test:
     - `SAI_PORT_ATTR_PORT_VLAN_ID` set/get (`bcm_port_untagged_vlan_*`).
       orchagent retried it forever without it.
     - `SAI_HOSTIF_ATTR_VLAN_TAG` STRIP/KEEP: recreates the port's KNET
       filter with or without `STRIP_TAG`.
     - The CPU port is added to every SAI VLAN. Without it the SVI
       answered ARP (FP trap, no membership check) but not ping: IP2ME
       through the L2-to-CPU punt egress failed the egress VLAN check.
     - Directed-broadcast neighbour (FF:FF:FF:FF:FF:FF on a VLAN RIF) goes
       to the CPU punt egress, not flooded in hardware.
     - **Bridge port ADMIN_STATE called `bcm_port_enable_set`**, so removing
       a VLAN member took the physical port down. It's now bridge-port
       state only.
     - `flush_fdb_entries` (by port, VLAN, or both; DYNAMIC or ALL).
     - FDB events: a `bcm_l2_addr_register` callback sends LEARNED/AGED,
       only for SAI VLANs and ports with a bridge port, so the routed
       ports' internal 40xx VLANs don't leak to orchagent.
     - Flushes keep their callbacks. syncd's consolidated flush event
       clears ASIC_DB, but only the per-entry AGED events clear STATE_DB;
       with `BCM_L2_DELETE_NO_CALLBACKS` the entries went stale. The cost
       is a harmless syncd warning per entry.
   - KNET kernel module (OpenBCM bcm-knet.c, `use_rx_skb` path), fixed in
     the OpenBCM submodule:
     - With the tag kept it called `__vlan_hwaccel_put_tag` with the
       protocol in host order. The kernel logged "invalid VLAN protocol:
       0x0081" with a WARN trace per frame and dropped them.
     - It also left the in-band 802.1Q header in place (double-tagged), and
       on untagged-ingress frames read a "TCI" out of the payload.
     - Now: only a frame that still has a tag gets it moved to skb metadata
       (`htons`), and the in-band header is removed.
     - Build needs NOSaic's crosstool GCC 15.2 (see `kernel-modules/bde/
       build.sh`); host gcc-13 rejects the kernel's flags.
   - Known gaps: VLAN neighbours take their egress port from the L2 table
     once, at neighbour create, so a MAC move leaves the neighbour pointing
     at the old port. Static FDB entries from CONFIG_DB are untested.
6. ✅ LAG. **PortChannels work through SONiC on hardware, 2026-12-11: a
   two-member LACP bundle against the NOSaic 3172TQ, with the hash spreading
   and failover, and a single-member one routed and bridged.**
   - `libsai-nosaic/src/sai_lag.c`: SAI_API_LAG as OpenBCM trunks. A LAG
     records its VLANs, PVID and routed VLAN and applies them to each member
     as it joins (and removes them as it leaves); the trunk table holds the
     members with egress enabled. `dlf_index`/`mc_index`/`ipmc_index` are
     -1 and members flood-block each other, both from nosaic-switch's
     `lag.c`. Bridge ports, VLAN members, FDB entries/events/flush, router
     interfaces (VLAN 3968 + LAG index) and neighbors (trunk gport egress)
     accept a LAG where they took a port.
   - Hash: RTAG7 (`BCM_TRUNK_PSC_PORTFLOW`), not the legacy
     `PSC_SRCDSTIP`, which nosaic-switch measured sending every flow out of
     one member on /29s (parity of source XOR destination). Bank 0 is the
     ECMP setup from `sai_switch.c`; `lag_hash_init()` adds bank 1, IPv6 and
     L2 fields, and `TRUNK_NUC_ENHANCE`. A routed LAG's members don't learn.
   - The board kernel has no team driver: `kernel-modules/team` builds
     `team.ko` and the mode modules out of tree against it.
     `tools/sonic-userspace/build-lag.sh` packs those with teamd/teamdctl
     (libteam 1.31 plus SONiC's `src/libteam` patches, which teammgrd's
     `-L`/`-r`/`-w` need), teammgrd and teamsyncd.
   - Tested with PortChannel1 = Ethernet26 (to the 7050TX's et27), teamd
     LACP `fallback` because the far end runs no LACP:
     - teamd selected the member, teamsyncd wrote LAG_TABLE and
       LAG_MEMBER_TABLE, and orchagent created the LAG, the member and a
       router interface on the LAG (`.130/29`, CONFIG_DB at runtime).
     - Ping to the 7050TX over PortChannel1: 3/3.
     - Transit, NOSaic 3172TQ -> Ethernet48 -> SONiC -> PortChannel1 ->
       7050TX: 200/200, forwarded by the ASIC. The CPU queue counters
       didn't move, and the kernel's PortChannel1 tx count didn't either.
       Far-end routes were runtime only and removed afterwards.
     - Routed to bridged (VLAN 200 tagged member, a LAG bridge port) and
       full teardown: the LAG, its member and VLAN member left ASIC_DB,
       with no SAI errors, and every daemon kept running.
   - Two members with LACP, PortChannel2 = Ethernet48 + Ethernet52 ↔ the
     NOSaic 3172TQ's `nosaic lag po1 lacp eth1_49,eth1_50` (user-approved,
     removed afterwards), `fast_rate`, `.201/29` ↔ `.202/29`:
     - Both ends negotiated: teamd showed both members selected and
       `current`, nosaic-switch both active, and the trunk 2 of 2
       distributing.
     - Transit, 7050TX -> Ethernet6 -> SONiC -> PortChannel2, five
       destinations x 100 pings: 500/500, CPU queues flat. SONiC's egress
       split across both members (Ethernet48 +220, Ethernet52 +312).
     - Failover: five flows x 700 pings at 50 ms while Ethernet52 was set
       admin down for 10 s and back up: 2 of 3500 lost. The trunk went to
       1 of 2 distributing and back to 2 of 2; LACP re-selected the member.
   - Not done: INGRESS_DISABLE (recorded only), SAI LAG hash attributes
     (the hash is fixed RTAG7), and moving traffic off a member on link-down
     before teamd notices (2 of 3500 shows that gap is small).
7. ✅ Reboot-durable image. **The spare comes back as SONiC by itself,
   2026-12-11: a PDU power cycle with no one at the console reached
   `SONIC_STARTED` in 5.5 minutes; no TFTP was involved.** See
   [`tools/sonic-boot/README.md`](tools/sonic-boot/README.md).
   - Non-destructive: NX-OS stays on the disk. SONiC is
     `bootflash:/sonic-boot.nbi` (kernel + 16 MB initrd of busybox and
     `init`, under the loader's ~32 MiB ceiling) plus `bootflash:sonic/`
     (payloads, `site.env`). The loader's `menu.lst.local` (sda5 and sda6)
     lists SONiC first, NX-OS second; `boot-menu.sh nxos` restores the
     saved NX-OS menu.
   - `init` mounts bootflash read-only, sets eth0 from `site.env`, unpacks
     the payloads, then runs `sonic-setup.sh` and the new `sonic-start.sh`
     (syncd -> orchagent at APPLY VIEW -> `sonic-daemons.sh`) with
     `SRC=bootflash`. Enter within 5 s, or `bootflash:sonic/noautostart`,
     gives a shell instead.
   - After the boot, `sonic-proof.sh` shows the same state as the lab flow:
     6 of 54 ports up, 8 IPv4 / 7 IPv6 routes and a neighbor in ASIC_DB,
     FRR 10.7.1 routes, pmon fans/PSUs/temperatures.
   - The first unattended start found three things the console flow had
     been getting from earlier hand steps: missing soname links in `/opt`
     (syncd took the older `libswsscommon` from `/lib`), swss's per-process
     Logger output being switched to syslog by syncd's per-SAI-API logger
     defaults, and block-buffered stdout into a file. Fixed in `init`,
     `sonic-setup.sh` and `sonic-start.sh` (pty via `busybox script`).
   - `/opt/orchagent` and `libsairedis.so.0.0.0` come from an
     `opt-overlay.tar.gz` built from the lab's `orchagent-to1.gz` and
     `libsairedis-dbg.so.gz`; neither is reproducible from the current tree
     builds yet.
   - Also: `tools/nbi-build` didn't compile as committed (`nbi.go` and
     `main.go` both defined the builder); `nbi.go` is removed, and the
     rebuilt tool's output is byte-identical to the old binary's.
8. ✅ ACL, then QoS/buffer, then async mode (`-z redis_async`). **Ingress ACLs
   work through SONiC on hardware, 2026-12-11.** `sai_acl.c` implements
   SAI_API_ACL on the ingress FP: tables (one FP group each, qualifier set
   from the table's FIELD_* attributes), entries, counters, L4 port ranges,
   table groups/members, and INGRESS_ACL on ports and LAGs.
   - Tested from CONFIG_DB (`ACL_TABLE`/`ACL_RULE`) with pings and UDP
     probes from the 7050TX:
     - L3 table on Ethernet6, DROP ICMP from et7's address: 5/5 -> 0/5,
       including traffic to the switch's own address (DROP carries
       CopyToCpuCancel, and the ACL groups sit above the trap group).
     - Port scoping, with a /28 matching both et7 and et17: bound to
       Ethernet6 only, only et7 drops; Ethernet16 only, only et17; both,
       both. Rebinding live works.
     - Priority: a FORWARD rule at 200 above the /28 deny at 100 lets et7
       through while et17 stays dropped.
     - L3V6 table: DROP ICMPv6 from et7's ::113 -> 0/5 with neighbours
       already resolved; 5/5 once removed.
     - L4_DST_PORT_RANGE 33434-33534 drops UDP probes; moved to
       40000-40100 (verified in ASIC_DB), the same probes pass.
     - Counters exact per rule (packets and bytes, e.g. 25 = the sum of
       every dropped ping across the scoping runs) via FLEX_COUNTER ACL.
     - Removing everything leaves no ACL objects and both ports unbound.
   - The port is qualified as SrcPort, one FP entry per bound port, not
     with InPorts: NOSaic found the InPorts gate fails open on this family
     (`nosaic-switch/datapath/common/acl.c`). A rule bound to N ports costs
     N TCAM entries.
   - Not done / known gaps:
     - Egress ACLs: refused; SAI_SWITCH_ATTR_ACL_STAGE_EGRESS reports no
       actions, so AclOrch says so instead of failing late.
     - A deny doesn't stop a TTL-1 packet addressed to the switch: the
       chip's TTL punt isn't the FP copy that CopyToCpuCancel cancels
       (traceroute's first probe is still answered).
     - REDIRECT (port, LAG, next hop, next-hop group) and binding to a LAG
       are implemented but not yet tested on hardware.
     - Mirror, metadata, DSCP/TC set actions: not implemented.
     - AclOrch ignores in-place edits to a rule's match fields (its own
       behaviour): delete the rule, wait, re-add.
   - Test-time fix: `sonic-setup.sh` seeded `LOGGER|SAI_API_*` with level
     `NOTICE`; those want `SAI_LOG_LEVEL_NOTICE`. Only the output mattered,
     but syncd logged an error per API.
   - **QoS and buffers through SONiC on hardware, 2026-12-11.** `sai_qos.c`
     implements SAI_API_QUEUE, SCHEDULER_GROUP, SCHEDULER, WRED, QOS_MAP
     and BUFFER, plus the port's QOS_* attributes. The chip stays in the
     SDK's default (non-ETS) cosq mode and is programmed per port and class.
     - Per front port: 16 queues (UC 0-7, then MC 0-7), 9 scheduler groups
       (a root plus one per class, holding that class's UC and MC queue), 8
       PGs. syncd discovered all of them at start: 864 / 486 / 432.
     - `config.bcm` needs `bcm_num_cos=8`: the SDK defaults to 4 classes
       (`BCM_COS_DEFAULT`), and queues 4-7 had no counters until it was set.
       Added to the N3172TQ config; the library logs the class count it
       finds.
     - Tested with traffic forwarded 7050TX et7 -> Ethernet6 -> Ethernet48
       -> NOSaic 3172TQ eth1_49 (runtime addresses, removed afterwards):
       - Queue counters (`FLEX_COUNTER_TABLE|QUEUE`): packets, bytes and
         drops per UC/MC queue; 30 DSCP 46 probes counted in the queue
         they went to.
       - DSCP_TO_TC (46 -> 5) + TC_TO_QUEUE (5 -> 3): probes moved from
         queue 0 to queue 3; back to 0 after the maps were removed.
       - Queue shaper (pir 32000 B/s = 256 kbit/s): 100 pps of 1400-byte
         pings, 0.58 ms RTT before; queued for up to 21 s after (the
         default queue limit is a static 12.4 MB, so nothing dropped).
       - Buffer profile on the queue (static, 20000 B shared): max RTT
         1.16 s; 350 sent + 1154 dropped = the 1500 pings, matching the
         queue's drop counter exactly.
       - WRED (green 10-40 KB, 100%): max RTT 1.04 s, drops counted in the
         queue's DROPPED_PACKETS.
       - Port shaper (PORT_QOS_MAP scheduler, 256 kbit/s): RTT up to 1.8 s
         with the queue unshaped.
       - Each apply logs the SDK's read-back (mode/weight/rates, WRED curve,
         queue min/shared limits). Removing everything restored the read
         back defaults (DRR weight 1, no shaping, WRED off, 12.4 MB static).
     - Hardware behaviour to know: TD2 picks the TC->queue map by the
       INGRESS port, not the egress port SAI binds it to (the 5 -> 3 map
       worked bound on Ethernet6 only). SONiC binds the same map to every
       port, which makes the two the same.
     - Not done / known gaps:
       - Strict priority is verified by read-back only. Both STRICT and the
         default gave the same probe latency through a port shaper, whose
         own bucket dominates; a line-rate congested port would tell them
         apart.
       - Buffers: pools and PG profiles are stored, not programmed. A queue
         profile sets the queue's min and static shared limit; DYNAMIC
         turns the dynamic threshold on with the chip's default alpha (the
         alpha registers need queue gports, i.e. ETS mode).
       - buffermgrd isn't in the daemon set, so CONFIG_DB `BUFFER_*` never
         reaches orchagent (which reads APPL_DB `BUFFER_*_TABLE`); the test
         wrote APPL_DB directly through the producer-state protocol.
       - One RR mode per port on TD2: mixing WRR and DWRR classes on a port
         ends up as the last one set.
       - No PFC / lossless: TC_TO_PG and PFC maps are stored only;
         PRIORITY_FLOW_CONTROL refuses non-zero. No egress remarking
         (TC_AND_COLOR_TO_DSCP/DOT1P), no switch-level DSCP_TO_TC, no
         packet-rate class shaping, no PG/pool stats.
       - CPU port queues aren't exposed as SAI queues (CoPP shapes them
         through sai_policer.c).
     - Debug: while `/tmp/nosaic_qdbg` lists bcm ports, every queue-0 poll
       logs all the MMU drop counters for them.

   **Async mode works on hardware, 2026-12-12.** syncd and orchagent run
   with `-z redis_async` (`MODE="-z redis_async"` for `sonic-start.sh`), and
   the regression proof matches sync mode: 6/54 ports up, 8 IPv4 / 7 IPv6
   routes in ASIC_DB, eBGP up, pings through Ethernet6/Ethernet16 pass,
   port and queue flex counters fill (864-entry queue map), with no SAI
   errors and no orchagent ERR lines.
   - The cause of the old failure: in async mode sairedis pushes flex
     counter commands (`set_counter_group`, `start_poll`, ...) through
     `ASIC_STATE_KEY_VALUE_OP_QUEUE`, and swss-common's
     `consumer_table_pops.lua` rejects any op it doesn't list. Sync mode
     never sends them there. The script now lists `start_poll`,
     `stop_poll`, `set_counter_group`, `del_counter_group` and
     `counter_response` (`src/sonic-swss-common`).
   - The payload's `/usr/share/swss` must hold swss-common's
     `common/*.lua` (with that fix) *and* orchagent's `orchagent/*.lua`
     (watermark, rates, PFC, drop monitor). The old payload had only the
     first set, hence orchagent's "missing Lua" warnings.
   - The default stays `-z redis_sync` on purpose. In sync mode each SAI
     create/set/remove waits for syncd's result, so orchagent sees a
     libsai failure at the call that caused it. Async is faster but only
     syncd logs failures. Sync is the better fit while libsai-nosaic is
     still growing.
   - Bootflash `sai-payload.tar.gz` was restaged with the full Lua set
     (and `sonic-setup.sh` with the cleanup below), so either mode works
     after a reboot. Verified by a reboot: SONiC came up from bootflash in
     sync mode with all 29 scripts in place, and the proof matched.
   - Not async-specific, found on the way: repeated restarts without a
     reboot piled up processes (one bgpcfgd per run, plus a zebra that
     outlived its TERM, so the new zebra couldn't start and the console
     hung in `vtysh`). `sonic-setup.sh` now also stops bgpd and vtysh,
     kills every bgpcfgd found in `/proc`, waits up to 10 s, then
     SIGKILLs survivors. Leftover CONFIG_DB `BUFFER_*` test entries also
     hold ports in PortsOrch's pending set (no oper status, no
     PortInitDone) until they're deleted.
9. ⬜ **Platform reverse-engineering to-do** (neither NOSaic nor cisco-re
   has these maps; added 2026-12-11):
   - QSFP control lines: ModPrsL / ResetL / LPMode / ModSelL / IntL on
     the PCA9539s (0x75 on mux channel 1; 0x74 and 0x76 on channel 5),
     and which mux channel/address carries each cage's module EEPROM.
     Then Sfp objects and xcvrd. Two routes:
     - Correlation, read-only: under NX-OS, read the expanders with a
       module in and out of one cage. Needs someone at the rack.
     - Static: disassemble NX-OS's xcvr / `libcrdcfgdatan3k_qz2.so` card
       config for the bit map.
     - Never write the expanders without the map; they may gate supply
       enables and resets.
   - Chassis/system LEDs and QSFP port LEDs: EPLD registers behind the
     PLX PCI9030 (BARs 2-5); offsets unknown.
   - Watchdog and reboot cause: no known mechanism on this board (NOSaic
     reports ErrUnsupported).
   - Fan airflow direction: NX-OS reads it from hardware, with a fallback
     to front-to-back; the source line is unknown.

## Known process debt (not code, but will bite again if not fixed)
- ~~No reusable, documented recipe for rebuilding `n3172tq-saiNN.nbi`
  images~~ **Closed 2026-12-10.** The recipe and tool
  (`tools/nbi-build/`, already committed, Go) are documented in
  [`docs/nbi-build.md`](docs/nbi-build.md) and hardware-confirmed (run89).
- `nosaic-switch`'s `polarity.conf`/`portmap.conf`/`retimer.conf` 3-copy
  sync gotcha is now documented in that repo's `hardware.md` -- but nothing
  *enforces* the three copies agreeing. Worth a diff-check script if this
  keeps coming up.
