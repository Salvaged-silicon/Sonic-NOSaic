/* Internal state and object-id encoding shared across this library's
 * translation units. Not a SAI header -- those come from sonic-sairedis's
 * pinned SAI/inc.
 *
 * Object id layout (ours to choose -- SAI leaves the encoding to the
 * vendor as long as it is self-consistent and object_type_query can
 * recover the type from an opaque sai_object_id_t):
 *
 *   bits 56-63  sai_object_type_t
 *   bits 48-55  owning switch index (always 0 for now -- one unit)
 *   bits  0-47  vendor-internal handle (for the switch object itself,
 *               the BCM unit number; for everything else, TBD as those
 *               object types get implemented)
 */
#ifndef NOSAIC_SAI_INTERNAL_H
#define NOSAIC_SAI_INTERNAL_H

#include "sai.h"
#include <bcm/types.h>
#include <bcm/l3.h>
#include <string.h>
#include <arpa/inet.h>

#define NOSAIC_OID_MAKE(type, switch_idx, handle) \
    (((sai_object_id_t)(type) << 56) | ((sai_object_id_t)(switch_idx) << 48) | \
     ((sai_object_id_t)(handle) & 0xFFFFFFFFFFFFULL))

#define NOSAIC_OID_TYPE(oid)       ((sai_object_type_t)(((oid) >> 56) & 0xFF))
#define NOSAIC_OID_SWITCH_IDX(oid) ((uint32_t)(((oid) >> 48) & 0xFF))
#define NOSAIC_OID_HANDLE(oid)     ((oid) & 0xFFFFFFFFFFFFULL)

/* One switch, one BCM unit, for this scaffold. Real multi-switch support
 * is not a goal yet -- Phase 2 proved exactly one unit attaches. */
typedef struct {
    int bcm_unit;
    int attached;   /* has create_switch() completed bcm_attach() */

    /* Populated once, right after bcm_init() succeeds in do_attach()
     * (sai_switch.c) -- the real front-panel port bitmap bcm_init() just
     * brought up, per config.bcm's port map (excludes the CPU port).
     * claimed_ports tracks which of those a SAI create_port() call has
     * handed out a SAI object id for; see sai_port.c for why create_port
     * means "claim", not "bring into existence". */
    bcm_pbmp_t front_panel_ports;
    bcm_pbmp_t claimed_ports;

    /* SAI_SWITCH_ATTR_SRC_MAC_ADDRESS: taken from create_switch's attrs
     * (syncd passes orchagent's -m MAC there), overridable via set. Not
     * pushed into hardware -- on TD2 the source MAC lives per L3 egress
     * interface, which sai_router_interface.c programs itself. */
    sai_mac_t src_mac;
    int knet_enabled; /* kcom vectors configured (nosaic_knet.ko present) */

    /* Notification callbacks syncd registers (create attrs or later set).
     * Stored only -- nothing raises them yet (linkscan/L2 learn wiring
     * is a later step). */
    sai_port_state_change_notification_fn port_state_change_cb;
    sai_fdb_event_notification_fn fdb_event_cb;
    sai_switch_shutdown_request_notification_fn shutdown_request_cb;
} nosaic_switch_state_t;

extern nosaic_switch_state_t g_nosaic_switch;
extern int g_nosaic_api_initialized;
extern sai_service_method_table_t g_nosaic_services;

/* Shared by every *_switch.c, sai_port.c, ... translation unit: maps an
 * OpenBCM bcm_*() return value onto the one SAI status that matters for
 * this scaffold's error handling (no attempt yet at mapping specific
 * BCM_E_* codes to their nearest SAI_STATUS_* equivalent). */
sai_status_t nosaic_bcm_rv_to_sai(int rv);

/* Implemented in sai_switch.c; returned from sai_api_query for
 * SAI_API_SWITCH. */
extern sai_switch_api_t nosaic_switch_api;

/* Implemented in sai_port.c; returned from sai_api_query for
 * SAI_API_PORT. */
extern sai_port_api_t nosaic_port_api;

/* Implemented in sai_vlan.c; returned from sai_api_query for
 * SAI_API_VLAN. */
