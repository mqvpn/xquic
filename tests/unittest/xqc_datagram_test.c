/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 */

#include "xqc_datagram_test.h"
#include "src/transport/xqc_datagram.h"
#include <CUnit/CUnit.h>
#include <string.h>
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_datagram.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_frame.h"
#include "src/transport/xqc_frame_parser.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_packet_in.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_pacing.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_path_health.h"
#include "src/transport/xqc_send_queue.h"
#include "src/congestion_control/xqc_cubic.h"
#include "xqc_common_test.h"

static void xqc_test_init_dgram_packet(xqc_packet_in_t *packet_in,
    xqc_packet_out_t *packet_out, xqc_pkt_type_t pkt_type);

static void
xqc_test_init_dgram_packet(xqc_packet_in_t *packet_in,
    xqc_packet_out_t *packet_out, xqc_pkt_type_t pkt_type)
{
    memset(packet_in, 0, sizeof(*packet_in));
    packet_in->pos = packet_out->po_payload;
    packet_in->last = packet_out->po_buf + packet_out->po_used_size;
    packet_in->pi_pkt.pkt_type = pkt_type;
}

void
xqc_test_receive_invalid_dgram()
{
    xqc_int_t ret;

    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT(conn != NULL);

    const unsigned char payload[100] = {0};

    xqc_packet_out_t *packet_out;
    packet_out = xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
    CU_ASSERT(packet_out != NULL);

    ret = xqc_gen_datagram_frame(packet_out, payload, (size_t)100);
    CU_ASSERT(ret == XQC_OK);

    xqc_packet_in_t pkt_in;
    xqc_test_init_dgram_packet(&pkt_in, packet_out,
                               XQC_PTYPE_SHORT_HEADER);
    conn->local_settings.max_datagram_frame_size = 0;

    ret = xqc_process_datagram_frame(conn, &pkt_in);
    CU_ASSERT(ret == -XQC_EPROTO);

    conn->local_settings.max_datagram_frame_size = 50;
    ret = xqc_process_datagram_frame(conn, &pkt_in);
    CU_ASSERT(ret == -XQC_EPROTO);

    conn->local_settings.max_datagram_frame_size = 120;
    ret = xqc_process_datagram_frame(conn, &pkt_in);
    CU_ASSERT(ret == XQC_OK);

    xqc_engine_destroy(conn->engine);
}

void
xqc_test_datagram_send_on_path()
{
    xqc_int_t ret;
    uint64_t dgram_id = 0;

    /* 1. NULL connection */
    ret = xqc_datagram_send_on_path(NULL, "test", 4, &dgram_id,
                                     XQC_DATA_QOS_HIGH, 0);
    CU_ASSERT_EQUAL(ret, -XQC_EPARAM);

    /* 2. NULL data with non-zero length */
    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT(conn != NULL);
    ret = xqc_datagram_send_on_path(conn, NULL, 100, &dgram_id,
                                     XQC_DATA_QOS_HIGH, 0);
    CU_ASSERT_EQUAL(ret, -XQC_EPARAM);

    /* 3. Invalid path_id (path not found) —
     *    test_engine_connect creates a conn but no extra paths,
     *    so path_id=999 should not exist. */
    conn->conn_flag |= XQC_CONN_FLAG_CAN_SEND_1RTT;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;
    ret = xqc_datagram_send_on_path(conn, "test", 4, &dgram_id,
                                     XQC_DATA_QOS_HIGH, 999);
    CU_ASSERT_EQUAL(ret, -XQC_EMP_PATH_NOT_FOUND);

    /* 4. 1RTT not established — should return EAGAIN */
    conn->conn_flag &= ~XQC_CONN_FLAG_CAN_SEND_1RTT;
    ret = xqc_datagram_send_on_path(conn, "test", 4, &dgram_id,
                                     XQC_DATA_QOS_HIGH, 0);
    /* path 0 exists (initial path) but 1RTT not ready */
    CU_ASSERT(ret == -XQC_EMP_PATH_NOT_FOUND || ret == -XQC_EAGAIN);

    xqc_engine_destroy(conn->engine);
}

void
xqc_test_datagram_frame_path_pinning()
{
    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT(conn != NULL);

    conn->conn_flag |= XQC_CONN_FLAG_CAN_SEND_1RTT;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;

    const unsigned char data[] = "path-pin-test";
    uint64_t dgram_id = 0;
    int ret;

    /* Test 1: pin_to_path=FALSE — no path flag should be set */
    ret = xqc_write_datagram_frame_to_packet(
        conn, XQC_PTYPE_SHORT_HEADER,
        data, sizeof(data), &dgram_id, XQC_FALSE,
        XQC_DATA_QOS_HIGH, 0, XQC_FALSE);
    CU_ASSERT_EQUAL(ret, XQC_OK);

    /* Find the packet that was just created (last in send queue) */
    xqc_packet_out_t *po;
    xqc_list_head_t *pos;
    xqc_packet_out_t *last_po = NULL;
    xqc_list_for_each(pos, &conn->conn_send_queue->sndq_send_packets) {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        last_po = po;
    }
    CU_ASSERT(last_po != NULL);
    if (last_po) {
        CU_ASSERT((last_po->po_path_flag & XQC_PATH_SPECIFIED_BY_DATAGRAM) == 0);
    }

    /* Test 2: pin_to_path=TRUE — flag and path_id should be set */
    uint64_t target_path_id = 42;
    ret = xqc_write_datagram_frame_to_packet(
        conn, XQC_PTYPE_SHORT_HEADER,
        data, sizeof(data), &dgram_id, XQC_FALSE,
        XQC_DATA_QOS_HIGH, target_path_id, XQC_TRUE);
    CU_ASSERT_EQUAL(ret, XQC_OK);

    /* Find the newest packet */
    last_po = NULL;
    xqc_list_for_each(pos, &conn->conn_send_queue->sndq_send_packets) {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        last_po = po;
    }
    CU_ASSERT(last_po != NULL);
    if (last_po) {
        CU_ASSERT(last_po->po_path_flag & XQC_PATH_SPECIFIED_BY_DATAGRAM);
        CU_ASSERT_EQUAL(last_po->po_path_id, target_path_id);
    }

    xqc_engine_destroy(conn->engine);
}

