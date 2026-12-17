/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * BBRv2 PROBE_BW wait, picked when a connection's BBRv2 leaves DRAIN, and
 * BBRv2's min_rtt filter and PROBE_RTT schedule.
 */

#include <CUnit/CUnit.h>
#include <string.h>

#include "xquic/xquic.h"
#include "src/congestion_control/xqc_bbr2.h"
#include "src/congestion_control/xqc_sample.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_send_ctl.h"
#include "xqc_common_test.h"
#include "xqc_bbr2_test.h"

#ifdef XQC_ENABLE_BBR2

/*
 * Mirror the private constants of xqc_bbr2.c: the default wait is
 * xqc_bbr2_bw_probe_base_us plus up to xqc_bbr2_bw_probe_rand_us, and fast
 * convergence waits 1 + xqc_bbr2_fast_convergence_probe_round_base plus up
 * to xqc_bbr2_fast_convergence_probe_round_rand - 1 round trips.
 */
#define BBR2_TEST_PROBE_BASE_US     2000000
#define BBR2_TEST_PROBE_RAND_US     1000000
#define BBR2_TEST_FC_MIN_ROUNDS     5
#define BBR2_TEST_FC_MAX_ROUNDS     8

/*
 * Leave DRAIN on one ACK, nothing in flight, of a client connection whose
 * BBRv2 has min_rtt_us as its minimum RTT; return the PROBE_BW wait.
 */
static uint32_t
bbr2_test_probe_wait(uint32_t cc_flags, xqc_usec_t min_rtt_us)
{
    xqc_conn_settings_t    settings;
    xqc_conn_ssl_config_t  ssl_config;
    xqc_engine_t          *engine;
    xqc_connection_t      *conn;
    xqc_send_ctl_t        *ctl;
    xqc_bbr2_t            *bbr2;
    xqc_sample_t           sampler;
    const xqc_cid_t       *cid;
    xqc_usec_t             now;
    uint32_t               wait;

    engine = test_create_engine();
    CU_ASSERT_PTR_NOT_NULL_FATAL(engine);

    memset(&settings, 0, sizeof(settings));
    settings.proto_version = XQC_VERSION_V1;
    settings.cong_ctrl_callback = xqc_bbr2_cb;
    settings.cc_params.cc_optimization_flags = cc_flags;

    memset(&ssl_config, 0, sizeof(ssl_config));
    cid = xqc_connect(engine, &settings, NULL, 0, "", 0, &ssl_config,
                      NULL, 0, "transport", NULL);
    CU_ASSERT_PTR_NOT_NULL_FATAL(cid);
    conn = xqc_engine_conns_hash_find(engine, cid, 's');
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);

    ctl = conn->conn_initial_path->path_send_ctl;
    bbr2 = (xqc_bbr2_t *)ctl->ctl_cong;
    now = xqc_monotonic_timestamp();

    bbr2->mode = BBR2_DRAIN;
    bbr2->full_bandwidth_reached = TRUE;
    bbr2->bw_hi[0] = 1250000;
    bbr2->min_rtt = min_rtt_us;
    bbr2->min_rtt_stamp = now;
    bbr2->probe_rtt_min_us = min_rtt_us;
    bbr2->probe_rtt_min_us_stamp = now;

    memset(&sampler, 0, sizeof(sampler));
    sampler.send_ctl = ctl;
    sampler.now = now;
    sampler.rtt = 20000;
    sampler.srtt = 20000;
    xqc_bbr2_cb.xqc_cong_ctl_on_ack_multiple_pkts(bbr2, &sampler);

    CU_ASSERT_EQUAL(bbr2->mode, BBR2_PROBE_BW);
    wait = bbr2->probe_wait_us;
    xqc_engine_destroy(engine);
    return wait;
}

#endif

/*
 * Fast convergence probes again after a few round trips. The wait was
 * computed and dropped, so it stayed 0 and PROBE_BW went back to REFILL
 * on the next ACK.
 */
