/* sai_switch_api_t: the one SAI category this scaffold actually implements.
 *
 * create_switch() replicates the real attach sequence the OpenBCM diag
 * shell's own "device attach" command runs (src/appl/diag/dev.c,
 * _device_cmd_attach(), read directly before writing this) -- not the
 * partial auto-attach SOC_BOOT_FLAGS=0 triggers at diag-shell startup,
 * which Phase 2's netboot test showed gets the SOC-level soc_attach but
 * never calls bcm_attach() itself, leaving "PortStat: Error: bcm ports
 * not initialized". The full sequence, in order:
 *
 *   sal_core_init() + sal_appl_init()   SAL bring-up (normally done by
 *                                       socdiag.c's main(), which we don't
 *                                       link -- a library has no main of
 *                                       its own to do it instead)
 *   sysconf_probe()                     device discovery
 *   sysconf_attach(unit)                the SOC-level attach Phase 2 fixed
 *   soc_reset_init / soc_misc_init / soc_mmu_init
 *   bcm_attach(unit, NULL, NULL, unit)  the BCM-level attach
 *   bcm_init(unit)                      the software layer above it
 *
 * soc_reset_init, not soc_init: both call soc_do_init with the reset
 * argument the only difference (TRUE vs FALSE) -- soc_init assumes a chip
 * already reset by a prior kernel driver or vendor OS, which on a cold
 * netboot (nothing has touched this chip since power-on) does not hold.
 * Calling soc_init here is exactly what produced this file's own first
 * real hardware failure: soc_attach succeeded, then soc_init itself (not
 * even soc_misc_init/soc_mmu_init) hit repeated
 * "_soc_cmicm_schan_op: operation (0x9) timed out" -- S-Channel found no
 * block answering, because nothing had reset the chip's pipeline blocks.
 *
 * bcm_attach's args: type NULL (not "esw") -- passing a name is how it
 * gets rejected, even though "esw" is the family this chip would select
 * anyway; and the last argument is the remote unit, which is unit itself,
 * not 0.
 *
 * All of this -- the exact symptom, the fix, and why -- is documented in
 * the separate nosaic-switch project (datapath/td2/sdk.c,
 * nosaic_sdk_soc_init()/nosaic_sdk_bcm_init(), Apache-2.0), consulted here
 * only as reference material per this project's own Option B (independent
 * of NOSaic's daemon/switchapi, but informed by its hard-won init-sequence
 * findings for this exact silicon).
 */
#include "sai_nosaic_internal.h"

#include <sal/core/boot.h>
#include <sal/appl/sal.h>
#include <sal/appl/config.h>
#include <appl/diag/sysconf.h>
#include <appl/diag/bslmgmt.h>
#include <soc/drv.h>
#include <bcm/init.h>
#include <bcm/port.h>
#include <bcm/link.h>
#include <bcm/switch.h>
#include <bcm/stg.h>
#include <stdio.h>
#ifdef INCLUDE_KNET
#include <soc/knet.h>
#include <bcm-knet-kcom.h>
#include <bcm/knet.h>
/* systems/bde/linux/user/linux-user-bde.c (linked into this library) */
extern int bde_irq_mask_set(int unit, uint32 addr, uint32 mask);
extern int bde_hw_unit_get(int unit, int inverse);

/* Same vectors as socdiag.c's knet_kcom_config(): the kcom channel is a
 * plain ioctl on /dev/linux-bcm-knet (nosaic_knet.ko). Once these are set,
 * soc_dma_attach() runs soc_knet_init() itself and puts the unit in KNET
 * mode, and bcm_init() runs bcm_knet_init() (default "everything else to
 * the BCM RX API" filter + linkscan -> netif carrier). */
static soc_knet_vectors_t g_knet_vect = {
    {
        bcm_knet_kcom_open,
        bcm_knet_kcom_close,
        bcm_knet_kcom_msg_send,
        bcm_knet_kcom_msg_recv
    },
    bde_irq_mask_set,
    bde_hw_unit_get
};

/* Netifs outlive the process: bcm_knet_init()'s cleanup removes filters
 * but not netifs, so after a syncd restart without reloading
 * nosaic_knet.ko the old Ethernet<N> netdevs would still exist and every
 * new create_hostif would collide on the name. */
static int nosaic_knet_stale_netif_cb(int unit, bcm_knet_netif_t *netif, void *user_data)
{
    (void)user_data;
    printf("NOSAIC-DIAG: destroying stale KNET netif %d (%s)\n", netif->id, netif->name);
    (void)bcm_knet_netif_destroy(unit, netif->id);
    return BCM_E_NONE;
}
#endif
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>
#include <unistd.h>

static void nosaic_linkscan_cb(int unit, bcm_port_t port, bcm_port_info_t *info);

static int g_sal_initialized = 0;

sai_status_t nosaic_bcm_rv_to_sai(int rv)
{
    return (rv == BCM_E_NONE) ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
}

