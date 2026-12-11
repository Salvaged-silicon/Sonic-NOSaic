/* sai_hostif_api_t: hostif, hostif_table_entry, hostif_trap_group and
 * hostif_trap -- one file, same reasoning as sai_bridge.c bundling
 * bridge + bridge_port (they're all one SAI method table and nothing
 * here is big enough on its own to earn a separate translation unit).
 * send/recv/allocate/free_hostif_packet and
 * create/remove/set/get_hostif_user_defined_trap_attribute are stubbed
 * NOT_IMPLEMENTED -- see each section below for why.
 *
 * Host interfaces: with nosaic_knet.ko loaded (kernel-modules/bde/,
 * OpenBCM's bcm-knet) a PORT hostif is a real Linux netdev -- see the
 * hostif section below. Without it (or for VLAN hostifs, and for
 * create_hostif_table_entry) this is SAI-level bookkeeping only: validated
 * and round-tripped through get/set, with no packet delivery to a kernel
 * interface.
 *
 * hostif_trap_group and hostif_trap are different: a CPU-bound
 * packet's destination COS queue is real, chip-level state
 * (bcm_rx_cosq_mapping_set/get/delete), and this file wires traps to
 * it for real. What this scope does NOT cover: whether the ASIC is
 * actually tagging a given protocol's packets with the matching
 * bcm_rx_reasons_t bit in the first place (vs. just not reaching the
 * CPU at all) is a separate "enable this control-plane copy" question
 * -- the same class of thing Phase 3's L3 work hit with
 * bcmSwitchL3EgressMode (see README.md) -- that live traffic testing
 * would be needed to discover and this standalone harness can't
 * exercise (no link partner to inject real STP/ARP/DHCP frames).
 * That question is now answered per type by the chip's copy-to-CPU
 * switch controls, or by delivery paths built elsewhere (IP2ME host
 * entries, glean routes, CPU membership of routed-port VLANs) -- see the
 * table above nosaic_trap_switch_controls(). Types with neither return
 * SAI_STATUS_NOT_SUPPORTED.
 */
#include "sai_nosaic_internal.h"

#include <bcm/rx.h>
#include <bcm/switch.h>
#include <bcm/cosq.h>
#include <bcm/field.h>
#include <bcm/error.h>
#ifdef INCLUDE_KNET
#include <bcm/knet.h>
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- hostif_trap_group: bookkeeping + the real CPU queue number ---- */

#define NOSAIC_MAX_TRAP_GROUP 16

typedef struct {
    int allocated;
    bool admin_state;
    uint32_t queue;
    sai_object_id_t policer; /* accepted and stored; SAI_API_POLICER
                                 doesn't exist in this scaffold yet, so
                                 it has no hardware effect of its own --
                                 same pattern as sai_virtual_router.c's
                                 ADMIN_V4_STATE/ADMIN_V6_STATE. */
} nosaic_trap_group_state_t;

static nosaic_trap_group_state_t g_trap_group[NOSAIC_MAX_TRAP_GROUP];
static int g_trap_group_module_init_done = 0;

/* Trap group 0 is the implicit default, lazily seeded the first time
 * it's touched -- same pattern as sai_virtual_router.c's vrf 0 and
 * sai_bridge.c's default bridge. */
static void nosaic_trap_group_ensure_default(void)
{
    if (g_trap_group_module_init_done) {
        return;
    }
    g_trap_group[0].allocated = 1;
    g_trap_group[0].admin_state = true;
    g_trap_group[0].queue = 0;
    g_trap_group[0].policer = SAI_NULL_OBJECT_ID;
    g_trap_group_module_init_done = 1;
}

static int nosaic_trap_group_is_valid(int idx)
{
    nosaic_trap_group_ensure_default();
    return (idx >= 0 && idx < NOSAIC_MAX_TRAP_GROUP && g_trap_group[idx].allocated);
}

/* ---- CoPP rates: policers on trap groups -> CPU queue shapers ----
 * See sai_policer.c's header for what this does and doesn't model. */
#define NOSAIC_CPU_QUEUES 48
static unsigned char g_queue_shaped[NOSAIC_CPU_QUEUES];
static uint64_t g_queue_setting[NOSAIC_CPU_QUEUES]; /* last (max << 8 | flags) applied */

int nosaic_trap_group_uses_policer(sai_object_id_t policer)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_TRAP_GROUP; i++) {
        if (g_trap_group[i].allocated && g_trap_group[i].policer == policer) {
            return 1;
        }
    }
    return 0;
}

