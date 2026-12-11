/* sai_policer_api_t: policer objects, as used by SONiC's CoPP (one
 * policer per hostif trap group).
 *
 * What a policer becomes in hardware: nothing on its own. When a hostif
 * trap group points at it, sai_hostif.c shapes that group's CPU queue
 * (nosaic_trap_queue_rates_apply): the queue's rate is the sum of the CIRs
 * of every policed group on it, in packets/s for a PACKETS meter or the
 * equivalent kbit/s for a BYTES meter, through the CPU port's MMU shaper
 * (bcm_cosq_port_bandwidth_set, the same bucket bcm_rx_cos_rate_set uses
 * on TD2).
 *
 * That is an approximation of SAI's model and is stated as such:
 *   - the limit is per CPU queue, shared by the groups on it, not per group;
 *   - it shapes (queues, then drops at the buffer) rather than meters with
 *     colour actions -- GREEN/YELLOW/RED actions, PIR/PBS and MODE are
 *     stored and read back but don't change the hardware;
 *   - only traffic the chip actually puts in that queue is limited. Traps
 *     whose type has no rx reason to map a queue onto (sai_hostif.c) land
 *     in the default CPU queue, so they fall under the queue-0 (default
 *     group) rate instead.
 * Policer stats: NOT_IMPLEMENTED.
 */
#include "sai_nosaic_internal.h"

#include <string.h>

#define NOSAIC_MAX_POLICER 32

typedef struct {
    int used;
    sai_meter_type_t meter_type;
    sai_policer_mode_t mode;
    sai_policer_color_source_t color_source;
    uint64_t cbs, cir, pbs, pir;
    sai_packet_action_t green, yellow, red;
} nosaic_policer_t;

static nosaic_policer_t g_policer[NOSAIC_MAX_POLICER];

static nosaic_policer_t *nosaic_policer_get(sai_object_id_t oid)
{
    uint64_t idx;
    if (NOSAIC_OID_TYPE(oid) != SAI_OBJECT_TYPE_POLICER) {
        return NULL;
    }
    idx = NOSAIC_OID_HANDLE(oid);
    if (idx >= NOSAIC_MAX_POLICER || !g_policer[idx].used) {
        return NULL;
    }
    return &g_policer[idx];
}

int nosaic_policer_rate(sai_object_id_t oid, uint64_t *cir, int *packets)
{
    nosaic_policer_t *p = nosaic_policer_get(oid);
    if (p == NULL) {
        return -1;
    }
    *cir = p->cir;
    *packets = (p->meter_type == SAI_METER_TYPE_PACKETS);
    return 0;
}

