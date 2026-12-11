/* Minimal SAI-level test harness: no syncd, no orchagent -- just this
 * project's own libsai.so, called the way VendorSai eventually will be.
 * Phase 3's own exit criterion ("switch/port/vlan/fdb create + get/set
 * attribute round-trips... without syncd involved") is exactly this:
 * sai_api_initialize, create_switch, then exercise each of port/vlan/fdb
 * in turn against the real chip, not a mock.
 *
 * Each category after switch creation prints its own "SAI-<CAT>-TEST-
 * RESULT: OK/FAILED" marker, independent of the overall
 * "SAI-TEST-RESULT" (which still means only "switch created", unchanged,
 * since the netboot init script's SAI-PHASE3-RESULT grep keys off it) --
 * so a hardware run's log shows pass/fail per category without having to
 * redesign that existing grep.
 */
#include "sai.h"
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <unistd.h>

static int g_failures = 0;

static void check(const char *what, sai_status_t status)
{
    printf("%s: %d%s\n", what, status,
           (status == SAI_STATUS_SUCCESS) ? "" : "  <-- FAILED");
    if (status != SAI_STATUS_SUCCESS) {
        g_failures++;
    }
}

static void test_port(sai_object_id_t switch_id)
{
    sai_status_t status;
    sai_port_api_t *port_api = NULL;
    sai_attribute_t attr;
    sai_object_id_t port_list[64];
    uint32_t port_count = 0;

    status = sai_api_query(SAI_API_PORT, (void **)&port_api);
    check("sai_api_query(SAI_API_PORT)", status);
    if (status != SAI_STATUS_SUCCESS) {
        g_failures++;
        return;
    }

    {
        sai_switch_api_t *switch_api = NULL;
        sai_attribute_t sattr;
        status = sai_api_query(SAI_API_SWITCH, (void **)&switch_api);
        check("sai_api_query(SAI_API_SWITCH) (for port list)", status);

        sattr.id = SAI_SWITCH_ATTR_PORT_NUMBER;
        status = switch_api->get_switch_attribute(switch_id, 1, &sattr);
        check("get_switch_attribute(PORT_NUMBER)", status);
        if (status == SAI_STATUS_SUCCESS) {
            printf("  port count: %u\n", sattr.value.u32);
        }

        sattr.id = SAI_SWITCH_ATTR_PORT_LIST;
        sattr.value.objlist.count = 64;
        sattr.value.objlist.list = port_list;
        status = switch_api->get_switch_attribute(switch_id, 1, &sattr);
        check("get_switch_attribute(PORT_LIST)", status);
        if (status == SAI_STATUS_SUCCESS) {
            port_count = sattr.value.objlist.count;
            printf("  first port oid: 0x%llx (of %u)\n",
                   (unsigned long long)port_list[0], port_count);
        }
    }

    if (port_count == 0) {
        printf("SAI-PORT-TEST-RESULT: FAILED (no ports)\n");
        g_failures++;
        return;
    }

    attr.id = SAI_PORT_ATTR_OPER_STATUS;
    status = port_api->get_port_attribute(port_list[0], 1, &attr);
    check("get_port_attribute(OPER_STATUS)", status);
    if (status == SAI_STATUS_SUCCESS) {
        printf("  oper_status: %d\n", attr.value.s32);
    }

    attr.id = SAI_PORT_ATTR_ADMIN_STATE;
    status = port_api->get_port_attribute(port_list[0], 1, &attr);
    check("get_port_attribute(ADMIN_STATE)", status);
    if (status == SAI_STATUS_SUCCESS) {
        printf("  admin_state: %d\n", attr.value.booldata);
    }

    attr.id = SAI_PORT_ATTR_ADMIN_STATE;
    attr.value.booldata = true;
    status = port_api->set_port_attribute(port_list[0], &attr);
    check("set_port_attribute(ADMIN_STATE=true)", status);

    printf("SAI-PORT-TEST-RESULT: %s\n",
           status == SAI_STATUS_SUCCESS ? "OK" : "FAILED");
}

/* Targets BCM port 49 specifically (the DAC-wired QSFP cage confirmed, on
 * real hardware, to link and pass traffic under both NX-OS and nosaic-
 * switch's own nosd-td2 -- see nosaic-switch's bring-up history). test_port()
 * above only pokes ADMIN_STATE on whatever happens to be port_list[0]; it
 * never calls SAI_PORT_ATTR_SPEED, so it never actually exercises
 * nosaic_set_port_attribute's QSFP cage bring-up path (interface fix,
 * retimer tune, cage enable -- see sai_port.c) at all. This does, the same
 * way nosaic-switch's own bring_up_40g() does: speed, then enable, then
 * poll real OPER_STATUS -- not just that the SAI calls returned SUCCESS. */