void
xqc_test_receive_dgram_at_valid_encryption_level()
{
    const xqc_pkt_type_t pkt_types[] = {
        XQC_PTYPE_0RTT, XQC_PTYPE_SHORT_HEADER
    };
    const unsigned char payload[1] = {0};
    xqc_connection_t   *conn;
    xqc_packet_out_t   *packet_out;
    xqc_packet_in_t     packet_in;
    xqc_int_t           ret;

    conn = test_engine_connect();
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);
    conn->local_settings.max_datagram_frame_size = 64;

    packet_out = xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
    CU_ASSERT_PTR_NOT_NULL_FATAL(packet_out);
    ret = xqc_gen_datagram_frame(packet_out, payload, sizeof(payload));
    CU_ASSERT_EQUAL_FATAL(ret, XQC_OK);

    for (size_t i = 0; i < sizeof(pkt_types) / sizeof(pkt_types[0]); i++) {
        xqc_test_init_dgram_packet(&packet_in, packet_out, pkt_types[i]);

        ret = xqc_process_datagram_frame(conn, &packet_in);

        CU_ASSERT_EQUAL(ret, XQC_OK);
        CU_ASSERT(packet_in.pi_frame_types & XQC_FRAME_BIT_DATAGRAM);
        CU_ASSERT(packet_in.pos == packet_in.last);
    }

    xqc_engine_destroy(conn->engine);
}

void
xqc_test_reject_dgram_at_invalid_encryption_level()
{
    const xqc_pkt_type_t pkt_types[] = {
        XQC_PTYPE_INIT, XQC_PTYPE_HSK
    };
    const unsigned char payload[1] = {0};

    for (size_t i = 0; i < sizeof(pkt_types) / sizeof(pkt_types[0]); i++) {
        xqc_connection_t *conn = test_engine_connect();
        CU_ASSERT_PTR_NOT_NULL_FATAL(conn);
        conn->local_settings.max_datagram_frame_size = 64;

        xqc_packet_out_t *packet_out =
            xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
        CU_ASSERT_PTR_NOT_NULL_FATAL(packet_out);
        xqc_int_t ret = xqc_gen_datagram_frame(packet_out, payload,
                                               sizeof(payload));
        CU_ASSERT_EQUAL_FATAL(ret, XQC_OK);

        xqc_packet_in_t packet_in;
        xqc_test_init_dgram_packet(&packet_in, packet_out, pkt_types[i]);
        unsigned char *frame_start = packet_in.pos;

        ret = xqc_process_datagram_frame(conn, &packet_in);

        CU_ASSERT_EQUAL(ret, -XQC_EPROTO);
        CU_ASSERT_EQUAL(conn->conn_err, TRA_PROTOCOL_VIOLATION);
        CU_ASSERT(packet_in.pos == frame_start);
        CU_ASSERT_FALSE(packet_in.pi_frame_types & XQC_FRAME_BIT_DATAGRAM);

        xqc_engine_destroy(conn->engine);
    }
}
static int g_dgram_write_notified;

static void
xqc_test_dgram_write_notify_cb(xqc_connection_t *conn, void *user_data)
{
    (void)conn;
    (void)user_data;
    g_dgram_write_notified++;
}

/* the oldest unsent DATAGRAM packet in the send queue */
static xqc_packet_out_t *
xqc_test_first_unsent_dgram(xqc_connection_t *conn)
{
    xqc_list_head_t *pos;
    xqc_list_for_each(pos, &conn->conn_send_queue->sndq_send_packets) {
        xqc_packet_out_t *po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        if (po->po_flag & XQC_POF_DGRAM_UNSENT) {
            return po;
        }
    }
    return NULL;
}

/* write one DATAGRAM packet without flushing (the test conn has no peer,
 * so a flush would close it) */
static void
xqc_test_write_dgram(xqc_connection_t *conn)
{
    unsigned char data[100] = {0};
    uint64_t id;
    CU_ASSERT_EQUAL(xqc_write_datagram_frame_to_packet(conn, XQC_PTYPE_SHORT_HEADER,
                        data, sizeof(data), &id, XQC_FALSE, XQC_DATA_QOS_HIGH, 0, XQC_FALSE),
                    XQC_OK);
}

/* max_dgram_unsent_packets: at the cap a DATAGRAM write gets -XQC_EAGAIN;
 * only unsent DATAGRAM packets count, a sent or freed one stops counting,
 * a copy is not counted again, and dgram_write_notify comes once half of
 * them have gone out */
void
xqc_test_datagram_backlog_cap()
{
    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT_FATAL(conn != NULL);
    xqc_send_queue_t *sq = conn->conn_send_queue;

    conn->conn_flag |= XQC_CONN_FLAG_CAN_SEND_1RTT | XQC_CONN_FLAG_UPPER_CONN_EXIST;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;
    conn->conn_settings.max_dgram_unsent_packets = 4;
    conn->app_proto_cbs.dgram_cbs.datagram_write_notify = xqc_test_dgram_write_notify_cb;
    g_dgram_write_notified = 0;

    unsigned char data[100] = {0};
    uint64_t id;
    for (int i = 0; i < 4; i++) {
        xqc_test_write_dgram(conn);
    }
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);
    CU_ASSERT_EQUAL(xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH),
                    -XQC_EAGAIN);
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    /* other unsent packets do not count against the cap */
    xqc_packet_out_t *other = xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
    CU_ASSERT_FATAL(other != NULL);
    other->po_frame_types = XQC_FRAME_BIT_STREAM;
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);
    CU_ASSERT(xqc_send_queue_get_unsent_packets_num(sq) >= 5);

    /* a copy (retransmission, reinjection) is not counted */
    xqc_packet_out_t *po = xqc_test_first_unsent_dgram(conn);
    CU_ASSERT_FATAL(po != NULL);
    xqc_packet_out_t *copy = xqc_packet_out_get(sq);
    CU_ASSERT_FATAL(copy != NULL);
    xqc_packet_out_copy(copy, po);
    xqc_send_queue_insert_lost(&copy->po_list, &sq->sndq_lost_packets);
    sq->sndq_packets_used++;
    CU_ASSERT((copy->po_flag & XQC_POF_DGRAM_UNSENT) == 0);
    xqc_send_queue_dgram_unsent_done(sq, copy);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);

    /* sent (xqc_send_ctl_on_packet_sent): stops counting, and only once */
    xqc_path_ctx_t *path = conn->conn_initial_path;
    po->po_path_id = path->path_id;
    po->po_pkt.pkt_pns = XQC_PNS_APP_DATA;
    xqc_send_ctl_on_packet_sent(path->path_send_ctl, xqc_get_pn_ctl(conn, path), po,
                                xqc_monotonic_timestamp());
    CU_ASSERT((po->po_flag & XQC_POF_DGRAM_UNSENT) == 0);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 3);
    xqc_send_queue_dgram_unsent_done(sq, po);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 3);

    /* 3 left is above half the cap: no notify yet */
    CU_ASSERT(!xqc_datagram_notify_backlog_drained(conn));
    CU_ASSERT_EQUAL(g_dgram_write_notified, 0);
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    /* freed without being sent: stops counting too */
    po = xqc_test_first_unsent_dgram(conn);
    CU_ASSERT_FATAL(po != NULL);
    xqc_list_del_init(&po->po_list);
    xqc_send_queue_insert_free(po, &sq->sndq_free_packets, sq);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 2);

    /* half the cap: notified once */
    CU_ASSERT(xqc_datagram_notify_backlog_drained(conn));
    CU_ASSERT_EQUAL(g_dgram_write_notified, 1);
    CU_ASSERT(!sq->sndq_dgram_backlog_full);
    CU_ASSERT(!xqc_datagram_notify_backlog_drained(conn));
    CU_ASSERT_EQUAL(g_dgram_write_notified, 1);

    /* cap 0 is no cap, whatever is unsent */
    for (int i = 0; i < 8; i++) {
        xqc_test_write_dgram(conn);
    }
    conn->conn_settings.max_dgram_unsent_packets = 0;
    CU_ASSERT_EQUAL(xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH),
                    XQC_OK);
    CU_ASSERT(!sq->sndq_dgram_backlog_full);

    xqc_engine_destroy(conn->engine);
}

