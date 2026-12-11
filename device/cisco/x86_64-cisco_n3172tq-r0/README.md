# x86_64-cisco_n3172tq-r0 — Cisco Nexus 3172TQ (Sonic-NOSaic)

Platform port for the Nexus 3172TQ: BCM56854 (Trident II), 48× 10GBASE-T
(BCM84848 PHYs) + 6× 40G QSFP+ (BCM84328 retimers). Driven by
`libsai-nosaic` (`platform/nosaic-broadcom/`), not Broadcom's binary SAI.
Hardware facts come from NOSaic's measurements of this board
(`nosaic-switch/platform/cisco-n3172tq/`: `board.yml`, `docs/hardware.md`,
`docs/todo.md`).

## Files

| File | What |
|---|---|
| `Nexus-3172TQ/port_config.ini` | 54 ports. Ethernet0-47 = Eth1/1-48 (one lane each, 10G); Ethernet48-68 step 4 = Eth1/49-54 (4 lanes, 40G). Index = front-panel number. Same lanes as the hand-written CONFIG_DB that runs on hardware; `sonic-cfggen -k Nexus-3172TQ` reproduces it exactly. |
| `Nexus-3172TQ/hwsku.json`, `platform.json` | Breakout: only `1x10G` and `1x40G` -- the modes that run on hardware. Cage breakout to 4×10G is unproven (and libsai-nosaic has no port create/remove). `platform.json` chassis lists what `sonic_platform` implements. |
| `Nexus-3172TQ/td2-n3172tq-48x10G+6x40G.config.bcm` | The SDK config libsai-nosaic boots with (= `platform/nosaic-broadcom/config-capture/config.bcm`, md5 `685b7a38…`). |
| `Nexus-3172TQ/sai.profile` | `SAI_INIT_CONFIG_FILE` → that config.bcm. libsai-nosaic reads it via syncd's `profile_get_value` (syncd `-p`), falling back to `./config.bcm`. |
| `sonic_platform/` | Chassis, 4 fan trays (1 fan each), 2 PSUs, 4 thermals, system EEPROM. |
| `pmon_daemon_control.json` | Skips xcvrd (no transceiver support, below), ledd, pcied, fancontrol. |
| `installer.conf` | Console ttyS0, 9600 baud. |

## How the board's peripherals are reached

Everything is on the PCH's i801 SMBus behind a PCA9548 mux at 0x70. The
board has no device tree or ACPI description, so
`platform/nosaic-broadcom/tools/sonic-userspace/platform-init.sh` creates
the devices:

| Mux channel | Address | Part | Driver |
|---|---|---|---|
| 0 | 0x58 | ADT7462: 4 temperatures + 4 fan tachs/PWMs | `adt7462` (module) |
| 0 | 0x52 | 24c512 Cisco IDPROM (system EEPROM) | `at24` (built in) |
| 2 | 0x5b | PSU2, PMBus | `pmbus` (module) |
| 3 | 0x5b | PSU1, PMBus | `pmbus` (module) |

The mux runs with `idle_state` = -2 (disconnect when idle). Without it the
adt7462 driver's detect() finds the chip through whichever channel was
left connected and binds it on the parent bus (`0-0058`). That happened on
hardware; see the CHECKLIST.

## What each part reports, and how far to trust it

- **Thermals**:
  - ADT7462 temp1-4: Fan-Ctrl (the chip's own die), Front-Left, Front-Right
    and Back.
  - The minor/major thresholds are the vendor SPROM's: 60/70, 56/70 and
    46/70; the die has none.
  - The ASIC die temperature isn't a pmon thermal: syncd owns the SDK.
    libsai-nosaic serves `SAI_SWITCH_ATTR_TEMP_LIST`, and orchagent's poller
    writes STATE_DB `ASIC_TEMPERATURE_INFO` (9 monitors).
- **Fans**:
  - Speed % is the PWM duty, because there's no maximum-RPM spec to divide
    by. The RPM is the driver's raw tach value (`fanN_input`).
  - Presence = turning (RPM > 0). The board has no presence line.
  - Direction is "N/A"; NX-OS gets it from somewhere not yet found.
  - The fans run at the firmware-default duty, 16/255 (~6%), since boot.
    `set_speed` clamps at 25% (NOSaic's floor). Nothing calls it, because
    there's no thermal policy (fancontrol skipped).
- **PSUs**:
  - Present = the pmbus driver bound. There's no presence or power-good
    line; power-good = input voltage > 0.
  - Output V and I are divided by 10. The generic pmbus driver reports this
    supply's vout and iout 10× high: 120 V and 174 A against a measured
    208 W, where 12.0 V × 17.4 A matches.
  - No serial: the FRU EEPROMs at 0x53 aren't created, because their size
    is unknown.
- **System EEPROM**:
  - The Cisco IDPROM is decoded (chassis record: model, serial, part
    number, revision, base MAC, MAC count) and presented as an ONIE TlvInfo
    image with a valid CRC. syseepromd, `show platform syseeprom` and
    `get_system_eeprom_info` then work unchanged.
  - The offsets were measured by NOSaic on one unit (unit A) and match
    this spare (unit B) exactly.

## Not supported, because the board's mechanism isn't known yet

- **QSFP presence, reset, LPMode and EEPROM.** The control lines are
  believed to be on three PCA9539 expanders (0x74/0x76 on channel 5, 0x75
  on channel 1), but their bit map is unknown, so they are never touched.
  No module EEPROM has been found on any mux channel. No `Sfp` objects;
  xcvrd is skipped.
- **Chassis and system LEDs.** They're behind the PLX PCI9030 local bus;
  the offsets are unknown.
- **QSFP port LEDs.** Unknown. The copper ports' LEDs are BCM84848 PHY
  registers, and libsai-nosaic drives them from linkscan, so no ledd is
  needed for those.
- **Watchdog, reboot cause, software power cycle.**
- **Fan airflow direction.**
