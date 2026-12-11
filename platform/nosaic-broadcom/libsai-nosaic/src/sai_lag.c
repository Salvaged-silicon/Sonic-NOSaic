/* sai_lag_api_t: LAG and LAG member objects as OpenBCM trunks.
 *
 * A LAG is one bcm_trunk_t, plus a record of everything SONiC has attached
 * to it: VLAN memberships (from a LAG bridge port's VLAN members, via
 * sai_vlan.c), its PVID, and, for a routed LAG, its internal VLAN
 * (sai_router_interface.c). On this chip VLAN membership, PVID and STP state
 * are per physical port, so that record is applied to every member port when
 * it joins and taken off again when it leaves. The trunk itself only decides
 * which member a frame leaves by and folds the members' ingress into one
 * source for learning and source knockout.
 *
 * Trunk table: only members with egress enabled ("distributing", in LACP
 * terms), so teamd's EGRESS_DISABLE takes a member out of the hash at once.
 * INGRESS_DISABLE is recorded only: a member that is not collecting still has
 * to deliver LACP PDUs to the CPU, which the hostif traps do regardless.
 *
 * Copied from nosaic-switch's datapath/common/lag.c, which drives the same
 * silicon:
 *   - dlf_index/mc_index/ipmc_index = -1, not 0. They name the member that
 *     floods and multicasts for the trunk, and 0 is a member index: a zeroed
 *     struct sends every flood out of member 0 whether or not it is up.
 *   - Members block flooding to each other, both ways. A member that is in
 *     the LAG but not (yet) in the trunk table gets no source knockout, and
 *     the far end saw its own broadcasts come back over the other link.
 *
 * Hash: RTAG7 (BCM_TRUNK_PSC_PORTFLOW), a CRC over MACs, IPs, protocol and
 * L4 ports, not the legacy BCM_TRUNK_PSC_SRCDSTIP. The legacy one keeps the
 * low bits of source XOR destination, so with two members it is their
 * parity: nosaic-switch measured every flow leaving by one member of a
 * 3172TQ LAG on point-to-point /29s. ECMP (sai_switch.c) already set up
 * hash bank 0 for IPv4; lag_hash_init() fills in what trunks need on top.
 *
 * Learning: off (FWD only) on a routed LAG's members, as nosaic-switch does.
 * Its next hops name the trunk, so a learned entry can only be wrong.
 *
 * Object ids:
 *   LAG         handle = index + 1
 *   LAG member  handle = (index << 16) | bcm port
 * Elsewhere in this library a LAG is an "endpoint" NOSAIC_EP_LAG_BIT | index
 * (sai_nosaic_internal.h), where a port would be a bcm port number.
 */
#include "sai_nosaic_internal.h"

#include <bcm/trunk.h>
#include <bcm/port.h>
#include <bcm/vlan.h>
#include <bcm/stg.h>
#include <bcm/l2.h>
#include <bcm/switch.h>
#include <bcm/error.h>

#include <stdio.h>
#include <string.h>

#define NOSAIC_LAG_MAX_MEMBERS 16
#define NOSAIC_VID_BYTES       (4096 / 8)

typedef struct {
    bcm_port_t port;
    int egress_disable;
    int ingress_disable;
} nosaic_lag_member_t;

typedef struct {
    int used;
    bcm_trunk_t tid;
    int n;
    nosaic_lag_member_t m[NOSAIC_LAG_MAX_MEMBERS];
    unsigned char vlan[NOSAIC_VID_BYTES];     /* member of vid */
    unsigned char untag[NOSAIC_VID_BYTES];    /* ... untagged */
    bcm_vlan_t pvid;                          /* 0: leave members' alone */
    bcm_vlan_t rif_vid;                       /* routed LAG's VLAN, or 0 */
} nosaic_lag_t;

static nosaic_lag_t g_lag[NOSAIC_MAX_LAG];
static int g_lag_psc = BCM_TRUNK_PSC_SRCDSTIP; /* PORTFLOW once lag_hash_init works */

#define VID_TEST(a, v) ((a)[(v) >> 3] & (1 << ((v) & 7)))
#define VID_SET(a, v)  ((a)[(v) >> 3] |= (unsigned char)(1 << ((v) & 7)))
#define VID_CLR(a, v)  ((a)[(v) >> 3] &= (unsigned char)~(1 << ((v) & 7)))