static sai_status_t do_attach(int unit)
{
    int rv;
    int dev_idx, found;

    if (!g_sal_initialized) {
        /* Without this, sal_boot_flags_get() (src/sal/core/unix/boot.c)
         * lazily defaults to BOOT_F_PLISIM|BOOT_F_NO_PROBE on its first
         * call, because this platform's build (unix-linux-64) bakes in
         * -DPLISIM unconditionally with no -DLINUX_PLI_COMBO_BDE to zero
         * it back out, and nothing sets the SOC_BOOT_FLAGS environment
         * variable to override it. SAL_BOOT_SIMULATION then reads true,
         * which makes _soc_trident2_misc_init() (trident2.c, the
         * parity_enable branch) silently skip clear_mmu_memory/
         * clear_all_port_data/clear_all_memory -- so chip memory is never
         * cleared, and SER (enabled right after, same branch) then floods
         * genuine parity errors against that leftover garbage on the
         * first real access, inside bcm_attach(). Found via real hardware
         * 2026-12-10: soc_reset_init/soc_misc_init/soc_mmu_init all
         * reported success, bcm_attach then hit continuous
         * "_soc_mem_read_schan_msg_send: ... Operation failed(-11)". Must
         * run before the first sal_boot_flags_get() call anywhere in this
         * process (sal_core_init included), or the lazy default has
         * already latched. */
        sal_boot_flags_set(0);
        if (sal_core_init() < 0 || sal_appl_init() < 0) {
            return SAI_STATUS_FAILURE;
        }
        /* Without this, every soc_property_get() call -- which
         * soc_reset_init()/soc_misc_init()/soc_mmu_init() make constantly,
         * for memory table sizing (l2_mem_entries, l3_mem_entries, ...),
         * parity, port bitmaps, everything config.bcm is for -- silently
         * falls back to compiled-in defaults, because nothing has parsed
         * config.bcm into the property database yet. Normally
         * diag_sdk_init() does this before socdiag.c's main() calls
         * sysconf_probe(); we don't link that file. Found after
         * soc_reset_init() stopped timing out (the previous fix) but
         * soc_misc_init()/soc_mmu_init() kept hitting
         * "_soc_mem_read_schan_msg_send: soc_schan_op: operation failed:
         * Operation failed(-11)" on real hardware regardless -- config.bcm
         * sat right next to the binary the whole time, unread, because
         * nothing had ever called the one function that reads it. */
        {
            /* SONiC names the board's config.bcm in sai.profile
             * (SAI_INIT_CONFIG_FILE, e.g. /usr/share/sonic/hwsku/
             * td2-n3172tq-48x10G-6x40G.config.bcm); syncd hands it to us
             * through profile_get_value. Without a profile (sai_test,
             * syncd without -p) keep the SDK default: ./config.bcm. */
            const char *cfg_file = NULL;
            if (g_nosaic_services.profile_get_value != NULL) {
                cfg_file = g_nosaic_services.profile_get_value(
                    0, "SAI_INIT_CONFIG_FILE");
            }
            if (cfg_file != NULL && cfg_file[0] != '\0') {
                /* The second name is the SDK's scratch file for config
                 * saves, which we never do; it is required anyway. */
                if (sal_config_file_set(cfg_file,
                                        "/tmp/nosaic-config.bcm.tmp") < 0) {
                    return SAI_STATUS_FAILURE;
                }
            }
            printf("NOSAIC-DIAG: config file %s\n",
                   (cfg_file != NULL && cfg_file[0] != '\0') ?
                   cfg_file : "config.bcm (default)");
            int cfg_rv = sal_config_init();
            char cwdbuf[256];
            getcwd(cwdbuf, sizeof(cwdbuf));
            printf("NOSAIC-DIAG: cwd=%s sal_config_init=%d "
                   "config.bcm access=%d\n",
                   cwdbuf, cfg_rv, access("config.bcm", 0));
            fflush(stdout);
            if (cfg_rv < 0) {
                return SAI_STATUS_FAILURE;
            }
        }
        /* Without this, cli_out()/bsl_printf() (which sysconf_probe() and
         * soc_attach() use for their own diagnostics) silently discard
         * everything -- there is no sink registered yet. Normally
         * diag_sdk_init() (src/appl/diag/system.c) does this, plus
         * sysconf_init() below, before socdiag.c's main() ever calls
         * sysconf_probe(); we don't link that file, so both calls move
         * here. Found by noticing a netboot test's sai_test got through
         * BDE probing (linux-user-bde.c's own prints showed) and then
         * returned failure with none of soc_attach's usual diagnostic
         * output at all -- the device-probe code deeper in sysconf_probe()
         * runs fine, it is only unable to tell us anything. */
        bslmgmt_init();
        if (sysconf_init() < 0) {
            return SAI_STATUS_FAILURE;
        }
#ifdef INCLUDE_KNET
        /* Only when the module is actually loaded: without it,
         * soc_knet_init() would fail and soc_dma_attach() falls back to
         * userspace DMA anyway, but saying so up front is clearer. */
        if (access("/dev/linux-bcm-knet", 0) == 0) {
            soc_knet_config(&g_knet_vect);
            g_nosaic_switch.knet_enabled = 1;
            printf("NOSAIC-DIAG: KNET enabled (/dev/linux-bcm-knet)\n");
        } else {
            printf("NOSAIC-DIAG: KNET disabled: /dev/linux-bcm-knet absent\n");
        }
        fflush(stdout);
#endif
        g_sal_initialized = 1;
    }

    printf("NOSAIC-DIAG: sysconf_probe...\n"); fflush(stdout);
    rv = sysconf_probe();
    if (BCM_FAILURE(rv)) {
        return SAI_STATUS_FAILURE;
    }

    found = 0;
    for (dev_idx = 0; dev_idx < soc_ndev; dev_idx++) {
        if (SOC_NDEV_IDX2DEV(dev_idx) == unit) {
            found = 1;
            break;
        }
    }
    if (!found) {
        return SAI_STATUS_FAILURE;
    }
    if (soc_attached(unit)) {
        return SAI_STATUS_FAILURE;
    }
    printf("NOSAIC-DIAG: sysconf_attach...\n"); fflush(stdout);
    if (sysconf_attach(unit) < 0) {
        return SAI_STATUS_FAILURE;
    }

    printf("NOSAIC-DIAG: soc_reset_init...\n"); fflush(stdout);
    rv = soc_reset_init(unit);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: soc_reset_init failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    printf("NOSAIC-DIAG: soc_misc_init...\n"); fflush(stdout);
    rv = soc_misc_init(unit);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: soc_misc_init failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    printf("NOSAIC-DIAG: soc_mmu_init...\n"); fflush(stdout);
    rv = soc_mmu_init(unit);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: soc_mmu_init failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    /* The copper PHY bus, on a board whose PHYs hang off its board
     * controller (the 7050TX-64; a no-op without scd_pci in config.bcm).
     * BEFORE bcm_attach/bcm_init: bcm_init is where the SDK first probes
     * for external PHYs, and a bus installed after it is too late -- the
     * probe has already bound every copper port to the internal SerDes and
     * cached that. See phybus.c. A failure here is reported, not fatal: the
     * 40G cages do not need this bus, and a switch with dark copper is
     * easier to debug than one that will not start. */
    (void)nosaic_phybus_install(unit);

    printf("NOSAIC-DIAG: bcm_attach...\n"); fflush(stdout);
    rv = bcm_attach(unit, NULL, NULL, unit);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_attach failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    printf("NOSAIC-DIAG: bcm_init...\n"); fflush(stdout);
    rv = bcm_init(unit);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_init failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    /* Bind the copper PHYs' driver to the board-controller bus, before any
     * port is configured: binding re-initialises a port. See phybus.c. */
    (void)nosaic_phybus_bind(unit);

#ifdef INCLUDE_KNET
    if (g_nosaic_switch.knet_enabled) {
        (void)bcm_knet_netif_traverse(unit, nosaic_knet_stale_netif_cb, NULL);
    }
#endif

    /* Real front-panel ports, as config.bcm's port map + bcm_init() just
     * brought up -- cached once here rather than re-queried on every
     * SAI_SWITCH_ATTR_PORT_LIST/create_port call. See sai_port.c. */
    {
        bcm_port_config_t pcfg;
        bcm_port_t p;

        printf("NOSAIC-DIAG: bcm_port_config_get...\n"); fflush(stdout);
        rv = bcm_port_config_get(unit, &pcfg);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: bcm_port_config_get failed rv=%d\n", rv); fflush(stdout);
            return nosaic_bcm_rv_to_sai(rv);
        }
        g_nosaic_switch.front_panel_ports = pcfg.port;

        /* pcfg.port ("mask of all front panel ports") is this chip's own
         * static port-topology map, and on this board it counts 72, not
         * the 54 real, independently usable ports: every 40G QSFP cage's
         * other three lanes (e.g. 50/51/52 alongside 49's cage) get their
         * own BCM port number even though they're bonded into the cage's
         * one 40G port, not separate ports. nosaic-switch's own portmap.conf
         * already carries this exact fact, per its header comment ("The
         * vendor declares all 72 and marks the subsidiaries `:10:i`,
         * inactive") -- and config.bcm here has the identical
         * `portmap_<n>.0=<...>:i` entries for the same 18 ports, so this
         * reads the same property rather than re-deriving the list. Without
         * this, every SAI_SWITCH_ATTR_PORT_LIST caller either overflows a
         * reasonably-sized buffer (the 64-port test harness did, rv -8) or,
         * worse, create_port()/the default bridge's VLAN membership in
         * sai_port.c/sai_bridge.c would treat a subsidiary lane as if it
         * were a real, independently administrable port. */
        BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
            char key[24];
            const char *val;
            size_t len;

            snprintf(key, sizeof(key), "portmap_%d.0", p);
            val = soc_property_get_str(unit, key);
            if (val == NULL) {
                continue;
            }
            len = strlen(val);
            if (len >= 2 && val[len - 2] == ':' && val[len - 1] == 'i') {
                BCM_PBMP_PORT_REMOVE(g_nosaic_switch.front_panel_ports, p);
            }
        }

        BCM_PBMP_CLEAR(g_nosaic_switch.claimed_ports);
    }

    /* Ported from nosaic-switch's own datapath/td2/sdk.c: linkscan is
     * enabled once, here, before any port is brought up -- not something
     * bcm_init() turns on by itself. bcm_port_link_status_get() (used by
     * SAI_PORT_ATTR_OPER_STATUS) falls back to a direct PHY read when
     * linkscan is off, so its absence was not expected to make a working
     * link invisible; carried forward anyway since nosaic-switch's own
     * working bring-up never runs without it, and this SAI has no reason
     * to be the first to try. */
    printf("NOSAIC-DIAG: bcm_linkscan_enable_set...\n"); fflush(stdout);
    rv = bcm_linkscan_enable_set(unit, 250000);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_linkscan_enable_set failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    /* The actual missing piece, per nosaic-switch's own sdk.c comment
     * ("EVERY PORT NEEDS A LINKSCAN MODE, AND THIS IS THE CALL THAT MAKES
     * TRANSMIT WORK"): a port with no linkscan mode is not in the link
     * bitmap linkscan maintains. bcm_esw_port_link_status_get()'s own
     * fallback, read from the SDK source, queries bcm_esw_linkscan_mode_get()
     * and takes the HW-read path only when that mode is HW -- with no mode
     * set at all (BCM_LINKSCAN_MODE_NONE, the default), it takes the
     * software path instead, which is what was producing a stuck DOWN read
     * even with real signal detect on the wire. Also gates transmit
     * entirely (src/bcm/common/tx.c ANDs against this same bitmap) --
     * nosaic-switch's own history: ports that linked and negotiated still
     * passed zero real frames until this was added. */
    printf("NOSAIC-DIAG: bcm_linkscan_mode_set_pbm...\n"); fflush(stdout);
    rv = bcm_linkscan_mode_set_pbm(unit, g_nosaic_switch.front_panel_ports,
                                    BCM_LINKSCAN_MODE_HW);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_linkscan_mode_set_pbm failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    /* bcm_init() does not turn this on by itself: bcm_l3_egress_create()
     * (sai_next_hop.c) hard-rejects every call with BCM_E_DISABLED
     * until it is, found by reading
     * src/bcm/esw/firebolt/l3.c's bcm_xgs3_l3_egress_create() after this
     * failed on real hardware. */
    printf("NOSAIC-DIAG: bcm_switch_control_set(L3EgressMode)...\n"); fflush(stdout);
    rv = bcm_switch_control_set(unit, bcmSwitchL3EgressMode, 1);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_switch_control_set(L3EgressMode) failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    /* ECMP hashing: RTAG7 over the IPv4 5-tuple. bcm_init() leaves the
     * legacy multipath hash on; on hardware it sent every flow from one
     * source down the same member, even with ECMP_HASH_USE_DIP set (six
     * destinations, one link). Recipe from the SDK's own
     * examples/xgs/helix5/rtag7/l3_rtag7_ecmp.c. */
    {
        static const struct { bcm_switch_control_t c; int v; const char *n; } h[] = {
            { bcmSwitchHashUseFlowSelEcmp, 0, "UseFlowSelEcmp" },
            { bcmSwitchHashIP4Field0, BCM_HASH_FIELD_PROTOCOL | BCM_HASH_FIELD_DSTL4 |
                BCM_HASH_FIELD_SRCL4 | BCM_HASH_FIELD_IP4DST_LO | BCM_HASH_FIELD_IP4DST_HI |
                BCM_HASH_FIELD_IP4SRC_LO | BCM_HASH_FIELD_IP4SRC_HI, "IP4Field0" },
            { bcmSwitchHashIP4TcpUdpField0, BCM_HASH_FIELD_PROTOCOL | BCM_HASH_FIELD_DSTL4 |
                BCM_HASH_FIELD_SRCL4 | BCM_HASH_FIELD_IP4DST_LO | BCM_HASH_FIELD_IP4DST_HI |
                BCM_HASH_FIELD_IP4SRC_LO | BCM_HASH_FIELD_IP4SRC_HI, "IP4TcpUdpField0" },
            { bcmSwitchHashIP4TcpUdpPortsEqualField0, BCM_HASH_FIELD_PROTOCOL |
                BCM_HASH_FIELD_DSTL4 | BCM_HASH_FIELD_SRCL4 | BCM_HASH_FIELD_IP4DST_LO |
                BCM_HASH_FIELD_IP4DST_HI | BCM_HASH_FIELD_IP4SRC_LO |
                BCM_HASH_FIELD_IP4SRC_HI, "IP4TcpUdpPortsEqualField0" },
            { bcmSwitchHashSeed0, 0x33333333, "Seed0" },
            { bcmSwitchHashField0PreProcessEnable, 1, "Field0PreProcess" },
            { bcmSwitchHashField0Config, BCM_HASH_FIELD_CONFIG_CRC32LO, "Field0Config" },
            { bcmSwitchHashField0Config1, BCM_HASH_FIELD_CONFIG_CRC32HI, "Field0Config1" },
        };
        int hc = 0;
        unsigned k;
        for (k = 0; k < sizeof(h) / sizeof(h[0]); k++) {
            rv = bcm_switch_control_set(unit, h[k].c, h[k].v);
            if (BCM_FAILURE(rv)) {
                printf("NOSAIC-DIAG: hash %s rv=%d (%s)\n", h[k].n, rv, bcm_errmsg(rv));
            }
        }
        (void)bcm_switch_control_get(unit, bcmSwitchHashControl, &hc);
        rv = bcm_switch_control_set(unit, bcmSwitchHashControl,
                hc | BCM_HASH_CONTROL_ECMP_ENHANCE);
        printf("NOSAIC-DIAG: HashControl 0x%x -> +ECMP_ENHANCE rv=%d\n", hc, rv);
        fflush(stdout);
    }

    nosaic_cpu_debug_start();

    /* SAI ports start admin-down (SAI_PORT_ATTR_ADMIN_STATE defaults to
     * false); bcm_init() leaves them enabled. orchagent only sets what
     * differs from what it reads back, so without this it never enables
     * -- and never brings up -- a port bcm_init() already enabled. */
    {
        bcm_port_t p;
        BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
            (void)bcm_port_enable_set(unit, p, 0);
        }
    }

    rv = bcm_linkscan_register(unit, nosaic_linkscan_cb);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_linkscan_register failed rv=%d\n", rv); fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    nosaic_fdb_events_start(unit);

    printf("NOSAIC-DIAG: do_attach complete\n"); fflush(stdout);
    return SAI_STATUS_SUCCESS;
}

