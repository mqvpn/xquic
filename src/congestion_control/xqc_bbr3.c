/* Copyright (c) 2026, mp0rta
 * Experimental draft-ietf-ccwg-bbr-07. All state belongs to one send_ctl.
 */
#include "src/congestion_control/xqc_bbr3.h"
#include "src/congestion_control/xqc_bbr_common.h"
#include "src/common/xqc_random.h"

#define INF UINT32_MAX
#define SECOND 1000000ULL

static uint32_t
sat(uint64_t n)
{
    return xqc_min(n, INF);
}

static uint32_t
scale(uint32_t n, unsigned percent)
{
    return sat((uint64_t)n * percent / 100);
}

static uint32_t
bdp(xqc_bbr3_t *b, unsigned gain)
{
    if (!b->min_rtt) {
        return b->initial;
    }
    return scale(sat((uint64_t)b->bw * xqc_min(b->min_rtt, INF) / SECOND),
                 gain);
}

static uint32_t
headroom(xqc_bbr3_t *b)
{
    if (b->longterm == INF) {
        return INF;
    }
    uint32_t margin = xqc_max(b->mss, scale(b->longterm, 15));
    return xqc_max(b->longterm, 4 * b->mss + margin) - margin;
}

static void
reset_short(xqc_bbr3_t *b)
{
    b->bw_short = b->inflight_short = INF;
}

static void
enter(xqc_bbr3_t *b, xqc_bbr3_mode_t mode)
{
    static const unsigned gain[] = {277, 50, 90, 100, 100, 125, 100};
    b->mode = mode;
    b->gain = gain[mode];
    b->cwnd_gain = mode == B3_RTT ? 50 : mode == B3_UP ? 225 : 200;
}

static void
init(void *cc, xqc_sample_t *s, xqc_cc_params_t params)
{
    xqc_bbr3_t *b = cc;
    memset(b, 0, sizeof(*b));
    b->delay_exit = !!(params.cc_optimization_flags & XQC_BBR3_FLAG_DELAY_EXIT);
    b->mss = 1200;
    b->initial = b->cwnd = 10 * b->mss;
    b->longterm = INF;
    reset_short(b);
    enter(b, B3_STARTUP);
    b->pacing = scale(b->initial * 1000, b->gain);
    b->quantum = b->pacing / 1000;
}

static void
down(xqc_bbr3_t *b, uint64_t now, uint64_t delivered)
{
    enter(b, B3_DOWN);
    b->cycle_start = now;
    b->probe_rounds = xqc_random() % 2;
    b->wait = 2000000 + xqc_random() % 1000000;
    b->stopping = 1;
    b->next_round = delivered;
    b->latest_bw = b->latest_inflight = b->loss_events = b->loss_pending = 0;
}

static void
refill(xqc_bbr3_t *b, uint64_t delivered)
{
    reset_short(b);
    b->up_acked = b->slope = b->precaution = b->stopping = 0;
    b->next_round = delivered;
    enter(b, B3_REFILL);
}

/* §5.5.10.2 HandleLostPacket. Count only original transmissions still
 * in flight at loss detection. A PTO copy alone cannot arm undo. */
