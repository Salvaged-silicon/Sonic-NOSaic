/* Copper PHYs on the board controller's MDIO bus (the Arista 7050TX-64).
 *
 * Ported from NOSaic (nosaic-switch/datapath/td2/phybus.c and phy.c), which
 * drives this board's 48 BCM84848s in production. Apache-2.0 like the rest
 * of libsai-nosaic; the transfer protocol underneath is ../scdmdio, which
 * is GPL-2.0 (see its README).
 *
 * THE 48 BCM84848s ARE NOT ON THE SWITCH CHIP'S MDIO BUS. They hang off the
 * Arista SCD's MDIO accelerators, which the SDK knows nothing about. Left
 * alone, bcm_init binds every copper port to the chip's INTERNAL SerDes and
 * every later setting is accepted by the wrong part: autoneg "enables", a
 * speed is reported, nothing errors, and the PHY on the wire is never
 * spoken to.
 *
 * The SDK's seam: a port with phy_bus_i2c_<port>=1 has its external PHY
 * access routed to whatever phy_i2c_bus_func_hook_set installed (the name
 * says I2C; nothing about the hook is). Broadcom's own BCM84848 driver,
 * firmware download included, then runs over it.
 *
 * Board facts come from config.bcm, so a board without them (the Nexus
 * 3172TQ, whose PHYs are on the chip's own MDIO) is untouched:
 *   scd_pci=<bdf>            where the board controller is; no key, no bus
 *   phy_bus_i2c_<port>=1     which ports' PHYs are on this bus
 *   port_phy_addr_<port>     a PACKED coordinate here, see phybus_decode
 * Needs iomem=relaxed on the kernel command line (/dev/mem, see install). */
#include "sai_nosaic_internal.h"

#include <bcm/port.h>
#include <bcm/link.h>
#include <bcm/error.h>
#include <soc/phyctrl.h>
#include <soc/drv_prop.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../scdmdio/scdmdio.h"

/* Declared rather than included: soc/phy/phyctrl.h is not part of the set
 * this library compiles against. Copied from include/soc/phy/phyctrl.h:
 * 125-126 and 177 in OpenBCM 6.5.27 (built in: INCLUDE_I2C). A function
 * prototype carries no struct layout, so a mismatch is a compile or link
 * error, not silent corruption. */
typedef int (*soc_phy_bus_rd_t)(int, uint32, uint32, uint16 *);
typedef int (*soc_phy_bus_wr_t)(int, uint32, uint32, uint16);
extern int phy_i2c_bus_func_hook_set(int unit, soc_phy_bus_rd_t rd,
                                     soc_phy_bus_wr_t wr);

/* Three accelerators, 0x100 apart, two buses each and eight copper ports
 * per bus. Offsets within the controller's first BAR. */
#define MDIO_ACCEL_BASE   0xb000
#define MDIO_ACCEL_STRIDE 0x100
#define MDIO_ACCELS       3
/* The last byte touched. NEVER map a fixed size: this BAR is 512 KB and a
 * request for a round megabyte fails outright. */
#define SCD_MDIO_END (MDIO_ACCEL_BASE + MDIO_ACCELS * MDIO_ACCEL_STRIDE)

#define PHYBUS_MAX_PORT 64          /* copper ports are 1-48 on every board */
#define PHYBUS_READS_PER_PASS 4     /* NOSaic's MDIO budget: 4 a second */

static volatile uint32_t *phybus_bar;
static unsigned long long phybus_bar_len;

/* QSFP cage lamps on the board controller: scd_qsfp_led_<port>=<offset>
 * names the first of the cage's four lane registers, 0x10 apart (the
 * 7050TX-64's mk-config.sh writes them; NOSaic's datapath/td2/led.c is the
 * source of the map). Bit 28 is green. All four lanes are written
 * together, because the cage is one light on the panel. */
#define SCD_LED_LANES  4
#define SCD_LED_STRIDE 0x10u
#define SCD_LED_GREEN  0x10000000u
static uint32_t phybus_cage_led[PHYBUS_MAX_PORT + 1];
static int phybus_cage_lit[PHYBUS_MAX_PORT + 1];   /* -1 unknown, 0, 1 */
static struct nosaic_mdio phybus_accel[MDIO_ACCELS];
static pthread_mutex_t phybus_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long phybus_reads, phybus_writes, phybus_errors;
static int phybus_installed;