/* bcm_port: the BCM logical port to bring up (49 for the DAC/CR4 cage on
 * front-panel 49, 53 for the SR4/fibre cage on front-panel 50 -- see
 * sonic_nosaic_lab_topology memory for the front-panel-to-BCM-port map).
 * label: short tag for the printed result lines, e.g. "PORT49"/"PORT53". */
static void test_qsfp_bringup(sai_object_id_t switch_id, int bcm_port,
                               const char *label)
{
    sai_status_t status;
    sai_port_api_t *port_api = NULL;
    sai_attribute_t attr;
    sai_object_id_t port_id =
        ((sai_object_id_t)SAI_OBJECT_TYPE_PORT << 56) | (uint64_t)bcm_port;
    int up = 0, i;
    char tag[64];

    (void)switch_id;
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_PORT) (for %s)", label);
    status = sai_api_query(SAI_API_PORT, (void **)&port_api);
    check(tag, status);
    if (status != SAI_STATUS_SUCCESS) {
        g_failures++;
        return;
    }

    attr.id = SAI_PORT_ATTR_SPEED;
    attr.value.u32 = 40000;
    snprintf(tag, sizeof(tag), "set_port_attribute(%s, SPEED=40000)", label);
    status = port_api->set_port_attribute(port_id, &attr);
    check(tag, status);
    if (status != SAI_STATUS_SUCCESS) {
        printf("SAI-%s-BRINGUP-RESULT: FAILED (speed set)\n", label);
        g_failures++;
        return;
    }

    attr.id = SAI_PORT_ATTR_ADMIN_STATE;
    attr.value.booldata = true;
    snprintf(tag, sizeof(tag), "set_port_attribute(%s, ADMIN_STATE=true)", label);
    status = port_api->set_port_attribute(port_id, &attr);
    check(tag, status);
    if (status != SAI_STATUS_SUCCESS) {
        printf("SAI-%s-BRINGUP-RESULT: FAILED (admin state)\n", label);
        g_failures++;
        return;
    }

    /* Real hardware link training is not instant -- nosaic-switch's own
     * history (this session) saw bring-up take well over a minute on a
     * cold boot. Poll rather than check once. */
    for (i = 0; i < 30; i++) {
        attr.id = SAI_PORT_ATTR_OPER_STATUS;
        status = port_api->get_port_attribute(port_id, 1, &attr);
        if (status == SAI_STATUS_SUCCESS &&
            attr.value.s32 == SAI_PORT_OPER_STATUS_UP) {
            up = 1;
            break;
        }
        sleep(2);
    }
    printf("  %s oper_status after poll: %s\n", label, up ? "UP" : "DOWN");
    printf("SAI-%s-BRINGUP-RESULT: %s\n", label, up ? "OK" : "FAILED");
    if (!up) {
        g_failures++;
    }
}

/* bcm_port < 0 means "whatever PORT_LIST's first entry is" -- the original,
 * port-agnostic default coverage. bcm_port >= 0 pins the test to that exact
 * BCM port instead (e.g. 53, to exercise the cage this session's lane-map
 * fix was for specifically, not just whichever port happens to sort first). */
