/* The global SAI entry points syncd's VendorSai links against
 * unconditionally (see sonic-sairedis/syncd/VendorSai.cpp's sai_global_apis_t
 * initializer): api_initialize, api_query, api_uninitialize, log_set,
 * object_type_get_availability, object_type_query, query_api_version,
 * query_attribute_capability, query_attribute_enum_values_capability,
 * query_stats_capability, switch_id_query. Everything else in that struct
 * is behind an #ifdef and left unlinked.
 *
 * sai_api_query itself dispatches to the per-category method tables this
 * library implements -- SWITCH, PORT, VLAN, FDB, BRIDGE, VIRTUAL_ROUTER,
 * ROUTER_INTERFACE, NEIGHBOR, NEXT_HOP, NEXT_HOP_GROUP, ROUTE, HOSTIF, STP so far. Every other
 * category returns SAI_STATUS_NOT_IMPLEMENTED, which
 * VendorSai::apiInitialize logs as a notice and tolerates rather than
 * failing outright (confirmed by reading that function before writing
 * this).
 */
#include "sai_nosaic_internal.h"

#include <string.h>

nosaic_switch_state_t g_nosaic_switch = {0};
int g_nosaic_api_initialized = 0;
sai_service_method_table_t g_nosaic_services;

sai_status_t sai_api_initialize(
        uint64_t flags,
        const sai_service_method_table_t *services)
{
    if (g_nosaic_api_initialized) {
        return SAI_STATUS_FAILURE;
    }
    if (services == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    memcpy(&g_nosaic_services, services, sizeof(g_nosaic_services));
    memset(&g_nosaic_switch, 0, sizeof(g_nosaic_switch));
    g_nosaic_switch.bcm_unit = 0;
    g_nosaic_api_initialized = 1;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_api_uninitialize(void)
{
    if (!g_nosaic_api_initialized) {
        return SAI_STATUS_FAILURE;
    }
    g_nosaic_api_initialized = 0;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_api_query(
        sai_api_t api,
        void **api_method_table)
{
    if (!g_nosaic_api_initialized || api_method_table == NULL) {
        return SAI_STATUS_FAILURE;
    }

    switch (api) {
    case SAI_API_SWITCH:
        *api_method_table = &nosaic_switch_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_PORT:
        *api_method_table = &nosaic_port_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_VLAN:
        *api_method_table = &nosaic_vlan_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_FDB:
        *api_method_table = &nosaic_fdb_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_BRIDGE:
        *api_method_table = &nosaic_bridge_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_VIRTUAL_ROUTER:
        *api_method_table = &nosaic_virtual_router_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_ROUTER_INTERFACE:
        *api_method_table = &nosaic_router_interface_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_NEIGHBOR:
        *api_method_table = &nosaic_neighbor_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_NEXT_HOP:
        *api_method_table = &nosaic_next_hop_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_NEXT_HOP_GROUP:
        *api_method_table = &nosaic_next_hop_group_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_ROUTE:
        *api_method_table = &nosaic_route_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_HOSTIF:
        *api_method_table = &nosaic_hostif_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_STP:
        *api_method_table = &nosaic_stp_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_LAG:
        *api_method_table = &nosaic_lag_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_POLICER:
        *api_method_table = &nosaic_policer_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_ACL:
        *api_method_table = &nosaic_acl_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_QUEUE:
        *api_method_table = &nosaic_queue_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_SCHEDULER_GROUP:
        *api_method_table = &nosaic_scheduler_group_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_SCHEDULER:
        *api_method_table = &nosaic_scheduler_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_WRED:
        *api_method_table = &nosaic_wred_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_QOS_MAP:
        *api_method_table = &nosaic_qos_map_api;
        return SAI_STATUS_SUCCESS;
    case SAI_API_BUFFER:
        *api_method_table = &nosaic_buffer_api;
        return SAI_STATUS_SUCCESS;
    default:
        *api_method_table = NULL;
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
}

sai_status_t sai_log_set(
        sai_api_t api,
        sai_log_level_t log_level)
{
    /* No per-API log routing yet -- every category just shares stderr via
     * whatever OpenBCM's own BSL config already does. Accepting the call
     * (rather than NOT_IMPLEMENTED) matters: VendorSai calls this during
     * normal startup and treats failure as non-fatal but noisy. */
    (void)api;
    (void)log_level;
    return SAI_STATUS_SUCCESS;
}

sai_object_type_t sai_object_type_query(
        sai_object_id_t object_id)
{
    if (object_id == SAI_NULL_OBJECT_ID) {
        return SAI_OBJECT_TYPE_NULL;
    }
    return NOSAIC_OID_TYPE(object_id);
}

sai_object_id_t sai_switch_id_query(
        sai_object_id_t object_id)
{
    if (object_id == SAI_NULL_OBJECT_ID) {
        return SAI_NULL_OBJECT_ID;
    }
    if (NOSAIC_OID_TYPE(object_id) == SAI_OBJECT_TYPE_SWITCH) {
        return object_id;
    }
    /* One switch only, index 0, for this scaffold -- every other object
     * type's own encoding carries its owning switch index in the same
     * field position, so this is correct once those types exist too. */
    return NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_SWITCH,
                            NOSAIC_OID_SWITCH_IDX(object_id),
                            g_nosaic_switch.bcm_unit);
}

sai_status_t sai_query_api_version(
        sai_api_version_t *version)
{
    if (version == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    *version = SAI_API_VERSION;
    return SAI_STATUS_SUCCESS;
}

sai_status_t sai_dbg_generate_dump(
        const char *dump_file_name)
{
    (void)dump_file_name;
    return SAI_STATUS_NOT_IMPLEMENTED;
}

sai_status_t sai_object_type_get_availability(
        sai_object_id_t switch_id,
        sai_object_type_t object_type,
        uint32_t attr_count,
        const sai_attribute_t *attr_list,
        uint64_t *count)
{
    (void)switch_id;
    (void)object_type;
    (void)attr_count;
    (void)attr_list;
    (void)count;
    return SAI_STATUS_NOT_SUPPORTED;
}

sai_status_t sai_query_attribute_capability(
        sai_object_id_t switch_id,
        sai_object_type_t object_type,
        sai_attr_id_t attr_id,
        sai_attr_capability_t *attr_capability)
{
    (void)switch_id;
    (void)object_type;
    (void)attr_id;
    if (attr_capability != NULL) {
        memset(attr_capability, 0, sizeof(*attr_capability));
    }
    return SAI_STATUS_NOT_SUPPORTED;
}

sai_status_t sai_query_attribute_enum_values_capability(
        sai_object_id_t switch_id,
        sai_object_type_t object_type,
        sai_attr_id_t attr_id,
        sai_s32_list_t *enum_values_capability)
{
    /* Hostif trap types sai_hostif.c handles. Without this orchagent's
     * copporch falls back to a fixed default list that leaves out
     * NEIGHBOR_MISS, so the glean trap (and its CPU queue) never existed. */
    static const int32_t traps[] = {
        SAI_HOSTIF_TRAP_TYPE_STP, SAI_HOSTIF_TRAP_TYPE_LACP, SAI_HOSTIF_TRAP_TYPE_LLDP,
        SAI_HOSTIF_TRAP_TYPE_UDLD, SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST,
        SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE, SAI_HOSTIF_TRAP_TYPE_DHCP,
        SAI_HOSTIF_TRAP_TYPE_IPV6_NEIGHBOR_DISCOVERY, SAI_HOSTIF_TRAP_TYPE_BGP,
        SAI_HOSTIF_TRAP_TYPE_BGPV6, SAI_HOSTIF_TRAP_TYPE_IP2ME,
        SAI_HOSTIF_TRAP_TYPE_TTL_ERROR, SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS,
    };
    uint32_t n = sizeof(traps) / sizeof(traps[0]), i;
    (void)switch_id;
    if (enum_values_capability == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (object_type == SAI_OBJECT_TYPE_HOSTIF_TRAP &&
        attr_id == SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE) {
        if (enum_values_capability->count < n || enum_values_capability->list == NULL) {
            enum_values_capability->count = n;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        for (i = 0; i < n; i++) {
            enum_values_capability->list[i] = traps[i];
        }
        enum_values_capability->count = n;
        return SAI_STATUS_SUCCESS;
    }
    enum_values_capability->count = 0;
    return SAI_STATUS_NOT_SUPPORTED;
}

sai_status_t sai_query_stats_capability(
        sai_object_id_t switch_id,
        sai_object_type_t object_type,
        sai_stat_capability_list_t *stats_capability)
{
    (void)switch_id;
    if (object_type == SAI_OBJECT_TYPE_PORT) {
        return nosaic_port_stats_capability(stats_capability);
    }
    if (object_type == SAI_OBJECT_TYPE_QUEUE) {
        return nosaic_queue_stats_capability(stats_capability);
    }
    if (stats_capability != NULL) {
        stats_capability->count = 0;
    }
    return SAI_STATUS_NOT_SUPPORTED;
}