static int phybus_unit = -1;
static char phybus_copper[PHYBUS_MAX_PORT + 1];  /* phy_bus_i2c_<port> set */
static volatile char phybus_matched[PHYBUS_MAX_PORT + 1]; /* MAC follows wire */
static int phybus_rr = 1;
static pthread_t phybus_thread;
static int phybus_thread_started;

/* THE PHY ID IS NOT AN MDIO ADDRESS. IT IS A PACKED COORDINATE: which
 * accelerator, which of its two buses, and the address on that bus.
 * Checked against the board's configuration: port 1 -> 0x001, port 9 ->
 * 0x021, port 48 -> 0x126. Read as a plain address it reaches another
 * port's PHY, which answers with that port's link state. */
static void phybus_decode(uint32_t phy_id, int *accel, int *bus, int *prtad)
{
    *accel = (int)(((phy_id >> 8) << 1) | ((phy_id >> 6) & 1));
    *bus = (int)((phy_id >> 5) & 1);
    *prtad = (int)(phy_id & 0x1f);
}

/* Clause 45 packs the register as (devad & 0x3f) << 16 | regad. */
static int phybus_rd(int unit, uint32 phy_id, uint32 reg, uint16 *data)
{
    int accel, bus, prtad, rv;

    (void)unit;
    phybus_decode(phy_id, &accel, &bus, &prtad);
    if (phybus_bar == NULL || accel < 0 || accel >= MDIO_ACCELS) {
        return -1;
    }
    /* The SDK's linkscan thread and the poll below share the bus; a
     * transaction is two requests (SET then READ) and must not interleave. */
    pthread_mutex_lock(&phybus_lock);
    phybus_reads++;
    rv = nosaic_mdio_read(&phybus_accel[accel], bus, prtad,
                          (int)((reg >> 16) & 0x3f), (int)(reg & 0xffff), data);
    if (rv != 0) {
        phybus_errors++;
    }
    pthread_mutex_unlock(&phybus_lock);
    return rv != 0 ? -1 : 0;
}

static int phybus_wr(int unit, uint32 phy_id, uint32 reg, uint16 data)
{
    int accel, bus, prtad, rv;

    (void)unit;
    phybus_decode(phy_id, &accel, &bus, &prtad);
    if (phybus_bar == NULL || accel < 0 || accel >= MDIO_ACCELS) {
        return -1;
    }
    pthread_mutex_lock(&phybus_lock);
    phybus_writes++;
    rv = nosaic_mdio_write(&phybus_accel[accel], bus, prtad,
                           (int)((reg >> 16) & 0x3f), (int)(reg & 0xffff), data);
    if (rv != 0) {
        phybus_errors++;
    }
    pthread_mutex_unlock(&phybus_lock);
    return rv != 0 ? -1 : 0;
}

int nosaic_phybus_port(int unit, bcm_port_t p)
{
    if (p < 1 || p > PHYBUS_MAX_PORT) {
        return 0;
    }
    return soc_property_port_get(unit, p, "phy_bus_i2c", 0) != 0;
}