sai_status_t nosaic_trap_queue_rates_apply(void)
{
    uint64_t pps[NOSAIC_CPU_QUEUES], kbps[NOSAIC_CPU_QUEUES];
    int q, i, rv;
    memset(pps, 0, sizeof(pps));
    memset(kbps, 0, sizeof(kbps));
    for (i = 0; i < NOSAIC_MAX_TRAP_GROUP; i++) {
        uint64_t cir;
        int packets;
        if (!g_trap_group[i].allocated || g_trap_group[i].policer == SAI_NULL_OBJECT_ID ||
            g_trap_group[i].queue >= NOSAIC_CPU_QUEUES ||
            nosaic_policer_rate(g_trap_group[i].policer, &cir, &packets) != 0 || cir == 0) {
            continue;
        }
        q = (int)g_trap_group[i].queue;
        if (packets) {
            pps[q] += cir;
        } else {
            kbps[q] += (cir * 8 + 999) / 1000; /* bytes/s -> kbit/s */
        }
    }
    for (q = 0; q < NOSAIC_CPU_QUEUES; q++) {
        uint32 max, flags = 0;
        if (pps[q]) {
            max = (uint32)(pps[q] > 0xffffffffULL ? 0xffffffffULL : pps[q]);
            flags = BCM_COSQ_BW_PACKET_MODE;
        } else if (kbps[q]) {
            max = (uint32)(kbps[q] > 0xffffffffULL ? 0xffffffffULL : kbps[q]);
        } else if (g_queue_shaped[q]) {
            max = 0; /* no policer left on this queue: shaper off */
        } else {
            continue;
        }
        if (g_queue_shaped[q] && g_queue_setting[q] == (((uint64_t)max << 8) | flags)) {
            continue; /* unchanged */
        }
        rv = bcm_cosq_port_bandwidth_set(g_nosaic_switch.bcm_unit, 0 /* CPU */, q,
                                         0, max, flags);
        printf("NOSAIC-DIAG: CPU queue %d shaper %u %s rv=%d\n", q, max,
               flags ? "pps" : "kbps", rv);
        fflush(stdout);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
        g_queue_shaped[q] = (max != 0);
        g_queue_setting[q] = ((uint64_t)max << 8) | flags;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_hostif_trap_group(
        sai_object_id_t *hostif_trap_group_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    (void)switch_id;
    nosaic_trap_group_ensure_default();
    if (hostif_trap_group_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 1; idx < NOSAIC_MAX_TRAP_GROUP; idx++) {
        if (!g_trap_group[idx].allocated) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_TRAP_GROUP) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
    g_trap_group[idx].allocated = 1;
    g_trap_group[idx].admin_state = true;
    g_trap_group[idx].queue = 0;
    g_trap_group[idx].policer = SAI_NULL_OBJECT_ID;
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TRAP_GROUP_ATTR_ADMIN_STATE:
            g_trap_group[idx].admin_state = attr_list[i].value.booldata;
            break;
        case SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE:
            g_trap_group[idx].queue = attr_list[i].value.u32;
            break;
        case SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER:
            g_trap_group[idx].policer = attr_list[i].value.oid;
            break;
        default:
            break;
        }
    }
    if (g_trap_group[idx].policer != SAI_NULL_OBJECT_ID) {
        sai_status_t st = nosaic_trap_queue_rates_apply();
        if (st != SAI_STATUS_SUCCESS) {
            g_trap_group[idx].allocated = 0;
            return st;
        }
    }
    *hostif_trap_group_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, 0, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_hostif_trap_group(
        sai_object_id_t hostif_trap_group_id)
{
    int idx;
    if (NOSAIC_OID_TYPE(hostif_trap_group_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_group_id);
    if (idx <= 0 || !nosaic_trap_group_is_valid(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    /* Caller's responsibility to have removed every trap pointing at
     * this group first -- same contract as sai_virtual_router.c's
     * remove_virtual_router. */
    g_trap_group[idx].allocated = 0;
    return nosaic_trap_queue_rates_apply();
}

static void nosaic_trap_group_requeue(int gidx);

static sai_status_t nosaic_set_hostif_trap_group_attribute(
        sai_object_id_t hostif_trap_group_id,
        const sai_attribute_t *attr)
{
    int idx;
    if (NOSAIC_OID_TYPE(hostif_trap_group_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_group_id);
    if (!nosaic_trap_group_is_valid(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    switch (attr->id) {
    case SAI_HOSTIF_TRAP_GROUP_ATTR_ADMIN_STATE:
        g_trap_group[idx].admin_state = attr->value.booldata;
        return SAI_STATUS_SUCCESS;
    case SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE:
        g_trap_group[idx].queue = attr->value.u32;
        nosaic_trap_group_requeue(idx);
        return nosaic_trap_queue_rates_apply();
    case SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER:
        g_trap_group[idx].policer = attr->value.oid;
        return nosaic_trap_queue_rates_apply();
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_hostif_trap_group_attribute(
        sai_object_id_t hostif_trap_group_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    if (NOSAIC_OID_TYPE(hostif_trap_group_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_group_id);
    if (!nosaic_trap_group_is_valid(idx)) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TRAP_GROUP_ATTR_ADMIN_STATE:
            attr_list[i].value.booldata = g_trap_group[idx].admin_state;
            break;
        case SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE:
            attr_list[i].value.u32 = g_trap_group[idx].queue;
            break;
        case SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER:
            attr_list[i].value.oid = g_trap_group[idx].policer;
            break;
        case SAI_HOSTIF_TRAP_GROUP_ATTR_OBJECT_STAGE:
            attr_list[i].value.s32 = SAI_OBJECT_STAGE_BOTH;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- hostif_trap: the real bcm_rx_cosq_mapping_* wiring ---- */

#define NOSAIC_MAX_TRAP 32

typedef struct {
    int allocated;
    sai_hostif_trap_type_t trap_type;
    sai_packet_action_t action;
    uint32_t priority;
    sai_object_id_t trap_group; /* SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP oid */
    int has_cosq;               /* a bcm_rx_cosq_mapping at index idx */
    int n_fp;                   /* field entries steering its CPU queue */
    bcm_field_entry_t fp[2];
} nosaic_trap_state_t;

static nosaic_trap_state_t g_trap[NOSAIC_MAX_TRAP];

/* ---- CPU queue by packet fields ----
 * Some trap types have no rx reason of their own: BGP is "a packet to one
 * of my addresses" like any other IP2ME traffic, and LACP/LLDP/UDLD reach
 * the CPU through the chip's default protocol handling. Their trap
 * group's queue is applied with ingress field-processor entries whose
 * only action is bcmFieldActionCosQCpuNew: it picks the CPU queue for a
 * packet that is going to the CPU anyway and does not change forwarding.
 *
 *   BGP, BGPV6      TCP source or destination port 179 (two entries)
 *   LACP            EtherType 0x8809
 *   LLDP            EtherType 0x88cc
 *   UDLD            destination MAC 01:00:0c:cc:cc:cc
 *   IP2ME           L3 destination lookup class NOSAIC_L3_CLASS_IP2ME, which
 *                   sai_route.c puts on IP2ME host entries and TRAP/CPU
 *                   routes
 *   NEIGHBOR_MISS   lookup class NOSAIC_L3_CLASS_GLEAN (glean routes)
 *
 * The BGP entries have a higher priority than the egress entries, so a BGP
 * packet to one of the router's addresses takes the BGP queue. (Matching
 * the egress object the L3 lookup chose, bcmFieldQualifyDstL3Egress, was
 * tried: on hardware it matched neither IP2ME nor glean punts.)
 */
enum { NOSAIC_FPM_NONE, NOSAIC_FPM_TCP_PORT, NOSAIC_FPM_ETHERTYPE, NOSAIC_FPM_DSTMAC,
       NOSAIC_FPM_DSTCLASS };

static int nosaic_trap_fp_match(sai_hostif_trap_type_t type, uint32_t *val)
{
    switch (type) {
    case SAI_HOSTIF_TRAP_TYPE_BGP:
    case SAI_HOSTIF_TRAP_TYPE_BGPV6:
        *val = 179;
        return NOSAIC_FPM_TCP_PORT;
    case SAI_HOSTIF_TRAP_TYPE_LACP:
        *val = 0x8809;
        return NOSAIC_FPM_ETHERTYPE;
    case SAI_HOSTIF_TRAP_TYPE_LLDP:
        *val = 0x88cc;
        return NOSAIC_FPM_ETHERTYPE;
    case SAI_HOSTIF_TRAP_TYPE_UDLD:
        *val = 0;
        return NOSAIC_FPM_DSTMAC;
    case SAI_HOSTIF_TRAP_TYPE_IP2ME:
        *val = NOSAIC_L3_CLASS_IP2ME;
        return NOSAIC_FPM_DSTCLASS;
    case SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS:
        *val = NOSAIC_L3_CLASS_GLEAN;
        return NOSAIC_FPM_DSTCLASS;
    default:
        return NOSAIC_FPM_NONE;
    }
}

static int g_trap_fp_group_ok = 0;
static bcm_field_group_t g_trap_fp_group;

static int nosaic_trap_fp_group(void)
{
    bcm_field_qset_t qset;
    int rv;
    if (g_trap_fp_group_ok) {
        return BCM_E_NONE;
    }
    BCM_FIELD_QSET_INIT(qset);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyStageIngress);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyIpProtocol);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyL4SrcPort);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyL4DstPort);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyEtherType);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyDstMac);
    BCM_FIELD_QSET_ADD(qset, bcmFieldQualifyDstClassL3);
    rv = bcm_field_group_create(g_nosaic_switch.bcm_unit, qset,
                                BCM_FIELD_GROUP_PRIO_ANY, &g_trap_fp_group);
    printf("NOSAIC-DIAG: trap FP group %d rv=%d (%s)\n", g_trap_fp_group, rv, bcm_errmsg(rv));
    fflush(stdout);
    if (BCM_SUCCESS(rv)) {
        g_trap_fp_group_ok = 1;
    }
    return rv;
}

static void nosaic_trap_fp_remove(int idx)
{
    int i;
    for (i = 0; i < g_trap[idx].n_fp; i++) {
        (void)bcm_field_entry_remove(g_nosaic_switch.bcm_unit, g_trap[idx].fp[i]);
        (void)bcm_field_entry_destroy(g_nosaic_switch.bcm_unit, g_trap[idx].fp[i]);
    }
    g_trap[idx].n_fp = 0;
}

/* (Re)install trap idx's field entries for CPU queue q. Types without a
 * field match: nothing, BCM_E_NONE. */
static int nosaic_trap_fp_install(int idx, sai_hostif_trap_type_t type, int q)
{
    static const bcm_mac_t udld = { 0x01, 0x00, 0x0c, 0xcc, 0xcc, 0xcc };
    static const bcm_mac_t ones = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    int unit = g_nosaic_switch.bcm_unit;
    uint32_t val;
    int kind = nosaic_trap_fp_match(type, &val), n, i, rv;
    bcm_field_entry_t e;

    nosaic_trap_fp_remove(idx);
    if (kind == NOSAIC_FPM_NONE) {
        return BCM_E_NONE;
    }
    if (BCM_FAILURE(rv = nosaic_trap_fp_group())) {
        return rv;
    }
    n = kind == NOSAIC_FPM_TCP_PORT ? 2 : 1;
    for (i = 0; i < n; i++) {
        if (BCM_FAILURE(rv = bcm_field_entry_create(unit, g_trap_fp_group, &e))) {
            break;
        }
        g_trap[idx].fp[g_trap[idx].n_fp++] = e;
        switch (kind) {
        case NOSAIC_FPM_TCP_PORT:
            rv = bcm_field_qualify_IpProtocol(unit, e, 6, 0xff);
            if (BCM_SUCCESS(rv)) {
                rv = i == 0 ? bcm_field_qualify_L4DstPort(unit, e, val, 0xffff)
                            : bcm_field_qualify_L4SrcPort(unit, e, val, 0xffff);
            }
            break;
        case NOSAIC_FPM_ETHERTYPE:
            rv = bcm_field_qualify_EtherType(unit, e, (uint16)val, 0xffff);
            break;
        case NOSAIC_FPM_DSTCLASS:
            rv = bcm_field_qualify_DstClassL3(unit, e, val, 0x3f);
            break;
        default:
            rv = bcm_field_qualify_DstMac(unit, e, (uint8 *)udld, (uint8 *)ones);
            break;
        }
        if (BCM_SUCCESS(rv)) {
            rv = bcm_field_entry_prio_set(unit, e, kind == NOSAIC_FPM_TCP_PORT ? 10 : 1);
        }
        if (BCM_SUCCESS(rv)) {
            rv = bcm_field_action_add(unit, e, bcmFieldActionCosQCpuNew, q, 0);
        }
        if (BCM_SUCCESS(rv)) {
            rv = bcm_field_entry_install(unit, e);
        }
        if (BCM_FAILURE(rv)) {
            break;
        }
    }
    printf("NOSAIC-DIAG: trap type %d FP match %d/0x%x -> CPU queue %d: %d entries rv=%d (%s)\n",
           type, kind, val, q, g_trap[idx].n_fp, rv, bcm_errmsg(rv));
    fflush(stdout);
    if (BCM_FAILURE(rv)) {
        fflush(stdout);
        nosaic_trap_fp_remove(idx);
    }
    return rv;
}

/* The only trap types with an unambiguous 1:1 bcm_rx_reasons_t match
 * in this SDK -- see file header for why everything else isn't here. */
static int nosaic_trap_type_to_rx_reason(sai_hostif_trap_type_t type, bcm_rx_reasons_t *reasons_out)
{
    BCM_RX_REASON_CLEAR_ALL(*reasons_out);
    switch (type) {
    case SAI_HOSTIF_TRAP_TYPE_STP:
        /* bcmRxReasonStp is a real enum value but isn't in this chip's
         * own CPU_COS_MAPm key table (_bcm_trident2_cpu_cos_map_key in
         * src/bcm/esw/rx.c) -- bcm_rx_cosq_mapping_set() hard-rejects
         * any reason bit it can't find there with BCM_E_PARAM, found
         * the hard way on real hardware. bcmRxReasonBpdu
         * ("PROTOCOL_BPDU") is the one that table actually has, and is
         * what real STP BPDU frames are tagged with on this silicon. */
        BCM_RX_REASON_SET(*reasons_out, bcmRxReasonBpdu);
        return 1;
    case SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST:
    case SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE:
        /* This SDK's ARP reason doesn't distinguish request vs. reply
         * -- both SAI trap types key the same underlying bcm_rx_reasons_t
         * bit, each getting its own bcm_rx_cosq_mapping_set index. */
        BCM_RX_REASON_SET(*reasons_out, bcmRxReasonArp);
        return 1;
    case SAI_HOSTIF_TRAP_TYPE_DHCP:
        BCM_RX_REASON_SET(*reasons_out, bcmRxReasonDhcp);
        return 1;
    case SAI_HOSTIF_TRAP_TYPE_TTL_ERROR:
        /* "TTL_1" in TD2's CPU_COS_MAPm key table -- routed packets
         * arriving with TTL 1, which the CPU answers with ICMP time
         * exceeded. */
        BCM_RX_REASON_SET(*reasons_out, bcmRxReasonTtl1);
        return 1;
    default:
        return 0;
    }
}

/* Getting a protocol to the CPU at all. On TD2 most control protocols
 * are a per-chip "copy to CPU" switch control, not a per-trap rule:
 *
 *   TTL_ERROR                 bcmSwitchL3UcTtlErrToCpu (+ Ttl1ToCpu where
 *                             the chip has it) -- without this a routed
 *                             TTL-1 packet is dropped and traceroute's hop
 *                             through this switch is silent.
 *   ARP_REQUEST/ARP_RESPONSE  bcmSwitchArpRequestToCpu / ArpReplyToCpu
 *   IPV6_NEIGHBOR_DISCOVERY   bcmSwitchNdPktToCpu
 *   DHCP                      bcmSwitchDhcpPktToCpu
 *
 * A second set already reaches the CPU by construction elsewhere in this
 * library, so creating the trap is accepted with nothing further to
 * program:
 *
 *   IP2ME, BGP, BGPV6         IP2ME host entries (sai_route.c) punt
 *                             everything addressed to the router itself.
 *                             (IPv6 IP2ME is still software-only, so BGPV6
 *                             relies on the CPU being in the port's VLAN.)
 *   NEIGHBOR_MISS             IPv4 glean routes (sai_route.c).
 *   LLDP, LACP, STP           IEEE reserved multicast, copied to the CPU
 *                             by the chip's default protocol handling
 *                             (LLDP seen arriving on every linked port).
 *   UDLD                      floods within the port's VLAN, which has the
 *                             CPU as a member (sai_router_interface.c).
 *
 * Anything else is NOT_SUPPORTED. The CPU queue (trap group) is applied
 * through bcm_rx_cosq_mapping_set only where the type has an rx reason
 * (nosaic_trap_type_to_rx_reason). */
static int nosaic_trap_switch_controls(sai_hostif_trap_type_t type,
                                       bcm_switch_control_t *ctl, int max)
{
    int n = 0;
    switch (type) {
    case SAI_HOSTIF_TRAP_TYPE_TTL_ERROR:
        ctl[n++] = bcmSwitchL3UcTtlErrToCpu;
        if (n < max) ctl[n++] = bcmSwitchL3UcastTtl1ToCpu;
        break;
    case SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST:
        ctl[n++] = bcmSwitchArpRequestToCpu;
        break;
    case SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE:
        ctl[n++] = bcmSwitchArpReplyToCpu;
        break;
    case SAI_HOSTIF_TRAP_TYPE_IPV6_NEIGHBOR_DISCOVERY:
        ctl[n++] = bcmSwitchNdPktToCpu;
        break;
    case SAI_HOSTIF_TRAP_TYPE_DHCP:
        ctl[n++] = bcmSwitchDhcpPktToCpu;
        break;
    default:
        break;
    }
    return n;
}

static int nosaic_trap_delivered_elsewhere(sai_hostif_trap_type_t type)
{
    switch (type) {
    case SAI_HOSTIF_TRAP_TYPE_IP2ME:
    case SAI_HOSTIF_TRAP_TYPE_BGP:
    case SAI_HOSTIF_TRAP_TYPE_BGPV6:
    case SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS:
    case SAI_HOSTIF_TRAP_TYPE_LLDP:
    case SAI_HOSTIF_TRAP_TYPE_LACP:
    case SAI_HOSTIF_TRAP_TYPE_STP:
    case SAI_HOSTIF_TRAP_TYPE_UDLD:
        return 1;
    default:
        return 0;
    }
}

/* Turn a type's controls on, or off when no other trap of the type
 * remains. BCM_E_UNAVAIL (control not on this chip) is not an error. */
static int nosaic_trap_controls_apply(int skip_idx, sai_hostif_trap_type_t type, int enable);

static sai_status_t nosaic_create_hostif_trap(
        sai_object_id_t *hostif_trap_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    int have_type = 0, have_action = 0;
    sai_hostif_trap_type_t trap_type = SAI_HOSTIF_TRAP_TYPE_STP;
    sai_packet_action_t action = SAI_PACKET_ACTION_TRAP;
    uint32_t priority = 0;
    sai_object_id_t trap_group = SAI_NULL_OBJECT_ID;
    bcm_rx_reasons_t reasons, reasons_mask;
    bcm_cos_queue_t cosq;
    int group_idx;
    int rv;

    (void)switch_id;
    if (hostif_trap_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 0; idx < NOSAIC_MAX_TRAP; idx++) {
        if (!g_trap[idx].allocated) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_TRAP) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE:
            trap_type = (sai_hostif_trap_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION:
            action = (sai_packet_action_t)attr_list[i].value.s32;
            have_action = 1;
            break;
        case SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY:
            priority = attr_list[i].value.u32;
            break;
        case SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            trap_group = attr_list[i].value.oid;
            break;
        default:
            break;
        }
    }
    if (!have_type || !have_action) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    /* Only TRAP/COPY are wired to real hardware here -- see file
     * header: DROP/FORWARD/LOG would need ingress suppression or FP
     * rules this scaffold doesn't build, so they're declined rather
     * than silently doing nothing. */
    if (action != SAI_PACKET_ACTION_TRAP && action != SAI_PACKET_ACTION_COPY) {
        return SAI_STATUS_NOT_SUPPORTED;
    }
    {
        bcm_switch_control_t ctl[2];
        int has_reason = nosaic_trap_type_to_rx_reason(trap_type, &reasons);
        int nctl = nosaic_trap_switch_controls(trap_type, ctl, 2);
        if (!has_reason && nctl == 0 && !nosaic_trap_delivered_elsewhere(trap_type)) {
            return SAI_STATUS_NOT_SUPPORTED;
        }
        if (nctl > 0) {
            rv = nosaic_trap_controls_apply(-1, trap_type, 1);
            if (BCM_FAILURE(rv)) {
                printf("NOSAIC-DIAG: trap type %d switch control rv=%d (%s)\n",
                       trap_type, rv, bcm_errmsg(rv));
                fflush(stdout);
                return nosaic_bcm_rv_to_sai(rv);
            }
        }
        if (!has_reason) {
            /* No rx reason to map a CPU queue onto: a field match where
             * the type has one, otherwise just record it. */
            if (trap_group == SAI_NULL_OBJECT_ID) {
                trap_group = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, 0, 0);
            }
            group_idx = (int)NOSAIC_OID_HANDLE(trap_group);
            if (!nosaic_trap_group_is_valid(group_idx)) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0;
            }
            g_trap[idx].n_fp = 0;
            rv = nosaic_trap_fp_install(idx, trap_type, (int)g_trap_group[group_idx].queue);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            g_trap[idx].allocated = 1;
            g_trap[idx].trap_type = trap_type;
            g_trap[idx].action = action;
            g_trap[idx].priority = priority;
            g_trap[idx].trap_group = trap_group;
            g_trap[idx].has_cosq = 0;
            *hostif_trap_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP, 0, idx);
            return SAI_STATUS_SUCCESS;
        }
    }
    if (trap_group == SAI_NULL_OBJECT_ID) {
        trap_group = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, 0, 0);
    }
    group_idx = (int)NOSAIC_OID_HANDLE(trap_group);
    if (!nosaic_trap_group_is_valid(group_idx)) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    cosq = (bcm_cos_queue_t)g_trap_group[group_idx].queue;

    BCM_RX_REASON_CLEAR_ALL(reasons_mask);
    reasons_mask = reasons; /* match exactly these reason bits, nothing else */

    rv = bcm_rx_cosq_mapping_set(g_nosaic_switch.bcm_unit, idx,
                                  reasons, reasons_mask,
                                  0, 0, 0, 0, cosq);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_rx_cosq_mapping_set(index=%d, cosq=%d) failed rv=%d (%s)\n",
               idx, cosq, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    g_trap[idx].allocated = 1;
    g_trap[idx].trap_type = trap_type;
    g_trap[idx].action = action;
    g_trap[idx].priority = priority;
    g_trap[idx].trap_group = trap_group;
    g_trap[idx].has_cosq = 1;
    g_trap[idx].n_fp = 0;

    *hostif_trap_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TRAP, 0, idx);
    return SAI_STATUS_SUCCESS;
}