/*
 * A test connection for max_dgram_unsent_time_us: DATAGRAMs allowed, its one
 * path active with an srtt of 10 ms and a cwnd of cwnd_pkts packets, so a
 * bandwidth estimate (cwnd / srtt, Cubic's) of cwnd_pkts packets per 10 ms.
 */
static xqc_connection_t *
xqc_test_dgram_time_cap_conn(uint64_t cwnd_pkts, uint32_t cap_pkts,
                             uint32_t cap_us)
{
    xqc_connection_t *conn = test_engine_connect();
    xqc_send_ctl_t   *ctl;

    CU_ASSERT_FATAL(conn != NULL);
    conn->conn_flag
        |= XQC_CONN_FLAG_CAN_SEND_1RTT | XQC_CONN_FLAG_UPPER_CONN_EXIST;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;
    conn->conn_settings.max_dgram_unsent_packets = cap_pkts;
    conn->conn_settings.max_dgram_unsent_time_us = cap_us;
    conn->app_proto_cbs.dgram_cbs.datagram_write_notify
        = xqc_test_dgram_write_notify_cb;
    g_dgram_write_notified = 0;

    conn->conn_initial_path->path_state = XQC_PATH_STATE_ACTIVE;
    ctl = conn->conn_initial_path->path_send_ctl;
    CU_ASSERT_FATAL(ctl->ctl_cong_callback == &xqc_cubic_cb);
    ((xqc_cubic_t *)ctl->ctl_cong)->cwnd = cwnd_pkts * xqc_conn_get_mss(conn);
    ctl->ctl_srtt = 10000;
    return conn;
}

/*
 * The number of DATAGRAM writes taken before one gets -XQC_EAGAIN, written
 * as from inside the engine, so nothing is sent (the test conn has no peer).
 */
static uint64_t
xqc_test_dgram_writes_until_full(xqc_connection_t *conn, uint64_t max)
{
    unsigned char data[100] = {0};
    uint64_t      id, n;

    conn->engine->eng_flag |= XQC_ENG_FLAG_RUNNING;
    for (n = 0; n < max; n++) {
        if (xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH)
            != XQC_OK)
        {
            break;
        }
    }
    conn->engine->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    return n;
}

/*
 * max_dgram_unsent_time_us caps the backlog at what the paths send in that
 * time: a path that sends 100 packets per 10 ms (cwnd / srtt) takes 100
 * DATAGRAMs at a cap of 10 ms, 50 at 5 ms, below a packet cap of 256, and
 * dgram_write_notify comes once half of that cap has gone out.
 */
void
xqc_test_datagram_backlog_time_cap(void)
{
    xqc_connection_t *conn = xqc_test_dgram_time_cap_conn(100, 256, 10000);
    xqc_send_queue_t *sq = conn->conn_send_queue;
    xqc_packet_out_t *po;

    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 100);
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    /* 51 left is above half the cap: no notify; 50 is half: notified */
    while (xqc_send_queue_get_dgram_unsent_num(sq) > 51) {
        po = xqc_test_first_unsent_dgram(conn);
        CU_ASSERT_FATAL(po != NULL);
        xqc_list_del_init(&po->po_list);
        xqc_send_queue_insert_free(po, &sq->sndq_free_packets, sq);
    }
    CU_ASSERT(!xqc_datagram_notify_backlog_drained(conn));
    CU_ASSERT_EQUAL(g_dgram_write_notified, 0);
    po = xqc_test_first_unsent_dgram(conn);
    CU_ASSERT_FATAL(po != NULL);
    xqc_list_del_init(&po->po_list);
    xqc_send_queue_insert_free(po, &sq->sndq_free_packets, sq);
    CU_ASSERT(xqc_datagram_notify_backlog_drained(conn));
    CU_ASSERT_EQUAL(g_dgram_write_notified, 1);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 256, 5000);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 50);
    xqc_engine_destroy(conn->engine);
}

/*
 * The bounds of the time cap: the packet cap still holds below it, the time
 * cap holds alone without a packet cap, it never goes below 16 packets (a
 * path too slow, or none active, to estimate more), and 0 leaves the packet
 * cap alone.
 */
void
xqc_test_datagram_backlog_time_cap_bounds(void)
{
    xqc_connection_t *conn;

    conn = xqc_test_dgram_time_cap_conn(100, 8, 10000);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 8);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 0, 10000);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(1, 256, 10000);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 16);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 256, 10000);
    conn->conn_initial_path->path_state = XQC_PATH_STATE_CLOSED;
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 16);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 256, 0);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 256);
    xqc_engine_destroy(conn->engine);
}

/* xqc_path_create has no public prototype, see xqc_test_path_hard_cap.c */
extern xqc_path_ctx_t *xqc_path_create(xqc_connection_t *conn, xqc_cid_t *scid,
                                       xqc_cid_t *dcid, uint64_t path_id);

/*
 * A second ACTIVE path on a connection of xqc_test_dgram_time_cap_conn(),
 * with the same bandwidth estimate as the first: an srtt of 10 ms and a
 * cwnd of cwnd_pkts packets.
 */
static xqc_path_ctx_t *
xqc_test_dgram_time_cap_add_path(xqc_connection_t *conn, uint64_t cwnd_pkts)
{
    xqc_path_ctx_t *path;
    xqc_send_ctl_t *ctl;
    xqc_cid_t       cid;

    conn->enable_multipath = 1;
    conn->local_max_path_id = 1;
    CU_ASSERT_FATAL(xqc_generate_cid(conn->engine, NULL, &cid, 0) == XQC_OK);
    cid.path_id = 1;
    CU_ASSERT_FATAL(xqc_cid_set_add_path(&conn->scid_set, 1) == XQC_OK);
    CU_ASSERT_FATAL(
        xqc_cid_set_insert_cid(&conn->scid_set, &cid, XQC_CID_UNUSED, 2, 1)
        == XQC_OK);
    CU_ASSERT_FATAL(xqc_cid_set_add_path(&conn->dcid_set, 1) == XQC_OK);
    CU_ASSERT_FATAL(
        xqc_cid_set_insert_cid(&conn->dcid_set, &cid, XQC_CID_UNUSED, 2, 1)
        == XQC_OK);

    path = xqc_path_create(conn, NULL, NULL, 1);
    CU_ASSERT_PTR_NOT_NULL_FATAL(path);
    xqc_set_path_state(path, XQC_PATH_STATE_ACTIVE);
    ctl = path->path_send_ctl;
    CU_ASSERT_FATAL(ctl->ctl_cong_callback == &xqc_cubic_cb);
    ((xqc_cubic_t *)ctl->ctl_cong)->cwnd = cwnd_pkts * xqc_conn_get_mss(conn);
    ctl->ctl_srtt = 10000;
    return path;
}