int nosaic_phybus_install(int unit)
{
    const char *bdf = soc_property_get_str(unit, "scd_pci");
    unsigned long long start = 0, end = 0;
    char path[256];
    FILE *rf;
    void *map;
    int fd, i, found = 0;

    if (bdf == NULL || *bdf == '\0') {
        return 0; /* no board controller named: not this kind of board */
    }

    /* /dev/mem AT THE BAR'S PHYSICAL ADDRESS, NOT sysfs resource0. Through
     * sysfs the accelerators answer, report success and return 0xffff (an
     * idle bus); through /dev/mem at the same address they answer properly.
     * The address is read from the device, never written down. */
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource", bdf);
    rf = fopen(path, "r");
    if (rf == NULL) {
        printf("NOSAIC-DIAG: phybus: cannot read %s; the copper PHYs are "
               "unreachable\n", path);
        return -1;
    }
    if (fscanf(rf, "%llx %llx", &start, &end) != 2 || end <= start) {
        fclose(rf);
        printf("NOSAIC-DIAG: phybus: %s names no first BAR\n", path);
        return -1;
    }
    fclose(rf);
    if (end - start + 1 < SCD_MDIO_END) {
        printf("NOSAIC-DIAG: phybus: the controller's first BAR is %llu bytes, "
               "too small for the MDIO accelerators\n", end - start + 1);
        return -1;
    }
    fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        printf("NOSAIC-DIAG: phybus: cannot open /dev/mem (%s)\n", strerror(errno));
        return -1;
    }
    map = mmap(NULL, (size_t)(end - start + 1), PROT_READ | PROT_WRITE,
               MAP_SHARED, fd, (off_t)start);
    close(fd);
    if (map == MAP_FAILED) {
        printf("NOSAIC-DIAG: phybus: cannot map the controller at %#llx (%s); "
               "iomem=relaxed is required\n", start, strerror(errno));
        return -1;
    }
    phybus_bar = (volatile uint32_t *)map;
    phybus_bar_len = end - start + 1;

    for (i = 0; i < MDIO_ACCELS; i++) {
        phybus_accel[i].bar = phybus_bar;
        phybus_accel[i].base = MDIO_ACCEL_BASE + (unsigned long)i * MDIO_ACCEL_STRIDE;
        phybus_accel[i].speed = 10; /* MHz, as the vendor's software runs them */
        phybus_accel[i].req = 0;
        /* Without the reset every read returns 0xffff and no error. */
        nosaic_mdio_init(&phybus_accel[i]);
    }

    if (phy_i2c_bus_func_hook_set(unit, phybus_rd, phybus_wr) < 0) {
        printf("NOSAIC-DIAG: phybus: the SDK refused the PHY bus hook\n");
        return -1;
    }
    phybus_installed = 1;

    /* PROVE THE PATH BEFORE THE SDK USES IT: "no failures" is not "right
     * values". The PMA/PMD identifier (MMD 1 reg 2) is the one register
     * whose value is known in advance -- a BCM84848 reads 0x600d. Scanning
     * every accelerator, bus and address separates a wrong transport (none
     * answer) from wrong addressing (some do). */
    {
        int accel, bus, addr;

        for (accel = 0; accel < MDIO_ACCELS; accel++) {
            for (bus = 0; bus < 2; bus++) {
                for (addr = 0; addr < 8; addr++) {
                    uint16_t id = 0;

                    if (nosaic_mdio_read(&phybus_accel[accel], bus, addr, 1, 2,
                                         &id) != 0 || id == 0xffff || id == 0) {
                        continue;
                    }
                    if (id == 0x600d) {
                        found++;
                    } else {
                        printf("NOSAIC-DIAG: phybus: a%d b%d addr %d -> id %#06x "
                               "(not a BCM84848)\n", accel, bus, addr, id);
                    }
                }
            }
        }
    }
    printf("NOSAIC-DIAG: phybus: installed over %s; %d BCM84848(s) answered "
           "the scan%s\n", bdf, found,
           found == 0 ? " -- the transport reaches nothing" : "");
    fflush(stdout);
    return 0;
}

/* What the MAC side should be for the speed the PHY negotiated. */
static bcm_port_if_t phybus_want_interface(int speed)
{
    return (speed > 0 && speed <= 2500) ? BCM_PORT_IF_SGMII : BCM_PORT_IF_XFI;
}

/* THE MAC INTERFACE MUST FOLLOW THE NEGOTIATED SPEED (NOSaic phy.c). A
 * port left at its XFI default while the wire negotiates 1G links on BOTH
 * sides and passes nothing, with no error anywhere -- a "dead cable". And
 * it is written even when it already reads back right: the read-back is
 * the field's default, not proof it was configured.
 *
 * Polled, not run from the linkscan callback, because a port first reports
 * "Link Up with Speed 0M" and only later a real speed, with no new link
 * event in between. The budget is NOSaic's: at most four PHY reads a
 * second, round robin; polling every port on a timer is what once killed
 * copper receive on this board. */
/* Why a linked copper port was last passed over, logged once per change:
 * a port the far end sees up but phybus never matches (7050TX-64 Et7,
 * and Et17 on one boot) otherwise leaves no trace of which test failed. */
static unsigned char phybus_skip_why[PHYBUS_MAX_PORT + 1];