/* A trap group's queue changed: move its traps' CPU_COS_MAP entries and
 * field entries to the new queue. */
static void nosaic_trap_group_requeue(int gidx)
{
    bcm_rx_reasons_t reasons;
    int i, q = (int)g_trap_group[gidx].queue;
    for (i = 0; i < NOSAIC_MAX_TRAP; i++) {
        if (!g_trap[i].allocated ||
            (int)NOSAIC_OID_HANDLE(g_trap[i].trap_group) != gidx) {
            continue;
        }
        if (g_trap[i].has_cosq &&
            nosaic_trap_type_to_rx_reason(g_trap[i].trap_type, &reasons)) {
            (void)bcm_rx_cosq_mapping_set(g_nosaic_switch.bcm_unit, i, reasons, reasons,
                                          0, 0, 0, 0, q);
        }
        if (g_trap[i].n_fp) {
            (void)nosaic_trap_fp_install(i, g_trap[i].trap_type, q);
        }
    }
}

static sai_status_t nosaic_remove_hostif_trap(
        sai_object_id_t hostif_trap_id)
{
    int idx;
    int rv;
    if (NOSAIC_OID_TYPE(hostif_trap_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_id);
    if (idx < 0 || idx >= NOSAIC_MAX_TRAP || !g_trap[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (g_trap[idx].has_cosq) {
        rv = bcm_rx_cosq_mapping_delete(g_nosaic_switch.bcm_unit, idx);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
    }
    nosaic_trap_fp_remove(idx);
    (void)nosaic_trap_controls_apply(idx, g_trap[idx].trap_type, 0);
    g_trap[idx].allocated = 0;
    return SAI_STATUS_SUCCESS;
}

static int nosaic_trap_controls_apply(int skip_idx, sai_hostif_trap_type_t type, int enable)
{
    bcm_switch_control_t ctl[2];
    int n = nosaic_trap_switch_controls(type, ctl, 2), i, rv;

    if (!enable) {
        for (i = 0; i < NOSAIC_MAX_TRAP; i++) {
            if (i != skip_idx && g_trap[i].allocated && g_trap[i].trap_type == type) {
                return BCM_E_NONE; /* still wanted by another trap */
            }
        }
    }
    for (i = 0; i < n; i++) {
        rv = bcm_switch_control_set(g_nosaic_switch.bcm_unit, ctl[i], enable ? 1 : 0);
        if (BCM_FAILURE(rv) && rv != BCM_E_UNAVAIL) {
            return rv;
        }
    }
    return BCM_E_NONE;
}

static sai_status_t nosaic_set_hostif_trap_attribute(
        sai_object_id_t hostif_trap_id,
        const sai_attribute_t *attr)
{
    int idx;
    bcm_rx_reasons_t reasons, reasons_mask;
    bcm_cos_queue_t cosq;
    int group_idx;
    int rv;

    if (NOSAIC_OID_TYPE(hostif_trap_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_id);
    if (idx < 0 || idx >= NOSAIC_MAX_TRAP || !g_trap[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }

    switch (attr->id) {
    case SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY:
        g_trap[idx].priority = attr->value.u32;
        return SAI_STATUS_SUCCESS;
    case SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP:
        if (NOSAIC_OID_TYPE(attr->value.oid) != SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        group_idx = (int)NOSAIC_OID_HANDLE(attr->value.oid);
        if (!nosaic_trap_group_is_valid(group_idx)) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        if (!nosaic_trap_type_to_rx_reason(g_trap[idx].trap_type, &reasons)) {
            rv = nosaic_trap_fp_install(idx, g_trap[idx].trap_type,
                                        (int)g_trap_group[group_idx].queue);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            g_trap[idx].trap_group = attr->value.oid;
            return SAI_STATUS_SUCCESS;
        }
        reasons_mask = reasons;
        cosq = (bcm_cos_queue_t)g_trap_group[group_idx].queue;
        rv = bcm_rx_cosq_mapping_set(g_nosaic_switch.bcm_unit, idx,
                                      reasons, reasons_mask,
                                      0, 0, 0, 0, cosq);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
        g_trap[idx].trap_group = attr->value.oid;
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_hostif_trap_attribute(
        sai_object_id_t hostif_trap_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    if (NOSAIC_OID_TYPE(hostif_trap_id) != SAI_OBJECT_TYPE_HOSTIF_TRAP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_trap_id);
    if (idx < 0 || idx >= NOSAIC_MAX_TRAP || !g_trap[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE:
            attr_list[i].value.s32 = g_trap[idx].trap_type;
            break;
        case SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION:
            attr_list[i].value.s32 = g_trap[idx].action;
            break;
        case SAI_HOSTIF_TRAP_ATTR_TRAP_PRIORITY:
            attr_list[i].value.u32 = g_trap[idx].priority;
            break;
        case SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP:
            attr_list[i].value.oid = g_trap[idx].trap_group;
            break;
        case SAI_HOSTIF_TRAP_ATTR_EXCLUDE_PORT_LIST:
        case SAI_HOSTIF_TRAP_ATTR_MIRROR_SESSION:
            attr_list[i].value.objlist.count = 0;
            break;
        case SAI_HOSTIF_TRAP_ATTR_COUNTER_ID:
            attr_list[i].value.oid = SAI_NULL_OBJECT_ID;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- hostif ----
 * PORT hostifs are real Linux netdevs when the unit is in KNET mode
 * (nosaic_knet.ko loaded, see sai_switch.c): a TX_LOCAL_PORT netif, so
 * what Linux sends goes straight out that port, plus an RX filter sending
 * everything the chip punts from that ingress port to it. TRACKED makes
 * the kernel follow the port's link state (bcm_knet_init()'s linkscan
 * callback). Without KNET mode, and for VLAN hostifs, it stays SAI-level
 * bookkeeping as before -- see file header. */

#define NOSAIC_MAX_HOSTIF 64

typedef struct {
    int allocated;
    sai_hostif_type_t type;
    sai_object_id_t obj_id;
    char name[SAI_HOSTIF_NAME_SIZE];
    bool oper_status;
    uint32_t queue;
    int knet_netif_id;   /* -1: no KNET netif behind this hostif */
    int knet_filter_id;  /* -1: no KNET filter */
    int vlan_tag;        /* sai_hostif_vlan_tag_t; STRIP unless set */
} nosaic_hostif_state_t;

#ifdef INCLUDE_KNET
/* The RX filter steering everything punted from `port` to this hostif's
 * netdev. The chip's CPU packets always carry an 802.1Q tag. STRIP (the
 * SAI default) removes it; KEEP, which orchagent sets when the port joins
 * a VLAN, leaves it on so the kernel Bridge sees the VLAN of a tagged
 * member's frames. Untagged members work either way (the bridge applies
 * the PVID). */
static int nosaic_hostif_knet_filter_add(nosaic_hostif_state_t *h, bcm_port_t port)
{
    bcm_knet_filter_t filter;
    int rv;

    bcm_knet_filter_t_init(&filter);
    filter.type = BCM_KNET_FILTER_T_RX_PKT;
    filter.flags = (h->vlan_tag == SAI_HOSTIF_VLAN_TAG_KEEP)
                       ? 0 : BCM_KNET_FILTER_F_STRIP_TAG;
    filter.priority = 64; /* ahead of bcm_knet_init()'s 255 catch-all */
    filter.dest_type = BCM_KNET_DEST_T_NETIF;
    filter.dest_id = h->knet_netif_id;
    filter.match_flags = BCM_KNET_FILTER_M_INGPORT;
    filter.m_ingport = port;
    snprintf(filter.desc, sizeof(filter.desc), "%s", h->name);
    rv = bcm_knet_filter_create(g_nosaic_switch.bcm_unit, &filter);
    if (BCM_SUCCESS(rv)) {
        h->knet_filter_id = filter.id;
    }
    return rv;
}
#endif

static void nosaic_hostif_knet_destroy(nosaic_hostif_state_t *h)
{
#ifdef INCLUDE_KNET
    int unit = g_nosaic_switch.bcm_unit;
    if (h->knet_filter_id >= 0) {
        (void)bcm_knet_filter_destroy(unit, h->knet_filter_id);
    }
    if (h->knet_netif_id >= 0) {
        (void)bcm_knet_netif_destroy(unit, h->knet_netif_id);
    }
#endif
    h->knet_filter_id = -1;
    h->knet_netif_id = -1;
}

/* Returns SAI_STATUS_SUCCESS with ids left at -1 when KNET isn't active. */
static sai_status_t nosaic_hostif_knet_create(nosaic_hostif_state_t *h)
{
    h->knet_netif_id = -1;
    h->knet_filter_id = -1;
#ifdef INCLUDE_KNET
    {
        int unit = g_nosaic_switch.bcm_unit;
        bcm_knet_netif_t netif;
        bcm_port_t port;
        int rv;

        /* Not SOC_KNET_MODE(): that reads soc_control_t, whose layout this
         * library can't trust (see sai_port.c's SOC_INFO note). */
        if (!g_nosaic_switch.knet_enabled ||
            NOSAIC_OID_TYPE(h->obj_id) != SAI_OBJECT_TYPE_PORT) {
            return SAI_STATUS_SUCCESS;
        }
        port = (bcm_port_t)NOSAIC_OID_HANDLE(h->obj_id);

        bcm_knet_netif_t_init(&netif);
        netif.type = BCM_KNET_NETIF_T_TX_LOCAL_PORT;
        netif.flags = BCM_KNET_NETIF_F_TRACKED;
        netif.port = port;
        memcpy(netif.mac_addr, g_nosaic_switch.src_mac, sizeof(netif.mac_addr));
        strncpy(netif.name, h->name, sizeof(netif.name) - 1);
        rv = bcm_knet_netif_create(unit, &netif);
        if (BCM_FAILURE(rv)) {
            /* Logged, not returned: a failed hostif create aborts
             * orchagent, and the port is still usable without a netdev. */
            printf("NOSAIC-DIAG: knet netif %s (port %d) failed rv=%d (%s); "
                   "hostif is bookkeeping only\n",
                   h->name, port, rv, bcm_errmsg(rv));
            return SAI_STATUS_SUCCESS;
        }
        h->knet_netif_id = netif.id;

        rv = nosaic_hostif_knet_filter_add(h, port);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: knet filter %s (port %d) failed rv=%d (%s); "
                   "netdev will not receive\n",
                   h->name, port, rv, bcm_errmsg(rv));
            return SAI_STATUS_SUCCESS;
        }
    }
#endif
    return SAI_STATUS_SUCCESS;
}

static nosaic_hostif_state_t g_hostif[NOSAIC_MAX_HOSTIF];

static sai_status_t nosaic_create_hostif(
        sai_object_id_t *hostif_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    int have_type = 0, have_obj_id = 0, have_name = 0;
    sai_hostif_type_t type = SAI_HOSTIF_TYPE_NETDEV;
    sai_object_id_t obj_id = SAI_NULL_OBJECT_ID;
    char name[SAI_HOSTIF_NAME_SIZE];

    (void)switch_id;
    memset(name, 0, sizeof(name));
    if (hostif_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 0; idx < NOSAIC_MAX_HOSTIF; idx++) {
        if (!g_hostif[idx].allocated) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_HOSTIF) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_ATTR_TYPE:
            type = (sai_hostif_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_HOSTIF_ATTR_OBJ_ID:
            {
                sai_object_type_t ot = NOSAIC_OID_TYPE(attr_list[i].value.oid);
                if (ot != SAI_OBJECT_TYPE_PORT && ot != SAI_OBJECT_TYPE_VLAN) {
                    /* LAG/SYSTEM_PORT are real SAI options but neither
                     * category exists in this scaffold yet. */
                    return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
                }
                obj_id = attr_list[i].value.oid;
                have_obj_id = 1;
            }
            break;
        case SAI_HOSTIF_ATTR_NAME:
            strncpy(name, attr_list[i].value.chardata, SAI_HOSTIF_NAME_SIZE - 1);
            have_name = 1;
            break;
        default:
            break;
        }
    }
    if (!have_type || type != SAI_HOSTIF_TYPE_NETDEV) {
        /* FD/GENETLINK need a real kernel-side channel this scaffold
         * doesn't have -- see file header. */
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (!have_obj_id || !have_name) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    g_hostif[idx].allocated = 1;
    g_hostif[idx].type = type;
    g_hostif[idx].obj_id = obj_id;
    memcpy(g_hostif[idx].name, name, sizeof(name));
    g_hostif[idx].oper_status = false;
    g_hostif[idx].queue = 0;
    g_hostif[idx].vlan_tag = SAI_HOSTIF_VLAN_TAG_STRIP; /* slots are reused */
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_HOSTIF_ATTR_VLAN_TAG &&
            attr_list[i].value.s32 == SAI_HOSTIF_VLAN_TAG_KEEP) {
            g_hostif[idx].vlan_tag = SAI_HOSTIF_VLAN_TAG_KEEP;
        }
    }
    {
        sai_status_t ks = nosaic_hostif_knet_create(&g_hostif[idx]);
        if (ks != SAI_STATUS_SUCCESS) {
            g_hostif[idx].allocated = 0;
            return ks;
        }
    }

    *hostif_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF, 0, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_hostif(
        sai_object_id_t hostif_id)
{
    int idx;
    if (NOSAIC_OID_TYPE(hostif_id) != SAI_OBJECT_TYPE_HOSTIF) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_id);
    if (idx < 0 || idx >= NOSAIC_MAX_HOSTIF || !g_hostif[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    nosaic_hostif_knet_destroy(&g_hostif[idx]);
    g_hostif[idx].allocated = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_hostif_attribute(
        sai_object_id_t hostif_id,
        const sai_attribute_t *attr)
{
    int idx;
    if (NOSAIC_OID_TYPE(hostif_id) != SAI_OBJECT_TYPE_HOSTIF) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_id);
    if (idx < 0 || idx >= NOSAIC_MAX_HOSTIF || !g_hostif[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    switch (attr->id) {
    case SAI_HOSTIF_ATTR_OPER_STATUS:
        g_hostif[idx].oper_status = attr->value.booldata;
        return SAI_STATUS_SUCCESS;
    case SAI_HOSTIF_ATTR_QUEUE:
        g_hostif[idx].queue = attr->value.u32;
        return SAI_STATUS_SUCCESS;
    case SAI_HOSTIF_ATTR_VLAN_TAG: {
        nosaic_hostif_state_t *h = &g_hostif[idx];
        if (attr->value.s32 != SAI_HOSTIF_VLAN_TAG_STRIP &&
            attr->value.s32 != SAI_HOSTIF_VLAN_TAG_KEEP) {
            return SAI_STATUS_NOT_SUPPORTED; /* ORIGINAL needs per-packet state */
        }
        if (h->vlan_tag == attr->value.s32) {
            return SAI_STATUS_SUCCESS;
        }
        h->vlan_tag = attr->value.s32;
#ifdef INCLUDE_KNET
        /* Swap the filter: destroy, recreate with the new strip flag. */
        if (h->knet_netif_id >= 0 && h->knet_filter_id >= 0) {
            bcm_port_t port = (bcm_port_t)NOSAIC_OID_HANDLE(h->obj_id);
            int rv;
            (void)bcm_knet_filter_destroy(g_nosaic_switch.bcm_unit, h->knet_filter_id);
            h->knet_filter_id = -1;
            rv = nosaic_hostif_knet_filter_add(h, port);
            if (BCM_FAILURE(rv)) {
                printf("NOSAIC-DIAG: knet filter %s re-create (vlan_tag %d) "
                       "failed rv=%d (%s)\n", h->name, h->vlan_tag, rv,
                       bcm_errmsg(rv));
                return nosaic_bcm_rv_to_sai(rv);
            }
        }
#endif
        return SAI_STATUS_SUCCESS;
    }
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_hostif_attribute(
        sai_object_id_t hostif_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    if (NOSAIC_OID_TYPE(hostif_id) != SAI_OBJECT_TYPE_HOSTIF) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_id);
    if (idx < 0 || idx >= NOSAIC_MAX_HOSTIF || !g_hostif[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_ATTR_TYPE:
            attr_list[i].value.s32 = g_hostif[idx].type;
            break;
        case SAI_HOSTIF_ATTR_OBJ_ID:
            attr_list[i].value.oid = g_hostif[idx].obj_id;
            break;
        case SAI_HOSTIF_ATTR_NAME:
            memcpy(attr_list[i].value.chardata, g_hostif[idx].name, SAI_HOSTIF_NAME_SIZE);
            break;
        case SAI_HOSTIF_ATTR_OPER_STATUS:
            attr_list[i].value.booldata = g_hostif[idx].oper_status;
            break;
        case SAI_HOSTIF_ATTR_QUEUE:
            attr_list[i].value.u32 = g_hostif[idx].queue;
            break;
        case SAI_HOSTIF_ATTR_VLAN_TAG:
            attr_list[i].value.s32 = g_hostif[idx].vlan_tag;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- hostif_table_entry: TRAP_ID type, CB channel only -- see header ---- */

#define NOSAIC_MAX_TABLE_ENTRY 32

typedef struct {
    int allocated;
    sai_object_id_t trap_id;
    sai_hostif_table_entry_type_t type;
    sai_hostif_table_entry_channel_type_t channel;
} nosaic_table_entry_state_t;

static nosaic_table_entry_state_t g_table_entry[NOSAIC_MAX_TABLE_ENTRY];

static sai_status_t nosaic_create_hostif_table_entry(
        sai_object_id_t *hostif_table_entry_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    int have_type = 0, have_channel = 0, have_trap = 0;
    sai_hostif_table_entry_type_t type = SAI_HOSTIF_TABLE_ENTRY_TYPE_TRAP_ID;
    sai_hostif_table_entry_channel_type_t channel = SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_CB;
    sai_object_id_t trap_id = SAI_NULL_OBJECT_ID;

    (void)switch_id;
    if (hostif_table_entry_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 0; idx < NOSAIC_MAX_TABLE_ENTRY; idx++) {
        if (!g_table_entry[idx].allocated) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_TABLE_ENTRY) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE:
            type = (sai_hostif_table_entry_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE:
            channel = (sai_hostif_table_entry_channel_type_t)attr_list[i].value.s32;
            have_channel = 1;
            break;
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_TRAP_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_HOSTIF_TRAP) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            trap_id = attr_list[i].value.oid;
            have_trap = 1;
            break;
        default:
            break;
        }
    }
    if (have_type && type == SAI_HOSTIF_TABLE_ENTRY_TYPE_WILDCARD &&
        have_channel && channel == SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_NETDEV_PHYSICAL_PORT) {
        /* orchagent's catch-all "deliver to the ingress port's own
         * netdev" rule. That is the default behaviour of any netdev
         * delivery path, so there's nothing per-entry to build; kept as
         * bookkeeping until a real KNET/netdev path exists. */
        g_table_entry[idx].allocated = 1;
        g_table_entry[idx].trap_id = SAI_NULL_OBJECT_ID;
        g_table_entry[idx].type = type;
        g_table_entry[idx].channel = channel;
        *hostif_table_entry_id =
            NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TABLE_ENTRY, 0, idx);
        return SAI_STATUS_SUCCESS;
    }
    if (!have_type || type != SAI_HOSTIF_TABLE_ENTRY_TYPE_TRAP_ID) {
        /* PORT/VLAN/LAG need per-port netdev filtering this scaffold
         * doesn't build -- see file header. */
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (!have_channel || channel != SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_CB) {
        /* FD/GENETLINK/NETDEV_* channels all need a real kernel-side
         * destination this scaffold doesn't have. */
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (!have_trap) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    g_table_entry[idx].allocated = 1;
    g_table_entry[idx].trap_id = trap_id;
    g_table_entry[idx].type = type;
    g_table_entry[idx].channel = channel;

    *hostif_table_entry_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_HOSTIF_TABLE_ENTRY, 0, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_hostif_table_entry(
        sai_object_id_t hostif_table_entry_id)
{
    int idx;
    if (NOSAIC_OID_TYPE(hostif_table_entry_id) != SAI_OBJECT_TYPE_HOSTIF_TABLE_ENTRY) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_table_entry_id);
    if (idx < 0 || idx >= NOSAIC_MAX_TABLE_ENTRY || !g_table_entry[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    g_table_entry[idx].allocated = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_hostif_table_entry_attribute(
        sai_object_id_t hostif_table_entry_id,
        const sai_attribute_t *attr)
{
    (void)hostif_table_entry_id;
    (void)attr;
    /* Every HOSTIF_TABLE_ENTRY attribute this library accepts is
     * CREATE_ONLY -- nothing to set after creation. */
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_hostif_table_entry_attribute(
        sai_object_id_t hostif_table_entry_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    if (NOSAIC_OID_TYPE(hostif_table_entry_id) != SAI_OBJECT_TYPE_HOSTIF_TABLE_ENTRY) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(hostif_table_entry_id);
    if (idx < 0 || idx >= NOSAIC_MAX_TABLE_ENTRY || !g_table_entry[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE:
            attr_list[i].value.s32 = g_table_entry[idx].type;
            break;
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE:
            attr_list[i].value.s32 = g_table_entry[idx].channel;
            break;
        case SAI_HOSTIF_TABLE_ENTRY_ATTR_TRAP_ID:
            attr_list[i].value.oid = g_table_entry[idx].trap_id;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- everything else: no real backing yet, declined rather than guessed ---- */

static sai_status_t nosaic_not_implemented_hostif(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_hostif_api_t nosaic_hostif_api = {
    .create_hostif                          = nosaic_create_hostif,
    .remove_hostif                          = nosaic_remove_hostif,
    .set_hostif_attribute                   = nosaic_set_hostif_attribute,
    .get_hostif_attribute                   = nosaic_get_hostif_attribute,
    .create_hostif_table_entry              = nosaic_create_hostif_table_entry,
    .remove_hostif_table_entry              = nosaic_remove_hostif_table_entry,
    .set_hostif_table_entry_attribute       = nosaic_set_hostif_table_entry_attribute,
    .get_hostif_table_entry_attribute       = nosaic_get_hostif_table_entry_attribute,
    .create_hostif_trap_group               = nosaic_create_hostif_trap_group,
    .remove_hostif_trap_group               = nosaic_remove_hostif_trap_group,
    .set_hostif_trap_group_attribute        = nosaic_set_hostif_trap_group_attribute,
    .get_hostif_trap_group_attribute        = nosaic_get_hostif_trap_group_attribute,
    .create_hostif_trap                     = nosaic_create_hostif_trap,
    .remove_hostif_trap                     = nosaic_remove_hostif_trap,
    .set_hostif_trap_attribute               = nosaic_set_hostif_trap_attribute,
    .get_hostif_trap_attribute               = nosaic_get_hostif_trap_attribute,
    .create_hostif_user_defined_trap        = (sai_create_hostif_user_defined_trap_fn)nosaic_not_implemented_hostif,
    .remove_hostif_user_defined_trap        = (sai_remove_hostif_user_defined_trap_fn)nosaic_not_implemented_hostif,
    .set_hostif_user_defined_trap_attribute = (sai_set_hostif_user_defined_trap_attribute_fn)nosaic_not_implemented_hostif,
    .get_hostif_user_defined_trap_attribute = (sai_get_hostif_user_defined_trap_attribute_fn)nosaic_not_implemented_hostif,
    .recv_hostif_packet                     = (sai_recv_hostif_packet_fn)nosaic_not_implemented_hostif,
    .send_hostif_packet                     = (sai_send_hostif_packet_fn)nosaic_not_implemented_hostif,
    .allocate_hostif_packet                 = (sai_allocate_hostif_packet_fn)nosaic_not_implemented_hostif,
    .free_hostif_packet                     = (sai_free_hostif_packet_fn)nosaic_not_implemented_hostif,
};

/* ---- debug aids, off unless asked for by environment ----
 * NOSAIC_CPUQ_STATS=1: a thread writes CPU queues 0-15's out/drop packet
 * counts to /tmp/nosaic_cpuq every 5 s.
 * (A probe mapping the likely rx reasons -- NHOP, L2CPU, L3DST_MISS,
 * MY_STATION, IP_OPTIONS, DLF, FFP -- to spare queues showed IP2ME punts
 * carry none of them; hence the lookup-class match below.) */
#include <pthread.h>
#include <unistd.h>

static void *nosaic_cpuq_stats_thread(void *arg)
{
    (void)arg;
    for (;;) {
        FILE *f = fopen("/tmp/nosaic_cpuq.tmp", "w");
        int q;
        if (f != NULL) {
            for (q = 0; q < 16; q++) {
                uint64 out = 0, drop = 0;
                (void)bcm_cosq_stat_get(g_nosaic_switch.bcm_unit, 0, q,
                                        bcmCosqStatOutPackets, &out);
                (void)bcm_cosq_stat_get(g_nosaic_switch.bcm_unit, 0, q,
                                        bcmCosqStatDroppedPackets, &drop);
                fprintf(f, "q%d out %llu drop %llu\n", q,
                        (unsigned long long)out, (unsigned long long)drop);
            }
            fclose(f);
            rename("/tmp/nosaic_cpuq.tmp", "/tmp/nosaic_cpuq");
        }
        sleep(5);
    }
    return NULL;
}

void nosaic_cpu_debug_start(void)
{
    if (getenv("NOSAIC_CPUQ_STATS")) {
        pthread_t t;
        pthread_create(&t, NULL, nosaic_cpuq_stats_thread, NULL);
        pthread_detach(t);
    }
}
