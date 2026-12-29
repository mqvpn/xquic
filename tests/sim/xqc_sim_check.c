/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * The invariants, and the proof that each of them can fail.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_send_queue.h"
#include "tests/sim/xqc_sim.h"

/* data waits this long, with nothing in flight, before it counts as a stall */
#define XQC_SIM_STALL_LIMIT (200 * XQC_SIM_MS)
/*
 * Datagrams may stop this long while a path is usable: leaving a dead path
 * takes three PTOs, 180 ms at most on these links. A link that loses
 * packets loses probes and ACKs too, and each one doubles the PTO.
 */
#define XQC_SIM_RESUME_LIMIT (250 * XQC_SIM_MS)
#define XQC_SIM_RESUME_LIMIT_LOSS (1000 * XQC_SIM_MS)

const char *const xqc_sim_check_name[XQC_SIM_CHECK_N] = {
    [XQC_SIM_INFLIGHT] = "inflight",
    [XQC_SIM_REFCOUNT] = "refcount",
    [XQC_SIM_PACKETS_USED] = "packets-used",
    [XQC_SIM_SCHED_BYTES] = "sched-bytes",
    [XQC_SIM_LOSS_TIMER] = "loss-timer",
    [XQC_SIM_CLOSED_PATH] = "closed-path",
    [XQC_SIM_WAKEUP] = "wakeup",
    [XQC_SIM_STALL] = "stall",
    [XQC_SIM_AMPLIFY] = "amplification",
    [XQC_SIM_RESUME] = "resume",
};

/* a packet of the connection, and the copies of it that exist */
typedef struct {
    xqc_packet_out_t *po;
    uint32_t          copies;
    xqc_bool_t        pending; /* one of them is not on a closed path */
} xqc_sim_po_t;

static struct {
    xqc_sim_po_t *po;
    size_t        n;
    size_t        cap;
} g_pos;

static void
xqc_sim_violation(xqc_sim_check_id_t id, xqc_sim_side_t side, uint64_t path_id,
                  uint64_t got, uint64_t want)
{
    if (!(g_sim.violated & (1u << id)) || g_sim.opt.verbose) {
        printf("%10" PRIu64 " VIOLATION %s: %s path %" PRIu64 ": %" PRIu64
               ", expected %" PRIu64 "\n",
               xqc_sim_elapsed(), xqc_sim_check_name[id],
               side == XQC_SIM_SERVER ? "server" : "client", path_id, got,
               want);
    }
    g_sim.violated |= 1u << id;
    g_sim.violations++;
}

static size_t
xqc_sim_collect(xqc_list_head_t *head)
{
    xqc_list_head_t *pos;

    xqc_list_for_each(pos, head)
    {
        if (g_pos.n == g_pos.cap) {
            g_pos.cap = g_pos.cap ? g_pos.cap * 2 : 1024;
            g_pos.po = realloc(g_pos.po, g_pos.cap * sizeof(*g_pos.po));
            if (g_pos.po == NULL) {
                abort();
            }
        }
        g_pos.po[g_pos.n].po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        g_pos.po[g_pos.n].pending = XQC_FALSE;
        g_pos.po[g_pos.n++].copies = 0;
    }
    return g_pos.n;
}

static int
xqc_sim_po_cmp(const void *a, const void *b)
{
    uintptr_t x = (uintptr_t)((const xqc_sim_po_t *)a)->po;
    uintptr_t y = (uintptr_t)((const xqc_sim_po_t *)b)->po;

    return (x > y) - (x < y);
}

/* the packets of the paths' own lists and counters */
static void
xqc_sim_check_path(xqc_sim_side_t side, xqc_path_ctx_t *path, size_t unacked)
{
    xqc_send_ctl_t   *ctl = path->path_send_ctl;
    xqc_list_head_t  *pos;
    xqc_packet_out_t *po;
    uint64_t          inflight = 0, scheduled = 0;
    size_t            i;
    int               type;

    for (i = 0; i < unacked; i++) {
        po = g_pos.po[i].po;
        if (po->po_path_id == path->path_id
            && (po->po_flag & XQC_POF_IN_FLIGHT))
        {
            inflight += po->po_used_size;
        }
    }

    for (type = 0; type < XQC_SEND_TYPE_N; type++) {
        xqc_list_for_each(pos, &path->path_schedule_buf[type])
        {
            po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
            if (XQC_IS_ACK_ELICITING(po->po_frame_types)) {
                scheduled += po->po_cc_size;
            }
        }
    }

    if (ctl->ctl_bytes_in_flight != inflight) {
        xqc_sim_violation(XQC_SIM_INFLIGHT, side, path->path_id,
                          ctl->ctl_bytes_in_flight, inflight);
    }

    if (path->path_schedule_bytes != scheduled) {
        xqc_sim_violation(XQC_SIM_SCHED_BYTES, side, path->path_id,
                          path->path_schedule_bytes, scheduled);
    }

    /* an end at the anti-amplification limit stops the timer on purpose */
    if (inflight > ctl->ctl_bytes_pmtud_probe_inflight
        && path->path_state < XQC_PATH_STATE_CLOSING
        && !xqc_timer_is_set(&ctl->path_timer_manager, XQC_TIMER_LOSS_DETECTION)
        && !xqc_send_ctl_check_anti_amplification(ctl, 0))
    {
        xqc_sim_violation(XQC_SIM_LOSS_TIMER, side, path->path_id, 0, 1);
    }
}

