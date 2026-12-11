/* sai_route_api_t: routes, translated into bcm_l3_route_* (DEFIP) and,
 * for IP2ME, bcm_l3_host_*.
 *
 * Every route is kept in g_route[] with the two attributes that decide
 * what it does -- PACKET_ACTION and NEXT_HOP_ID -- plus what currently sits
 * in hardware for it. Create and each set update the record and then call
 * nosaic_route_apply(), which works out what the hardware should hold
 * and moves it there. orchagent relies on routes changing kind in place:
 * the default route is created DROP, set to a next hop and FORWARD when a
 * real default arrives (one bulk set, two attributes, either order), and
 * set back to DROP when it goes away. Intermediate states (FORWARD with
 * a NULL next hop) are treated as drop.
 *
 *   PACKET_ACTION   NEXT_HOP_ID            hardware
 *   DROP            any                    DEFIP, BCM_L3_DST_DISCARD
 *   TRAP            any                    DEFIP to the punt egress
 *   FORWARD         NEXT_HOP               DEFIP to the next hop's egress
 *   FORWARD         CPU port, /32          L3 host entry, L2TOCPU, to the
 *                                          punt egress (IP2ME); a host
 *                                          entry outranks the connected
 *                                          subnet's DEFIP entry
 *   FORWARD         CPU port, shorter      DEFIP to the punt egress
 *   FORWARD         hw ROUTER_INTERFACE    DEFIP to the punt egress
 *                                          (the separate glean egress:
 *                                          "glean": a host in the subnet
 *                                          with no neighbor yet goes to the
 *                                          kernel, which ARPs; once the
 *                                          neighbor exists its host entry
 *                                          wins)
 *   FORWARD         NEXT_HOP_GROUP         DEFIP, BCM_L3_MULTIPATH, to the
 *                                          group's ECMP object; while the
 *                                          group has no members, a discard
 *   FORWARD         NULL / loopback RIF    nothing
 *
 * An ECMP DEFIP entry is its own hardware kind, so moving a route between
 * one next hop and a group deletes and re-adds it rather than replacing
 * it. sai_next_hop_group.c calls nosaic_route_nhg_changed() when a group's
 * hardware object appears or goes away.
 *
 * IPv4 and IPv6 are handled the same way: a /32 or /128 to the CPU is a
 * host entry, everything else DEFIP (BCM_L3_IP6 for IPv6). IPv6 prefixes
 * longer than /64 need TD2's 128-bit LPM table (config.bcm
 * ipv6_lpm_128b_enable).
 *
 * Byte order: see sai_neighbor.c's header -- ntohl()/htonl() at the
 * SAI<->BCM boundary. sai_next_hop.c's NEXT_HOP object handle is the
 * real bcm_if_t egress id, so no lookup is needed for it.
 */
#include "sai_nosaic_internal.h"

#include <bcm/l3.h>
#include <bcm/error.h>

#include <arpa/inet.h>
#include <string.h>
#include <stdio.h>

#define NOSAIC_MAX_ROUTE 4096

enum {
    NOSAIC_ROUTE_HW_NONE = 0,
    NOSAIC_ROUTE_HW_HOST,   /* IP2ME host entry */
    NOSAIC_ROUTE_HW_DEFIP,  /* any DEFIP entry: next hop, punt or discard */
    NOSAIC_ROUTE_HW_ECMP,   /* DEFIP entry to an ECMP group */
};

typedef struct {
    int used;
    sai_route_entry_t key;
    sai_int32_t action;
    sai_object_id_t next_hop;
    int hw;
} nosaic_route_t;

static nosaic_route_t g_route[NOSAIC_MAX_ROUTE];

static int nosaic_route_key_eq(const sai_route_entry_t *a, const sai_route_entry_t *b)
{
    if (a->vr_id != b->vr_id ||
        a->destination.addr_family != b->destination.addr_family) {
        return 0;
    }
    if (a->destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        return a->destination.addr.ip4 == b->destination.addr.ip4 &&
               a->destination.mask.ip4 == b->destination.mask.ip4;
    }
    return memcmp(a->destination.addr.ip6, b->destination.addr.ip6, 16) == 0 &&
           memcmp(a->destination.mask.ip6, b->destination.mask.ip6, 16) == 0;
}

static nosaic_route_t *nosaic_route_find(const sai_route_entry_t *key)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_ROUTE; i++) {
        if (g_route[i].used && nosaic_route_key_eq(&g_route[i].key, key)) {
            return &g_route[i];
        }
    }
    return NULL;
}

static int nosaic_oid_is_cpu_port(sai_object_id_t oid)
{
    return NOSAIC_OID_TYPE(oid) == SAI_OBJECT_TYPE_PORT && NOSAIC_OID_HANDLE(oid) == 0;
}

