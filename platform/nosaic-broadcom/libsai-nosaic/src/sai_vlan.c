/* sai_vlan_api_t: create/remove a VLAN and add/remove a bridge port as a
 * member, against the real chip's VLAN table (bcm_vlan_create/destroy,
 * bcm_vlan_port_add/remove).
 *
 * SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID takes a real SAI_OBJECT_TYPE_
 * BRIDGE_PORT object id (sai_bridge.c), as real SAI expects -- only
 * SAI_BRIDGE_PORT_TYPE_PORT ones, same default-1Q-only scope sai_bridge.c
 * itself is limited to. Since sai_bridge.c's bridge port oid is a 1:1
 * wrapper carrying the real bcm port number in the same handle position
 * sai_port.c's PORT oid does, recovering the port here needs no lookup
 * table either way.
 *
 * VLAN member object id encoding (ours, like sai_nosaic_internal.h's
 * switch/port encoding): bits 16-31 of the 48-bit handle are the vlan id,
 * bits 0-15 are the bridge port's endpoint (a bcm port number, or a LAG
 * -- sai_nosaic_internal.h) -- enough to recover both ends of the
 * membership for remove_vlan_member without a separate lookup table.
 *
 * A LAG member of a VLAN is not a port bitmap here: sai_lag.c records it
 * and puts every member port of the LAG in the VLAN, including ports that
 * join later.
 */
#include "sai_nosaic_internal.h"

#include <bcm/vlan.h>
#include <bcm/error.h>

#include <stdio.h>

#define NOSAIC_VLAN_MEMBER_HANDLE(vid, port) \
    ((((uint64_t)(vid)) << 16) | ((uint64_t)(port) & 0xFFFF))
#define NOSAIC_VLAN_MEMBER_VID(h)  ((bcm_vlan_t)(((h) >> 16) & 0xFFFF))
#define NOSAIC_VLAN_MEMBER_PORT(h) ((bcm_port_t)((h) & 0xFFFF))

static sai_status_t bcm_vlan_from_oid(sai_object_id_t oid, bcm_vlan_t *vid)
{
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_VLAN) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    *vid = (bcm_vlan_t)NOSAIC_OID_HANDLE(oid);
    return SAI_STATUS_SUCCESS;
}

/* VLANs created through this API (not VLAN 1, not the routed ports'
 * internal VLANs), so FDB events are only reported for VLANs orchagent
 * knows about (sai_fdb.c). */
static unsigned char g_sai_vlan[4096];

int nosaic_vlan_is_sai(bcm_vlan_t vid)
{
    return vid < 4096 && g_sai_vlan[vid];
}