static xqc_sim_po_t *
xqc_sim_find(xqc_packet_out_t *po)
{
    xqc_sim_po_t key = {po};

    return bsearch(&key, g_pos.po, g_pos.n, sizeof(key), xqc_sim_po_cmp);
}

/* whether the packet lies unacknowledged on a path that is gone */
static xqc_bool_t
xqc_sim_on_closed_path(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    xqc_path_ctx_t *path;

    if (!(po->po_flag & XQC_POF_IN_UNACK_LIST)) {
        return XQC_FALSE;
    }

    path = xqc_conn_find_path_by_path_id(conn, po->po_path_id);
    return path == NULL || path->path_state == XQC_PATH_STATE_CLOSED;
}

/*
 * Packets and copies, over all the lists of the connection. The ACK of one
 * copy releases the original and the other copies, so what lies on a closed
 * path may wait for a copy that is elsewhere, but not for none.
 */
static void
xqc_sim_check_packets(xqc_sim_side_t side, xqc_connection_t *conn)
{
    xqc_sim_po_t     *origin;
    xqc_packet_out_t *po;
    xqc_bool_t        closed;
    size_t            i;

    if (conn->conn_send_queue->sndq_packets_used != g_pos.n) {
        xqc_sim_violation(XQC_SIM_PACKETS_USED, side, 0,
                          conn->conn_send_queue->sndq_packets_used, g_pos.n);
    }

    qsort(g_pos.po, g_pos.n, sizeof(*g_pos.po), xqc_sim_po_cmp);
    for (i = 0; i < g_pos.n; i++) {
        po = g_pos.po[i].po;
        origin = &g_pos.po[i];
        if (po->po_origin != NULL) {
            origin = xqc_sim_find(po->po_origin);
            if (origin == NULL) {
                xqc_sim_violation(XQC_SIM_REFCOUNT, side, po->po_path_id, 0, 1);
                continue;
            }
            origin->copies++;
        }

        closed = xqc_sim_on_closed_path(conn, po);
        origin->pending |= !closed || po->po_acked;
        if (closed && (po->po_flag & XQC_POF_IN_FLIGHT)) {
            xqc_sim_violation(XQC_SIM_CLOSED_PATH, side, po->po_path_id, 1, 0);
        }
    }

    for (i = 0; i < g_pos.n; i++) {
        po = g_pos.po[i].po;
        if (po->po_origin_ref_cnt != g_pos.po[i].copies) {
            xqc_sim_violation(XQC_SIM_REFCOUNT, side, po->po_path_id,
                              po->po_origin_ref_cnt, g_pos.po[i].copies);
        }

        if (po->po_origin == NULL && !g_pos.po[i].pending) {
            xqc_sim_violation(XQC_SIM_CLOSED_PATH, side, po->po_path_id, 1, 0);
        }
    }
}

/* whether the path could send: active, and not at the limit of RFC 9000 8.1 */
static xqc_bool_t
xqc_sim_path_can_send(xqc_path_ctx_t *path)
{
    return path->path_state == XQC_PATH_STATE_ACTIVE
           && !xqc_send_ctl_check_anti_amplification(path->path_send_ctl, 0);
}

static void
xqc_sim_stall(xqc_sim_side_t side, xqc_sim_stall_t *stall, uint64_t path_id,
              xqc_bool_t blocked, uint64_t sent)
{
    if (!blocked || stall->sent != sent || stall->since == 0) {
        stall->since = g_sim.now;
        stall->sent = sent;

    } else if (g_sim.now - stall->since > XQC_SIM_STALL_LIMIT) {
        xqc_sim_violation(XQC_SIM_STALL, side, path_id,
                          g_sim.now - stall->since, XQC_SIM_STALL_LIMIT);
    }
}

