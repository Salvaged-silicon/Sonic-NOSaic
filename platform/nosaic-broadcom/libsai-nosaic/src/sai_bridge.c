/* sai_bridge_api_t: the real SAI_OBJECT_TYPE_BRIDGE_PORT layer sai_vlan.c
 * and sai_fdb.c previously worked around (see their earlier file-header
 * notes, now out of date and removed by this change).
 *
 * Scope: default .1Q bridging only, matching everything exercised on
 * hardware so far -- real SAI's SAI_BRIDGE_PORT_ATTR_TYPE == PORT case,
 * which per saibridge.h's own @condition annotations needs only TYPE and
 * PORT_ID at create time (BRIDGE_ID is only MANDATORY_ON_CREATE for
 * SUB_PORT/1D_ROUTER/TUNNEL/... bridge port types, not plain PORT) --
 * exactly what orchagent creates for a base front-panel port. Every
 * other bridge port type, and every bridge type other than the implicit
 * default SAI_BRIDGE_TYPE_1Q one, returns SAI_STATUS_NOT_SUPPORTED.
 *
 * There is exactly one bridge object: the default 1Q bridge every switch
 * has implicitly (SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID, wired up in
 * sai_switch.c). create_bridge rejects any attempt to make another one.
 *
 * Bridge port object id handle: the endpoint (sai_nosaic_internal.h) --
 * the real bcm port number, same value sai_port.c's SAI_OBJECT_TYPE_PORT
 * oid carries in its own handle field, or NOSAIC_EP_LAG_BIT | index for a
 * LAG's bridge port (PORT_ID a SAI_OBJECT_TYPE_LAG). A 1:1 wrapper, not a
 * separate allocation, so sai_vlan.c/sai_fdb.c recover it with no lookup.
 */
#include "sai_nosaic_internal.h"

#include <bcm/port.h>
#include <bcm/error.h>

static sai_status_t nosaic_create_bridge(
        sai_object_id_t *bridge_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    (void)switch_id;
    if (bridge_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_BRIDGE_ATTR_TYPE &&
            attr_list[i].value.s32 != SAI_BRIDGE_TYPE_1Q) {
            return SAI_STATUS_NOT_SUPPORTED; /* .1D bridges: not yet */
        }
    }
    /* Only the implicit default 1Q bridge exists -- see file header. */
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t nosaic_remove_bridge(
        sai_object_id_t bridge_id)
{
    (void)bridge_id;
    return SAI_STATUS_NOT_SUPPORTED; /* can't remove the implicit default */
}

static sai_status_t nosaic_set_bridge_attribute(
        sai_object_id_t bridge_id,
        const sai_attribute_t *attr)
{
    (void)bridge_id;
    (void)attr;
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_bridge_attribute(
        sai_object_id_t bridge_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    uint32_t i;
    if (NOSAIC_OID_TYPE(bridge_id) != SAI_OBJECT_TYPE_BRIDGE) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_BRIDGE_ATTR_TYPE:
            attr_list[i].value.s32 = SAI_BRIDGE_TYPE_1Q;
            break;
        case SAI_BRIDGE_ATTR_PORT_LIST: {
            /* Every claimed port's bridge port, same bitmap sai_switch.c
             * already tracks for SAI_SWITCH_ATTR_PORT_LIST. */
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
                    NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE_PORT, 0, p);
            }
            attr_list[i].value.objlist.count = actual;
            break;
        }
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* SAI_BRIDGE_PORT_ATTR_ADMIN_STATE, per bcm port. Bridge-port state only:
 * it must NOT disable the physical port. It used to call
 * bcm_port_enable_set, and orchagent sets it false just before removing a
 * VLAN member's bridge port, so removing a port from a VLAN took its link
 * down (2026-12-11). The bridge port is removed right after, taking the
 * port out of every VLAN, so nothing in hardware is needed in between. */
#define NOSAIC_BP_MAX_PORT 256
static unsigned char g_bp_admin[NOSAIC_BP_MAX_PORT + NOSAIC_MAX_LAG];
static unsigned char g_bp_exists[NOSAIC_BP_MAX_PORT + NOSAIC_MAX_LAG];

/* Slot in the tables above for an endpoint, or -1. */
static int bp_slot(int ep)
{
    if (NOSAIC_EP_IS_LAG(ep)) {
        int idx = NOSAIC_EP_LAG_IDX(ep);
        return idx < NOSAIC_MAX_LAG ? NOSAIC_BP_MAX_PORT + idx : -1;
    }
    return (ep >= 0 && ep < NOSAIC_BP_MAX_PORT) ? ep : -1;
}

int nosaic_bridge_port_exists(int ep)
{
    int s = bp_slot(ep);
    return s >= 0 && g_bp_exists[s];
}

