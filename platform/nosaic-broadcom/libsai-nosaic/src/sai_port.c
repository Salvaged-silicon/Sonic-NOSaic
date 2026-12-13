/* sai_port_api_t: get/set attribute round-trips against real, already
 * existing front-panel ports.
 *
 * create_port/remove_port are deliberately NOT hardware operations here:
 * on this fixed-port-model chip (confirmed by Phase 2/3 -- bcm_init()
 * brings up exactly the ports config.bcm's port map describes, nothing
 * else), there is no bcm_port_create() to call. What create_port actually
 * does is claim the next not-yet-claimed real front-panel port (lowest
 * BCM port number first) and give it a SAI object id -- which is what
 * SAI_PORT_ATTR_SPEED being MANDATORY_ON_CREATE is for: apply the
 * requested speed to that real port via bcm_port_speed_set() as part of
 * claiming it. remove_port releases the claim; it does not tear down the
 * port in hardware (nothing meaningful to tear down -- it is still a real
 * front-panel port either way).
 */
#include "sai_nosaic_internal.h"

#include <bcm/port.h>
#include <bcm/stat.h>
#include <bcm/error.h>
#include <soc/phyctrl.h>
#include <soc/cmic.h>
#include <soc/drv_prop.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Which kind of port this is, from the board's config.bcm, never from the
 * port number: the Nexus 3172TQ has six 40G cages at 49/53/57/61/65/69,
 * each behind a BCM84328 retimer, and the Arista 7050TX-64 has four at
 * 49/53/57/61 with no BCM84328 at all.
 *
 * A QSFP cage is a front-panel port whose portmap_<port> lane speed is 40G
 * or more ("77:40"). The subsidiary lanes of a cage ("78:10:i") are not
 * front-panel ports (sai_switch.c drops them), so they never count. */
static int nosaic_port_is_qsfp_cage(bcm_port_t p)
{
    int unit = g_nosaic_switch.bcm_unit;
    char *pm, *end;

    if (!BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, p)) {
        return 0;
    }
    pm = soc_property_port_get_str(unit, p, "portmap");
    if (pm == NULL || strtol(pm, &end, 10) <= 0 || *end != ':') {
        return 0;
    }
    return strtol(end + 1, NULL, 10) >= 40;
}

/* Does this cage have a BCM84328 retimer in front of it? Declared by the
 * board's phy_84328_<port>=1 lines (the Nexus 3172TQ). The cage-enable bit
 * and the tuning below are that part's, and mean nothing anywhere else. */
static int nosaic_port_has_84328(int unit, bcm_port_t p)
{
    return soc_property_port_get(unit, p, "phy_84328", 0) != 0;
}

/* Is this a 10GBASE-T port behind a BCM84848? The Nexus 3172TQ declares
 * phy_84848_<port>=1 for its 48 copper ports. The 7050TX-64 declares
 * phy_bus_i2c_<port>=1 instead, because its BCM84848s hang off the board
 * controller's MDIO bus rather than the switch chip's (see phybus.c). */
static int nosaic_port_is_copper_84848(bcm_port_t p)
{
    int unit = g_nosaic_switch.bcm_unit;

    if (nosaic_port_is_qsfp_cage(p)) {
        return 0;
    }
    return soc_property_port_get(unit, p, "phy_84848", 0) != 0 ||
           nosaic_phybus_port(unit, p);
}

/* Does config-capture/config.bcm mark this cage as DAC-wired? The chip
 * itself has no way to tell -- serdes_fiber_pref_<port> reads 1 for every
 * cage on this board regardless of actual cable type (confirmed in
 * config.bcm for both 49 and 53), so like nosaic-switch's own equivalent
 * (datapath/td2/sdk.c's qsfp_cr4_<port>), this is a hand-declared fact
 * about this board's physical cabling, not something read off the chip. */
static int nosaic_port_wants_cr4(int unit, bcm_port_t port)
{
    return soc_property_port_get(unit, port, "qsfp_cr4", 0) != 0;
}

/* Correct a 40G cage's interface mode before bringing it up. Ported from
 * nosaic-switch's datapath/td2/sdk.c fix: the chip defaults every 40G cage
 * to SR4 at attach regardless of what's actually cabled, and generic
 * bcm_port_speed_set() never corrects a cage that is already reporting
 * *some* 40G interface -- SR4 passes that check, so a DAC-wired cage
 * stays SR4 forever unless something explicitly asks for CR4 instead. */
static void nosaic_phy_cage_fix_interface(int unit, bcm_port_t port)
{
    bcm_port_if_t have_if;
    int rv;

    if (bcm_port_interface_get(unit, port, &have_if) != BCM_E_NONE) {
        printf("NOSAIC-DIAG: port %d: cannot read interface type\n", port);
        return;
    }
    if (nosaic_port_wants_cr4(unit, port)) {
        if (have_if != BCM_PORT_IF_CR4) {
            rv = bcm_port_interface_set(unit, port, BCM_PORT_IF_CR4);
            printf("NOSAIC-DIAG: port %d: interface %d -> CR4 (rv %d)\n",
                   port, have_if, rv);
        }
    } else if (have_if != BCM_PORT_IF_SR4 && have_if != BCM_PORT_IF_CR4) {
        rv = bcm_port_interface_set(unit, port, BCM_PORT_IF_SR4);
        printf("NOSAIC-DIAG: port %d: interface %d -> SR4 (rv %d)\n",
               port, have_if, rv);
    }
}