void
xqc_bbr3_loss(xqc_send_ctl_t *ctl, xqc_packet_out_t *p, uint64_t now)
{
    xqc_bbr3_t *b = ctl->ctl_cong;
    uint64_t size = p->po_used_size;
    if (!size || p->po_bbr3_loss_epoch) {
        return;
    }
    if (!b->recovery || p->po_sent_time > b->recovery) {
        b->recovery = now;
        b->loss_epoch++;
        b->outstanding = 0;
        b->undo = B3_DRAIN; /* Neither STARTUP nor UP was interrupted. */
        b->saved_bw = b->bw_short;
        b->saved_short = b->inflight_short;
        b->saved_long = b->longterm;
        if (b->mode != B3_RTT) {
            b->saved_cwnd = b->cwnd;
        }
    }
    p->po_bbr3_loss_epoch = b->loss_epoch;
    b->outstanding++;
    if (ctl->path_timer_manager.log) {
        xqc_log(ctl->path_timer_manager.log, XQC_LOG_DEBUG,
                "|bbr3_loss|path:%ui|time:%ui|size:%ud|tx:%ui|epoch:%ui|",
                ctl->ctl_path->path_id, now, p->po_used_size,
                p->po_tx_in_flight, b->loss_epoch);
    }
    if (!b->loss_pending) {
        b->loss_round = ctl->ctl_delivered;
    }
    b->loss_pending = 1;
    b->loss_events++;
    b->lost += size;
    uint64_t lost = b->lost - p->po_bbr3_lost_bytes;
    uint64_t tx = p->po_tx_in_flight;
    if (!b->check_loss || lost <= tx / 50 || tx < size) {
        return;
    }

    b->risky = 1;
    b->check_loss = 0;
    if (!p->po_is_app_limited) {
        uint64_t prev = tx - size;
        uint64_t prior = lost - size;
        uint64_t prefix = prior > prev / 50 ? 0 : (prev - 50 * prior) / 49;
        uint32_t target = xqc_min(bdp(b, 100), b->cwnd);
        b->longterm = xqc_max(sat(prev + prefix), scale(target, 70));
    }
    if (b->mode == B3_UP) {
        b->undo = B3_UP;
        down(b, now, ctl->ctl_delivered);
    }
}

/* §5.5.11 Require evidence for every loss in the recovery epoch. */
void
xqc_bbr3_acked(xqc_send_ctl_t *ctl, xqc_packet_out_t *p)
{
    xqc_bbr3_t *b = ctl->ctl_cong;

    if (!p->po_bbr3_loss_epoch || p->po_bbr3_loss_epoch != b->loss_epoch ||
        !b->outstanding) {
        return;
    }
    p->po_bbr3_loss_epoch = 0;
    if (--b->outstanding) {
        return;
    }
    if (ctl->path_timer_manager.log) {
        xqc_log(ctl->path_timer_manager.log, XQC_LOG_DEBUG,
                "|bbr3_undo|path:%ui|epoch:%ui|", ctl->ctl_path->path_id,
                b->loss_epoch);
    }
    b->recovery = b->loss_events = b->loss_pending = 0;
    b->full_bw = b->plateau = 0;
    b->bw_short = xqc_max(b->saved_bw, b->bw_short);
    b->inflight_short = xqc_max(b->saved_short, b->inflight_short);
    b->longterm = xqc_max(b->saved_long, b->longterm);
    b->cwnd = xqc_max(b->saved_cwnd, b->cwnd);
    if (b->undo == B3_STARTUP) {
        b->full = 0;
        if (b->mode != B3_RTT) {
            enter(b, B3_STARTUP);
        }
    } else if (b->undo == B3_UP && b->mode != B3_RTT && b->mode != B3_UP) {
        refill(b, ctl->ctl_delivered);
    }
}

static void
raise_slope(xqc_bbr3_t *b)
{
    b->step = xqc_max(b->cwnd >> b->slope, b->mss);
    if (b->slope < 30) {
        b->slope++;
    }
}

