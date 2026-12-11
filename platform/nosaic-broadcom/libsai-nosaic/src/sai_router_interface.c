/* sai_router_interface_api_t: TYPE_PORT (routed front-panel port),
 * TYPE_VLAN (SVI) and TYPE_LOOPBACK (software only), translated into
 * bcm_l3_intf_create/delete/get.
 *
 * TYPE_PORT: on this chip an L3 interface is VLAN-keyed (bcm_l3_intf_t
 * has no port field), so a routed port is an L3 interface on a VLAN of
 * its own -- vid NOSAIC_RIF_PORT_VID_BASE + port -- with the port an
 * untagged member, the CPU a member (so floods such as ARP requests
 * reach the host netdev), the port taken out of VLAN 1 and its PVID
 * moved to the new VLAN. Same recipe nosaic-switch's tapbridge.c uses on
 * this silicon. Those vids (4001..4093) are therefore not available to
 * SONiC VLAN config while the port is routed.
 *
 * TYPE_PORT on a LAG (PORT_ID a SAI_OBJECT_TYPE_LAG): the same recipe on
 * vid NOSAIC_RIF_LAG_VID_BASE + LAG index (3968..3999), applied by
 * sai_lag.c to every member port, including ones that join later. The
 * RIF's egress "port" is then the LAG's trunk gport, which
 * bcm_l3_egress_create resolves to a TGID itself.
 *
 * MY_STATION: the chip only routes a frame whose destination MAC has a
 * station entry, so each distinct RIF MAC gets one (refcounted -- every
 * RIF normally shares the switch MAC), plus, once, the 01:00:5e/24 and
 * 33:33/16 multicast entries nosaic-switch's l3sync.c documents as
 * needed to keep multicast control traffic terminating.
 *
 * Punt egress: nosaic_punt_egress() is one BCM_L3_L2TOCPU egress object
 * on an L3 interface of its own (vid NOSAIC_PUNT_VID, CPU-only VLAN);
 * sai_route.c points IP2ME host entries and connected-subnet routes at
 * it.
 *
 * Object id handle: the real bcm_if_t (l3a_intf_id) for VLAN/PORT RIFs,
 * so get_router_interface_attribute can read hardware back; a side table
 * keeps what hardware can't say (type, port, station id).
 */
#include "sai_nosaic_internal.h"

#include <bcm/l3.h>
#include <bcm/l2.h>
#include <bcm/vlan.h>
#include <bcm/port.h>
#include <bcm/stg.h>
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>

#define NOSAIC_RIF_PORT_VID_BASE 4000
#define NOSAIC_RIF_PORT_MAX      93     /* vid 4093; 4094 is the punt vid */
#define NOSAIC_PUNT_VID          4094
#define NOSAIC_RIF_LAG_VID_BASE  3968   /* + LAG index, < NOSAIC_MAX_LAG */
#define NOSAIC_MAX_HW_RIF        128
#define NOSAIC_CPU_PORT          0

typedef struct {
    int used;
    sai_router_interface_type_t type;
    bcm_if_t intf;
    bcm_port_t port;     /* TYPE_PORT only: endpoint (port or LAG), else -1 */
    bcm_vlan_t vid;
    bcm_mac_t mac;
    int station_id;      /* -1: none held by this RIF */
} nosaic_hw_rif_t;

static nosaic_hw_rif_t g_hw_rif[NOSAIC_MAX_HW_RIF];

static nosaic_hw_rif_t *nosaic_hw_rif_find(bcm_if_t intf)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_HW_RIF; i++) {
        if (g_hw_rif[i].used && g_hw_rif[i].intf == intf) {
            return &g_hw_rif[i];
        }
    }
    return NULL;
}

static nosaic_hw_rif_t *nosaic_hw_rif_alloc(void)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_HW_RIF; i++) {
        if (!g_hw_rif[i].used) {
            memset(&g_hw_rif[i], 0, sizeof(g_hw_rif[i]));
            g_hw_rif[i].used = 1;
            g_hw_rif[i].port = -1;
            g_hw_rif[i].station_id = -1;
            return &g_hw_rif[i];
        }
    }
    return NULL;
}