static void test_bridge_vlan_and_fdb(sai_object_id_t switch_id, int bcm_port,
                                      const char *label)
{
    sai_status_t status;
    sai_vlan_api_t *vlan_api = NULL;
    sai_fdb_api_t *fdb_api = NULL;
    sai_port_api_t *port_api = NULL;
    sai_switch_api_t *switch_api = NULL;
    sai_bridge_api_t *bridge_api = NULL;
    sai_attribute_t attr, sattr;
    sai_object_id_t vlan_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t member_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t port_list[64];
    sai_object_id_t port_id;
    int bridge_ok, vlan_ok = 0, fdb_ok = 0, fdb_attempted = 0;
    sai_fdb_entry_t fdb_entry;
    char tag[80];

    (void)port_api;
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_VLAN) (for %s)", label);
    status = sai_api_query(SAI_API_VLAN, (void **)&vlan_api);
    check(tag, status);
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_FDB) (for %s)", label);
    status = sai_api_query(SAI_API_FDB, (void **)&fdb_api);
    check(tag, status);
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_PORT) (for %s)", label);
    status = sai_api_query(SAI_API_PORT, (void **)&port_api);
    check(tag, status);
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_SWITCH) (for %s)", label);
    status = sai_api_query(SAI_API_SWITCH, (void **)&switch_api);
    check(tag, status);
    snprintf(tag, sizeof(tag), "sai_api_query(SAI_API_BRIDGE) (for %s)", label);
    status = sai_api_query(SAI_API_BRIDGE, (void **)&bridge_api);
    check(tag, status);
    if (vlan_api == NULL || fdb_api == NULL || port_api == NULL ||
        switch_api == NULL || bridge_api == NULL) {
        g_failures++;
        return;
    }

    attr.id = SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID;
    status = switch_api->get_switch_attribute(switch_id, 1, &attr);
    snprintf(tag, sizeof(tag), "get_switch_attribute(DEFAULT_1Q_BRIDGE_ID) (for %s)", label);
    check(tag, status);

    sattr.id = SAI_SWITCH_ATTR_PORT_LIST;
    sattr.value.objlist.count = 64;
    sattr.value.objlist.list = port_list;
    status = switch_api->get_switch_attribute(switch_id, 1, &sattr);
    snprintf(tag, sizeof(tag), "get_switch_attribute(PORT_LIST) (for %s bridge port)", label);
    check(tag, status);
    if (status != SAI_STATUS_SUCCESS || sattr.value.objlist.count == 0) {
        g_failures++;
        return;
    }
    port_id = (bcm_port >= 0) ?
        (((sai_object_id_t)SAI_OBJECT_TYPE_PORT << 56) | (uint64_t)bcm_port) :
        port_list[0];

    {
        sai_attribute_t battr[2];
        battr[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
        battr[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
        battr[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
        battr[1].value.oid = port_id;
        snprintf(tag, sizeof(tag), "create_bridge_port (for %s)", label);
        status = bridge_api->create_bridge_port(&bridge_port_id, switch_id, 2, battr);
        check(tag, status);
        bridge_ok = (status == SAI_STATUS_SUCCESS);
    }
    if (!bridge_ok) {
        printf("SAI-%s-BRIDGE-TEST-RESULT: FAILED\n", label);
        printf("SAI-%s-VLAN-TEST-RESULT: SKIPPED (no bridge port)\n", label);
        printf("SAI-%s-FDB-TEST-RESULT: SKIPPED (no bridge port)\n", label);
        g_failures++;
        return;
    }

    {
        sai_attribute_t gattr[3];
        gattr[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
        gattr[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
        gattr[2].id = SAI_BRIDGE_PORT_ATTR_ADMIN_STATE;
        status = bridge_api->get_bridge_port_attribute(bridge_port_id, 3, gattr);
        snprintf(tag, sizeof(tag), "get_bridge_port_attribute(TYPE/PORT_ID/ADMIN_STATE) (for %s)", label);
        check(tag, status);
        bridge_ok = bridge_ok && (status == SAI_STATUS_SUCCESS);

        gattr[0].id = SAI_BRIDGE_PORT_ATTR_ADMIN_STATE;
        gattr[0].value.booldata = true;
        status = bridge_api->set_bridge_port_attribute(bridge_port_id, &gattr[0]);
        snprintf(tag, sizeof(tag), "set_bridge_port_attribute(ADMIN_STATE=true) (for %s)", label);
        check(tag, status);
        bridge_ok = bridge_ok && (status == SAI_STATUS_SUCCESS);
    }

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 100;
    status = vlan_api->create_vlan(&vlan_id, switch_id, 1, &attr);
    snprintf(tag, sizeof(tag), "create_vlan(100) (for %s)", label);
    check(tag, status);
    vlan_ok = (status == SAI_STATUS_SUCCESS);

    if (vlan_ok) {
        sai_attribute_t mattr[3];
        mattr[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
        mattr[0].value.oid = vlan_id;
        mattr[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
        mattr[1].value.oid = bridge_port_id;
        mattr[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
        mattr[2].value.s32 = SAI_VLAN_TAGGING_MODE_TAGGED;

        status = vlan_api->create_vlan_member(&member_id, switch_id, 3, mattr);
        snprintf(tag, sizeof(tag), "create_vlan_member (for %s)", label);
        check(tag, status);
        vlan_ok = vlan_ok && (status == SAI_STATUS_SUCCESS);

        if (status == SAI_STATUS_SUCCESS) {
            status = vlan_api->remove_vlan_member(member_id);
            snprintf(tag, sizeof(tag), "remove_vlan_member (for %s)", label);
            check(tag, status);
            vlan_ok = vlan_ok && (status == SAI_STATUS_SUCCESS);
        }

        /* FDB entries are keyed by {mac, bv_id}, so only attempted once
         * the vlan they'd be scoped to actually exists in hardware --
         * not just a test-harness gating artifact. */
        fdb_attempted = 1;
        memset(&fdb_entry, 0, sizeof(fdb_entry));
        fdb_entry.switch_id = switch_id;
        fdb_entry.bv_id = vlan_id;
        fdb_entry.mac_address[0] = 0x02;
        fdb_entry.mac_address[5] = 0x01;

        {
            sai_attribute_t fattr[2];
            fattr[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
            fattr[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
            fattr[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
            fattr[1].value.oid = bridge_port_id;

            status = fdb_api->create_fdb_entry(&fdb_entry, 2, fattr);
            snprintf(tag, sizeof(tag), "create_fdb_entry(02:00:00:00:00:01) (for %s)", label);
            check(tag, status);
            fdb_ok = (status == SAI_STATUS_SUCCESS);
        }

        if (fdb_ok) {
            sai_attribute_t gattr2;
            gattr2.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
            status = fdb_api->get_fdb_entry_attribute(&fdb_entry, 1, &gattr2);
            snprintf(tag, sizeof(tag), "get_fdb_entry_attribute(BRIDGE_PORT_ID) (for %s)", label);
            check(tag, status);
            fdb_ok = fdb_ok && (status == SAI_STATUS_SUCCESS);

            status = fdb_api->remove_fdb_entry(&fdb_entry);
            snprintf(tag, sizeof(tag), "remove_fdb_entry (for %s)", label);
            check(tag, status);
            fdb_ok = fdb_ok && (status == SAI_STATUS_SUCCESS);
        }

        status = vlan_api->remove_vlan(vlan_id);
        snprintf(tag, sizeof(tag), "remove_vlan(100) (for %s)", label);
        check(tag, status);
        vlan_ok = vlan_ok && (status == SAI_STATUS_SUCCESS);
    }

    status = bridge_api->remove_bridge_port(bridge_port_id);
    snprintf(tag, sizeof(tag), "remove_bridge_port (for %s)", label);
    check(tag, status);
    bridge_ok = bridge_ok && (status == SAI_STATUS_SUCCESS);

    printf("SAI-%s-BRIDGE-TEST-RESULT: %s\n", label, bridge_ok ? "OK" : "FAILED");
    printf("SAI-%s-VLAN-TEST-RESULT: %s\n", label, vlan_ok ? "OK" : "FAILED");
    if (fdb_attempted) {
        printf("SAI-%s-FDB-TEST-RESULT: %s\n", label, fdb_ok ? "OK" : "FAILED");
    } else {
        printf("SAI-%s-FDB-TEST-RESULT: SKIPPED (vlan not created)\n", label);
    }
}

/* Virtual-router/router-interface/neighbor/next-hop/route round-trip:
 * allocate a non-default VR, a VLAN-type RIF on it, a neighbor (ARP)
 * entry, a next hop built from that neighbor, and a /24 route pointing
 * at the next hop -- the same chain orchagent drives for ordinary
 * IPv4 routing, exercised here standalone the same way port/bridge/
 * vlan/fdb are above. Uses VLAN 200 (vlan/fdb's own test already
 * creates and removes VLAN 100 earlier, so this stays independent of
 * it) and 10.10.10.0/24, values with no significance beyond being
 * distinct from anything else in this file.
 */
static void test_l3(sai_object_id_t switch_id)
{
    sai_status_t status;
    sai_vlan_api_t *vlan_api = NULL;
    sai_virtual_router_api_t *vr_api = NULL;
    sai_router_interface_api_t *rif_api = NULL;
    sai_neighbor_api_t *neighbor_api = NULL;
    sai_next_hop_api_t *next_hop_api = NULL;
    sai_route_api_t *route_api = NULL;
    sai_attribute_t attr;
    sai_object_id_t vlan_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t vr_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t rif_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t next_hop_id = SAI_NULL_OBJECT_ID;
    sai_neighbor_entry_t neighbor_entry;
    sai_route_entry_t route_entry;
    int l3_ok;
    static const sai_mac_t rif_mac = {0x02, 0x00, 0x00, 0x00, 0x01, 0x00};
    static const sai_mac_t neighbor_mac = {0x02, 0x00, 0x00, 0x00, 0x02, 0x00};

    status = sai_api_query(SAI_API_VLAN, (void **)&vlan_api);
    check("sai_api_query(SAI_API_VLAN) (for l3)", status);
    status = sai_api_query(SAI_API_VIRTUAL_ROUTER, (void **)&vr_api);
    check("sai_api_query(SAI_API_VIRTUAL_ROUTER)", status);
    status = sai_api_query(SAI_API_ROUTER_INTERFACE, (void **)&rif_api);
    check("sai_api_query(SAI_API_ROUTER_INTERFACE)", status);
    status = sai_api_query(SAI_API_NEIGHBOR, (void **)&neighbor_api);
    check("sai_api_query(SAI_API_NEIGHBOR)", status);
    status = sai_api_query(SAI_API_NEXT_HOP, (void **)&next_hop_api);
    check("sai_api_query(SAI_API_NEXT_HOP)", status);
    status = sai_api_query(SAI_API_ROUTE, (void **)&route_api);
    check("sai_api_query(SAI_API_ROUTE)", status);
    if (vlan_api == NULL || vr_api == NULL || rif_api == NULL ||
        neighbor_api == NULL || next_hop_api == NULL || route_api == NULL) {
        g_failures++;
        return;
    }

    status = vr_api->create_virtual_router(&vr_id, switch_id, 0, NULL);
    check("create_virtual_router", status);
    l3_ok = (status == SAI_STATUS_SUCCESS);
    if (!l3_ok) {
        printf("SAI-L3-TEST-RESULT: FAILED\n");
        g_failures++;
        return;
    }

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 200;
    status = vlan_api->create_vlan(&vlan_id, switch_id, 1, &attr);
    check("create_vlan(200) (for l3)", status);
    l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);

    if (l3_ok) {
        sai_attribute_t rattr[3];
        rattr[0].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        rattr[0].value.oid = vr_id;
        rattr[1].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        rattr[1].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
        rattr[2].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
        rattr[2].value.oid = vlan_id;
        status = rif_api->create_router_interface(&rif_id, switch_id, 3, rattr);
        check("create_router_interface", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (l3_ok) {
        sai_attribute_t sattr;
        sattr.id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
        memcpy(sattr.value.mac, rif_mac, sizeof(sai_mac_t));
        status = rif_api->set_router_interface_attribute(rif_id, &sattr);
        check("set_router_interface_attribute(SRC_MAC_ADDRESS)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    memset(&neighbor_entry, 0, sizeof(neighbor_entry));
    neighbor_entry.switch_id = switch_id;
    neighbor_entry.rif_id = rif_id;
    neighbor_entry.ip_address.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    neighbor_entry.ip_address.addr.ip4 = htonl(0x0A0A0A02); /* 10.10.10.2 */

    if (l3_ok) {
        sai_attribute_t nattr;
        nattr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
        memcpy(nattr.value.mac, neighbor_mac, sizeof(sai_mac_t));
        status = neighbor_api->create_neighbor_entry(&neighbor_entry, 1, &nattr);
        check("create_neighbor_entry(10.10.10.2)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (l3_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
        status = neighbor_api->get_neighbor_entry_attribute(&neighbor_entry, 1, &gattr);
        check("get_neighbor_entry_attribute(DST_MAC_ADDRESS)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS) &&
            (memcmp(gattr.value.mac, neighbor_mac, sizeof(sai_mac_t)) == 0);
    }

    if (l3_ok) {
        sai_attribute_t hattr[3];
        hattr[0].id = SAI_NEXT_HOP_ATTR_TYPE;
        hattr[0].value.s32 = SAI_NEXT_HOP_TYPE_IP;
        hattr[1].id = SAI_NEXT_HOP_ATTR_IP;
        hattr[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
        hattr[1].value.ipaddr.addr.ip4 = htonl(0x0A0A0A02);
        hattr[2].id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
        hattr[2].value.oid = rif_id;
        status = next_hop_api->create_next_hop(&next_hop_id, switch_id, 3, hattr);
        check("create_next_hop(10.10.10.2)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    memset(&route_entry, 0, sizeof(route_entry));
    route_entry.switch_id = switch_id;
    route_entry.vr_id = vr_id;
    route_entry.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    route_entry.destination.addr.ip4 = htonl(0x0A0A0A00);    /* 10.10.10.0 */
    route_entry.destination.mask.ip4 = htonl(0xFFFFFF00);    /* /24 */

    if (l3_ok) {
        sai_attribute_t oattr;
        oattr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        oattr.value.oid = next_hop_id;
        status = route_api->create_route_entry(&route_entry, 1, &oattr);
        check("create_route_entry(10.10.10.0/24)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (l3_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        status = route_api->get_route_entry_attribute(&route_entry, 1, &gattr);
        check("get_route_entry_attribute(NEXT_HOP_ID)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS) &&
            (gattr.value.oid == next_hop_id);

        status = route_api->remove_route_entry(&route_entry);
        check("remove_route_entry", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (next_hop_id != SAI_NULL_OBJECT_ID) {
        status = next_hop_api->remove_next_hop(next_hop_id);
        check("remove_next_hop", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (rif_id != SAI_NULL_OBJECT_ID) {
        status = neighbor_api->remove_neighbor_entry(&neighbor_entry);
        check("remove_neighbor_entry", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);

        status = rif_api->remove_router_interface(rif_id);
        check("remove_router_interface", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (vlan_id != SAI_NULL_OBJECT_ID) {
        status = vlan_api->remove_vlan(vlan_id);
        check("remove_vlan(200)", status);
        l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);
    }
    status = vr_api->remove_virtual_router(vr_id);
    check("remove_virtual_router", status);
    l3_ok = l3_ok && (status == SAI_STATUS_SUCCESS);

    printf("SAI-L3-TEST-RESULT: %s\n", l3_ok ? "OK" : "FAILED");
}

static void test_hostif(sai_object_id_t switch_id)
{
    sai_status_t status;
    sai_hostif_api_t *hostif_api = NULL;
    sai_switch_api_t *switch_api = NULL;
    sai_attribute_t sattr;
    sai_object_id_t port_list[64];
    sai_object_id_t trap_group_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t trap_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t hostif_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t table_entry_id = SAI_NULL_OBJECT_ID;
    int hostif_ok;

    status = sai_api_query(SAI_API_HOSTIF, (void **)&hostif_api);
    check("sai_api_query(SAI_API_HOSTIF)", status);
    status = sai_api_query(SAI_API_SWITCH, (void **)&switch_api);
    check("sai_api_query(SAI_API_SWITCH) (for hostif)", status);
    if (hostif_api == NULL || switch_api == NULL) {
        g_failures++;
        return;
    }

    sattr.id = SAI_SWITCH_ATTR_PORT_LIST;
    sattr.value.objlist.count = 64;
    sattr.value.objlist.list = port_list;
    status = switch_api->get_switch_attribute(switch_id, 1, &sattr);
    check("get_switch_attribute(PORT_LIST) (for hostif)", status);
    if (status != SAI_STATUS_SUCCESS || sattr.value.objlist.count == 0) {
        g_failures++;
        return;
    }

    {
        sai_attribute_t gattr;
        gattr.id = SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE;
        gattr.value.u32 = 1;
        status = hostif_api->create_hostif_trap_group(&trap_group_id, switch_id, 1, &gattr);
        check("create_hostif_trap_group", status);
        hostif_ok = (status == SAI_STATUS_SUCCESS);
    }

    if (hostif_ok) {
        sai_attribute_t tattr[3];
        tattr[0].id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
        tattr[0].value.s32 = SAI_HOSTIF_TRAP_TYPE_STP;
        tattr[1].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
        tattr[1].value.s32 = SAI_PACKET_ACTION_TRAP;
        tattr[2].id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
        tattr[2].value.oid = trap_group_id;
        status = hostif_api->create_hostif_trap(&trap_id, switch_id, 3, tattr);
        check("create_hostif_trap(STP)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (hostif_ok) {
        sai_attribute_t gattr[2];
        gattr[0].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
        gattr[1].id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
        status = hostif_api->get_hostif_trap_attribute(trap_id, 2, gattr);
        check("get_hostif_trap_attribute(PACKET_ACTION/TRAP_GROUP)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS) &&
            (gattr[0].value.s32 == SAI_PACKET_ACTION_TRAP) &&
            (gattr[1].value.oid == trap_group_id);
    }

    if (hostif_ok) {
        sai_attribute_t hattr[2];
        hattr[0].id = SAI_HOSTIF_ATTR_TYPE;
        hattr[0].value.s32 = SAI_HOSTIF_TYPE_NETDEV;
        hattr[1].id = SAI_HOSTIF_ATTR_OBJ_ID;
        hattr[1].value.oid = port_list[0];
        /* SAI_HOSTIF_ATTR_NAME needs its own attr so chardata can be
         * filled in by name rather than relying on field order. */
        {
            sai_attribute_t nattr[3];
            nattr[0] = hattr[0];
            nattr[1] = hattr[1];
            nattr[2].id = SAI_HOSTIF_ATTR_NAME;
            strncpy(nattr[2].value.chardata, "eth0", sizeof(nattr[2].value.chardata) - 1);
            status = hostif_api->create_hostif(&hostif_id, switch_id, 3, nattr);
        }
        check("create_hostif(eth0)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (hostif_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_HOSTIF_ATTR_OPER_STATUS;
        gattr.value.booldata = true;
        status = hostif_api->set_hostif_attribute(hostif_id, &gattr);
        check("set_hostif_attribute(OPER_STATUS=true)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);

        gattr.id = SAI_HOSTIF_ATTR_NAME;
        status = hostif_api->get_hostif_attribute(hostif_id, 1, &gattr);
        check("get_hostif_attribute(NAME)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS) &&
            (strcmp(gattr.value.chardata, "eth0") == 0);
    }

    if (hostif_ok) {
        sai_attribute_t eattr[3];
        eattr[0].id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TYPE;
        eattr[0].value.s32 = SAI_HOSTIF_TABLE_ENTRY_TYPE_TRAP_ID;
        eattr[1].id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TRAP_ID;
        eattr[1].value.oid = trap_id;
        eattr[2].id = SAI_HOSTIF_TABLE_ENTRY_ATTR_CHANNEL_TYPE;
        eattr[2].value.s32 = SAI_HOSTIF_TABLE_ENTRY_CHANNEL_TYPE_CB;
        status = hostif_api->create_hostif_table_entry(&table_entry_id, switch_id, 3, eattr);
        check("create_hostif_table_entry", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (hostif_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_HOSTIF_TABLE_ENTRY_ATTR_TRAP_ID;
        status = hostif_api->get_hostif_table_entry_attribute(table_entry_id, 1, &gattr);
        check("get_hostif_table_entry_attribute(TRAP_ID)", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS) &&
            (gattr.value.oid == trap_id);
    }

    if (table_entry_id != SAI_NULL_OBJECT_ID) {
        status = hostif_api->remove_hostif_table_entry(table_entry_id);
        check("remove_hostif_table_entry", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (hostif_id != SAI_NULL_OBJECT_ID) {
        status = hostif_api->remove_hostif(hostif_id);
        check("remove_hostif", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (trap_id != SAI_NULL_OBJECT_ID) {
        status = hostif_api->remove_hostif_trap(trap_id);
        check("remove_hostif_trap", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (trap_group_id != SAI_NULL_OBJECT_ID) {
        status = hostif_api->remove_hostif_trap_group(trap_group_id);
        check("remove_hostif_trap_group", status);
        hostif_ok = hostif_ok && (status == SAI_STATUS_SUCCESS);
    }

    printf("SAI-HOSTIF-TEST-RESULT: %s\n", hostif_ok ? "OK" : "FAILED");
}

static void test_stp(sai_object_id_t switch_id)
{
    sai_status_t status;
    sai_stp_api_t *stp_api = NULL;
    sai_bridge_api_t *bridge_api = NULL;
    sai_switch_api_t *switch_api = NULL;
    sai_attribute_t sattr;
    sai_object_id_t port_list[64];
    sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t stp_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t stp_port_id = SAI_NULL_OBJECT_ID;
    int stp_ok;

    status = sai_api_query(SAI_API_STP, (void **)&stp_api);
    check("sai_api_query(SAI_API_STP)", status);
    status = sai_api_query(SAI_API_BRIDGE, (void **)&bridge_api);
    check("sai_api_query(SAI_API_BRIDGE) (for stp)", status);
    status = sai_api_query(SAI_API_SWITCH, (void **)&switch_api);
    check("sai_api_query(SAI_API_SWITCH) (for stp)", status);
    if (stp_api == NULL || bridge_api == NULL || switch_api == NULL) {
        g_failures++;
        return;
    }

    sattr.id = SAI_SWITCH_ATTR_PORT_LIST;
    sattr.value.objlist.count = 64;
    sattr.value.objlist.list = port_list;
    status = switch_api->get_switch_attribute(switch_id, 1, &sattr);
    check("get_switch_attribute(PORT_LIST) (for stp)", status);
    if (status != SAI_STATUS_SUCCESS || sattr.value.objlist.count == 0) {
        g_failures++;
        return;
    }

    {
        sai_attribute_t battr[2];
        battr[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
        battr[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
        battr[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
        battr[1].value.oid = port_list[0];
        status = bridge_api->create_bridge_port(&bridge_port_id, switch_id, 2, battr);
        check("create_bridge_port (for stp)", status);
        stp_ok = (status == SAI_STATUS_SUCCESS);
    }

    if (stp_ok) {
        status = stp_api->create_stp(&stp_id, switch_id, 0, NULL);
        check("create_stp", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (stp_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_STP_ATTR_BRIDGE_ID;
        status = stp_api->get_stp_attribute(stp_id, 1, &gattr);
        check("get_stp_attribute(BRIDGE_ID)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (stp_ok) {
        sai_attribute_t pattr[3];
        pattr[0].id = SAI_STP_PORT_ATTR_STP;
        pattr[0].value.oid = stp_id;
        pattr[1].id = SAI_STP_PORT_ATTR_BRIDGE_PORT;
        pattr[1].value.oid = bridge_port_id;
        pattr[2].id = SAI_STP_PORT_ATTR_STATE;
        pattr[2].value.s32 = SAI_STP_PORT_STATE_FORWARDING;
        status = stp_api->create_stp_port(&stp_port_id, switch_id, 3, pattr);
        check("create_stp_port(FORWARDING)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }

    if (stp_ok) {
        sai_attribute_t gattr;
        gattr.id = SAI_STP_PORT_ATTR_STATE;
        status = stp_api->get_stp_port_attribute(stp_port_id, 1, &gattr);
        check("get_stp_port_attribute(STATE)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS) &&
            (gattr.value.s32 == SAI_STP_PORT_STATE_FORWARDING);
    }

    if (stp_ok) {
        sai_attribute_t sattr2;
        sattr2.id = SAI_STP_PORT_ATTR_STATE;
        sattr2.value.s32 = SAI_STP_PORT_STATE_BLOCKING;
        status = stp_api->set_stp_port_attribute(stp_port_id, &sattr2);
        check("set_stp_port_attribute(STATE=BLOCKING)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);

        sattr2.id = SAI_STP_PORT_ATTR_STATE;
        status = stp_api->get_stp_port_attribute(stp_port_id, 1, &sattr2);
        check("get_stp_port_attribute(STATE) (after set)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS) &&
            (sattr2.value.s32 == SAI_STP_PORT_STATE_BLOCKING);
    }

    if (stp_ok) {
        sai_object_id_t members[8];
        sai_attribute_t gattr;
        gattr.id = SAI_STP_ATTR_PORT_LIST;
        gattr.value.objlist.count = 8;
        gattr.value.objlist.list = members;
        status = stp_api->get_stp_attribute(stp_id, 1, &gattr);
        check("get_stp_attribute(PORT_LIST)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS) &&
            (gattr.value.objlist.count == 1) && (members[0] == stp_port_id);
    }

    if (stp_port_id != SAI_NULL_OBJECT_ID) {
        status = stp_api->remove_stp_port(stp_port_id);
        check("remove_stp_port", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (stp_id != SAI_NULL_OBJECT_ID) {
        status = stp_api->remove_stp(stp_id);
        check("remove_stp", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }
    if (bridge_port_id != SAI_NULL_OBJECT_ID) {
        status = bridge_api->remove_bridge_port(bridge_port_id);
        check("remove_bridge_port (for stp)", status);
        stp_ok = stp_ok && (status == SAI_STATUS_SUCCESS);
    }

    printf("SAI-STP-TEST-RESULT: %s\n", stp_ok ? "OK" : "FAILED");
}

int main(void)
{
    sai_status_t status;
    sai_switch_api_t *switch_api = NULL;
    sai_object_id_t switch_id = SAI_NULL_OBJECT_ID;
    sai_attribute_t attr;
    sai_api_version_t version;

    sai_service_method_table_t services = {0};

    status = sai_api_initialize(0, &services);
    printf("sai_api_initialize: %d\n", status);
    if (status != SAI_STATUS_SUCCESS) {
        return 1;
    }

    status = sai_query_api_version(&version);
    printf("sai_query_api_version: %d (version=%llu)\n", status,
           (unsigned long long)version);

    status = sai_api_query(SAI_API_SWITCH, (void **)&switch_api);
    printf("sai_api_query(SAI_API_SWITCH): %d\n", status);
    if (status != SAI_STATUS_SUCCESS || switch_api == NULL ||
        switch_api->create_switch == NULL) {
        return 1;
    }

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    status = switch_api->create_switch(&switch_id, 1, &attr);
    printf("create_switch: %d (switch_id=0x%llx)\n", status,
           (unsigned long long)switch_id);

    if (status == SAI_STATUS_SUCCESS) {
        printf("SAI-TEST-RESULT: OK (switch created)\n");

        printf("sai_object_type_query(switch_id): %d (want %d)\n",
               sai_object_type_query(switch_id), SAI_OBJECT_TYPE_SWITCH);
        printf("sai_switch_id_query(switch_id): 0x%llx (want same)\n",
               (unsigned long long)sai_switch_id_query(switch_id));

        test_port(switch_id);
        test_qsfp_bringup(switch_id, 49, "PORT49");
        /* Front-panel port 50, BCM port 53 -- SR4/fibre (QSFP-40G-SR-BD,
         * confirmed via this chassis's own NX-OS transceiver EEPROM read),
         * not DAC/CR4 like port 49. qsfp_cr4_53 is intentionally absent
         * from config.bcm so nosaic_set_port_attribute takes the SR4
         * branch (autoneg off) instead of forcing CR4 onto an optic. */
        test_qsfp_bringup(switch_id, 53, "PORT53");
        test_bridge_vlan_and_fdb(switch_id, -1, "DEFAULT");
        /* Port 53/front-panel 50 only just started linking this session
         * (see config.bcm's xgxs_rx/tx_lane_map_53.0 comment) -- exercise
         * bridge/VLAN/FDB on that exact cage too, not just whichever port
         * PORT_LIST happens to sort first. */
        test_bridge_vlan_and_fdb(switch_id, 53, "PORT53");
        test_l3(switch_id);
        test_hostif(switch_id);
        test_stp(switch_id);
    } else {
        printf("SAI-TEST-RESULT: FAILED (status=%d)\n", status);
        return 1;
    }

    return (g_failures == 0) ? 0 : 1;
}
