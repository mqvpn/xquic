/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 * @copyright Copyright (c) 2026, mp0rta
 *
 * BBR initial cwnd and cwnd compensation for RTT variation.
 */

#include <CUnit/CUnit.h>
#include <string.h>

#include "xquic/xquic.h"
#include "src/congestion_control/xqc_bbr.h"
#include "src/congestion_control/xqc_sample.h"
#include "src/congestion_control/xqc_window_filter.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_packet.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_send_ctl.h"
#include "xqc_common_test.h"
#include "xqc_bbr_test.h"

#define XQC_BBR_TEST_MIN_INIT_WIN_PKTS 4
#define XQC_BBR_TEST_MAX_INIT_WIN_PKTS 100

static uint32_t
xqc_test_bbr_expected_iw(uint32_t mss)
{
    uint32_t ten_mss = 10 * mss;
    uint32_t two_mss = 2 * mss;
    uint32_t limit = two_mss > 14720 ? two_mss : 14720;

    return ten_mss < limit ? ten_mss : limit;
}

static void
xqc_test_bbr_init(xqc_bbr_t *bbr, xqc_cc_params_t params)
{
    xqc_sample_t sampler;

    memset(&sampler, 0, sizeof(sampler));
    xqc_bbr_cb.xqc_cong_ctl_init_bbr(bbr, &sampler, params);
}

/*
 * RFC 9002 Section 7.2 RECOMMENDS an initial congestion window of
 * min(10 * max_datagram_size, max(2 * max_datagram_size, 14720)).
 */
void
xqc_test_bbr_init_cwnd()
{
    xqc_bbr_t       bbr;
    xqc_cc_params_t params;
    uint32_t        expected_iw = xqc_test_bbr_expected_iw(XQC_MSS);

    memset(&params, 0, sizeof(params));
    xqc_test_bbr_init(&bbr, params);

    CU_ASSERT_EQUAL(bbr.initial_congestion_window, expected_iw);
    CU_ASSERT_EQUAL(bbr.congestion_window, expected_iw);
    CU_ASSERT_EQUAL(xqc_bbr_cb.xqc_cong_ctl_get_cwnd(&bbr), expected_iw);

    CU_ASSERT_EQUAL(xqc_test_bbr_expected_iw(1200), 12000);
    CU_ASSERT_EQUAL(xqc_test_bbr_expected_iw(1436), 14360);
    CU_ASSERT_EQUAL(xqc_test_bbr_expected_iw(1500), 14720);
    CU_ASSERT_EQUAL(xqc_test_bbr_expected_iw(9000), 18000);
}

/*
 * The explicit override remains valid within [4, 100] packets. Invalid
 * boundary values fall back to the RFC 9002 default.
 */
void
xqc_test_bbr_init_cwnd_override()
{
    xqc_bbr_t       bbr;
    xqc_cc_params_t params;
    uint32_t        expected_iw = xqc_test_bbr_expected_iw(XQC_MSS);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = 20;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window, 20 * XQC_MSS);
    CU_ASSERT_EQUAL(bbr.congestion_window, 20 * XQC_MSS);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = XQC_BBR_TEST_MIN_INIT_WIN_PKTS;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window,
                    XQC_BBR_TEST_MIN_INIT_WIN_PKTS * XQC_MSS);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = XQC_BBR_TEST_MAX_INIT_WIN_PKTS;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window,
                    XQC_BBR_TEST_MAX_INIT_WIN_PKTS * XQC_MSS);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = XQC_BBR_TEST_MIN_INIT_WIN_PKTS - 1;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window, expected_iw);
    CU_ASSERT_EQUAL(bbr.congestion_window, expected_iw);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = XQC_BBR_TEST_MAX_INIT_WIN_PKTS + 1;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window, expected_iw);
    CU_ASSERT_EQUAL(bbr.congestion_window, expected_iw);

    memset(&params, 0, sizeof(params));
    params.customize_on = 1;
    params.init_cwnd = 0;
    xqc_test_bbr_init(&bbr, params);
    CU_ASSERT_EQUAL(bbr.initial_congestion_window, expected_iw);
    CU_ASSERT_EQUAL(bbr.congestion_window, expected_iw);
}

/*
 * Sparse traffic on a 10 ms path: one packet at a time, every 50 ms, which
 * the peer acknowledges when its ACK timer fires, max_ack_delay (25 ms)
 * after the packet came.
 */
#define BBR_SPARSE_PATH_RTT_US      10000
#define BBR_SPARSE_ACK_DELAY_US     25000
#define BBR_SPARSE_GAP_US           50000
#define BBR_SPARSE_SEC_US           1000000
#define BBR_SPARSE_BW               1250000 /* bytes per second */

typedef struct {
    xqc_engine_t      *engine;
    xqc_send_ctl_t    *ctl;
    xqc_bbr_t         *bbr;
    xqc_timestamp_pt   saved_clock;
    uint64_t           delivered;
} bbr_sparse_path_t;

static xqc_usec_t bbr_sparse_clock;