static nosaic_lag_t *lag_from_ep(int ep)
{
    int idx;
    if (!NOSAIC_EP_IS_LAG(ep)) {
        return NULL;
    }
    idx = NOSAIC_EP_LAG_IDX(ep);
    if (idx < 0 || idx >= NOSAIC_MAX_LAG || !g_lag[idx].used) {
        return NULL;
    }
    return &g_lag[idx];
}

static nosaic_lag_t *lag_from_oid(sai_object_id_t oid)
{
    uint64_t h;
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_LAG) {
        return NULL;
    }
    h = NOSAIC_OID_HANDLE(oid);
    if (h < 1 || h > NOSAIC_MAX_LAG || !g_lag[h - 1].used) {
        return NULL;
    }
    return &g_lag[h - 1];
}

static int lag_idx(const nosaic_lag_t *g)
{
    return (int)(g - g_lag);
}

/* ---- for the rest of the library ---------------------------------------- */

int nosaic_lag_ep_from_oid(sai_object_id_t lag_oid)
{
    nosaic_lag_t *g = lag_from_oid(lag_oid);
    return g ? (NOSAIC_EP_LAG_BIT | lag_idx(g)) : -1;
}

sai_object_id_t nosaic_lag_oid(int ep)
{
    return NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_LAG, 0, NOSAIC_EP_LAG_IDX(ep) + 1);
}

int nosaic_lag_tid(int ep, bcm_trunk_t *tid)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    if (g == NULL) {
        return -1;
    }
    *tid = g->tid;
    return 0;
}

int nosaic_lag_ep_from_tid(bcm_trunk_t tid)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_LAG; i++) {
        if (g_lag[i].used && g_lag[i].tid == tid) {
            return NOSAIC_EP_LAG_BIT | i;
        }
    }
    return -1;
}

bcm_gport_t nosaic_lag_gport(int ep)
{
    bcm_gport_t gp = BCM_GPORT_INVALID;
    nosaic_lag_t *g = lag_from_ep(ep);
    if (g != NULL) {
        BCM_GPORT_TRUNK_SET(gp, g->tid);
    }
    return gp;
}

/* All of a LAG's member ports (an ACL bound to the LAG applies to each). */
int nosaic_lag_member_pbmp(int ep, bcm_pbmp_t *out)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    int i;
    if (!g) {
        return -1;
    }
    BCM_PBMP_CLEAR(*out);
    for (i = 0; i < g->n; i++) {
        BCM_PBMP_PORT_ADD(*out, g->m[i].port);
    }
    return 0;
}

int nosaic_lag_port_is_member(bcm_port_t port)
{
    int i, k;
    for (i = 0; i < NOSAIC_MAX_LAG; i++) {
        if (!g_lag[i].used) {
            continue;
        }
        for (k = 0; k < g_lag[i].n; k++) {
            if (g_lag[i].m[k].port == port) {
                return 1;
            }
        }
    }
    return 0;
}

/* ---- hardware ------------------------------------------------------------ */

static void stp_forward(bcm_vlan_t vid, bcm_port_t port)
{
    int rv = bcm_vlan_stp_set(g_nosaic_switch.bcm_unit, vid, port,
                              BCM_STG_STP_FORWARD);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: lag: stp forward vid %d port %d rv=%d\n", vid, port, rv);
        fflush(stdout);
    }
}

/* RTAG7 for trunks, once. Both field banks get the same fields, so the
 * answer doesn't depend on which bank the chip picks for a trunk. Bank 0's
 * CRC config and seed stay as sai_switch.c set them for ECMP. */