/*
 * The time cap counts the paths that work: two paths of 100 packets per
 * 10 ms take 200 DATAGRAMs at a cap of 10 ms. A frozen path, one with a
 * socket error, and one whose PTO fired XQC_PATH_SILENT_PTO_COUNT times in
 * a row carry no new data, and their estimates date from before they
 * stopped: with one of them, the other path alone takes 100.
 */
void
xqc_test_datagram_backlog_time_cap_working_paths(void)
{
    xqc_connection_t *conn;
    xqc_path_ctx_t   *path;

    conn = xqc_test_dgram_time_cap_conn(100, 0, 10000);
    xqc_test_dgram_time_cap_add_path(conn, 100);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 200);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 0, 10000);
    path = xqc_test_dgram_time_cap_add_path(conn, 100);
    path->app_path_status = XQC_APP_PATH_STATUS_FROZEN;
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 0, 10000);
    path = xqc_test_dgram_time_cap_add_path(conn, 100);
    path->path_flag |= XQC_PATH_FLAG_SOCKET_ERROR;
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    xqc_engine_destroy(conn->engine);

    conn = xqc_test_dgram_time_cap_conn(100, 0, 10000);
    path = xqc_test_dgram_time_cap_add_path(conn, 100);
    path->path_send_ctl->ctl_pto_count = XQC_PATH_SILENT_PTO_COUNT;
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    xqc_engine_destroy(conn->engine);
}

/* the DATAGRAM packets in a path's send buffer */
static int
xqc_test_dgram_scheduled_on(xqc_path_ctx_t *path)
{
    xqc_list_head_t  *pos;
    xqc_packet_out_t *po;
    int               n = 0;

    xqc_list_for_each(pos, &path->path_schedule_buf[XQC_SEND_TYPE_NORMAL])
    {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        n += (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM) ? 1 : 0;
    }
    return n;
}

/*
 * Two paths of 100 packets per 10 ms (cwnd / srtt) and a backlog of 100
 * DATAGRAMs of nearly a full packet each, under a time cap of time_us or,
 * with 0, a packet cap of 100; one pass of the scheduler, nothing sent. The
 * datagrams each path then holds, those left in the connection queue, the
 * size of each packet and the MSS the estimates are counted in.
 */
static void
xqc_test_dgram_share(uint32_t time_us, int *s0, int *s1, int *queued,
                     uint64_t *size, uint64_t *mss)
{
    xqc_connection_t *conn;
    xqc_path_ctx_t   *p1;
    xqc_packet_out_t *po;
    unsigned char     data[1200] = {0};
    uint64_t          id;
    size_t            len;
    int               n;

    conn = xqc_test_dgram_time_cap_conn(100, time_us ? 0 : 100, time_us);
    p1 = xqc_test_dgram_time_cap_add_path(conn, 100);
    *mss = xqc_conn_get_mss(conn);
    len = xqc_min(sizeof(data), *mss - 64);
    conn->engine->eng_flag |= XQC_ENG_FLAG_RUNNING;
    for (n = 0; n < 300; n++) {
        if (xqc_datagram_send(conn, data, len, &id, XQC_DATA_QOS_HIGH)
            != XQC_OK)
        {
            break;
        }
    }
    conn->engine->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    CU_ASSERT_EQUAL(n, 100);
    po = xqc_test_first_unsent_dgram(conn);
    CU_ASSERT_FATAL(po != NULL);
    *size = po->po_used_size;

    xqc_conn_schedule_packets_to_paths(conn);
    *s0 = xqc_test_dgram_scheduled_on(conn->conn_initial_path);
    *s1 = xqc_test_dgram_scheduled_on(p1);
    *queued = (int)xqc_send_queue_get_dgram_unsent_num(conn->conn_send_queue)
              - *s0 - *s1;
    xqc_engine_destroy(conn->engine);
}

/*
 * Under the time cap a path takes from the connection queue the datagrams
 * it sends in that time at its estimate: at a cap of 5 ms the first of two
 * equal paths stops at 5 ms of its 100 packets per 10 ms, in bytes, and the
 * second takes the rest, where the first alone would take nearly all of the
 * 100, its window having room for them. Without the time cap, only the
 * window limits a path.
 */
void
xqc_test_datagram_backlog_time_cap_path_share(void)
{
    int      s0, s1, queued;
    uint64_t size, mss;

    xqc_test_dgram_share(5000, &s0, &s1, &queued, &size, &mss);
    CU_ASSERT_EQUAL(s0, (50 * mss + size - 1) / size);
    CU_ASSERT_EQUAL(s1, 100 - s0);
    CU_ASSERT_EQUAL(queued, 0);

    xqc_test_dgram_share(0, &s0, &s1, &queued, &size, &mss);
    CU_ASSERT_EQUAL(s0 + s1, 100);
    CU_ASSERT(s0 > 50);
    CU_ASSERT_EQUAL(queued, 0);
}

/*
 * Fills the backlog of conn with DATAGRAMs of nearly a full packet each,
 * as from inside the engine, runs one pass of the scheduler, nothing sent,
 * and counts the datagrams the initial path and p1 (if any) then hold and
 * those left in the connection queue.
 */
static void
xqc_test_dgram_fill_and_schedule(xqc_connection_t *conn, xqc_path_ctx_t *p1,
                                 int *written, int *s0, int *s1, int *queued)
{
    unsigned char data[1200] = {0};
    uint64_t      id;
    size_t        len = xqc_min(sizeof(data), xqc_conn_get_mss(conn) - 64);
    int           n;

    conn->engine->eng_flag |= XQC_ENG_FLAG_RUNNING;
    for (n = 0; n < 300; n++) {
        if (xqc_datagram_send(conn, data, len, &id, XQC_DATA_QOS_HIGH)
            != XQC_OK)
        {
            break;
        }
    }
    conn->engine->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    *written = n;
    xqc_conn_schedule_packets_to_paths(conn);
    *s0 = xqc_test_dgram_scheduled_on(conn->conn_initial_path);
    *s1 = p1 ? xqc_test_dgram_scheduled_on(p1) : 0;
    *queued = (int)xqc_send_queue_get_dgram_unsent_num(conn->conn_send_queue)
              - *s0 - *s1;
}

