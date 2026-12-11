/* sai_neighbor_api_t: IPv4 (ARP) and IPv6 (NDP) neighbor entries, as an L3 egress
 * object {router interface, vlan, port, MAC} plus an L3 host-table entry
 * for the neighbor's own IP pointing at it.
 *
 * Egress mode: sai_switch.c turns on bcmSwitchL3EgressMode at attach,
 * and in that mode bcm_l3_host_t.l3a_intf must be an egress object id,
 * not an L3 interface id with l3a_nexthop_mac (the pre-egress-mode
 * style this file used to use). The egress port comes from the RIF for
 * a routed port, or from the L2 table for a VLAN RIF.
 *
 * A side table keeps {vrf, ip} -> {rif, egress, mac, port}: hardware
 * can't give the MAC back from a host entry in egress mode without a
 * second lookup, and sai_next_hop.c needs mac+port to build its own
 * egress object (nosaic_neighbor_resolve()).
 *
 * IPv6 neighbors are the same, with a BCM_L3_IP6 host entry (keyed by
 * nosaic_host_key()).
 * Byte order: sai_ip4_t is network order, bcm_ip_t host order; IPv6 is
 * 16 bytes in network order on both sides.
 */
#include "sai_nosaic_internal.h"

#include <bcm/l3.h>
#include <bcm/l2.h>
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>
#include <arpa/inet.h>

#define NOSAIC_MAX_NEIGHBOR 512

typedef struct {
    int used;
    int vrf;
    nosaic_ip_t ip;
    sai_object_id_t rif;
    bcm_if_t egress;
    bcm_mac_t mac;
    bcm_port_t port;
} nosaic_neighbor_t;

static nosaic_neighbor_t g_neigh[NOSAIC_MAX_NEIGHBOR];

static nosaic_neighbor_t *nosaic_neighbor_find(int vrf, const nosaic_ip_t *ip)
{
    int i;
    for (i = 0; i < NOSAIC_MAX_NEIGHBOR; i++) {
        if (g_neigh[i].used && g_neigh[i].vrf == vrf && nosaic_ip_eq(&g_neigh[i].ip, ip)) {
            return &g_neigh[i];
        }
    }
    return NULL;
}

int nosaic_neighbor_resolve(int vrf, const nosaic_ip_t *ip, sai_mac_t mac_out,
                            bcm_port_t *port_out)
{
    nosaic_neighbor_t *n = nosaic_neighbor_find(vrf, ip);
    if (n == NULL) {
        return -1;
    }
    memcpy(mac_out, n->mac, sizeof(bcm_mac_t));
    *port_out = n->port;
    return 0;
}

static sai_status_t nosaic_neighbor_key_decode(
        const sai_neighbor_entry_t *neighbor_entry,
        nosaic_rif_hw_t *rif,
        nosaic_ip_t *ip_out)
{
    if (neighbor_entry == NULL ||
        NOSAIC_OID_TYPE(neighbor_entry->rif_id) != SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (nosaic_rif_hw_get(neighbor_entry->rif_id, rif) != 0) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    nosaic_ip_from_sai(&neighbor_entry->ip_address, ip_out);
    return SAI_STATUS_SUCCESS;
}

static int nosaic_mac_is_broadcast(const bcm_mac_t mac)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (mac[i] != 0xff) {
            return 0;
        }
    }
    return 1;
}

/* Port behind mac on this RIF: the RIF's own port (a trunk gport for a
 * routed LAG), or an L2 lookup -- a trunk gport if it was learned on a LAG,
 * which bcm_l3_egress_create resolves to a TGID itself. */
static int nosaic_neighbor_port(const nosaic_rif_hw_t *rif, const bcm_mac_t mac,
                                bcm_port_t *port)
{
    bcm_l2_addr_t l2;
    if (rif->port >= 0) {
        *port = rif->port;
        return 0;
    }
    if (BCM_FAILURE(bcm_l2_addr_get(g_nosaic_switch.bcm_unit, (uint8 *)mac,
                                    rif->vid, &l2))) {
        return -1;
    }
    if (l2.flags & BCM_L2_TRUNK_MEMBER) {
        BCM_GPORT_TRUNK_SET(*port, l2.tgid);
    } else {
        *port = l2.port;
    }
    return 0;
}

