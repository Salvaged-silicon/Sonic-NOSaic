/* sai_next_hop_group_api_t: ECMP groups, translated into the egress ECMP
 * objects of bcm_l3_egress_ecmp_*.
 *
 * orchagent creates a group empty, then adds its members one by one
 * (syncd runs without -l, so the bulk member create falls back to single
 * creates), then points routes at it. When a link goes down it removes
 * that member; when the route set changes it removes members and the
 * group.
 *
 * The hardware group exists only while the SAI group has members. TD2
 * keeps an ECMP group's size as count-1, so an "empty" hardware group
 * would still send traffic to whatever the first member slot holds. A
 * route pointing at a group with no members is programmed as a discard
 * instead (sai_route.c), and whenever the group gains its first member
 * or loses its last one, sai_route.c moves every route using it over:
 * nosaic_route_nhg_changed(). On the way down the routes move off before
 * the hardware group is destroyed, so no DEFIP entry ever points at a
 * destroyed group.
 *
 * Every membership change rewrites the whole member list in one
 * bcm_l3_egress_ecmp_create(REPLACE | WITH_ID) call. A member's WEIGHT is
 * applied by repeating its egress object that many times (TD2 ECMP has no
 * per-member weight), capped at the group's max_paths.
 *
 * Object handles: a group's handle is its slot in g_nhg[], a member's its
 * slot in g_nhgm[] -- the hardware ECMP interface id changes as the
 * group is created and destroyed, so it can't be the handle.
 */
#include "sai_nosaic_internal.h"

#include <bcm/l3.h>
#include <bcm/error.h>

#include <string.h>
#include <stdio.h>

#define NOSAIC_MAX_NHG          256
#define NOSAIC_MAX_NHG_MEMBER   4096
#define NOSAIC_NHG_MAX_PATHS    64

typedef struct {
    int used;
    sai_int32_t type;
    int members;            /* SAI members, not hardware paths */
    int hw;                 /* hardware ECMP group exists */
    bcm_if_t ecmp_intf;
} nosaic_nhg_t;

typedef struct {
    int used;
    int group;              /* g_nhg[] index */
    sai_object_id_t next_hop;
    uint32_t weight;
} nosaic_nhgm_t;

static nosaic_nhg_t g_nhg[NOSAIC_MAX_NHG];
static nosaic_nhgm_t g_nhgm[NOSAIC_MAX_NHG_MEMBER];

static nosaic_nhg_t *nosaic_nhg_get(sai_object_id_t oid, int *idx)
{
    uint64_t h;
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_NEXT_HOP_GROUP) {
        return NULL;
    }
    h = NOSAIC_OID_HANDLE(oid);
    if (h >= NOSAIC_MAX_NHG || !g_nhg[h].used) {
        return NULL;
    }
    if (idx) {
        *idx = (int)h;
    }
    return &g_nhg[h];
}

static nosaic_nhgm_t *nosaic_nhgm_get(sai_object_id_t oid)
{
    uint64_t h;
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER) {
        return NULL;
    }
    h = NOSAIC_OID_HANDLE(oid);
    if (h >= NOSAIC_MAX_NHG_MEMBER || !g_nhgm[h].used) {
        return NULL;
    }
    return &g_nhgm[h];
}

int nosaic_nhg_target(sai_object_id_t nhg_oid, bcm_if_t *ecmp_intf)
{
    nosaic_nhg_t *g = nosaic_nhg_get(nhg_oid, NULL);
    if (g == NULL) {
        return -1;
    }
    if (!g->hw) {
        return 1;
    }
    *ecmp_intf = g->ecmp_intf;
    return 0;
}