static void phybus_skip(int port, int why, int detail)
{
    static const char *const what[] = { "", "is disabled",
        "has link at speed 0", "won't report its MAC interface" };

    if (phybus_skip_why[port] == why) {
        return;
    }
    phybus_skip_why[port] = (unsigned char)why;
    printf("NOSAIC-DIAG: phybus: port %d %s (detail %d); not matched yet\n",
           port, what[why], detail);
    fflush(stdout);
}

/* On demand, for a copper port the far end sees up and this end doesn't:
 * "echo 7 17 > /tmp/nosaic-phydump" makes the next poll log those PHYs'
 * standard clause-45 status (reads only) -- whether autoneg is on and
 * finished, what each side advertised, and where the link stops. */
#define PHYBUS_C45(_dev, _reg) \
    ((((uint32)(_dev) & 0x3f) << 16) | ((uint32)(_reg) & 0xffff))

static void phybus_dump_requested(void)
{
    static const struct { int dev, reg; const char *name; } r[] = {
        { 1, 0x0000, "pma-ctl" },  { 1, 0x0001, "pma-st" },
        { 1, 0x0081, "10gt-st" },  { 3, 0x0001, "pcs-st" },
        { 3, 0x0021, "pcs-10gt" }, { 7, 0x0000, "an-ctl" },
        { 7, 0x0001, "an-st" },    { 7, 0x0010, "an-adv" },
        { 7, 0x0013, "lp-base" },  { 7, 0x0020, "10gt-adv" },
        { 7, 0x0021, "lp-10gt" },
    };
    char buf[256], *tok, *save = NULL;
    FILE *f = fopen("/tmp/nosaic-phydump", "r");
    size_t len;

    if (f == NULL) {
        return;
    }
    len = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    unlink("/tmp/nosaic-phydump");
    buf[len] = 0;
    for (tok = strtok_r(buf, " ,\n", &save); tok != NULL;
         tok = strtok_r(NULL, " ,\n", &save)) {
        int port = atoi(tok), i, link = -1, speed = -1, an = -1, en = -1;
        char line[512];
        int n;

        if (port < 1 || port > PHYBUS_MAX_PORT) {
            continue;
        }
        if (!phybus_copper[port]) {
            /* A cage (or anything not behind a copper PHY): the SDK's own
             * view, including what each end advertised for autoneg. */
            bcm_port_ability_t loc, adv, rem;
            bcm_port_if_t intf = 0;
            int lr, ar, rr;

            memset(&loc, 0, sizeof(loc));
            memset(&adv, 0, sizeof(adv));
            memset(&rem, 0, sizeof(rem));
            (void)bcm_port_link_status_get(phybus_unit, port, &link);
            (void)bcm_port_speed_get(phybus_unit, port, &speed);
            (void)bcm_port_autoneg_get(phybus_unit, port, &an);
            (void)bcm_port_enable_get(phybus_unit, port, &en);
            (void)bcm_port_interface_get(phybus_unit, port, &intf);
            lr = bcm_port_ability_local_get(phybus_unit, port, &loc);
            ar = bcm_port_ability_advert_get(phybus_unit, port, &adv);
            rr = bcm_port_ability_remote_get(phybus_unit, port, &rem);
            printf("NOSAIC-DIAG: phydump %d (no copper PHY): en=%d link=%d "
                   "speed=%d an=%d if=%d local[rv%d]=fd%08x/if%08x/med%08x "
                   "advert[rv%d]=fd%08x/if%08x/med%08x remote[rv%d]=fd%08x/"
                   "if%08x/med%08x\n", port, en, link, speed, an, (int)intf,
                   lr, loc.speed_full_duplex, loc.interface, loc.medium,
                   ar, adv.speed_full_duplex, adv.interface, adv.medium,
                   rr, rem.speed_full_duplex, rem.interface, rem.medium);
            continue;
        }
        (void)bcm_port_link_status_get(phybus_unit, port, &link);
        (void)bcm_port_speed_get(phybus_unit, port, &speed);
        (void)bcm_port_autoneg_get(phybus_unit, port, &an);
        (void)bcm_port_enable_get(phybus_unit, port, &en);
        n = snprintf(line, sizeof(line), "NOSAIC-DIAG: phydump %d: en=%d "
                     "link=%d speed=%d an=%d matched=%d", port, en, link,
                     speed, an, phybus_matched[port]);
        for (i = 0; i < (int)(sizeof(r) / sizeof(r[0])) &&
                    n < (int)sizeof(line) - 24; i++) {
            uint32 v = 0;
            int rv = soc_phyctrl_reg_read(phybus_unit, port, 0,
                                          PHYBUS_C45(r[i].dev, r[i].reg), &v);
            n += snprintf(line + n, sizeof(line) - n, rv == BCM_E_NONE ?
                          " %s=%04x" : " %s=ERR", r[i].name, v & 0xffff);
        }
        printf("%s\n", line);
    }
    fflush(stdout);
}

