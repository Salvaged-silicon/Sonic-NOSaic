/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SAI_API_ACL on the TD2 ingress field processor (IFP).
 *
 * A SAI ACL table is one FP group, its qualifier set built from the table's
 * FIELD_* attributes. A SAI ACL entry is kept in software and becomes one FP
 * entry per port the table is bound to. Ingress stage only; egress tables
 * are refused, and AclOrch learns that from SAI_SWITCH_ATTR_ACL_STAGE_EGRESS
 * reporting no actions.
 *
 * THE PORT IS QUALIFIED AS SrcPort, ONE FP ENTRY PER BOUND PORT. The SDK's
 * InPorts qualifier is a port bitmap held in FP_GLOBAL_MASK_TCAM, a gate in
 * front of the slice with one copy per ingress pipeline. NOSaic found on
 * this family that only one copy takes the aggregate write, and a zero mask
 * in the other matches everything: an ACL scoped to one port applied to all
 * of them (nosaic-switch datapath/common/acl.c). SrcPort is a field of the
 * key itself. The price is TCAM space: a rule bound to N ports costs N
 * entries. SAI's IN_PORTS / IN_PORT field narrows that set further.
 *
 * Binding: a port or LAG's SAI_*_ATTR_INGRESS_ACL names a table or a table
 * group (PortsOrch uses a group per port). Any change to a binding, a group's
 * members, or a bound LAG's members re-derives every table's port set and
 * rebuilds the FP entries of the tables whose set changed.
 *
 * DENY IS DROP AND ALSO "DO NOT PUNT". Actions of two FP groups combine, and
 * the hostif traps (sai_hostif.c) live in another group: a packet dropped
 * here would still be copied to the CPU by them. So SAI's DROP adds
 * CopyToCpuCancel, and the ACL groups sit above the trap group in priority
 * (NOSAIC_ACL_GROUP_PRI_BASE), so their "copy to CPU?" answer stands. Same as
 * NOSaic, and as Cumulus did before it.
 *
 * Counters: a SAI ACL counter is one FP stat (packets + bytes), created in
 * its table's group and attached to every FP entry made from the SAI entries
 * that name it. syncd's flex counter reads it with get_acl_counter_attribute.
 */
#include "sai_nosaic_internal.h"

#include <bcm/field.h>
#include <bcm/error.h>
#include <bcm/stack.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOSAIC_ACL_MAX_TABLES      16
#define NOSAIC_ACL_MAX_ENTRIES     2048
#define NOSAIC_ACL_MAX_COUNTERS    2048
#define NOSAIC_ACL_MAX_RANGES      64
#define NOSAIC_ACL_MAX_GROUPS      128
#define NOSAIC_ACL_MAX_MEMBERS     512
#define NOSAIC_ACL_MAX_ENTRY_RANGES 4
#define NOSAIC_ACL_PORTS           256  /* bcm port numbers, as sai_port.c */
#define NOSAIC_ACL_GROUP_PRI_BASE  100  /* above the trap group's */

/* ---- field map: SAI table/entry FIELD_* <-> bcm qualifier --------------- */

/* The entry attribute for a field is at the same offset from
 * SAI_ACL_ENTRY_ATTR_FIELD_START as the table attribute is from
 * SAI_ACL_TABLE_ATTR_FIELD_START (SAI keeps the two enums aligned). */
#define ENTRY_FIELD(tf) \
    ((sai_attr_id_t)((tf) - SAI_ACL_TABLE_ATTR_FIELD_START + SAI_ACL_ENTRY_ATTR_FIELD_START))
#define NFIELDS (SAI_ACL_TABLE_ATTR_FIELD_END - SAI_ACL_TABLE_ATTR_FIELD_START + 1)

typedef struct {
    sai_attr_id_t table_field;
    bcm_field_qualify_t q;
} field_map_t;

static const field_map_t g_fields[] = {
    { SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6,        bcmFieldQualifySrcIp6 },
    { SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6,        bcmFieldQualifyDstIp6 },
    { SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC,         bcmFieldQualifySrcMac },
    { SAI_ACL_TABLE_ATTR_FIELD_DST_MAC,         bcmFieldQualifyDstMac },
    { SAI_ACL_TABLE_ATTR_FIELD_SRC_IP,          bcmFieldQualifySrcIp },
    { SAI_ACL_TABLE_ATTR_FIELD_DST_IP,          bcmFieldQualifyDstIp },
    { SAI_ACL_TABLE_ATTR_FIELD_IN_PORTS,        bcmFieldQualifySrcPort },
    { SAI_ACL_TABLE_ATTR_FIELD_IN_PORT,         bcmFieldQualifySrcPort },
    { SAI_ACL_TABLE_ATTR_FIELD_OUTER_VLAN_ID,   bcmFieldQualifyOuterVlanId },
    { SAI_ACL_TABLE_ATTR_FIELD_L4_SRC_PORT,     bcmFieldQualifyL4SrcPort },
    { SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT,     bcmFieldQualifyL4DstPort },
    { SAI_ACL_TABLE_ATTR_FIELD_ETHER_TYPE,      bcmFieldQualifyEtherType },
    { SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL,     bcmFieldQualifyIpProtocol },
    { SAI_ACL_TABLE_ATTR_FIELD_IPV6_NEXT_HEADER, bcmFieldQualifyIp6NextHeader },
    { SAI_ACL_TABLE_ATTR_FIELD_DSCP,            bcmFieldQualifyTos },
    { SAI_ACL_TABLE_ATTR_FIELD_TCP_FLAGS,       bcmFieldQualifyTcpControl },
    { SAI_ACL_TABLE_ATTR_FIELD_ACL_IP_TYPE,     bcmFieldQualifyIpType },
    { SAI_ACL_TABLE_ATTR_FIELD_ICMP_TYPE,       bcmFieldQualifyIcmpTypeCode },
    { SAI_ACL_TABLE_ATTR_FIELD_ICMP_CODE,       bcmFieldQualifyIcmpTypeCode },
    { SAI_ACL_TABLE_ATTR_FIELD_ICMPV6_TYPE,     bcmFieldQualifyIcmpTypeCode },
    { SAI_ACL_TABLE_ATTR_FIELD_ICMPV6_CODE,     bcmFieldQualifyIcmpTypeCode },
    { SAI_ACL_TABLE_ATTR_FIELD_ACL_RANGE_TYPE,  bcmFieldQualifyRangeCheck },
};
#define N_FIELD_MAP (sizeof(g_fields) / sizeof(g_fields[0]))

static const field_map_t *field_lookup(sai_attr_id_t table_field)
{
    size_t i;
    for (i = 0; i < N_FIELD_MAP; i++) {
        if (g_fields[i].table_field == table_field) {
            return &g_fields[i];
        }
    }
    return NULL;
}

/* ---- objects ----------------------------------------------------------- */

typedef struct {
    int used;
    unsigned char field[NFIELDS];   /* FIELD_* the table was created with */
    int32_t bpt[4];                 /* bind point types, as given */
    uint32_t n_bpt;
    int32_t actions[16];
    uint32_t n_actions;
    bcm_field_group_t group;
    bcm_pbmp_t ports;               /* bound ports, as last applied */
    int n_entries, n_counters;
} acl_table_t;

typedef struct {
    int used;
    int table;
    uint32_t priority;
    int admin;
    /* match: enable flags plus values, by field offset */
    unsigned char on[NFIELDS];
    sai_acl_field_data_t f[NFIELDS];
    bcm_pbmp_t in_ports;            /* IN_PORTS / IN_PORT, if on */
    sai_object_id_t ranges[NOSAIC_ACL_MAX_ENTRY_RANGES];
    uint32_t n_ranges;
    /* actions */
    int has_pkt_action;
    sai_packet_action_t pkt_action;
    sai_object_id_t redirect;       /* SAI_NULL_OBJECT_ID: none */
    sai_object_id_t counter;        /* SAI_NULL_OBJECT_ID: none */
    /* hardware: one FP entry per port */
    int n_hw;
    bcm_port_t *hw_port;
    bcm_field_entry_t *hw_eid;
} acl_entry_t;