static sai_status_t nosaic_create_vlan(
        sai_object_id_t *vlan_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    int have_vid = 0;
    bcm_vlan_t vid = 0;
    int rv;

    (void)switch_id;
    if (vlan_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_VLAN_ATTR_VLAN_ID) {
            have_vid = 1;
            vid = (bcm_vlan_t)attr_list[i].value.u16;
        }
    }
    if (!have_vid) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    rv = bcm_vlan_create(g_nosaic_switch.bcm_unit, vid);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: bcm_vlan_create(%d) failed rv=%d (%s)\n",
               vid, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    /* The CPU port is a (tagged) member of every VLAN, as it is of VLAN 1
     * after bcm_init and of each routed port's VLAN (sai_router_interface.c).
     * Without it, frames the L3 path sends to the CPU unrouted -- IP2ME
     * via the punt egress, glean -- fail the egress VLAN membership
     * check and are dropped: an SVI answered ARP (FP trap, no membership
     * check) but not ping (2026-12-11). Not a SAI VLAN member: the member
     * list only reports front-panel ports. */
    {
        bcm_pbmp_t pbm, upbm;
        BCM_PBMP_CLEAR(pbm);
        BCM_PBMP_CLEAR(upbm);
        BCM_PBMP_PORT_ADD(pbm, 0 /* CPU */);
        rv = bcm_vlan_port_add(g_nosaic_switch.bcm_unit, vid, pbm, upbm);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: vlan %d: adding the CPU port failed rv=%d (%s)\n",
                   vid, rv, bcm_errmsg(rv));
            fflush(stdout);
        }
    }
    if (vid < 4096) {
        g_sai_vlan[vid] = 1;
    }
    *vlan_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 0, vid);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_vlan(
        sai_object_id_t vlan_id)
{
    bcm_vlan_t vid;
    int rv;
    sai_status_t status = bcm_vlan_from_oid(vlan_id, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    rv = bcm_vlan_destroy(g_nosaic_switch.bcm_unit, vid);
    if (BCM_SUCCESS(rv) && vid < 4096) {
        g_sai_vlan[vid] = 0;
    }
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_set_vlan_attribute(
        sai_object_id_t vlan_id,
        const sai_attribute_t *attr)
{
    bcm_vlan_t vid;
    sai_status_t status = bcm_vlan_from_oid(vlan_id, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    (void)attr;
    /* SAI_VLAN_ATTR_VLAN_ID is CREATE_ONLY -- nothing else implemented
     * yet accepts a set. */
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_vlan_attribute(
        sai_object_id_t vlan_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    bcm_vlan_t vid;
    uint32_t i;
    sai_status_t status = bcm_vlan_from_oid(vlan_id, &vid);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_VLAN_ATTR_VLAN_ID:
            attr_list[i].value.u16 = (uint16_t)vid;
            break;
        case SAI_VLAN_ATTR_MEMBER_LIST: {
            /* Real hardware membership (VLAN 1 comes pre-populated by
             * bcm_init(); orchagent's PortsOrch reads it to strip the
             * defaults). Front-panel ports only -- the CPU port has no
             * bridge port object. */
            bcm_pbmp_t pbmp, ubmp, fp;
            bcm_port_t p;
            uint32_t n = 0;
            int rv = bcm_vlan_port_get(g_nosaic_switch.bcm_unit, vid, &pbmp, &ubmp);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            int k;
            BCM_PBMP_ASSIGN(fp, pbmp);
            BCM_PBMP_AND(fp, g_nosaic_switch.front_panel_ports);
            /* A LAG's member ports are listed as the LAG's one member. */
            BCM_PBMP_ITER(g_nosaic_switch.front_panel_ports, p) {
                if (nosaic_lag_port_is_member(p)) {
                    BCM_PBMP_PORT_REMOVE(fp, p);
                }
            }
            BCM_PBMP_ITER(fp, p) {
                n++;
            }
            for (k = 0; k < NOSAIC_MAX_LAG; k++) {
                if (nosaic_lag_vlan_untagged(NOSAIC_EP_LAG_BIT | k, vid) >= 0) {
                    n++;
                }
            }
            if (attr_list[i].value.objlist.count < n) {
                attr_list[i].value.objlist.count = n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            n = 0;
            BCM_PBMP_ITER(fp, p) {
                attr_list[i].value.objlist.list[n++] = NOSAIC_OID_MAKE(
                        SAI_OBJECT_TYPE_VLAN_MEMBER, 0,
                        NOSAIC_VLAN_MEMBER_HANDLE(vid, p));
            }
            for (k = 0; k < NOSAIC_MAX_LAG; k++) {
                if (nosaic_lag_vlan_untagged(NOSAIC_EP_LAG_BIT | k, vid) >= 0) {
                    attr_list[i].value.objlist.list[n++] = NOSAIC_OID_MAKE(
                            SAI_OBJECT_TYPE_VLAN_MEMBER, 0,
                            NOSAIC_VLAN_MEMBER_HANDLE(vid, NOSAIC_EP_LAG_BIT | k));
                }
            }
            attr_list[i].value.objlist.count = n;
            break;
        }
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_get_vlan_member_attribute(
        sai_object_id_t vlan_member_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    uint64_t h;
    bcm_vlan_t vid;
    bcm_port_t port;
    uint32_t i;
    if (NOSAIC_OID_TYPE(vlan_member_id) != SAI_OBJECT_TYPE_VLAN_MEMBER) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    h = NOSAIC_OID_HANDLE(vlan_member_id);
    vid = NOSAIC_VLAN_MEMBER_VID(h);
    port = NOSAIC_VLAN_MEMBER_PORT(h);
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_VLAN_MEMBER_ATTR_VLAN_ID:
            attr_list[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN, 0, vid);
            break;
        case SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID:
            attr_list[i].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_BRIDGE_PORT, 0, port);
            break;
        case SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE: {
            bcm_pbmp_t pbmp, ubmp;
            int rv;
            if (NOSAIC_EP_IS_LAG(port)) {
                int u = nosaic_lag_vlan_untagged(port, vid);
                if (u < 0) {
                    return SAI_STATUS_INVALID_OBJECT_ID;
                }
                attr_list[i].value.s32 = u ? SAI_VLAN_TAGGING_MODE_UNTAGGED
                                           : SAI_VLAN_TAGGING_MODE_TAGGED;
                break;
            }
            rv = bcm_vlan_port_get(g_nosaic_switch.bcm_unit, vid, &pbmp, &ubmp);
            if (BCM_FAILURE(rv)) {
                return nosaic_bcm_rv_to_sai(rv);
            }
            attr_list[i].value.s32 = BCM_PBMP_MEMBER(ubmp, port)
                ? SAI_VLAN_TAGGING_MODE_UNTAGGED : SAI_VLAN_TAGGING_MODE_TAGGED;
            break;
        }
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_vlan_member(
        sai_object_id_t *vlan_member_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    uint32_t i;
    int have_vlan = 0, have_port = 0;
    bcm_vlan_t vid = 0;
    bcm_port_t port = 0;
    sai_vlan_tagging_mode_t mode = SAI_VLAN_TAGGING_MODE_UNTAGGED;
    bcm_pbmp_t pbmp, ubmp;
    int rv;

    (void)switch_id;
    if (vlan_member_id == NULL || !g_nosaic_switch.attached) {
        return SAI_STATUS_FAILURE;
    }

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_VLAN_MEMBER_ATTR_VLAN_ID:
            if (bcm_vlan_from_oid(attr_list[i].value.oid, &vid) !=
                SAI_STATUS_SUCCESS) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            have_vlan = 1;
            break;
        case SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID:
            if (NOSAIC_OID_TYPE(attr_list[i].value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT) {
                return SAI_STATUS_INVALID_ATTR_VALUE_0 + i;
            }
            port = (bcm_port_t)NOSAIC_OID_HANDLE(attr_list[i].value.oid);
            have_port = 1;
            break;
        case SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE:
            mode = (sai_vlan_tagging_mode_t)attr_list[i].value.s32;
            break;
        default:
            break;
        }
    }
    if (!have_vlan || !have_port) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    if (NOSAIC_EP_IS_LAG(port)) {
        /* A LAG bridge port: every member, now and as they join. */
        rv = nosaic_lag_vlan_add(port, vid, mode == SAI_VLAN_TAGGING_MODE_UNTAGGED);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
        *vlan_member_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN_MEMBER, 0,
                                           NOSAIC_VLAN_MEMBER_HANDLE(vid, port));
        return SAI_STATUS_SUCCESS;
    }

    BCM_PBMP_CLEAR(pbmp);
    BCM_PBMP_CLEAR(ubmp);
    BCM_PBMP_PORT_ADD(pbmp, port);
    if (mode == SAI_VLAN_TAGGING_MODE_UNTAGGED) {
        BCM_PBMP_PORT_ADD(ubmp, port);
    }

    rv = bcm_vlan_port_add(g_nosaic_switch.bcm_unit, vid, pbmp, ubmp);
    if (BCM_FAILURE(rv)) {
        return nosaic_bcm_rv_to_sai(rv);
    }

    *vlan_member_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VLAN_MEMBER, 0,
                                       NOSAIC_VLAN_MEMBER_HANDLE(vid, port));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_vlan_member(
        sai_object_id_t vlan_member_id)
{
    bcm_vlan_t vid;
    bcm_port_t port;
    bcm_pbmp_t pbmp;
    int rv;

    if (NOSAIC_OID_TYPE(vlan_member_id) != SAI_OBJECT_TYPE_VLAN_MEMBER) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    vid = NOSAIC_VLAN_MEMBER_VID(NOSAIC_OID_HANDLE(vlan_member_id));
    port = NOSAIC_VLAN_MEMBER_PORT(NOSAIC_OID_HANDLE(vlan_member_id));
    if (NOSAIC_EP_IS_LAG(port)) {
        return nosaic_bcm_rv_to_sai(nosaic_lag_vlan_remove(port, vid));
    }

    BCM_PBMP_CLEAR(pbmp);
    BCM_PBMP_PORT_ADD(pbmp, port);
    rv = bcm_vlan_port_remove(g_nosaic_switch.bcm_unit, vid, pbmp);
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t nosaic_not_implemented_vlan(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_vlan_api_t nosaic_vlan_api = {
    .create_vlan                  = nosaic_create_vlan,
    .remove_vlan                  = nosaic_remove_vlan,
    .set_vlan_attribute           = nosaic_set_vlan_attribute,
    .get_vlan_attribute           = nosaic_get_vlan_attribute,
    .create_vlan_member           = nosaic_create_vlan_member,
    .remove_vlan_member           = nosaic_remove_vlan_member,
    .set_vlan_member_attribute    = (sai_set_vlan_member_attribute_fn)nosaic_not_implemented_vlan,
    .get_vlan_member_attribute    = nosaic_get_vlan_member_attribute,
    .create_vlan_members          = (sai_bulk_object_create_fn)nosaic_not_implemented_vlan,
    .remove_vlan_members          = (sai_bulk_object_remove_fn)nosaic_not_implemented_vlan,
    .get_vlan_stats                = (sai_get_vlan_stats_fn)nosaic_not_implemented_vlan,
    .get_vlan_stats_ext             = (sai_get_vlan_stats_ext_fn)nosaic_not_implemented_vlan,
    .clear_vlan_stats               = (sai_clear_vlan_stats_fn)nosaic_not_implemented_vlan,
};
