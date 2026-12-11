/* QoS and buffers: SAI_API_QUEUE, SCHEDULER_GROUP, SCHEDULER, WRED,
 * QOS_MAP and BUFFER (pools, profiles, ingress priority groups), plus the
 * port's QOS_* attributes (sai_port.c hands those to nosaic_qos_port_attr).
 *
 * The chip stays in the SDK's default (non-ETS) cosq mode: every front port
 * has NUM_COS classes, each with one unicast and one multicast queue, and
 * the legacy per-port, per-class calls (bcm_cosq_gport_sched_set,
 * bcm_cosq_port_bandwidth_set, bcm_cosq_gport_discard_set,
 * bcm_cosq_mapping_set) program them. Creating a cosq gport tree would put
 * the whole unit into ETS mode, which nothing here needs.
 *
 * What SAI sees, per front port (CPU port: none):
 *   - queues: UC 0..7 then MC 0..7 (QOS_QUEUE_LIST in that order, so
 *     CONFIG_DB's QUEUE|EthernetN|0-7 are the unicast queues);
 *   - scheduler groups: one root (level 0) whose children are 8 class
 *     groups (level 1); class group i's children are UC i and MC i, so a
 *     scheduler QosOrch applies to queue i's group programs class i;
 *   - ingress priority groups: 8.
 *
 * In hardware:
 *   - scheduler on a class group: STRICT = weight 0 (the SDK's strict
 *     setting), WRR / DWRR with SCHEDULING_WEIGHT; MAX/MIN_BANDWIDTH_RATE
 *     (bytes/s) as the class's shaper and guarantee, burst sizes as the
 *     class's BandwidthBurstMax/Min; a PACKETS meter with rates is refused. TD2 has one RR mode per port, so
 *     WRR and DWRR classes on one port end up all as the last one set.
 *     Scheduler on the port / root group: the port's egress shaper.
 *   - WRED on a unicast queue: green/yellow/red curves for TCP and non-TCP
 *     traffic, bytes, ECN marking when ECN_MARK_MODE isn't NONE. Multicast
 *     queues have no WRED on this chip: refused unless null.
 *   - QoS maps on a port: DSCP_TO_TC and DOT1P_TO_TC as bcm_qos ingress
 *     maps (TRUST_DSCP_PTR / TRUST_DOT1P_PTR, DSCP trust switched on with
 *     the DSCP map), TC_TO_QUEUE through bcm_cosq_port_mapping_set (both
 *     queue types). TD2 picks the TC->queue map by the packet's INGRESS
 *     port, not the egress port SAI binds it to (verified on hardware):
 *     with the same map on every port, as SONiC configures it, that's the
 *     same thing. TC_TO_PRIORITY_GROUP and the PFC maps are stored only: no PFC
 *     or lossless classes here, and PRIORITY_FLOW_CONTROL refuses non-zero.
 *     Switch-level DSCP_TO_TC isn't offered (attribute capability says no).
 *   - Buffers: pools and profiles are stored and read back. A profile on a
 *     queue sets that queue's guaranteed (min) bytes and, for a static
 *     profile, its shared limit; DYNAMIC profiles turn the dynamic
 *     threshold on but keep the chip's alpha (the alpha registers are only
 *     reachable through queue gports, i.e. ETS mode). Profiles on PGs and
 *     the port's buffer profile lists are stored only.
 * Queue stats: packets/bytes out and dropped per queue (tail and WRED
 * drops), current and peak occupancy. PG and pool stats: not supported.
 * Needs bcm_num_cos=8 in config.bcm (the SDK defaults to 4); checked and
 * logged on first use.
 *
 * Debug: while /tmp/nosaic_qdbg holds bcm port numbers, each flex-counter
 * poll of such a port's queue 0 logs every MMU drop counter for it.
 */
#include "sai_nosaic_internal.h"

#include <bcm/cosq.h>
#include <bcm/qos.h>
#include <bcm/port.h>
#include <bcm/error.h>
#include <soc/counter.h>
#include <bcm_int/esw/trident2.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define NQ_PORT     256
#define NCOS        8
#define NQ          (2 * NCOS)  /* UC 0-7, MC 0-7 */
#define NPG         8
#define NGRP        (1 + NCOS)
#define NTC         16

#define MAX_MAP     64
#define MAX_MAP_ENT 128
#define MAX_SCHED   64
#define MAX_WRED    32
#define MAX_POOL    16
#define MAX_PROF    64
#define MAX_PLIST   8

#define TD2_CELL_BYTES   208
#define TD2_CELL_MAX     0x1ffff

/* ---- objects ---------------------------------------------------------- */

typedef struct {
    int used;
    sai_qos_map_type_t type;
    uint32_t n;
    sai_qos_map_t ent[MAX_MAP_ENT];
    int hw;                 /* bcm qos map id for DSCP/DOT1P maps, else -1 */
} qmap_t;

typedef struct {
    int used;
    sai_scheduling_type_t type;
    uint8_t weight;
    sai_meter_type_t meter;
    uint64_t min_rate, min_burst, max_rate, max_burst;
} sched_t;

typedef struct {
    int used;
    bool en[3];             /* green, yellow, red */
    uint32_t min[3], max[3], prob[3];
    uint8_t weight;
    sai_ecn_mark_mode_t ecn;
} wred_t;

typedef struct {
    int used;
    sai_buffer_pool_type_t type;
    uint64_t size, xoff;
    sai_buffer_pool_threshold_mode_t mode;
} pool_t;

typedef struct {
    int used;
    sai_object_id_t pool;
    uint64_t size, xoff, xon, xon_offset, static_th;
    int8_t dyn_th;
    sai_buffer_profile_threshold_mode_t mode;
    int mode_set;
    sai_packet_action_t fail_action;
} prof_t;

static qmap_t  g_map[MAX_MAP];
static sched_t g_sched[MAX_SCHED];
static wred_t  g_wred[MAX_WRED];
static pool_t  g_pool[MAX_POOL];
static prof_t  g_prof[MAX_PROF];

/* Port-level QoS map attributes, in this order. */
enum { PM_DSCP_TC, PM_DOT1P_TC, PM_TC_Q, PM_TC_PG, PM_PFC_PG, PM_PFC_Q, PM_N };

typedef struct {
    int saved;                      /* defaults below captured */
    int def_mode[NCOS], def_weight[NCOS];
    uint32 def_kmin[NCOS], def_kmax[NCOS], def_flags[NCOS];
    bcm_cos_queue_t def_tcq[NTC];
    int buf_saved[NQ];
    int def_qmin[NQ], def_qshared[NQ], def_qdyn[NQ];

    sai_object_id_t map[PM_N];
    sai_object_id_t port_sched;     /* port attr and root group */
    sai_object_id_t grp_sched[NCOS];
    sai_object_id_t q_wred[NQ];
    sai_object_id_t q_buf[NQ];
    sai_object_id_t pg_buf[NPG];
    sai_object_id_t ing_list[MAX_PLIST], egr_list[MAX_PLIST];
    uint32_t ing_n, egr_n;
    /* read-and-clear baselines for queue counters */
    uint64_t base[NQ][4];
} qport_t;

static qport_t g_qp[NQ_PORT];

#define UNIT (g_nosaic_switch.bcm_unit)

static void qlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- oid helpers ------------------------------------------------------ */

#define POOL_OID(t, i) NOSAIC_OID_MAKE((t), 0, (uint64_t)(i) + 1)

static int idx_of(sai_object_id_t oid, sai_object_type_t t, int max)
{
    uint64_t h;
    if (NOSAIC_OID_TYPE(oid) != t) {
        return -1;
    }
    h = NOSAIC_OID_HANDLE(oid);
    if (h == 0 || h > (uint64_t)max) {
        return -1;
    }
    return (int)(h - 1);
}

static qmap_t *map_get(sai_object_id_t o)
{
    int i = idx_of(o, SAI_OBJECT_TYPE_QOS_MAP, MAX_MAP);
    return (i >= 0 && g_map[i].used) ? &g_map[i] : NULL;
}
static sched_t *sched_get(sai_object_id_t o)
{
    int i = idx_of(o, SAI_OBJECT_TYPE_SCHEDULER, MAX_SCHED);
    return (i >= 0 && g_sched[i].used) ? &g_sched[i] : NULL;
}
static wred_t *wred_get(sai_object_id_t o)
{
    int i = idx_of(o, SAI_OBJECT_TYPE_WRED, MAX_WRED);
    return (i >= 0 && g_wred[i].used) ? &g_wred[i] : NULL;
}
static pool_t *pool_get(sai_object_id_t o)
{
    int i = idx_of(o, SAI_OBJECT_TYPE_BUFFER_POOL, MAX_POOL);
    return (i >= 0 && g_pool[i].used) ? &g_pool[i] : NULL;
}
static prof_t *prof_get(sai_object_id_t o)
{
    int i = idx_of(o, SAI_OBJECT_TYPE_BUFFER_PROFILE, MAX_PROF);
    return (i >= 0 && g_prof[i].used) ? &g_prof[i] : NULL;
}

/* The model above assumes the SDK runs NCOS classes per port (config.bcm
 * bcm_num_cos=8); say so loudly once if it doesn't. */
static void ncos_check(void)
{
    static int done;
    int n = -1;
    if (done || !g_nosaic_switch.attached) {
        return;
    }
    done = 1;
    if (BCM_FAILURE(bcm_cosq_config_get(UNIT, &n)) || n != NCOS) {
        qlog("WARNING: SDK has %d classes per port, this library models %d "
             "(set bcm_num_cos=%d in config.bcm); queues >= %d won't work",
             n, NCOS, NCOS, n);
    } else {
        qlog("%d classes per port", n);
    }
}

static int port_ok(bcm_port_t p)
{
    return p > 0 && p < NQ_PORT &&
           BCM_PBMP_MEMBER(g_nosaic_switch.front_panel_ports, p);
}

/* queue: port<<8 | mc<<4 | cos */
static sai_object_id_t queue_oid(bcm_port_t p, int qi)
{
    return NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_QUEUE, 0,
                           ((uint64_t)p << 8) | ((qi >= NCOS) << 4) | (qi % NCOS));
}
static int queue_from_oid(sai_object_id_t o, bcm_port_t *p, int *qi)
{
    uint64_t h = NOSAIC_OID_HANDLE(o);
    if (NOSAIC_OID_TYPE(o) != SAI_OBJECT_TYPE_QUEUE) {
        return -1;
    }
    *p = (bcm_port_t)(h >> 8);
    *qi = (int)(((h >> 4) & 1) * NCOS + (h & 0xf));
    return (port_ok(*p) && (h & 0xf) < NCOS && ((h >> 4) & 0xe) == 0) ? 0 : -1;
}