/* A route's key as the BCM calls want it. */
typedef struct {
    bcm_vrf_t vrf;
    int v6;
    bcm_ip_t subnet, mask;      /* IPv4, host order */
    bcm_ip6_t net6, mask6;      /* IPv6 */
} nosaic_rkey_t;

static sai_status_t nosaic_route_key_decode(const sai_route_entry_t *route_entry,
                                            nosaic_rkey_t *k)
{
    int vrf;
    if (route_entry == NULL ||
        NOSAIC_OID_TYPE(route_entry->vr_id) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    vrf = (int)NOSAIC_OID_HANDLE(route_entry->vr_id);
    if (!nosaic_vrf_is_valid(vrf)) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    memset(k, 0, sizeof(*k));
    k->vrf = vrf;
    if (route_entry->destination.addr_family == SAI_IP_ADDR_FAMILY_IPV6) {
        k->v6 = 1;
        memcpy(k->net6, route_entry->destination.addr.ip6, 16);
        memcpy(k->mask6, route_entry->destination.mask.ip6, 16);
    } else {
        k->subnet = ntohl(route_entry->destination.addr.ip4);
        k->mask = ntohl(route_entry->destination.mask.ip4);
    }
    return SAI_STATUS_SUCCESS;
}

/* /32 or /128 */
static int nosaic_rkey_is_host(const nosaic_rkey_t *k)
{
    static const bcm_ip6_t ones = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    return k->v6 ? memcmp(k->mask6, ones, 16) == 0 : k->mask == 0xffffffffu;
}

static void nosaic_rkey_route(bcm_l3_route_t *r, const nosaic_rkey_t *k)
{
    r->l3a_vrf = k->vrf;
    if (k->v6) {
        r->l3a_flags |= BCM_L3_IP6;
        memcpy(r->l3a_ip6_net, k->net6, 16);
        memcpy(r->l3a_ip6_mask, k->mask6, 16);
    } else {
        r->l3a_subnet = k->subnet;
        r->l3a_ip_mask = k->mask;
    }
}

static void nosaic_rkey_host(bcm_l3_host_t *h, const nosaic_rkey_t *k)
{
    h->l3a_vrf = k->vrf;
    if (k->v6) {
        h->l3a_flags |= BCM_L3_IP6;
        memcpy(h->l3a_ip6_addr, k->net6, 16);
    } else {
        h->l3a_ip_addr = k->subnet;
    }
}

/* For diagnostics: IPv4 subnet, or the last 4 bytes of an IPv6 prefix. */
static unsigned nosaic_rkey_tag(const nosaic_rkey_t *k)
{
    return k->v6 ? ((unsigned)k->net6[12] << 24 | (unsigned)k->net6[13] << 16 |
                    (unsigned)k->net6[14] << 8 | k->net6[15])
                 : k->subnet;
}

/* What a route with this action/next hop should be in hardware. *intf and
 * *flags are only meaningful for HW_DEFIP / HW_HOST. */
static sai_status_t nosaic_route_target(
        sai_int32_t action, sai_object_id_t nh, int is_host,
        int *hw, bcm_if_t *intf, uint32_t *flags, int *cls)
{
    nosaic_rif_hw_t rif;
    bcm_if_t punt;

    *hw = NOSAIC_ROUTE_HW_NONE;
    *intf = 0;
    *flags = 0;
    *cls = 0;

    if (action == SAI_PACKET_ACTION_DROP || action == SAI_PACKET_ACTION_TRAP) {
        if ((punt = nosaic_punt_egress()) < 0) {
            return SAI_STATUS_FAILURE;
        }
        *hw = NOSAIC_ROUTE_HW_DEFIP;
        *intf = punt;
        *flags = action == SAI_PACKET_ACTION_DROP ? BCM_L3_DST_DISCARD : 0;
        *cls = action == SAI_PACKET_ACTION_TRAP ? NOSAIC_L3_CLASS_IP2ME : 0;
        return SAI_STATUS_SUCCESS;
    }
    if (action != SAI_PACKET_ACTION_FORWARD) {
        return SAI_STATUS_NOT_SUPPORTED; /* COPY/LOG/DENY/TRANSIT: not yet */
    }
    if (nh == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_SUCCESS; /* mid-transition: nothing */
    }
    switch (NOSAIC_OID_TYPE(nh)) {
    case SAI_OBJECT_TYPE_NEXT_HOP:
        *hw = NOSAIC_ROUTE_HW_DEFIP;
        *intf = (bcm_if_t)NOSAIC_OID_HANDLE(nh);
        return SAI_STATUS_SUCCESS;
    case SAI_OBJECT_TYPE_PORT:
        if (!nosaic_oid_is_cpu_port(nh)) {
            return SAI_STATUS_NOT_SUPPORTED;
        }
        if ((punt = nosaic_punt_egress()) < 0) {
            return SAI_STATUS_FAILURE;
        }
        *hw = is_host ? NOSAIC_ROUTE_HW_HOST : NOSAIC_ROUTE_HW_DEFIP;
        *intf = punt;
        *flags = *hw == NOSAIC_ROUTE_HW_HOST ? BCM_L3_L2TOCPU : 0;
        *cls = NOSAIC_L3_CLASS_IP2ME;
        return SAI_STATUS_SUCCESS;
    case SAI_OBJECT_TYPE_ROUTER_INTERFACE:
        if (nosaic_rif_hw_get(nh, &rif) != 0) {
            return SAI_STATUS_SUCCESS; /* loopback RIF etc.: nothing */
        }
        if ((punt = nosaic_glean_egress()) < 0) {
            return SAI_STATUS_FAILURE;
        }
        *hw = NOSAIC_ROUTE_HW_DEFIP;
        *intf = punt;
        *cls = NOSAIC_L3_CLASS_GLEAN;
        return SAI_STATUS_SUCCESS;
    case SAI_OBJECT_TYPE_NEXT_HOP_GROUP:
        switch (nosaic_nhg_target(nh, intf)) {
        case 0:
            *hw = NOSAIC_ROUTE_HW_ECMP;
            *flags = BCM_L3_MULTIPATH;
            return SAI_STATUS_SUCCESS;
        case 1: /* no members yet / any more: drop */
            if ((punt = nosaic_punt_egress()) < 0) {
                return SAI_STATUS_FAILURE;
            }
            *hw = NOSAIC_ROUTE_HW_DEFIP;
            *intf = punt;
            *flags = BCM_L3_DST_DISCARD;
            return SAI_STATUS_SUCCESS;
        default:
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
    default:
        return SAI_STATUS_NOT_SUPPORTED;
    }
}

static int nosaic_route_hw_remove(int hw, const nosaic_rkey_t *k)
{
    int rv = BCM_E_NONE;
    if (hw == NOSAIC_ROUTE_HW_HOST) {
        bcm_l3_host_t host;
        bcm_l3_host_t_init(&host);
        nosaic_rkey_host(&host, k);
        rv = bcm_l3_host_delete(g_nosaic_switch.bcm_unit, &host);
    } else if (hw == NOSAIC_ROUTE_HW_DEFIP || hw == NOSAIC_ROUTE_HW_ECMP) {
        bcm_l3_route_t route;
        bcm_l3_route_t_init(&route);
        nosaic_rkey_route(&route, k);
        if (hw == NOSAIC_ROUTE_HW_ECMP) {
            route.l3a_flags |= BCM_L3_MULTIPATH;
        }
        rv = bcm_l3_route_delete(g_nosaic_switch.bcm_unit, &route);
    }
    return rv == BCM_E_NOT_FOUND ? BCM_E_NONE : rv;
}

/* Move r's hardware state to what (action, nh) asks for. On failure the
 * record is left as it was. */
static sai_status_t nosaic_route_apply(nosaic_route_t *r, const sai_route_entry_t *key,
                                       sai_int32_t action, sai_object_id_t nh)
{
    nosaic_rkey_t k;
    bcm_if_t intf;
    uint32_t flags;
    int hw, rv, cls;
    sai_status_t st;

    st = nosaic_route_key_decode(key, &k);
    if (st != SAI_STATUS_SUCCESS) {
        return st;
    }
    st = nosaic_route_target(action, nh, nosaic_rkey_is_host(&k), &hw, &intf, &flags, &cls);
    if (st != SAI_STATUS_SUCCESS) {
        return st;
    }

    /* Host <-> DEFIP, or going to nothing: take the old entry out first.
     * Same kind -> same kind is an in-place BCM_L3_REPLACE below (without it
     * bcm_l3_route_add returns BCM_E_EXISTS and the chip keeps forwarding
     * the old way; seen on hardware). */
    if (r->hw != NOSAIC_ROUTE_HW_NONE && r->hw != hw) {
        rv = nosaic_route_hw_remove(r->hw, &k);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: route %s..%08x hw remove rv=%d (%s)\n",
                   k.v6 ? "v6" : "v4", nosaic_rkey_tag(&k), rv, bcm_errmsg(rv));
            fflush(stdout);
            return nosaic_bcm_rv_to_sai(rv);
        }
        r->hw = NOSAIC_ROUTE_HW_NONE;
    }

    if (hw == NOSAIC_ROUTE_HW_HOST) {
        bcm_l3_host_t host;
        bcm_l3_host_t_init(&host);
        nosaic_rkey_host(&host, &k);
        host.l3a_flags |= flags | (r->hw == NOSAIC_ROUTE_HW_HOST ? BCM_L3_REPLACE : 0);
        host.l3a_intf = intf;
        host.l3a_lookup_class = cls;
        rv = bcm_l3_host_add(g_nosaic_switch.bcm_unit, &host);
    } else if (hw == NOSAIC_ROUTE_HW_DEFIP || hw == NOSAIC_ROUTE_HW_ECMP) {
        bcm_l3_route_t route;
        bcm_l3_route_t_init(&route);
        nosaic_rkey_route(&route, &k);
        route.l3a_intf = intf;
        route.l3a_lookup_class = cls;
        route.l3a_flags |= flags | (r->hw == hw ? BCM_L3_REPLACE : 0);
        rv = bcm_l3_route_add(g_nosaic_switch.bcm_unit, &route);
    } else {
        rv = BCM_E_NONE;
    }
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: route %s..%08x action %d hw %d add rv=%d (%s)\n",
               k.v6 ? "v6" : "v4", nosaic_rkey_tag(&k), action, hw, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    if (hw == NOSAIC_ROUTE_HW_ECMP || r->hw == NOSAIC_ROUTE_HW_ECMP) {
        printf("NOSAIC-DIAG: route %s..%08x hw %d -> %d intf %d\n",
               k.v6 ? "v6" : "v4", nosaic_rkey_tag(&k), r->hw, hw, intf);
        fflush(stdout);
    }
    r->action = action;
    r->next_hop = nh;
    r->hw = hw;
    return SAI_STATUS_SUCCESS;
}