/* MY_STATION for a RIF MAC: one entry per distinct MAC, owned by the
 * first RIF that needed it and handed on when that RIF goes away. */
static void nosaic_station_acquire(nosaic_hw_rif_t *r)
{
    static int mc_done;
    bcm_l2_station_t st;
    int i, id, rv, unit = g_nosaic_switch.bcm_unit;

    for (i = 0; i < NOSAIC_MAX_HW_RIF; i++) {
        if (&g_hw_rif[i] != r && g_hw_rif[i].used && g_hw_rif[i].station_id >= 0 &&
            memcmp(g_hw_rif[i].mac, r->mac, sizeof(bcm_mac_t)) == 0) {
            break; /* already present */
        }
    }
    if (i == NOSAIC_MAX_HW_RIF) {
        bcm_l2_station_t_init(&st);
        memcpy(st.dst_mac, r->mac, sizeof(bcm_mac_t));
        memset(st.dst_mac_mask, 0xff, sizeof(bcm_mac_t));
        st.flags = BCM_L2_STATION_IPV4 | BCM_L2_STATION_IPV6 |
                   BCM_L2_STATION_ARP_RARP;
        rv = bcm_l2_station_add(unit, &id, &st);
        if (rv == BCM_E_NONE) {
            r->station_id = id;
        } else {
            printf("NOSAIC-DIAG: bcm_l2_station_add(router mac) rv=%d (%s)\n",
                   rv, bcm_errmsg(rv));
        }
    }
    if (!mc_done) {
        static const bcm_mac_t mc4 = {0x01, 0x00, 0x5e, 0, 0, 0};
        static const bcm_mac_t mc4m = {0xff, 0xff, 0xff, 0, 0, 0};
        static const bcm_mac_t mc6 = {0x33, 0x33, 0, 0, 0, 0};
        static const bcm_mac_t mc6m = {0xff, 0xff, 0, 0, 0, 0};
        bcm_l2_station_t_init(&st);
        memcpy(st.dst_mac, mc4, 6);
        memcpy(st.dst_mac_mask, mc4m, 6);
        st.flags = BCM_L2_STATION_IPV4 | BCM_L2_STATION_ARP_RARP;
        rv = bcm_l2_station_add(unit, &id, &st);
        if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
            printf("NOSAIC-DIAG: bcm_l2_station_add(01:00:5e) rv=%d\n", rv);
        }
        bcm_l2_station_t_init(&st);
        memcpy(st.dst_mac, mc6, 6);
        memcpy(st.dst_mac_mask, mc6m, 6);
        st.flags = BCM_L2_STATION_IPV6;
        rv = bcm_l2_station_add(unit, &id, &st);
        if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
            printf("NOSAIC-DIAG: bcm_l2_station_add(33:33) rv=%d\n", rv);
        }
        mc_done = 1;
    }
    fflush(stdout);
}

static void nosaic_station_release(nosaic_hw_rif_t *r)
{
    int i;
    if (r->station_id < 0) {
        return;
    }
    for (i = 0; i < NOSAIC_MAX_HW_RIF; i++) {
        if (&g_hw_rif[i] != r && g_hw_rif[i].used && g_hw_rif[i].station_id < 0 &&
            memcmp(g_hw_rif[i].mac, r->mac, sizeof(bcm_mac_t)) == 0) {
            g_hw_rif[i].station_id = r->station_id; /* hand it on */
            r->station_id = -1;
            return;
        }
    }
    bcm_l2_station_delete(g_nosaic_switch.bcm_unit, r->station_id);
    r->station_id = -1;
}