/* scheduler group: port<<8 | level<<4 | idx; root is level 0 idx 0 */
static sai_object_id_t grp_oid(bcm_port_t p, int g)
{
    uint64_t h = ((uint64_t)p << 8) | (g == 0 ? 0 : (0x10 | (uint64_t)(g - 1)));
    return NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_SCHEDULER_GROUP, 0, h);
}
static int grp_from_oid(sai_object_id_t o, bcm_port_t *p, int *g)
{
    uint64_t h = NOSAIC_OID_HANDLE(o);
    if (NOSAIC_OID_TYPE(o) != SAI_OBJECT_TYPE_SCHEDULER_GROUP) {
        return -1;
    }
    *p = (bcm_port_t)(h >> 8);
    if ((h & 0xff) == 0) {
        *g = 0;
    } else if ((h & 0xf0) == 0x10 && (h & 0xf) < NCOS) {
        *g = 1 + (int)(h & 0xf);
    } else {
        return -1;
    }
    return port_ok(*p) ? 0 : -1;
}

static sai_object_id_t pg_oid(bcm_port_t p, int pg)
{
    return NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP, 0,
                           ((uint64_t)p << 8) | (uint64_t)pg);
}
static int pg_from_oid(sai_object_id_t o, bcm_port_t *p, int *pg)
{
    uint64_t h = NOSAIC_OID_HANDLE(o);
    if (NOSAIC_OID_TYPE(o) != SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP) {
        return -1;
    }
    *p = (bcm_port_t)(h >> 8);
    *pg = (int)(h & 0xff);
    return (port_ok(*p) && *pg < NPG) ? 0 : -1;
}

static sai_status_t objlist_out(sai_object_list_t *l, const sai_object_id_t *v,
                                uint32_t n)
{
    uint32_t i;
    if (l->count < n || (n > 0 && l->list == NULL)) {
        l->count = n;
        return SAI_STATUS_BUFFER_OVERFLOW;
    }
    for (i = 0; i < n; i++) {
        l->list[i] = v[i];
    }
    l->count = n;
    return SAI_STATUS_SUCCESS;
}

static bcm_gport_t lgport(bcm_port_t p)
{
    bcm_gport_t g;
    BCM_GPORT_LOCAL_SET(g, p);
    return g;
}

static void qlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("NOSAIC-QOS: ");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

/* Capture the SDK's defaults for a port before the first change, so
 * unbinding restores them. */
static void port_save(bcm_port_t p)
{
    qport_t *q = &g_qp[p];
    int c;
    if (q->saved) {
        return;
    }
    for (c = 0; c < NCOS; c++) {
        if (BCM_FAILURE(bcm_cosq_gport_sched_get(UNIT, p, c, &q->def_mode[c],
                                                 &q->def_weight[c]))) {
            q->def_mode[c] = BCM_COSQ_WEIGHTED_ROUND_ROBIN;
            q->def_weight[c] = 1;
        }
        if (BCM_FAILURE(bcm_cosq_port_bandwidth_get(UNIT, p, c, &q->def_kmin[c],
                                                    &q->def_kmax[c],
                                                    &q->def_flags[c]))) {
            q->def_kmin[c] = q->def_kmax[c] = q->def_flags[c] = 0;
        }
    }
    for (c = 0; c < NTC; c++) {
        if (BCM_FAILURE(bcm_cosq_port_mapping_get(UNIT, p, c, &q->def_tcq[c]))) {
            q->def_tcq[c] = c * NCOS / NTC;
        }
    }
    q->saved = 1;
}

/* ---- scheduler application -------------------------------------------- */

static uint32 bytes_to_kbits(uint64_t b)
{
    uint64_t k = (b * 8 + 999) / 1000;
    return k > 0xffffffffULL ? 0xffffffffU : (uint32)k;
}