static void lag_hash_init(void)
{
    static int done;
    const int ip4 = BCM_HASH_FIELD_IP4SRC_LO | BCM_HASH_FIELD_IP4SRC_HI |
                    BCM_HASH_FIELD_IP4DST_LO | BCM_HASH_FIELD_IP4DST_HI |
                    BCM_HASH_FIELD_PROTOCOL;
    const int ip6 = BCM_HASH_FIELD_IP6SRC_LO | BCM_HASH_FIELD_IP6SRC_HI |
                    BCM_HASH_FIELD_IP6DST_LO | BCM_HASH_FIELD_IP6DST_HI |
                    BCM_HASH_FIELD_NXT_HDR;
    const int l4 = BCM_HASH_FIELD_SRCL4 | BCM_HASH_FIELD_DSTL4;
    const int l2 = BCM_HASH_FIELD_MACDA_LO | BCM_HASH_FIELD_MACDA_MI |
                   BCM_HASH_FIELD_MACDA_HI | BCM_HASH_FIELD_MACSA_LO |
                   BCM_HASH_FIELD_MACSA_MI | BCM_HASH_FIELD_MACSA_HI |
                   BCM_HASH_FIELD_ETHER_TYPE | BCM_HASH_FIELD_VLAN;
    const struct { bcm_switch_control_t c; int v; int must; } set[] = {
        { bcmSwitchHashIP4Field1,                 ip4 | l4, 1 },
        { bcmSwitchHashIP4TcpUdpField1,           ip4 | l4, 0 },
        { bcmSwitchHashIP4TcpUdpPortsEqualField1, ip4 | l4, 0 },
        { bcmSwitchHashIP6Field0,                 ip6,      0 },
        { bcmSwitchHashIP6Field1,                 ip6,      0 },
        { bcmSwitchHashIP6TcpUdpField0,           ip6 | l4, 0 },
        { bcmSwitchHashIP6TcpUdpField1,           ip6 | l4, 0 },
        { bcmSwitchHashIP6TcpUdpPortsEqualField0, ip6 | l4, 0 },
        { bcmSwitchHashIP6TcpUdpPortsEqualField1, ip6 | l4, 0 },
        { bcmSwitchHashL2Field0,                  l2,       1 },
        { bcmSwitchHashL2Field1,                  l2,       1 },
        { bcmSwitchHashField1Config,  BCM_HASH_FIELD_CONFIG_CRC32HI, 1 },
        { bcmSwitchHashSeed1,                     0x5a5a5a5a, 0 },
    };
    int unit = g_nosaic_switch.bcm_unit, i, rv, hc = 0;

    if (done) {
        return;
    }
    done = 1;
    for (i = 0; i < (int)(sizeof(set) / sizeof(set[0])); i++) {
        rv = bcm_switch_control_set(unit, set[i].c, set[i].v);
        if (BCM_FAILURE(rv) && set[i].must) {
            printf("NOSAIC-DIAG: lag hash control %d rv=%d (%s); trunks keep "
                   "the legacy source/destination IP hash\n",
                   (int)set[i].c, rv, bcm_errmsg(rv));
            fflush(stdout);
            return;
        }
    }
    if (bcm_switch_control_get(unit, bcmSwitchHashControl, &hc) == BCM_E_NONE) {
        (void)bcm_switch_control_set(unit, bcmSwitchHashControl,
                                     hc | BCM_HASH_CONTROL_TRUNK_NUC_ENHANCE);
    }
    g_lag_psc = BCM_TRUNK_PSC_PORTFLOW;
    printf("NOSAIC-DIAG: lag: trunks hash by RTAG7\n");
    fflush(stdout);
}

/* The trunk table: exactly the members with egress enabled. */
static int lag_publish(nosaic_lag_t *g)
{
    int unit = g_nosaic_switch.bcm_unit;
    bcm_trunk_member_t mem[NOSAIC_LAG_MAX_MEMBERS];
    bcm_trunk_info_t info;
    int i, n = 0, rv;

    for (i = 0; i < g->n; i++) {
        bcm_gport_t gp;
        if (g->m[i].egress_disable) {
            continue;
        }
        rv = bcm_port_gport_get(unit, g->m[i].port, &gp);
        if (BCM_FAILURE(rv)) {
            continue;
        }
        bcm_trunk_member_t_init(&mem[n]);
        mem[n].gport = gp;
        n++;
    }
    bcm_trunk_info_t_init(&info);
    info.psc = g_lag_psc;
    info.dlf_index = -1;
    info.mc_index = -1;
    info.ipmc_index = -1;
    rv = bcm_trunk_set(unit, g->tid, &info, n, n ? mem : NULL);
    printf("NOSAIC-DIAG: lag %d (tid %d): %d of %d members distributing rv=%d\n",
           lag_idx(g), g->tid, n, g->n, rv);
    fflush(stdout);
    nosaic_acl_lag_changed(NOSAIC_EP_LAG_BIT | lag_idx(g));
    return rv;
}