/* The routed port's own VLAN: port untagged + CPU, out of VLAN 1, PVID. */
static int nosaic_port_rif_vlan_setup(bcm_port_t port, bcm_vlan_t vid)
{
    int unit = g_nosaic_switch.bcm_unit;
    bcm_pbmp_t pbm, upbm, one;
    int rv;

    rv = bcm_vlan_create(unit, vid);
    if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
        return rv;
    }
    BCM_PBMP_CLEAR(pbm);
    BCM_PBMP_CLEAR(upbm);
    BCM_PBMP_PORT_ADD(pbm, port);
    BCM_PBMP_PORT_ADD(pbm, NOSAIC_CPU_PORT);
    BCM_PBMP_PORT_ADD(upbm, port);
    rv = bcm_vlan_port_add(unit, vid, pbm, upbm);
    if (BCM_FAILURE(rv)) {
        return rv;
    }
    BCM_PBMP_CLEAR(one);
    BCM_PBMP_PORT_ADD(one, port);
    (void)bcm_vlan_port_remove(unit, 1, one); /* usually already out */
    rv = bcm_port_untagged_vlan_set(unit, port, vid);
    if (BCM_FAILURE(rv)) {
        return rv;
    }
    rv = bcm_vlan_stp_set(unit, vid, port, BCM_STG_STP_FORWARD);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_vlan_stp_set(vid=%d, port=%d) rv=%d\n",
               vid, port, rv);
        fflush(stdout);
    }
    return BCM_E_NONE;
}

static void nosaic_port_rif_vlan_teardown(bcm_port_t port, bcm_vlan_t vid)
{
    int unit = g_nosaic_switch.bcm_unit;
    if (NOSAIC_EP_IS_LAG(port)) {
        nosaic_lag_rif_detach(port);
    } else {
        (void)bcm_port_untagged_vlan_set(unit, port, 1);
    }
    (void)bcm_vlan_destroy(unit, vid);
}

/* A routed LAG's VLAN: the CPU a member here, the member ports by sai_lag.c. */
static int nosaic_lag_rif_vlan_setup(int ep, bcm_vlan_t vid)
{
    int unit = g_nosaic_switch.bcm_unit;
    bcm_pbmp_t pbm, upbm;
    int rv;

    rv = bcm_vlan_create(unit, vid);
    if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
        return rv;
    }
    BCM_PBMP_CLEAR(pbm);
    BCM_PBMP_CLEAR(upbm);
    BCM_PBMP_PORT_ADD(pbm, NOSAIC_CPU_PORT);
    rv = bcm_vlan_port_add(unit, vid, pbm, upbm);
    if (BCM_FAILURE(rv)) {
        return rv;
    }
    return nosaic_lag_rif_attach(ep, vid);
}

int nosaic_rif_hw_get(sai_object_id_t rif_oid, nosaic_rif_hw_t *out)
{
    nosaic_hw_rif_t *r;
    bcm_l3_intf_t intf;

    if (NOSAIC_OID_TYPE(rif_oid) != SAI_OBJECT_TYPE_ROUTER_INTERFACE ||
        (NOSAIC_OID_HANDLE(rif_oid) & (1ULL << 40))) { /* LOOPBACK bit */
        return -1;
    }
    r = nosaic_hw_rif_find((bcm_if_t)NOSAIC_OID_HANDLE(rif_oid));
    if (r == NULL) {
        return -1;
    }
    bcm_l3_intf_t_init(&intf);
    intf.l3a_intf_id = r->intf;
    if (BCM_FAILURE(bcm_l3_intf_get(g_nosaic_switch.bcm_unit, &intf))) {
        return -1;
    }
    out->type = r->type;
    out->intf = r->intf;
    out->vrf = intf.l3a_vrf;
    out->vid = r->vid;
    out->port = NOSAIC_EP_IS_LAG(r->port) ? (bcm_port_t)nosaic_lag_gport(r->port)
                                          : r->port;
    return 0;
}