static sai_status_t sched_apply_class(bcm_port_t p, int c, sched_t *s)
{
    qport_t *q = &g_qp[p];
    int rv, mode, weight;
    uint32 kmin, kmax;

    port_save(p);
    if (s == NULL) {
        mode = q->def_mode[c];
        weight = q->def_weight[c];
        kmin = q->def_kmin[c];
        kmax = q->def_kmax[c];
    } else {
        if (s->type == SAI_SCHEDULING_TYPE_STRICT) {
            mode = BCM_COSQ_STRICT;
            weight = 0;
        } else {
            mode = s->type == SAI_SCHEDULING_TYPE_DWRR ? BCM_COSQ_DEFICIT_ROUND_ROBIN
                                                       : BCM_COSQ_WEIGHTED_ROUND_ROBIN;
            weight = s->weight ? s->weight : 1;
        }
        if (s->meter == SAI_METER_TYPE_PACKETS && (s->min_rate || s->max_rate)) {
            return SAI_STATUS_NOT_SUPPORTED; /* packet-rate class shaping */
        } else {
            kmin = bytes_to_kbits(s->min_rate);
            kmax = bytes_to_kbits(s->max_rate);
        }
    }
    rv = bcm_cosq_gport_sched_set(UNIT, p, c, mode, weight);
    if (BCM_FAILURE(rv)) {
        qlog("sched_set port %d cos %d mode %d w %d: %s", p, c, mode, weight,
             bcm_errmsg(rv));
        return nosaic_bcm_rv_to_sai(rv);
    }
    rv = bcm_cosq_port_bandwidth_set(UNIT, p, c, kmin, kmax,
                                     s ? 0 : q->def_flags[c]);
    if (BCM_FAILURE(rv)) {
        qlog("bandwidth_set port %d cos %d %u/%u: %s", p, c, kmin, kmax,
             bcm_errmsg(rv));
        return nosaic_bcm_rv_to_sai(rv);
    }
    {
        int m2 = -1, w2 = -1;
        uint32 a = 0, b = 0, f = 0;
        bcm_cosq_gport_sched_get(UNIT, p, c, &m2, &w2);
        bcm_cosq_port_bandwidth_get(UNIT, p, c, &a, &b, &f);
        qlog("port %d cos %d: sched mode %d weight %d, kbit/s min %u max %u", p, c,
             m2, w2, a, b);
    }
    if (s != NULL && (s->max_burst || s->min_burst)) {
        rv = bcm_cosq_control_set(UNIT, p, c, bcmCosqControlBandwidthBurstMax,
                                  (int)bytes_to_kbits(s->max_burst));
        if (BCM_SUCCESS(rv) && s->min_burst) {
            rv = bcm_cosq_control_set(UNIT, p, c, bcmCosqControlBandwidthBurstMin,
                                      (int)bytes_to_kbits(s->min_burst));
        }
        if (BCM_FAILURE(rv)) {
            qlog("burst port %d cos %d: %s", p, c, bcm_errmsg(rv));
            return nosaic_bcm_rv_to_sai(rv);
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t sched_apply_port(bcm_port_t p, sched_t *s)
{
    uint32 k = 0, b = 0;
    int rv;
    if (s != NULL && s->meter != SAI_METER_TYPE_PACKETS) {
        k = bytes_to_kbits(s->max_rate);
        b = bytes_to_kbits(s->max_burst);
        if (k && !b) {
            b = k / 10 > 64 ? k / 10 : 64; /* ~100 ms worth, at least 64 kbit */
        }
    }
    rv = bcm_port_rate_egress_set(UNIT, p, k, b);
    if (BCM_FAILURE(rv)) {
        qlog("rate_egress_set port %d %u/%u: %s", p, k, b, bcm_errmsg(rv));
    } else {
        uint32 k2 = 0, b2 = 0;
        bcm_port_rate_egress_get(UNIT, p, &k2, &b2);
        qlog("port %d egress shaper kbit/s %u burst %u", p, k2, b2);
    }
    return nosaic_bcm_rv_to_sai(rv);
}

/* Reprogram everything bound to scheduler s (after a set). */
static sai_status_t sched_reapply(sai_object_id_t so)
{
    bcm_port_t p;
    int c;
    sai_status_t st, ret = SAI_STATUS_SUCCESS;
    for (p = 1; p < NQ_PORT; p++) {
        if (!port_ok(p)) {
            continue;
        }
        if (g_qp[p].port_sched == so) {
            st = sched_apply_port(p, sched_get(so));
            if (st != SAI_STATUS_SUCCESS) {
                ret = st;
            }
        }
        for (c = 0; c < NCOS; c++) {
            if (g_qp[p].grp_sched[c] == so) {
                st = sched_apply_class(p, c, sched_get(so));
                if (st != SAI_STATUS_SUCCESS) {
                    ret = st;
                }
            }
        }
    }
    return ret;
}

static int sched_in_use(sai_object_id_t so)
{
    bcm_port_t p;
    int c;
    for (p = 1; p < NQ_PORT; p++) {
        if (g_qp[p].port_sched == so) {
            return 1;
        }
        for (c = 0; c < NCOS; c++) {
            if (g_qp[p].grp_sched[c] == so) {
                return 1;
            }
        }
    }
    return 0;
}

/* ---- WRED application ------------------------------------------------- */

static sai_status_t wred_apply(bcm_port_t p, int c, wred_t *w)
{
    static const uint32 color[3] = {
        BCM_COSQ_DISCARD_COLOR_GREEN, BCM_COSQ_DISCARD_COLOR_YELLOW,
        BCM_COSQ_DISCARD_COLOR_RED };
    bcm_cosq_gport_discard_t d;
    int k, tcp, rv, any = 0;

    if (w != NULL) {
        for (k = 0; k < 3; k++) {
            any |= w->en[k];
        }
    }
    for (tcp = 0; tcp < 2; tcp++) {
        for (k = 0; k < 3; k++) {
            bcm_cosq_gport_discard_t_init(&d);
            d.flags = BCM_COSQ_DISCARD_BYTES | color[k] |
                      (tcp ? BCM_COSQ_DISCARD_TCP : BCM_COSQ_DISCARD_NONTCP);
            if (any) {
                d.flags |= BCM_COSQ_DISCARD_ENABLE;
                if (w->ecn != SAI_ECN_MARK_MODE_NONE) {
                    d.flags |= BCM_COSQ_DISCARD_MARK_CONGESTION;
                }
                d.gain = w->weight > 15 ? 15 : w->weight;
            }
            if (any && w->en[k]) {
                d.min_thresh = (int)w->min[k];
                d.max_thresh = (int)w->max[k];
                d.drop_probability = (int)w->prob[k];
            } else {
                /* colour off: a curve that never drops */
                d.min_thresh = d.max_thresh = TD2_CELL_MAX * TD2_CELL_BYTES;
                d.drop_probability = 0;
            }
            rv = bcm_cosq_gport_discard_set(UNIT, lgport(p), c, &d);
            if (BCM_FAILURE(rv)) {
                qlog("discard_set port %d cos %d flags 0x%x %d-%d/%d: %s", p, c,
                     d.flags, d.min_thresh, d.max_thresh, d.drop_probability,
                     bcm_errmsg(rv));
                return nosaic_bcm_rv_to_sai(rv);
            }
        }
    }
    bcm_cosq_gport_discard_t_init(&d);
    d.flags = BCM_COSQ_DISCARD_BYTES | BCM_COSQ_DISCARD_COLOR_GREEN | BCM_COSQ_DISCARD_TCP;
    if (BCM_SUCCESS(bcm_cosq_gport_discard_get(UNIT, lgport(p), c, &d))) {
        qlog("port %d cos %d: wred green/tcp flags 0x%x %d-%d bytes p%d gain %d", p, c,
             d.flags, d.min_thresh, d.max_thresh, d.drop_probability, d.gain);
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t wred_reapply(sai_object_id_t wo)
{
    bcm_port_t p;
    int c;
    sai_status_t st, ret = SAI_STATUS_SUCCESS;
    for (p = 1; p < NQ_PORT; p++) {
        for (c = 0; c < NCOS; c++) {
            if (port_ok(p) && g_qp[p].q_wred[c] == wo) {
                st = wred_apply(p, c, wred_get(wo));
                if (st != SAI_STATUS_SUCCESS) {
                    ret = st;
                }
            }
        }
    }
    return ret;
}

/* ---- buffer profile on a queue ---------------------------------------- */

static sai_status_t qbuf_apply(bcm_port_t p, int qi, prof_t *f)
{
    qport_t *q = &g_qp[p];
    int mc = qi >= NCOS, c = qi % NCOS, rv;
    bcm_cosq_control_t tmin = mc ? bcmCosqControlEgressMCQueueMinLimitBytes
                                 : bcmCosqControlEgressUCQueueMinLimitBytes;
    bcm_cosq_control_t tsh = mc ? bcmCosqControlEgressMCQueueSharedLimitBytes
                                : bcmCosqControlEgressUCQueueSharedLimitBytes;
    bcm_cosq_control_t tdyn = mc ? bcmCosqControlEgressMCSharedDynamicEnable
                                 : bcmCosqControlEgressUCSharedDynamicEnable;
    int vmin, vsh, vdyn;

    if (!q->buf_saved[qi]) {
        if (BCM_FAILURE(bcm_cosq_control_get(UNIT, p, c, tmin, &q->def_qmin[qi])) ||
            BCM_FAILURE(bcm_cosq_control_get(UNIT, p, c, tdyn, &q->def_qdyn[qi])) ||
            BCM_FAILURE(bcm_cosq_control_get(UNIT, p, c, tsh, &q->def_qshared[qi]))) {
            qlog("buffer defaults unreadable on port %d queue %d", p, qi);
            return SAI_STATUS_NOT_SUPPORTED;
        }
        q->buf_saved[qi] = 1;
    }
    if (f == NULL) {
        vmin = q->def_qmin[qi];
        vdyn = q->def_qdyn[qi];
        vsh = q->def_qshared[qi];
    } else {
        int dynamic = f->mode_set ? f->mode == SAI_BUFFER_PROFILE_THRESHOLD_MODE_DYNAMIC
                                  : (pool_get(f->pool) == NULL ||
                                     pool_get(f->pool)->mode ==
                                         SAI_BUFFER_POOL_THRESHOLD_MODE_DYNAMIC);
        vmin = (int)f->size;
        vdyn = dynamic;
        vsh = dynamic ? q->def_qshared[qi] : (int)f->static_th;
    }
    rv = bcm_cosq_control_set(UNIT, p, c, tmin, vmin);
    if (BCM_SUCCESS(rv)) {
        rv = bcm_cosq_control_set(UNIT, p, c, tdyn, vdyn);
    }
    if (BCM_SUCCESS(rv) && !vdyn) {
        rv = bcm_cosq_control_set(UNIT, p, c, tsh, vsh);
    }
    if (BCM_FAILURE(rv)) {
        qlog("queue buffer port %d queue %d min %d dyn %d shared %d: %s", p, qi,
             vmin, vdyn, vsh, bcm_errmsg(rv));
    } else {
        int a = -1, b = -1, d = -1;
        bcm_cosq_control_get(UNIT, p, c, tmin, &a);
        bcm_cosq_control_get(UNIT, p, c, tdyn, &b);
        bcm_cosq_control_get(UNIT, p, c, tsh, &d);
        qlog("port %d queue %d buffer: min %d dynamic %d shared %d (was %d/%d/%d)",
             p, qi, a, b, d, q->def_qmin[qi], q->def_qdyn[qi], q->def_qshared[qi]);
    }
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t prof_reapply(sai_object_id_t fo)
{
    bcm_port_t p;
    int qi;
    sai_status_t st, ret = SAI_STATUS_SUCCESS;
    for (p = 1; p < NQ_PORT; p++) {
        for (qi = 0; qi < NQ; qi++) {
            if (port_ok(p) && g_qp[p].q_buf[qi] == fo) {
                st = qbuf_apply(p, qi, prof_get(fo));
                if (st != SAI_STATUS_SUCCESS) {
                    ret = st;
                }
            }
        }
    }
    return ret;
}

/* ---- QoS maps --------------------------------------------------------- */

static int map_lookup(const qmap_t *m, uint32_t key, int dflt)
{
    uint32_t i;
    for (i = 0; i < m->n; i++) {
        const sai_qos_map_params_t *k = &m->ent[i].key;
        switch (m->type) {
        case SAI_QOS_MAP_TYPE_DSCP_TO_TC:
            if (k->dscp == key) return m->ent[i].value.tc;
            break;
        case SAI_QOS_MAP_TYPE_DOT1P_TO_TC:
            if (k->dot1p == key) return m->ent[i].value.tc;
            break;
        case SAI_QOS_MAP_TYPE_TC_TO_QUEUE:
            if (k->tc == key) return m->ent[i].value.queue_index;
            break;
        default:
            break;
        }
    }
    return dflt;
}

/* (Re)write a DSCP or DOT1P map's hardware table from its entries. */
static sai_status_t map_hw_write(qmap_t *m)
{
    bcm_qos_map_t e;
    uint32 fl;
    int rv, k, cfi;

    if (m->type == SAI_QOS_MAP_TYPE_DSCP_TO_TC) {
        fl = BCM_QOS_MAP_INGRESS | BCM_QOS_MAP_L3;
    } else if (m->type == SAI_QOS_MAP_TYPE_DOT1P_TO_TC) {
        fl = BCM_QOS_MAP_INGRESS | BCM_QOS_MAP_L2;
    } else {
        return SAI_STATUS_SUCCESS;
    }
    if (m->hw < 0) {
        rv = bcm_qos_map_create(UNIT, fl, &m->hw);
        if (BCM_FAILURE(rv)) {
            qlog("qos_map_create flags 0x%x: %s", fl, bcm_errmsg(rv));
            m->hw = -1;
            return SAI_STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    if (m->type == SAI_QOS_MAP_TYPE_DSCP_TO_TC) {
        for (k = 0; k < 64; k++) {
            bcm_qos_map_t_init(&e);
            e.dscp = k;
            e.int_pri = map_lookup(m, (uint32_t)k, 0);
            e.color = bcmColorGreen;
            rv = bcm_qos_map_add(UNIT, fl, &e, m->hw);
            if (BCM_FAILURE(rv)) {
                qlog("qos_map_add dscp %d -> %d: %s", k, e.int_pri, bcm_errmsg(rv));
                return nosaic_bcm_rv_to_sai(rv);
            }
        }
    } else {
        for (k = 0; k < 8; k++) {
            for (cfi = 0; cfi < 2; cfi++) {
                bcm_qos_map_t_init(&e);
                e.pkt_pri = (uint8)k;
                e.pkt_cfi = (uint8)cfi;
                e.int_pri = map_lookup(m, (uint32_t)k, k);
                e.color = bcmColorGreen;
                rv = bcm_qos_map_add(UNIT, fl, &e, m->hw);
                if (BCM_FAILURE(rv)) {
                    qlog("qos_map_add dot1p %d/%d -> %d: %s", k, cfi, e.int_pri,
                         bcm_errmsg(rv));
                    return nosaic_bcm_rv_to_sai(rv);
                }
            }
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* Put a port's ingress maps (DSCP and DOT1P) into hardware. Detaching
 * either clears both pointers in the SDK (map id 0), so always re-apply
 * whichever is still bound. */
static sai_status_t port_ing_maps_apply(bcm_port_t p)
{
    qport_t *q = &g_qp[p];
    qmap_t *dm = map_get(q->map[PM_DSCP_TC]);
    qmap_t *pm = map_get(q->map[PM_DOT1P_TC]);
    int rv;

    rv = bcm_qos_port_map_set(UNIT, lgport(p), 0, -1);
    if (BCM_SUCCESS(rv) && pm != NULL && pm->hw >= 0) {
        rv = bcm_qos_port_map_set(UNIT, lgport(p), pm->hw, -1);
    }
    if (BCM_SUCCESS(rv) && dm != NULL && dm->hw >= 0) {
        rv = bcm_qos_port_map_set(UNIT, lgport(p), dm->hw, -1);
    }
    if (BCM_SUCCESS(rv)) {
        rv = bcm_port_dscp_map_mode_set(UNIT, p, dm != NULL ? BCM_PORT_DSCP_MAP_ALL
                                                            : BCM_PORT_DSCP_MAP_NONE);
    }
    if (BCM_FAILURE(rv)) {
        qlog("ingress qos maps on port %d: %s", p, bcm_errmsg(rv));
    } else {
        qlog("port %d ingress maps: dscp %d dot1p %d", p, dm ? dm->hw : -1,
             pm ? pm->hw : -1);
    }
    return nosaic_bcm_rv_to_sai(rv);
}

static sai_status_t port_tcq_apply(bcm_port_t p)
{
    qport_t *q = &g_qp[p];
    qmap_t *m = map_get(q->map[PM_TC_Q]);
    int tc, rv;

    port_save(p);
    qlog("port %d tc->queue map %s", p, m ? "set" : "default");
    for (tc = 0; tc < NTC; tc++) {
        int qi = m ? map_lookup(m, (uint32_t)tc, q->def_tcq[tc]) : q->def_tcq[tc];
        if (qi < 0 || qi >= NCOS) {
            return SAI_STATUS_INVALID_PARAMETER;
        }
        rv = bcm_cosq_port_mapping_set(UNIT, p, tc, qi);
        if (BCM_FAILURE(rv)) {
            qlog("cosq_mapping_set port %d tc %d -> %d: %s", p, tc, qi, bcm_errmsg(rv));
            return nosaic_bcm_rv_to_sai(rv);
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t map_reapply(sai_object_id_t mo)
{
    bcm_port_t p;
    sai_status_t st, ret = SAI_STATUS_SUCCESS;
    for (p = 1; p < NQ_PORT; p++) {
        if (!port_ok(p)) {
            continue;
        }
        st = SAI_STATUS_SUCCESS;
        if (g_qp[p].map[PM_TC_Q] == mo) {
            st = port_tcq_apply(p);
        }
        if (ret == SAI_STATUS_SUCCESS) {
            ret = st;
        }
    }
    return ret;
}

static int map_in_use(sai_object_id_t mo)
{
    bcm_port_t p;
    int k;
    for (p = 1; p < NQ_PORT; p++) {
        for (k = 0; k < PM_N; k++) {
            if (g_qp[p].map[k] == mo) {
                return 1;
            }
        }
    }
    return 0;
}

static sai_status_t map_set_list(qmap_t *m, const sai_qos_map_list_t *l)
{
    uint32_t i;
    if (l->count > MAX_MAP_ENT || (l->count && l->list == NULL)) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < l->count; i++) {
        const sai_qos_map_t *e = &l->list[i];
        if ((m->type == SAI_QOS_MAP_TYPE_DSCP_TO_TC &&
             (e->key.dscp > 63 || e->value.tc >= NTC)) ||
            (m->type == SAI_QOS_MAP_TYPE_DOT1P_TO_TC &&
             (e->key.dot1p > 7 || e->value.tc >= NTC)) ||
            (m->type == SAI_QOS_MAP_TYPE_TC_TO_QUEUE &&
             (e->key.tc >= NTC || e->value.queue_index >= NCOS))) {
            return SAI_STATUS_INVALID_PARAMETER;
        }
    }
    m->n = l->count;
    if (l->count) {
        memcpy(m->ent, l->list, l->count * sizeof(sai_qos_map_t));
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t create_qos_map(sai_object_id_t *oid, sai_object_id_t sw,
                                   uint32_t n, const sai_attribute_t *a)
{
    int i, slot = -1, have_type = 0;
    uint32_t k;
    qmap_t m;
    sai_status_t st;
    (void)sw;

    memset(&m, 0, sizeof(m));
    m.hw = -1;
    for (k = 0; k < n; k++) {
        if (a[k].id == SAI_QOS_MAP_ATTR_TYPE) {
            m.type = (sai_qos_map_type_t)a[k].value.s32;
            have_type = 1;
        }
    }
    if (!have_type) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    for (k = 0; k < n; k++) {
        if (a[k].id == SAI_QOS_MAP_ATTR_MAP_TO_VALUE_LIST) {
            st = map_set_list(&m, &a[k].value.qosmap);
            if (st != SAI_STATUS_SUCCESS) {
                return st;
            }
        } else if (a[k].id != SAI_QOS_MAP_ATTR_TYPE) {
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + k;
        }
    }
    for (i = 0; i < MAX_MAP; i++) {
        if (!g_map[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
    m.used = 1;
    st = map_hw_write(&m);
    if (st != SAI_STATUS_SUCCESS) {
        if (m.hw >= 0) {
            bcm_qos_map_destroy(UNIT, m.hw);
        }
        return st;
    }
    g_map[slot] = m;
    *oid = POOL_OID(SAI_OBJECT_TYPE_QOS_MAP, slot);
    qlog("qos map %d type %d, %u entries, hw %d", slot, m.type, m.n, m.hw);
    return SAI_STATUS_SUCCESS;
}

static sai_status_t remove_qos_map(sai_object_id_t oid)
{
    qmap_t *m = map_get(oid);
    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (map_in_use(oid)) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    if (m->hw >= 0) {
        bcm_qos_map_destroy(UNIT, m->hw);
    }
    memset(m, 0, sizeof(*m));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t set_qos_map_attribute(sai_object_id_t oid, const sai_attribute_t *a)
{
    qmap_t *m = map_get(oid);
    sai_status_t st;
    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (a->id != SAI_QOS_MAP_ATTR_MAP_TO_VALUE_LIST) {
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    st = map_set_list(m, &a->value.qosmap);
    if (st == SAI_STATUS_SUCCESS) {
        st = map_hw_write(m);
    }
    if (st == SAI_STATUS_SUCCESS) {
        st = map_reapply(oid);
    }
    return st;
}

static sai_status_t get_qos_map_attribute(sai_object_id_t oid, uint32_t n,
                                          sai_attribute_t *a)
{
    qmap_t *m = map_get(oid);
    uint32_t i;
    if (m == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_QOS_MAP_ATTR_TYPE:
            a[i].value.s32 = m->type;
            break;
        case SAI_QOS_MAP_ATTR_MAP_TO_VALUE_LIST:
            if (a[i].value.qosmap.count < m->n || (m->n && a[i].value.qosmap.list == NULL)) {
                a[i].value.qosmap.count = m->n;
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            if (m->n) {
                memcpy(a[i].value.qosmap.list, m->ent, m->n * sizeof(sai_qos_map_t));
            }
            a[i].value.qosmap.count = m->n;
            break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_qos_map_api_t nosaic_qos_map_api = {
    .create_qos_map = create_qos_map,
    .remove_qos_map = remove_qos_map,
    .set_qos_map_attribute = set_qos_map_attribute,
    .get_qos_map_attribute = get_qos_map_attribute,
};

/* ---- schedulers ------------------------------------------------------- */

static sai_status_t sched_attr_set(sched_t *s, const sai_attribute_t *a)
{
    switch (a->id) {
    case SAI_SCHEDULER_ATTR_SCHEDULING_TYPE:
        s->type = (sai_scheduling_type_t)a->value.s32;
        break;
    case SAI_SCHEDULER_ATTR_SCHEDULING_WEIGHT:
        if (a->value.u8 < 1 || a->value.u8 > 100) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        s->weight = a->value.u8;
        break;
    case SAI_SCHEDULER_ATTR_METER_TYPE:
        s->meter = (sai_meter_type_t)a->value.s32;
        break;
    case SAI_SCHEDULER_ATTR_MIN_BANDWIDTH_RATE:
        s->min_rate = a->value.u64;
        break;
    case SAI_SCHEDULER_ATTR_MIN_BANDWIDTH_BURST_RATE:
        s->min_burst = a->value.u64;
        break;
    case SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_RATE:
        s->max_rate = a->value.u64;
        break;
    case SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_BURST_RATE:
        s->max_burst = a->value.u64;
        break;
    default:
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t create_scheduler(sai_object_id_t *oid, sai_object_id_t sw,
                                     uint32_t n, const sai_attribute_t *a)
{
    sched_t s;
    uint32_t k;
    int i;
    sai_status_t st;
    (void)sw;
    memset(&s, 0, sizeof(s));
    s.type = SAI_SCHEDULING_TYPE_WRR;
    s.weight = 1;
    s.meter = SAI_METER_TYPE_BYTES;
    for (k = 0; k < n; k++) {
        st = sched_attr_set(&s, &a[k]);
        if (st != SAI_STATUS_SUCCESS) {
            return st + k;
        }
    }
    for (i = 0; i < MAX_SCHED; i++) {
        if (!g_sched[i].used) {
            s.used = 1;
            g_sched[i] = s;
            *oid = POOL_OID(SAI_OBJECT_TYPE_SCHEDULER, i);
            return SAI_STATUS_SUCCESS;
        }
    }
    return SAI_STATUS_INSUFFICIENT_RESOURCES;
}

static sai_status_t remove_scheduler(sai_object_id_t oid)
{
    sched_t *s = sched_get(oid);
    if (s == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (sched_in_use(oid)) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    memset(s, 0, sizeof(*s));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t set_scheduler_attribute(sai_object_id_t oid, const sai_attribute_t *a)
{
    sched_t *s = sched_get(oid), old;
    sai_status_t st;
    if (s == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    old = *s;
    st = sched_attr_set(s, a);
    if (st == SAI_STATUS_SUCCESS) {
        st = sched_reapply(oid);
    }
    if (st != SAI_STATUS_SUCCESS) {
        *s = old;
    }
    return st;
}

static sai_status_t get_scheduler_attribute(sai_object_id_t oid, uint32_t n,
                                            sai_attribute_t *a)
{
    sched_t *s = sched_get(oid);
    uint32_t i;
    if (s == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_SCHEDULER_ATTR_SCHEDULING_TYPE: a[i].value.s32 = s->type; break;
        case SAI_SCHEDULER_ATTR_SCHEDULING_WEIGHT: a[i].value.u8 = s->weight; break;
        case SAI_SCHEDULER_ATTR_METER_TYPE: a[i].value.s32 = s->meter; break;
        case SAI_SCHEDULER_ATTR_MIN_BANDWIDTH_RATE: a[i].value.u64 = s->min_rate; break;
        case SAI_SCHEDULER_ATTR_MIN_BANDWIDTH_BURST_RATE: a[i].value.u64 = s->min_burst; break;
        case SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_RATE: a[i].value.u64 = s->max_rate; break;
        case SAI_SCHEDULER_ATTR_MAX_BANDWIDTH_BURST_RATE: a[i].value.u64 = s->max_burst; break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_scheduler_api_t nosaic_scheduler_api = {
    .create_scheduler = create_scheduler,
    .remove_scheduler = remove_scheduler,
    .set_scheduler_attribute = set_scheduler_attribute,
    .get_scheduler_attribute = get_scheduler_attribute,
};

/* ---- scheduler groups ------------------------------------------------- */

static sai_status_t sg_create(sai_object_id_t *oid, sai_object_id_t sw,
                              uint32_t n, const sai_attribute_t *a)
{
    (void)oid; (void)sw; (void)n; (void)a;
    return SAI_STATUS_NOT_SUPPORTED; /* the per-port tree is fixed */
}

static sai_status_t sg_remove(sai_object_id_t oid)
{
    (void)oid;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t sg_set(sai_object_id_t oid, const sai_attribute_t *a)
{
    bcm_port_t p;
    int g;
    sai_status_t st;
    sched_t *s;
    sai_object_id_t *slot;

    if (grp_from_oid(oid, &p, &g) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (a->id != SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID) {
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    s = sched_get(a->value.oid);
    if (a->value.oid != SAI_NULL_OBJECT_ID && s == NULL) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    slot = g == 0 ? &g_qp[p].port_sched : &g_qp[p].grp_sched[g - 1];
    st = g == 0 ? sched_apply_port(p, s) : sched_apply_class(p, g - 1, s);
    if (st == SAI_STATUS_SUCCESS) {
        *slot = a->value.oid;
    }
    return st;
}

static sai_status_t sg_get(sai_object_id_t oid, uint32_t n, sai_attribute_t *a)
{
    bcm_port_t p;
    int g, c;
    uint32_t i;
    sai_status_t st;
    sai_object_id_t kids[NCOS];

    if (grp_from_oid(oid, &p, &g) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_SCHEDULER_GROUP_ATTR_CHILD_COUNT:
            a[i].value.u32 = g == 0 ? NCOS : 2;
            break;
        case SAI_SCHEDULER_GROUP_ATTR_CHILD_LIST:
            if (g == 0) {
                for (c = 0; c < NCOS; c++) {
                    kids[c] = grp_oid(p, c + 1);
                }
                st = objlist_out(&a[i].value.objlist, kids, NCOS);
            } else {
                kids[0] = queue_oid(p, g - 1);
                kids[1] = queue_oid(p, NCOS + g - 1);
                st = objlist_out(&a[i].value.objlist, kids, 2);
            }
            if (st != SAI_STATUS_SUCCESS) {
                return st;
            }
            break;
        case SAI_SCHEDULER_GROUP_ATTR_PORT_ID:
            a[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p);
            break;
        case SAI_SCHEDULER_GROUP_ATTR_LEVEL:
            a[i].value.u8 = g == 0 ? 0 : 1;
            break;
        case SAI_SCHEDULER_GROUP_ATTR_MAX_CHILDS:
            a[i].value.u8 = g == 0 ? NCOS : 2;
            break;
        case SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID:
            a[i].value.oid = g == 0 ? g_qp[p].port_sched : g_qp[p].grp_sched[g - 1];
            break;
        case SAI_SCHEDULER_GROUP_ATTR_PARENT_NODE:
            a[i].value.oid = g == 0 ? NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p)
                                    : grp_oid(p, 0);
            break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_scheduler_group_api_t nosaic_scheduler_group_api = {
    .create_scheduler_group = sg_create,
    .remove_scheduler_group = sg_remove,
    .set_scheduler_group_attribute = sg_set,
    .get_scheduler_group_attribute = sg_get,
};

/* ---- WRED ------------------------------------------------------------- */

static sai_status_t wred_attr_set(wred_t *w, const sai_attribute_t *a)
{
    int k;
    switch (a->id) {
    case SAI_WRED_ATTR_GREEN_ENABLE:  w->en[0] = a->value.booldata; return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_YELLOW_ENABLE: w->en[1] = a->value.booldata; return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_RED_ENABLE:    w->en[2] = a->value.booldata; return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_WEIGHT:
        if (a->value.u8 > 15) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        w->weight = a->value.u8;
        return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_ECN_MARK_MODE:
        w->ecn = (sai_ecn_mark_mode_t)a->value.s32;
        return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_GREEN_MIN_THRESHOLD:  k = 0; goto min;
    case SAI_WRED_ATTR_YELLOW_MIN_THRESHOLD: k = 1; goto min;
    case SAI_WRED_ATTR_RED_MIN_THRESHOLD:    k = 2;
    min:
        w->min[k] = a->value.u32;
        return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_GREEN_MAX_THRESHOLD:  k = 0; goto max;
    case SAI_WRED_ATTR_YELLOW_MAX_THRESHOLD: k = 1; goto max;
    case SAI_WRED_ATTR_RED_MAX_THRESHOLD:    k = 2;
    max:
        if ((uint64_t)a->value.u32 > (uint64_t)TD2_CELL_MAX * TD2_CELL_BYTES) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        w->max[k] = a->value.u32;
        return SAI_STATUS_SUCCESS;
    case SAI_WRED_ATTR_GREEN_DROP_PROBABILITY:  k = 0; goto prob;
    case SAI_WRED_ATTR_YELLOW_DROP_PROBABILITY: k = 1; goto prob;
    case SAI_WRED_ATTR_RED_DROP_PROBABILITY:    k = 2;
    prob:
        if (a->value.u32 > 100) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        w->prob[k] = a->value.u32;
        return SAI_STATUS_SUCCESS;
    default:
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
}

static sai_status_t wred_check(const wred_t *w)
{
    int k;
    for (k = 0; k < 3; k++) {
        if (w->en[k] && w->min[k] > w->max[k]) {
            return SAI_STATUS_INVALID_PARAMETER;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t create_wred(sai_object_id_t *oid, sai_object_id_t sw,
                                uint32_t n, const sai_attribute_t *a)
{
    wred_t w;
    uint32_t k;
    int i;
    sai_status_t st;
    (void)sw;
    memset(&w, 0, sizeof(w));
    w.prob[0] = w.prob[1] = w.prob[2] = 100;
    for (k = 0; k < n; k++) {
        st = wred_attr_set(&w, &a[k]);
        if (st != SAI_STATUS_SUCCESS) {
            return st + k;
        }
    }
    st = wred_check(&w);
    if (st != SAI_STATUS_SUCCESS) {
        return st;
    }
    for (i = 0; i < MAX_WRED; i++) {
        if (!g_wred[i].used) {
            w.used = 1;
            g_wred[i] = w;
            *oid = POOL_OID(SAI_OBJECT_TYPE_WRED, i);
            return SAI_STATUS_SUCCESS;
        }
    }
    return SAI_STATUS_INSUFFICIENT_RESOURCES;
}

static sai_status_t remove_wred(sai_object_id_t oid)
{
    wred_t *w = wred_get(oid);
    bcm_port_t p;
    int c;
    if (w == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (p = 1; p < NQ_PORT; p++) {
        for (c = 0; c < NCOS; c++) {
            if (g_qp[p].q_wred[c] == oid) {
                return SAI_STATUS_OBJECT_IN_USE;
            }
        }
    }
    memset(w, 0, sizeof(*w));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t set_wred_attribute(sai_object_id_t oid, const sai_attribute_t *a)
{
    wred_t *w = wred_get(oid), old;
    sai_status_t st;
    if (w == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    old = *w;
    st = wred_attr_set(w, a);
    if (st == SAI_STATUS_SUCCESS) {
        st = wred_check(w);
    }
    if (st == SAI_STATUS_SUCCESS) {
        st = wred_reapply(oid);
    }
    if (st != SAI_STATUS_SUCCESS) {
        *w = old;
    }
    return st;
}

static sai_status_t get_wred_attribute(sai_object_id_t oid, uint32_t n, sai_attribute_t *a)
{
    wred_t *w = wred_get(oid);
    uint32_t i;
    if (w == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_WRED_ATTR_GREEN_ENABLE: a[i].value.booldata = w->en[0]; break;
        case SAI_WRED_ATTR_YELLOW_ENABLE: a[i].value.booldata = w->en[1]; break;
        case SAI_WRED_ATTR_RED_ENABLE: a[i].value.booldata = w->en[2]; break;
        case SAI_WRED_ATTR_GREEN_MIN_THRESHOLD: a[i].value.u32 = w->min[0]; break;
        case SAI_WRED_ATTR_YELLOW_MIN_THRESHOLD: a[i].value.u32 = w->min[1]; break;
        case SAI_WRED_ATTR_RED_MIN_THRESHOLD: a[i].value.u32 = w->min[2]; break;
        case SAI_WRED_ATTR_GREEN_MAX_THRESHOLD: a[i].value.u32 = w->max[0]; break;
        case SAI_WRED_ATTR_YELLOW_MAX_THRESHOLD: a[i].value.u32 = w->max[1]; break;
        case SAI_WRED_ATTR_RED_MAX_THRESHOLD: a[i].value.u32 = w->max[2]; break;
        case SAI_WRED_ATTR_GREEN_DROP_PROBABILITY: a[i].value.u32 = w->prob[0]; break;
        case SAI_WRED_ATTR_YELLOW_DROP_PROBABILITY: a[i].value.u32 = w->prob[1]; break;
        case SAI_WRED_ATTR_RED_DROP_PROBABILITY: a[i].value.u32 = w->prob[2]; break;
        case SAI_WRED_ATTR_WEIGHT: a[i].value.u8 = w->weight; break;
        case SAI_WRED_ATTR_ECN_MARK_MODE: a[i].value.s32 = w->ecn; break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_wred_api_t nosaic_wred_api = {
    .create_wred = create_wred,
    .remove_wred = remove_wred,
    .set_wred_attribute = set_wred_attribute,
    .get_wred_attribute = get_wred_attribute,
};

/* ---- queues ----------------------------------------------------------- */

static sai_status_t q_create(sai_object_id_t *oid, sai_object_id_t sw,
                             uint32_t n, const sai_attribute_t *a)
{
    (void)oid; (void)sw; (void)n; (void)a;
    return SAI_STATUS_NOT_SUPPORTED; /* queues are fixed per port */
}

static sai_status_t q_remove(sai_object_id_t oid)
{
    (void)oid;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t q_set(sai_object_id_t oid, const sai_attribute_t *a)
{
    bcm_port_t p;
    int qi;
    sai_status_t st;

    if (queue_from_oid(oid, &p, &qi) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    switch (a->id) {
    case SAI_QUEUE_ATTR_WRED_PROFILE_ID: {
        wred_t *w = wred_get(a->value.oid);
        if (a->value.oid != SAI_NULL_OBJECT_ID && w == NULL) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        if (qi >= NCOS) {
            return a->value.oid == SAI_NULL_OBJECT_ID ? SAI_STATUS_SUCCESS
                                                      : SAI_STATUS_NOT_SUPPORTED;
        }
        st = wred_apply(p, qi, w);
        if (st == SAI_STATUS_SUCCESS) {
            g_qp[p].q_wred[qi] = a->value.oid;
        }
        return st;
    }
    case SAI_QUEUE_ATTR_BUFFER_PROFILE_ID: {
        prof_t *f = prof_get(a->value.oid);
        if (a->value.oid != SAI_NULL_OBJECT_ID && f == NULL) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        st = qbuf_apply(p, qi, f);
        if (st == SAI_STATUS_SUCCESS) {
            g_qp[p].q_buf[qi] = a->value.oid;
        }
        return st;
    }
    case SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID: {
        /* same effect as on the queue's class group */
        sai_attribute_t ga = { .id = SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID };
        ga.value.oid = a->value.oid;
        return sg_set(grp_oid(p, 1 + qi % NCOS), &ga);
    }
    default:
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
}

static sai_status_t q_get(sai_object_id_t oid, uint32_t n, sai_attribute_t *a)
{
    bcm_port_t p;
    int qi;
    uint32_t i;
    if (queue_from_oid(oid, &p, &qi) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_QUEUE_ATTR_TYPE:
            a[i].value.s32 = qi < NCOS ? SAI_QUEUE_TYPE_UNICAST : SAI_QUEUE_TYPE_MULTICAST;
            break;
        case SAI_QUEUE_ATTR_PORT:
            a[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p);
            break;
        case SAI_QUEUE_ATTR_INDEX:
            a[i].value.u8 = (uint8_t)qi;
            break;
        case SAI_QUEUE_ATTR_PARENT_SCHEDULER_NODE:
            a[i].value.oid = grp_oid(p, 1 + qi % NCOS);
            break;
        case SAI_QUEUE_ATTR_WRED_PROFILE_ID:
            a[i].value.oid = qi < NCOS ? g_qp[p].q_wred[qi] : SAI_NULL_OBJECT_ID;
            break;
        case SAI_QUEUE_ATTR_BUFFER_PROFILE_ID:
            a[i].value.oid = g_qp[p].q_buf[qi];
            break;
        case SAI_QUEUE_ATTR_SCHEDULER_PROFILE_ID:
            a[i].value.oid = g_qp[p].grp_sched[qi % NCOS];
            break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

/* Raw drop counters per queue type: bcm_cosq_stat_get sums UC and MC for a
 * plain port, and the per-queue-gport path needs ETS mode. */
static int q_drop_get(bcm_port_t p, int qi, int bytes, uint64 *v)
{
    bcm_port_t lp;
    int idx, num, rv;
    soc_reg_t r;
    rv = _bcm_td2_cosq_index_resolve(UNIT, p, qi % NCOS,
                                     qi < NCOS ? _BCM_TD2_COSQ_INDEX_STYLE_EGR_PERQ_UCAST
                                               : _BCM_TD2_COSQ_INDEX_STYLE_EGR_PERQ_MCAST,
                                     &lp, &idx, &num);
    if (BCM_FAILURE(rv)) {
        return rv;
    }
    if (qi < NCOS) {
        r = bytes ? SOC_COUNTER_NON_DMA_COSQ_DROP_BYTE_UC : SOC_COUNTER_NON_DMA_COSQ_DROP_PKT_UC;
    } else {
        r = bytes ? SOC_COUNTER_NON_DMA_COSQ_DROP_BYTE : SOC_COUNTER_NON_DMA_COSQ_DROP_PKT;
    }
    return soc_counter_get(UNIT, lp, r, idx, v);
}

/* stat -> slot in base[] (0..3) for monotonic counters, or -1 for gauges */
static int q_stat_read(bcm_port_t p, int qi, sai_stat_id_t id, uint64 *v)
{
    int mc = qi >= NCOS, c = qi % NCOS;
    switch (id) {
    case SAI_QUEUE_STAT_PACKETS:
        return bcm_cosq_stat_get(UNIT, p, c, mc ? bcmCosqStatMCOutPackets
                                                : bcmCosqStatUCOutPackets, v);
    case SAI_QUEUE_STAT_BYTES:
        return bcm_cosq_stat_get(UNIT, p, c, mc ? bcmCosqStatMCOutBytes
                                                : bcmCosqStatUCOutBytes, v);
    case SAI_QUEUE_STAT_DROPPED_PACKETS:
        return q_drop_get(p, qi, 0, v);
    case SAI_QUEUE_STAT_DROPPED_BYTES:
        return q_drop_get(p, qi, 1, v);
    case SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES:
        return bcm_cosq_stat_get(UNIT, p, c, mc ? bcmCosqStatEgressMCQueueBytesCurrent
                                                : bcmCosqStatEgressUCQueueBytesCurrent, v);
    case SAI_QUEUE_STAT_WATERMARK_BYTES:
        return bcm_cosq_stat_get(UNIT, p, c, mc ? bcmCosqStatEgressMCQueueBytesPeak
                                                : bcmCosqStatEgressUCQueueBytesPeak, v);
    default:
        return BCM_E_UNAVAIL;
    }
}

static int q_stat_slot(sai_stat_id_t id)
{
    switch (id) {
    case SAI_QUEUE_STAT_PACKETS: return 0;
    case SAI_QUEUE_STAT_BYTES: return 1;
    case SAI_QUEUE_STAT_DROPPED_PACKETS: return 2;
    case SAI_QUEUE_STAT_DROPPED_BYTES: return 3;
    default: return -1;
    }
}

static const sai_queue_stat_t g_q_stats[] = {
    SAI_QUEUE_STAT_PACKETS, SAI_QUEUE_STAT_BYTES,
    SAI_QUEUE_STAT_DROPPED_PACKETS, SAI_QUEUE_STAT_DROPPED_BYTES,
    SAI_QUEUE_STAT_CURR_OCCUPANCY_BYTES, SAI_QUEUE_STAT_WATERMARK_BYTES,
};
#define NQSTAT ((uint32_t)(sizeof(g_q_stats) / sizeof(g_q_stats[0])))

sai_status_t nosaic_queue_stats_capability(sai_stat_capability_list_t *l)
{
    uint32_t i;
    if (l == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (l->count < NQSTAT || l->list == NULL) {
        l->count = NQSTAT;
        return SAI_STATUS_BUFFER_OVERFLOW;
    }
    for (i = 0; i < NQSTAT; i++) {
        l->list[i].stat_enum = g_q_stats[i];
        l->list[i].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
    }
    l->count = NQSTAT;
    return SAI_STATUS_SUCCESS;
}

/* Debug: while /tmp/nosaic_qdbg lists bcm port numbers, dump every MMU
 * drop counter for them (once per flex-counter poll of their queue 0). */
#include <unistd.h>
static void q_debug(bcm_port_t p)
{
    static const struct { soc_reg_t r; const char *n; int perq; } c[] = {
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT_ING, "port_drop_ing", 0 },
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT_IBP, "port_drop_ibp", 0 },
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT_CFAP, "port_drop_cfap", 0 },
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT, "port_drop", 0 },
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT_YELLOW, "port_drop_y", 0 },
        { SOC_COUNTER_NON_DMA_PORT_DROP_PKT_RED, "port_drop_r", 0 },
        { SOC_COUNTER_NON_DMA_PORT_WRED_PKT_GREEN, "port_wred_g", 0 },
        { SOC_COUNTER_NON_DMA_DROP_RQ_PKT, "rq_drop", 0 },
        { SOC_COUNTER_NON_DMA_COSQ_DROP_PKT_UC, "uc_drop", 1 },
        { SOC_COUNTER_NON_DMA_COSQ_DROP_PKT, "mc_drop", 1 },
        { SOC_COUNTER_NON_DMA_COSQ_DROP_WRED_PKT, "wred_drop", 1 },
        { SOC_COUNTER_NON_DMA_EGR_PERQ_XMT_PKT_UC, "uc_xmt", 1 },
    };
    char buf[256], line[1024];
    int n, k, off = 0, idx, num, want = 0;
    bcm_port_t lp;
    FILE *f = fopen("/tmp/nosaic_qdbg", "r");
    if (f == NULL) {
        return;
    }
    while (fscanf(f, "%d", &n) == 1) {
        want |= n == p;
    }
    fclose(f);
    if (!want) {
        return;
    }
    for (k = 0; k < (int)(sizeof(c) / sizeof(c[0])); k++) {
        uint64 v = 0;
        int rv;
        idx = 0;
        if (c[k].perq) {
            rv = _bcm_td2_cosq_index_resolve(UNIT, p, 0,
                    c[k].r == SOC_COUNTER_NON_DMA_COSQ_DROP_PKT
                        ? _BCM_TD2_COSQ_INDEX_STYLE_EGR_PERQ_MCAST
                        : _BCM_TD2_COSQ_INDEX_STYLE_EGR_PERQ_UCAST,
                    &lp, &idx, &num);
            if (BCM_FAILURE(rv)) {
                continue;
            }
        }
        rv = soc_counter_get(UNIT, p, c[k].r, idx, &v);
        snprintf(buf, sizeof(buf), " %s=%s%llu", c[k].n, BCM_FAILURE(rv) ? "E" : "",
                 (unsigned long long)v);
        off += snprintf(line + off, sizeof(line) - off, "%s", buf);
    }
    qlog("qdbg port %d:%s", p, line);
}

static sai_status_t q_stats_op(sai_object_id_t oid, uint32_t n,
                               const sai_stat_id_t *ids, sai_stats_mode_t mode,
                               uint64_t *out)
{
    bcm_port_t p;
    int qi, slot, rv;
    uint32_t i;
    uint64 v;

    if (queue_from_oid(oid, &p, &qi) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (n > 0 && ids == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    if (qi == 0) {
        q_debug(p);
    }
    for (i = 0; i < n; i++) {
        uint32_t k, ok = 0;
        for (k = 0; k < NQSTAT; k++) {
            ok |= (sai_stat_id_t)g_q_stats[k] == ids[i];
        }
        if (!ok) {
            return SAI_STATUS_NOT_SUPPORTED;
        }
    }
    for (i = 0; i < n; i++) {
        v = 0;
        rv = q_stat_read(p, qi, ids[i], &v);
        if (BCM_FAILURE(rv)) {
            return nosaic_bcm_rv_to_sai(rv);
        }
        slot = q_stat_slot(ids[i]);
        if (slot >= 0) {
            uint64_t cur = (uint64_t)v;
            if (cur < g_qp[p].base[qi][slot]) {
                g_qp[p].base[qi][slot] = 0; /* counter was cleared elsewhere */
            }
            if (out != NULL) {
                out[i] = cur - g_qp[p].base[qi][slot];
            }
            if (mode == SAI_STATS_MODE_READ_AND_CLEAR) {
                g_qp[p].base[qi][slot] = cur;
            }
        } else {
            if (out != NULL) {
                out[i] = (uint64_t)v;
            }
            if (mode == SAI_STATS_MODE_READ_AND_CLEAR &&
                ids[i] == SAI_QUEUE_STAT_WATERMARK_BYTES) {
                COMPILER_64_ZERO(v);
                bcm_cosq_stat_set(UNIT, p, qi % NCOS,
                                  qi >= NCOS ? bcmCosqStatEgressMCQueueBytesPeak
                                             : bcmCosqStatEgressUCQueueBytesPeak, v);
            }
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t q_get_stats(sai_object_id_t oid, uint32_t n,
                                const sai_stat_id_t *ids, uint64_t *out)
{
    if (out == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    return q_stats_op(oid, n, ids, SAI_STATS_MODE_READ, out);
}

static sai_status_t q_get_stats_ext(sai_object_id_t oid, uint32_t n,
                                    const sai_stat_id_t *ids, sai_stats_mode_t mode,
                                    uint64_t *out)
{
    if (out == NULL) {
        return SAI_STATUS_INVALID_PARAMETER;
    }
    return q_stats_op(oid, n, ids, mode, out);
}

static sai_status_t q_clear_stats(sai_object_id_t oid, uint32_t n,
                                  const sai_stat_id_t *ids)
{
    return q_stats_op(oid, n, ids, SAI_STATS_MODE_READ_AND_CLEAR, NULL);
}

sai_queue_api_t nosaic_queue_api = {
    .create_queue = q_create,
    .remove_queue = q_remove,
    .set_queue_attribute = q_set,
    .get_queue_attribute = q_get,
    .get_queue_stats = q_get_stats,
    .get_queue_stats_ext = q_get_stats_ext,
    .clear_queue_stats = q_clear_stats,
};

/* ---- buffers ---------------------------------------------------------- */

static sai_status_t pool_attr_set(pool_t *b, const sai_attribute_t *a, int create)
{
    switch (a->id) {
    case SAI_BUFFER_POOL_ATTR_TYPE:
        if (!create) return SAI_STATUS_INVALID_ATTRIBUTE_0;
        b->type = (sai_buffer_pool_type_t)a->value.s32;
        break;
    case SAI_BUFFER_POOL_ATTR_SIZE:
        b->size = a->value.u64;
        break;
    case SAI_BUFFER_POOL_ATTR_THRESHOLD_MODE:
        if (!create) return SAI_STATUS_INVALID_ATTRIBUTE_0;
        b->mode = (sai_buffer_pool_threshold_mode_t)a->value.s32;
        break;
    case SAI_BUFFER_POOL_ATTR_XOFF_SIZE:
        b->xoff = a->value.u64;
        break;
    default:
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t create_buffer_pool(sai_object_id_t *oid, sai_object_id_t sw,
                                       uint32_t n, const sai_attribute_t *a)
{
    pool_t b;
    uint32_t k;
    int i;
    sai_status_t st;
    (void)sw;
    memset(&b, 0, sizeof(b));
    b.mode = SAI_BUFFER_POOL_THRESHOLD_MODE_DYNAMIC;
    for (k = 0; k < n; k++) {
        st = pool_attr_set(&b, &a[k], 1);
        if (st != SAI_STATUS_SUCCESS) {
            return st + k;
        }
    }
    for (i = 0; i < MAX_POOL; i++) {
        if (!g_pool[i].used) {
            b.used = 1;
            g_pool[i] = b;
            *oid = POOL_OID(SAI_OBJECT_TYPE_BUFFER_POOL, i);
            qlog("buffer pool %d type %d size %llu mode %d (stored)", i, b.type,
                 (unsigned long long)b.size, b.mode);
            return SAI_STATUS_SUCCESS;
        }
    }
    return SAI_STATUS_INSUFFICIENT_RESOURCES;
}

static sai_status_t remove_buffer_pool(sai_object_id_t oid)
{
    pool_t *b = pool_get(oid);
    int i;
    if (b == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < MAX_PROF; i++) {
        if (g_prof[i].used && g_prof[i].pool == oid) {
            return SAI_STATUS_OBJECT_IN_USE;
        }
    }
    memset(b, 0, sizeof(*b));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t set_buffer_pool_attribute(sai_object_id_t oid, const sai_attribute_t *a)
{
    pool_t *b = pool_get(oid);
    if (b == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    return pool_attr_set(b, a, 0);
}

static sai_status_t get_buffer_pool_attribute(sai_object_id_t oid, uint32_t n,
                                              sai_attribute_t *a)
{
    pool_t *b = pool_get(oid);
    uint32_t i;
    if (b == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_BUFFER_POOL_ATTR_TYPE: a[i].value.s32 = b->type; break;
        case SAI_BUFFER_POOL_ATTR_SIZE: a[i].value.u64 = b->size; break;
        case SAI_BUFFER_POOL_ATTR_THRESHOLD_MODE: a[i].value.s32 = b->mode; break;
        case SAI_BUFFER_POOL_ATTR_XOFF_SIZE: a[i].value.u64 = b->xoff; break;
        case SAI_BUFFER_POOL_ATTR_SHARED_SIZE: a[i].value.u64 = b->size; break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t prof_attr_set(prof_t *f, const sai_attribute_t *a, int create)
{
    switch (a->id) {
    case SAI_BUFFER_PROFILE_ATTR_POOL_ID:
        if (pool_get(a->value.oid) == NULL) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
        f->pool = a->value.oid;
        break;
    case SAI_BUFFER_PROFILE_ATTR_RESERVED_BUFFER_SIZE:
        f->size = a->value.u64;
        break;
    case SAI_BUFFER_PROFILE_ATTR_THRESHOLD_MODE:
        if (!create) return SAI_STATUS_INVALID_ATTRIBUTE_0;
        f->mode = (sai_buffer_profile_threshold_mode_t)a->value.s32;
        f->mode_set = 1;
        break;
    case SAI_BUFFER_PROFILE_ATTR_SHARED_DYNAMIC_TH:
        f->dyn_th = a->value.s8;
        break;
    case SAI_BUFFER_PROFILE_ATTR_SHARED_STATIC_TH:
        f->static_th = a->value.u64;
        break;
    case SAI_BUFFER_PROFILE_ATTR_XOFF_TH:
        f->xoff = a->value.u64;
        break;
    case SAI_BUFFER_PROFILE_ATTR_XON_TH:
        f->xon = a->value.u64;
        break;
    case SAI_BUFFER_PROFILE_ATTR_XON_OFFSET_TH:
        f->xon_offset = a->value.u64;
        break;
    case SAI_BUFFER_PROFILE_ATTR_PACKET_ADMISSION_FAIL_ACTION:
        f->fail_action = (sai_packet_action_t)a->value.s32;
        break;
    default:
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t create_buffer_profile(sai_object_id_t *oid, sai_object_id_t sw,
                                          uint32_t n, const sai_attribute_t *a)
{
    prof_t f;
    uint32_t k;
    int i;
    sai_status_t st;
    (void)sw;
    memset(&f, 0, sizeof(f));
    f.fail_action = SAI_PACKET_ACTION_DROP;
    for (k = 0; k < n; k++) {
        st = prof_attr_set(&f, &a[k], 1);
        if (st != SAI_STATUS_SUCCESS) {
            return st + k;
        }
    }
    if (f.pool == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    for (i = 0; i < MAX_PROF; i++) {
        if (!g_prof[i].used) {
            f.used = 1;
            g_prof[i] = f;
            *oid = POOL_OID(SAI_OBJECT_TYPE_BUFFER_PROFILE, i);
            return SAI_STATUS_SUCCESS;
        }
    }
    return SAI_STATUS_INSUFFICIENT_RESOURCES;
}

static int prof_in_use(sai_object_id_t fo)
{
    bcm_port_t p;
    int k;
    uint32_t j;
    for (p = 1; p < NQ_PORT; p++) {
        qport_t *q = &g_qp[p];
        for (k = 0; k < NQ; k++) {
            if (q->q_buf[k] == fo) return 1;
        }
        for (k = 0; k < NPG; k++) {
            if (q->pg_buf[k] == fo) return 1;
        }
        for (j = 0; j < q->ing_n; j++) {
            if (q->ing_list[j] == fo) return 1;
        }
        for (j = 0; j < q->egr_n; j++) {
            if (q->egr_list[j] == fo) return 1;
        }
    }
    return 0;
}

static sai_status_t remove_buffer_profile(sai_object_id_t oid)
{
    prof_t *f = prof_get(oid);
    if (f == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (prof_in_use(oid)) {
        return SAI_STATUS_OBJECT_IN_USE;
    }
    memset(f, 0, sizeof(*f));
    return SAI_STATUS_SUCCESS;
}

static sai_status_t set_buffer_profile_attribute(sai_object_id_t oid,
                                                 const sai_attribute_t *a)
{
    prof_t *f = prof_get(oid), old;
    sai_status_t st;
    if (f == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    old = *f;
    st = prof_attr_set(f, a, 0);
    if (st == SAI_STATUS_SUCCESS) {
        st = prof_reapply(oid);
    }
    if (st != SAI_STATUS_SUCCESS) {
        *f = old;
    }
    return st;
}

static sai_status_t get_buffer_profile_attribute(sai_object_id_t oid, uint32_t n,
                                                 sai_attribute_t *a)
{
    prof_t *f = prof_get(oid);
    uint32_t i;
    if (f == NULL) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_BUFFER_PROFILE_ATTR_POOL_ID: a[i].value.oid = f->pool; break;
        case SAI_BUFFER_PROFILE_ATTR_RESERVED_BUFFER_SIZE: a[i].value.u64 = f->size; break;
        case SAI_BUFFER_PROFILE_ATTR_THRESHOLD_MODE:
            a[i].value.s32 = f->mode_set ? f->mode
                                         : SAI_BUFFER_PROFILE_THRESHOLD_MODE_DYNAMIC;
            break;
        case SAI_BUFFER_PROFILE_ATTR_SHARED_DYNAMIC_TH: a[i].value.s8 = f->dyn_th; break;
        case SAI_BUFFER_PROFILE_ATTR_SHARED_STATIC_TH: a[i].value.u64 = f->static_th; break;
        case SAI_BUFFER_PROFILE_ATTR_XOFF_TH: a[i].value.u64 = f->xoff; break;
        case SAI_BUFFER_PROFILE_ATTR_XON_TH: a[i].value.u64 = f->xon; break;
        case SAI_BUFFER_PROFILE_ATTR_XON_OFFSET_TH: a[i].value.u64 = f->xon_offset; break;
        case SAI_BUFFER_PROFILE_ATTR_PACKET_ADMISSION_FAIL_ACTION:
            a[i].value.s32 = f->fail_action;
            break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t pg_create(sai_object_id_t *oid, sai_object_id_t sw,
                              uint32_t n, const sai_attribute_t *a)
{
    (void)oid; (void)sw; (void)n; (void)a;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t pg_remove(sai_object_id_t oid)
{
    (void)oid;
    return SAI_STATUS_NOT_SUPPORTED;
}

static sai_status_t pg_set(sai_object_id_t oid, const sai_attribute_t *a)
{
    bcm_port_t p;
    int pg;
    if (pg_from_oid(oid, &p, &pg) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    if (a->id != SAI_INGRESS_PRIORITY_GROUP_ATTR_BUFFER_PROFILE) {
        return SAI_STATUS_ATTR_NOT_SUPPORTED_0;
    }
    if (a->value.oid != SAI_NULL_OBJECT_ID && prof_get(a->value.oid) == NULL) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    g_qp[p].pg_buf[pg] = a->value.oid; /* stored only */
    return SAI_STATUS_SUCCESS;
}

static sai_status_t pg_get(sai_object_id_t oid, uint32_t n, sai_attribute_t *a)
{
    bcm_port_t p;
    int pg;
    uint32_t i;
    if (pg_from_oid(oid, &p, &pg) != 0) {
        return SAI_STATUS_INVALID_OBJECT_ID;
    }
    for (i = 0; i < n; i++) {
        switch (a[i].id) {
        case SAI_INGRESS_PRIORITY_GROUP_ATTR_BUFFER_PROFILE:
            a[i].value.oid = g_qp[p].pg_buf[pg];
            break;
        case SAI_INGRESS_PRIORITY_GROUP_ATTR_PORT:
            a[i].value.oid = NOSAIC_OID_MAKE(SAI_OBJECT_TYPE_PORT, 0, p);
            break;
        case SAI_INGRESS_PRIORITY_GROUP_ATTR_INDEX:
            a[i].value.u8 = (uint8_t)pg;
            break;
        default:
            return SAI_STATUS_ATTR_NOT_SUPPORTED_0 + i;
        }
    }
    return SAI_STATUS_SUCCESS;
}

static sai_status_t stats_unsupported(void) { return SAI_STATUS_NOT_SUPPORTED; }

sai_buffer_api_t nosaic_buffer_api = {
    .create_buffer_pool = create_buffer_pool,
    .remove_buffer_pool = remove_buffer_pool,
    .set_buffer_pool_attribute = set_buffer_pool_attribute,
    .get_buffer_pool_attribute = get_buffer_pool_attribute,
    .get_buffer_pool_stats = (sai_get_buffer_pool_stats_fn)stats_unsupported,
    .get_buffer_pool_stats_ext = (sai_get_buffer_pool_stats_ext_fn)stats_unsupported,
    .clear_buffer_pool_stats = (sai_clear_buffer_pool_stats_fn)stats_unsupported,
    .create_ingress_priority_group = pg_create,
    .remove_ingress_priority_group = pg_remove,
    .set_ingress_priority_group_attribute = pg_set,
    .get_ingress_priority_group_attribute = pg_get,
    .get_ingress_priority_group_stats =
        (sai_get_ingress_priority_group_stats_fn)stats_unsupported,
    .get_ingress_priority_group_stats_ext =
        (sai_get_ingress_priority_group_stats_ext_fn)stats_unsupported,
    .clear_ingress_priority_group_stats =
        (sai_clear_ingress_priority_group_stats_fn)stats_unsupported,
    .create_buffer_profile = create_buffer_profile,
    .remove_buffer_profile = remove_buffer_profile,
    .set_buffer_profile_attribute = set_buffer_profile_attribute,
    .get_buffer_profile_attribute = get_buffer_profile_attribute,
};

/* ---- port attributes -------------------------------------------------- */

static int port_map_slot(sai_attr_id_t id, sai_qos_map_type_t *want)
{
    switch (id) {
    case SAI_PORT_ATTR_QOS_DSCP_TO_TC_MAP:
        *want = SAI_QOS_MAP_TYPE_DSCP_TO_TC; return PM_DSCP_TC;
    case SAI_PORT_ATTR_QOS_DOT1P_TO_TC_MAP:
        *want = SAI_QOS_MAP_TYPE_DOT1P_TO_TC; return PM_DOT1P_TC;
    case SAI_PORT_ATTR_QOS_TC_TO_QUEUE_MAP:
        *want = SAI_QOS_MAP_TYPE_TC_TO_QUEUE; return PM_TC_Q;
    case SAI_PORT_ATTR_QOS_TC_TO_PRIORITY_GROUP_MAP:
        *want = SAI_QOS_MAP_TYPE_TC_TO_PRIORITY_GROUP; return PM_TC_PG;
    case SAI_PORT_ATTR_QOS_PFC_PRIORITY_TO_PRIORITY_GROUP_MAP:
        *want = SAI_QOS_MAP_TYPE_PFC_PRIORITY_TO_PRIORITY_GROUP; return PM_PFC_PG;
    case SAI_PORT_ATTR_QOS_PFC_PRIORITY_TO_QUEUE_MAP:
        *want = SAI_QOS_MAP_TYPE_PFC_PRIORITY_TO_QUEUE; return PM_PFC_Q;
    default:
        return -1;
    }
}

static sai_status_t plist_set(sai_object_id_t *dst, uint32_t *n, const sai_object_list_t *l)
{
    uint32_t i;
    if (l->count > MAX_PLIST || (l->count && l->list == NULL)) {
        return SAI_STATUS_INVALID_ATTR_VALUE_0;
    }
    for (i = 0; i < l->count; i++) {
        if (prof_get(l->list[i]) == NULL) {
            return SAI_STATUS_INVALID_ATTR_VALUE_0;
        }
    }
    for (i = 0; i < l->count; i++) {
        dst[i] = l->list[i];
    }
    *n = l->count;
    return SAI_STATUS_SUCCESS;
}

int nosaic_qos_port_attr(int set, bcm_port_t p, sai_attribute_t *a, sai_status_t *st)
{
    qport_t *q;
    sai_qos_map_type_t want;
    sai_object_id_t ids[NQ];
    int k, slot;

    ncos_check();
    if (!port_ok(p)) {
        /* CPU port and anything unclaimed: no QoS objects */
        switch (a->id) {
        case SAI_PORT_ATTR_NUMBER_OF_INGRESS_PRIORITY_GROUPS:
        case SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES:
        case SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS:
            if (set) return 0;
            a->value.u32 = 0;
            *st = SAI_STATUS_SUCCESS;
            return 1;
        case SAI_PORT_ATTR_INGRESS_PRIORITY_GROUP_LIST:
        case SAI_PORT_ATTR_QOS_QUEUE_LIST:
        case SAI_PORT_ATTR_QOS_SCHEDULER_GROUP_LIST:
            if (set) return 0;
            a->value.objlist.count = 0;
            *st = SAI_STATUS_SUCCESS;
            return 1;
        default:
            return 0;
        }
    }
    q = &g_qp[p];

    slot = port_map_slot(a->id, &want);
    if (slot >= 0) {
        if (!set) {
            a->value.oid = q->map[slot];
            *st = SAI_STATUS_SUCCESS;
            return 1;
        }
        if (a->value.oid != SAI_NULL_OBJECT_ID) {
            qmap_t *m = map_get(a->value.oid);
            if (m == NULL || m->type != want) {
                *st = SAI_STATUS_INVALID_ATTR_VALUE_0;
                return 1;
            }
        }
        {
            sai_object_id_t old = q->map[slot];
            q->map[slot] = a->value.oid;
            if (slot == PM_DSCP_TC || slot == PM_DOT1P_TC) {
                *st = port_ing_maps_apply(p);
            } else if (slot == PM_TC_Q) {
                *st = port_tcq_apply(p);
            } else {
                *st = SAI_STATUS_SUCCESS; /* PG / PFC maps: stored */
            }
            if (*st != SAI_STATUS_SUCCESS) {
                q->map[slot] = old;
            }
        }
        return 1;
    }

    switch (a->id) {
    case SAI_PORT_ATTR_QOS_NUMBER_OF_QUEUES:
        if (set) return 0;
        a->value.u32 = NQ;
        break;
    case SAI_PORT_ATTR_QOS_QUEUE_LIST:
        if (set) return 0;
        for (k = 0; k < NQ; k++) ids[k] = queue_oid(p, k);
        *st = objlist_out(&a->value.objlist, ids, NQ);
        return 1;
    case SAI_PORT_ATTR_QOS_NUMBER_OF_SCHEDULER_GROUPS:
        if (set) return 0;
        a->value.u32 = NGRP;
        break;
    case SAI_PORT_ATTR_QOS_SCHEDULER_GROUP_LIST:
        if (set) return 0;
        for (k = 0; k < NGRP; k++) ids[k] = grp_oid(p, k);
        *st = objlist_out(&a->value.objlist, ids, NGRP);
        return 1;
    case SAI_PORT_ATTR_NUMBER_OF_INGRESS_PRIORITY_GROUPS:
        if (set) return 0;
        a->value.u32 = NPG;
        break;
    case SAI_PORT_ATTR_INGRESS_PRIORITY_GROUP_LIST:
        if (set) return 0;
        for (k = 0; k < NPG; k++) ids[k] = pg_oid(p, k);
        *st = objlist_out(&a->value.objlist, ids, NPG);
        return 1;
    case SAI_PORT_ATTR_QOS_SCHEDULER_PROFILE_ID:
        if (!set) {
            a->value.oid = q->port_sched;
            break;
        }
        {
            sai_attribute_t ga = { .id = SAI_SCHEDULER_GROUP_ATTR_SCHEDULER_PROFILE_ID };
            ga.value.oid = a->value.oid;
            *st = sg_set(grp_oid(p, 0), &ga);
        }
        return 1;
    case SAI_PORT_ATTR_QOS_INGRESS_BUFFER_PROFILE_LIST:
        if (!set) {
            *st = objlist_out(&a->value.objlist, q->ing_list, q->ing_n);
            return 1;
        }
        *st = plist_set(q->ing_list, &q->ing_n, &a->value.objlist);
        return 1;
    case SAI_PORT_ATTR_QOS_EGRESS_BUFFER_PROFILE_LIST:
        if (!set) {
            *st = objlist_out(&a->value.objlist, q->egr_list, q->egr_n);
            return 1;
        }
        *st = plist_set(q->egr_list, &q->egr_n, &a->value.objlist);
        return 1;
    case SAI_PORT_ATTR_QOS_TC_AND_COLOR_TO_DSCP_MAP:
    case SAI_PORT_ATTR_QOS_TC_AND_COLOR_TO_DOT1P_MAP:
        /* egress remarking: not implemented */
        if (!set) {
            a->value.oid = SAI_NULL_OBJECT_ID;
            break;
        }
        *st = a->value.oid == SAI_NULL_OBJECT_ID ? SAI_STATUS_SUCCESS
                                                 : SAI_STATUS_NOT_SUPPORTED;
        return 1;
    case SAI_PORT_ATTR_PRIORITY_FLOW_CONTROL:
        if (!set) {
            a->value.u8 = 0;
            break;
        }
        *st = a->value.u8 == 0 ? SAI_STATUS_SUCCESS : SAI_STATUS_NOT_SUPPORTED;
        return 1;
    default:
        return 0;
    }
    *st = SAI_STATUS_SUCCESS;
    return 1;
}