typedef struct {
    int used;
    int table;
    int stat_id;
    int packets, bytes;             /* ENABLE_*_COUNT */
} acl_counter_t;

typedef struct {
    int used;
    sai_acl_range_type_t type;
    sai_u32_range_t limit;
    bcm_field_range_t rid;
} acl_range_t;

typedef struct {
    int used;
    sai_acl_stage_t stage;
    sai_acl_table_group_type_t type;
    int32_t bpt[4];
    uint32_t n_bpt;
} acl_group_t;

typedef struct {
    int used;
    int group;
    int table;
    uint32_t priority;
} acl_member_t;

static acl_table_t   g_tbl[NOSAIC_ACL_MAX_TABLES];
static acl_entry_t   g_ent[NOSAIC_ACL_MAX_ENTRIES];
static acl_counter_t g_cnt[NOSAIC_ACL_MAX_COUNTERS];
static acl_range_t   g_rng[NOSAIC_ACL_MAX_RANGES];
static acl_group_t   g_grp[NOSAIC_ACL_MAX_GROUPS];
static acl_member_t  g_mbr[NOSAIC_ACL_MAX_MEMBERS];

/* What each port / LAG has as INGRESS_ACL (a table or group oid). */
static sai_object_id_t g_port_acl[NOSAIC_ACL_PORTS];
static sai_object_id_t g_lag_acl[NOSAIC_MAX_LAG];

#define UNIT (g_nosaic_switch.bcm_unit)

static sai_object_id_t mkoid(sai_object_type_t t, int idx)
{
    return NOSAIC_OID_MAKE(t, 0, (uint64_t)idx + 1);
}

static int oid_idx(sai_object_id_t oid, sai_object_type_t t, int max)
{
    uint64_t h;
    if (oid == SAI_NULL_OBJECT_ID || NOSAIC_OID_TYPE(oid) != t) {
        return -1;
    }
    h = NOSAIC_OID_HANDLE(oid);
    if (h < 1 || h > (uint64_t)max) {
        return -1;
    }
    return (int)(h - 1);
}

#define TABLE_IDX(o)   oid_idx((o), SAI_OBJECT_TYPE_ACL_TABLE, NOSAIC_ACL_MAX_TABLES)
#define ENTRY_IDX(o)   oid_idx((o), SAI_OBJECT_TYPE_ACL_ENTRY, NOSAIC_ACL_MAX_ENTRIES)
#define COUNTER_IDX(o) oid_idx((o), SAI_OBJECT_TYPE_ACL_COUNTER, NOSAIC_ACL_MAX_COUNTERS)
#define RANGE_IDX(o)   oid_idx((o), SAI_OBJECT_TYPE_ACL_RANGE, NOSAIC_ACL_MAX_RANGES)
#define GROUP_IDX(o)   oid_idx((o), SAI_OBJECT_TYPE_ACL_TABLE_GROUP, NOSAIC_ACL_MAX_GROUPS)
#define MEMBER_IDX(o)  oid_idx((o), SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, NOSAIC_ACL_MAX_MEMBERS)

#define T_OK(i)  ((i) >= 0 && g_tbl[i].used)
#define E_OK(i)  ((i) >= 0 && g_ent[i].used)
#define C_OK(i)  ((i) >= 0 && g_cnt[i].used)
#define R_OK(i)  ((i) >= 0 && g_rng[i].used)
#define G_OK(i)  ((i) >= 0 && g_grp[i].used)
#define M_OK(i)  ((i) >= 0 && g_mbr[i].used)

static sai_status_t attr_err(sai_status_t base, uint32_t i)
{
    return (sai_status_t)(base + (sai_status_t)i);
}

/* ---- binding: which ports does each table apply to ---------------------- */

/* Does ACL object `acl` (a table or a group) contain table t? */
static int acl_has_table(sai_object_id_t acl, int t)
{
    int g, m;
    if (acl == SAI_NULL_OBJECT_ID) {
        return 0;
    }
    if (TABLE_IDX(acl) == t) {
        return 1;
    }
    g = GROUP_IDX(acl);
    if (!G_OK(g)) {
        return 0;
    }
    for (m = 0; m < NOSAIC_ACL_MAX_MEMBERS; m++) {
        if (g_mbr[m].used && g_mbr[m].group == g && g_mbr[m].table == t) {
            return 1;
        }
    }
    return 0;
}

static void table_ports(int t, bcm_pbmp_t *out)
{
    int p, l;
    BCM_PBMP_CLEAR(*out);
    for (p = 0; p < NOSAIC_ACL_PORTS; p++) {
        if (acl_has_table(g_port_acl[p], t)) {
            BCM_PBMP_PORT_ADD(*out, p);
        }
    }
    for (l = 0; l < NOSAIC_MAX_LAG; l++) {
        if (acl_has_table(g_lag_acl[l], t)) {
            bcm_pbmp_t m;
            if (nosaic_lag_member_pbmp(NOSAIC_EP_LAG_BIT | l, &m) == 0) {
                BCM_PBMP_OR(*out, m);
            }
        }
    }
}

/* ---- FP entries --------------------------------------------------------- */

static void entry_hw_remove(acl_entry_t *e)
{
    int i;
    for (i = 0; i < e->n_hw; i++) {
        if (e->counter != SAI_NULL_OBJECT_ID) {
            int c = COUNTER_IDX(e->counter);
            if (C_OK(c)) {
                (void)bcm_field_entry_stat_detach(UNIT, e->hw_eid[i],
                                                  g_cnt[c].stat_id);
            }
        }
        (void)bcm_field_entry_remove(UNIT, e->hw_eid[i]);
        (void)bcm_field_entry_destroy(UNIT, e->hw_eid[i]);
    }
    free(e->hw_port);
    free(e->hw_eid);
    e->hw_port = NULL;
    e->hw_eid = NULL;
    e->n_hw = 0;
}

static int off(sai_attr_id_t table_field)
{
    return (int)(table_field - SAI_ACL_TABLE_ATTR_FIELD_START);
}

#define ON(e, tf) ((e)->on[off(tf)])
#define FD(e, tf) (&(e)->f[off(tf)])