/* Take one 40G cage's BCM84328 retimer out of whatever state it powers up
 * in. Ported from nosaic-switch's datapath/td2/phy.c (nosaic_phy_cage_enable)
 * -- that project found, by diffing the retimer's PMA vendor block against
 * NX-OS (no datasheet exists for this part), that bit 15 of vendor register
 * 1.0xc8e4 is what actually brings the cage up: WITHOUT IT A CAGE LINKS
 * UNDER THE VENDOR'S OS AND NOT UNDER OURS, WITH EVERY OTHER REGISTER
 * IDENTICAL. Generic bcm_port_speed_set()/bcm_port_enable_set() never touch
 * it -- it's a vendor-firmware-owned register the SDK's own phy_84328_init()
 * doesn't know to set either. Read-modify-write, bit 15 only; the rest of
 * the register differs between cages and is not ours to invent.
 *
 * Also ported, the other half of the same nosaic-switch finding: this bit
 * is SR4/optical-specific, not a generic cage-on bit -- their live NX-OS
 * register capture showed it clear on a linked CR4 (DAC) cage and set on a
 * linked SR4 (fiber) one. Forcing it on a CR4 cage sets a bit the vendor
 * driver leaves clear for that mode, so skip it there; nothing else in
 * this function depends on interface type. */
#define NOSAIC_PHY_84328_CAGE_ENABLE_REG 0xc8e4
#define NOSAIC_PHY_84328_CAGE_ENABLE_BIT 0x8000

/* How the BCM84328 retimer is tuned for THIS board's PCB traces -- vendor-
 * derived per cage, exactly like the port map and SerDes polarity, and not
 * something this code is in a position to invent. Ported from
 * nosaic-switch's datapath/td2/phy.c (phy_cage_tune) and its
 * platform/cisco-n3172tq/tools/mkretimer.sh capture tool: each register is
 * read from a `retimer_84328_<port>_<reg>` config.bcm property, captured
 * live off this exact board's own stock NX-OS with the cage up (dump the
 * PMA vendor block under NX-OS, dump it under us, diff, keep only what
 * still differs). A cage with no properties set is left at the part's
 * power-up defaults -- a working link, just an untuned one -- rather than
 * guessing at a value borrowed from a different cage. */
static void nosaic_phy_cage_tune(int unit, bcm_port_t port, uint16 addr)
{
    static const uint16 regs[] = { 0xc80e, 0xc876, 0xc87c };
    size_t k;
    int n = 0;

    for (k = 0; k < sizeof(regs) / sizeof(regs[0]); k++) {
        char key[48];
        const char *val;
        uint16 want, back = 0;

        snprintf(key, sizeof(key), "retimer_84328_%d_%#06x", port, regs[k]);
        val = soc_property_get_str(unit, key);
        if (val == NULL) {
            continue;
        }
        want = (uint16)strtoul(val, NULL, 0);
        if (soc_miimc45_write(unit, addr, 1, regs[k], want) < 0) {
            printf("NOSAIC-DIAG: port %d: retimer %#06x would not take %#06x\n",
                   port, regs[k], want);
            continue;
        }
        if (soc_miimc45_read(unit, addr, 1, regs[k], &back) >= 0 && back != want) {
            printf("NOSAIC-DIAG: port %d: retimer %#06x kept %#06x, not the "
                   "%#06x asked for\n", port, regs[k], back, want);
            continue;
        }
        n++;
    }
    if (n > 0) {
        printf("NOSAIC-DIAG: port %d: retimer tuned, %d register(s) from the "
               "board's own values\n", port, n);
    }
}

static void nosaic_phy_cage_enable(int unit, bcm_port_t port)
{
    uint16 addr = 0, v = 0;
    bcm_port_if_t iface;

    if (!nosaic_port_has_84328(unit, port)) {
        return; /* no BCM84328 in front of this cage (the 7050TX-64) */
    }
    if (soc_phy_cfg_addr_get(unit, port, 0, &addr) < 0 || addr == 0) {
        printf("NOSAIC-DIAG: port %d: no MDIO address for the retimer; "
               "cage will not link\n", port);
        return;
    }
    if (bcm_port_interface_get(unit, port, &iface) == BCM_E_NONE &&
        iface == BCM_PORT_IF_CR4) {
        nosaic_phy_cage_tune(unit, port, addr);
        return;
    }
    if (soc_miimc45_read(unit, addr, 1, NOSAIC_PHY_84328_CAGE_ENABLE_REG, &v) < 0) {
        printf("NOSAIC-DIAG: port %d: cannot read the cage enable register; "
               "cage will not link\n", port);
        return;
    }
    if ((v & NOSAIC_PHY_84328_CAGE_ENABLE_BIT) != 0) {
        nosaic_phy_cage_tune(unit, port, addr);
        return; /* already on: tune and go */
    }
    if (soc_miimc45_write(unit, addr, 1, NOSAIC_PHY_84328_CAGE_ENABLE_REG,
                          (uint16)(v | NOSAIC_PHY_84328_CAGE_ENABLE_BIT)) < 0) {
        printf("NOSAIC-DIAG: port %d: cage enable write refused; cage will "
               "not link\n", port);
        return;
    }
    if (soc_miimc45_read(unit, addr, 1, NOSAIC_PHY_84328_CAGE_ENABLE_REG, &v) < 0 ||
        (v & NOSAIC_PHY_84328_CAGE_ENABLE_BIT) == 0) {
        printf("NOSAIC-DIAG: port %d: cage enable did not stick (%#06x); "
               "cage will not link\n", port, v);
        return;
    }
    printf("NOSAIC-DIAG: port %d: retimer cage enable bit set\n", port);
    nosaic_phy_cage_tune(unit, port, addr);
}

/* Diagnostic only: walk the same signal chain nosaic-switch's own
 * nosaic_phy_dump() reads (datapath/td2/phy.c), straight off the MDIO bus
 * by address rather than through the SDK's driver, so it answers even for
 * a subsidiary lane bound to the Null driver. PMA signal detect, PMA
 * status, PCS block lock/lane align, XS lane sync -- in the order a link
 * failure actually walks: does light arrive, does the PMD lock, do the
 * PCS lanes block-lock and align, does the system side sync to the ASIC.
 * Also reads 0xc877, the vendor register nosaic-switch found holds the
 * REAL per-lane signal detect regardless of what the standard, reportable
 * 1.10 register says -- their own history is that 1.10 can read "no
 * light" on a link that is actually up, so 0xc877 is the one to trust
 * when the two disagree. Not something this SAI exposes through the SAI
 * API; it exists to answer "where, in the chain, is this failing" while
 * port 49 is under investigation. */