void
xqc_test_bbr2_probe_wait_fast_convergence(void)
{
#if defined(XQC_ENABLE_BBR2) && XQC_BBR2_PLUS_ENABLED
    for (int i = 0; i < 16; i++) {
        uint32_t wait = bbr2_test_probe_wait(XQC_BBR2_FLAG_FAST_CONVERGENCE,
                                             20000);
        CU_ASSERT(wait >= BBR2_TEST_FC_MIN_ROUNDS * 20000);
        CU_ASSERT(wait <= BBR2_TEST_FC_MAX_ROUNDS * 20000);
    }
#endif
}

/*
 * A long min_rtt caps the fast-convergence wait at the default base, and
 * without fast convergence the default wait is kept.
 */
void
xqc_test_bbr2_probe_wait_bounds(void)
{
#ifdef XQC_ENABLE_BBR2
    uint32_t wait;

#if XQC_BBR2_PLUS_ENABLED
    wait = bbr2_test_probe_wait(XQC_BBR2_FLAG_FAST_CONVERGENCE, 600000);
    CU_ASSERT_EQUAL(wait, BBR2_TEST_PROBE_BASE_US);
#endif

    wait = bbr2_test_probe_wait(XQC_BBR2_FLAG_NONE, 20000);
    CU_ASSERT(wait >= BBR2_TEST_PROBE_BASE_US);
    CU_ASSERT(wait < BBR2_TEST_PROBE_BASE_US + BBR2_TEST_PROBE_RAND_US);
#endif
}

#ifdef XQC_ENABLE_BBR2

/* A 50 Mbit/s bottleneck and a 10 ms path RTT: a BDP of 62500 bytes */
#define XQC_BBR2_TEST_BW            6250000
#define XQC_BBR2_TEST_PATH_RTT      10000
#define XQC_BBR2_TEST_SEC           1000000
#define XQC_BBR2_TEST_BDP           62500
/* ACKs per round trip, each for an equal share of the flight */
#define XQC_BBR2_TEST_ACKS          10

typedef struct {
    xqc_engine_t      *engine;
    xqc_send_ctl_t    *ctl;
    void              *cong;
    xqc_timestamp_pt   saved_clock;
    uint64_t           delivered;
} bbr2_rtt_test_path_t;

static xqc_usec_t bbr2_rtt_test_clock;

static xqc_usec_t bbr2_rtt_test_now(void);
static void bbr2_rtt_test_path_init(bbr2_rtt_test_path_t *p);
static void bbr2_rtt_test_path_free(bbr2_rtt_test_path_t *p);
static xqc_usec_t bbr2_rtt_test_round(bbr2_rtt_test_path_t *p,
    uint64_t app_bytes, xqc_usec_t path_rtt_us);
static uint64_t bbr2_rtt_test_min_rtt(bbr2_rtt_test_path_t *p);
static uint8_t bbr2_rtt_test_mode(bbr2_rtt_test_path_t *p);

static xqc_usec_t
bbr2_rtt_test_now(void)
{
    return bbr2_rtt_test_clock;
}

/*
 * A client connection with BBRv2 as its congestion controller, created on
 * a fake clock that stays installed until bbr2_rtt_test_path_free().
 */
static void
bbr2_rtt_test_path_init(bbr2_rtt_test_path_t *p)
{
    xqc_conn_settings_t    settings;
    xqc_conn_ssl_config_t  ssl_config;
    xqc_connection_t      *conn;
    const xqc_cid_t       *cid;

    memset(p, 0, sizeof(*p));
    p->saved_clock = xqc_monotonic_timestamp;
    bbr2_rtt_test_clock = XQC_BBR2_TEST_SEC;
    xqc_monotonic_timestamp = bbr2_rtt_test_now;

    p->engine = test_create_engine();
    CU_ASSERT_PTR_NOT_NULL_FATAL(p->engine);

    memset(&settings, 0, sizeof(settings));
    settings.proto_version = XQC_VERSION_V1;
    settings.cong_ctrl_callback = xqc_bbr2_cb;

    memset(&ssl_config, 0, sizeof(ssl_config));
    cid = xqc_connect(p->engine, &settings, NULL, 0, "", 0, &ssl_config,
                      NULL, 0, "transport", NULL);
    CU_ASSERT_PTR_NOT_NULL_FATAL(cid);
    conn = xqc_engine_conns_hash_find(p->engine, cid, 's');
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);

    p->ctl = conn->conn_initial_path->path_send_ctl;
    p->cong = p->ctl->ctl_cong;
}