extern sai_vlan_api_t nosaic_vlan_api;

/* Implemented in sai_fdb.c; returned from sai_api_query for
 * SAI_API_FDB. */
extern sai_fdb_api_t nosaic_fdb_api;

/* Implemented in sai_bridge.c; returned from sai_api_query for
 * SAI_API_BRIDGE. */
extern sai_bridge_api_t nosaic_bridge_api;

/* Implemented in sai_virtual_router.c; returned from sai_api_query for
 * SAI_API_VIRTUAL_ROUTER. Also exports nosaic_vrf_is_valid(), used by
 * sai_router_interface.c and sai_route.c to validate a vrf id without
 * duplicating sai_virtual_router.c's own allocation table; and
 * nosaic_vrf_get_src_mac(), used by sai_router_interface.c to default a
 * router interface's own SRC_MAC_ADDRESS the same way real SAI does. */
extern sai_virtual_router_api_t nosaic_virtual_router_api;
int nosaic_vrf_is_valid(int vrf);
void nosaic_vrf_get_src_mac(int vrf, sai_mac_t mac_out);

/* sai_policer.c / sai_hostif.c: CoPP policers become CPU-queue shapers
 * (see sai_policer.c's header). */
extern sai_policer_api_t nosaic_policer_api;
int nosaic_policer_rate(sai_object_id_t oid, uint64_t *cir, int *packets);
int nosaic_trap_group_uses_policer(sai_object_id_t policer);
sai_status_t nosaic_trap_queue_rates_apply(void);
void nosaic_cpu_debug_start(void); /* sai_hostif.c, env-gated */

/* sai_port.c: the port stats this library counts (backs
 * sai_query_stats_capability for SAI_OBJECT_TYPE_PORT). */
sai_status_t nosaic_port_stats_capability(sai_stat_capability_list_t *list);

/* Implemented in sai_router_interface.c; returned from sai_api_query
 * for SAI_API_ROUTER_INTERFACE. */
extern sai_router_interface_api_t nosaic_router_interface_api;

/* What a router interface resolves to in hardware -- the parts the
 * neighbor/next-hop/route code needs to build egress objects. port is -1
 * for a VLAN RIF (the egress port then comes from the L2 table).
 * Returns 0, or -1 if the oid is not a hardware RIF (unknown, or a
 * LOOPBACK RIF, which has no hardware representation). */
typedef struct {
    sai_router_interface_type_t type;
    bcm_if_t intf;
    int vrf;
    bcm_vlan_t vid;
    bcm_port_t port;
} nosaic_rif_hw_t;
int nosaic_rif_hw_get(sai_object_id_t rif_oid, nosaic_rif_hw_t *out);

/* The single egress object that delivers to the CPU unrouted
 * (BCM_L3_L2TOCPU) -- what IP2ME host entries and connected-subnet
 * (glean) routes point at. Created on first use; returns -1 on failure. */
bcm_if_t nosaic_punt_egress(void);
/* The same, but a separate object used only by glean routes, so the CPU
 * queue for NEIGHBOR_MISS can differ from IP2ME's (sai_hostif.c). */
bcm_if_t nosaic_glean_egress(void);

/* L3 lookup classes on punting host/route entries (sai_route.c), matched
 * by sai_hostif.c's field entries to pick the CPU queue. */
#define NOSAIC_L3_CLASS_IP2ME 1
#define NOSAIC_L3_CLASS_GLEAN 2

/* An IPv4 or IPv6 address as the BCM API wants it: ip4 in host order,
 * ip6 as 16 bytes in network order (bcm_ip6_t). */
typedef struct {
    int v6;
    bcm_ip_t ip4;
    bcm_ip6_t ip6;
} nosaic_ip_t;

static inline void nosaic_ip_from_sai(const sai_ip_address_t *a, nosaic_ip_t *o)
{
    memset(o, 0, sizeof(*o));
    if (a->addr_family == SAI_IP_ADDR_FAMILY_IPV6) {
        o->v6 = 1;
        memcpy(o->ip6, a->addr.ip6, 16);
    } else {
        o->ip4 = ntohl(a->addr.ip4);
    }
}