static void nosaic_port_phy_dump(int unit, bcm_port_t port)
{
    uint16 addr = 0;
    uint16 v;
    int rv;

    if (soc_phy_cfg_addr_get(unit, port, 0, &addr) < 0 || addr == 0) {
        printf("NOSAIC-DIAG: port %d: phy dump: no MDIO address\n", port);
        return;
    }

#define NOSAIC_PHY_DUMP_REG(devad, reg, name) \
    do { \
        v = 0; \
        rv = soc_miimc45_read(unit, addr, (devad), (reg), &v); \
        if (rv < 0) { \
            printf("NOSAIC-DIAG: port %d: phy %s (devad %d reg %#06x): " \
                   "read failed\n", port, (name), (devad), (reg)); \
        } else { \
            printf("NOSAIC-DIAG: port %d: phy %s (devad %d reg %#06x) = " \
                   "%#06x\n", port, (name), (devad), (reg), v); \
        } \
    } while (0)

    NOSAIC_PHY_DUMP_REG(1, 0x0001, "pma.status1");
    NOSAIC_PHY_DUMP_REG(1, 0x000a, "pma.sigdet (reported)");
    NOSAIC_PHY_DUMP_REG(1, 0xc877, "pma.sigdet (real, vendor reg)");
    NOSAIC_PHY_DUMP_REG(1, 0x0008, "pma.status2");
    NOSAIC_PHY_DUMP_REG(1, 0xc8e4, "cage enable (vendor reg)");
    NOSAIC_PHY_DUMP_REG(3, 0x0001, "pcs.status1");
    NOSAIC_PHY_DUMP_REG(3, 0x0020, "pcs.baser.stat1 (bit0 block lock)");
    NOSAIC_PHY_DUMP_REG(3, 0x0021, "pcs.baser.stat2");
    NOSAIC_PHY_DUMP_REG(3, 0x0032, "pcs.lane.align (bits0-3 lock, bit12 align)");
    NOSAIC_PHY_DUMP_REG(4, 0x0001, "xs.status1");
    NOSAIC_PHY_DUMP_REG(4, 0x0018, "xs.lane.sync (bits0-3 sync, bit12 align)");
    /* DevAd 7 (DEV_AN): added after comparing against a live NX-OS capture
     * on this exact cage, confirmed linked -- NX-OS read 0x00ad here
     * (bit 5 = AN complete), the one signal this dump did not check yet.
     * CR4 is a clause-73 autonegotiated PMD; PMA signal detect alone
     * (checked above) does not mean autoneg itself ever finished. */
    NOSAIC_PHY_DUMP_REG(7, 0x0001, "an.status1 (bit5 AN complete)");
    /* Corrected after checking OpenBCM's own phy84328.h: clause-45/73 AN
     * registers are NOT at the classic clause-22 MII offsets (reg 5 = LP
     * base page there). PHY84328_DEV7_AN_ADVERTISEMENT_1_REGISTER = 0x10
     * (what WE broadcast) and PHY84328_DEV7_AN_LP_BASE_PAGE_ABILITY_1_REG
     * = 0x13 (what the far end sent back) -- the earlier reg 0x0005 read
     * was neither of those, just an undefined register on this MMD. */
    NOSAIC_PHY_DUMP_REG(7, 0x0000, "an.control");
    NOSAIC_PHY_DUMP_REG(7, 0x0010, "an.local_advertisement");
    NOSAIC_PHY_DUMP_REG(7, 0x0013, "an.lp_base_page (link partner ability)");

#undef NOSAIC_PHY_DUMP_REG
}

static sai_status_t bcm_port_from_oid(sai_object_id_t oid, bcm_port_t *port)
{
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    *port = (bcm_port_t)NOSAIC_OID_HANDLE(oid);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_port(
        sai_object_id_t *port_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    bcm_port_t p;
    int have_speed = 0;
    uint32_t speed = 0;
    uint32_t i;
    int rv;

    (void)switch_id;
    if (port_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }

    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_PORT_ATTR_SPEED) {
            have_speed = 1;
            speed = attr_list[i].value.u32;
        }
    }
    if (!have_speed) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
        if (BCM_PBMP_MEMBER(g_nosaic_switch.claimed_ports, p)) {
            continue;
        }
        rv = bcm_port_speed_set(g_nosaic_switch.bcm_unit, p, (int)speed);
        if (BCM_FAILURE(rv)) {
            return SAI_STATUS_FAILURE;
        }
        BCM_PBMP_PORT_ADD(g_nosaic_switch.claimed_ports, p);
        *port_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p);
        return SAI_STATUS_SUCCESS;
    }
    return SAI_STATUS_TABLE_FULL; /* every real front-panel port is claimed */
}

static sai_status_t nosaic_remove_port(
        sai_object_id_t port_id)
{
    bcm_port_t p;
    sai_status_t status = bcm_port_from_oid(port_id, &p);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    if (!BCM_PBMP_MEMBER(g_nosaic_switch.claimed_ports, p)) {
        return SAI_STATUS_FAILURE;
    }
    BCM_PBMP_PORT_REMOVE(g_nosaic_switch.claimed_ports, p);
    return SAI_STATUS_SUCCESS;
}

/* Per-port bring-up that has to be settled before the port is enabled:
 * duplex/autoneg/retimer for the QSFP cages, autoneg for the 10GBASE-T
 * copper ports. It used to run only from SAI_PORT_ATTR_SPEED set, but
 * orchagent only sets speed when it differs from what it reads back --
 * and bcm_init() leaves every port at its config.bcm speed, so on
 * hardware the four copper ports' and all six cages' bring-up never ran
 * (2026-12-10). Now it runs after every speed change and, if it hasn't
 * since the last one, right before admin-up. */