/*
 * Packets wait while nothing in flight will release them: those a path was
 * given, or those of the connection that no path was. Once the connection is
 * closing its loss detection has stopped, so the CONNECTION_CLOSE has to
 * leave whatever is in flight.
 */
static void
xqc_sim_check_stall(xqc_sim_side_t side, xqc_connection_t *conn, size_t queued)
{
    xqc_sim_end_t   *end = &g_sim.end[side];
    xqc_bool_t       closing = conn->conn_state >= XQC_CONN_STATE_CLOSING;
    xqc_bool_t       idle = XQC_TRUE, usable = XQC_FALSE, waiting;
    xqc_list_head_t *pos;
    xqc_path_ctx_t  *path;
    int              type;

    xqc_list_for_each(pos, &conn->conn_paths_list)
    {
        path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        waiting = XQC_FALSE;
        for (type = 0; type < XQC_SEND_TYPE_N; type++) {
            waiting |= !xqc_list_empty(&path->path_schedule_buf[type]);
        }

        usable |= xqc_sim_path_can_send(path);
        idle &= path->path_send_ctl->ctl_bytes_in_flight == 0;
        if (path->path_id < XQC_SIM_PATH_MAX) {
            xqc_sim_stall(side, &end->path_stall[path->path_id], path->path_id,
                          waiting && xqc_sim_path_can_send(path)
                              && path->path_send_ctl->ctl_bytes_in_flight == 0,
                          path->path_send_ctl->ctl_bytes_send);
        }
    }

    xqc_sim_stall(side, &end->stall, 0,
                  queued > 0 && usable && (idle || closing), end->sent);
}

/* called each time the engine of the end has run */
void
xqc_sim_check(xqc_sim_side_t side)
{
    xqc_sim_end_t    *end = &g_sim.end[side];
    xqc_connection_t *conn = end->conn;
    xqc_send_queue_t *q;
    xqc_list_head_t  *pos;
    xqc_path_ctx_t   *path;
    size_t            unacked, queued;
    int               i;

    if (conn == NULL || conn->conn_state > XQC_CONN_STATE_CLOSING) {
        return;
    }

    q = conn->conn_send_queue;
    g_pos.n = 0;
    for (i = 0; i < XQC_PNS_N; i++) {
        xqc_sim_collect(&q->sndq_unacked_packets[i]);
    }
    unacked = g_pos.n;

    xqc_sim_collect(&q->sndq_send_packets);
    xqc_sim_collect(&q->sndq_send_packets_high_pri);
    xqc_sim_collect(&q->sndq_lost_packets);
    xqc_sim_collect(&q->sndq_pto_probe_packets);
    xqc_list_for_each(pos, &conn->conn_paths_list)
    {
        path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        for (i = 0; i < XQC_SEND_TYPE_N; i++) {
            xqc_sim_collect(&path->path_schedule_buf[i]);
        }
        xqc_sim_collect(&path->path_reinj_tmp_buf);
        if (conn->conn_state < XQC_CONN_STATE_CLOSING) {
            xqc_sim_check_path(side, path, unacked);
        }
    }
    queued = g_pos.n - unacked;

    if (conn->conn_state < XQC_CONN_STATE_CLOSING) {
        /* these wait for the handshake: they are not ready to be sent */
        xqc_sim_collect(&q->sndq_buff_1rtt_packets);
        xqc_sim_check_packets(side, conn);
    }

    if (end->wake == XQC_SIM_NEVER) {
        xqc_sim_violation(XQC_SIM_WAKEUP, side, 0, 0, 1);
    }

    xqc_sim_check_stall(side, conn, queued);
}

/*
 * RFC 9000 Section 8.1: before a server has validated the client address of
 * a path, it sends to it at most three times the bytes it received from it.
 * Called with each datagram that the server sends, once it is counted.
 */
void
xqc_sim_check_amplification(uint64_t path_id)
{
    xqc_sim_addr_t   *addr = &g_sim.addr[path_id];
    xqc_connection_t *conn = g_sim.end[XQC_SIM_SERVER].conn;
    xqc_path_ctx_t   *path;

    if (conn != NULL && !addr->validated) {
        path = xqc_conn_find_path_by_path_id(conn, path_id);
        addr->validated
            = path_id == XQC_INITIAL_PATH_ID
                  ? (conn->conn_flag & XQC_CONN_FLAG_ADDR_VALIDATED) != 0
                  : path != NULL && path->path_state >= XQC_PATH_STATE_ACTIVE;
    }

    if (!addr->validated && addr->sent > 3 * addr->recv) {
        xqc_sim_violation(XQC_SIM_AMPLIFY, XQC_SIM_SERVER, path_id, addr->sent,
                          3 * addr->recv);
    }
}