static inline int nosaic_ip_eq(const nosaic_ip_t *a, const nosaic_ip_t *b)
{
    return a->v6 == b->v6 &&
           (a->v6 ? memcmp(a->ip6, b->ip6, 16) == 0 : a->ip4 == b->ip4);
}

/* Fill a host entry's key: vrf, address and BCM_L3_IP6 for IPv6. */
static inline void nosaic_host_key(bcm_l3_host_t *h, int vrf, const nosaic_ip_t *ip)
{
    h->l3a_vrf = vrf;
    if (ip->v6) {
        h->l3a_flags |= BCM_L3_IP6;
        memcpy(h->l3a_ip6_addr, ip->ip6, 16);
    } else {
        h->l3a_ip_addr = ip->ip4;
    }
}

/* sai_neighbor.c: the resolved {mac, port} for a neighbor in a vrf.
 * 0 if found, -1 if not. */
int nosaic_neighbor_resolve(int vrf, const nosaic_ip_t *ip, sai_mac_t mac_out,
                            bcm_port_t *port_out);

/* Implemented in sai_neighbor.c; returned from sai_api_query for
 * SAI_API_NEIGHBOR. */
extern sai_neighbor_api_t nosaic_neighbor_api;

/* Implemented in sai_next_hop.c; returned from sai_api_query for
 * SAI_API_NEXT_HOP. */
extern sai_next_hop_api_t nosaic_next_hop_api;

/* Implemented in sai_route.c; returned from sai_api_query for
 * SAI_API_ROUTE. nosaic_route_nhg_changed() re-programs every route
 * pointing at a next hop group whose hardware object just appeared or
 * is about to go; nosaic_route_uses() says whether any route points at
 * an object. */
extern sai_route_api_t nosaic_route_api;
void nosaic_route_nhg_changed(sai_object_id_t nhg);
int nosaic_route_uses(sai_object_id_t oid);

/* sai_next_hop_group.c: ECMP groups. nosaic_nhg_target() gives the
 * group's ECMP interface (0), says it has no members (1), or that the oid
 * is not a group (-1). */
extern sai_next_hop_group_api_t nosaic_next_hop_group_api;
int nosaic_nhg_target(sai_object_id_t nhg, bcm_if_t *ecmp_intf);

/* Implemented in sai_hostif.c; returned from sai_api_query for
 * SAI_API_HOSTIF. */
extern sai_hostif_api_t nosaic_hostif_api;

/* Implemented in sai_stp.c; returned from sai_api_query for
 * SAI_API_STP. */
extern sai_stp_api_t nosaic_stp_api;

/* Implemented in sai_port.c. nosaic_port_link_is_real: link up AND, on a
 * copper port, a negotiated speed above zero (uncabled copper can report
 * up at 0M). nosaic_port_led_update: drive a copper port's front-panel LED
 * from that; called by the linkscan callback in sai_switch.c. */
int nosaic_port_link_is_real(int unit, bcm_port_t p);
void nosaic_port_led_update(int unit, bcm_port_t p);

/* phybus.c: copper PHYs on an Arista board controller's MDIO bus (the
 * 7050TX-64), declared in config.bcm by scd_pci and phy_bus_i2c_<port>.
 * Every function is a no-op on a board without them. install: before
 * bcm_attach. bind: after bcm_init, before ports are configured; starts the
 * poll that matches each port's MAC interface to its negotiated speed.
 * link_changed: from the linkscan callback. port: is p on that bus? */
int nosaic_phybus_install(int unit);
int nosaic_phybus_bind(int unit);
void nosaic_phybus_link_changed(bcm_port_t p, int up);
int nosaic_phybus_port(int unit, bcm_port_t p);
/* Copper ports on the PHY bus: link means link AND a negotiated speed
 * (every one reports "Link Up with Speed 0M" otherwise). Returns -1 for a
 * port that isn't on the bus, whose SDK link status stands as it is. */
int nosaic_phybus_link_real(bcm_port_t p);
/* sai_switch.c: tell orchagent a port's oper state (no-op until it has
 * registered for port events). */