#define NOSAIC_MAX_BCM_PORT 256 /* plain constant: SOC_MAX_NUM_PORTS depends on SDK build defines (see SOC_INFO note) */
static unsigned char g_port_bringup_done[NOSAIC_MAX_BCM_PORT];

/* Front-panel LEDs for the 48 copper ports, which live on the BCM84848
 * PHYs and nowhere else. Ported from nosaic-switch's datapath/td2/phy.c
 * (phy_led_set and the LED setup in nosaic_phy_bind):
 *
 *   - PHY register 1.0xa83b holds five 3-bit mode fields: 0 dark, 2 lit,
 *     4 "the PHY's firmware drives it". NX-OS holds the fields at 4 and
 *     lets its firmware flip field 0 to 2 on link (0x4924 down, 0x4922
 *     up). Our PHY firmware never writes the register, so the field that
 *     should follow link never moves: we have to write it ourselves.
 *   - 1.0xa82c / 0xa82f / 0xa835 are held at 0x0020, as the vendor does.
 *   - LIT MEANS LINK AND A REAL SPEED, NOT JUST LINK. With the driver bound,
 *     every copper port on this board can report "Link Up with Speed 0M"
 *     with no cable in. Gating on link alone would light all 48.
 *
 * Writes go through soc_phyctrl_reg_write, the bound external driver's own
 * accessor. One MDIO write per state change; nothing is polled. */
#define NOSAIC_84848_LED_CTRL     0xa83b
#define NOSAIC_84848_LED_LIT      0x4922
#define NOSAIC_84848_LED_DARK     0x4924
#define NOSAIC_84848_LED_MODE_VAL 0x0020
#define NOSAIC_PHY_C45_ADDR(_devad, _reg) \
    ((((uint32)(_devad) & 0x3f) << 16) | ((uint32)(_reg) & 0xffff))

/* 0 = not set up, 1 = dark, 2 = lit */
static unsigned char g_copper_led[NOSAIC_MAX_BCM_PORT];

static void nosaic_copper_led_write(int unit, bcm_port_t p, int lit)
{
    int rv = soc_phyctrl_reg_write(unit, p, 0,
                                   NOSAIC_PHY_C45_ADDR(1, NOSAIC_84848_LED_CTRL),
                                   lit ? NOSAIC_84848_LED_LIT : NOSAIC_84848_LED_DARK);
    if (rv < 0) {
        printf("NOSAIC-DIAG: port %d LED write failed rv=%d; its front-panel "
               "light will not follow link\n", p, rv);
        return;
    }
    g_copper_led[p] = lit ? 2 : 1;
}

static void nosaic_copper_led_init(int unit, bcm_port_t p)
{
    static const uint32 mode_regs[] = { 0xa82c, 0xa82f, 0xa835 };
    size_t i;
    uint32 v = 0;

    if (p < 0 || p >= NOSAIC_MAX_BCM_PORT || g_copper_led[p] != 0) {
        return;
    }
    for (i = 0; i < sizeof(mode_regs) / sizeof(mode_regs[0]); i++) {
        (void)soc_phyctrl_reg_write(unit, p, 0,
                                    NOSAIC_PHY_C45_ADDR(1, mode_regs[i]),
                                    NOSAIC_84848_LED_MODE_VAL);
    }
    nosaic_copper_led_write(unit, p, 0);
    /* A write that reaches nothing still reports success (NOSaic's first
     * version lit nothing that way), so read one back. */
    if (soc_phyctrl_reg_read(unit, p, 0,
                             NOSAIC_PHY_C45_ADDR(1, NOSAIC_84848_LED_CTRL), &v) < 0) {
        printf("NOSAIC-DIAG: port %d LED control not readable\n", p);
    } else if ((v & 0xffff) != NOSAIC_84848_LED_DARK) {
        printf("NOSAIC-DIAG: port %d LED control reads %#06x after the dark "
               "write (expected %#06x)\n", p, v & 0xffff, NOSAIC_84848_LED_DARK);
    }
    /* The port may already have link by the time this runs. */
    nosaic_port_led_update(unit, p);
}

/* Is this a real link: up with a negotiated speed? Copper ports can report
 * up with speed 0 when nothing is plugged in (see above); every other port
 * means what its link status says. */
int nosaic_port_link_is_real(int unit, bcm_port_t p)
{
    int link = BCM_PORT_LINK_STATUS_DOWN, speed = 0;

    if (BCM_FAILURE(bcm_port_link_status_get(unit, p, &link)) ||
        link != BCM_PORT_LINK_STATUS_UP) {
        return 0;
    }
    if (!nosaic_port_is_copper_84848(p)) {
        return 1;
    }
    return BCM_SUCCESS(bcm_port_speed_get(unit, p, &speed)) && speed > 0;
}

/* Called from the linkscan callback on every link event. */
void nosaic_port_led_update(int unit, bcm_port_t p)
{
    int lit;

    if (!nosaic_port_is_copper_84848(p) || p >= NOSAIC_MAX_BCM_PORT ||
        g_copper_led[p] == 0) {
        return;
    }
    lit = nosaic_port_link_is_real(unit, p);
    if ((lit ? 2 : 1) != g_copper_led[p]) {
        uint32 v = 0;
        nosaic_copper_led_write(unit, p, lit);
        /* One line per link transition; the read-back shows the write
         * reached the PHY. */
        (void)soc_phyctrl_reg_read(unit, p, 0,
                                   NOSAIC_PHY_C45_ADDR(1, NOSAIC_84848_LED_CTRL), &v);
        printf("NOSAIC-DIAG: port %d LED %s (0x%04x)\n", p,
               lit ? "lit" : "dark", v & 0xffff);
    }
}