/* Light each QSFP cage from its link, every pass, comparing against the
 * HARDWARE rather than our last write (NOSaic's rule: whatever else wrote
 * the register -- the vendor OS, Aboot -- is corrected within a second).
 * Green for an enabled port with link; dark otherwise. A cage has no 0M
 * false link: its link is the SerDes's own. */
static void phybus_cage_leds(void)
{
    int p, i;

    for (p = 1; p <= PHYBUS_MAX_PORT; p++) {
        uint32_t off = phybus_cage_led[p], want;
        int link = 0, enabled = 0, lit;

        if (off == 0) {
            continue;
        }
        if (bcm_port_enable_get(phybus_unit, p, &enabled) != BCM_E_NONE) {
            enabled = 0;
        }
        if (bcm_port_link_status_get(phybus_unit, p, &link) != BCM_E_NONE) {
            link = 0;
        }
        lit = enabled && link;
        want = lit ? SCD_LED_GREEN : 0;
        for (i = 0; i < SCD_LED_LANES; i++) {
            uint32_t r = (off + SCD_LED_STRIDE * (uint32_t)i) / 4;
            if (phybus_bar[r] != want) {
                phybus_bar[r] = want;
            }
        }
        if (lit != phybus_cage_lit[p]) {
            phybus_cage_lit[p] = lit;
            printf("NOSAIC-DIAG: cage port %d LED %s (SCD %#x)\n", p,
                   lit ? "lit" : "dark", off);
            fflush(stdout);
        }
    }
}

/* Bench-only cage control, for trying 40G link modes without a reboot.
 * Off unless config.bcm has diag_portctl=1 (a lab site file sets it; no
 * shipped config does). One command per line in /tmp/nosaic-portctl:
 *   <port> an <0|1>        bcm_port_autoneg_set
 *   <port> if <sr4|cr4>    bcm_port_interface_set
 *   <port> advert-local    advertise everything the port can do
 *   <port> bounce          enable 0, then 1
 * Copper ports are refused: phybus owns their MAC interface. */
static int phybus_portctl_on;