/* §5.3.3.9 UpdateProbeBWCyclePhase */
static void
probe(xqc_bbr3_t *b, xqc_sample_t *s, uint32_t rate, int high)
{
    /* A probe interrupted by ProbeRTT still has one round of feedback. */
    if (b->mode == B3_RTT && b->round_start && b->stopping) {
        b->check_loss = b->stopping = 0;
    }
    if (b->mode < B3_DOWN || b->mode > B3_UP) {
        return;
    }
    int limited = s->send_ctl ? b->limited : s->prior_inflight >= b->cwnd;
    if (b->stopping && b->round_start && s->now > b->cycle_start) {
        b->check_loss = b->stopping = 0;
        if (!s->is_app_limited) {
            b->prev_bw = b->cycle_bw;
            b->cycle_bw = 0;
        }
        if (b->precaution && !b->risky) {
            refill(b, s->total_acked);
            return;
        }
    }
    if (!high && b->longterm != INF) {
        b->longterm = xqc_max(b->longterm, sat(s->tx_in_flight));
        if (b->mode == B3_UP && limited && b->cwnd >= b->longterm) {
            b->up_acked += s->acked;
            b->longterm = sat(b->longterm + b->up_acked / b->step * b->mss);
            b->up_acked %= b->step;
            if (b->round_start) {
                raise_slope(b);
            }
        }
    }
    if (b->mode == B3_DOWN || b->mode == B3_CRUISE) {
        uint32_t target = xqc_min(bdp(b, 100), b->cwnd);
        unsigned rounds = xqc_max(1, (target + b->mss - 1ULL) / b->mss);
        if (s->now - b->cycle_start > b->wait ||
            b->probe_rounds >= xqc_min(rounds, 63)) {
            refill(b, s->total_acked);
        } else if (b->mode == B3_DOWN && s->bytes_inflight <= headroom(b) &&
                   s->bytes_inflight <=
                       xqc_max(xqc_max(4 * b->mss, b->quantum),
                               sat((uint64_t)b->max_bw *
                                   xqc_min(b->min_rtt, INF) / SECOND))) {
            enter(b, B3_CRUISE);
        }
    } else if (b->mode == B3_REFILL && b->round_start) {
        b->check_loss = 1;
        b->next_round = s->total_acked;
        b->plateau = 0;
        b->full_bw = rate;
        if (b->delay_exit) {
            b->up_start = s->now;
            b->excess = 0;
        }
        enter(b, B3_UP);
        raise_slope(b);
    } else if (b->mode == B3_UP) {
        if (b->risky && s->bytes_inflight >= b->longterm) {
            b->precaution = 1;
        } else if (b->delay_exit && b->excess && b->min_rtt > 128 &&
                   s->now >= b->up_start && s->now - b->up_start >= b->min_rtt) {
            if (s->send_ctl && s->send_ctl->path_timer_manager.log) {
                xqc_log(s->send_ctl->path_timer_manager.log, XQC_LOG_DEBUG,
                        "|bbr3_delay|up|time:%ui|", s->now);
            }
        } else if (limited && b->cwnd >= b->longterm) {
            b->plateau = 0;
            b->full_bw = rate;
            return;
        } else if (b->plateau < 3) {
            return;
        }
        b->risky = 0;
        down(b, s->now, s->total_acked);
    }
}

static void
finish_rtt(xqc_bbr3_t *b, uint64_t now, uint64_t delivered)
{
    b->stamp = now;
    b->cwnd = xqc_max(b->saved_cwnd, b->cwnd);
    reset_short(b);
    if (b->full) {
        down(b, now, delivered);
        enter(b, B3_CRUISE);
    } else {
        enter(b, B3_STARTUP);
    }
}

static void
probe_rtt(xqc_bbr3_t *b, xqc_sample_t *s)
{
    int expired =
        b->min_rtt && s->now > b->stamp && s->now - b->stamp > 10 * SECOND;
    if (expired && !b->idle && b->mode != B3_RTT) {
        b->rtt_cap = bdp(b, 50);
        b->saved_cwnd = b->recovery ? xqc_max(b->saved_cwnd, b->cwnd) : b->cwnd;
        b->done = b->rtt_round = 0;
        b->stopping = 1;
        b->next_round = s->total_acked;
        enter(b, B3_RTT);
    }
    if (s->rtt && (expired || !b->min_rtt || s->rtt < b->min_rtt)) {
        b->min_rtt = s->rtt;
        b->stamp = s->now;
    }
    if (s->delivered) {
        b->idle = 0;
    }
    if (b->mode != B3_RTT) {
        return;
    }
    if (s->send_ctl) {
        s->send_ctl->ctl_app_limited =
            xqc_max(1, s->total_acked + s->bytes_inflight);
    }
    b->rtt_cap = xqc_max(4 * b->mss, xqc_min(b->rtt_cap, bdp(b, 50)));
    if (!b->done && s->bytes_inflight <= b->rtt_cap) {
        b->done = s->now + 200000;
        b->next_round = s->total_acked;
    } else if (b->done) {
        b->rtt_round |= b->round_start;
        if (b->rtt_round && s->now > b->done) {
            finish_rtt(b, s->now, s->total_acked);
        }
    }
}