/* Linkscan -> SAI_SWITCH_ATTR_PORT_STATE_CHANGE_NOTIFY. Runs on the SDK's
 * linkscan thread; syncd's notification handler only queues the event.
 * The link state is re-read through the API rather than taken from
 * bcm_port_info_t, whose layout this library can't trust to match the
 * SDK's build (same reason as the SOC_INFO() note in sai_port.c). */
static void nosaic_linkscan_cb(int unit, bcm_port_t port, bcm_port_info_t *info)
{
    sai_port_oper_status_notification_t n;
    sai_port_state_change_notification_fn cb = g_nosaic_switch.port_state_change_cb;
    int st = BCM_PORT_LINK_STATUS_DOWN;

    (void)info;
    /* Before the notification check: the panel should follow link even if
     * nobody has registered for port events yet. */
    if (BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, port)) {
        int up = BCM_PORT_LINK_STATUS_DOWN;

        if (BCM_SUCCESS(bcm_port_link_status_get(unit, port, &up))) {
            nosaic_phybus_link_changed(port, up == BCM_PORT_LINK_STATUS_UP);
        }
        nosaic_port_led_update(unit, port);
    }
    if (cb == NULL || !BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, port)) {
        return;
    }
    if (BCM_FAILURE(bcm_port_link_status_get(unit, port, &st))) {
        return;
    }
    {
        /* Copper behind the board controller's PHY bus: the SDK's link is
         * up on every port, cabled or not, and the real answer is phybus's
         * (link with a negotiated speed). phybus also reports a link that
         * becomes real, which raises no event here. */
        int real = nosaic_phybus_link_real(port);
        if (real >= 0) {
            st = real ? BCM_PORT_LINK_STATUS_UP : BCM_PORT_LINK_STATUS_DOWN;
        }
    }
    memset(&n, 0, sizeof(n));
    n.port_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, port);
    n.port_state = (st == BCM_PORT_LINK_STATUS_UP) ? SAI_PORT_OPER_STATUS_UP
                                                   : SAI_PORT_OPER_STATUS_DOWN;
    cb(1, &n);
}