/*
 * A path that no other path can relieve takes the whole backlog under the
 * time cap. A path of 100 packets per 200 ms under a cap of 5 ms: the cap
 * is its floor of 16 packets, its share 2.5 packets' worth; alone, it
 * takes all 16 datagrams, and so it does beside a STANDBY path of the same
 * estimate. Beside a second path that is not STANDBY, it stops at its
 * share, and the rest waits for the paths.
 */
void
xqc_test_datagram_backlog_time_cap_lone_path(void)
{
    xqc_connection_t *conn;
    xqc_path_ctx_t   *p1;
    int               written, s0, s1, queued, v;

    conn = xqc_test_dgram_time_cap_conn(100, 0, 5000);
    conn->conn_initial_path->path_send_ctl->ctl_srtt = 200000;
    xqc_test_dgram_fill_and_schedule(conn, NULL, &written, &s0, &s1, &queued);
    CU_ASSERT_EQUAL(written, 16);
    CU_ASSERT_EQUAL(s0, 16);
    CU_ASSERT_EQUAL(queued, 0);
    xqc_engine_destroy(conn->engine);

    for (v = 0; v < 2; v++) {
        conn = xqc_test_dgram_time_cap_conn(100, 0, 5000);
        conn->conn_initial_path->path_send_ctl->ctl_srtt = 200000;
        p1 = xqc_test_dgram_time_cap_add_path(conn, 100);
        p1->path_send_ctl->ctl_srtt = 200000;
        if (v == 0) {
            p1->app_path_status = XQC_APP_PATH_STATUS_STANDBY;
        }
        xqc_test_dgram_fill_and_schedule(conn, p1, &written, &s0, &s1, &queued);
        CU_ASSERT_EQUAL(written, 16);
        if (v == 0) {
            CU_ASSERT_EQUAL(s0, 16);
            CU_ASSERT_EQUAL(queued, 0);
        } else {
            CU_ASSERT(s0 < 16);
            CU_ASSERT(queued > 0);
        }
        xqc_engine_destroy(conn->engine);
    }
}

/* unsent stream packets do not hold DATAGRAM writes back: 3 of each, a cap
 * of 4, and the write goes through */
void
xqc_test_datagram_backlog_cap_ignores_stream()
{
    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT_FATAL(conn != NULL);

    conn->conn_flag |= XQC_CONN_FLAG_CAN_SEND_1RTT | XQC_CONN_FLAG_UPPER_CONN_EXIST;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;
    conn->conn_settings.max_dgram_unsent_packets = 4;

    for (int i = 0; i < 3; i++) {
        xqc_packet_out_t *po = xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
        CU_ASSERT_FATAL(po != NULL);
        po->po_frame_types = XQC_FRAME_BIT_STREAM;
        xqc_test_write_dgram(conn);
    }
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(conn->conn_send_queue), 3);

    unsigned char data[100] = {0};
    uint64_t id;
    CU_ASSERT_EQUAL(xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH),
                    XQC_OK);

    xqc_engine_destroy(conn->engine);
}

/* the internal 0-RTT resend (use_supplied_dgram_id) is not held back by the
 * cap: those datagrams were already accepted, and the resend treats
 * -XQC_EAGAIN as an internal error */
void
xqc_test_datagram_backlog_cap_skips_0rtt_resend()
{
    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT_FATAL(conn != NULL);
    xqc_send_queue_t *sq = conn->conn_send_queue;

    conn->conn_flag |= XQC_CONN_FLAG_CAN_SEND_1RTT | XQC_CONN_FLAG_UPPER_CONN_EXIST;
    conn->remote_settings.max_datagram_frame_size = 1200;
    conn->dgram_mss = 1200;
    conn->conn_settings.max_dgram_unsent_packets = 4;
    for (int i = 0; i < 4; i++) {
        xqc_test_write_dgram(conn);
    }
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);

    unsigned char data[100] = {0};
    struct iovec iov = {.iov_base = data, .iov_len = sizeof(data)};
    uint64_t ids[1] = {100};
    size_t sent = 0, sent_bytes = 0;

    /* an application write is refused at the cap */
    CU_ASSERT_EQUAL(xqc_datagram_send_multiple_internal(conn, &iov, NULL, 1, &sent,
                        &sent_bytes, XQC_DATA_QOS_HIGH, XQC_FALSE),
                    -XQC_EAGAIN);
    CU_ASSERT_EQUAL(sent, 0);

    /* the 0-RTT resend goes through */
    CU_ASSERT_EQUAL(xqc_datagram_send_multiple_internal(conn, &iov, ids, 1, &sent,
                        &sent_bytes, XQC_DATA_QOS_HIGH, XQC_TRUE),
                    XQC_OK);
    CU_ASSERT_EQUAL(sent, 1);

    xqc_engine_destroy(conn->engine);
}

/*
 * A client and a server engine in this process, packets carried between
 * them by hand, for the DATAGRAM cap tests that need real sends.
 */
#define XQC_TEST_DP_MAX_PKTS 256

typedef struct {
    unsigned char   buf[XQC_TEST_DP_MAX_PKTS][XQC_PACKET_OUT_BUF_CAP];
    size_t          len[XQC_TEST_DP_MAX_PKTS];
    int             n;
} xqc_test_dp_queue_t;

static xqc_test_dp_queue_t  g_dp_to_server, g_dp_to_client;
static xqc_connection_t    *g_dp_client_conn;
static int                  g_dp_notified, g_dp_rounds;
/* the client sends through write_mmsg when set; counts of each write */
static int                  g_dp_mmsg, g_dp_write_calls, g_dp_mmsg_calls;

static ssize_t
xqc_test_dp_write(xqc_test_dp_queue_t *q, const unsigned char *buf, size_t size)
{
    if (q->n < XQC_TEST_DP_MAX_PKTS && size <= XQC_PACKET_OUT_BUF_CAP) {
        memcpy(q->buf[q->n], buf, size);
        q->len[q->n++] = size;
    }
    return size;
}

static ssize_t
xqc_test_dp_client_write(const unsigned char *buf, size_t size,
    const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user_data)
{
    g_dp_write_calls++;
    return xqc_test_dp_write(&g_dp_to_server, buf, size);
}

static ssize_t
xqc_test_dp_client_write_mmsg(const struct iovec *msg_iov, unsigned int vlen,
    const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user_data)
{
    g_dp_mmsg_calls++;
    for (unsigned int i = 0; i < vlen; i++) {
        xqc_test_dp_write(&g_dp_to_server, msg_iov[i].iov_base, msg_iov[i].iov_len);
    }
    return vlen;
}

static ssize_t
xqc_test_dp_server_write(const unsigned char *buf, size_t size,
    const struct sockaddr *peer_addr, socklen_t peer_addrlen, void *user_data)
{
    return xqc_test_dp_write(&g_dp_to_client, buf, size);
}