static void
aggregate(xqc_bbr3_t *b, xqc_sample_t *s)
{
    uint64_t elapsed = s->now - b->epoch_start;
    uint64_t expected = (uint64_t)b->bw * xqc_min(elapsed, INF) / SECOND;
    if (b->epoch_bytes <= expected || elapsed > INF) {
        b->epoch_start = s->now;
        expected = b->epoch_bytes = 0;
    }
    b->epoch_bytes += s->acked;
    unsigned slot = b->round % 10;
    if (b->round_start) {
        if (!b->full) {
            memset(b->history, 0, sizeof(b->history));
        }
        b->history[slot] = 0;
    }
    uint32_t extra = xqc_min(b->epoch_bytes - expected, b->cwnd);
    b->history[slot] = xqc_max(b->history[slot], extra);
    b->extra = 0;
    for (int i = 0; i < 10; i++) {
        b->extra = xqc_max(b->extra, b->history[i]);
    }
}

/* §5.6 UpdateControlParameters */
static void
control(xqc_bbr3_t *b, xqc_sample_t *s)
{
    b->bw = xqc_min(b->max_bw, b->bw_short);
    uint32_t rate = sat((uint64_t)b->bw * b->gain * 99 / 10000);
    if (rate && (b->full || rate > b->pacing)) {
        b->pacing = rate;
    }
    b->quantum = xqc_max(2 * b->mss, xqc_min(65536, b->pacing / 1000));
    uint64_t budget = (uint64_t)bdp(b, b->cwnd_gain) + b->extra;
    budget = xqc_max(budget, xqc_max(b->quantum, 4 * b->mss));
    if (b->mode == B3_UP) {
        budget += 2 * b->mss;
    }
    uint32_t grown = sat((uint64_t)b->cwnd + s->acked);
    if (b->full) {
        b->cwnd = xqc_min(grown, budget);
    } else if (b->cwnd < budget || s->total_acked < b->initial) {
        b->cwnd = grown;
    }

    uint32_t cap = b->inflight_short;
    if (b->mode == B3_RTT || b->mode == B3_CRUISE) {
        cap = xqc_min(cap, headroom(b));
    } else if (b->mode >= B3_DOWN) {
        cap = xqc_min(cap, b->longterm);
    }
    if (b->mode == B3_RTT) {
        cap = xqc_min(cap, b->rtt_cap);
    }
    b->cwnd = xqc_max(4 * b->mss, xqc_min(cap, b->cwnd));
    if (b->collapsed) {
        b->cwnd = 2 * b->mss;
        b->collapsed = 0;
    }
}

/* Inspired by draft-huitema-ccwg-bbr-realtime-00 sections 4.1 and 4.5.
 * Require a full window and count only fresh, consecutive observations. */
static void
observe_delay(xqc_bbr3_t *b, xqc_sample_t *s)
{
    if (!s->rtt || s->now <= b->sampled_at || s->now - b->sampled_at <= 1000) {
        return;
    }
    b->sampled_at = s->now;
    b->rtt_window[b->cursor] = s->rtt;
    b->cursor = (b->cursor + 1) % 7;
    uint64_t low = b->rtt_window[0];
    for (unsigned i = 1; i < 7; i++) {
        low = xqc_min(low, b->rtt_window[i]);
    }
    if (b->min_rtt > 128 && low > b->min_rtt &&
        low - b->min_rtt > b->min_rtt / 4 + 128) {
        if (b->excess < 8) {
            b->excess++;
        }
    } else {
        b->excess = 0;
    }
}