void nosaic_port_oper_notify(bcm_port_t port, int up)
{
    sai_port_oper_status_notification_t n;
    sai_port_state_change_notification_fn cb = g_nosaic_switch.port_state_change_cb;

    if (cb == NULL || !BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, port)) {
        return;
    }
    memset(&n, 0, sizeof(n));
    n.port_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, port);
    n.port_state = up ? SAI_PORT_OPER_STATUS_UP : SAI_PORT_OPER_STATUS_DOWN;
    cb(1, &n);
}

/* Returns 1 if attr is a notification-pointer attribute this library
 * accepts (stored or deliberately ignored), 0 otherwise. */
static int nosaic_switch_apply_notify_attr(const sai_attribute_t *attr)
{
    switch (attr->id) {
    case SAI_SWITCH_ATTR_PORT_STATE_CHANGE_NOTIFY:
        g_nosaic_switch.port_state_change_cb =
            (sai_port_state_change_notification_fn)attr->value.ptr;
        return 1;
    case SAI_SWITCH_ATTR_FDB_EVENT_NOTIFY:
        g_nosaic_switch.fdb_event_cb =
            (sai_fdb_event_notification_fn)attr->value.ptr;
        return 1;
    case SAI_SWITCH_ATTR_SWITCH_SHUTDOWN_REQUEST_NOTIFY:
        g_nosaic_switch.shutdown_request_cb =
            (sai_switch_shutdown_request_notification_fn)attr->value.ptr;
        return 1;
    case SAI_SWITCH_ATTR_SWITCH_STATE_CHANGE_NOTIFY:
    case SAI_SWITCH_ATTR_PACKET_EVENT_NOTIFY:
    case SAI_SWITCH_ATTR_QUEUE_PFC_DEADLOCK_NOTIFY:
    case SAI_SWITCH_ATTR_BFD_SESSION_STATE_CHANGE_NOTIFY:
    case SAI_SWITCH_ATTR_TAM_EVENT_NOTIFY:
    case SAI_SWITCH_ATTR_PORT_HOST_TX_READY_NOTIFY:
    case SAI_SWITCH_ATTR_TWAMP_SESSION_EVENT_NOTIFY:
    case SAI_SWITCH_ATTR_SWITCH_ASIC_SDK_HEALTH_EVENT_NOTIFY:
    case SAI_SWITCH_ATTR_NAT_EVENT_NOTIFY:
    case SAI_SWITCH_ATTR_IPSEC_SA_STATUS_CHANGE_NOTIFY:
        return 1; /* nothing on this chip/scaffold would ever raise these */
    default:
        return 0;
    }
}