void nosaic_route_nhg_changed(sai_object_id_t nhg)
{
    int i;
    sai_status_t st;
    for (i = 0; i < NOSAIC_MAX_ROUTE; i++) {
        if (g_route[i].used && g_route[i].next_hop == nhg) {
            st = nosaic_route_apply(&g_route[i], &g_route[i].key,
                                    g_route[i].action, nhg);
            if (st != SAI_STATUS_SUCCESS) {
                printf("NOSAIC-DIAG: route move for group change failed st=%d\n", st);
                fflush(stdout);
            }
        }
    }
}

int nosaic_route_uses(sai_object_id_t oid)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_ROUTE; i++) {
        if (g_route[i].used && g_route[i].next_hop == oid) {
            return 1;
        }
    }
    return 0;
}

static sai_status_t nosaic_create_route_entry(
        const sai_route_entry_t *route_entry,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    sai_int32_t action = SAI_PACKET_ACTION_FORWARD;
    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    nosaic_route_t *slot = NULL;
    sai_status_t st;
    uint32_t i;
    int k;

    if (route_entry == NULL ||
        NOSAIC_OID_TYPE(route_entry->vr_id) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION) {
            action = attr_list[i].value.s32;
        } else if (attr_list[i].id == SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID) {
            nh = attr_list[i].value.oid;
        }
    }
    if (nosaic_route_find(route_entry)) {
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    for (k = 0; k < NOSAIC_MAX_ROUTE; k++) {
        if (!g_route[k].used) {
            slot = &g_route[k];
            break;
        }
    }
    if (slot == NULL) {
        return SAI_STATUS_TABLE_FULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->key = *route_entry;
    st = nosaic_route_apply(slot, route_entry, action, nh);
    if (st == SAI_STATUS_SUCCESS) {
        slot->used = 1;
    }
    return st;
}

static sai_status_t nosaic_remove_route_entry(
        const sai_route_entry_t *route_entry)
{
    nosaic_rkey_t k;
    int rv;
    nosaic_route_t *r = route_entry ? nosaic_route_find(route_entry) : NULL;

    if (r == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    if (r->hw != NOSAIC_ROUTE_HW_NONE &&
        nosaic_route_key_decode(route_entry, &k) == SAI_STATUS_SUCCESS) {
        rv = nosaic_route_hw_remove(r->hw, &k);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
    }
    r->used = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_route_entry_attribute(
        const sai_route_entry_t *route_entry,
        const sai_attribute_t *attr)
{
    nosaic_route_t *r = route_entry ? nosaic_route_find(route_entry) : NULL;

    if (r == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    if (attr == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    switch (attr->id) {
    case SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION:
        return nosaic_route_apply(r, route_entry, attr->value.s32, r->next_hop);
    case SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID:
        return nosaic_route_apply(r, route_entry, r->action, attr->value.oid);
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_route_entry_attribute(
        const sai_route_entry_t *route_entry,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    uint32_t i;
    nosaic_route_t *r = route_entry ? nosaic_route_find(route_entry) : NULL;

    if (r == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION:
            attr_list[i].value.s32 = r->action;
            break;
        case SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID:
            attr_list[i].value.oid = r->next_hop;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_route_api_t nosaic_route_api = {
    .create_route_entry        = nosaic_create_route_entry,
    .remove_route_entry        = nosaic_remove_route_entry,
    .set_route_entry_attribute = nosaic_set_route_entry_attribute,
    .get_route_entry_attribute = nosaic_get_route_entry_attribute,
};