static void nosaic_port_bringup(bcm_port_t p)
{
    if (nosaic_port_is_qsfp_cage(p)) {
        int dup_rv = bcm_port_duplex_set(g_nosaic_switch.bcm_unit, p,
                                          BCM_PORT_DUPLEX_FULL);
        if (BCM_FAILURE(dup_rv)) {
            printf("NOSAIC-DIAG: bcm_port_duplex_set(port=%d, FULL) failed "
                   "rv=%d (%s)\n", p, dup_rv, bcm_errmsg(dup_rv));
        }
        /* Ported from nosaic-switch's own bring_up_40g: SR4/AOC and
         * CR4 want OPPOSITE autoneg settings, not the same one. An
         * SR4/AOC optic does not negotiate, so a port left negotiating
         * transmits autoneg pages at a neighbour that is not listening
         * for them -- autoneg off is right there. A CR4 DAC is the
         * opposite case: 40GBASE-CR4 is a clause-73 PMD, and the
         * BCM84328's own driver treats "CR4 with autoneg off" as a
         * distinct forced mode (XLAUI_DFE), not CR4 without
         * negotiation. Forcing autoneg off on a CR4 cage silently
         * drops it into that forced mode regardless of what the far
         * end is actually running. */
        int want_an = nosaic_port_wants_cr4(g_nosaic_switch.bcm_unit, p) ? 1 : 0;
        int an_rv = bcm_port_autoneg_set(g_nosaic_switch.bcm_unit, p, want_an);
        if (BCM_FAILURE(an_rv)) {
            printf("NOSAIC-DIAG: bcm_port_autoneg_set(port=%d, %d) failed "
                   "rv=%d (%s)\n", p, want_an, an_rv, bcm_errmsg(an_rv));
        }
        /* Retimer enable, last, once speed/duplex/autoneg/interface are
         * settled -- see nosaic_phy_cage_enable's own comment above. */
        nosaic_phy_cage_enable(g_nosaic_switch.bcm_unit, p);
    } else if (nosaic_port_is_copper_84848(p)) {
        /* nosaic-switch's own datapath/td2/phy.c, verbatim finding:
         * "10GBASE-T has no way to bring a link up without [autoneg]
         * -- a port left with autoneg off is a port that will never
         * link, to anything, for ever, and it presents as a dead
         * cable: no carrier, no speed, no error". Confirmed the same
         * way they did: all four of this board's copper ports (7, 17,
         * 27, 37) stayed down with every other call succeeding until
         * this was added, then came up within 20s against a real
         * NOSaic-driven link partner. */
        int an_rv = bcm_port_autoneg_set(g_nosaic_switch.bcm_unit, p, 1);
        if (BCM_FAILURE(an_rv)) {
            printf("NOSAIC-DIAG: bcm_port_autoneg_set(port=%d, 1) failed "
                   "rv=%d (%s)\n", p, an_rv, bcm_errmsg(an_rv));
        }
        nosaic_copper_led_init(g_nosaic_switch.bcm_unit, p);
    }
    if (p >= 0 && p < NOSAIC_MAX_BCM_PORT) {
        g_port_bringup_done[p] = 1;
    }
}