static void
bbr2_rtt_test_path_free(bbr2_rtt_test_path_t *p)
{
    xqc_engine_destroy(p->engine);
    xqc_monotonic_timestamp = p->saved_clock;
}

/*
 * One round trip of a sender that has app_bytes to send in it, or more than
 * its cwnd when app_bytes is 0, on a path whose RTT without a queue is
 * path_rtt_us. The sender puts what it has in flight, up to its cwnd; it is
 * application-limited when it has less. What the bottleneck cannot carry
 * within path_rtt_us waits in its queue, so the round trip lasts the longer
 * of path_rtt_us and flight / XQC_BBR2_TEST_BW. XQC_BBR2_TEST_ACKS evenly
 * spaced ACKs acknowledge the flight, each with that RTT, which is returned.
 */
static xqc_usec_t
bbr2_rtt_test_round(bbr2_rtt_test_path_t *p, uint64_t app_bytes,
    xqc_usec_t path_rtt_us)
{
    xqc_sample_t  sampler;
    uint64_t      flight, acked, round_delivered;
    uint32_t      app_limited;
    xqc_usec_t    rtt;
    int           i;

    flight = xqc_bbr2_cb.xqc_cong_ctl_get_cwnd(p->cong);
    app_limited = app_bytes > 0 && app_bytes < flight;
    if (app_limited) {
        flight = app_bytes;
    }

    acked = flight / XQC_BBR2_TEST_ACKS;
    round_delivered = p->delivered;
    rtt = xqc_max(path_rtt_us,
                  flight * XQC_BBR2_TEST_SEC / XQC_BBR2_TEST_BW);

    for (i = 0; i < XQC_BBR2_TEST_ACKS; i++) {
        bbr2_rtt_test_clock += rtt / XQC_BBR2_TEST_ACKS;
        p->delivered += acked;

        memset(&sampler, 0, sizeof(sampler));
        sampler.send_ctl = p->ctl;
        sampler.now = bbr2_rtt_test_clock;
        sampler.po_sent_time = bbr2_rtt_test_clock - rtt;
        sampler.prior_delivered = round_delivered;
        sampler.total_acked = p->delivered;
        sampler.acked = acked;
        sampler.delivered = flight;
        sampler.interval = rtt;
        sampler.rtt = rtt;
        sampler.srtt = rtt;
        sampler.prior_inflight = flight;
        sampler.bytes_inflight = flight;
        sampler.tx_in_flight = flight;
        sampler.is_app_limited = app_limited;
        xqc_bbr2_cb.xqc_cong_ctl_on_ack_multiple_pkts(p->cong, &sampler);
    }

    return rtt;
}

static uint64_t
bbr2_rtt_test_min_rtt(bbr2_rtt_test_path_t *p)
{
    return xqc_bbr2_cb.xqc_cong_ctl_info_cb->min_rtt(p->cong);
}

static uint8_t
bbr2_rtt_test_mode(bbr2_rtt_test_path_t *p)
{
    return xqc_bbr2_cb.xqc_cong_ctl_info_cb->mode(p->cong);
}

#endif

/*
 * A sender that keeps its whole cwnd in flight, as a sender pacing above the
 * bottleneck's rate does (in STARTUP, in PROBE_UP, or with a bandwidth
 * estimate above the link's rate), queues what exceeds the BDP at the
 * bottleneck, so its RTT samples hold that queue when the probe_rtt_min_us
 * window ends. BBR must not raise min_rtt to them before the PROBE_RTT that
 * starts then has drained the queue (draft-ietf-ccwg-bbr-07 Section
 * 5.3.4.1): that PROBE_RTT keeps the path's RTT as min_rtt, bounds the cwnd
 * below the BDP, and drains the queue within its first round trip.
 */
