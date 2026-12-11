/* sai_stp_api_t: STP instances and per-(instance, bridge port) state,
 * translated directly onto OpenBCM's own Spanning Tree Group (STG)
 * module -- bcm_stg_create/destroy for the instance,
 * bcm_stg_stp_set/get for a port's state within it. This is a clean
 * 1:1 match, not a scope-narrowed scaffold like sai_hostif.c's
 * netdev side: OpenBCM's STG concept IS what SAI_OBJECT_TYPE_STP
 * models.
 *
 * SAI_STP_ATTR_BRIDGE_ID is READ_ONLY and every STP instance in this
 * scaffold answers it with the one implicit default 1Q bridge
 * (handle 1, same constant sai_bridge.c uses) -- there's only ever
 * one bridge here, same reasoning as everywhere else in this library.
 *
 * SAI_STP_ATTR_PORT_LIST and SAI_STP_PORT_ATTR_* have no "list every
 * port configured in this STG" query in OpenBCM's STG API (membership
 * there is about VLANs, not ports -- bcm_stg_stp_set/get take an
 * explicit port and don't require VLAN membership at all), so the
 * list of which bridge ports have an SAI-level STP_PORT object in a
 * given STP instance is tracked in software here, purely so
 * SAI_STP_ATTR_PORT_LIST and get_stp_port_attribute can answer it --
 * the state itself always comes back from bcm_stg_stp_get(), not a
 * shadow copy.
 *
 * No SAI_STP_ATTR is CREATE_AND_SET (the whole sai_stp_attr_t enum is
 * READ_ONLY), so set_stp_attribute always declines.
 *
 * create_stp_ports/remove_stp_ports (the bulk variants) aren't wired
 * up -- not in VendorSai's required symbol set (see sai_entry.c's
 * file header) and nothing here exercises them yet.
 */
#include "sai_nosaic_internal.h"

#include <bcm/stg.h>
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>

/* ---- stp_port: software bookkeeping of which (stg, port) pairs exist ---- */

#define NOSAIC_MAX_STP_PORT 128

typedef struct {
    int allocated;
    bcm_stg_t stg;
    sai_object_id_t bridge_port_id; /* SAI_OBJECT_TYPE_BRIDGE_PORT oid */
    bcm_port_t port;
} nosaic_stp_port_state_t;

static nosaic_stp_port_state_t g_stp_port[NOSAIC_MAX_STP_PORT];

static sai_status_t nosaic_bcm_stg_state_to_sai(int bcm_state, sai_stp_port_state_t *out)
{
    switch (bcm_state) {
    case BCM_STG_STP_BLOCK:
    case BCM_STG_STP_DISABLE:
    case BCM_STG_STP_LISTEN:
        *out = SAI_STP_PORT_STATE_BLOCKING;
        return SAI_STATUS_SUCCESS;
    case BCM_STG_STP_LEARN:
        *out = SAI_STP_PORT_STATE_LEARNING;
        return SAI_STATUS_SUCCESS;
    case BCM_STG_STP_FORWARD:
        *out = SAI_STP_PORT_STATE_FORWARDING;
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_FAILURE;
    }
}

static int nosaic_sai_stp_state_to_bcm(sai_stp_port_state_t state)
{
    switch (state) {
    case SAI_STP_PORT_STATE_BLOCKING:
        return BCM_STG_STP_BLOCK;
    case SAI_STP_PORT_STATE_LEARNING:
        return BCM_STG_STP_LEARN;
    case SAI_STP_PORT_STATE_FORWARDING:
        return BCM_STG_STP_FORWARD;
    default:
        return BCM_STG_STP_BLOCK;
    }
}

/* ---- stp: a real bcm_stg_t, handle == the stg id bcm_stg_create() hands back ---- */