/*
 * A link too bad for the time that datagrams take over it to say something
 * about xquic
 */
static xqc_bool_t
xqc_sim_link_unfit(int link)
{
    const xqc_sim_link_t *l = g_sim.link[link];

    return !xqc_sim_net_up(link) || l[0].rate_bps != 0 || l[1].rate_bps != 0
           || xqc_max(l[0].loss_pct, l[1].loss_pct) > 10;
}

/* whether both ends hold an active path over a link fit for it */
static xqc_bool_t
xqc_sim_usable(void)
{
    xqc_connection_t *client = g_sim.end[XQC_SIM_CLIENT].conn;
    xqc_connection_t *server = g_sim.end[XQC_SIM_SERVER].conn;
    xqc_path_ctx_t   *a, *b;
    uint64_t          id;

    if (client == NULL || client->conn_state != XQC_CONN_STATE_ESTABED
        || server == NULL || server->conn_state != XQC_CONN_STATE_ESTABED)
    {
        return XQC_FALSE;
    }

    for (id = 0; id < XQC_SIM_PATH_MAX; id++) {
        if (g_sim.path_link[id] == 0
            || xqc_sim_link_unfit(g_sim.path_link[id] - 1))
        {
            continue;
        }

        a = xqc_conn_find_path_by_path_id(client, id);
        b = xqc_conn_find_path_by_path_id(server, id);
        if (a != NULL && a->path_state == XQC_PATH_STATE_ACTIVE && b != NULL
            && b->path_state == XQC_PATH_STATE_ACTIVE)
        {
            return XQC_TRUE;
        }
    }
    return XQC_FALSE;
}

/*
 * Both ends send datagrams all the time, so they arrive all the time, but
 * for the wait after an outage. After one of every path, the probe that finds
 * a path working again can be as far off as the outage was long, as the PTO
 * doubles (RFC 9002 Section 6.2.1): that time does not count. Called as the
 * scenario advances.
 */
void
xqc_sim_check_resume(void)
{
    xqc_sim_end_t *end;
    xqc_usec_t     from, limit = XQC_SIM_RESUME_LIMIT;
    int            side;

    if (g_sim.link[0][0].loss_pct != 0) {
        limit = XQC_SIM_RESUME_LIMIT_LOSS;
    }

    if (!xqc_sim_usable()) {
        if (g_sim.resume_from != 0) {
            g_sim.resume_from = 0;
            g_sim.outage_from = g_sim.now;
        }
        return;
    }

    if (g_sim.resume_from == 0) {
        g_sim.resume_from = g_sim.now;
        g_sim.resume_from += g_sim.now - g_sim.outage_from;
    }

    for (side = 0; side < XQC_SIM_END_N; side++) {
        end = &g_sim.end[side];
        from = xqc_max(end->dgram_last, g_sim.resume_from);
        from = xqc_max(from, g_sim.end[!side].dgram_start);
        if (g_sim.end[!side].dgram_start == 0 || g_sim.now <= from) {
            continue;
        }

        end->dgram_gap = xqc_max(end->dgram_gap, g_sim.now - from);
        if (g_sim.now - from > limit) {
            xqc_sim_violation(XQC_SIM_RESUME, side, 0, g_sim.now - from, limit);
        }
    }
}

/* a scheduler that never finds a path: what it is given stays queued */
static xqc_path_ctx_t *
xqc_sim_broken_get_path(void *scheduler, xqc_connection_t *conn,
                        xqc_packet_out_t *packet_out, int check_cwnd,
                        int reinject, xqc_bool_t *cc_blocked)
{
    if (xqc_sim_elapsed() < 2000 * XQC_SIM_MS) {
        return xqc_minrtt_scheduler_cb.xqc_scheduler_get_path(
            scheduler, conn, packet_out, check_cwnd, reinject, cc_blocked);
    }
    return NULL;
}

static xqc_scheduler_callback_t g_broken_cb;
static const xqc_sim_sched_t    g_broken_sched = {"broken", &g_broken_cb};

static xqc_int_t
xqc_sim_expect(xqc_sim_check_id_t id)
{
    xqc_bool_t found = (g_sim.violated & (1u << id)) != 0;

    printf("self-test %s: %s\n", xqc_sim_check_name[id],
           found ? "detected" : "NOT DETECTED");
    g_sim.violated = 0;
    return found ? XQC_OK : -XQC_ERROR;
}