static void
xqc_test_dp_set_timer(xqc_msec_t wake_after, void *user_data)
{
}

static void
xqc_test_dp_save_token(const unsigned char *token, uint32_t token_len, void *user_data)
{
}

static void
xqc_test_dp_save_string(const char *data, size_t data_len, void *user_data)
{
}

static int
xqc_test_dp_conn_create(xqc_connection_t *conn, const xqc_cid_t *cid,
    void *conn_user_data, void *conn_proto_data)
{
    return 0;
}

static int
xqc_test_dp_accept(xqc_engine_t *engine, xqc_connection_t *conn,
    const xqc_cid_t *cid, void *user_data)
{
    return 0;
}

/* the application's refill: write until the cap refuses, for
 * g_dp_rounds notifies, then stop writing */
static void
xqc_test_dp_write_notify(xqc_connection_t *conn, void *user_data)
{
    unsigned char data[100] = {0};
    uint64_t id;

    if (conn != g_dp_client_conn) {
        return;
    }
    if (++g_dp_notified > g_dp_rounds) {
        return;
    }
    while (xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH) == XQC_OK) {
    }
}

static xqc_engine_t *
xqc_test_dp_engine(xqc_engine_type_t type)
{
    xqc_engine_ssl_config_t     ssl;
    xqc_engine_callback_t       cb = {
        .log_callbacks = xqc_null_log_cb,
        .set_event_timer = xqc_test_dp_set_timer,
    };
    xqc_transport_callbacks_t   tcbs = {
        .write_socket = type == XQC_ENGINE_CLIENT
                        ? xqc_test_dp_client_write : xqc_test_dp_server_write,
        .server_accept = xqc_test_dp_accept,
        .save_token = xqc_test_dp_save_token,
        .save_session_cb = xqc_test_dp_save_string,
        .save_tp_cb = xqc_test_dp_save_string,
    };
    xqc_app_proto_callbacks_t   ap;
    xqc_config_t                config;

    xqc_engine_get_default_config(&config, type);
    if (type == XQC_ENGINE_CLIENT && g_dp_mmsg) {
        config.sendmmsg_on = 1;
        tcbs.write_mmsg = xqc_test_dp_client_write_mmsg;
    }

    memset(&ssl, 0, sizeof(ssl));
    ssl.private_key_file = "./server.key";
    ssl.cert_file = "./server.crt";
    ssl.ciphers = XQC_TLS_CIPHERS;
    ssl.groups = XQC_TLS_GROUPS;

    xqc_engine_t *engine = xqc_engine_create(type, &config, &ssl, &cb, &tcbs, NULL);
    CU_ASSERT_FATAL(engine != NULL);

    memset(&ap, 0, sizeof(ap));
    ap.conn_cbs.conn_create_notify = xqc_test_dp_conn_create;
    ap.dgram_cbs.datagram_write_notify = xqc_test_dp_write_notify;
    CU_ASSERT_FATAL(xqc_engine_register_alpn(engine, "transport", 9, &ap, NULL) == XQC_OK);
    return engine;
}

/* hand every queued packet to the other engine, both ways, then run both */
static void
xqc_test_dp_exchange(xqc_engine_t *client, xqc_engine_t *server)
{
    struct sockaddr_in  srv, cli;

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(4433);
    srv.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    cli = srv;
    cli.sin_port = htons(5555);

    for (int i = 0; i < g_dp_to_server.n; i++) {
        xqc_engine_packet_process(server, g_dp_to_server.buf[i], g_dp_to_server.len[i],
                                  (struct sockaddr *)&srv, sizeof(srv),
                                  (struct sockaddr *)&cli, sizeof(cli),
                                  xqc_monotonic_timestamp(), NULL);
    }
    g_dp_to_server.n = 0;
    xqc_engine_main_logic(server);

    for (int i = 0; i < g_dp_to_client.n; i++) {
        xqc_engine_packet_process(client, g_dp_to_client.buf[i], g_dp_to_client.len[i],
                                  (struct sockaddr *)&cli, sizeof(cli),
                                  (struct sockaddr *)&srv, sizeof(srv),
                                  xqc_monotonic_timestamp(), NULL);
    }
    g_dp_to_client.n = 0;
    xqc_engine_main_logic(client);
}

/* an established client connection with DATAGRAM support on both sides */
static xqc_connection_t *
xqc_test_dp_connect(xqc_engine_t **client, xqc_engine_t **server, uint32_t cap)
{
    xqc_conn_settings_t     settings;
    xqc_conn_ssl_config_t   conn_ssl;
    struct sockaddr_in      srv;
    const xqc_cid_t        *cid;
    xqc_connection_t       *conn;

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(4433);
    srv.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    g_dp_to_server.n = 0;
    g_dp_to_client.n = 0;
    g_dp_client_conn = NULL;
    *client = xqc_test_dp_engine(XQC_ENGINE_CLIENT);
    *server = xqc_test_dp_engine(XQC_ENGINE_SERVER);

    memset(&settings, 0, sizeof(settings));
    settings.proto_version = XQC_VERSION_V1;
    settings.max_datagram_frame_size = 1200;
    xqc_server_set_conn_settings(*server, &settings);
    settings.max_dgram_unsent_packets = cap;

    memset(&conn_ssl, 0, sizeof(conn_ssl));
    cid = xqc_connect(*client, &settings, NULL, 0, "", 0, &conn_ssl,
                      (struct sockaddr *)&srv, sizeof(srv), "transport", NULL);
    CU_ASSERT_FATAL(cid != NULL);
    conn = xqc_engine_conns_hash_find(*client, cid, 's');
    CU_ASSERT_FATAL(conn != NULL);

    for (int i = 0; i < 10 && !(conn->conn_flag & XQC_CONN_FLAG_HANDSHAKE_CONFIRMED); i++) {
        xqc_test_dp_exchange(*client, *server);
    }
    CU_ASSERT_FATAL(conn->conn_flag & XQC_CONN_FLAG_HANDSHAKE_CONFIRMED);
    CU_ASSERT_FATAL(conn->remote_settings.max_datagram_frame_size > 0);
    g_dp_client_conn = conn;
    return conn;
}

/*
 * DATAGRAM packets the client sent and are not acknowledged yet, and how
 * many of them were flagged application-limited, which their ACKs hand to
 * the congestion controller as is_app_limited samples
 */
static void
xqc_test_dp_dgram_sent(xqc_connection_t *conn, int *sent, int *flagged)
{
    xqc_list_head_t  *pos;
    xqc_packet_out_t *po;

    *sent = *flagged = 0;
    xqc_list_for_each(
        pos, &conn->conn_send_queue->sndq_unacked_packets[XQC_PNS_APP_DATA])
    {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        if (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM) {
            (*sent)++;
            *flagged += po->po_is_app_limited ? 1 : 0;
        }
    }
}

