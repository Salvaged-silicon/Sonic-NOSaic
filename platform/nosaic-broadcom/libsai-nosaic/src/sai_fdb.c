/* sai_fdb_api_t: static L2 FDB entry create/remove/get/set against the
 * real chip's L2 table (bcm_l2_addr_add/get/delete).
 *
 * FDB entries aren't SAI objects (no sai_object_id_t of their own) --
 * they're keyed directly by {switch_id, mac, bv_id} (sai_fdb_entry_t),
 * which is why this category's functions take that struct by value/const
 * pointer instead of an sai_object_id_t. bv_id (bridge-or-vlan id) is
 * read here as a SAI_OBJECT_TYPE_VLAN oid, same as sai_vlan.c -- only
 * .1Q (VLAN-keyed) entries are supported, no SAI_API_BRIDGE/.1D path.
 *
 * Only SAI_FDB_ENTRY_TYPE_STATIC entries: this scaffold creates the
 * static ones orchagent would push (MAC learned from a FDB_UPDATE
 * notification, or configured directly) via bcm_l2_addr_add() with
 * BCM_L2_STATIC set. Dynamically-learned entries already in the table
 * from normal switching aren't something create_fdb_entry needs to
 * handle -- SAI_FDB_ENTRY_ATTR_TYPE == DYNAMIC is accepted but maps to
 * the same bcm_l2_addr_add() call without the STATIC flag, for
 * completeness, not because anything exercises it yet.
 */
#include "sai_nosaic_internal.h"

#include <bcm/l2.h>
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>

/* An L2 entry's destination from a bridge port endpoint: a port, or a
 * LAG's trunk. Returns 0, or -1 for a LAG that doesn't exist. */
static int nosaic_fdb_dest_set(bcm_l2_addr_t *l2, int ep)
{
    if (NOSAIC_EP_IS_LAG(ep)) {
        bcm_trunk_t tid;
        if (nosaic_lag_tid(ep, &tid) != 0) {
            return -1;
        }
        l2->flags |= BCM_L2_TRUNK_MEMBER;
        l2->tgid = tid;
        l2->port = 0;
    } else {
        l2->port = ep;
    }
    return 0;
}

/* And back: the bridge port endpoint an L2 entry points at, or -1. */
static int nosaic_fdb_dest_ep(const bcm_l2_addr_t *l2)
{
    if (l2->flags & BCM_L2_TRUNK_MEMBER) {
        return nosaic_lag_ep_from_tid(l2->tgid);
    }
    return l2->port;
}