static int qualify(acl_entry_t *e, bcm_field_entry_t eid)
{
    int rv = BCM_E_NONE;
    uint32_t i;
    const sai_acl_field_data_t *d;

#define Q(call) do { rv = (call); if (BCM_FAILURE(rv)) { \
        printf("NOSAIC-DIAG: acl qualify %s: %s\n", #call, bcm_errmsg(rv)); \
        return rv; } } while (0)

    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_IP)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_IP);
        Q(bcm_field_qualify_SrcIp(UNIT, eid, ntohl(d->data.ip4), ntohl(d->mask.ip4)));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_DST_IP)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_DST_IP);
        Q(bcm_field_qualify_DstIp(UNIT, eid, ntohl(d->data.ip4), ntohl(d->mask.ip4)));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6)) {
        bcm_ip6_t a, m;
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6);
        memcpy(a, d->data.ip6, 16); memcpy(m, d->mask.ip6, 16);
        Q(bcm_field_qualify_SrcIp6(UNIT, eid, a, m));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6)) {
        bcm_ip6_t a, m;
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6);
        memcpy(a, d->data.ip6, 16); memcpy(m, d->mask.ip6, 16);
        Q(bcm_field_qualify_DstIp6(UNIT, eid, a, m));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC)) {
        bcm_mac_t a, m;
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC);
        memcpy(a, d->data.mac, 6); memcpy(m, d->mask.mac, 6);
        Q(bcm_field_qualify_SrcMac(UNIT, eid, a, m));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_DST_MAC)) {
        bcm_mac_t a, m;
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_DST_MAC);
        memcpy(a, d->data.mac, 6); memcpy(m, d->mask.mac, 6);
        Q(bcm_field_qualify_DstMac(UNIT, eid, a, m));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_OUTER_VLAN_ID)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_OUTER_VLAN_ID);
        Q(bcm_field_qualify_OuterVlanId(UNIT, eid, d->data.u16, d->mask.u16 & 0xFFF));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_L4_SRC_PORT)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_L4_SRC_PORT);
        Q(bcm_field_qualify_L4SrcPort(UNIT, eid, d->data.u16, d->mask.u16));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT);
        Q(bcm_field_qualify_L4DstPort(UNIT, eid, d->data.u16, d->mask.u16));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_ETHER_TYPE)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_ETHER_TYPE);
        Q(bcm_field_qualify_EtherType(UNIT, eid, d->data.u16, d->mask.u16));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL);
        Q(bcm_field_qualify_IpProtocol(UNIT, eid, d->data.u8, d->mask.u8));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_IPV6_NEXT_HEADER)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_IPV6_NEXT_HEADER);
        Q(bcm_field_qualify_Ip6NextHeader(UNIT, eid, d->data.u8, d->mask.u8));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_DSCP)) {
        /* TD2 matches the whole TOS byte; DSCP is its top six bits. */
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_DSCP);
        Q(bcm_field_qualify_Tos(UNIT, eid, (uint8_t)(d->data.u8 << 2),
                                (uint8_t)((d->mask.u8 & 0x3F) << 2)));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_TCP_FLAGS)) {
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_TCP_FLAGS);
        Q(bcm_field_qualify_TcpControl(UNIT, eid, d->data.u8, d->mask.u8));
    }
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_ACL_IP_TYPE)) {
        bcm_field_IpType_t ty = bcmFieldIpTypeAny;
        d = FD(e, SAI_ACL_TABLE_ATTR_FIELD_ACL_IP_TYPE);
        switch (d->data.s32) {
        case SAI_ACL_IP_TYPE_ANY:          ty = bcmFieldIpTypeAny; break;
        case SAI_ACL_IP_TYPE_IP:           ty = bcmFieldIpTypeIp; break;
        case SAI_ACL_IP_TYPE_NON_IP:       ty = bcmFieldIpTypeNonIp; break;
        case SAI_ACL_IP_TYPE_IPV4ANY:      ty = bcmFieldIpTypeIpv4Any; break;
        case SAI_ACL_IP_TYPE_NON_IPV4:     ty = bcmFieldIpTypeIpv4Not; break;
        case SAI_ACL_IP_TYPE_IPV6ANY:      ty = bcmFieldIpTypeIpv6; break;
        case SAI_ACL_IP_TYPE_NON_IPV6:     ty = bcmFieldIpTypeIpv6Not; break;
        case SAI_ACL_IP_TYPE_ARP:          ty = bcmFieldIpTypeArp; break;
        case SAI_ACL_IP_TYPE_ARP_REQUEST:  ty = bcmFieldIpTypeArpRequest; break;
        case SAI_ACL_IP_TYPE_ARP_REPLY:    ty = bcmFieldIpTypeArpReply; break;
        default: return BCM_E_PARAM;
        }
        if (ty != bcmFieldIpTypeAny) {
            Q(bcm_field_qualify_IpType(UNIT, eid, ty));
        }
    }
    {
        /* ICMP (or ICMPv6) type and code share one 16-bit qualifier. */
        uint16_t data = 0, mask = 0;
        int any = 0;
        static const sai_attr_id_t ty[] = { SAI_ACL_TABLE_ATTR_FIELD_ICMP_TYPE,
                                            SAI_ACL_TABLE_ATTR_FIELD_ICMPV6_TYPE };
        static const sai_attr_id_t co[] = { SAI_ACL_TABLE_ATTR_FIELD_ICMP_CODE,
                                            SAI_ACL_TABLE_ATTR_FIELD_ICMPV6_CODE };
        for (i = 0; i < 2; i++) {
            if (ON(e, ty[i])) {
                d = FD(e, ty[i]);
                data |= (uint16_t)(d->data.u8 << 8); mask |= (uint16_t)(d->mask.u8 << 8);
                any = 1;
            }
            if (ON(e, co[i])) {
                d = FD(e, co[i]);
                data |= d->data.u8; mask |= d->mask.u8;
                any = 1;
            }
        }
        if (any) {
            Q(bcm_field_qualify_IcmpTypeCode(UNIT, eid, data, mask));
        }
    }
    for (i = 0; i < e->n_ranges; i++) {
        int r = RANGE_IDX(e->ranges[i]);
        if (!R_OK(r)) {
            return BCM_E_NOT_FOUND;
        }
        Q(bcm_field_qualify_RangeCheck(UNIT, eid, g_rng[r].rid, 0));
    }
#undef Q
    return rv;
}

static int add_actions(acl_entry_t *e, bcm_field_entry_t eid)
{
    int rv;

#define A(act, p0, p1) do { rv = bcm_field_action_add(UNIT, eid, (act), (p0), (p1)); \
        if (BCM_FAILURE(rv)) { \
            printf("NOSAIC-DIAG: acl action %s: %s\n", #act, bcm_errmsg(rv)); \
            return rv; } } while (0)

    if (e->has_pkt_action) {
        switch (e->pkt_action) {
        case SAI_PACKET_ACTION_DROP:
        case SAI_PACKET_ACTION_DENY:
            A(bcmFieldActionDrop, 0, 0);
            A(bcmFieldActionCopyToCpuCancel, 0, 0);
            break;
        case SAI_PACKET_ACTION_TRAP:
            A(bcmFieldActionDrop, 0, 0);
            A(bcmFieldActionCopyToCpu, 0, 0);
            break;
        case SAI_PACKET_ACTION_COPY:
        case SAI_PACKET_ACTION_LOG:
            A(bcmFieldActionCopyToCpu, 0, 0);
            break;
        case SAI_PACKET_ACTION_TRANSIT:
        case SAI_PACKET_ACTION_COPY_CANCEL:
            A(bcmFieldActionCopyToCpuCancel, 0, 0);
            break;
        case SAI_PACKET_ACTION_FORWARD:
            /* A permit: the match that wins, with nothing to do. */
            break;
        default:
            return BCM_E_PARAM;
        }
    }
    if (e->redirect != SAI_NULL_OBJECT_ID) {
        sai_object_type_t ot = NOSAIC_OID_TYPE(e->redirect);
        if (ot == SAI_OBJECT_TYPE_PORT) {
            bcm_gport_t gp;
            rv = bcm_port_gport_get(UNIT, (bcm_port_t)NOSAIC_OID_HANDLE(e->redirect), &gp);
            if (BCM_FAILURE(rv)) {
                return rv;
            }
            A(bcmFieldActionRedirectPort, 0, gp);
        } else if (ot == SAI_OBJECT_TYPE_LAG) {
            bcm_trunk_t tid;
            int ep = nosaic_lag_ep_from_oid(e->redirect);
            if (ep < 0 || nosaic_lag_tid(ep, &tid) != 0) {
                return BCM_E_NOT_FOUND;
            }
            A(bcmFieldActionRedirectTrunk, tid, 0);
        } else if (ot == SAI_OBJECT_TYPE_NEXT_HOP) {
            A(bcmFieldActionL3Switch, (uint32)NOSAIC_OID_HANDLE(e->redirect), 0);
        } else if (ot == SAI_OBJECT_TYPE_NEXT_HOP_GROUP) {
            bcm_if_t ecmp;
            if (nosaic_nhg_target(e->redirect, &ecmp) != 0) {
                return BCM_E_NOT_FOUND;
            }
            A(bcmFieldActionL3Switch, (uint32)ecmp, 0);
        } else {
            return BCM_E_PARAM;
        }
    }
#undef A
    return BCM_E_NONE;
}