/* break one invariant in a healthy connection, and see its check fail */
static xqc_int_t
xqc_sim_break(xqc_sim_check_id_t id)
{
    xqc_sim_end_t    *end = &g_sim.end[XQC_SIM_CLIENT];
    xqc_send_queue_t *q = end->conn->conn_send_queue;
    xqc_path_ctx_t   *path = xqc_conn_find_path_by_path_id(end->conn, 0);
    xqc_send_ctl_t   *ctl = path->path_send_ctl;
    xqc_timer_t      *timer
        = &ctl->path_timer_manager.timer[XQC_TIMER_LOSS_DETECTION];
    xqc_list_head_t  *unacked = &q->sndq_unacked_packets[XQC_PNS_APP_DATA];
    xqc_packet_out_t *po;
    xqc_usec_t        wake = end->wake;

    xqc_sim_check(XQC_SIM_CLIENT);
    if (g_sim.violated != 0 || xqc_list_empty(unacked)
        || ctl->ctl_bytes_in_flight == 0 || !timer->timer_is_set)
    {
        printf("self-test %s: the connection is not fit for it\n",
               xqc_sim_check_name[id]);
        return -XQC_ERROR;
    }

    po = xqc_list_entry(unacked->next, xqc_packet_out_t, po_list);
    switch (id) {
    case XQC_SIM_INFLIGHT:
        ctl->ctl_bytes_in_flight++;
        xqc_sim_check(XQC_SIM_CLIENT);
        ctl->ctl_bytes_in_flight--;
        break;
    case XQC_SIM_REFCOUNT:
        po->po_origin_ref_cnt++;
        xqc_sim_check(XQC_SIM_CLIENT);
        po->po_origin_ref_cnt--;
        break;
    case XQC_SIM_PACKETS_USED:
        q->sndq_packets_used++;
        xqc_sim_check(XQC_SIM_CLIENT);
        q->sndq_packets_used--;
        break;
    case XQC_SIM_SCHED_BYTES:
        path->path_schedule_bytes++;
        xqc_sim_check(XQC_SIM_CLIENT);
        path->path_schedule_bytes--;
        break;
    case XQC_SIM_LOSS_TIMER:
        timer->timer_is_set = 0;
        xqc_sim_check(XQC_SIM_CLIENT);
        timer->timer_is_set = 1;
        break;
    case XQC_SIM_CLOSED_PATH:
        po->po_path_id += XQC_SIM_PATH_MAX;
        xqc_sim_check(XQC_SIM_CLIENT);
        po->po_path_id -= XQC_SIM_PATH_MAX;
        break;
    case XQC_SIM_WAKEUP:
        end->wake = XQC_SIM_NEVER;
        xqc_sim_check(XQC_SIM_CLIENT);
        end->wake = wake;
        break;
    default:
        break;
    }
    return xqc_sim_expect(id);
}

/* returns the number of the invariants whose violation goes unnoticed */
int
xqc_sim_self_test(void)
{
    xqc_sim_opt_t    opt = {1, &xqc_sim_scheds[0], "clean", 0};
    xqc_sim_result_t result;
    int              id, missed = 0;

    xqc_sim_begin(&opt);
    /* in the middle of a round trip, with packets in flight */
    if (xqc_sim_traffic(2001 * XQC_SIM_MS) != XQC_OK) {
        return XQC_SIM_CHECK_N;
    }
    for (id = XQC_SIM_INFLIGHT; id <= XQC_SIM_WAKEUP; id++) {
        missed += xqc_sim_break(id) != XQC_OK;
    }
    xqc_sim_end(&result);

    g_broken_cb = xqc_minrtt_scheduler_cb;
    g_broken_cb.xqc_scheduler_get_path = xqc_sim_broken_get_path;
    opt.sched = &g_broken_sched;
    xqc_sim_begin(&opt);
    xqc_sim_traffic(4000 * XQC_SIM_MS);
    result.violated = g_sim.violated;
    missed += xqc_sim_expect(XQC_SIM_STALL) != XQC_OK;
    g_sim.violated = result.violated;
    missed += xqc_sim_expect(XQC_SIM_RESUME) != XQC_OK;
    xqc_sim_end(&result);

    /* a server allowed ten times the bytes, that resends its flight */
    opt.sched = &xqc_sim_scheds[0];
    opt.scenario = "amplify";
    xqc_sim_begin(&opt);
    xqc_sim_traffic(4000 * XQC_SIM_MS);
    missed += xqc_sim_expect(XQC_SIM_AMPLIFY) != XQC_OK;
    xqc_sim_end(&result);
    return missed;
}
