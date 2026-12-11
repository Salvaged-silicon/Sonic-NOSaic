# BCM84328 retimer tuning: capturing port 49's values, and what it implies

## The problem this solves

Port 49 (the first 40G QSFP cage, BCM logical port 49, DAC/CR4) would not
link under `libsai-nosaic`'s own SAI even after the CR4-vs-SR4 autoneg fix
(`sai_port.c`'s `nosaic_set_port_attribute`) was confirmed working correctly
on real hardware: the interface was correctly forced to CR4, speed/duplex/
autoneg were all set as intended, `bcm_port_enable_set` succeeded, and
`oper_status` still read DOWN after 60s of polling.

The remaining difference from a working link: `nosaic_phy_cage_tune()`
(`sai_port.c`) reads board-specific BCM84328 retimer register values from
`retimer_84328_<port>_<reg>` config.bcm properties and writes them into the
retimer's PMA vendor block. With none of those properties set for port 49,
the retimer was left at the part's power-up defaults. The code's own
comment assumed that was still "a working link, just an untuned one" — on
this hardware, for this cage, that assumption turned out to be wrong.

## Background: why this needs a live capture at all

There is no datasheet for the BCM84328's retimer tuning. The only way
`nosaic-switch` (the sibling, non-SONiC project driving the same silicon)
ever identified which registers matter was by diffing the PMA vendor block
under stock NX-OS (cage up) against the same block under NOSaic's own code
(cage up), with the SAME cable, and keeping only what differed. That
produced the three registers tracked here: `0xc80e`, `0xc876`, `0xc87c`
(see `nosaic-switch/platform/cisco-n3172tq/tools/mkretimer.sh`'s own header
comment for the full story, including two registers that were excluded
because they're read-only status that happens to converge once a link is
already up, not real tuning).

`mkretimer.sh` already existed and already tried this exact port (`xe48`
= logical 49) on `nosaic-switch`'s own production chassis (`n3172tq`,
*not* the spare used here) — and skipped it, because the link was down
under NX-OS at capture time on that box. That capture also found that
cages 65 and 69 (on that same chassis) came back with *identical* register
values despite having different lane maps, and reasoned informally that
one tune might be reused across the whole board rather than being
genuinely per-cage. That same tune was applied to cage 53 on 2026-12-09
without ever confirming it live, on that same reasoning — see that file's
own comment.

## This capture: port 49, on the spare chassis, link confirmed up

Before repeating that exercise, it was worth checking whether port 49
would link under stock NX-OS on *this* chassis (`n3172tq-spare`) with the
exact same physical DAC cabling used for all of libsai-nosaic's own
testing — nosaic-switch's own capture, remember, is from a different
chassis and tells us nothing directly about this cable/port pair. It
turned out to link fine: `show interface eth1/49` showed `up`, `40G`,
full-duplex, autoneg on, having flapped up within the prior 30 seconds
of NX-OS finishing its boot. The DAC cable and the far end are not the
problem — only the retimer tuning under our own code was missing.

### Procedure actually used

This environment only has console (telnet) access to NX-OS, not SSH or a
way to redirect a script's output to a local file the way `mkretimer.sh`
assumes (`sh mkretimer.sh > retimer.conf`). The underlying mechanism is
the same — NX-OS's own `/isan/bin/bcm-sdk-shell` diagnostic shell — but
driven by hand over the console instead of running the script:

```
switch# configure terminal
switch(config)# feature bash-shell
switch(config)# end
switch# run bash
bash-4.2$ echo "ps xe48" | sudo /isan/bin/bcm-sdk-shell
```

confirms link state first (the same check `mkretimer.sh` makes before
trusting any register read — tuning captured off a dark cage is not
tuning):

```
      xe48  up     40G  FD   SW  Yes    Block          None   FA    CR4  1518
```

then, one register at a time:

```
bash-4.2$ printf '%b' "phy xe48 0x01c80e\nphy xe48 0x01c876\nphy xe48 0x01c87c\n" \
    | sudo /isan/bin/bcm-sdk-shell
```

`phy <name> 0x01<reg>` prints one line per MMD; the value that matters is
the `DevAd 1(DEV_PMA_PMD)` line (DevAd 1 is the PMA/PMD device the retimer
tuning lives in — the other DevAd lines for these registers read back
`0xffff`, i.e. not implemented on that device, or `0x0000` for DEV_AN,
neither of which is the retimer).

### Result

| register | value |
|---|---|
| `0xc80e` | `0x0202` |
| `0xc876` | `0x0001` |
| `0xc87c` | `0xffb1` |

Captured into `config-capture/config.bcm` as:

```
retimer_84328_49_0xc80e=0x0202
retimer_84328_49_0xc876=0x0001
retimer_84328_49_0xc87c=0xffb1
```

## What this implies for the "universal tune" hypothesis

These values are **identical** to what `nosaic-switch`'s own capture found
for cages 65 and 69 — on the *other* physical chassis. That is now four
independent data points (two cages on one chassis, one cage now confirmed
live on a second, physically distinct chassis) all agreeing on the same
three register values, across different lane maps and different PCB trace
runs. That is much stronger evidence than the single-chassis, two-cage
observation `nosaic-switch` had when it decided to extrapolate the tune
onto cage 53 without a live capture: the pattern now looks like a property
of the BCM84328 part and this board design in general, not a per-cage or
even per-chassis fact that happens to coincide.