bcm_if_t nosaic_punt_egress(void)
{
    static bcm_if_t punt_egress = -1;
    int unit = g_nosaic_switch.bcm_unit;
    bcm_l3_intf_t intf;
    bcm_l3_egress_t egr;
    bcm_pbmp_t pbm, upbm;
    bcm_if_t eg;
    int rv;

    if (punt_egress >= 0) {
        return punt_egress;
    }
    rv = bcm_vlan_create(unit, NOSAIC_PUNT_VID);
    if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
        printf("NOSAIC-DIAG: punt vlan create rv=%d\n", rv);
        fflush(stdout);
        return -1;
    }
    BCM_PBMP_CLEAR(pbm);
    BCM_PBMP_CLEAR(upbm);
    BCM_PBMP_PORT_ADD(pbm, NOSAIC_CPU_PORT);
    (void)bcm_vlan_port_add(unit, NOSAIC_PUNT_VID, pbm, upbm);

    bcm_l3_intf_t_init(&intf);
    intf.l3a_vid = NOSAIC_PUNT_VID;
    memcpy(intf.l3a_mac_addr, g_nosaic_switch.src_mac, sizeof(bcm_mac_t));
    rv = bcm_l3_intf_create(unit, &intf);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: punt l3 intf create rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return -1;
    }
    bcm_l3_egress_t_init(&egr);
    egr.intf = intf.l3a_intf_id;
    egr.vlan = NOSAIC_PUNT_VID;
    egr.port = NOSAIC_CPU_PORT;
    egr.flags = BCM_L3_L2TOCPU;
    rv = bcm_l3_egress_create(unit, 0, &egr, &eg);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: punt egress create rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return -1;
    }
    printf("NOSAIC-DIAG: punt egress %d (intf %d, vid %d)\n",
           eg, intf.l3a_intf_id, NOSAIC_PUNT_VID);
    fflush(stdout);
    punt_egress = eg;
    return eg;
}

/* A second, identical CPU egress object used only by glean routes, so the
 * field processor can tell glean punts (NEIGHBOR_MISS) from IP2ME punts by
 * egress object and give each its own CPU queue (sai_hostif.c). */
bcm_if_t nosaic_glean_egress(void)
{
    static bcm_if_t glean_egress = -1;
    bcm_l3_egress_t egr;
    bcm_if_t punt, eg;
    int rv;

    if (glean_egress >= 0) {
        return glean_egress;
    }
    if ((punt = nosaic_punt_egress()) < 0) {
        return -1;
    }
    bcm_l3_egress_t_init(&egr);
    rv = bcm_l3_egress_get(g_nosaic_switch.bcm_unit, punt, &egr);
    if (BCM_SUCCESS(rv)) {
        egr.flags = BCM_L3_L2TOCPU;
        rv = bcm_l3_egress_create(g_nosaic_switch.bcm_unit, 0, &egr, &eg);
    }
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: glean egress create rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return -1;
    }
    printf("NOSAIC-DIAG: glean egress %d\n", eg);
    fflush(stdout);
    glean_egress = eg;
    return eg;
}

/* LOOPBACK RIFs (orchagent creates one at startup for its underlay) have
 * no hardware representation on TD2 -- host routes to loopback addresses
 * are trapped to the CPU by the route itself. They're kept as software
 * objects, flagged in the handle so they never collide with a real
 * bcm_if_t (those are small integers). */
#define NOSAIC_RIF_LOOPBACK_BIT  (1ULL << 40)
#define NOSAIC_MAX_LOOPBACK_RIF  16

static struct {
    int used;
    int vrf;
} g_loopback_rif[NOSAIC_MAX_LOOPBACK_RIF];

static int nosaic_rif_loopback_idx(sai_object_id_t oid)
{
    uint64_t h = NOSAIC_OID_HANDLE(oid);
    uint64_t idx;
    if (!(h & NOSAIC_RIF_LOOPBACK_BIT)) {
        return -1;
    }
    idx = h & ~NOSAIC_RIF_LOOPBACK_BIT;
    if (idx >= NOSAIC_MAX_LOOPBACK_RIF || !g_loopback_rif[idx].used) {
        return -2;
    }
    return (int)idx;
}