/*
 * fill the backlog from inside the engine, so that nothing is sent yet, and
 * clear the marker that the first write set on the idle path, as an ACK
 * clears it
 */
static void
xqc_test_dp_fill_backlog(xqc_engine_t *client, xqc_connection_t *conn)
{
    unsigned char data[100] = {0};
    uint64_t      id;

    client->eng_flag |= XQC_ENG_FLAG_RUNNING;
    while (xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH)
           == XQC_OK)
    {
    }
    client->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    CU_ASSERT(conn->conn_send_queue->sndq_dgram_backlog_full);
    conn->conn_initial_path->path_send_ctl->ctl_app_limited = 0;
}

/*
 * A pass sends the 4 datagrams of a backlog capped at 4, and the application
 * writes what the cap held back from the dgram_write_notify that follows,
 * twice, until the cap refuses it again: the cap, not the application,
 * limited what the path was given, so the pass leaves the path unmarked and
 * flags none of its 12 datagrams application-limited (draft-ietf-ccwg-bbr-06
 * Section 4.1.2.4: the application still had data to send). Once the
 * application has written all it had (its third notify finds nothing to
 * write), the next pass marks the idle path.
 */
void
xqc_test_datagram_backlog_cap_refill_not_app_limited(void)
{
    xqc_engine_t     *client, *server;
    xqc_connection_t *conn = xqc_test_dp_connect(&client, &server, 4);
    xqc_send_ctl_t   *ctl = conn->conn_initial_path->path_send_ctl;
    xqc_send_queue_t *sq = conn->conn_send_queue;
    int               sent, flagged;

    g_dp_notified = 0;
    g_dp_rounds = 2;
    xqc_test_dp_fill_backlog(client, conn);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);

    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    xqc_test_dp_dgram_sent(conn, &sent, &flagged);
    CU_ASSERT_EQUAL(g_dp_notified, 3);
    CU_ASSERT_EQUAL(sent, 12);
    CU_ASSERT_EQUAL(flagged, 0);
    CU_ASSERT_EQUAL(ctl->ctl_app_limited, 0);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 0);
    CU_ASSERT(!sq->sndq_dgram_backlog_full);

    xqc_engine_conn_logic(client, conn);
    CU_ASSERT(ctl->ctl_app_limited > 0);

    g_dp_client_conn = NULL;
    xqc_engine_destroy(client);
    xqc_engine_destroy(server);
}

/* a clock the test sets, from the time it is installed on */
static xqc_usec_t g_dp_pacer_now;

static xqc_usec_t
xqc_test_dp_pacer_clock(void)
{
    return g_dp_pacer_now;
}

/*
 * The writes the application makes from dgram_write_notify after a pass sent
 * the whole backlog find the path idle, but they bring what the cap held
 * back: they do not mark the path, and do not restart its pacer with a new
 * burst. With pacing on and room in the pacer for the 4 datagrams of the
 * backlog and 1 more, the pass sends 5 and leaves 3 of the refill to the
 * pacer, and the backlog stays full.
 */
void
xqc_test_datagram_backlog_cap_refill_paced(void)
{
    xqc_engine_t     *client, *server;
    xqc_connection_t *conn = xqc_test_dp_connect(&client, &server, 4);
    xqc_send_ctl_t   *ctl = conn->conn_initial_path->path_send_ctl;
    xqc_send_queue_t *sq = conn->conn_send_queue;
    xqc_timestamp_pt  saved = xqc_monotonic_timestamp;
    xqc_packet_out_t *po;
    int               sent, flagged;

    g_dp_pacer_now = saved();
    xqc_monotonic_timestamp = xqc_test_dp_pacer_clock;
    g_dp_notified = 0;
    g_dp_rounds = 1;
    xqc_test_dp_fill_backlog(client, conn);
    po = xqc_list_entry(sq->sndq_send_packets.next, xqc_packet_out_t, po_list);
    xqc_pacing_init(&ctl->ctl_pacing, 1, ctl);
    ctl->ctl_pacing.bytes_budget = 5 * po->po_used_size;
    ctl->ctl_pacing.last_sent_time = g_dp_pacer_now;

    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    xqc_test_dp_dgram_sent(conn, &sent, &flagged);
    CU_ASSERT_EQUAL(g_dp_notified, 1);
    CU_ASSERT_EQUAL(sent, 5);
    CU_ASSERT_EQUAL(flagged, 0);
    CU_ASSERT_EQUAL(ctl->ctl_app_limited, 0);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 3);
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    xqc_monotonic_timestamp = saved;
    g_dp_client_conn = NULL;
    xqc_engine_destroy(client);
    xqc_engine_destroy(server);
}

/*
 * The application refills the backlog from dgram_write_notify, and the send
 * after the notify drains it again: the next notify comes in the same engine
 * pass, not on the next ACK or timer. Three refills of a cap of 4 fit the
 * initial window.
 */
void
xqc_test_datagram_backlog_cap_renotify_after_send()
{
    xqc_engine_t *client, *server;
    xqc_connection_t *conn = xqc_test_dp_connect(&client, &server, 4);
    xqc_send_queue_t *sq = conn->conn_send_queue;
    unsigned char data[100] = {0};
    uint64_t id;

    /* fill the backlog from inside the engine, so nothing is sent yet */
    g_dp_notified = 0;
    g_dp_rounds = 3;
    client->eng_flag |= XQC_ENG_FLAG_RUNNING;
    while (xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH) == XQC_OK) {
    }
    client->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 4);
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    /* one pass: sends the 4, then 3 refills of 4, then a notify that
     * writes nothing */
    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    CU_ASSERT_EQUAL(g_dp_notified, g_dp_rounds + 1);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 0);
    CU_ASSERT(!sq->sndq_dgram_backlog_full);
    CU_ASSERT(g_dp_to_server.n >= 4 * (g_dp_rounds + 1));

    g_dp_client_conn = NULL;
    xqc_engine_destroy(client);
    xqc_engine_destroy(server);
}

/* the clock of xqc_test_datagram_backlog_time_cap_age */
static xqc_usec_t g_dp_clock_now;

static xqc_usec_t
xqc_test_dp_clock(void)
{
    return g_dp_clock_now;
}

/*
 * The time cap follows the paths' estimates, computed at most once a
 * millisecond: the writes and the engine passes of the millisecond after a
 * computation are measured against it. A path that sends 100 packets per
 * 10 ms (cwnd / srtt) takes 100 DATAGRAMs at a cap of 10 ms. Its window
 * doubled, a pass half a millisecond later sends them and the backlog takes
 * 100 again; after a pass a millisecond later, 200.
 */