static void phybus_portctl(void)
{
    char buf[512], *line, *save = NULL;
    FILE *f;
    size_t len;

    if (!phybus_portctl_on || (f = fopen("/tmp/nosaic-portctl", "r")) == NULL) {
        return;
    }
    len = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    unlink("/tmp/nosaic-portctl");
    buf[len] = 0;
    for (line = strtok_r(buf, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        int port = 0, val = 0, rv = BCM_E_PARAM;
        char cmd[16] = "", arg[8] = "";

        if (sscanf(line, "%d %15s %7s", &port, cmd, arg) < 2 || port < 1 ||
            port > PHYBUS_MAX_PORT || phybus_copper[port]) {
            printf("NOSAIC-DIAG: portctl: refused \"%s\"\n", line);
            continue;
        }
        if (strcmp(cmd, "an") == 0) {
            val = atoi(arg);
            rv = bcm_port_autoneg_set(phybus_unit, port, val ? 1 : 0);
        } else if (strcmp(cmd, "if") == 0) {
            rv = bcm_port_interface_set(phybus_unit, port,
                    strcmp(arg, "cr4") == 0 ? BCM_PORT_IF_CR4 : BCM_PORT_IF_SR4);
        } else if (strcmp(cmd, "advert-local") == 0) {
            bcm_port_ability_t loc;
            memset(&loc, 0, sizeof(loc));
            rv = bcm_port_ability_local_get(phybus_unit, port, &loc);
            if (rv == BCM_E_NONE) {
                rv = bcm_port_ability_advert_set(phybus_unit, port, &loc);
            }
        } else if (strcmp(cmd, "bounce") == 0) {
            rv = bcm_port_enable_set(phybus_unit, port, 0);
            usleep(200000);
            if (rv == BCM_E_NONE) {
                rv = bcm_port_enable_set(phybus_unit, port, 1);
            }
        }
        printf("NOSAIC-DIAG: portctl: \"%s\" -> rv %d (%s)\n", line, rv,
               bcm_errmsg(rv));
    }
    fflush(stdout);
}

static void phybus_poll(void)
{
    phybus_cage_leds();
    phybus_dump_requested();
    phybus_portctl();

    int n, reads = 0;

    /* A link that has gone away un-matches its port, because the speed can
     * differ next time it comes back. Decided HERE, from linkscan's software
     * state, and not from the link-change callback as it first was: setting
     * the MAC interface makes the SDK report the port down for a moment, so
     * a callback-driven un-match re-applied the interface on every relink
     * and the port flapped for ever (ports 3/17/31/47, about every 15 s, on
     * the first 7050TX-64 boot). NOSaic's phy.c does exactly this. */
    for (n = 1; n <= PHYBUS_MAX_PORT; n++) {
        int link = 0, enabled = 1;

        if (!phybus_copper[n] || !phybus_matched[n]) {
            continue;
        }
        /* A disabled port's link isn't real either: the SDK goes on
         * reporting the PHY driver's link after bcm_port_enable_set(0),
         * while the wire is down (the link partner sees it drop). Found
         * shutting a LAG member on the 7050TX-64: orchagent kept it up. */
        (void)bcm_port_enable_get(phybus_unit, n, &enabled);
        if (!enabled ||
            bcm_port_link_status_get(phybus_unit, n, &link) != BCM_E_NONE ||
            !link) {
            phybus_matched[n] = 0;
            nosaic_port_led_update(phybus_unit, n);
            nosaic_port_oper_notify(n, 0);
        }
    }

    /* The walk starts at phybus_rr and steps one port at a time from a
     * start fixed for the whole pass. It used to add n to phybus_rr AFTER
     * the loop had moved phybus_rr on, so each read jumped the next
     * candidate n+2 ports ahead. Every uncabled port spends a read (they
     * all claim a link at 0M), so that stride skipped some ports on every
     * pass for ever: 7050TX-64 Et7 never matched, and Et17/Et27 on some
     * boots, with their PHYs fully linked at 10G (phydump: AN complete,
     * PCS up) and the far end up. */
    int start = phybus_rr;

    for (n = 0; n < PHYBUS_MAX_PORT && reads < PHYBUS_READS_PER_PASS; n++) {
        int port = 1 + ((start - 1 + n) % PHYBUS_MAX_PORT);
        int link = 0, speed = 0;
        bcm_port_if_t have, want;

        if (!phybus_copper[port] || phybus_matched[port]) {
            continue;
        }
        {
            int enabled = 1;
            int erv = bcm_port_enable_get(phybus_unit, port, &enabled);
            if (!enabled) {
                int l = 0;
                if (bcm_port_link_status_get(phybus_unit, port, &l) ==
                    BCM_E_NONE && l) {
                    phybus_skip(port, 1, erv);
                }
                continue;
            }
        }
        if (bcm_port_link_status_get(phybus_unit, port, &link) != BCM_E_NONE ||
            !link) {
            phybus_skip_why[port] = 0;
            continue;
        }
        phybus_rr = port % PHYBUS_MAX_PORT + 1;   /* next pass resumes here */
        reads++;
        /* A LINK WITH NO SPEED IS NOT A LINK. */
        {
            int srv = bcm_port_speed_get(phybus_unit, port, &speed);
            if (srv != BCM_E_NONE || speed <= 0) {
                phybus_skip(port, 2, srv);
                continue;
            }
        }
        {
            int irv = bcm_port_interface_get(phybus_unit, port, &have);
            if (irv != BCM_E_NONE) {
                phybus_skip(port, 3, irv);
                continue;
            }
        }
        phybus_skip_why[port] = 0;
        want = phybus_want_interface(speed);
        if (bcm_port_interface_set(phybus_unit, port, want) != BCM_E_NONE) {
            printf("NOSAIC-DIAG: phybus: port %d negotiated %d Mb but the MAC "
                   "would not take %s\n", port, speed,
                   want == BCM_PORT_IF_SGMII ? "SGMII" : "XFI");
            fflush(stdout);
            continue;
        }
        phybus_matched[port] = 1;
        printf("NOSAIC-DIAG: phybus: port %d negotiated %d Mb, MAC interface "
               "%s%s\n", port, speed,
               want == BCM_PORT_IF_SGMII ? "SGMII" : "XFI",
               have == want ? " (re-applied)" : "");
        fflush(stdout);
        /* The LED and orchagent follow a real link; this is when it became
         * one. A real speed arriving raises no link event of its own (the
         * port was already "up" at 0M), so nobody else would tell them. */
        nosaic_port_led_update(phybus_unit, port);
        nosaic_port_oper_notify(port, 1);
    }
}

static void *phybus_poll_main(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec ts = { 1, 0 };

        nanosleep(&ts, NULL);
        phybus_poll();
    }
    return NULL;
}

