/* sai_virtual_router_api_t: a vrf id allocator, nothing more.
 *
 * bcm_vrf_t (OpenBCM's VRF type, see bcm/types.h) is just a plain int
 * tag -- there is no bcm_vrf_create()/destroy() in this SDK, because a
 * VRF on this chip isn't a hardware object of its own; it's a field
 * (l3a_vrf) carried directly by bcm_l3_intf_t/bcm_l3_host_t/
 * bcm_l3_route_t entries (see sai_router_interface.c/sai_neighbor.c/
 * sai_route.c). So create/remove_virtual_router here is pure id
 * bookkeeping: hand out the next unused small int, starting at 1 (0 is
 * BCM_L3_VRF_DEFAULT, exposed as the implicit default VR via
 * SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID in sai_switch.c, same
 * pattern as SAI_API_BRIDGE's implicit default bridge).
 *
 * Scope limit: ADMIN_V4_STATE/ADMIN_V6_STATE are real SAI concepts but
 * have no dedicated per-VRF knob in this SDK's l3 API -- accepted and
 * stored (so get_virtual_router_attribute round-trips them) but with no
 * hardware effect of their own at this layer.
 *
 * SRC_MAC_ADDRESS is different: real SAI has
 * SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS default from
 * SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS (which in turn defaults from
 * SAI_SWITCH_ATTR_SRC_MAC_ADDRESS, not implemented in this scaffold --
 * see sai_router_interface.c), and it matters for real: OpenBCM's
 * bcm_l3_intf_create() hard-rejects an all-zero l3a_mac_addr with
 * BCM_E_PARAM (found the hard way -- see README.md). So a freshly
 * created VRF with no explicit SRC_MAC_ADDRESS gets a fixed non-zero
 * placeholder here (NOSAIC_DEFAULT_SRC_MAC below) instead of all-zero,
 * purely so router interfaces created under it have something valid to
 * inherit by default.
 */
#include "sai_nosaic_internal.h"

#include <string.h>

/* VRF 0 is the implicit default and never allocated/freed here -- only
 * 1..NOSAIC_MAX_VRF-1 are up for grabs. Plenty for Phase 3 testing; this
 * chip's real VRF field is wider, but nothing yet needs more than a
 * handful. */
#define NOSAIC_MAX_VRF 16

/* See file header: a placeholder so bcm_l3_intf_create() always has a
 * non-zero MAC to fall back to. Locally-administered (the 0x02 high
 * bit), otherwise arbitrary. */
static const sai_mac_t NOSAIC_DEFAULT_SRC_MAC = {0x02, 0x00, 0x00, 0x4e, 0x53, 0x00};

typedef struct {
    int allocated;
    bool admin_v4;
    bool admin_v6;
    sai_mac_t src_mac;
} nosaic_vrf_state_t;

static nosaic_vrf_state_t g_vrf[NOSAIC_MAX_VRF];