static sai_status_t nosaic_set_port_attribute(
        sai_object_id_t port_id,
        const sai_attribute_t *attr)
{
    bcm_port_t p;
    int rv;
    sai_status_t status = bcm_port_from_oid(port_id, &p);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    {
        sai_attribute_t a = *attr;
        if (nosaic_qos_port_attr(1, p, &a, &status)) {
            return status; /* QoS attributes: sai_qos.c */
        }
    }

    switch (attr->id) {
    case SAI_PORT_ATTR_ADMIN_STATE:
        if (attr->value.booldata && p >= 0 && p < NOSAIC_MAX_BCM_PORT &&
            !g_port_bringup_done[p]) {
            if (nosaic_port_is_qsfp_cage(p)) {
                nosaic_phy_cage_fix_interface(g_nosaic_switch.bcm_unit, p);
            }
            nosaic_port_bringup(p);
        }
        rv = bcm_port_enable_set(g_nosaic_switch.bcm_unit, p,
                                  attr->value.booldata ? 1 : 0);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: bcm_port_enable_set(port=%d, %d) failed "
                   "rv=%d (%s)\n", p, attr->value.booldata ? 1 : 0, rv,
                   bcm_errmsg(rv));
        }
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_PORT_ATTR_SPEED:
        /* Ported from nosaic-switch's own QSFP bring-up (datapath/td2/sdk.c,
         * bring_up_40g), same order they use: interface, then speed, then
         * duplex, then autoneg off, then the retimer -- all of it settled
         * BEFORE bcm_port_enable_set, not corrected afterward, because "the
         * interface type has to be right as the port comes up". */
        if (nosaic_port_is_qsfp_cage(p)) {
            nosaic_phy_cage_fix_interface(g_nosaic_switch.bcm_unit, p);
        }
        rv = bcm_port_speed_set(g_nosaic_switch.bcm_unit, p,
                                 (int)attr->value.u32);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: bcm_port_speed_set(port=%d, %u) failed "
                   "rv=%d (%s)\n", p, attr->value.u32, rv, bcm_errmsg(rv));
        } else {
            nosaic_port_bringup(p);
        }
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_PORT_ATTR_MTU:
        /* SAI MTU is the max frame size (orchagent adds the 22-byte L2
         * overhead itself), which is what bcm_port_frame_max_set takes. */
        rv = bcm_port_frame_max_set(g_nosaic_switch.bcm_unit, p,
                                     (int)attr->value.u32);
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_PORT_ATTR_PORT_VLAN_ID:
        /* The PVID: the VLAN untagged (and priority-tagged) frames
         * arriving on this port are classified into. orchagent sets it
         * when the port becomes an untagged VLAN member, and back to 1
         * when it leaves. */
        rv = bcm_port_untagged_vlan_set(g_nosaic_switch.bcm_unit, p,
                                         (bcm_vlan_t)attr->value.u16);
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_PORT_ATTR_INGRESS_ACL:
        return nosaic_acl_port_bind(p, attr->value.oid);
    case SAI_PORT_ATTR_EGRESS_ACL:
        /* Ingress ACLs only (sai_acl.c). */
        return attr->value.oid == SAI_NULL_OBJECT_ID ? SAI_STATUS_SUCCESS
                                                     : SAI_STATUS_NOT_SUPPORTED;
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_port_attribute(
        sai_object_id_t port_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_port_t p;
    uint32_t i;
    int rv, ival;
    sai_status_t status = bcm_port_from_oid(port_id, &p);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    for (i = 0; i < attr_count; i++) {
        if (nosaic_qos_port_attr(0, p, &attr_list[i], &status)) {
            if (status != SAI_STATUS_SUCCESS) {
                return status; /* QoS attributes: sai_qos.c */
            }
            continue;
        }
        switch (attr_list[i].id) {
        case SAI_PORT_ATTR_ADMIN_STATE:
            rv = bcm_port_enable_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.booldata = ival ? true : false;
            break;
        case SAI_PORT_ATTR_SPEED:
            rv = bcm_port_speed_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.u32 = (uint32_t)ival;
            break;
        case SAI_PORT_ATTR_OPER_STATUS:
            rv = bcm_port_link_status_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            {
                /* Copper on the board controller's PHY bus: link with a
                 * real speed, not the SDK's link (see phybus.c). */
                int real = nosaic_phybus_link_real(p);
                if (real >= 0) {
                    ival = real ? BCM_PORT_LINK_STATUS_UP
                                : BCM_PORT_LINK_STATUS_DOWN;
                }
            }
            attr_list[i].value.s32 =
                (ival == BCM_PORT_LINK_STATUS_UP) ? SAI_PORT_OPER_STATUS_UP
                                                   : SAI_PORT_OPER_STATUS_DOWN;
            /* Diagnostic only, port 49 under investigation: a dump on
             * every poll of this one port's test gives a timeline of the
             * signal chain across the whole bring-up window, not just one
             * snapshot. See nosaic_port_phy_dump's own comment. */
            {
                /* Now opt-in (NOSAIC_PHY_DUMP_PORT=<bcm port>): orchagent
                 * polls OPER_STATUS for every port, and port 49's issue
                 * is resolved (xgxs lane map). */
                const char *dp = getenv("NOSAIC_PHY_DUMP_PORT");
                if (dp != NULL && atoi(dp) == p) {
                    nosaic_port_phy_dump(g_nosaic_switch.bcm_unit, p);
                }
            }
            break;
        case SAI_PORT_ATTR_OPER_SPEED:
            /* Negotiated speed once linked; bcm_port_speed_get reports the
             * resolved speed on this SDK, 0 is fine while down. */
            rv = bcm_port_link_status_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            if (ival != BCM_PORT_LINK_STATUS_UP) {
                attr_list[i].value.u32 = 0;
                break;
            }
            rv = bcm_port_speed_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.u32 = (uint32_t)ival;
            break;
        case SAI_PORT_ATTR_MTU:
            rv = bcm_port_frame_max_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.u32 = (uint32_t)ival;
            break;
        case SAI_PORT_ATTR_PORT_VLAN_ID: {
            bcm_vlan_t vid = 0;
            rv = bcm_port_untagged_vlan_get(g_nosaic_switch.bcm_unit, p, &vid);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.u16 = vid;
            break;
        }
        case SAI_PORT_ATTR_INGRESS_ACL:
            attr_list[i].value.oid = nosaic_acl_port_bound(p);
            break;
        case SAI_PORT_ATTR_EGRESS_ACL:
            attr_list[i].value.oid = SAI_NULL_OBJECT_ID;
            break;
        case SAI_PORT_ATTR_AUTO_NEG_MODE:
            rv = bcm_port_autoneg_get(g_nosaic_switch.bcm_unit, p, &ival);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.booldata = ival ? true : false;
            break;
        case SAI_PORT_ATTR_SUPPORTED_SPEED: {
            /* What this board's PHYs actually run: the BCM84848 copper
             * ports do 1G/10G (100M too, but SONiC has no use for it), the
             * cages 40G only (no breakout support here). */
            static const uint32_t copper[] = { 1000, 10000 };
            static const uint32_t cage[] = { 40000 };
            const uint32_t *sp = nosaic_port_is_qsfp_cage(p) ? cage : copper;
            uint32_t n = nosaic_port_is_qsfp_cage(p) ? 1 : 2, k;
            if (attr_list[i].value.u32list.count < n) {
                attr_list[i].value.u32list.count = n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (k = 0; k < n; k++) {
                attr_list[i].value.u32list.list[k] = sp[k];
            }
            attr_list[i].value.u32list.count = n;
            break;
        }
        case SAI_PORT_ATTR_HW_LANE_LIST: {
            /* syncd's SaiSwitch constructor requires this for every port
             * (lane map check) and refuses to start the switch without it.
             * Read config.bcm's "portmap_<port>=<phy>:<speed>[:i]" the same
             * way trident2.c does, not SOC_INFO(): that struct's layout
             * depends on SDK build defines this library does not share,
             * and reading it from here returned garbage on real hardware. */
            char *pm = soc_property_port_get_str(g_nosaic_switch.bcm_unit,
                                                 p, "portmap");
            char *end;
            long phy, speed;
            int n;
            uint32_t l;
            if (pm == NULL) {
                return SAI_STATUS_INVALID_OBJECT_ID;
            }
            phy = strtol(pm, &end, 10);
            if (end == pm || *end != ':' || phy <= 0) {
                return SAI_STATUS_INVALID_OBJECT_ID;
            }
            speed = strtol(end + 1, NULL, 10);
            n = (speed >= 40) ? 4 : (speed >= 20 ? 2 : 1);
            if (attr_list[i].value.u32list.count < (uint32_t)n) {
                attr_list[i].value.u32list.count = (uint32_t)n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (l = 0; l < (uint32_t)n; l++) {
                attr_list[i].value.u32list.list[l] = (uint32_t)phy + l;
            }
            attr_list[i].value.u32list.count = (uint32_t)n;
            break;
        }
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* Port counters: SAI port stat -> the chip's own SNMP-style MIB counter,
 * read with bcm_stat_get (the SDK's counter thread accumulates them to
 * 64 bits). A stat not in this table isn't counted by this library: asking
 * for it fails the whole call with NOT_SUPPORTED, which is how syncd
 * probes which counters to poll. sai_query_stats_capability (sai_entry.c)
 * reports this same list. */
static const struct {
    sai_port_stat_t sai;
    bcm_stat_val_t bcm;
} g_port_stat_map[] = {
    {SAI_PORT_STAT_IF_IN_OCTETS,               snmpIfInOctets},
    {SAI_PORT_STAT_IF_IN_UCAST_PKTS,           snmpIfInUcastPkts},
    {SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS,       snmpIfInNUcastPkts},
    {SAI_PORT_STAT_IF_IN_DISCARDS,             snmpIfInDiscards},
    {SAI_PORT_STAT_IF_IN_ERRORS,               snmpIfInErrors},
    {SAI_PORT_STAT_IF_IN_UNKNOWN_PROTOS,       snmpIfInUnknownProtos},
    {SAI_PORT_STAT_IF_IN_BROADCAST_PKTS,       snmpIfInBroadcastPkts},
    {SAI_PORT_STAT_IF_IN_MULTICAST_PKTS,       snmpIfInMulticastPkts},
    {SAI_PORT_STAT_IF_OUT_OCTETS,              snmpIfOutOctets},
    {SAI_PORT_STAT_IF_OUT_UCAST_PKTS,          snmpIfOutUcastPkts},
    {SAI_PORT_STAT_IF_OUT_NON_UCAST_PKTS,      snmpIfOutNUcastPkts},
    {SAI_PORT_STAT_IF_OUT_DISCARDS,            snmpIfOutDiscards},
    {SAI_PORT_STAT_IF_OUT_ERRORS,              snmpIfOutErrors},
    {SAI_PORT_STAT_IF_OUT_QLEN,                snmpIfOutQLen},
    {SAI_PORT_STAT_IF_OUT_BROADCAST_PKTS,      snmpIfOutBroadcastPkts},
    {SAI_PORT_STAT_IF_OUT_MULTICAST_PKTS,      snmpIfOutMulticastPkts},
    {SAI_PORT_STAT_ETHER_STATS_DROP_EVENTS,    snmpEtherStatsDropEvents},
    {SAI_PORT_STAT_ETHER_STATS_MULTICAST_PKTS, snmpEtherStatsMulticastPkts},
    {SAI_PORT_STAT_ETHER_STATS_BROADCAST_PKTS, snmpEtherStatsBroadcastPkts},
    {SAI_PORT_STAT_ETHER_STATS_UNDERSIZE_PKTS, snmpEtherStatsUndersizePkts},
    {SAI_PORT_STAT_ETHER_STATS_FRAGMENTS,      snmpEtherStatsFragments},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_64_OCTETS,        snmpEtherStatsPkts64Octets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_65_TO_127_OCTETS,  snmpEtherStatsPkts65to127Octets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_128_TO_255_OCTETS, snmpEtherStatsPkts128to255Octets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_256_TO_511_OCTETS, snmpEtherStatsPkts256to511Octets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_512_TO_1023_OCTETS, snmpEtherStatsPkts512to1023Octets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS_1024_TO_1518_OCTETS, snmpEtherStatsPkts1024to1518Octets},
    {SAI_PORT_STAT_ETHER_STATS_OVERSIZE_PKTS,  snmpEtherStatsOversizePkts},
    {SAI_PORT_STAT_ETHER_STATS_JABBERS,        snmpEtherStatsJabbers},
    {SAI_PORT_STAT_ETHER_STATS_OCTETS,         snmpEtherStatsOctets},
    {SAI_PORT_STAT_ETHER_STATS_PKTS,           snmpEtherStatsPkts},
    {SAI_PORT_STAT_ETHER_STATS_COLLISIONS,     snmpEtherStatsCollisions},
    {SAI_PORT_STAT_ETHER_STATS_CRC_ALIGN_ERRORS, snmpEtherStatsCRCAlignErrors},
    {SAI_PORT_STAT_ETHER_STATS_TX_NO_ERRORS,   snmpEtherStatsTXNoErrors},
    {SAI_PORT_STAT_ETHER_STATS_RX_NO_ERRORS,   snmpEtherStatsRXNoErrors},
    {SAI_PORT_STAT_IP_IN_RECEIVES,             snmpIpInReceives},
    {SAI_PORT_STAT_PAUSE_RX_PKTS,              snmpDot3InPauseFrames},
    {SAI_PORT_STAT_PAUSE_TX_PKTS,              snmpDot3OutPauseFrames},
};
#define NOSAIC_PORT_STAT_COUNT ((uint32_t)(sizeof(g_port_stat_map) / sizeof(g_port_stat_map[0])))

static int nosaic_port_stat_lookup(sai_stat_id_t id, bcm_stat_val_t *out)
{
    uint32_t i;
    for (i = 0; i < NOSAIC_PORT_STAT_COUNT; i++) {
        if ((sai_stat_id_t)g_port_stat_map[i].sai == id) {
            *out = g_port_stat_map[i].bcm;
            return 0;
        }
    }
    return -1;
}

sai_status_t nosaic_port_stats_capability(sai_stat_capability_list_t *list)
{
    uint32_t i;
    if (list == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (list->count < NOSAIC_PORT_STAT_COUNT || list->list == NULL) {
        list->count = NOSAIC_PORT_STAT_COUNT;
        return SAI_STATUS_BUFFER_OVERFLOW;
    }
    for (i = 0; i < NOSAIC_PORT_STAT_COUNT; i++) {
        list->list[i].stat_enum = g_port_stat_map[i].sai;
        list->list[i].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
    }
    list->count = NOSAIC_PORT_STAT_COUNT;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_port_stats_op(sai_object_id_t port_id,
        uint32_t number_of_counters, const sai_stat_id_t *counter_ids,
        sai_stats_mode_t mode, uint64_t *counters)
{
    bcm_port_t port;
    bcm_stat_val_t v;
    uint32_t i;
    int rv;

    if (NOSAIC_OID_TYPE(port_id) != SAI_OBJECT_TYPE_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    if (number_of_counters > 0 && counter_ids == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    port = (bcm_port_t)NOSAIC_OID_HANDLE(port_id);
    for (i = 0; i < number_of_counters; i++) {
        if (nosaic_port_stat_lookup(counter_ids[i], &v) != 0) {
            return SAI_STATUS_NOT_SUPPORTED;
        }
    }
    for (i = 0; i < number_of_counters; i++) {
        uint64 val = 0;
        nosaic_port_stat_lookup(counter_ids[i], &v);
        if (counters != NULL) {
            rv = bcm_stat_get(g_nosaic_switch.bcm_unit, port, v, &val);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            counters[i] = (uint64_t)val;
        }
        if (mode == SAI_STATS_MODE_READ_AND_CLEAR) {
            rv = bcm_stat_clear_single(g_nosaic_switch.bcm_unit, port, v);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_get_port_stats(sai_object_id_t port_id,
        uint32_t number_of_counters, const sai_stat_id_t *counter_ids,
        uint64_t *counters)
{
    if (counters == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    return nosaic_port_stats_op(port_id, number_of_counters, counter_ids,
                                SAI_STATS_MODE_READ, counters);
}

static sai_status_t nosaic_get_port_stats_ext(sai_object_id_t port_id,
        uint32_t number_of_counters, const sai_stat_id_t *counter_ids,
        sai_stats_mode_t mode, uint64_t *counters)
{
    if (counters == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    return nosaic_port_stats_op(port_id, number_of_counters, counter_ids,
                                mode, counters);
}

static sai_status_t nosaic_clear_port_stats(sai_object_id_t port_id,
        uint32_t number_of_counters, const sai_stat_id_t *counter_ids)
{
    return nosaic_port_stats_op(port_id, number_of_counters, counter_ids,
                                SAI_STATS_MODE_READ_AND_CLEAR, NULL);
}

static sai_status_t nosaic_not_implemented_port(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_port_api_t nosaic_port_api = {
    .create_port                        = nosaic_create_port,
    .remove_port                        = nosaic_remove_port,
    .set_port_attribute                 = nosaic_set_port_attribute,
    .get_port_attribute                 = nosaic_get_port_attribute,
    .get_port_stats                     = nosaic_get_port_stats,
    .get_port_stats_ext                 = nosaic_get_port_stats_ext,
    .clear_port_stats                   = nosaic_clear_port_stats,
    .clear_port_all_stats               = (sai_clear_port_all_stats_fn)nosaic_not_implemented_port,
    .create_port_pool                   = (sai_create_port_pool_fn)nosaic_not_implemented_port,
    .remove_port_pool                   = (sai_remove_port_pool_fn)nosaic_not_implemented_port,
    .set_port_pool_attribute             = (sai_set_port_pool_attribute_fn)nosaic_not_implemented_port,
    .get_port_pool_attribute             = (sai_get_port_pool_attribute_fn)nosaic_not_implemented_port,
    .get_port_pool_stats                 = (sai_get_port_pool_stats_fn)nosaic_not_implemented_port,
    .get_port_pool_stats_ext             = (sai_get_port_pool_stats_ext_fn)nosaic_not_implemented_port,
    .clear_port_pool_stats               = (sai_clear_port_pool_stats_fn)nosaic_not_implemented_port,
    .create_port_connector               = (sai_create_port_connector_fn)nosaic_not_implemented_port,
    .remove_port_connector               = (sai_remove_port_connector_fn)nosaic_not_implemented_port,
    .set_port_connector_attribute        = (sai_set_port_connector_attribute_fn)nosaic_not_implemented_port,
    .get_port_connector_attribute        = (sai_get_port_connector_attribute_fn)nosaic_not_implemented_port,
    .create_port_serdes                  = (sai_create_port_serdes_fn)nosaic_not_implemented_port,
    .remove_port_serdes                  = (sai_remove_port_serdes_fn)nosaic_not_implemented_port,
    .set_port_serdes_attribute           = (sai_set_port_serdes_attribute_fn)nosaic_not_implemented_port,
    .get_port_serdes_attribute           = (sai_get_port_serdes_attribute_fn)nosaic_not_implemented_port,
    .create_ports                        = (sai_bulk_object_create_fn)nosaic_not_implemented_port,
    .remove_ports                        = (sai_bulk_object_remove_fn)nosaic_not_implemented_port,
    .set_ports_attribute                 = (sai_bulk_object_set_attribute_fn)nosaic_not_implemented_port,
    .get_ports_attribute                 = (sai_bulk_object_get_attribute_fn)nosaic_not_implemented_port,
    .create_port_serdess                 = (sai_bulk_object_create_fn)nosaic_not_implemented_port,
    .remove_port_serdess                 = (sai_bulk_object_remove_fn)nosaic_not_implemented_port,
    .set_port_serdess_attribute          = (sai_bulk_object_set_attribute_fn)nosaic_not_implemented_port,
    .get_port_serdess_attribute          = (sai_bulk_object_get_attribute_fn)nosaic_not_implemented_port,
    .create_port_llr_profile             = (sai_create_port_llr_profile_fn)nosaic_not_implemented_port,
    .remove_port_llr_profile             = (sai_remove_port_llr_profile_fn)nosaic_not_implemented_port,
    .set_port_llr_profile_attribute      = (sai_set_port_llr_profile_attribute_fn)nosaic_not_implemented_port,
    .get_port_llr_profile_attribute      = (sai_get_port_llr_profile_attribute_fn)nosaic_not_implemented_port,
};