void
xqc_test_datagram_backlog_time_cap_age(void)
{
    xqc_engine_t     *client, *server;
    xqc_connection_t *conn = xqc_test_dp_connect(&client, &server, 0);
    xqc_send_queue_t *sq = conn->conn_send_queue;
    xqc_send_ctl_t   *ctl = conn->conn_initial_path->path_send_ctl;
    xqc_cubic_t      *cubic = (xqc_cubic_t *)ctl->ctl_cong;
    xqc_timestamp_pt  saved = xqc_monotonic_timestamp;
    uint64_t          mss = xqc_conn_get_mss(conn);

    CU_ASSERT_FATAL(ctl->ctl_cong_callback == &xqc_cubic_cb);
    /*
     * 2 ms after the handshake's last pass, so the next pass starts a
     * millisecond of its own
     */
    g_dp_clock_now = saved() + 2000;
    xqc_monotonic_timestamp = xqc_test_dp_clock;
    conn->conn_settings.max_dgram_unsent_time_us = 10000;
    cubic->cwnd = 100 * mss;
    ctl->ctl_srtt = 10000;
    g_dp_notified = 0;
    g_dp_rounds = 0;

    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);
    cubic->cwnd = 200 * mss;

    /*
     * each pass sends the backlog and notifies; the application writes
     * nothing
     */
    g_dp_clock_now += 500;
    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 0);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 100);

    g_dp_clock_now += 500;
    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 0);
    CU_ASSERT_EQUAL(xqc_test_dgram_writes_until_full(conn, 300), 200);
    CU_ASSERT_EQUAL(g_dp_notified, 2);

    xqc_monotonic_timestamp = saved;
    g_dp_client_conn = NULL;
    xqc_engine_destroy(client);
    xqc_engine_destroy(server);
}

/*
 * With sendmmsg on, the sends after each refill go through write_mmsg like
 * the engine's own send, not one write_socket call per packet; with
 * disable_send_mmsg set on the connection, all of them use write_socket.
 */
static void
xqc_test_dp_renotify_writes(int disable_send_mmsg)
{
    xqc_engine_t *client, *server;
    xqc_connection_t *conn;
    xqc_send_queue_t *sq;
    unsigned char data[100] = {0};
    uint64_t id;

    g_dp_mmsg = 1;
    conn = xqc_test_dp_connect(&client, &server, 4);
    sq = conn->conn_send_queue;
    conn->conn_settings.disable_send_mmsg = disable_send_mmsg;

    g_dp_notified = 0;
    g_dp_rounds = 3;
    client->eng_flag |= XQC_ENG_FLAG_RUNNING;
    while (xqc_datagram_send(conn, data, sizeof(data), &id, XQC_DATA_QOS_HIGH) == XQC_OK) {
    }
    client->eng_flag &= ~XQC_ENG_FLAG_RUNNING;
    CU_ASSERT(sq->sndq_dgram_backlog_full);

    g_dp_to_server.n = 0;
    g_dp_write_calls = 0;
    g_dp_mmsg_calls = 0;
    xqc_engine_conn_logic(client, conn);
    CU_ASSERT_FATAL(conn->conn_state != XQC_CONN_STATE_CLOSED);
    CU_ASSERT_EQUAL(g_dp_notified, g_dp_rounds + 1);
    CU_ASSERT_EQUAL(xqc_send_queue_get_dgram_unsent_num(sq), 0);
    CU_ASSERT(g_dp_to_server.n >= 4 * (g_dp_rounds + 1));
    if (disable_send_mmsg) {
        CU_ASSERT_EQUAL(g_dp_mmsg_calls, 0);
        CU_ASSERT_EQUAL(g_dp_write_calls, g_dp_to_server.n);

    } else {
        CU_ASSERT_EQUAL(g_dp_write_calls, 0);
        CU_ASSERT(g_dp_mmsg_calls >= g_dp_rounds + 1);
    }

    g_dp_mmsg = 0;
    g_dp_client_conn = NULL;
    xqc_engine_destroy(client);
    xqc_engine_destroy(server);
}

void
xqc_test_datagram_backlog_cap_renotify_batched()
{
    xqc_test_dp_renotify_writes(0);
}

void
xqc_test_datagram_backlog_cap_renotify_mmsg_disabled()
{
    xqc_test_dp_renotify_writes(1);
}

static int      xqc_test_mss_notify_cnt;
static size_t   xqc_test_mss_notified;

static void
xqc_test_dgram_mss_updated(xqc_connection_t *conn, size_t mss,
    void *user_data)
{
    xqc_test_mss_notify_cnt++;
    xqc_test_mss_notified = mss;
}

static void
xqc_test_record_mss_times(xqc_connection_t *conn, int times)
{
    for (int i = 0; i < times; i++) {
        xqc_datagram_record_mss(conn);
    }
}

/*
 * When the peer advertises a max_datagram_frame_size of zero, repeated
 * MSS calculations notify the application only once. If the MSS becomes
 * positive and later returns to zero, the application is notified again.
 */
void
xqc_test_dgram_mss_zero_notified_once()
{
    int dgram_data = 0;

    xqc_connection_t *conn = test_engine_connect();
    CU_ASSERT_PTR_NOT_NULL_FATAL(conn);

    conn->app_proto_cbs.dgram_cbs.datagram_mss_updated_notify =
        xqc_test_dgram_mss_updated;
    conn->dgram_data = &dgram_data;
    conn->conn_flag |= XQC_CONN_FLAG_UPPER_CONN_EXIST
                       | XQC_CONN_FLAG_CAN_SEND_1RTT;
    conn->remote_settings.max_udp_payload_size = XQC_CONN_MAX_UDP_PAYLOAD_SIZE;
    xqc_test_mss_notify_cnt = 0;
    xqc_test_mss_notified = 0;

    /* the peer takes no DATAGRAM frames */
    conn->remote_settings.max_datagram_frame_size = 0;
    xqc_test_record_mss_times(conn, 3);
    CU_ASSERT_EQUAL(xqc_test_mss_notify_cnt, 1);
    CU_ASSERT_EQUAL(xqc_test_mss_notified, 0);
    CU_ASSERT_EQUAL(xqc_datagram_get_mss(conn), 0);

    /* an MSS above zero is reported */
    conn->remote_settings.max_datagram_frame_size = 1000;
    xqc_test_record_mss_times(conn, 3);
    CU_ASSERT_EQUAL(xqc_test_mss_notify_cnt, 2);
    CU_ASSERT(xqc_test_mss_notified > 0);
    CU_ASSERT_EQUAL(xqc_test_mss_notified, xqc_datagram_get_mss(conn));

    /* and a later MSS of zero once more */
    conn->remote_settings.max_datagram_frame_size = 0;
    xqc_test_record_mss_times(conn, 3);
    CU_ASSERT_EQUAL(xqc_test_mss_notify_cnt, 3);
    CU_ASSERT_EQUAL(xqc_test_mss_notified, 0);

    xqc_engine_destroy(conn->engine);
}