static sai_status_t nosaic_create_switch(
        sai_object_id_t *switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    sai_status_t status;
    uint32_t i;

    if (switch_id == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }

    /* SAI_SWITCH_ATTR_INIT_SWITCH is the only attribute this scaffold
     * reads. Everything else (hardware info, warm-boot flags, notify
     * callbacks) is a later problem -- one unit, cold boot, no callbacks
     * wired up yet. */
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_SWITCH_ATTR_INIT_SWITCH &&
            !attr_list[i].value.booldata) {
            return SAI_STATUS_NOT_IMPLEMENTED; /* attach to existing: no */
        }
        if (attr_list[i].id == SAI_SWITCH_ATTR_SRC_MAC_ADDRESS) {
            memcpy(g_nosaic_switch.src_mac, attr_list[i].value.mac,
                   sizeof(sai_mac_t));
        }
        (void)nosaic_switch_apply_notify_attr(&attr_list[i]);
    }

    status = do_attach(g_nosaic_switch.bcm_unit);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    g_nosaic_switch.attached = 1;
    *switch_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_SWITCH, 0,
                                 g_nosaic_switch.bcm_unit);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_switch(
        sai_object_id_t switch_id)
{
    (void)switch_id;
    if (!g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }
    /* bcm_detach()/soc_detach() intentionally not called yet -- no test
     * has needed a clean teardown-and-reattach cycle in the same process,
     * and OpenBCM's own detach path is untested territory here. */
    g_nosaic_switch.attached = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_switch_attribute(
        sai_object_id_t switch_id,
        const sai_attribute_t *attr)
{
    (void)switch_id;
    switch (attr->id) {
    case SAI_SWITCH_ATTR_SRC_MAC_ADDRESS:
        memcpy(g_nosaic_switch.src_mac, attr->value.mac, sizeof(sai_mac_t));
        return SAI_STATUS_SUCCESS;
    default:
        return nosaic_switch_apply_notify_attr(attr) ? SAI_STATUS_SUCCESS
                                                     : SAI_STATUS_NOT_IMPLEMENTED;
    }
}

/*
 * The switch die's temperature monitors, for orchagent's ASIC sensor poller
 * (SAI_SWITCH_ATTR_TEMP_LIST / MAX_TEMP / AVERAGE_TEMP -> STATE_DB
 * ASIC_TEMPERATURE_INFO).
 *
 * This is the hottest part of the board and no i2c sensor can see it: on
 * the N3172TQ NX-OS records the die at 56 C idle while the three board
 * diodes sit at 31-38, and the die trips at 100. Same SDK call as NOSaic's
 * datapath/common/query.c "asic.temp". The SDK reports 0.1 C units; SAI
 * wants whole degrees C.
 *
 * A monitor that has never been read reports 0, so that is treated as
 * "no reading" rather than averaged in as zero degrees.
 */
/* TD2 has nine (TOP_PVTMON_RESULT_0..8 in soc/esw/trident2.c); NOSaic's
 * mon[8] silently drops the ninth. The SDK caps its answer at this size. */
#define NOSAIC_TEMP_MON_MAX 16

static int nosaic_temp_read(int *temps_c, int *n_out)
{
    bcm_switch_temperature_monitor_t mon[NOSAIC_TEMP_MON_MAX];
    int n = 0, k, rv;

    rv = bcm_switch_temperature_monitor_get(g_nosaic_switch.bcm_unit,
                                            NOSAIC_TEMP_MON_MAX, mon, &n);
    if (rv != BCM_E_NONE)
        return rv;
    if (n < 0)
        n = 0;
    if (n > NOSAIC_TEMP_MON_MAX)
        n = NOSAIC_TEMP_MON_MAX;
    for (k = 0; k < n; k++)
        temps_c[k] = mon[k].curr / 10;
    *n_out = n;
    return BCM_E_NONE;
}

static sai_status_t nosaic_get_temp_attr(sai_attribute_t *attr)
{
    int temps[NOSAIC_TEMP_MON_MAX];
    int n = 0, k, valid = 0, max = 0, sum = 0;

    if (!g_nosaic_switch.attached)
        return SAI_STATUS_UNINITIALIZED;
    if (nosaic_temp_read(temps, &n) != BCM_E_NONE)
        return SAI_STATUS_FAILURE;

    switch (attr->id) {
    case SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS:
        attr->value.u8 = (uint8_t)n;
        return SAI_STATUS_SUCCESS;
    case SAI_SWITCH_ATTR_TEMP_LIST:
        if (attr->value.s32list.count < (uint32_t)n) {
            attr->value.s32list.count = (uint32_t)n;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        for (k = 0; k < n; k++)
            attr->value.s32list.list[k] = temps[k];
        attr->value.s32list.count = (uint32_t)n;
        return SAI_STATUS_SUCCESS;
    default:
        break;
    }

    for (k = 0; k < n; k++) {
        if (temps[k] <= 0)
            continue;
        if (!valid || temps[k] > max)
            max = temps[k];
        sum += temps[k];
        valid++;
    }
    if (!valid)
        return SAI_STATUS_FAILURE;
    if (attr->id == SAI_SWITCH_ATTR_MAX_TEMP)
        attr->value.s32 = max;
    else
        attr->value.s32 = sum / valid;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_get_switch_attribute(
        sai_object_id_t switch_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    uint32_t i;
    (void)switch_id;

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_SWITCH_ATTR_INIT_SWITCH:
            attr_list[i].value.booldata = g_nosaic_switch.attached ? true : false;
            break;
        case SAI_SWITCH_ATTR_PORT_NUMBER: {
            uint32_t count;
            BCM_PBMP_COUNT(g_nosaic_switch.front_panel_ports, count);
            attr_list[i].value.u32 = count;
            break;
        }
        case SAI_SWITCH_ATTR_PORT_LIST: {
            uint32_t actual = 0;
            bcm_port_t p;
            BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
                actual++;
            }
            if (attr_list[i].value.objlist.count < actual) {
                attr_list[i].value.objlist.count = actual;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            actual = 0;
            BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
                attr_list[i].value.objlist.list[actual++] =
                    NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p);
            }
            attr_list[i].value.objlist.count = actual;
            break;
        }
        case SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID:
            /* The one implicit default bridge sai_bridge.c's own
             * create_bridge refuses to duplicate -- handle 1 is just a
             * fixed constant, not a real bcm_* allocation of any kind. */
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE, 0, 1);
            break;
        case SAI_SWITCH_ATTR_SRC_MAC_ADDRESS:
            memcpy(attr_list[i].value.mac, g_nosaic_switch.src_mac,
                   sizeof(sai_mac_t));
            break;
        case SAI_SWITCH_ATTR_CPU_PORT:
            /* BCM port 0 is the CMIC (CPU) port on TD2. Constant, not
             * CMIC_PORT(): SOC_INFO() reads garbage from this library
             * (see the HW_LANE_LIST comment in sai_port.c). */
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0,
                    0);
            break;
        case SAI_SWITCH_ATTR_DEFAULT_VLAN_ID:
            /* VLAN 1 exists from bcm_init(); same handle == vid encoding
             * sai_vlan.c uses. */
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 0, 1);
            break;
        case SAI_SWITCH_ATTR_DEFAULT_STP_INST_ID: {
            bcm_stg_t stg;
            int rv = bcm_stg_default_get(g_nosaic_switch.bcm_unit, &stg);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_STP, 0, stg);
            break;
        }
        case SAI_SWITCH_ATTR_MAX_STP_INSTANCE: {
            int cnt;
            int rv = bcm_stg_count_get(g_nosaic_switch.bcm_unit, &cnt);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.u32 = (uint32_t)cnt;
            break;
        }
        case SAI_SWITCH_ATTR_ACL_ENTRY_MINIMUM_PRIORITY:
            attr_list[i].value.u32 = 1;
            break;
        case SAI_SWITCH_ATTR_ACL_ENTRY_MAXIMUM_PRIORITY:
            /* TD2's FP entry priority is a plain int; sai_acl.c passes the
             * SAI priority through, so any sane span works. */
            attr_list[i].value.u32 = 16383;
            break;
        case SAI_SWITCH_ATTR_MAX_ACL_ACTION_COUNT:
            attr_list[i].value.u32 = 16;
            break;
        case SAI_SWITCH_ATTR_TOTAL_BUFFER_SIZE:
            /* KB. Trident2's MMU: 12 MB of packet buffer (datasheet). */
            attr_list[i].value.u64 = 12 * 1024;
            break;
        case SAI_SWITCH_ATTR_QOS_MAX_NUMBER_OF_TRAFFIC_CLASSES:
            attr_list[i].value.u8 = 16;
            break;
        case SAI_SWITCH_ATTR_QOS_DEFAULT_TC:
            attr_list[i].value.u8 = 0;
            break;
        case SAI_SWITCH_ATTR_ACL_STAGE_INGRESS:
        case SAI_SWITCH_ATTR_ACL_STAGE_EGRESS: {
            sai_status_t st = nosaic_acl_stage_capability(
                attr_list[i].id == SAI_SWITCH_ATTR_ACL_STAGE_INGRESS,
                &attr_list[i].value.aclcapability);
            if (st != SAI_STATUS_SUCCESS) {
                return st;
            }
            break;
        }
        case SAI_SWITCH_ATTR_DEFAULT_TRAP_GROUP:
            /* sai_hostif.c's implicit group 0 -- what a trap with no
             * TRAP_GROUP attribute already lands in. */
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, 0, 0);
            break;
        case SAI_SWITCH_ATTR_NUMBER_OF_ECMP_GROUPS:
            /* sai_next_hop_group.c's table size, well under TD2's own. */
            attr_list[i].value.s32 = 256;
            break;
        case SAI_SWITCH_ATTR_MAX_ECMP_MEMBER_COUNT:
            attr_list[i].value.u32 = 64; /* NOSAIC_NHG_MAX_PATHS */
            break;
        case SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID:
            /* vrf 0 == BCM_L3_VRF_DEFAULT -- see sai_virtual_router.c's
             * file header for why this needs no allocation either. */
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, 0, 0);
            break;
        case SAI_SWITCH_ATTR_MAX_NUMBER_OF_TEMP_SENSORS:
        case SAI_SWITCH_ATTR_TEMP_LIST:
        case SAI_SWITCH_ATTR_MAX_TEMP:
        case SAI_SWITCH_ATTR_AVERAGE_TEMP: {
            sai_status_t st = nosaic_get_temp_attr(&attr_list[i]);
            if (st != SAI_STATUS_SUCCESS)
                return st;
            break;
        }
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_stats(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_switch_api_t nosaic_switch_api = {
    .create_switch               = nosaic_create_switch,
    .remove_switch                = nosaic_remove_switch,
    .set_switch_attribute          = nosaic_set_switch_attribute,
    .get_switch_attribute          = nosaic_get_switch_attribute,
    .get_switch_stats              = (sai_get_switch_stats_fn)nosaic_not_implemented_stats,
    .get_switch_stats_ext          = (sai_get_switch_stats_ext_fn)nosaic_not_implemented_stats,
    .clear_switch_stats            = (sai_clear_switch_stats_fn)nosaic_not_implemented_stats,
    .switch_mdio_read              = (sai_switch_mdio_read_fn)nosaic_not_implemented_stats,
    .switch_mdio_write             = (sai_switch_mdio_write_fn)nosaic_not_implemented_stats,
    .create_switch_tunnel          = (sai_create_switch_tunnel_fn)nosaic_not_implemented_stats,
    .remove_switch_tunnel          = (sai_remove_switch_tunnel_fn)nosaic_not_implemented_stats,
    .set_switch_tunnel_attribute   = (sai_set_switch_tunnel_attribute_fn)nosaic_not_implemented_stats,
    .get_switch_tunnel_attribute   = (sai_get_switch_tunnel_attribute_fn)nosaic_not_implemented_stats,
    .switch_mdio_cl22_read         = (sai_switch_mdio_cl22_read_fn)nosaic_not_implemented_stats,
    .switch_mdio_cl22_write        = (sai_switch_mdio_cl22_write_fn)nosaic_not_implemented_stats,
};