static void flood_block(nosaic_lag_t *g, bcm_port_t port, int on)
{
    int unit = g_nosaic_switch.bcm_unit, i;
    uint32 f = on ? BCM_PORT_FLOOD_BLOCK_ALL : 0;
    for (i = 0; i < g->n; i++) {
        if (g->m[i].port == port) {
            continue;
        }
        (void)bcm_port_flood_block_set(unit, port, g->m[i].port, f);
        (void)bcm_port_flood_block_set(unit, g->m[i].port, port, f);
    }
}

static void port_vlan_add(bcm_port_t port, bcm_vlan_t vid, int untagged)
{
    bcm_pbmp_t pbm, ubm;
    int rv;
    BCM_PBMP_CLEAR(pbm);
    BCM_PBMP_CLEAR(ubm);
    BCM_PBMP_PORT_ADD(pbm, port);
    if (untagged) {
        BCM_PBMP_PORT_ADD(ubm, port);
    }
    rv = bcm_vlan_port_add(g_nosaic_switch.bcm_unit, vid, pbm, ubm);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: lag: vlan %d add port %d rv=%d (%s)\n",
               vid, port, rv, bcm_errmsg(rv));
        fflush(stdout);
    }
}

static void port_vlan_remove(bcm_port_t port, bcm_vlan_t vid)
{
    bcm_pbmp_t pbm;
    BCM_PBMP_CLEAR(pbm);
    BCM_PBMP_PORT_ADD(pbm, port);
    (void)bcm_vlan_port_remove(g_nosaic_switch.bcm_unit, vid, pbm);
}

static bcm_vlan_t lag_effective_pvid(const nosaic_lag_t *g)
{
    return g->rif_vid ? g->rif_vid : g->pvid;
}

/* Put the LAG's VLANs, PVID and routed VLAN on a port. */
static void member_apply(nosaic_lag_t *g, bcm_port_t port)
{
    int unit = g_nosaic_switch.bcm_unit;
    bcm_vlan_t pvid = lag_effective_pvid(g);
    int v;

    for (v = 1; v < 4095; v++) {
        if (VID_TEST(g->vlan, v)) {
            port_vlan_add(port, (bcm_vlan_t)v, VID_TEST(g->untag, v) != 0);
        }
    }
    if (g->rif_vid) {
        port_vlan_add(port, g->rif_vid, 1);
        port_vlan_remove(port, 1);
        stp_forward(g->rif_vid, port);
        (void)bcm_port_learn_set(unit, port, BCM_PORT_LEARN_FWD);
    }
    if (pvid) {
        (void)bcm_port_untagged_vlan_set(unit, port, pvid);
    }
}

/* Take them off again; the port goes back to PVID 1. */
static void member_unapply(nosaic_lag_t *g, bcm_port_t port)
{
    int v;
    for (v = 1; v < 4095; v++) {
        if (VID_TEST(g->vlan, v)) {
            port_vlan_remove(port, (bcm_vlan_t)v);
        }
    }
    if (g->rif_vid) {
        port_vlan_remove(port, g->rif_vid);
        (void)bcm_port_learn_set(g_nosaic_switch.bcm_unit, port,
                                 BCM_PORT_LEARN_ARL | BCM_PORT_LEARN_FWD);
    }
    (void)bcm_port_untagged_vlan_set(g_nosaic_switch.bcm_unit, port, 1);
}

/* ---- called by sai_vlan.c and sai_router_interface.c ---------------------- */

int nosaic_lag_vlan_add(int ep, bcm_vlan_t vid, int untagged)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    int i;
    if (g == NULL || vid < 1 || vid > 4094) {
        return BCM_E_PARAM;
    }
    VID_SET(g->vlan, vid);
    if (untagged) {
        VID_SET(g->untag, vid);
    } else {
        VID_CLR(g->untag, vid);
    }
    for (i = 0; i < g->n; i++) {
        port_vlan_add(g->m[i].port, vid, untagged);
    }
    return BCM_E_NONE;
}

int nosaic_lag_vlan_remove(int ep, bcm_vlan_t vid)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    int i;
    if (g == NULL || vid < 1 || vid > 4094) {
        return BCM_E_PARAM;
    }
    VID_CLR(g->vlan, vid);
    VID_CLR(g->untag, vid);
    for (i = 0; i < g->n; i++) {
        port_vlan_remove(g->m[i].port, vid);
    }
    return BCM_E_NONE;
}

