# x86_64-arista_7050tx_64-r0 — Arista DCS-7050TX-64 (Sonic-NOSaic)

Platform port for the 7050TX-64: BCM56855_A2 (Trident2, driven by the
`BCM56850_A0` driver, like the Nexus 3172TQ's BCM56854), 48× 10GBASE-T
(BCM84848 PHYs) + 4× 40G QSFP+, an Arista SCD board controller at
`02:00.0`, AMD GX-420CA CPU, Aboot. Driven by `libsai-nosaic`.

**Status: built, not yet run on the switch.** Everything here is ported from
NOSaic (`nosaic-switch/platform/arista-7050tx-64`), which runs this exact
board in production-like conditions: VLANs, LAG, RSTP, MLAG, ACLs, all three
cabled 40G links and the cabled copper ports. Nothing in this directory has
been checked on hardware under SONiC yet.

## How it differs from the Nexus 3172TQ

| | Nexus 3172TQ | 7050TX-64 |
|---|---|---|
| Copper PHYs' MDIO | the switch chip's own bus; the SDK reaches them unaided | the **SCD's MDIO accelerators**: libsai installs a bus for the SDK (`libsai-nosaic/src/phybus.c`, ported from NOSaic) |
| 40G cages | 6, each behind a BCM84328 retimer | 4, direct SerDes; Et51/Et52 behind a DS100KR800 repeater programmed over the SCD's SMBus |
| Switch chip at power-on | on PCI | **held in reset by the SCD** until released |
| Boot | the NX-OS loader, an NBI from bootflash | **Aboot, a SWI** from `flash:/sonic/` |
| Board sensors / fans | i801 SMBus, kernel hwmon drivers | the SCD's SMBus, driven from userspace by NOSaic's cooling loop |
| config.bcm, port lanes | committed | **generated per switch**, never committed (below) |

libsai tells the two boards apart from config.bcm alone: `scd_pci` and
`phy_bus_i2c_<port>` (7050TX) or `phy_84328_<port>` / `phy_84848_<port>`
(3172TQ), and each cage's lane speed in `portmap_<port>`.

## Files

| File | What |
|---|---|
| `mk-config.sh` | Generates the three files below from NOSaic's board config: `asic.conf` (tracked in NOSaic) plus the `portmap.conf`, `polarity.conf` and `serdes.conf` NOSaic's own generators read off this switch under EOS. Run once per switch. |
| `Arista-7050TX-64/td2-a7050tx64-48x10G+4x40G.config.bcm` | generated, gitignored. NOSaic's SDK properties, without NOSaic's private `tap_*`/`nosaic_*` keys. Includes per-port `phy_force_firmware_load_<n>=0` for the copper ports only (a warm restart skips the PHY firmware download). |
| `Arista-7050TX-64/port_config.ini`, `platform.json` | generated, gitignored. 52 ports: Ethernet0-47 = Et1-48 (SDK ports 1-48, one lane, 10G); Ethernet48/52/56/60 = Et49-52 (SDK ports 49/53/57/61, four lanes, 40G). |
| `platform-chassis.json` | The chassis half of `platform.json`, which `mk-config.sh` completes with the interfaces. |
| `Arista-7050TX-64/sai.profile`, `hwsku.json` | config.bcm's name; `1x10G` / `1x40G` only. |
| `sonic_platform/` | 4 temperatures, fan duty (4 trays), 2 PSUs' presence. Read from NOSaic's cooling loop and one SCD register; see `sonic_platform/nosaic.py` for why nothing here touches the SMBus. |
| `pmon_daemon_control.json` | Skips xcvrd, ledd, pcied, fancontrol (NOSaic's loop owns the fans) and syseepromd (no system EEPROM support yet). |

## Why the wiring is generated

The port map, lane polarity, transmit taps and repeater tuning were read off
the vendor's software on a real switch. NOSaic ships the generators and not
their output, and this port keeps that rule: `ci/check.sh` fails if any of
the generated files is tracked.

```sh
# NOSaic, against this switch under EOS (see its docs/build.md)
platform/arista-7050tx-64/tools/mkportmap.sh ...   # etc.
# here
device/arista/x86_64-arista_7050tx_64-r0/mk-config.sh \
    ../nosaic-switch/platform/arista-7050tx-64/config [site.bcm]
```

`site.bcm` takes extra lines for this site. A key it sets replaces the same
key from NOSaic's files. It can't just be appended: the SDK keeps the first
value it reads for a key and logs "ignoring duplicate entry".

**A cage cabled with a DAC** (the cages run optics, SR4 with no autoneg, by
default) needs two things: CR4, and clause-73 autoneg on its four lanes.
NOSaic's port map, copied from EOS, turns clause 73 off on every cage lane;
EOS runs 40G forced. Without it, autoneg falls back to clause 37 and the port
sits at 1000 Mb with nothing heard from the far end. For Et51 (SDK port 57):

```
qsfp_cr4_57=1
phy_an_c73_57.0=1
phy_an_c73_58.0=1
phy_an_c73_59.0=1
phy_an_c73_60.0=1
```

The cages are SDK ports 49/53/57/61 for Et49–Et52. Tested 2026-12-12: a
DAC from Et51 to a Nexus 3172TQ cage with a BCM84328 retimer, set to CR4
with autoneg at that end too. It autonegotiated to 40G and pings passed
both ways. Optics (BiDi on Et49/50/52) need no site lines.

## Platform bring-up

`platform/nosaic-broadcom/tools/sonic-userspace/a7050tx64-early.sh` runs
NOSaic's own boot sequence for this board with NOSaic's CLI before the BDE
modules load: release the switch chip and the repeater from reset, program
the repeater, enable the cage transmitters, start the cooling loop. Building
and booting the image is in `platform/nosaic-broadcom/tools/sonic-boot/README.md`.

## Known gaps

- Not run on hardware yet.
- **Cold-boot time.** A power cut means firmware downloads into all 48 PHYs
  over the SCD's MDIO. NOSaic's datapath took 532 s; `sonic-start.sh` gives
  orchagent's create_switch 1200 s on this board.
- Fan RPM, PSU power-good and readings, and the system EEPROM are not
  reported (see `sonic_platform/`). Which presence bit is PSU1 and which
  PSU2 is not established.
- Transceivers (xcvrd) are skipped, as on the 3172TQ.
- The kernel BDE is used, as on the 3172TQ; NOSaic uses a userspace BDE with
  a `memmap` reservation, which this image does not pass.