void
xqc_test_bbr2_probe_rtt_own_queue(void)
{
#ifdef XQC_ENABLE_BBR2
    bbr2_rtt_test_path_t  p;
    xqc_usec_t            end, rtt = 0;
    int                   probe_rtt = 0;

    bbr2_rtt_test_path_init(&p);
    end = bbr2_rtt_test_clock + 6 * XQC_BBR2_TEST_SEC;
    while (bbr2_rtt_test_clock < end && !probe_rtt) {
        rtt = bbr2_rtt_test_round(&p, 0, XQC_BBR2_TEST_PATH_RTT);
        probe_rtt = bbr2_rtt_test_mode(&p) == BBR2_PROBE_RTT;
    }
    CU_ASSERT_FATAL(probe_rtt);
    CU_ASSERT(rtt > XQC_BBR2_TEST_PATH_RTT);

    CU_ASSERT_EQUAL(bbr2_rtt_test_min_rtt(&p), XQC_BBR2_TEST_PATH_RTT);
    CU_ASSERT(xqc_bbr2_cb.xqc_cong_ctl_get_cwnd(p.cong) < XQC_BBR2_TEST_BDP);
    rtt = bbr2_rtt_test_round(&p, 0, XQC_BBR2_TEST_PATH_RTT);
    CU_ASSERT_EQUAL(rtt, XQC_BBR2_TEST_PATH_RTT);
    CU_ASSERT_EQUAL(bbr2_rtt_test_mode(&p), BBR2_PROBE_RTT);
    bbr2_rtt_test_path_free(&p);
#endif
}

/*
 * The path's own RTT rises from 10 to 40 ms, a longer route, under a sender
 * whose flight stays below the BDP. PROBE_RTT starts once no sample has been
 * as low for the 5 s of the probe_rtt_min_us window, and min_rtt follows the
 * new RTT once none has for the 10 s of the min_rtt window (probe_rtt_win_ms
 * and min_rtt_win_sec of Google's BBRv2; MinRTTFilterLen of
 * draft-ietf-ccwg-bbr-07 Section 5.5.7.2).
 */
void
xqc_test_bbr2_min_rtt_path_rtt_rises(void)
{
#ifdef XQC_ENABLE_BBR2
    bbr2_rtt_test_path_t  p;
    xqc_usec_t            rise, end, probe_rtt_at = 0, followed_at = 0;
    xqc_usec_t            path_rtt = 4 * XQC_BBR2_TEST_PATH_RTT;
    uint64_t              app_bytes = 10 * XQC_MSS;

    bbr2_rtt_test_path_init(&p);
    end = bbr2_rtt_test_clock + XQC_BBR2_TEST_SEC;
    while (bbr2_rtt_test_clock < end) {
        bbr2_rtt_test_round(&p, app_bytes, XQC_BBR2_TEST_PATH_RTT);
    }
    CU_ASSERT_EQUAL(bbr2_rtt_test_min_rtt(&p), XQC_BBR2_TEST_PATH_RTT);

    rise = bbr2_rtt_test_clock;
    end = rise + 12 * XQC_BBR2_TEST_SEC;
    while (bbr2_rtt_test_clock < end) {
        bbr2_rtt_test_round(&p, app_bytes, path_rtt);
        if (!probe_rtt_at && bbr2_rtt_test_mode(&p) == BBR2_PROBE_RTT) {
            probe_rtt_at = bbr2_rtt_test_clock;
        }
        if (!followed_at && bbr2_rtt_test_min_rtt(&p) == path_rtt) {
            followed_at = bbr2_rtt_test_clock;
        }
    }

    CU_ASSERT(probe_rtt_at > rise + 5 * XQC_BBR2_TEST_SEC);
    CU_ASSERT(probe_rtt_at <= rise + 5 * XQC_BBR2_TEST_SEC + path_rtt);
    CU_ASSERT(followed_at > rise + 10 * XQC_BBR2_TEST_SEC);
    CU_ASSERT(followed_at <= rise + 10 * XQC_BBR2_TEST_SEC + path_rtt);
    bbr2_rtt_test_path_free(&p);
#endif
}
