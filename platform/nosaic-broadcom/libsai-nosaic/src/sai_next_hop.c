/* sai_next_hop_api_t: SAI_NEXT_HOP_TYPE_IP only (IPv4 or IPv6), translated into a real
 * bcm_l3_egress_t object (bcm_l3_egress_create/destroy/get).
 *
 * Real SAI lets a next hop be created before its neighbor is resolved
 * (traffic to it just gets trapped/dropped until the ARP resolves). This
 * scaffold doesn't support that ordering: creating the egress object
 * needs a resolved {vlan, mac} pair up front, and the only place that
 * pair comes from is the matching sai_neighbor.c entry's L3 host-table
 * row -- so create_next_hop requires the neighbor ({rif, ip}) to
 * already exist, the same kind of real, documented dependency
 * sai_fdb.c's vlan-scoping has (see that file's header), not an
 * arbitrary restriction.
 *
 * bcm_l3_egress_t has no field for the SAI-level "next hop IP" once
 * created (it only keeps the resolved vlan+mac it forwards with) -- so
 * unlike every other object in this library, this one keeps a small
 * side table mapping handle (the real bcm_if_t egress id) back to the
 * {vrf, ip} it was created for, purely so get_next_hop_attribute can
 * answer SAI_NEXT_HOP_ATTR_IP. Everything else about the object is
 * still read from hardware via bcm_l3_egress_get(), not duplicated.
 */
#include "sai_nosaic_internal.h"

#include <bcm/l3.h>
#include <bcm/error.h>

#include <string.h>
#include <arpa/inet.h>
#include <stdio.h>

#define NOSAIC_MAX_NEXT_HOP 256

typedef struct {
    int in_use;
    bcm_if_t if_id;
    bcm_vrf_t vrf;
    nosaic_ip_t ip;
} nosaic_next_hop_entry_t;

static nosaic_next_hop_entry_t g_next_hops[NOSAIC_MAX_NEXT_HOP];

static nosaic_next_hop_entry_t *nosaic_next_hop_find(bcm_if_t if_id)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_NEXT_HOP; i++) {
        if (g_next_hops[i].in_use && g_next_hops[i].if_id == if_id) {
            return &g_next_hops[i];
        }
    }
    return NULL;
}

static sai_status_t nosaic_create_next_hop(
        sai_object_id_t *next_hop_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    int have_type = 0, have_ip = 0, have_rif = 0;
    sai_next_hop_type_t type = SAI_NEXT_HOP_TYPE_IP;
    nosaic_ip_t ip;
    sai_object_id_t rif_oid = SAI_NULL_OBJECT_ID;
    nosaic_rif_hw_t rif;
    sai_mac_t mac;
    bcm_port_t port;
    bcm_l3_egress_t egr;
    bcm_if_t if_id;
    int rv, slot;

    (void)switch_id;
    if (next_hop_id == NULL) {
        return SAI_STATUS_FAILURE;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_NEXT_HOP_ATTR_TYPE:
            type = (sai_next_hop_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_NEXT_HOP_ATTR_IP:
            nosaic_ip_from_sai(&attr_list[i].value.ipaddr, &ip);
            have_ip = 1;
            break;
        case SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            rif_oid = attr_list[i].value.oid;
            have_rif = 1;
            break;
        default:
            break;
        }
    }
    if (!have_type || type != SAI_NEXT_HOP_TYPE_IP) {
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (!have_ip || !have_rif) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    if (nosaic_rif_hw_get(rif_oid, &rif) != 0) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    /* Resolved MAC + port come from the matching neighbor entry -- see
     * file header. Not found means "create the neighbor first". */
    if (nosaic_neighbor_resolve(rif.vrf, &ip, mac, &port) != 0) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    for (slot = 0; slot < NOSAIC_MAX_NEXT_HOP; slot++) {
        if (!g_next_hops[slot].in_use) {
            break;
        }
    }
    if (slot == NOSAIC_MAX_NEXT_HOP) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    bcm_l3_egress_t_init(&egr);
    egr.intf = rif.intf;
    egr.vlan = rif.vid;
    egr.port = port;
    memcpy(egr.mac_addr, mac, sizeof(bcm_mac_t));

    rv = bcm_l3_egress_create(g_nosaic_switch.bcm_unit, 0, &egr, &if_id);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_l3_egress_create(intf=%d, vlan=%d) failed rv=%d (%s)\n",
               egr.intf, egr.vlan, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    g_next_hops[slot].in_use = 1;
    g_next_hops[slot].if_id = if_id;
    g_next_hops[slot].vrf = rif.vrf;
    g_next_hops[slot].ip = ip;

    *next_hop_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP, 0, if_id);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_next_hop(
        sai_object_id_t next_hop_id)
{
    bcm_if_t if_id;
    nosaic_next_hop_entry_t *e;
    int rv;
    if (NOSAIC_OID_TYPE(next_hop_id) != SAI_OBJECT_TYPE_NEXT_HOP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    if_id = (bcm_if_t)NOSAIC_OID_HANDLE(next_hop_id);
    rv = bcm_l3_egress_destroy(g_nosaic_switch.bcm_unit, if_id);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    e = nosaic_next_hop_find(if_id);
    if (e != NULL) {
        e->in_use = 0;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_next_hop_attribute(
        sai_object_id_t next_hop_id,
        const sai_attribute_t *attr)
{
    (void)next_hop_id;
    (void)attr;
    /* TYPE/IP/ROUTER_INTERFACE_ID are all CREATE_ONLY in real SAI --
     * nothing on this object is CREATE_AND_SET. */
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_next_hop_attribute(
        sai_object_id_t next_hop_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_if_t if_id;
    bcm_l3_egress_t egr;
    nosaic_next_hop_entry_t *e;
    uint32_t i;
    int rv;
    if (NOSAIC_OID_TYPE(next_hop_id) != SAI_OBJECT_TYPE_NEXT_HOP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    if_id = (bcm_if_t)NOSAIC_OID_HANDLE(next_hop_id);
    e = nosaic_next_hop_find(if_id);
    if (e == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    rv = bcm_l3_egress_get(g_nosaic_switch.bcm_unit, if_id, &egr);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_NEXT_HOP_ATTR_TYPE:
            attr_list[i].value.s32 = SAI_NEXT_HOP_TYPE_IP;
            break;
        case SAI_NEXT_HOP_ATTR_IP:
            if (e->ip.v6) {
                attr_list[i].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
                memcpy(attr_list[i].value.ipaddr.addr.ip6, e->ip.ip6, 16);
            } else {
                attr_list[i].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
                attr_list[i].value.ipaddr.addr.ip4 = htonl(e->ip.ip4);
            }
            break;
        case SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_ROUTER_INTERFACE, 0, egr.intf);
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_next_hop_api_t nosaic_next_hop_api = {
    .create_next_hop        = nosaic_create_next_hop,
    .remove_next_hop        = nosaic_remove_next_hop,
    .set_next_hop_attribute = nosaic_set_next_hop_attribute,
    .get_next_hop_attribute = nosaic_get_next_hop_attribute,
};