static sai_status_t nosaic_create_router_interface(
        sai_object_id_t *router_interface_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    int have_vrf = 0, have_type = 0, have_vlan = 0, have_port = 0;
    int vrf = 0;
    bcm_port_t port = -1;
    int mtu = 0;
    nosaic_hw_rif_t *r;
    sai_router_interface_type_t type = SAI_ROUTER_INTERFACE_TYPE_VLAN;
    bcm_vlan_t vid = 0;
    bcm_l3_intf_t intf;
    int rv;

    (void)switch_id;
    if (router_interface_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            vrf = (int)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_vrf = 1;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_TYPE:
            type = (sai_router_interface_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_VLAN_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_VLAN) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            vid = (bcm_vlan_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_vlan = 1;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_PORT_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) == SAI_OBJECT_TYPE_LAG) {
                port = nosaic_lag_ep_from_oid(attr_list[i].value.oid);
                if (port < 0) {
                    return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
                }
            } else if (NOSAIC_OID_TYPE(attr_list[i].value.oid) == SAI_OBJECT_TYPE_PORT) {
                port = (bcm_port_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            } else {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            have_port = 1;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_MTU:
            mtu = (int)attr_list[i].value.u32;
            break;
        default:
            break;
        }
    }
    if (have_type && type == SAI_ROUTER_INTERFACE_TYPE_LOOPBACK) {
        int idx;
        if (!have_vrf || !nosaic_vrf_is_valid(vrf)) {
            return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
        }
        for (idx = 0; idx < NOSAIC_MAX_LOOPBACK_RIF; idx++) {
            if (!g_loopback_rif[idx].used) {
                break;
            }
        }
        if (idx == NOSAIC_MAX_LOOPBACK_RIF) {
            return SAI_STATUS_TABLE_FULL;
        }
        g_loopback_rif[idx].used = 1;
        g_loopback_rif[idx].vrf = vrf;
        *router_interface_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                0, NOSAIC_RIF_LOOPBACK_BIT | (uint64_t)idx);
        return SAI_STATUS_SUCCESS;
    }
    if (!have_type || (type != SAI_ROUTER_INTERFACE_TYPE_VLAN &&
                       type != SAI_ROUTER_INTERFACE_TYPE_PORT)) {
        /* SUB_PORT/BRIDGE/MPLS/... : not yet -- see file header. */
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (type == SAI_ROUTER_INTERFACE_TYPE_PORT) {
        if (!have_vrf || !have_port) {
            return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
        }
        if (NOSAIC_EP_IS_LAG(port)) {
            vid = (bcm_vlan_t)(NOSAIC_RIF_LAG_VID_BASE + NOSAIC_EP_LAG_IDX(port));
        } else if (port < 1 || port > NOSAIC_RIF_PORT_MAX) {
            return SAI_STATUS_NOT_SUPPORTED;
        } else {
            vid = (bcm_vlan_t)(NOSAIC_RIF_PORT_VID_BASE + port);
        }
        have_vlan = 1;
    }
    if (!have_vrf || !have_vlan) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (!nosaic_vrf_is_valid(vrf)) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }

    bcm_l3_intf_t_init(&intf);
    intf.l3a_vrf = vrf;
    intf.l3a_vid = vid;
    /* Real SAI defaults SRC_MAC_ADDRESS from the owning virtual
     * router's own SRC_MAC_ADDRESS (saw this in sairouterinterface.h
     * before writing this) -- matters here because OpenBCM's
     * bcm_l3_intf_create() hard-rejects an all-zero MAC with
     * BCM_E_PARAM, found via this exact call on real hardware (see
     * sai_virtual_router.c's file header). Caller can still override
     * below. */
    nosaic_vrf_get_src_mac(vrf, intf.l3a_mac_addr);
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS) {
            memcpy(intf.l3a_mac_addr, attr_list[i].value.mac, sizeof(bcm_mac_t));
        }
    }

    if (mtu > 0) {
        intf.l3a_mtu = mtu;
    }

    r = nosaic_hw_rif_alloc();
    if (r == NULL) {
        return SAI_STATUS_TABLE_FULL;
    }
    if (type == SAI_ROUTER_INTERFACE_TYPE_PORT) {
        rv = NOSAIC_EP_IS_LAG(port) ? nosaic_lag_rif_vlan_setup(port, vid)
                                    : nosaic_port_rif_vlan_setup(port, vid);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: port RIF vlan setup(port=%d, vid=%d) rv=%d (%s)\n",
                   port, vid, rv, bcm_errmsg(rv));
            fflush(stdout);
            r->used = 0;
            return nosaic_bcm_rv_to_sai(rv);
        }
    }

    rv = bcm_l3_intf_create(g_nosaic_switch.bcm_unit, &intf);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_l3_intf_create(vrf=%d, vid=%d) failed rv=%d (%s)\n",
               vrf, vid, rv, bcm_errmsg(rv));
        fflush(stdout);
        if (type == SAI_ROUTER_INTERFACE_TYPE_PORT) {
            nosaic_port_rif_vlan_teardown(port, vid);
        }
        r->used = 0;
        return nosaic_bcm_rv_to_sai(rv);
    }
    r->type = type;
    r->intf = intf.l3a_intf_id;
    r->port = (type == SAI_ROUTER_INTERFACE_TYPE_PORT) ? port : -1;
    r->vid = vid;
    memcpy(r->mac, intf.l3a_mac_addr, sizeof(bcm_mac_t));
    nosaic_station_acquire(r);
    printf("NOSAIC-DIAG: RIF %s intf=%d vid=%d port=%d\n",
           type == SAI_ROUTER_INTERFACE_TYPE_PORT ? "PORT" : "VLAN",
           r->intf, vid, r->port);
    fflush(stdout);

    *router_interface_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_ROUTER_INTERFACE, 0,
                                            intf.l3a_intf_id);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_router_interface(
        sai_object_id_t router_interface_id)
{
    bcm_l3_intf_t intf;
    nosaic_hw_rif_t *r;
    int rv;
    int lb;
    if (NOSAIC_OID_TYPE(router_interface_id) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    lb = nosaic_rif_loopback_idx(router_interface_id);
    if (lb == -2) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    if (lb >= 0) {
        g_loopback_rif[lb].used = 0;
        return SAI_STATUS_SUCCESS;
    }
    bcm_l3_intf_t_init(&intf);
    intf.l3a_intf_id = (bcm_if_t)NOSAIC_OID_HANDLE(router_interface_id);
    rv = bcm_l3_intf_delete(g_nosaic_switch.bcm_unit, &intf);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    r = nosaic_hw_rif_find(intf.l3a_intf_id);
    if (r != NULL) {
        nosaic_station_release(r);
        if (r->type == SAI_ROUTER_INTERFACE_TYPE_PORT) {
            nosaic_port_rif_vlan_teardown(r->port, r->vid);
        }
        r->used = 0;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_router_interface_attribute(
        sai_object_id_t router_interface_id,
        const sai_attribute_t *attr)
{
    bcm_l3_intf_t intf;
    int rv;
    if (NOSAIC_OID_TYPE(router_interface_id) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    if (nosaic_rif_loopback_idx(router_interface_id) != -1) {
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (attr->id == SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE ||
        attr->id == SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE) {
        /* Always routing; only "enabled" can honestly be accepted. */
        return attr->value.booldata ? SAI_STATUS_SUCCESS : SAI_STATUS_NOT_SUPPORTED;
    }
    if (attr->id != SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS &&
        attr->id != SAI_ROUTER_INTERFACE_ATTR_MTU) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    bcm_l3_intf_t_init(&intf);
    intf.l3a_intf_id = (bcm_if_t)NOSAIC_OID_HANDLE(router_interface_id);
    rv = bcm_l3_intf_get(g_nosaic_switch.bcm_unit, &intf);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    if (attr->id == SAI_ROUTER_INTERFACE_ATTR_MTU) {
        intf.l3a_mtu = (int)attr->value.u32;
    } else {
        nosaic_hw_rif_t *r = nosaic_hw_rif_find(intf.l3a_intf_id);
        memcpy(intf.l3a_mac_addr, attr->value.mac, sizeof(bcm_mac_t));
        if (r != NULL) {
            nosaic_station_release(r);
            memcpy(r->mac, attr->value.mac, sizeof(bcm_mac_t));
            nosaic_station_acquire(r);
        }
    }
    /* WITH_ID alone makes _bcm_esw_l3_intf_create() see the id already
     * exists and return BCM_E_EXISTS (read straight out of
     * src/bcm/esw/l3.c after this failed on real hardware) -- updating
     * an existing entry in place needs REPLACE too. */
    intf.l3a_flags |= BCM_L3_WITH_ID | BCM_L3_REPLACE;
    rv = bcm_l3_intf_create(g_nosaic_switch.bcm_unit, &intf);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_get_router_interface_attribute(
        sai_object_id_t router_interface_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_l3_intf_t intf;
    nosaic_hw_rif_t *r;
    uint32_t i;
    int rv;
    int lb;
    if (NOSAIC_OID_TYPE(router_interface_id) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    lb = nosaic_rif_loopback_idx(router_interface_id);
    if (lb == -2) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    if (lb >= 0) {
        for (i = 0; i < attr_count; i++) {
            switch (attr_list[i].id) {
            case SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID:
                attr_list[i].value.oid = NOSAIC_OID_MAKE(
                        SAI_OBJECT_TYPE_VIRTUAL_ROUTER, 0, g_loopback_rif[lb].vrf);
                break;
            case SAI_ROUTER_INTERFACE_ATTR_TYPE:
                attr_list[i].value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
                break;
            default:
                return SAI_STATUS_NOT_IMPLEMENTED;
            }
        }
        return SAI_STATUS_SUCCESS;
    }
    bcm_l3_intf_t_init(&intf);
    intf.l3a_intf_id = (bcm_if_t)NOSAIC_OID_HANDLE(router_interface_id);
    rv = bcm_l3_intf_get(g_nosaic_switch.bcm_unit, &intf);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    r = nosaic_hw_rif_find(intf.l3a_intf_id);

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, 0, intf.l3a_vrf);
            break;
        case SAI_ROUTER_INTERFACE_ATTR_TYPE:
            attr_list[i].value.s32 = (r != NULL) ? r->type : SAI_ROUTER_INTERFACE_TYPE_VLAN;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_PORT_ID:
            if (r == NULL || r->type != SAI_ROUTER_INTERFACE_TYPE_PORT) {
                return SAI_STATUS_INVALID_ATTRIBUTE_0 + i;
            }
            attr_list[i].value.oid = NOSAIC_EP_IS_LAG(r->port)
                ? nosaic_lag_oid(r->port)
                : NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, r->port);
            break;
        case SAI_ROUTER_INTERFACE_ATTR_MTU:
            attr_list[i].value.u32 = (uint32_t)intf.l3a_mtu;
            break;
        case SAI_ROUTER_INTERFACE_ATTR_VLAN_ID:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 0, intf.l3a_vid);
            break;
        case SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS:
            memcpy(attr_list[i].value.mac, intf.l3a_mac_addr, sizeof(bcm_mac_t));
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_rif(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_router_interface_api_t nosaic_router_interface_api = {
    .create_router_interface        = nosaic_create_router_interface,
    .remove_router_interface        = nosaic_remove_router_interface,
    .set_router_interface_attribute = nosaic_set_router_interface_attribute,
    .get_router_interface_attribute = nosaic_get_router_interface_attribute,
    .get_router_interface_stats       = (sai_get_router_interface_stats_fn)nosaic_not_implemented_rif,
    .get_router_interface_stats_ext    = (sai_get_router_interface_stats_ext_fn)nosaic_not_implemented_rif,
    .clear_router_interface_stats      = (sai_clear_router_interface_stats_fn)nosaic_not_implemented_rif,
};