/* §5.2.3 One update per ACK batch, even without a usable rate sample. */
static void
ack(void *cc, xqc_sample_t *s)
{
    xqc_bbr3_t *b = cc;
    if (!s->acked) {
        return;
    }
    if (s->send_ctl && s->send_ctl->ctl_path) {
        size_t mtu = s->send_ctl->ctl_path->curr_pkt_out_size;
        if (mtu >= 1200 && mtu <= 65535) {
            b->mss = mtu;
        }
    }
    uint32_t rate = s->interval ? sat(s->delivered * SECOND / s->interval) : 0;
    unsigned previous = b->mode;
    (void)previous;
    b->latest_bw = xqc_max(rate, b->latest_bw);
    b->latest_inflight = xqc_max(s->delivered, b->latest_inflight);
    int loss_start = s->prior_delivered >= b->loss_round;
    b->round_start = s->prior_delivered >= b->next_round;
    if (b->round_start) {
        b->next_round = s->total_acked;
        b->round++;
        b->probe_rounds++;
    }
    if (rate && (!s->is_app_limited || rate >= b->max_bw)) {
        b->cycle_bw = xqc_max(b->cycle_bw, rate);
        b->max_bw = xqc_max(b->cycle_bw, b->prev_bw);
    }
    if (loss_start && b->loss_pending && b->mode != B3_STARTUP &&
        b->mode != B3_REFILL && b->mode != B3_UP) {
        if (b->bw_short == INF) {
            b->bw_short = b->max_bw;
        }
        if (b->inflight_short == INF) {
            b->inflight_short = b->cwnd;
        }
        b->bw_short = xqc_max(b->latest_bw, scale(b->bw_short, 70));
        b->inflight_short =
            xqc_max(b->latest_inflight, scale(b->inflight_short, 70));
    }
    aggregate(b, s);
    if (rate && b->round_start && !s->is_app_limited && b->plateau < 3) {
        if (4ULL * rate >= 5ULL * b->full_bw) {
            b->full_bw = rate;
            b->plateau = 0;
        } else if (++b->plateau == 3) {
            b->full = 1;
        }
    }
    int high = b->lost - b->prior_lost > s->tx_in_flight / 50;
    if (b->mode == B3_STARTUP && !b->full && loss_start && b->recovery &&
        high && b->loss_events >= 6) {
        b->full = 1;
        b->undo = B3_STARTUP;
        b->longterm = xqc_max(bdp(b, 100), b->latest_inflight);
    }
    if (b->delay_exit) {
        observe_delay(b, s);
        if (b->mode == B3_STARTUP && !b->full && b->excess >= 8) {
            b->full = 1;
            if (s->send_ctl && s->send_ctl->path_timer_manager.log) {
                xqc_log(s->send_ctl->path_timer_manager.log, XQC_LOG_DEBUG,
                        "|bbr3_delay|startup|time:%ui|", s->now);
            }
        }
    }
    if (b->mode == B3_STARTUP && b->full) {
        enter(b, B3_DRAIN);
        b->drain_round = b->round;
    }
    if (b->mode == B3_DRAIN &&
        (s->bytes_inflight <=
             xqc_max(bdp(b, 100), xqc_max(4 * b->mss, b->quantum)) ||
         b->round - b->drain_round > 3)) {
        down(b, s->now, s->total_acked);
    }
    probe(b, s, rate, high);
    probe_rtt(b, s);
    if (loss_start) {
        b->loss_round = s->total_acked;
        b->latest_bw = rate;
        b->latest_inflight = s->delivered;
        b->loss_events = b->loss_pending = 0;
    }
    if (b->recovery && s->po_sent_time > b->recovery) {
        b->recovery = 0;
        b->cwnd = xqc_max(b->saved_cwnd, b->cwnd);
    }
    control(b, s);
    if (b->round_start) {
        b->limited = 0;
    }
    if (s->send_ctl && s->send_ctl->path_timer_manager.log) {
        xqc_log(s->send_ctl->path_timer_manager.log, XQC_LOG_DEBUG,
                "|bbr3|path:%ui|time:%ui|state:%ud|round:%ui|max_bw:%ud|"
                "short_bw:%ud|from:%ud|plateau:%ud|high_loss:%d|"
                "rate:%ud|extra:%ud|long:%ud|short:%ud|acked:%ud|lost_"
                "total:%ui|pg:%ud|cg:%ud|",
                s->send_ctl->ctl_path->path_id, s->now, (unsigned)b->mode,
                b->round, b->max_bw, b->bw_short, previous, b->plateau, high,
                rate, b->extra, b->longterm, b->inflight_short, s->acked,
                b->lost, b->gain, b->cwnd_gain);
    }
}