void nosaic_port_oper_notify(bcm_port_t p, int up);

/* sai_vlan.c: was vid created through the SAI VLAN API? sai_bridge.c: does
 * this bcm port have a SAI bridge port? sai_fdb.c: start reporting learned
 * and aged MACs to fdb_event_cb (called once, after attach). */
int nosaic_vlan_is_sai(bcm_vlan_t vid);
int nosaic_bridge_port_exists(int ep);
void nosaic_fdb_events_start(int unit);

/* sai_lag.c. Where the library would hold a bcm port for a bridge port, a
 * VLAN member or a routed interface, it holds an "endpoint": a bcm port
 * number, or NOSAIC_EP_LAG_BIT | LAG index. Port numbers stay below it. */
#define NOSAIC_MAX_LAG            32
#define NOSAIC_EP_LAG_BIT         0x8000
#define NOSAIC_EP_IS_LAG(ep)      (((ep) & NOSAIC_EP_LAG_BIT) != 0)
#define NOSAIC_EP_LAG_IDX(ep)     ((int)((ep) & 0x7FFF))
extern sai_lag_api_t nosaic_lag_api;
int nosaic_lag_ep_from_oid(sai_object_id_t lag_oid);   /* -1: not a LAG */
sai_object_id_t nosaic_lag_oid(int ep);
int nosaic_lag_tid(int ep, bcm_trunk_t *tid);          /* 0, or -1 */
int nosaic_lag_ep_from_tid(bcm_trunk_t tid);           /* -1: unknown */
bcm_gport_t nosaic_lag_gport(int ep);                  /* trunk gport */
int nosaic_lag_port_is_member(bcm_port_t port);
int nosaic_lag_member_pbmp(int ep, bcm_pbmp_t *out);   /* 0, or -1 */
/* VLAN membership of a LAG bridge port (sai_vlan.c): recorded and applied
 * to every member, now and as members join. untagged() is -1 if not a
 * member, else 0/1. */
int nosaic_lag_vlan_add(int ep, bcm_vlan_t vid, int untagged);
int nosaic_lag_vlan_remove(int ep, bcm_vlan_t vid);
int nosaic_lag_vlan_untagged(int ep, bcm_vlan_t vid);
/* Routed LAG (sai_router_interface.c): vid becomes each member's untagged
 * VLAN and PVID. */
int nosaic_lag_rif_attach(int ep, bcm_vlan_t vid);
void nosaic_lag_rif_detach(int ep);

/* sai_acl.c: SAI_API_ACL on the ingress FP. Ports and LAGs bind a table or
 * table group through their INGRESS_ACL attribute; a LAG's member change
 * must call nosaic_acl_lag_changed so its bound tables follow. */
extern sai_acl_api_t nosaic_acl_api;
sai_status_t nosaic_acl_port_bind(bcm_port_t port, sai_object_id_t acl);
sai_object_id_t nosaic_acl_port_bound(bcm_port_t port);
sai_status_t nosaic_acl_lag_bind(int ep, sai_object_id_t acl);
sai_object_id_t nosaic_acl_lag_bound(int ep);
void nosaic_acl_lag_changed(int ep);
sai_status_t nosaic_acl_stage_capability(int ingress, sai_acl_capability_t *cap);

/* sai_qos.c: queues, scheduler groups, schedulers, WRED, QoS maps and
 * buffers. nosaic_qos_port_attr handles a port's QoS attributes: returns 1
 * (with *st set) if the attribute is one of them, 0 if not. */
extern sai_queue_api_t nosaic_queue_api;
extern sai_scheduler_group_api_t nosaic_scheduler_group_api;
extern sai_scheduler_api_t nosaic_scheduler_api;
extern sai_wred_api_t nosaic_wred_api;
extern sai_qos_map_api_t nosaic_qos_map_api;
extern sai_buffer_api_t nosaic_buffer_api;
int nosaic_qos_port_attr(int set, bcm_port_t p, sai_attribute_t *a, sai_status_t *st);
sai_status_t nosaic_queue_stats_capability(sai_stat_capability_list_t *list);

#endif /* NOSAIC_SAI_INTERNAL_H */