static xqc_usec_t
bbr_sparse_now(void)
{
    return bbr_sparse_clock;
}

/*
 * A client connection whose BBR, on a fake clock that stays installed until
 * bbr_sparse_path_free(), has the path's RTT as its min_rtt and leaves
 * DRAIN for PROBE_BW, as after a transfer.
 */
static void
bbr_sparse_path_init(bbr_sparse_path_t *p)
{
    xqc_conn_settings_t    settings;
    xqc_conn_ssl_config_t  ssl_config;
    xqc_connection_t      *conn;
    xqc_sample_t           sampler;
    const xqc_cid_t       *cid;

    memset(p, 0, sizeof(*p));
    p->saved_clock = xqc_monotonic_timestamp;
    bbr_sparse_clock = BBR_SPARSE_SEC_US;
    xqc_monotonic_timestamp = bbr_sparse_now;

    p->engine = test_create_engine();
    CU_ASSERT_PTR_NOT_NULL_FATAL(p->engine);

    memset(&settings, 0, sizeof(settings));
    settings.proto_version = XQC_VERSION_V1;
    settings.cong_ctrl_callback = xqc_bbr_cb;

    memset(&ssl_config, 0, sizeof(ssl_config));
    cid = xqc_connect(p->engine, &settings, NULL, 0, "", 0, &ssl_config,
                      NULL, 0, "transport", NULL);
    CU_ASSERT_PTR_NOT_NULL_FATAL(cid);
    conn = xqc_engine_conns_hash_find(p->engine, cid, 's');
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);

    p->ctl = conn->conn_initial_path->path_send_ctl;
    p->bbr = (xqc_bbr_t *)p->ctl->ctl_cong;

    p->bbr->mode = BBR_DRAIN;
    p->bbr->full_bandwidth_reached = TRUE;
    xqc_win_filter_reset(&p->bbr->bandwidth, p->bbr->round_cnt, BBR_SPARSE_BW);
    p->bbr->min_rtt = BBR_SPARSE_PATH_RTT_US;
    p->bbr->min_rtt_stamp = bbr_sparse_clock;
    p->bbr->probe_rtt_min_us = BBR_SPARSE_PATH_RTT_US;
    p->bbr->probe_rtt_min_us_stamp = bbr_sparse_clock;

    memset(&sampler, 0, sizeof(sampler));
    sampler.send_ctl = p->ctl;
    sampler.now = bbr_sparse_clock;
    sampler.po_sent_time = bbr_sparse_clock - BBR_SPARSE_PATH_RTT_US;
    sampler.rtt = BBR_SPARSE_PATH_RTT_US;
    sampler.srtt = BBR_SPARSE_PATH_RTT_US;
    xqc_bbr_cb.xqc_cong_ctl_on_ack_multiple_pkts(p->bbr, &sampler);
    CU_ASSERT_EQUAL(p->bbr->mode, BBR_PROBE_BW);
}

static void
bbr_sparse_path_free(bbr_sparse_path_t *p)
{
    xqc_engine_destroy(p->engine);
    xqc_monotonic_timestamp = p->saved_clock;
}

/*
 * One packet that an application-limited sender sends alone, with nothing
 * in flight, acknowledged rtt later by an ACK that the peer delayed or
 * not; the next packet goes BBR_SPARSE_GAP_US after this one.
 */
static void
bbr_sparse_send(bbr_sparse_path_t *p, xqc_usec_t rtt, uint32_t ack_delayed)
{
    xqc_sample_t  sampler;

    xqc_bbr_cb.xqc_cong_ctl_restart_from_idle(p->bbr, p->delivered);

    memset(&sampler, 0, sizeof(sampler));
    sampler.send_ctl = p->ctl;
    sampler.now = bbr_sparse_clock + rtt;
    sampler.po_sent_time = bbr_sparse_clock;
    sampler.prior_delivered = p->delivered;
    p->delivered += XQC_MSS;
    sampler.total_acked = p->delivered;
    sampler.acked = XQC_MSS;
    sampler.delivered = XQC_MSS;
    sampler.interval = rtt;
    sampler.rtt = rtt;
    sampler.is_ack_delayed = ack_delayed;
    sampler.srtt = BBR_SPARSE_PATH_RTT_US;
    sampler.prior_inflight = XQC_MSS;
    sampler.tx_in_flight = XQC_MSS;
    sampler.is_app_limited = 1;

    bbr_sparse_clock += rtt;
    xqc_bbr_cb.xqc_cong_ctl_on_ack_multiple_pkts(p->bbr, &sampler);
    bbr_sparse_clock += BBR_SPARSE_GAP_US - rtt;
}

/*
 * Sparse traffic after a transfer: the peer acknowledges each packet when
 * its ACK timer fires, so every RTT sample also holds its max_ack_delay.
 * When the 10 s window of probe_rtt_min_us ends, min_rtt must keep the
 * path's RTT rather than take such a sample, as Google's BBR skips the
 * samples of delayed ACKs there (is_ack_delayed); the first sample from an
 * ACK sent at once replaces it, here after the path's RTT rose to 40 ms.
 */