static sai_status_t nosaic_create_bridge_port(
        sai_object_id_t *bridge_port_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    int have_type = 0, have_port = 0, admin = 0; /* SAI default: false */
    sai_bridge_port_type_t type = SAI_BRIDGE_PORT_TYPE_PORT;
    bcm_port_t port = 0;

    (void)switch_id;
    if (bridge_port_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_BRIDGE_PORT_ATTR_TYPE:
            type = (sai_bridge_port_type_t)attr_list[i].value.s32;
            have_type = 1;
            break;
        case SAI_BRIDGE_PORT_ATTR_PORT_ID:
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
        case SAI_BRIDGE_PORT_ATTR_ADMIN_STATE:
            admin = attr_list[i].value.booldata ? 1 : 0;
            break;
        default:
            break;
        }
    }
    if (!have_type || type != SAI_BRIDGE_PORT_TYPE_PORT) {
        /* SUB_PORT/1D_ROUTER/TUNNEL/... : not yet -- see file header. */
        return SAI_STATUS_NOT_SUPPORTED;
    }
    if (!have_port) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (!NOSAIC_EP_IS_LAG(port) &&
        !BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, port)) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }

    if (bp_slot(port) >= 0) {
        g_bp_admin[bp_slot(port)] = (unsigned char)admin;
        g_bp_exists[bp_slot(port)] = 1;
    }
    *bridge_port_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE_PORT, 0, port);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_bridge_port(
        sai_object_id_t bridge_port_id)
{
    if (NOSAIC_OID_TYPE(bridge_port_id) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    /* Otherwise a 1:1 wrapper around the real port, nothing to release
     * (see file header). */
    {
        int s = bp_slot((int)NOSAIC_OID_HANDLE(bridge_port_id));
        if (s >= 0) {
            g_bp_exists[s] = 0;
            g_bp_admin[s] = 0;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_bridge_port_attribute(
        sai_object_id_t bridge_port_id,
        const sai_attribute_t *attr)
{
    bcm_port_t port;
    if (NOSAIC_OID_TYPE(bridge_port_id) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    port = (bcm_port_t)NOSAIC_OID_HANDLE(bridge_port_id);

    switch (attr->id) {
    case SAI_BRIDGE_PORT_ATTR_ADMIN_STATE:
        if (bp_slot(port) < 0) {
            return SAI_STATUS_INVALID_OBJECT_ID;
        }
        g_bp_admin[bp_slot(port)] = attr->value.booldata ? 1 : 0;
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_bridge_port_attribute(
        sai_object_id_t bridge_port_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_port_t port;
    uint32_t i;
    if (NOSAIC_OID_TYPE(bridge_port_id) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    port = (bcm_port_t)NOSAIC_OID_HANDLE(bridge_port_id);

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_BRIDGE_PORT_ATTR_TYPE:
            attr_list[i].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            break;
        case SAI_BRIDGE_PORT_ATTR_PORT_ID:
            attr_list[i].value.oid = NOSAIC_EP_IS_LAG(port)
                ? nosaic_lag_oid(port)
                : NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, port);
            break;
        case SAI_BRIDGE_PORT_ATTR_BRIDGE_ID:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE, 0, 1);
            break;
        case SAI_BRIDGE_PORT_ATTR_ADMIN_STATE:
            attr_list[i].value.booldata =
                (bp_slot(port) >= 0 && g_bp_admin[bp_slot(port)]);
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_bridge(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_bridge_api_t nosaic_bridge_api = {
    .create_bridge                  = nosaic_create_bridge,
    .remove_bridge                  = nosaic_remove_bridge,
    .set_bridge_attribute           = nosaic_set_bridge_attribute,
    .get_bridge_attribute           = nosaic_get_bridge_attribute,
    .get_bridge_stats                = (sai_get_bridge_stats_fn)nosaic_not_implemented_bridge,
    .get_bridge_stats_ext             = (sai_get_bridge_stats_ext_fn)nosaic_not_implemented_bridge,
    .clear_bridge_stats               = (sai_clear_bridge_stats_fn)nosaic_not_implemented_bridge,
    .create_bridge_port             = nosaic_create_bridge_port,
    .remove_bridge_port             = nosaic_remove_bridge_port,
    .set_bridge_port_attribute      = nosaic_set_bridge_port_attribute,
    .get_bridge_port_attribute      = nosaic_get_bridge_port_attribute,
    .get_bridge_port_stats           = (sai_get_bridge_port_stats_fn)nosaic_not_implemented_bridge,
    .get_bridge_port_stats_ext        = (sai_get_bridge_port_stats_ext_fn)nosaic_not_implemented_bridge,
    .clear_bridge_port_stats          = (sai_clear_bridge_port_stats_fn)nosaic_not_implemented_bridge,
};