int nosaic_lag_vlan_untagged(int ep, bcm_vlan_t vid)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    if (g == NULL || vid < 1 || vid > 4094 || !VID_TEST(g->vlan, vid)) {
        return -1;
    }
    return VID_TEST(g->untag, vid) ? 1 : 0;
}

/* Routed LAG: vid (already created, CPU a member) becomes every member's
 * untagged VLAN and PVID, as nosaic_port_rif_vlan_setup does for a port. */
int nosaic_lag_rif_attach(int ep, bcm_vlan_t vid)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    int i;
    if (g == NULL) {
        return BCM_E_PARAM;
    }
    g->rif_vid = vid;
    for (i = 0; i < g->n; i++) {
        member_apply(g, g->m[i].port);
    }
    return BCM_E_NONE;
}

void nosaic_lag_rif_detach(int ep)
{
    nosaic_lag_t *g = lag_from_ep(ep);
    int i;
    if (g == NULL || !g->rif_vid) {
        return;
    }
    for (i = 0; i < g->n; i++) {
        port_vlan_remove(g->m[i].port, g->rif_vid);
        (void)bcm_port_untagged_vlan_set(g_nosaic_switch.bcm_unit, g->m[i].port,
                                         g->pvid ? g->pvid : 1);
        (void)bcm_port_learn_set(g_nosaic_switch.bcm_unit, g->m[i].port,
                                 BCM_PORT_LEARN_ARL | BCM_PORT_LEARN_FWD);
    }
    g->rif_vid = 0;
}

/* ---- LAG ----------------------------------------------------------------- */

static sai_status_t lag_set(nosaic_lag_t *g, const sai_attribute_t *attr)
{
    int i;
    switch (attr->id) {
    case SAI_LAG_ATTR_PORT_VLAN_ID:
        g->pvid = attr->value.u16;
        if (!g->rif_vid) {
            for (i = 0; i < g->n; i++) {
                (void)bcm_port_untagged_vlan_set(g_nosaic_switch.bcm_unit,
                                                 g->m[i].port, g->pvid);
            }
        }
        return SAI_STATUS_SUCCESS;
    case SAI_LAG_ATTR_TPID:
        return attr->value.u16 == 0x8100 ? SAI_STATUS_SUCCESS
                                         : SAI_STATUS_NOT_SUPPORTED;
    case SAI_LAG_ATTR_DEFAULT_VLAN_PRIORITY:
        return attr->value.u8 == 0 ? SAI_STATUS_SUCCESS : SAI_STATUS_NOT_SUPPORTED;
    case SAI_LAG_ATTR_DROP_UNTAGGED:
    case SAI_LAG_ATTR_DROP_TAGGED:
        return attr->value.booldata ? SAI_STATUS_NOT_SUPPORTED : SAI_STATUS_SUCCESS;
    case SAI_LAG_ATTR_LABEL:
    case SAI_LAG_ATTR_LABEL_WIDE:
        return SAI_STATUS_SUCCESS; /* a name for humans; nothing to program */
    case SAI_LAG_ATTR_INGRESS_ACL:
        return nosaic_acl_lag_bind(NOSAIC_EP_LAG_BIT | lag_idx(g), attr->value.oid);
    case SAI_LAG_ATTR_EGRESS_ACL:
        /* Ingress ACLs only (sai_acl.c). */
        return attr->value.oid == SAI_NULL_OBJECT_ID ? SAI_STATUS_SUCCESS
                                                     : SAI_STATUS_NOT_SUPPORTED;
    default:
        return SAI_STATUS_NOT_SUPPORTED;
    }
}