static sai_status_t nosaic_fdb_key_decode(
        const sai_fdb_entry_t *fdb_entry,
        bcm_mac_t *mac,
        bcm_vlan_t *vid)
{
    if (fdb_entry == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (NOSAIC_OID_TYPE(fdb_entry->bv_id) != SAI_OBJECT_TYPE_VLAN) {
        /* .1D bridge-keyed entries not supported yet -- see file header. */
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    memcpy(mac, fdb_entry->mac_address, sizeof(bcm_mac_t));
    *vid = (bcm_vlan_t)NOSAIC_OID_HANDLE(fdb_entry->bv_id);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_fdb_entry(
        const sai_fdb_entry_t *fdb_entry,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    bcm_l2_addr_t l2addr;
    bcm_mac_t mac;
    bcm_vlan_t vid;
    sai_fdb_entry_type_t type = SAI_FDB_ENTRY_TYPE_STATIC;
    int have_port = 0;
    bcm_port_t port = 0;
    uint32_t i;
    int rv;
    sai_status_t status;

    if (!g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }
    status = nosaic_fdb_key_decode(fdb_entry, &mac, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_FDB_ENTRY_ATTR_TYPE:
            type = (sai_fdb_entry_type_t)attr_list[i].value.s32;
            break;
        case SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            port = (bcm_port_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_port = 1;
            break;
        default:
            break;
        }
    }
    if (!have_port) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    bcm_l2_addr_t_init(&l2addr, mac, vid);
    if (nosaic_fdb_dest_set(&l2addr, port) != 0) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (type == SAI_FDB_ENTRY_TYPE_STATIC) {
        l2addr.flags |= BCM_L2_STATIC;
    }

    rv = bcm_l2_addr_add(g_nosaic_switch.bcm_unit, &l2addr);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_remove_fdb_entry(
        const sai_fdb_entry_t *fdb_entry)
{
    bcm_mac_t mac;
    bcm_vlan_t vid;
    int rv;
    sai_status_t status = nosaic_fdb_key_decode(fdb_entry, &mac, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    rv = bcm_l2_addr_delete(g_nosaic_switch.bcm_unit, mac, vid);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_set_fdb_entry_attribute(
        const sai_fdb_entry_t *fdb_entry,
        const sai_attribute_t *attr)
{
    /* Re-adding with the new port/type is bcm_l2_addr_add()'s own
     * documented way to update an existing entry -- same call as create,
     * just expected to already exist. Only BRIDGE_PORT_ID (move the
     * entry to a different port) is wired up; TYPE is CREATE_ONLY in
     * real SAI. */
    bcm_l2_addr_t l2addr;
    bcm_mac_t mac;
    bcm_vlan_t vid;
    int rv;
    sai_status_t status = nosaic_fdb_key_decode(fdb_entry, &mac, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    if (attr == NULL || attr->id != SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    if (NOSAIC_OID_TYPE(attr->value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    bcm_l2_addr_t_init(&l2addr, mac, vid);
    if (nosaic_fdb_dest_set(&l2addr, (int)NOSAIC_OID_HANDLE(attr->value.oid)) != 0) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    l2addr.flags |= BCM_L2_STATIC;
    rv = bcm_l2_addr_add(g_nosaic_switch.bcm_unit, &l2addr);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_get_fdb_entry_attribute(
        const sai_fdb_entry_t *fdb_entry,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_l2_addr_t l2addr;
    bcm_mac_t mac;
    bcm_vlan_t vid;
    uint32_t i;
    int rv;
    sai_status_t status = nosaic_fdb_key_decode(fdb_entry, &mac, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    rv = bcm_l2_addr_get(g_nosaic_switch.bcm_unit, mac, vid, &l2addr);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_FDB_ENTRY_ATTR_TYPE:
            attr_list[i].value.s32 = (l2addr.flags & BCM_L2_STATIC)
                ? SAI_FDB_ENTRY_TYPE_STATIC : SAI_FDB_ENTRY_TYPE_DYNAMIC;
            break;
        case SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID:
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE_PORT, 0,
                                                     nosaic_fdb_dest_ep(&l2addr));
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- FDB events: hardware learning and ageing, reported to orchagent ----
 *
 * TD2 with l2xmsg_mode=1 (config.bcm) reports L2 table changes through the
 * L2 mod FIFO: a learn arrives as BCM_L2_CALLBACK_ADD, an age-out or a
 * delete (including our own flushes) as BCM_L2_CALLBACK_DELETE. Each one
 * becomes a SAI FDB event, so FDB_TABLE in STATE_DB (and `show mac`) follow
 * the hardware.
 *
 * Reported only for dynamic entries on a front-panel port or LAG that has a
 * SAI bridge port, in a VLAN created through the SAI VLAN API. The routed
 * ports' internal VLANs (4000+port, sai_router_interface.c) learn MACs too,
 * and orchagent has no VLAN object for them. Static entries are ones
 * orchagent created itself. A MAC learned on a LAG member is learned on the
 * trunk (BCM_L2_TRUNK_MEMBER, tgid) and reported on the LAG's bridge port.
 *
 * Runs in the SDK's L2 thread; the notification only queues, as the linkscan
 * callback's does. */
static void nosaic_fdb_l2_cb(int unit, bcm_l2_addr_t *l2, int op, void *ud)
{
    sai_fdb_event_notification_fn cb = g_nosaic_switch.fdb_event_cb;
    sai_fdb_event_notification_data_t ev;
    sai_attribute_t attrs[3];
    int ep;

    (void)ud;
    if (cb == NULL || l2 == NULL) {
        return;
    }
    if (op != BCM_L2_CALLBACK_ADD && op != BCM_L2_CALLBACK_DELETE) {
        return;
    }
    if (l2->flags & (BCM_L2_STATIC | BCM_L2_L3LOOKUP)) {
        return;
    }
    ep = nosaic_fdb_dest_ep(l2);
    if (ep < 0 ||
        (!NOSAIC_EP_IS_LAG(ep) &&
         !BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, l2->port)) ||
        !nosaic_bridge_port_exists(ep) || !nosaic_vlan_is_sai(l2->vid)) {
        return;
    }

    memset(&ev, 0, sizeof(ev));
    ev.event_type = (op == BCM_L2_CALLBACK_ADD) ? SAI_FDB_EVENT_LEARNED
                                                : SAI_FDB_EVENT_AGED;
    ev.fdb_entry.switch_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_SWITCH, 0, unit);
    memcpy(ev.fdb_entry.mac_address, l2->mac, sizeof(sai_mac_t));
    ev.fdb_entry.bv_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 0, l2->vid);
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE_PORT, 0, ep);
    attrs[2].id = SAI_FDB_ENTRY_ATTR_PACKET_ACTION;
    attrs[2].value.s32 = SAI_PACKET_ACTION_FORWARD;
    ev.attr_count = 3;
    ev.attr = attrs;
    cb(1, &ev);
}

void nosaic_fdb_events_start(int unit)
{
    int rv = bcm_l2_addr_register(unit, nosaic_fdb_l2_cb, NULL);
    printf("NOSAIC-DIAG: L2 learn/age callback registered rv=%d (%s)\n",
           rv, bcm_errmsg(rv));
    fflush(stdout);
}

/* flush_fdb_entries: SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID / BV_ID narrow it;
 * ENTRY_TYPE DYNAMIC (the SAI default) or ALL.
 *
 * Deleted WITH L2 callbacks, so each entry comes back through
 * nosaic_fdb_l2_cb as an AGED event. syncd's consolidated flush event
 * clears ASIC_DB, but only the AGED events make orchagent clear STATE_DB
 * FDB_TABLE: with BCM_L2_DELETE_NO_CALLBACKS the entries stayed in
 * STATE_DB after the VLAN was gone (tried 2026-12-11). The cost is a syncd
 * warning per entry ("doesn't exist but received AGED"), which is
 * harmless. */
static sai_status_t nosaic_flush_fdb_entries(
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int unit = g_nosaic_switch.bcm_unit;
    int have_port = 0, have_vid = 0, rv = BCM_E_NONE;
    bcm_port_t port = 0, p;
    bcm_vlan_t vid = 0;
    uint32 flags = 0;
    uint32_t i;

    (void)switch_id;
    if (!g_nosaic_switch.attached) {
        return SAI_STATUS_UNINITIALIZED;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            port = (bcm_port_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_port = 1;
            break;
        case SAI_FDB_FLUSH_ATTR_BV_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_VLAN) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i; /* no .1D */
            }
            vid = (bcm_vlan_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_vid = 1;
            break;
        case SAI_FDB_FLUSH_ATTR_ENTRY_TYPE:
            if (attr_list[i].value.s32 == SAI_FDB_FLUSH_ENTRY_TYPE_ALL) {
                flags |= BCM_L2_DELETE_STATIC;
            } else if (attr_list[i].value.s32 != SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC) {
                /* STATIC-only has no bcm_l2 delete-by-key equivalent. */
                return SAI_STATUS_NOT_SUPPORTED;
            }
            break;
        default:
            return SAI_STATUS_INVALID_ATTRIBUTE_0 + i;
        }
    }

    if (have_port && NOSAIC_EP_IS_LAG(port)) {
        bcm_trunk_t tid;
        if (nosaic_lag_tid(port, &tid) != 0) {
            return SAI_STATUS_INVALID_PARAMETER;
        }
        rv = have_vid ? bcm_l2_addr_delete_by_vlan_trunk(unit, vid, tid, flags)
                      : bcm_l2_addr_delete_by_trunk(unit, tid, flags);
    } else if (have_port && have_vid) {
        rv = bcm_l2_addr_delete_by_vlan_port(unit, vid, 0, port, flags);
    } else if (have_port) {
        rv = bcm_l2_addr_delete_by_port(unit, 0, port, flags);
    } else if (have_vid) {
        rv = bcm_l2_addr_delete_by_vlan(unit, vid, flags);
    } else {
        int k;
        BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
            int r = bcm_l2_addr_delete_by_port(unit, 0, p, flags);
            if (BCM_FAILURE(r) && r != BCM_E_NOT_FOUND) {
                rv = r;
            }
        }
        for (k = 0; k < NOSAIC_MAX_LAG; k++) {
            bcm_trunk_t tid;
            if (nosaic_lag_tid(NOSAIC_EP_LAG_BIT | k, &tid) == 0) {
                int r = bcm_l2_addr_delete_by_trunk(unit, tid, flags);
                if (BCM_FAILURE(r) && r != BCM_E_NOT_FOUND) {
                    rv = r;
                }
            }
        }
    }
    if (rv == BCM_E_NOT_FOUND) {
        rv = BCM_E_NONE; /* nothing to flush */
    }
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_not_implemented_fdb(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_fdb_api_t nosaic_fdb_api = {
    .create_fdb_entry              = nosaic_create_fdb_entry,
    .remove_fdb_entry              = nosaic_remove_fdb_entry,
    .set_fdb_entry_attribute       = nosaic_set_fdb_entry_attribute,
    .get_fdb_entry_attribute       = nosaic_get_fdb_entry_attribute,
    .flush_fdb_entries             = nosaic_flush_fdb_entries,
    .create_fdb_entries             = (sai_bulk_create_fdb_entry_fn)nosaic_not_implemented_fdb,
    .remove_fdb_entries             = (sai_bulk_remove_fdb_entry_fn)nosaic_not_implemented_fdb,
    .set_fdb_entries_attribute      = (sai_bulk_set_fdb_entry_attribute_fn)nosaic_not_implemented_fdb,
    .get_fdb_entries_attribute      = (sai_bulk_get_fdb_entry_attribute_fn)nosaic_not_implemented_fdb,
};