/* (Re)build entry e's FP entries for its table's current port set. */
static int entry_sync(acl_entry_t *e)
{
    acl_table_t *t = &g_tbl[e->table];
    bcm_pbmp_t ports;
    bcm_port_t p;
    int n = 0, cnt, rv = BCM_E_NONE;
    bcm_module_t modid = 0;

    entry_hw_remove(e);
    if (!e->admin) {
        return BCM_E_NONE;
    }
    ports = t->ports;
    if (ON(e, SAI_ACL_TABLE_ATTR_FIELD_IN_PORTS) ||
        ON(e, SAI_ACL_TABLE_ATTR_FIELD_IN_PORT)) {
        BCM_PBMP_AND(ports, e->in_ports);
    }
    BCM_PBMP_COUNT(ports, cnt);
    if (cnt == 0) {
        return BCM_E_NONE;
    }
    e->hw_port = calloc((size_t)cnt, sizeof(bcm_port_t));
    e->hw_eid = calloc((size_t)cnt, sizeof(bcm_field_entry_t));
    if (!e->hw_port || !e->hw_eid) {
        free(e->hw_port); free(e->hw_eid);
        e->hw_port = NULL; e->hw_eid = NULL;
        return BCM_E_MEMORY;
    }
    (void)bcm_stk_my_modid_get(UNIT, &modid);

    BCM_PBMP_ITER(ports, p) {
        bcm_field_entry_t eid;
        rv = bcm_field_entry_create(UNIT, t->group, &eid);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: acl entry_create (table %d port %d): %s\n",
                   e->table, p, bcm_errmsg(rv));
            break;
        }
        e->hw_port[n] = p;
        e->hw_eid[n] = eid;
        n++;
        e->n_hw = n;
        rv = bcm_field_qualify_SrcPort(UNIT, eid, modid, BCM_FIELD_EXACT_MATCH_MASK,
                                       p, BCM_FIELD_EXACT_MATCH_MASK);
        if (BCM_SUCCESS(rv)) rv = qualify(e, eid);
        if (BCM_SUCCESS(rv)) rv = add_actions(e, eid);
        if (BCM_SUCCESS(rv) && e->counter != SAI_NULL_OBJECT_ID) {
            int c = COUNTER_IDX(e->counter);
            rv = C_OK(c) ? bcm_field_entry_stat_attach(UNIT, eid, g_cnt[c].stat_id)
                         : BCM_E_NOT_FOUND;
            if (BCM_FAILURE(rv)) {
                printf("NOSAIC-DIAG: acl stat_attach: %s\n", bcm_errmsg(rv));
            }
        }
        if (BCM_SUCCESS(rv)) rv = bcm_field_entry_prio_set(UNIT, eid, (int)e->priority);
        if (BCM_SUCCESS(rv)) rv = bcm_field_entry_install(UNIT, eid);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: acl entry (table %d port %d prio %u): %s\n",
                   e->table, p, e->priority, bcm_errmsg(rv));
            break;
        }
    }
    if (BCM_FAILURE(rv)) {
        entry_hw_remove(e);
    }
    return rv;
}

/* Re-derive every table's port set; rebuild the tables whose set changed
 * (all of them with `force`). Called on any binding change. */
static void acl_resync(int force_table)
{
    int t, i;
    for (t = 0; t < NOSAIC_ACL_MAX_TABLES; t++) {
        bcm_pbmp_t now;
        if (!g_tbl[t].used) {
            continue;
        }
        table_ports(t, &now);
        if (t != force_table && BCM_PBMP_EQ(now, g_tbl[t].ports)) {
            continue;
        }
        g_tbl[t].ports = now;
        for (i = 0; i < NOSAIC_ACL_MAX_ENTRIES; i++) {
            if (g_ent[i].used && g_ent[i].table == t) {
                (void)entry_sync(&g_ent[i]);
            }
        }
    }
}

/* ---- binding hooks for sai_port.c / sai_lag.c --------------------------- */

static int acl_bindable(sai_object_id_t acl)
{
    return acl == SAI_NULL_OBJECT_ID || T_OK(TABLE_IDX(acl)) || G_OK(GROUP_IDX(acl));
}

sai_status_t nosaic_acl_port_bind(bcm_port_t port, sai_object_id_t acl)
{
    if (port < 0 || port >= NOSAIC_ACL_PORTS || !acl_bindable(acl)) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    g_port_acl[port] = acl;
    acl_resync(-1);
    return SAI_STATUS_SUCCESS;
}

sai_object_id_t nosaic_acl_port_bound(bcm_port_t port)
{
    return (port >= 0 && port < NOSAIC_ACL_PORTS) ? g_port_acl[port] : SAI_NULL_OBJECT_ID;
}

sai_status_t nosaic_acl_lag_bind(int ep, sai_object_id_t acl)
{
    int l = NOSAIC_EP_LAG_IDX(ep);
    if (!NOSAIC_EP_IS_LAG(ep) || l >= NOSAIC_MAX_LAG || !acl_bindable(acl)) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    g_lag_acl[l] = acl;
    acl_resync(-1);
    return SAI_STATUS_SUCCESS;
}

sai_object_id_t nosaic_acl_lag_bound(int ep)
{
    int l = NOSAIC_EP_LAG_IDX(ep);
    return (NOSAIC_EP_IS_LAG(ep) && l < NOSAIC_MAX_LAG) ? g_lag_acl[l] : SAI_NULL_OBJECT_ID;
}

void nosaic_acl_lag_changed(int ep)
{
    int l = NOSAIC_EP_LAG_IDX(ep);
    if (NOSAIC_EP_IS_LAG(ep) && l < NOSAIC_MAX_LAG && g_lag_acl[l] != SAI_NULL_OBJECT_ID) {
        acl_resync(-1);
    }
}

/* ---- ACL table ---------------------------------------------------------- */