/* Create (egress < 0) or replace in place the neighbor's egress object. */
static int nosaic_neighbor_egress(const nosaic_rif_hw_t *rif, const bcm_mac_t mac,
                                  bcm_port_t port, bcm_if_t *egress)
{
    bcm_l3_egress_t egr;
    uint32 flags = 0;
    bcm_l3_egress_t_init(&egr);
    egr.intf = rif->intf;
    egr.vlan = rif->vid;
    egr.port = port;
    memcpy(egr.mac_addr, mac, sizeof(bcm_mac_t));
    if (*egress >= 0) {
        flags = BCM_L3_REPLACE | BCM_L3_WITH_ID;
    }
    return bcm_l3_egress_create(g_nosaic_switch.bcm_unit, flags, &egr, egress);
}

static sai_status_t nosaic_create_neighbor_entry(
        const sai_neighbor_entry_t *neighbor_entry,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    nosaic_rif_hw_t rif;
    nosaic_neighbor_t *n = NULL;
    nosaic_ip_t ip;
    bcm_l3_host_t host;
    bcm_mac_t mac;
    bcm_port_t port;
    bcm_if_t egress = -1;
    uint32_t i;
    int have_mac = 0, k, rv;
    sai_status_t status = nosaic_neighbor_key_decode(neighbor_entry, &rif, &ip);

    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS) {
            memcpy(mac, attr_list[i].value.mac, sizeof(bcm_mac_t));
            have_mac = 1;
        }
    }
    if (!have_mac) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (nosaic_neighbor_find(rif.vrf, &ip)) {
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    for (k = 0; k < NOSAIC_MAX_NEIGHBOR; k++) {
        if (!g_neigh[k].used) {
            n = &g_neigh[k];
            break;
        }
    }
    if (n == NULL) {
        return SAI_STATUS_TABLE_FULL;
    }
    /* orchagent's directed-broadcast entry (subnet broadcast address ->
     * FF:FF:FF:FF:FF:FF) on a VLAN RIF. There is no one port to send it
     * to; point it at the shared CPU punt egress, so the kernel handles
     * it (and by default doesn't forward it), rather than flooding a
     * directed broadcast in hardware. The punt egress is shared, so
     * n->egress stays -1 and remove doesn't destroy it. */
    if (rif.port < 0 && nosaic_mac_is_broadcast(mac)) {
        bcm_if_t punt = nosaic_punt_egress();
        if (punt < 0) {
            return SAI_STATUS_FAILURE;
        }
        bcm_l3_host_t_init(&host);
        nosaic_host_key(&host, rif.vrf, &ip);
        host.l3a_intf = punt;
        rv = bcm_l3_host_add(g_nosaic_switch.bcm_unit, &host);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: broadcast neighbor host add rv=%d (%s)\n",
                   rv, bcm_errmsg(rv));
            fflush(stdout);
            return nosaic_bcm_rv_to_sai(rv);
        }
        n->used = 1;
        n->vrf = rif.vrf;
        n->ip = ip;
        n->rif = neighbor_entry->rif_id;
        n->egress = -1;
        n->port = -1;
        memcpy(n->mac, mac, sizeof(bcm_mac_t));
        return SAI_STATUS_SUCCESS;
    }
    if (nosaic_neighbor_port(&rif, mac, &port) != 0) {
        printf("NOSAIC-DIAG: neighbor %08x%s: MAC not in L2 table of vid %d\n",
               ip.ip4, ip.v6 ? " (v6)" : "", rif.vid);
        fflush(stdout);
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    rv = nosaic_neighbor_egress(&rif, mac, port, &egress);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: neighbor egress create rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    bcm_l3_host_t_init(&host);
    nosaic_host_key(&host, rif.vrf, &ip);
    host.l3a_intf = egress;
    rv = bcm_l3_host_add(g_nosaic_switch.bcm_unit, &host);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: neighbor host add rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        bcm_l3_egress_destroy(g_nosaic_switch.bcm_unit, egress);
        return nosaic_bcm_rv_to_sai(rv);
    }
    n->used = 1;
    n->vrf = rif.vrf;
    n->ip = ip;
    n->rif = neighbor_entry->rif_id;
    n->egress = egress;
    n->port = port;
    memcpy(n->mac, mac, sizeof(bcm_mac_t));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_neighbor_entry(
        const sai_neighbor_entry_t *neighbor_entry)
{
    nosaic_rif_hw_t rif;
    nosaic_neighbor_t *n;
    nosaic_ip_t ip;
    bcm_l3_host_t host;
    int rv;
    sai_status_t status = nosaic_neighbor_key_decode(neighbor_entry, &rif, &ip);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    n = nosaic_neighbor_find(rif.vrf, &ip);
    if (n == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    bcm_l3_host_t_init(&host);
    nosaic_host_key(&host, rif.vrf, &ip);
    rv = bcm_l3_host_delete(g_nosaic_switch.bcm_unit, &host);
    if (BCM_FAILURE(rv) && rv != BCM_E_NOT_FOUND) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    if (n->egress >= 0) {
        bcm_l3_egress_destroy(g_nosaic_switch.bcm_unit, n->egress);
    }
    n->used = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_neighbor_entry_attribute(
        const sai_neighbor_entry_t *neighbor_entry,
        const sai_attribute_t *attr)
{
    nosaic_rif_hw_t rif;
    nosaic_neighbor_t *n;
    nosaic_ip_t ip;
    bcm_port_t port;
    int rv;
    sai_status_t status;

    if (attr == NULL || attr->id != SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    status = nosaic_neighbor_key_decode(neighbor_entry, &rif, &ip);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    n = nosaic_neighbor_find(rif.vrf, &ip);
    if (n == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    if (nosaic_neighbor_port(&rif, attr->value.mac, &port) != 0) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    rv = nosaic_neighbor_egress(&rif, attr->value.mac, port, &n->egress);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    memcpy(n->mac, attr->value.mac, sizeof(bcm_mac_t));
    n->port = port;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_get_neighbor_entry_attribute(
        const sai_neighbor_entry_t *neighbor_entry,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    nosaic_rif_hw_t rif;
    nosaic_neighbor_t *n;
    nosaic_ip_t ip;
    uint32_t i;
    sai_status_t status = nosaic_neighbor_key_decode(neighbor_entry, &rif, &ip);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    n = nosaic_neighbor_find(rif.vrf, &ip);
    if (n == NULL) {
        return SAI_STATUS_ITEM_NOT_FOUND;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS:
            memcpy(attr_list[i].value.mac, n->mac, sizeof(bcm_mac_t));
            break;
        case SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION:
            attr_list[i].value.s32 = SAI_PACKET_ACTION_FORWARD;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_all_neighbor_entries(
        sai_object_id_t switch_id)
{
    /* Not wired to bcm_l3_host_delete_all(): that call reads flags out
     * of its info argument (v4-vs-v6/per-vrf selection) that we have no
     * SAI-level equivalent for here, and nothing in VendorSai's own
     * required symbol set (see sai_entry.c's file header) calls this
     * one -- not worth the risk of guessing its argument contract. */
    (void)switch_id;
    return SAI_STATUS_NOT_IMPLEMENTED;
}

sai_neighbor_api_t nosaic_neighbor_api = {
    .create_neighbor_entry        = nosaic_create_neighbor_entry,
    .remove_neighbor_entry        = nosaic_remove_neighbor_entry,
    .set_neighbor_entry_attribute = nosaic_set_neighbor_entry_attribute,
    .get_neighbor_entry_attribute = nosaic_get_neighbor_entry_attribute,
    .remove_all_neighbor_entries  = nosaic_remove_all_neighbor_entries,
};