static sai_status_t nosaic_create_stp(
        sai_object_id_t *stp_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    bcm_stg_t stg;
    int rv;
    (void)switch_id;
    (void)attr_count;
    (void)attr_list; /* every sai_stp_attr_t is READ_ONLY -- nothing to take at create */
    if (stp_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    rv = bcm_stg_create(g_nosaic_switch.bcm_unit, &stg);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_stg_create failed rv=%d (%s)\n", rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    *stp_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_STP, 0, stg);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_stp(
        sai_object_id_t stp_id)
{
    bcm_stg_t stg;
    int rv;
    int i;
    if (NOSAIC_OID_TYPE(stp_id) != SAI_OBJECT_TYPE_STP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    stg = (bcm_stg_t)NOSAIC_OID_HANDLE(stp_id);
    /* Caller's responsibility to have removed every stp_port in this
     * instance first -- same contract as sai_virtual_router.c's
     * remove_virtual_router. */
    for (i = 0; i < NOSAIC_MAX_STP_PORT; i++) {
        if (g_stp_port[i].allocated && g_stp_port[i].stg == stg) {
            return SAI_STATUS_OBJECT_IN_USE;
        }
    }
    rv = bcm_stg_destroy(g_nosaic_switch.bcm_unit, stg);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_set_stp_attribute(
        sai_object_id_t stp_id,
        const sai_attribute_t *attr)
{
    (void)stp_id;
    (void)attr;
    /* Every SAI_STP_ATTR_* is READ_ONLY. */
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_stp_attribute(
        sai_object_id_t stp_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_stg_t stg;
    uint32_t i;
    if (NOSAIC_OID_TYPE(stp_id) != SAI_OBJECT_TYPE_STP) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    stg = (bcm_stg_t)NOSAIC_OID_HANDLE(stp_id);

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_STP_ATTR_BRIDGE_ID:
            /* The one implicit default 1Q bridge -- see sai_bridge.c. */
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE, 0, 1);
            break;
        case SAI_STP_ATTR_VLAN_LIST:
            {
                bcm_vlan_t *list = NULL;
                int count = 0;
                int rv = bcm_stg_vlan_list(g_nosaic_switch.bcm_unit, stg, &list, &count);
                if (BCM_FAILURE(rv)) {
                    return nosaic_bcm_rv_to_sai(rv);
                }
                if ((uint32_t)count > attr_list[i].value.vlanlist.count) {
                    attr_list[i].value.vlanlist.count = (uint32_t)count;
                    bcm_stg_vlan_list_destroy(g_nosaic_switch.bcm_unit, list, count);
                    return SAI_STATUS_BUFFER_OVERFLOW;
                }
                {
                    int j;
                    for (j = 0; j < count; j++) {
                        attr_list[i].value.vlanlist.list[j] = (sai_vlan_id_t)list[j];
                    }
                }
                attr_list[i].value.vlanlist.count = (uint32_t)count;
                bcm_stg_vlan_list_destroy(g_nosaic_switch.bcm_unit, list, count);
            }
            break;
        case SAI_STP_ATTR_PORT_LIST:
            {
                uint32_t found = 0;
                int j;
                for (j = 0; j < NOSAIC_MAX_STP_PORT; j++) {
                    if (!g_stp_port[j].allocated || g_stp_port[j].stg != stg) {
                        continue;
                    }
                    if (found >= attr_list[i].value.objlist.count) {
                        found++;
                        continue;
                    }
                    attr_list[i].value.objlist.list[found] =
                        NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_STP_PORT, 0, (uint32_t)j);
                    found++;
                }
                if (found > attr_list[i].value.objlist.count) {
                    attr_list[i].value.objlist.count = found;
                    return SAI_STATUS_BUFFER_OVERFLOW;
                }
                attr_list[i].value.objlist.count = found;
            }
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* ---- stp_port ---- */

static sai_status_t nosaic_create_stp_port(
        sai_object_id_t *stp_port_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    int have_stp = 0, have_bridge_port = 0, have_state = 0;
    bcm_stg_t stg = 0;
    sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;
    bcm_port_t port = 0;
    sai_stp_port_state_t state = SAI_STP_PORT_STATE_BLOCKING;
    int rv;

    (void)switch_id;
    if (stp_port_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (idx = 0; idx < NOSAIC_MAX_STP_PORT; idx++) {
        if (!g_stp_port[idx].allocated) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_STP_PORT) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_STP_PORT_ATTR_STP:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_STP) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            stg = (bcm_stg_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_stp = 1;
            break;
        case SAI_STP_PORT_ATTR_BRIDGE_PORT:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            bridge_port_id = attr_list[i].value.oid;
            /* Bridge port handle is a 1:1 wrapper of the real bcm port
             * number -- see sai_bridge.c's file header. */
            port = (bcm_port_t)NOSAIC_OID_HANDLE(bridge_port_id);
            have_bridge_port = 1;
            break;
        case SAI_STP_PORT_ATTR_STATE:
            state = (sai_stp_port_state_t)attr_list[i].value.s32;
            have_state = 1;
            break;
        default:
            break;
        }
    }
    if (!have_stp || !have_bridge_port || !have_state) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    rv = bcm_stg_stp_set(g_nosaic_switch.bcm_unit, stg, port,
                          nosaic_sai_stp_state_to_bcm(state));
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_stg_stp_set(stg=%d, port=%d) failed rv=%d (%s)\n",
               stg, port, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }

    g_stp_port[idx].allocated = 1;
    g_stp_port[idx].stg = stg;
    g_stp_port[idx].bridge_port_id = bridge_port_id;
    g_stp_port[idx].port = port;

    *stp_port_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_STP_PORT, 0, (uint32_t)idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_stp_port(
        sai_object_id_t stp_port_id)
{
    int idx;
    int rv;
    if (NOSAIC_OID_TYPE(stp_port_id) != SAI_OBJECT_TYPE_STP_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(stp_port_id);
    if (idx < 0 || idx >= NOSAIC_MAX_STP_PORT || !g_stp_port[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    /* No explicit "unset" in OpenBCM's STG API -- restoring FORWARD is
     * this scaffold's choice of a safe default so removing the
     * SAI-level object doesn't leave a port stuck blocking in this
     * STG with nothing left to change it back. */
    rv = bcm_stg_stp_set(g_nosaic_switch.bcm_unit, g_stp_port[idx].stg,
                          g_stp_port[idx].port, BCM_STG_STP_FORWARD);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }
    g_stp_port[idx].allocated = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_stp_port_attribute(
        sai_object_id_t stp_port_id,
        const sai_attribute_t *attr)
{
    int idx;
    int rv;
    if (NOSAIC_OID_TYPE(stp_port_id) != SAI_OBJECT_TYPE_STP_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(stp_port_id);
    if (idx < 0 || idx >= NOSAIC_MAX_STP_PORT || !g_stp_port[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (attr->id != SAI_STP_PORT_ATTR_STATE) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    rv = bcm_stg_stp_set(g_nosaic_switch.bcm_unit, g_stp_port[idx].stg,
                          g_stp_port[idx].port,
                          nosaic_sai_stp_state_to_bcm((sai_stp_port_state_t)attr->value.s32));
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_get_stp_port_attribute(
        sai_object_id_t stp_port_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int idx;
    uint32_t i;
    int rv;
    int bcm_state;
    sai_stp_port_state_t sai_state = SAI_STP_PORT_STATE_BLOCKING;
    int state_fetched = 0;

    if (NOSAIC_OID_TYPE(stp_port_id) != SAI_OBJECT_TYPE_STP_PORT) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    idx = (int)NOSAIC_OID_HANDLE(stp_port_id);
    if (idx < 0 || idx >= NOSAIC_MAX_STP_PORT || !g_stp_port[idx].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_STP_PORT_ATTR_STP:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_STP, 0, g_stp_port[idx].stg);
            break;
        case SAI_STP_PORT_ATTR_BRIDGE_PORT:
            attr_list[i].value.oid = g_stp_port[idx].bridge_port_id;
            break;
        case SAI_STP_PORT_ATTR_STATE:
            if (!state_fetched) {
                rv = bcm_stg_stp_get(g_nosaic_switch.bcm_unit, g_stp_port[idx].stg,
                                      g_stp_port[idx].port, &bcm_state);
                if (BCM_FAILURE(rv)) {
                    return nosaic_bcm_rv_to_sai(rv);
                }
                rv = nosaic_bcm_stg_state_to_sai(bcm_state, &sai_state);
                if (rv != SAI_STATUS_SUCCESS) {
                    return rv;
                }
                state_fetched = 1;
            }
            attr_list[i].value.s32 = sai_state;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_stp(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_stp_api_t nosaic_stp_api = {
    .create_stp             = nosaic_create_stp,
    .remove_stp             = nosaic_remove_stp,
    .set_stp_attribute      = nosaic_set_stp_attribute,
    .get_stp_attribute      = nosaic_get_stp_attribute,
    .create_stp_port        = nosaic_create_stp_port,
    .remove_stp_port        = nosaic_remove_stp_port,
    .set_stp_port_attribute = nosaic_set_stp_port_attribute,
    .get_stp_port_attribute = nosaic_get_stp_port_attribute,
    .create_stp_ports        = (sai_bulk_object_create_fn)nosaic_not_implemented_stp,
    .remove_stp_ports        = (sai_bulk_object_remove_fn)nosaic_not_implemented_stp,
};