Practical implication for `nosaic-switch`: cages 49/57/61 on its own
`n3172tq` chassis, which `mkretimer.sh` was never able to capture live
(link down at the time, on that box), can now be tuned with meaningfully
higher confidence using this same `0x0202` / `0x0001` / `0xffb1` triple,
even without ever getting a live link on that chassis to confirm it
directly. That is a judgment call for whoever owns that box and that
config, not something this project should silently apply to
`nosaic-switch`'s own gitignored `retimer.conf` — but it is now a much
better-supported option than the single-pair-of-cages evidence that
motivated cage 53's un-verified tune.

## Reproducing this for the other five QSFP cages

The same procedure applies directly to cages 53, 57, 61, 65, 69 (NX-OS
names `xe52`, `xe56`, `xe60`, `xe64`, `xe68`) on this spare chassis,
whenever their own links happen to be up under stock NX-OS (not all are
cabled to an active far end right now). Check link state first with
`ps <name>` — do not trust a register read taken against a dark cage.

## Addendum, same day: the retimer tuning alone did not fix port 49 — and the
## "bad cable" theory below was wrong, retracted the same day

With `retimer_84328_49_*` applied as captured above, `libsai-nosaic`'s own
test (`SAI-PORT49-BRINGUP-RESULT`) still came back FAILED. At the time this
looked like real evidence of a physically unreliable DAC run: the far end
(`n3172tq`, running `nosd-td2`) also showed port 49 down via its own sysfs/
log state, matching a pre-existing lab note that front-panel 49/50 "do not
link" on that box. **That conclusion was wrong, and was corrected the same
day** after it was pointed out ("we had it working on stock nxos it's
not the cable") and asked for a direct comparison against `nosaic-switch`'s
own working code instead of a hardware-fault theory. See the "Root cause"
section below for what was actually missing — the far end's own state at
the time most likely just reflected the exact same class of bug on that
box's own config, not a bad cable.

## Root cause, found the same day: internal SerDes lane map, not the retimer

A new diagnostic (`nosaic_port_phy_dump()` in `sai_port.c`, modeled directly
on `nosaic-switch`'s own `nosaic_phy_dump()` in `datapath/td2/phy.c`) walked
every PMA/PCS/XS/AN register on port 49's *line side* (the external BCM84328
retimer, facing the DAC cable) on every poll of the bring-up test, and the
same registers were captured live off a confirmed-up NX-OS link on the same
cage for direct comparison. Every single one matched exactly, including the
clause-73 autonegotiation exchange with the far end:

| register | ours (failing) | NX-OS (linked) |
|---|---|---|
| `pma.sigdet` (vendor reg `0xc877`) | `0x001f` | `0x001f` |
| `pma.status1` (devad 1 reg `0x0001`) | `0x0004` | `0x0004` |
| cage enable (vendor reg `0xc8e4`) | `0x0cc4` | `0x0cc4` |
| `an.control` (devad 7 reg `0x00`) | `0x1000` | `0x1000` |
| `an.local_advertisement` (reg `0x10`) | `0x0001` | `0x0001` |
| `an.lp_base_page` (reg `0x13`) | `0x43c1` | `0x43c1` |

The last row is the one that matters: `an.lp_base_page` is the actual
clause-73 page *received from the far end*, not a locally-derived status
bit — a real, non-trivial, identical value here means port 49 genuinely
negotiated with the far end over the DAC cable, on our own code, same as
under NX-OS. There was never anything wrong with the cable, the far end, or
the retimer tuning.

The actual gap was one level up: OpenBCM's `_phy_84328_link_get()`
(`src/soc/phy/phy84328.c`) determines link status **entirely from the
internal PHY** — the ASIC-facing SerDes between the Trident II MAC and the
BCM84328 retimer (its own comment: "PCS from the internal PHY is used to
determine link"). None of the line-side registers above feed into that
decision at all. `config-capture/config.bcm` turned out to have **zero**
`xgxs_rx_lane_map_<port>` / `xgxs_tx_lane_map_<port>` properties for *any*
port — the internal SerDes lane order was completely unconfigured, so that
internal PCS never locked no matter how good the line side was.

Fixed by porting the real values from `nosaic-switch`'s own production
config (`platform/cisco-n3172tq/config/polarity.conf`) into
`config-capture/config.bcm`, for every port that file configures (not just
49 — this was missing chip-wide). `SAI-PORT49-BRINGUP-RESULT` went from
FAILED to **OK** immediately, with `oper_status` reading UP within two
2-second poll cycles — not a 60-second near-timeout squeak-through.

**Lesson for next time a "which side is broken" question comes up**:
proving the line side is byte-for-byte identical to a known-working
capture, all the way through a real exchanged AN page, is strong enough
evidence to stop suspecting the cable/far end and start suspecting
whatever consumes that line-side state on *our* side instead — in this
case, a config property that has nothing to do with the retimer at all.