static sai_status_t nosaic_create_lag(
        sai_object_id_t *lag_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    nosaic_lag_t *g = NULL;
    uint32_t i;
    int idx, rv;
    sai_status_t st;

    (void)switch_id;
    if (lag_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 0; idx < NOSAIC_MAX_LAG; idx++) {
        if (!g_lag[idx].used) {
            g = &g_lag[idx];
            break;
        }
    }
    if (g == NULL) {
        return SAI_STATUS_TABLE_FULL;
    }
    memset(g, 0, sizeof(*g));
    lag_hash_init();
    rv = bcm_trunk_create(g_nosaic_switch.bcm_unit, 0, &g->tid);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_trunk_create rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    g->used = 1;
    for (i = 0; i < attr_count; i++) {
        st = lag_set(g, &attr_list[i]);
        if (st != SAI_STATUS_SUCCESS) {
            printf("NOSAIC-DIAG: create_lag: attr %d not supported\n", attr_list[i].id);
            fflush(stdout);
            (void)bcm_trunk_destroy(g_nosaic_switch.bcm_unit, g->tid);
            g->used = 0;
            return st;
        }
    }
    (void)lag_publish(g);
    *lag_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_LAG, 0, idx + 1);
    printf("NOSAIC-DIAG: lag %d created, tid %d\n", idx, g->tid);
    fflush(stdout);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_lag(sai_object_id_t lag_id)
{
    nosaic_lag_t *g = lag_from_oid(lag_id);
    int unit = g_nosaic_switch.bcm_unit, rv;
    if (g == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (g->n > 0) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    (void)bcm_l2_addr_delete_by_trunk(unit, g->tid, 0);
    rv = bcm_trunk_destroy(unit, g->tid);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    printf("NOSAIC-DIAG: lag %d removed\n", lag_idx(g));
    fflush(stdout);
    memset(g, 0, sizeof(*g));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_lag_attribute(
        sai_object_id_t lag_id,
        const sai_attribute_t *attr)
{
    nosaic_lag_t *g = lag_from_oid(lag_id);
    if (g == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    return lag_set(g, attr);
}

static sai_status_t nosaic_get_lag_attribute(
        sai_object_id_t lag_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    nosaic_lag_t *g = lag_from_oid(lag_id);
    uint32_t i;
    int k;
    if (g == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_LAG_ATTR_PORT_LIST:
            if (attr_list[i].value.objlist.count < (uint32_t)g->n) {
                attr_list[i].value.objlist.count = (uint32_t)g->n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (k = 0; k < g->n; k++) {
                attr_list[i].value.objlist.list[k] = NOSAIC_OID_MAKE(
                    SAI_OBJECT_TYPE_LAG_MEMBER, 0,
                    ((uint64_t)lag_idx(g) << 16) | (uint64_t)g->m[k].port);
            }
            attr_list[i].value.objlist.count = (uint32_t)g->n;
            break;
        case SAI_LAG_ATTR_PORT_VLAN_ID:
            attr_list[i].value.u16 = g->pvid ? g->pvid : 1;
            break;
        case SAI_LAG_ATTR_TPID:
            attr_list[i].value.u16 = 0x8100;
            break;
        case SAI_LAG_ATTR_INGRESS_ACL:
            attr_list[i].value.oid = nosaic_acl_lag_bound(NOSAIC_EP_LAG_BIT | lag_idx(g));
            break;
        case SAI_LAG_ATTR_EGRESS_ACL:
            attr_list[i].value.oid = SAI_NULL_OBJECT_ID;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- LAG member ------------------------------------------------------------ */

static nosaic_lag_member_t *member_from_oid(sai_object_id_t oid, nosaic_lag_t **gout)
{
    uint64_t h;
    int idx, k;
    bcm_port_t port;
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_LAG_MEMBER) {
        return NULL;
    }
    h = NOSAIC_OID_HANDLE(oid);
    idx = (int)(h >> 16);
    port = (bcm_port_t)(h & 0xFFFF);
    if (idx < 0 || idx >= NOSAIC_MAX_LAG || !g_lag[idx].used) {
        return NULL;
    }
    for (k = 0; k < g_lag[idx].n; k++) {
        if (g_lag[idx].m[k].port == port) {
            *gout = &g_lag[idx];
            return &g_lag[idx].m[k];
        }
    }
    return NULL;
}

static sai_status_t nosaic_create_lag_member(
        sai_object_id_t *lag_member_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    nosaic_lag_t *g = NULL;
    nosaic_lag_member_t *m;
    bcm_port_t port = -1;
    int egress_disable = 0, ingress_disable = 0;
    uint32_t i;

    (void)switch_id;
    if (lag_member_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_LAG_MEMBER_ATTR_LAG_ID:
            g = lag_from_oid(attr_list[i].value.oid);
            if (g == NULL) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            break;
        case SAI_LAG_MEMBER_ATTR_PORT_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_PORT) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            port = (bcm_port_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            break;
        case SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE:
            egress_disable = attr_list[i].value.booldata ? 1 : 0;
            break;
        case SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE:
            ingress_disable = attr_list[i].value.booldata ? 1 : 0;
            break;
        default:
            break;
        }
    }
    if (g == NULL || port < 0) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (!BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, port)) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (nosaic_lag_port_is_member(port)) {
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    if (g->n >= NOSAIC_LAG_MAX_MEMBERS) {
        return SAI_STATUS_TABLE_FULL;
    }

    flood_block(g, port, 1);
    m = &g->m[g->n++];
    m->port = port;
    m->egress_disable = egress_disable;
    m->ingress_disable = ingress_disable;
    member_apply(g, port);
    (void)bcm_l2_addr_delete_by_port(g_nosaic_switch.bcm_unit, -1, port, 0);
    (void)lag_publish(g);

    printf("NOSAIC-DIAG: lag %d: port %d joins (egress %s)\n", lag_idx(g), port,
           egress_disable ? "disabled" : "enabled");
    fflush(stdout);
    *lag_member_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_LAG_MEMBER, 0,
                                      ((uint64_t)lag_idx(g) << 16) | (uint64_t)port);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_lag_member(sai_object_id_t lag_member_id)
{
    nosaic_lag_t *g = NULL;
    nosaic_lag_member_t *m = member_from_oid(lag_member_id, &g);
    bcm_port_t port;
    int k;

    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    port = m->port;
    k = (int)(m - g->m);
    memmove(&g->m[k], &g->m[k + 1], (size_t)(g->n - k - 1) * sizeof(g->m[0]));
    g->n--;
    (void)lag_publish(g);
    flood_block(g, port, 0);
    member_unapply(g, port);
    (void)bcm_l2_addr_delete_by_port(g_nosaic_switch.bcm_unit, -1, port, 0);
    printf("NOSAIC-DIAG: lag %d: port %d leaves\n", lag_idx(g), port);
    fflush(stdout);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_lag_member_attribute(
        sai_object_id_t lag_member_id,
        const sai_attribute_t *attr)
{
    nosaic_lag_t *g = NULL;
    nosaic_lag_member_t *m = member_from_oid(lag_member_id, &g);
    int v;
    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    v = attr->value.booldata ? 1 : 0;
    switch (attr->id) {
    case SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE:
        if (m->egress_disable != v) {
            m->egress_disable = v;
            return nosaic_bcm_rv_to_sai(lag_publish(g));
        }
        return SAI_STATUS_SUCCESS;
    case SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE:
        m->ingress_disable = v; /* recorded only -- see file header */
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_NOT_SUPPORTED;
    }
}

static sai_status_t nosaic_get_lag_member_attribute(
        sai_object_id_t lag_member_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    nosaic_lag_t *g = NULL;
    nosaic_lag_member_t *m = member_from_oid(lag_member_id, &g);
    uint32_t i;
    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_LAG_MEMBER_ATTR_LAG_ID:
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_LAG, 0,
                                                     lag_idx(g) + 1);
            break;
        case SAI_LAG_MEMBER_ATTR_PORT_ID:
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, m->port);
            break;
        case SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE:
            attr_list[i].value.booldata = m->egress_disable != 0;
            break;
        case SAI_LAG_MEMBER_ATTR_INGRESS_DISABLE:
            attr_list[i].value.booldata = m->ingress_disable != 0;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_lag(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_lag_api_t nosaic_lag_api = {
    .create_lag                 = nosaic_create_lag,
    .remove_lag                 = nosaic_remove_lag,
    .set_lag_attribute          = nosaic_set_lag_attribute,
    .get_lag_attribute          = nosaic_get_lag_attribute,
    .create_lag_member          = nosaic_create_lag_member,
    .remove_lag_member          = nosaic_remove_lag_member,
    .set_lag_member_attribute   = nosaic_set_lag_member_attribute,
    .get_lag_member_attribute   = nosaic_get_lag_member_attribute,
    .create_lag_members         = (sai_bulk_object_create_fn)nosaic_not_implemented_lag,
    .remove_lag_members         = (sai_bulk_object_remove_fn)nosaic_not_implemented_lag,
};