static void
idle(void *cc, uint64_t delivered)
{
    xqc_bbr3_t *b = cc;
    b->idle = 1;
    b->epoch_start = b->last_send;
    b->epoch_bytes = 0;
    if (b->mode == B3_RTT && b->done && b->last_send > b->done) {
        finish_rtt(b, b->last_send, delivered);
    } else if (b->mode >= B3_DOWN && b->mode <= B3_UP && b->bw) {
        b->pacing = xqc_max(1, scale(b->bw, 99));
    }
}

static void
reset(void *cc)
{
    xqc_bbr3_t *b = cc;
    uint64_t lost = b->lost, epoch = b->loss_epoch;
    uint32_t mss = b->mss;
    init(b, NULL, (xqc_cc_params_t){
        .cc_optimization_flags = b->delay_exit ? XQC_BBR3_FLAG_DELAY_EXIT : 0});
    b->lost = lost;
    b->loss_epoch = epoch;
    b->mss = mss;
    b->cwnd = 2 * mss;
    b->collapsed = 1;
}

static size_t
size_of_bbr3(void)
{
    return sizeof(xqc_bbr3_t);
}

#define B3_GET(type, name, expr)                                               \
    static type name(void *cc)                                                 \
    {                                                                          \
        xqc_bbr3_t *b = cc;                                                    \
        return (expr);                                                         \
    }
B3_GET(uint8_t, mode, b->mode)
B3_GET(uint64_t, min_rtt, b->min_rtt)
B3_GET(uint8_t, is_idle, b->idle)
B3_GET(uint8_t, full, b->full)
B3_GET(uint8_t, recovering, b->recovery != 0)
B3_GET(uint64_t, recovery_start, b->recovery)
B3_GET(uint8_t, conservation, b->collapsed)
B3_GET(uint8_t, round_start, b->round_start)
B3_GET(float, pacing_gain, b->gain / 100.f)
B3_GET(float, cwnd_gain, b->cwnd_gain / 100.f)
B3_GET(uint64_t, cwnd, b->cwnd)
B3_GET(uint32_t, pacing, b->pacing)
B3_GET(uint32_t, bandwidth, b->bw)
B3_GET(int, startup, b->mode == B3_STARTUP)
B3_GET(int, recovery, b->recovery != 0)

static xqc_bbr_info_interface_t info = {
    mode,           min_rtt,      is_idle,     full,        recovering,
    recovery_start, conservation, round_start, pacing_gain, cwnd_gain};

const xqc_cong_ctrl_callback_t xqc_bbr3_cb = {
    .xqc_cong_ctl_size = size_of_bbr3,
    .xqc_cong_ctl_init_bbr = init,
    .xqc_cong_ctl_on_ack_multiple_pkts = ack,
    .xqc_cong_ctl_get_cwnd = cwnd,
    .xqc_cong_ctl_get_pacing_rate = pacing,
    .xqc_cong_ctl_get_bandwidth_estimate = bandwidth,
    .xqc_cong_ctl_restart_from_idle = idle,
    .xqc_cong_ctl_reset_cwnd = reset,
    .xqc_cong_ctl_info_cb = &info,
    .xqc_cong_ctl_in_recovery = recovery,
    .xqc_cong_ctl_in_slow_start = startup};