/* Rewrite group gi's hardware state from its member table. */
static sai_status_t nosaic_nhg_sync(int gi)
{
    nosaic_nhg_t *g = &g_nhg[gi];
    bcm_if_t paths[NOSAIC_NHG_MAX_PATHS];
    bcm_l3_egress_ecmp_t ecmp;
    int n = 0, i, rv, was_hw = g->hw;
    uint32_t w;

    for (i = 0; i < NOSAIC_MAX_NHG_MEMBER; i++) {
        if (!g_nhgm[i].used || g_nhgm[i].group != gi) {
            continue;
        }
        for (w = 0; w < (g_nhgm[i].weight ? g_nhgm[i].weight : 1) &&
                    n < NOSAIC_NHG_MAX_PATHS; w++) {
            paths[n++] = (bcm_if_t)NOSAIC_OID_HANDLE(g_nhgm[i].next_hop);
        }
    }

    if (n == 0) {
        if (!was_hw) {
            return SAI_STATUS_SUCCESS;
        }
        /* Routes off the group first, then destroy it. */
        g->hw = 0;
        nosaic_route_nhg_changed(NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, 0, gi));
        bcm_l3_egress_ecmp_t_init(&ecmp);
        ecmp.ecmp_intf = g->ecmp_intf;
        rv = bcm_l3_egress_ecmp_destroy(g_nosaic_switch.bcm_unit, &ecmp);
        if (BCM_FAILURE(rv)) {
            printf("NOSAIC-DIAG: ecmp destroy %d rv=%d (%s)\n",
                   g->ecmp_intf, rv, bcm_errmsg(rv));
            fflush(stdout);
        }
        return SAI_STATUS_SUCCESS;
    }

    bcm_l3_egress_ecmp_t_init(&ecmp);
    ecmp.max_paths = NOSAIC_NHG_MAX_PATHS;
    if (was_hw) {
        ecmp.flags = BCM_L3_REPLACE | BCM_L3_WITH_ID;
        ecmp.ecmp_intf = g->ecmp_intf;
    }
    rv = bcm_l3_egress_ecmp_create(g_nosaic_switch.bcm_unit, &ecmp, n, paths);
    if (BCM_FAILURE(rv)) {
        printf("NOSAIC-DIAG: ecmp %s (%d paths) rv=%d (%s)\n",
               was_hw ? "replace" : "create", n, rv, bcm_errmsg(rv));
        fflush(stdout);
        return nosaic_bcm_rv_to_sai(rv);
    }
    {
        bcm_if_t got[NOSAIC_NHG_MAX_PATHS];
        bcm_l3_egress_ecmp_t chk;
        int cnt = -1, j;
        bcm_l3_egress_ecmp_t_init(&chk);
        chk.ecmp_intf = ecmp.ecmp_intf;
        rv = bcm_l3_egress_ecmp_get(g_nosaic_switch.bcm_unit, &chk,
                                    NOSAIC_NHG_MAX_PATHS, got, &cnt);
        printf("NOSAIC-DIAG: ecmp %d %s: wrote %d, reads back %d (rv=%d):",
               ecmp.ecmp_intf, was_hw ? "replace" : "create", n, cnt, rv);
        for (j = 0; j < cnt && j < 8; j++) {
            printf(" %d", got[j]);
        }
        printf("\n");
        fflush(stdout);
    }
    if (!was_hw) {
        g->ecmp_intf = ecmp.ecmp_intf;
        g->hw = 1;
        nosaic_route_nhg_changed(NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, 0, gi));
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_next_hop_group(
        sai_object_id_t *nhg_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    sai_int32_t type = -1;
    uint32_t i;
    int k;

    (void)switch_id;
    if (nhg_id == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < attr_count; i++) {
        if (attr_list[i].id == SAI_NEXT_HOP_GROUP_ATTR_TYPE) {
            type = attr_list[i].value.s32;
        }
    }
    if (type == -1) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (type != SAI_NEXT_HOP_GROUP_TYPE_ECMP &&
        type != SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP) {
        return SAI_STATUS_NOT_SUPPORTED;
    }
    for (k = 0; k < NOSAIC_MAX_NHG; k++) {
        if (!g_nhg[k].used) {
            break;
        }
    }
    if (k == NOSAIC_MAX_NHG) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
    memset(&g_nhg[k], 0, sizeof(g_nhg[k]));
    g_nhg[k].used = 1;
    g_nhg[k].type = type;
    *nhg_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, 0, k);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_next_hop_group(sai_object_id_t nhg_id)
{
    nosaic_nhg_t *g = nosaic_nhg_get(nhg_id, NULL);
    if (g == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (g->members > 0 || nosaic_route_uses(nhg_id)) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    g->used = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_next_hop_group_attribute(
        sai_object_id_t nhg_id, const sai_attribute_t *attr)
{
    (void)nhg_id;
    (void)attr;
    return SAI_STATUS_NOT_IMPLEMENTED;
}

static sai_status_t nosaic_get_next_hop_group_attribute(
        sai_object_id_t nhg_id, uint32_t attr_count, sai_attribute_t *attr_list)
{
    int gi, i;
    uint32_t a, n;
    nosaic_nhg_t *g = nosaic_nhg_get(nhg_id, &gi);

    if (g == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (a = 0; a < attr_count; a++) {
        switch (attr_list[a].id) {
        case SAI_NEXT_HOP_GROUP_ATTR_TYPE:
            attr_list[a].value.s32 = g->type;
            break;
        case SAI_NEXT_HOP_GROUP_ATTR_NEXT_HOP_COUNT:
            attr_list[a].value.u32 = (uint32_t)g->members;
            break;
        case SAI_NEXT_HOP_GROUP_ATTR_NEXT_HOP_MEMBER_LIST:
            if (attr_list[a].value.objlist.count < (uint32_t)g->members) {
                attr_list[a].value.objlist.count = (uint32_t)g->members;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            n = 0;
            for (i = 0; i < NOSAIC_MAX_NHG_MEMBER; i++) {
                if (g_nhgm[i].used && g_nhgm[i].group == gi) {
                    attr_list[a].value.objlist.list[n++] =
                        NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, 0, i);
                }
            }
            attr_list[a].value.objlist.count = n;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_next_hop_group_member(
        sai_object_id_t *member_id,
        sai_object_id_t switch_id,
        uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    sai_object_id_t group = SAI_NULL_OBJECT_ID, nh = SAI_NULL_OBJECT_ID;
    uint32_t weight = 1, i;
    int gi, k;
    sai_status_t st;

    (void)switch_id;
    if (member_id == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID:
            group = attr_list[i].value.oid;
            break;
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID:
            nh = attr_list[i].value.oid;
            break;
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT:
            weight = attr_list[i].value.u32;
            break;
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_SEQUENCE_ID:
            break; /* order doesn't matter for plain ECMP */
        default:
            break;
        }
    }
    if (group == SAI_NULL_OBJECT_ID || nh == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (nosaic_nhg_get(group, &gi) == NULL) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    if (NOSAIC_OID_TYPE(nh) != SAI_OBJECT_TYPE_NEXT_HOP) {
        return SAI_STATUS_NOT_SUPPORTED;
    }
    for (k = 0; k < NOSAIC_MAX_NHG_MEMBER; k++) {
        if (!g_nhgm[k].used) {
            break;
        }
    }
    if (k == NOSAIC_MAX_NHG_MEMBER) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
    g_nhgm[k].used = 1;
    g_nhgm[k].group = gi;
    g_nhgm[k].next_hop = nh;
    g_nhgm[k].weight = weight;
    st = nosaic_nhg_sync(gi);
    if (st != SAI_STATUS_SUCCESS) {
        g_nhgm[k].used = 0;
        return st;
    }
    g_nhg[gi].members++;
    *member_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, 0, k);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_next_hop_group_member(sai_object_id_t member_id)
{
    nosaic_nhgm_t *m = nosaic_nhgm_get(member_id);
    sai_status_t st;

    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    m->used = 0;
    st = nosaic_nhg_sync(m->group);
    if (st != SAI_STATUS_SUCCESS) {
        m->used = 1;
        return st;
    }
    g_nhg[m->group].members--;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_next_hop_group_member_attribute(
        sai_object_id_t member_id, const sai_attribute_t *attr)
{
    nosaic_nhgm_t *m = nosaic_nhgm_get(member_id);
    uint32_t old;
    sai_status_t st;

    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (attr == NULL || attr->id != SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    old = m->weight;
    m->weight = attr->value.u32;
    st = nosaic_nhg_sync(m->group);
    if (st != SAI_STATUS_SUCCESS) {
        m->weight = old;
    }
    return st;
}

static sai_status_t nosaic_get_next_hop_group_member_attribute(
        sai_object_id_t member_id, uint32_t attr_count, sai_attribute_t *attr_list)
{
    nosaic_nhgm_t *m = nosaic_nhgm_get(member_id);
    uint32_t a;

    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (a = 0; a < attr_count; a++) {
        switch (attr_list[a].id) {
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID:
            attr_list[a].value.oid =
                NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, 0, m->group);
            break;
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID:
            attr_list[a].value.oid = m->next_hop;
            break;
        case SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT:
            attr_list[a].value.u32 = m->weight;
            break;
        default:
            return SAI_STATUS_NOT_IMPLEMENTED;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_next_hop_group_api_t nosaic_next_hop_group_api = {
    .create_next_hop_group               = nosaic_create_next_hop_group,
    .remove_next_hop_group               = nosaic_remove_next_hop_group,
    .set_next_hop_group_attribute        = nosaic_set_next_hop_group_attribute,
    .get_next_hop_group_attribute        = nosaic_get_next_hop_group_attribute,
    .create_next_hop_group_member        = nosaic_create_next_hop_group_member,
    .remove_next_hop_group_member        = nosaic_remove_next_hop_group_member,
    .set_next_hop_group_member_attribute = nosaic_set_next_hop_group_member_attribute,
    .get_next_hop_group_member_attribute = nosaic_get_next_hop_group_member_attribute,
};