static sai_status_t nosaic_create_virtual_router(
        sai_object_id_t *virtual_router_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    int vrf;
    uint32_t i;
    (void)switch_id;
    if (virtual_router_id == NULL) {
        return SAI_STATUS_FAILURE;
    }
    for (vrf = 1; vrf < NOSAIC_MAX_VRF; vrf++) {
        if (!g_vrf[vrf].allocated) {
            break;
        }
    }
    if (vrf == NOSAIC_MAX_VRF) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    g_vrf[vrf].allocated = 1;
    g_vrf[vrf].admin_v4 = true;
    g_vrf[vrf].admin_v6 = true;
    memcpy(g_vrf[vrf].src_mac, NOSAIC_DEFAULT_SRC_MAC, sizeof(g_vrf[vrf].src_mac));

    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V4_STATE:
            g_vrf[vrf].admin_v4 = attr_list[i].value.booldata;
            break;
        case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V6_STATE:
            g_vrf[vrf].admin_v6 = attr_list[i].value.booldata;
            break;
        case SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS:
            memcpy(g_vrf[vrf].src_mac, attr_list[i].value.mac, sizeof(sai_mac_t));
            break;
        default:
            break;
        }
    }

    *virtual_router_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, 0, vrf);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_virtual_router(
        sai_object_id_t virtual_router_id)
{
    int vrf;
    if (NOSAIC_OID_TYPE(virtual_router_id) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    vrf = (int)NOSAIC_OID_HANDLE(virtual_router_id);
    if (vrf <= 0 || vrf >= NOSAIC_MAX_VRF || !g_vrf[vrf].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    /* Caller is responsible for having already torn down every router
     * interface/route/neighbor that referenced this vrf -- same
     * contract real vendor SAI implementations expect (remove fails
     * with SAI_STATUS_OBJECT_IN_USE on most vendors; we don't track
     * referrers to enforce that here, just free the id). */
    g_vrf[vrf].allocated = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_virtual_router_attribute(
        sai_object_id_t virtual_router_id,
        const sai_attribute_t *attr)
{
    int vrf;
    if (NOSAIC_OID_TYPE(virtual_router_id) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    vrf = (int)NOSAIC_OID_HANDLE(virtual_router_id);
    if (vrf < 0 || vrf >= NOSAIC_MAX_VRF || !g_vrf[vrf].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    switch (attr->id) {
    case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V4_STATE:
        g_vrf[vrf].admin_v4 = attr->value.booldata;
        return SAI_STATUS_SUCCESS;
    case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V6_STATE:
        g_vrf[vrf].admin_v6 = attr->value.booldata;
        return SAI_STATUS_SUCCESS;
    case SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS:
        memcpy(g_vrf[vrf].src_mac, attr->value.mac, sizeof(sai_mac_t));
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

static sai_status_t nosaic_get_virtual_router_attribute(
        sai_object_id_t virtual_router_id,
        uint32_t attr_count,
        sai_attribute_t *attr_list)
{
    int vrf;
    uint32_t i;
    if (NOSAIC_OID_TYPE(virtual_router_id) != SAI_OBJECT_TYPE_VIRTUAL_ROUTER) {
        return SAI_STATUS_INVALID_OBJECT_TYPE;
    }
    vrf = (int)NOSAIC_OID_HANDLE(virtual_router_id);
    if (vrf < 0 || vrf >= NOSAIC_MAX_VRF || !g_vrf[vrf].allocated) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V4_STATE:
            attr_list[i].value.booldata = g_vrf[vrf].admin_v4;
            break;
        case SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V6_STATE:
            attr_list[i].value.booldata = g_vrf[vrf].admin_v6;
            break;
        case SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS:
            memcpy(attr_list[i].value.mac, g_vrf[vrf].src_mac, sizeof(sai_mac_t));
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* vrf 0 (BCM_L3_VRF_DEFAULT) is always "allocated" -- the implicit
 * default every switch has, same as sai_bridge.c's default bridge. */
static int nosaic_vrf_module_init_done = 0;

int nosaic_vrf_is_valid(int vrf)
{
    if (!nosaic_vrf_module_init_done) {
        g_vrf[0].allocated = 1;
        g_vrf[0].admin_v4 = true;
        g_vrf[0].admin_v6 = true;
        memcpy(g_vrf[0].src_mac, NOSAIC_DEFAULT_SRC_MAC, sizeof(g_vrf[0].src_mac));
        nosaic_vrf_module_init_done = 1;
    }
    return (vrf >= 0 && vrf < NOSAIC_MAX_VRF && g_vrf[vrf].allocated);
}

void nosaic_vrf_get_src_mac(int vrf, sai_mac_t mac_out)
{
    (void)nosaic_vrf_is_valid(vrf); /* ensures the lazy init above ran */
    if (vrf < 0 || vrf >= NOSAIC_MAX_VRF || !g_vrf[vrf].allocated) {
        memcpy(mac_out, NOSAIC_DEFAULT_SRC_MAC, sizeof(sai_mac_t));
        return;
    }
    memcpy(mac_out, g_vrf[vrf].src_mac, sizeof(sai_mac_t));
}

sai_virtual_router_api_t nosaic_virtual_router_api = {
    .create_virtual_router        = nosaic_create_virtual_router,
    .remove_virtual_router        = nosaic_remove_virtual_router,
    .set_virtual_router_attribute = nosaic_set_virtual_router_attribute,
    .get_virtual_router_attribute = nosaic_get_virtual_router_attribute,
};