void
xqc_test_bbr_min_rtt_delayed_ack(void)
{
    bbr_sparse_path_t  p;
    xqc_usec_t         end;
    uint64_t           max_min_rtt = 0;

    bbr_sparse_path_init(&p);
    end = bbr_sparse_clock + 11 * BBR_SPARSE_SEC_US;
    while (bbr_sparse_clock < end) {
        bbr_sparse_send(&p, BBR_SPARSE_PATH_RTT_US + BBR_SPARSE_ACK_DELAY_US,
                        1);
        max_min_rtt = xqc_max(max_min_rtt, p.bbr->min_rtt);
    }
    CU_ASSERT_EQUAL(max_min_rtt, BBR_SPARSE_PATH_RTT_US);

    bbr_sparse_send(&p, 4 * BBR_SPARSE_PATH_RTT_US, 0);
    CU_ASSERT_EQUAL(p.bbr->min_rtt, 4 * BBR_SPARSE_PATH_RTT_US);
    bbr_sparse_path_free(&p);
}

#define BBR_TEST_BW         1250000 /* bytes per second */
#define BBR_TEST_MIN_RTT_US 20000
#define BBR_TEST_SRTT_US    80000

/*
 * Leave DRAIN on one ACK, nothing in flight, of a path whose RTT has swung
 * to 4x its min_rtt; return the cwnd. The cwnd starts far above the target,
 * so the ACK sets it to the target.
 */
static uint64_t
bbr_test_cwnd(uint32_t cc_flags)
{
    xqc_conn_settings_t    settings;
    xqc_conn_ssl_config_t  ssl_config;
    xqc_engine_t          *engine;
    xqc_connection_t      *conn;
    xqc_send_ctl_t        *ctl;
    xqc_bbr_t             *bbr;
    xqc_sample_t           sampler;
    const xqc_cid_t       *cid;
    xqc_usec_t             now;
    uint64_t               cwnd;

    engine = test_create_engine();
    CU_ASSERT_PTR_NOT_NULL_FATAL(engine);

    memset(&settings, 0, sizeof(settings));
    settings.proto_version = XQC_VERSION_V1;
    settings.cong_ctrl_callback = xqc_bbr_cb;
    settings.cc_params.cc_optimization_flags = cc_flags;

    memset(&ssl_config, 0, sizeof(ssl_config));
    cid = xqc_connect(engine, &settings, NULL, 0, "", 0, &ssl_config,
                      NULL, 0, "transport", NULL);
    CU_ASSERT_PTR_NOT_NULL_FATAL(cid);
    conn = xqc_engine_conns_hash_find(engine, cid, 's');
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);

    ctl = conn->conn_initial_path->path_send_ctl;
    bbr = (xqc_bbr_t *)ctl->ctl_cong;
    now = xqc_monotonic_timestamp();

    bbr->mode = BBR_DRAIN;
    bbr->full_bandwidth_reached = TRUE;
    xqc_win_filter_reset(&bbr->bandwidth, bbr->round_cnt, BBR_TEST_BW);
    bbr->min_rtt = BBR_TEST_MIN_RTT_US;
    bbr->min_rtt_stamp = now;
    bbr->probe_rtt_min_us = BBR_TEST_MIN_RTT_US;
    bbr->probe_rtt_min_us_stamp = now;
    bbr->congestion_window = 64 * 1024 * 1024;

    memset(&sampler, 0, sizeof(sampler));
    sampler.send_ctl = ctl;
    sampler.now = now;
    sampler.po_sent_time = now - BBR_TEST_SRTT_US; /* after recovery_start_time: not a recovery ACK */
    sampler.acked = 1200;
    sampler.rtt = BBR_TEST_SRTT_US;
    sampler.srtt = BBR_TEST_SRTT_US;
    xqc_bbr_cb.xqc_cong_ctl_on_ack_multiple_pkts(bbr, &sampler);

    CU_ASSERT_EQUAL(bbr->mode, BBR_PROBE_BW);
    cwnd = xqc_bbr_cb.xqc_cong_ctl_get_cwnd(bbr);
    xqc_engine_destroy(engine);
    return cwnd;
}

/*
 * With the flag, a path whose RTT swings past twice its min_rtt gets
 * bw x (srtt - min_rtt) on top of its target cwnd. Without it the cwnd is
 * sized for the luckiest RTT sample, which holds a jittery link below its
 * rate.
 */
void
xqc_test_bbr_rttvar_compensation(void)
{
    uint64_t base = bbr_test_cwnd(XQC_BBR_FLAG_NONE);
    uint64_t comp = bbr_test_cwnd(XQC_BBR_FLAG_RTTVAR_COMPENSATION);

    CU_ASSERT_EQUAL(comp - base, (uint64_t)BBR_TEST_BW
                    * (BBR_TEST_SRTT_US - BBR_TEST_MIN_RTT_US) / 1000000);
}