static sai_status_t nosaic_create_acl_table(sai_object_id_t *acl_table_id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    acl_table_t *t;
    bcm_field_qset_t qset;
    int idx, rv;
    uint32_t i, j;
    (void)switch_id;

    for (idx = 0; idx < NOSAIC_ACL_MAX_TABLES && g_tbl[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_TABLES) {
        return SAI_STATUS_TABLE_FULL;
    }
    t = &g_tbl[idx];
    memset(t, 0, sizeof(*t));

    BCM_FIELD_QSET_INIT(qset);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyStageIngress);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifySrcPort);

    for (i = 0; i < attr_count; i++) {
        const sai_attribute_t *a = &attr_list[i];
        if (a->id >= SAI_ACL_TABLE_ATTR_FIELD_START && a->id <= SAI_ACL_TABLE_ATTR_FIELD_END) {
            const field_map_t *fm;
            int on = (a->id == SAI_ACL_TABLE_ATTR_FIELD_ACL_RANGE_TYPE)
                         ? a->value.s32list.count > 0 : a->value.booldata;
            if (!on) {
                continue;
            }
            fm = field_lookup(a->id);
            if (!fm) {
                printf("NOSAIC-DIAG: acl table: field attr %d not supported\n", a->id);
                return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
            }
            if (a->id == SAI_ACL_TABLE_ATTR_FIELD_ACL_RANGE_TYPE) {
                for (j = 0; j < a->value.s32list.count; j++) {
                    int32_t rt = a->value.s32list.list[j];
                    if (rt != SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE &&
                        rt != SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE) {
                        return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
                    }
                }
            }
            t->field[off(a->id)] = 1;
            BCM_FIELD_QSET_ADD(qset, fm->q);
            continue;
        }
        switch (a->id) {
        case SAI_ACL_TABLE_ATTR_ACL_STAGE:
            if (a->value.s32 != SAI_ACL_STAGE_INGRESS) {
                return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
            }
            break;
        case SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST:
            for (j = 0; j < a->value.s32list.count; j++) {
                int32_t b = a->value.s32list.list[j];
                if (b != SAI_ACL_BIND_POINT_TYPE_PORT && b != SAI_ACL_BIND_POINT_TYPE_LAG) {
                    return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
                }
                if (t->n_bpt < 4) t->bpt[t->n_bpt++] = b;
            }
            break;
        case SAI_ACL_TABLE_ATTR_ACL_ACTION_TYPE_LIST:
            for (j = 0; j < a->value.s32list.count && t->n_actions < 16; j++) {
                t->actions[t->n_actions++] = a->value.s32list.list[j];
            }
            break;
        case SAI_ACL_TABLE_ATTR_SIZE:
            break;
        default:
            printf("NOSAIC-DIAG: acl table: attr %d not supported\n", a->id);
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }

    rv = bcm_field_group_create(UNIT, qset, NOSAIC_ACL_GROUP_PRI_BASE + idx, &t->group);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: acl table %d: group_create: %s\n", idx, bcm_errmsg(rv));
        return rv == BCM_E_RESOURCE ? SAI_STATUS_INSUFFICIENT_RESOURCES
                                    : nosaic_bcm_rv_to_sai(rv);
    }
    {
        bcm_field_group_mode_t mode = bcmFieldGroupModeSingle;
        (void)bcm_field_group_mode_get(UNIT, t->group, &mode);
        printf("NOSAIC-DIAG: acl table %d: FP group %d, mode %d\n", idx, t->group, (int)mode);
        fflush(stdout);
    }
    t->used = 1;
    table_ports(idx, &t->ports);
    *acl_table_id = mkoid(SAI_OBJECT_TYPE_ACL_TABLE, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_table(sai_object_id_t acl_table_id)
{
    int idx = TABLE_IDX(acl_table_id), m;
    if (!T_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (g_tbl[idx].n_entries || g_tbl[idx].n_counters) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    for (m = 0; m < NOSAIC_ACL_MAX_MEMBERS; m++) {
        if (g_mbr[m].used && g_mbr[m].table == idx) {
            return SAI_STATUS_OBJECT_IN_USE;
        }
    }
    (void)bcm_field_group_destroy(UNIT, g_tbl[idx].group);
    memset(&g_tbl[idx], 0, sizeof(g_tbl[idx]));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_table_attribute(sai_object_id_t id, const sai_attribute_t *attr)
{
    (void)id; (void)attr;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t nosaic_get_acl_table_attribute(sai_object_id_t id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = TABLE_IDX(id);
    uint32_t i, j;
    acl_table_t *t;
    if (!T_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    t = &g_tbl[idx];
    for (i = 0; i < attr_count; i++) {
        sai_attribute_t *a = &attr_list[i];
        if (a->id >= SAI_ACL_TABLE_ATTR_FIELD_START && a->id <= SAI_ACL_TABLE_ATTR_FIELD_END &&
            a->id != SAI_ACL_TABLE_ATTR_FIELD_ACL_RANGE_TYPE) {
            a->value.booldata = t->field[off(a->id)] != 0;
            continue;
        }
        switch (a->id) {
        case SAI_ACL_TABLE_ATTR_ACL_STAGE:
            a->value.s32 = SAI_ACL_STAGE_INGRESS;
            break;
        case SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST:
            if (a->value.s32list.count < t->n_bpt) {
                a->value.s32list.count = t->n_bpt;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (j = 0; j < t->n_bpt; j++) a->value.s32list.list[j] = t->bpt[j];
            a->value.s32list.count = t->n_bpt;
            break;
        case SAI_ACL_TABLE_ATTR_AVAILABLE_ACL_ENTRY:
            a->value.u32 = (uint32_t)(NOSAIC_ACL_MAX_ENTRIES - t->n_entries);
            break;
        case SAI_ACL_TABLE_ATTR_AVAILABLE_ACL_COUNTER:
            a->value.u32 = (uint32_t)(NOSAIC_ACL_MAX_COUNTERS - t->n_counters);
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- ACL entry ---------------------------------------------------------- */

static sai_status_t entry_attr(acl_entry_t *e, const sai_attribute_t *a, uint32_t i, int creating)
{
    acl_table_t *t = &g_tbl[e->table];

    if (a->id >= SAI_ACL_ENTRY_ATTR_FIELD_START && a->id <= SAI_ACL_ENTRY_ATTR_FIELD_END) {
        sai_attr_id_t tf = (sai_attr_id_t)(a->id - SAI_ACL_ENTRY_ATTR_FIELD_START +
                                           SAI_ACL_TABLE_ATTR_FIELD_START);
        int o = off(tf);
        const sai_acl_field_data_t *d = &a->value.aclfield;
        if (!field_lookup(tf)) {
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
        if (d->enable && !t->field[o]) {
            /* Not in the table's key. */
            return attr_err(SAI_STATUS_INVALID_ATTRIBUTE_0, i);
        }
        e->on[o] = d->enable ? 1 : 0;
        if (tf == SAI_ACL_TABLE_ATTR_FIELD_IN_PORTS) {
            uint32_t k;
            BCM_PBMP_CLEAR(e->in_ports);
            for (k = 0; d->enable && k < d->data.objlist.count; k++) {
                sai_object_id_t po = d->data.objlist.list[k];
                if (NOSAIC_OID_TYPE(po) != SAI_OBJECT_TYPE_PORT) {
                    return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
                }
                BCM_PBMP_PORT_ADD(e->in_ports, (bcm_port_t)NOSAIC_OID_HANDLE(po));
            }
        } else if (tf == SAI_ACL_TABLE_ATTR_FIELD_IN_PORT) {
            BCM_PBMP_CLEAR(e->in_ports);
            if (d->enable) {
                if (NOSAIC_OID_TYPE(d->data.oid) != SAI_OBJECT_TYPE_PORT) {
                    return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
                }
                BCM_PBMP_PORT_ADD(e->in_ports, (bcm_port_t)NOSAIC_OID_HANDLE(d->data.oid));
            }
        } else if (tf == SAI_ACL_TABLE_ATTR_FIELD_ACL_RANGE_TYPE) {
            uint32_t k;
            e->n_ranges = 0;
            for (k = 0; d->enable && k < d->data.objlist.count; k++) {
                if (k >= NOSAIC_ACL_MAX_ENTRY_RANGES ||
                    !R_OK(RANGE_IDX(d->data.objlist.list[k]))) {
                    return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
                }
                e->ranges[e->n_ranges++] = d->data.objlist.list[k];
            }
        } else {
            e->f[o] = *d;   /* scalar fields: data/mask by value */
        }
        return SAI_STATUS_SUCCESS;
    }

    switch (a->id) {
    case SAI_ACL_ENTRY_ATTR_TABLE_ID:
        return creating ? SAI_STATUS_SUCCESS : attr_err(SAI_STATUS_INVALID_ATTRIBUTE_0, i);
    case SAI_ACL_ENTRY_ATTR_PRIORITY:
        if (a->value.u32 < 1 || a->value.u32 > 16383) {
            return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
        }
        e->priority = a->value.u32;
        return SAI_STATUS_SUCCESS;
    case SAI_ACL_ENTRY_ATTR_ADMIN_STATE:
        e->admin = a->value.booldata ? 1 : 0;
        return SAI_STATUS_SUCCESS;
    case SAI_ACL_ENTRY_ATTR_ACTION_PACKET_ACTION:
        e->has_pkt_action = a->value.aclaction.enable ? 1 : 0;
        e->pkt_action = (sai_packet_action_t)a->value.aclaction.parameter.s32;
        return SAI_STATUS_SUCCESS;
    case SAI_ACL_ENTRY_ATTR_ACTION_REDIRECT: {
        sai_object_id_t o = a->value.aclaction.enable ? a->value.aclaction.parameter.oid
                                                      : SAI_NULL_OBJECT_ID;
        sai_object_type_t ot = NOSAIC_OID_TYPE(o);
        if (o != SAI_NULL_OBJECT_ID && ot != SAI_OBJECT_TYPE_PORT &&
            ot != SAI_OBJECT_TYPE_LAG && ot != SAI_OBJECT_TYPE_NEXT_HOP &&
            ot != SAI_OBJECT_TYPE_NEXT_HOP_GROUP) {
            return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
        }
        e->redirect = o;
        return SAI_STATUS_SUCCESS;
    }
    case SAI_ACL_ENTRY_ATTR_ACTION_COUNTER: {
        sai_object_id_t o = a->value.aclaction.enable ? a->value.aclaction.parameter.oid
                                                      : SAI_NULL_OBJECT_ID;
        if (o != SAI_NULL_OBJECT_ID) {
            int c = COUNTER_IDX(o);
            if (!C_OK(c) || g_cnt[c].table != e->table) {
                return attr_err(SAI_STATUS_INVALID_ATTR_VALUE_0, i);
            }
        }
        e->counter = o;
        return SAI_STATUS_SUCCESS;
    }
    default:
        if (a->id >= SAI_ACL_ENTRY_ATTR_ACTION_START && a->id <= SAI_ACL_ENTRY_ATTR_ACTION_END &&
            !a->value.aclaction.enable) {
            return SAI_STATUS_SUCCESS;   /* a disabled action we don't do */
        }
        printf("NOSAIC-DIAG: acl entry: attr %d not supported\n", a->id);
        return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
    }
}

static sai_status_t nosaic_create_acl_entry(sai_object_id_t *acl_entry_id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    acl_entry_t *e;
    int idx, t = -1, rv;
    uint32_t i;
    sai_status_t st;
    (void)switch_id;

    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_ACL_ENTRY_ATTR_TABLE_ID) {
            t = TABLE_IDX(attr_list[i].value.oid);
        }
    }
    if (!T_OK(t)) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    for (idx = 0; idx < NOSAIC_ACL_MAX_ENTRIES && g_ent[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_ENTRIES) {
        return SAI_STATUS_TABLE_FULL;
    }
    e = &g_ent[idx];
    memset(e, 0, sizeof(*e));
    e->table = t;
    e->priority = 1;
    e->admin = 1;
    for (i = 0; i < attr_count; i++) {
        st = entry_attr(e, &attr_list[i], i, 1);
        if (st != SAI_STATUS_SUCCESS) {
            memset(e, 0, sizeof(*e));
            return st;
        }
    }
    rv = entry_sync(e);
    if (BCM_FAILURE(rv)) {
        memset(e, 0, sizeof(*e));
        return rv == BCM_E_RESOURCE || rv == BCM_E_FULL ? SAI_STATUS_INSUFFICIENT_RESOURCES
                                                         : nosaic_bcm_rv_to_sai(rv);
    }
    e->used = 1;
    g_tbl[t].n_entries++;
    *acl_entry_id = mkoid(SAI_OBJECT_TYPE_ACL_ENTRY, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_entry(sai_object_id_t acl_entry_id)
{
    int idx = ENTRY_IDX(acl_entry_id);
    if (!E_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    entry_hw_remove(&g_ent[idx]);
    g_tbl[g_ent[idx].table].n_entries--;
    memset(&g_ent[idx], 0, sizeof(g_ent[idx]));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_entry_attribute(sai_object_id_t acl_entry_id,
        const sai_attribute_t *attr)
{
    int idx = ENTRY_IDX(acl_entry_id), rv;
    acl_entry_t saved;
    sai_status_t st;
    if (!E_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    /* Remove the old FP entries before changing what they were made from
     * (a counter change must detach the old stat). */
    entry_hw_remove(&g_ent[idx]);
    saved = g_ent[idx];
    st = entry_attr(&g_ent[idx], attr, 0, 0);
    if (st != SAI_STATUS_SUCCESS) {
        g_ent[idx] = saved;
        (void)entry_sync(&g_ent[idx]);
        return st;
    }
    rv = entry_sync(&g_ent[idx]);
    if (BCM_FAILURE(rv)) {
        g_ent[idx] = saved;
        (void)entry_sync(&g_ent[idx]);
        return nosaic_bcm_rv_to_sai(rv);
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_get_acl_entry_attribute(sai_object_id_t acl_entry_id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = ENTRY_IDX(acl_entry_id);
    acl_entry_t *e;
    uint32_t i;
    if (!E_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    e = &g_ent[idx];
    for (i = 0; i < attr_count; i++) {
        sai_attribute_t *a = &attr_list[i];
        switch (a->id) {
        case SAI_ACL_ENTRY_ATTR_TABLE_ID:
            a->value.oid = mkoid(SAI_OBJECT_TYPE_ACL_TABLE, e->table);
            break;
        case SAI_ACL_ENTRY_ATTR_PRIORITY:
            a->value.u32 = e->priority;
            break;
        case SAI_ACL_ENTRY_ATTR_ADMIN_STATE:
            a->value.booldata = e->admin != 0;
            break;
        case SAI_ACL_ENTRY_ATTR_ACTION_PACKET_ACTION:
            a->value.aclaction.enable = e->has_pkt_action != 0;
            a->value.aclaction.parameter.s32 = e->pkt_action;
            break;
        case SAI_ACL_ENTRY_ATTR_ACTION_COUNTER:
            a->value.aclaction.enable = e->counter != SAI_NULL_OBJECT_ID;
            a->value.aclaction.parameter.oid = e->counter;
            break;
        case SAI_ACL_ENTRY_ATTR_ACTION_REDIRECT:
            a->value.aclaction.enable = e->redirect != SAI_NULL_OBJECT_ID;
            a->value.aclaction.parameter.oid = e->redirect;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- ACL counter -------------------------------------------------------- */

static sai_status_t nosaic_create_acl_counter(sai_object_id_t *acl_counter_id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    bcm_field_stat_t st[2] = { bcmFieldStatPackets, bcmFieldStatBytes };
    acl_counter_t *c;
    int idx, t = -1, rv;
    uint32_t i;
    (void)switch_id;

    for (idx = 0; idx < NOSAIC_ACL_MAX_COUNTERS && g_cnt[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_COUNTERS) {
        return SAI_STATUS_TABLE_FULL;
    }
    c = &g_cnt[idx];
    memset(c, 0, sizeof(*c));
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ACL_COUNTER_ATTR_TABLE_ID:
            t = TABLE_IDX(attr_list[i].value.oid);
            break;
        case SAI_ACL_COUNTER_ATTR_ENABLE_PACKET_COUNT:
            c->packets = attr_list[i].value.booldata;
            break;
        case SAI_ACL_COUNTER_ATTR_ENABLE_BYTE_COUNT:
            c->bytes = attr_list[i].value.booldata;
            break;
        case SAI_ACL_COUNTER_ATTR_LABEL:
        case SAI_ACL_COUNTER_ATTR_LABEL_WIDE:
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    if (!T_OK(t)) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    rv = bcm_field_stat_create(UNIT, g_tbl[t].group, 2, st, &c->stat_id);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: acl stat_create (table %d): %s\n", t, bcm_errmsg(rv));
        return nosaic_bcm_rv_to_sai(rv);
    }
    c->table = t;
    c->used = 1;
    g_tbl[t].n_counters++;
    *acl_counter_id = mkoid(SAI_OBJECT_TYPE_ACL_COUNTER, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_counter(sai_object_id_t acl_counter_id)
{
    int idx = COUNTER_IDX(acl_counter_id), i;
    sai_object_id_t oid = acl_counter_id;
    if (!C_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < NOSAIC_ACL_MAX_ENTRIES; i++) {
        if (g_ent[i].used && g_ent[i].counter == oid) {
            return SAI_STATUS_OBJECT_IN_USE;
        }
    }
    (void)bcm_field_stat_destroy(UNIT, g_cnt[idx].stat_id);
    g_tbl[g_cnt[idx].table].n_counters--;
    memset(&g_cnt[idx], 0, sizeof(g_cnt[idx]));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_counter_attribute(sai_object_id_t acl_counter_id,
        const sai_attribute_t *attr)
{
    int idx = COUNTER_IDX(acl_counter_id), rv;
    if (!C_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    switch (attr->id) {
    case SAI_ACL_COUNTER_ATTR_PACKETS:
        rv = bcm_field_stat_set(UNIT, g_cnt[idx].stat_id, bcmFieldStatPackets, attr->value.u64);
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_ACL_COUNTER_ATTR_BYTES:
        rv = bcm_field_stat_set(UNIT, g_cnt[idx].stat_id, bcmFieldStatBytes, attr->value.u64);
        return nosaic_bcm_rv_to_sai(rv);
    case SAI_ACL_COUNTER_ATTR_LABEL:
    case SAI_ACL_COUNTER_ATTR_LABEL_WIDE:
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_NOT_SUPPORTED;
    }
}

static sai_status_t nosaic_get_acl_counter_attribute(sai_object_id_t acl_counter_id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = COUNTER_IDX(acl_counter_id), rv;
    uint32_t i;
    uint64 v;
    if (!C_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        sai_attribute_t *a = &attr_list[i];
        switch (a->id) {
        case SAI_ACL_COUNTER_ATTR_TABLE_ID:
            a->value.oid = mkoid(SAI_OBJECT_TYPE_ACL_TABLE, g_cnt[idx].table);
            break;
        case SAI_ACL_COUNTER_ATTR_ENABLE_PACKET_COUNT:
            a->value.booldata = g_cnt[idx].packets != 0;
            break;
        case SAI_ACL_COUNTER_ATTR_ENABLE_BYTE_COUNT:
            a->value.booldata = g_cnt[idx].bytes != 0;
            break;
        case SAI_ACL_COUNTER_ATTR_PACKETS:
        case SAI_ACL_COUNTER_ATTR_BYTES:
            rv = bcm_field_stat_get(UNIT, g_cnt[idx].stat_id,
                                    a->id == SAI_ACL_COUNTER_ATTR_PACKETS
                                        ? bcmFieldStatPackets : bcmFieldStatBytes, &v);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            a->value.u64 = v;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- ACL range ---------------------------------------------------------- */

static sai_status_t nosaic_create_acl_range(sai_object_id_t *acl_range_id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    acl_range_t *r;
    int idx, rv, have_type = 0, have_limit = 0;
    uint32_t i, flags;
    (void)switch_id;

    for (idx = 0; idx < NOSAIC_ACL_MAX_RANGES && g_rng[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_RANGES) {
        return SAI_STATUS_TABLE_FULL;
    }
    r = &g_rng[idx];
    memset(r, 0, sizeof(*r));
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ACL_RANGE_ATTR_TYPE:
            r->type = (sai_acl_range_type_t)attr_list[i].value.s32;
            if (r->type != SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE &&
                r->type != SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE) {
                return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
            }
            have_type = 1;
            break;
        case SAI_ACL_RANGE_ATTR_LIMIT:
            r->limit = attr_list[i].value.u32range;
            have_limit = 1;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    if (!have_type || !have_limit) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (r->limit.min > r->limit.max || r->limit.max > 65535) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    flags = r->type == SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE ? BCM_FIELD_RANGE_SRCPORT
                                                            : BCM_FIELD_RANGE_DSTPORT;
    rv = bcm_field_range_create(UNIT, &r->rid, flags,
                                (bcm_l4_port_t)r->limit.min, (bcm_l4_port_t)r->limit.max);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: acl range_create: %s\n", bcm_errmsg(rv));
        return nosaic_bcm_rv_to_sai(rv);
    }
    r->used = 1;
    *acl_range_id = mkoid(SAI_OBJECT_TYPE_ACL_RANGE, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_range(sai_object_id_t acl_range_id)
{
    int idx = RANGE_IDX(acl_range_id), i;
    uint32_t k;
    if (!R_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < NOSAIC_ACL_MAX_ENTRIES; i++) {
        for (k = 0; g_ent[i].used && k < g_ent[i].n_ranges; k++) {
            if (g_ent[i].ranges[k] == acl_range_id) {
                return SAI_STATUS_OBJECT_IN_USE;
            }
        }
    }
    (void)bcm_field_range_destroy(UNIT, g_rng[idx].rid);
    memset(&g_rng[idx], 0, sizeof(g_rng[idx]));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_range_attribute(sai_object_id_t id, const sai_attribute_t *attr)
{
    (void)id; (void)attr;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t nosaic_get_acl_range_attribute(sai_object_id_t id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = RANGE_IDX(id);
    uint32_t i;
    if (!R_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ACL_RANGE_ATTR_TYPE:  attr_list[i].value.s32 = g_rng[idx].type; break;
        case SAI_ACL_RANGE_ATTR_LIMIT: attr_list[i].value.u32range = g_rng[idx].limit; break;
        default: return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- ACL table group and member ----------------------------------------- */

static sai_status_t nosaic_create_acl_table_group(sai_object_id_t *id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    acl_group_t *g;
    int idx;
    uint32_t i, j;
    (void)switch_id;

    for (idx = 0; idx < NOSAIC_ACL_MAX_GROUPS && g_grp[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_GROUPS) {
        return SAI_STATUS_TABLE_FULL;
    }
    g = &g_grp[idx];
    memset(g, 0, sizeof(*g));
    g->stage = SAI_ACL_STAGE_INGRESS;
    g->type = SAI_ACL_TABLE_GROUP_TYPE_SEQUENTIAL;
    for (i = 0; i < attr_count; i++) {
        const sai_attribute_t *a = &attr_list[i];
        switch (a->id) {
        case SAI_ACL_TABLE_GROUP_ATTR_ACL_STAGE:
            if (a->value.s32 != SAI_ACL_STAGE_INGRESS) {
                return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
            }
            break;
        case SAI_ACL_TABLE_GROUP_ATTR_ACL_BIND_POINT_TYPE_LIST:
            for (j = 0; j < a->value.s32list.count && g->n_bpt < 4; j++) {
                g->bpt[g->n_bpt++] = a->value.s32list.list[j];
            }
            break;
        case SAI_ACL_TABLE_GROUP_ATTR_TYPE:
            /* Both kinds work out the same here: every table is its own FP
             * group, and FP groups are looked up in parallel. */
            g->type = (sai_acl_table_group_type_t)a->value.s32;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    g->used = 1;
    *id = mkoid(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_table_group(sai_object_id_t id)
{
    int idx = GROUP_IDX(id), m, p;
    if (!G_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (m = 0; m < NOSAIC_ACL_MAX_MEMBERS; m++) {
        if (g_mbr[m].used && g_mbr[m].group == idx) {
            return SAI_STATUS_OBJECT_IN_USE;
        }
    }
    for (p = 0; p < NOSAIC_ACL_PORTS; p++) {
        if (g_port_acl[p] == id) g_port_acl[p] = SAI_NULL_OBJECT_ID;
    }
    for (p = 0; p < NOSAIC_MAX_LAG; p++) {
        if (g_lag_acl[p] == id) g_lag_acl[p] = SAI_NULL_OBJECT_ID;
    }
    memset(&g_grp[idx], 0, sizeof(g_grp[idx]));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_table_group_attribute(sai_object_id_t id, const sai_attribute_t *attr)
{
    (void)id; (void)attr;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t nosaic_get_acl_table_group_attribute(sai_object_id_t id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = GROUP_IDX(id), m;
    uint32_t i, j, n;
    acl_group_t *g;
    if (!G_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    g = &g_grp[idx];
    for (i = 0; i < attr_count; i++) {
        sai_attribute_t *a = &attr_list[i];
        switch (a->id) {
        case SAI_ACL_TABLE_GROUP_ATTR_ACL_STAGE:
            a->value.s32 = g->stage;
            break;
        case SAI_ACL_TABLE_GROUP_ATTR_TYPE:
            a->value.s32 = g->type;
            break;
        case SAI_ACL_TABLE_GROUP_ATTR_ACL_BIND_POINT_TYPE_LIST:
            if (a->value.s32list.count < g->n_bpt) {
                a->value.s32list.count = g->n_bpt;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (j = 0; j < g->n_bpt; j++) a->value.s32list.list[j] = g->bpt[j];
            a->value.s32list.count = g->n_bpt;
            break;
        case SAI_ACL_TABLE_GROUP_ATTR_MEMBER_LIST:
            for (n = 0, m = 0; m < NOSAIC_ACL_MAX_MEMBERS; m++) {
                if (g_mbr[m].used && g_mbr[m].group == idx) n++;
            }
            if (a->value.objlist.count < n) {
                a->value.objlist.count = n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (n = 0, m = 0; m < NOSAIC_ACL_MAX_MEMBERS; m++) {
                if (g_mbr[m].used && g_mbr[m].group == idx) {
                    a->value.objlist.list[n++] = mkoid(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, m);
                }
            }
            a->value.objlist.count = n;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_acl_table_group_member(sai_object_id_t *id,
        sai_object_id_t switch_id, uint32_t attr_count, const sai_attribute_t *attr_list)
{
    acl_member_t *mb;
    int idx, g = -1, t = -1;
    uint32_t i, prio = 0;
    (void)switch_id;

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID:
            g = GROUP_IDX(attr_list[i].value.oid);
            break;
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_ID:
            t = TABLE_IDX(attr_list[i].value.oid);
            break;
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_PRIORITY:
            prio = attr_list[i].value.u32;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    if (!G_OK(g) || !T_OK(t)) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    for (idx = 0; idx < NOSAIC_ACL_MAX_MEMBERS && g_mbr[idx].used; idx++) {}
    if (idx == NOSAIC_ACL_MAX_MEMBERS) {
        return SAI_STATUS_TABLE_FULL;
    }
    mb = &g_mbr[idx];
    mb->used = 1;
    mb->group = g;
    mb->table = t;
    mb->priority = prio;
    acl_resync(-1);
    *id = mkoid(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_acl_table_group_member(sai_object_id_t id)
{
    int idx = MEMBER_IDX(id);
    if (!M_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    memset(&g_mbr[idx], 0, sizeof(g_mbr[idx]));
    acl_resync(-1);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_acl_table_group_member_attribute(sai_object_id_t id,
        const sai_attribute_t *attr)
{
    (void)id; (void)attr;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t nosaic_get_acl_table_group_member_attribute(sai_object_id_t id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    int idx = MEMBER_IDX(id);
    uint32_t i;
    if (!M_OK(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID:
            attr_list[i].value.oid = mkoid(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, g_mbr[idx].group);
            break;
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_ID:
            attr_list[i].value.oid = mkoid(SAI_OBJECT_TYPE_ACL_TABLE, g_mbr[idx].table);
            break;
        case SAI_ACL_TABLE_GROUP_MEMBER_ATTR_PRIORITY:
            attr_list[i].value.u32 = g_mbr[idx].priority;
            break;
        default:
            return attr_err(SAI_STATUS_ATTR_NOT_SUPPORTED_0, i);
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- switch capability -------------------------------------------------- */

/* SAI_SWITCH_ATTR_ACL_STAGE_INGRESS / _EGRESS. Egress reports no actions:
 * AclOrch then refuses egress tables instead of creating ones we'd fail. */
sai_status_t nosaic_acl_stage_capability(int ingress, sai_acl_capability_t *cap)
{
    static const int32_t actions[] = {
        SAI_ACL_ACTION_TYPE_PACKET_ACTION,
        SAI_ACL_ACTION_TYPE_REDIRECT,
        SAI_ACL_ACTION_TYPE_COUNTER,
    };
    uint32_t n = ingress ? (uint32_t)(sizeof(actions) / sizeof(actions[0])) : 0, i;
    cap->is_action_list_mandatory = false;
    if (cap->action_list.count < n) {
        cap->action_list.count = n;
        return SAI_STATUS_BUFFER_OVERFLOW;
    }
    for (i = 0; i < n; i++) {
        cap->action_list.list[i] = actions[i];
    }
    cap->action_list.count = n;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_acl_not_supported(void) { return SAI_STATUS_NOT_SUPPORTED; }

sai_acl_api_t nosaic_acl_api = {
    .create_acl_table = nosaic_create_acl_table,
    .remove_acl_table = nosaic_remove_acl_table,
    .set_acl_table_attribute = nosaic_set_acl_table_attribute,
    .get_acl_table_attribute = nosaic_get_acl_table_attribute,
    .create_acl_entry = nosaic_create_acl_entry,
    .remove_acl_entry = nosaic_remove_acl_entry,
    .set_acl_entry_attribute = nosaic_set_acl_entry_attribute,
    .get_acl_entry_attribute = nosaic_get_acl_entry_attribute,
    .create_acl_counter = nosaic_create_acl_counter,
    .remove_acl_counter = nosaic_remove_acl_counter,
    .set_acl_counter_attribute = nosaic_set_acl_counter_attribute,
    .get_acl_counter_attribute = nosaic_get_acl_counter_attribute,
    .create_acl_range = nosaic_create_acl_range,
    .remove_acl_range = nosaic_remove_acl_range,
    .set_acl_range_attribute = nosaic_set_acl_range_attribute,
    .get_acl_range_attribute = nosaic_get_acl_range_attribute,
    .create_acl_table_group = nosaic_create_acl_table_group,
    .remove_acl_table_group = nosaic_remove_acl_table_group,
    .set_acl_table_group_attribute = nosaic_set_acl_table_group_attribute,
    .get_acl_table_group_attribute = nosaic_get_acl_table_group_attribute,
    .create_acl_table_group_member = nosaic_create_acl_table_group_member,
    .remove_acl_table_group_member = nosaic_remove_acl_table_group_member,
    .set_acl_table_group_member_attribute = nosaic_set_acl_table_group_member_attribute,
    .get_acl_table_group_member_attribute = nosaic_get_acl_table_group_member_attribute,
    .create_acl_table_chain_group = (sai_create_acl_table_chain_group_fn)nosaic_acl_not_supported,
    .remove_acl_table_chain_group = (sai_remove_acl_table_chain_group_fn)nosaic_acl_not_supported,
    .set_acl_table_chain_group_attribute = (sai_set_acl_table_chain_group_attribute_fn)nosaic_acl_not_supported,
    .get_acl_table_chain_group_attribute = (sai_get_acl_table_chain_group_attribute_fn)nosaic_acl_not_supported,
};