static sai_status_t nosaic_policer_set_one(nosaic_policer_t *p, const sai_attribute_t *a)
{
    switch (a->id) {
    case SAI_POLICER_ATTR_METER_TYPE:
        if (a->value.s32 != SAI_METER_TYPE_PACKETS && a->value.s32 != SAI_METER_TYPE_BYTES) {
            return SAI_STATUS_NOT_SUPPORTED;
        }
        p->meter_type = (sai_meter_type_t)a->value.s32;
        break;
    case SAI_POLICER_ATTR_MODE:
        p->mode = (sai_policer_mode_t)a->value.s32;
        break;
    case SAI_POLICER_ATTR_COLOR_SOURCE:
        p->color_source = (sai_policer_color_source_t)a->value.s32;
        break;
    case SAI_POLICER_ATTR_CBS: p->cbs = a->value.u64; break;
    case SAI_POLICER_ATTR_CIR: p->cir = a->value.u64; break;
    case SAI_POLICER_ATTR_PBS: p->pbs = a->value.u64; break;
    case SAI_POLICER_ATTR_PIR: p->pir = a->value.u64; break;
    case SAI_POLICER_ATTR_GREEN_PACKET_ACTION:
        p->green = (sai_packet_action_t)a->value.s32;
        break;
    case SAI_POLICER_ATTR_YELLOW_PACKET_ACTION:
        p->yellow = (sai_packet_action_t)a->value.s32;
        break;
    case SAI_POLICER_ATTR_RED_PACKET_ACTION:
        p->red = (sai_packet_action_t)a->value.s32;
        break;
    default:
        return SAI_STATUS_NOT_SUPPORTED;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_create_policer(sai_object_id_t *policer_id,
        sai_object_id_t switch_id, uint32_t attr_count,
        const sai_attribute_t *attr_list)
{
    nosaic_policer_t p;
    int have_type = 0, have_mode = 0, idx;
    uint32_t i;
    sai_status_t st;

    (void)switch_id;
    if (policer_id == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    memset(&p, 0, sizeof(p));
    p.color_source = SAI_POLICER_COLOR_SOURCE_AWARE;
    p.green = SAI_PACKET_ACTION_FORWARD;
    p.yellow = SAI_PACKET_ACTION_FORWARD;
    p.red = SAI_PACKET_ACTION_FORWARD;
    for (i = 0; i < attr_count; i++) {
        st = nosaic_policer_set_one(&p, &attr_list[i]);
        if (st != SAI_STATUS_SUCCESS) {
            return st == SAI_STATUS_NOT_SUPPORTED ? SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i : st;
        }
        if (attr_list[i].id == SAI_POLICER_ATTR_METER_TYPE) have_type = 1;
        if (attr_list[i].id == SAI_POLICER_ATTR_MODE) have_mode = 1;
    }
    if (!have_type || !have_mode) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    for (idx = 0; idx < NOSAIC_MAX_POLICER; idx++) {
        if (!g_policer[idx].used) {
            break;
        }
    }
    if (idx == NOSAIC_MAX_POLICER) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
    p.used = 1;
    g_policer[idx] = p;
    *policer_id = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_POLICER, 0, idx);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_remove_policer(sai_object_id_t policer_id)
{
    nosaic_policer_t *p = nosaic_policer_get(policer_id);
    if (p == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (nosaic_trap_group_uses_policer(policer_id)) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    p->used = 0;
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_set_policer_attribute(sai_object_id_t policer_id,
        const sai_attribute_t *attr)
{
    nosaic_policer_t *p = nosaic_policer_get(policer_id);
    sai_status_t st;
    if (p == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    st = nosaic_policer_set_one(p, attr);
    if (st != SAI_STATUS_SUCCESS) {
        return st;
    }
    return nosaic_trap_queue_rates_apply();
}

static sai_status_t nosaic_get_policer_attribute(sai_object_id_t policer_id,
        uint32_t attr_count, sai_attribute_t *attr_list)
{
    nosaic_policer_t *p = nosaic_policer_get(policer_id);
    uint32_t i;
    if (p == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
        case SAI_POLICER_ATTR_METER_TYPE: attr_list[i].value.s32 = p->meter_type; break;
        case SAI_POLICER_ATTR_MODE: attr_list[i].value.s32 = p->mode; break;
        case SAI_POLICER_ATTR_COLOR_SOURCE: attr_list[i].value.s32 = p->color_source; break;
        case SAI_POLICER_ATTR_CBS: attr_list[i].value.u64 = p->cbs; break;
        case SAI_POLICER_ATTR_CIR: attr_list[i].value.u64 = p->cir; break;
        case SAI_POLICER_ATTR_PBS: attr_list[i].value.u64 = p->pbs; break;
        case SAI_POLICER_ATTR_PIR: attr_list[i].value.u64 = p->pir; break;
        case SAI_POLICER_ATTR_GREEN_PACKET_ACTION: attr_list[i].value.s32 = p->green; break;
        case SAI_POLICER_ATTR_YELLOW_PACKET_ACTION: attr_list[i].value.s32 = p->yellow; break;
        case SAI_POLICER_ATTR_RED_PACKET_ACTION: attr_list[i].value.s32 = p->red; break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t nosaic_not_implemented_policer(void) { return SAI_STATUS_NOT_IMPLEMENTED; }

sai_policer_api_t nosaic_policer_api = {
    .create_policer        = nosaic_create_policer,
    .remove_policer        = nosaic_remove_policer,
    .set_policer_attribute = nosaic_set_policer_attribute,
    .get_policer_attribute = nosaic_get_policer_attribute,
    .get_policer_stats     = (sai_get_policer_stats_fn)nosaic_not_implemented_policer,
    .get_policer_stats_ext = (sai_get_policer_stats_ext_fn)nosaic_not_implemented_policer,
    .clear_policer_stats   = (sai_clear_policer_stats_fn)nosaic_not_implemented_policer,
};