int nosaic_phybus_link_real(bcm_port_t p)
{
    if (!phybus_installed || p < 1 || p > PHYBUS_MAX_PORT || !phybus_copper[p]) {
        return -1;
    }
    return phybus_matched[p] ? 1 : 0;
}

void nosaic_phybus_link_changed(bcm_port_t p, int up)
{
    /* Deliberately nothing: see the sweep at the top of phybus_poll. A
     * down event here is also what bcm_port_interface_set itself raises. */
    (void)p;
    (void)up;
}

int nosaic_phybus_bind(int unit)
{
    bcm_pbmp_t want, okay;
    int p, n = 0, probed = 0;

    if (!phybus_installed) {
        return 0;
    }
    phybus_unit = unit;
    phybus_portctl_on = soc_property_get(unit, "diag_portctl", 0) != 0;
    memset(phybus_copper, 0, sizeof(phybus_copper));
    BCM_PBMP_CLEAR(want);
    BCM_PBMP_CLEAR(okay);
    for (p = 1; p <= PHYBUS_MAX_PORT; p++) {
        uint32_t led = (uint32_t)soc_property_port_get(unit, p, "scd_qsfp_led", 0);

        /* A lamp offset outside the controller's BAR, or misaligned, is a
         * typo in the config, never something to write. */
        if (led != 0 && ((led & 3) != 0 ||
                         led + SCD_LED_STRIDE * SCD_LED_LANES > phybus_bar_len)) {
            printf("NOSAIC-DIAG: phybus: scd_qsfp_led_%d=%#x is outside the "
                   "controller's BAR; that cage stays dark\n", p, led);
            led = 0;
        }
        phybus_cage_led[p] = led;
        phybus_cage_lit[p] = -1;
        if (nosaic_phybus_port(unit, p)) {
            phybus_copper[p] = 1;
            BCM_PBMP_PORT_ADD(want, p);
            n++;
        }
    }
    if (n == 0) {
        return 0;
    }

    /* BIND THE EXTERNAL PHY DRIVER, OR EVERY SETTING GOES TO THE WRONG PART.
     * The ports come up bound to the chip's internal SerDes even with the
     * bus installed; bcm_port_probe walks port_phy_addr_<n> and binds the
     * real driver. Before the ports are configured: binding re-initialises
     * a port, undoing its enable and frame size. */
    if (bcm_port_probe(unit, want, &okay) != BCM_E_NONE) {
        printf("NOSAIC-DIAG: phybus: bcm_port_probe failed; no copper port "
               "can link\n");
    } else {
        for (p = 1; p <= PHYBUS_MAX_PORT; p++) {
            if (phybus_copper[p] && BCM_PBMP_MEMBER(okay, p)) {
                probed++;
            }
        }
    }
    printf("NOSAIC-DIAG: phybus: %d of %d copper PHY(s) bound by probe; "
           "%lu read(s), %lu write(s), %lu failure(s) on the bus so far%s\n",
           probed, n, phybus_reads, phybus_writes, phybus_errors,
           (phybus_reads == 0 && phybus_writes == 0) ?
           " -- the SDK never used it" : "");
    fflush(stdout);

    if (!phybus_thread_started &&
        pthread_create(&phybus_thread, NULL, phybus_poll_main, NULL) == 0) {
        pthread_detach(phybus_thread);
        phybus_thread_started = 1;
    }
    return 0;
}
