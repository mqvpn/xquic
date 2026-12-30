/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 * @copyright Copyright (c) 2026, mp0rta
 */

#include <string.h>
#include "src/common/utils/vint/xqc_variable_len_int.h"
#include "src/common/xqc_time.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_datagram.h"
#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_frame.h"
#include "src/transport/xqc_frame_parser.h"
#include "src/transport/xqc_multipath.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_send_queue.h"
#include "src/transport/xqc_stream.h"
#include "src/transport/xqc_timer.h"

static const unsigned char *
xqc_conn_stream_frame_data(xqc_packet_out_t *po, xqc_po_stream_frame_t *f);
static void      xqc_conn_pmtud_dgram_lost(xqc_connection_t *conn,
                                           xqc_packet_out_t *po);
static xqc_int_t xqc_conn_pmtud_rest_packet(xqc_connection_t *conn,
                                            xqc_packet_out_t *po);
static void      xqc_conn_pmtud_drop_unsent(xqc_connection_t *conn);
static void      xqc_conn_pmtud_drop_inflight(xqc_connection_t *conn,
                                              xqc_path_ctx_t   *path);

/*
 * the data of stream frame @f in @po: skip the type, stream id, offset and
 * length fields
 */
static const unsigned char *
xqc_conn_stream_frame_data(xqc_packet_out_t *po, xqc_po_stream_frame_t *f)
{
    const unsigned char *p = po->po_buf + f->ps_type_offset;
    unsigned char        type = *p++;

    p += xqc_vint_len(*p >> 6);
    if (type & 0x04) {
        p += xqc_vint_len(*p >> 6);
    }
    if (type & 0x02) {
        p += xqc_vint_len(*p >> 6);
    }
    return p;
}

/*
 * Report the DATAGRAM in @po lost, once: its origin is marked done, so
 * none of its other copies reports it again, or later as acked.
 */
static void
xqc_conn_pmtud_dgram_lost(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    xqc_packet_out_t *origin = po->po_origin ? po->po_origin : po;

    xqc_datagram_notify_loss(conn, po);
    origin->po_acked = 1;
}

/*
 * The repairable frames of @po other than STREAM, in a packet of their own
 * that fits: a copy of @po with its STREAM frames, ACK and padding cut out.
 * It is not tied to @po as a copy, because @po is marked done once its
 * stream data is split, and a copy of a done packet is never sent.
 */
static xqc_int_t
xqc_conn_pmtud_rest_packet(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    xqc_send_queue_t      *sq = conn->conn_send_queue;
    xqc_packet_out_t      *rest = xqc_packet_out_get(sq);
    xqc_po_stream_frame_t *f;
    int                    n = 0;

    if (rest == NULL) {
        return -XQC_EMALLOC;
    }

    xqc_packet_out_copy(rest, po);
    rest->po_origin->po_origin_ref_cnt--;
    rest->po_origin = NULL;
    xqc_packet_out_remove_ack_frame(rest);
    if (rest->po_padding != NULL
        && rest->po_padding < rest->po_buf + rest->po_used_size)
    {
        rest->po_used_size = rest->po_padding - rest->po_buf;
    }
    rest->po_padding = NULL;

    /* last first, so the offsets of the earlier ones still hold */
    for (int i = XQC_MAX_STREAM_FRAME_IN_PO - 1; i >= 0; i--) {
        f = &rest->po_stream_frames[i];
        if (!f->ps_is_used || f->ps_is_reset) {
            continue;
        }
        size_t start = f->ps_type_offset;
        size_t end = (xqc_conn_stream_frame_data(rest, f) - rest->po_buf)
                     + f->ps_length;
        if (end > rest->po_used_size) {
            end = rest->po_used_size;
        }
        memmove(rest->po_buf + start, rest->po_buf + end,
                rest->po_used_size - end);
        rest->po_used_size -= end - start;
        for (int j = i + 1; j < XQC_MAX_STREAM_FRAME_IN_PO; j++) {
            if (rest->po_stream_frames[j].ps_is_used
                && rest->po_stream_frames[j].ps_type_offset > start)
            {
                rest->po_stream_frames[j].ps_type_offset -= end - start;
                rest->po_stream_frames[j].ps_length_offset -= end - start;
            }
        }
        f->ps_is_used = 0;
    }

    /* the RESET_STREAM entries stay, packed at the front */
    for (int i = 0; i < XQC_MAX_STREAM_FRAME_IN_PO; i++) {
        if (rest->po_stream_frames[i].ps_is_used) {
            rest->po_stream_frames[n++] = rest->po_stream_frames[i];
        }
    }
    for (int i = n; i < XQC_MAX_STREAM_FRAME_IN_PO; i++) {
        memset(&rest->po_stream_frames[i], 0, sizeof(xqc_po_stream_frame_t));
    }
    rest->po_frame_types &= ~(XQC_FRAME_BIT_STREAM | XQC_FRAME_BIT_PADDING);

    if (!XQC_NEED_REPAIR(rest->po_frame_types)) {
        /* xqc_packet_out_get did not count it, insert_free uncounts it */
        sq->sndq_packets_used++;
        xqc_send_queue_insert_free(rest, &sq->sndq_free_packets, sq);
        return XQC_OK;
    }

    xqc_send_queue_insert_lost(&rest->po_list, &sq->sndq_lost_packets);
    sq->sndq_packets_used++;
    xqc_log(conn->log, XQC_LOG_DEBUG,
            "|PMTUD|lost packet rest|pkt_num:%ui|size:%ud|frame:%s|",
            po->po_pkt.pkt_num, rest->po_used_size,
            xqc_frame_type_2_str(conn->engine, rest->po_frame_types));
    return XQC_OK;
}

/*
 * PMTUD shrank the packet size after @po was sent, so a copy of the lost
 * @po would not fit any more: write its stream data into new packets of
 * the current size instead, and its other repairable frames into one more
 * (xqc_conn_pmtud_rest_packet). Not for packets with a DATAGRAM, which is
 * not resent. The new packets take the stream refs before @po gives its
 * own back, and @po is marked acked so that none of its other copies
 * counts them again. XQC_OK if @po can be dropped.
 */
xqc_int_t
xqc_conn_pmtud_split_lost(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    xqc_packet_out_t    *origin = po->po_origin ? po->po_origin : po;
    xqc_frame_type_bit_t allowed = XQC_FRAME_BIT_STREAM | XQC_FRAME_BIT_ACK
                                   | XQC_FRAME_BIT_ACK_MP | XQC_FRAME_BIT_PING
                                   | XQC_FRAME_BIT_PADDING;

    /* built at a larger size (po_buf_size), and does not fit the current one */
    if (!conn->enable_pmtud || po->po_buf_size <= conn->pkt_out_size
        || po->po_used_size <= conn->pkt_out_size
        || po->po_pkt.pkt_type != XQC_PTYPE_SHORT_HEADER
        || (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM)
        || !XQC_NEED_REPAIR(po->po_frame_types))
    {
        return -XQC_EPARAM;
    }

    if (po->po_frame_types & ~allowed) {
        xqc_int_t ret = xqc_conn_pmtud_rest_packet(conn, po);
        if (ret != XQC_OK) {
            return ret;
        }
    }

    for (int i = 0; i < XQC_MAX_STREAM_FRAME_IN_PO; i++) {
        xqc_po_stream_frame_t *f = &po->po_stream_frames[i];
        const unsigned char   *data;
        uint64_t               offset;
        size_t                 left, written;

        if (!f->ps_is_used) {
            break;
        }
        /* a RESET_STREAM, carried by the rest packet */
        if (f->ps_is_reset) {
            continue;
        }
        if (xqc_find_stream_by_id(f->ps_stream_id, conn->streams_hash) == NULL)
        {
            continue; /* the stream is gone, its data with it */
        }

        data = xqc_conn_stream_frame_data(po, f);
        offset = f->ps_offset;
        left = f->ps_length;
        do {
            xqc_packet_out_t *npo
                = xqc_write_new_packet(conn, XQC_PTYPE_SHORT_HEADER);
            int n;

            if (npo == NULL) {
                return -XQC_EWRITE_PKT;
            }
            n = xqc_gen_stream_frame(npo, f->ps_stream_id, offset,
                                     f->ps_has_fin, data, left, &written);
            if (n < 0) {
                xqc_maybe_recycle_packet_out(npo, conn);
                return n;
            }
            npo->po_used_size += n;
            npo->po_stream_id = f->ps_stream_id;
            npo->po_stream_offset = offset + written;
            xqc_conn_increase_unacked_stream_ref(conn, npo);

            /* sent ahead of new data, as a retransmission */
            xqc_send_queue_remove_send(&npo->po_list);
            xqc_send_queue_insert_lost(
                &npo->po_list, &conn->conn_send_queue->sndq_lost_packets);

            data += written;
            offset += written;
            left -= written;
        } while (left > 0);
    }

    xqc_conn_decrease_unacked_stream_ref(conn, po);
    origin->po_acked = 1;
    xqc_log(conn->log, XQC_LOG_DEBUG,
            "|PMTUD|split lost packet|pkt_num:%ui|size:%uz|to:%uz|",
            po->po_pkt.pkt_num, po->po_buf_size, conn->pkt_out_size);
    return XQC_OK;
}

/*
 * @po is about to be sent, but was built before a PMTUD black hole brought
 * the packet size down: it would be lost, and a pacing congestion
 * controller can take seconds to drain such a backlog. A DATAGRAM packet
 * cannot be split, so drop it as the path would; write the data of a
 * STREAM packet into packets that fit. XQC_TRUE if @po is gone.
 */
xqc_bool_t
xqc_conn_pmtud_drop_oversize(xqc_connection_t *conn, xqc_packet_out_t *po)
{
    xqc_frame_type_bit_t dgram = XQC_PMTUD_DGRAM_ONLY;
    xqc_path_ctx_t      *path;

    if (!conn->enable_pmtud || po->po_buf_size <= conn->pkt_out_size
        || po->po_used_size <= conn->pkt_out_size
        || (po->po_flag & XQC_POF_PMTUD_PROBING)
        || po->po_pkt.pkt_type != XQC_PTYPE_SHORT_HEADER)
    {
        return XQC_FALSE;
    }

    if (po->po_acked || (po->po_origin && po->po_origin->po_acked)) {
        /* a copy of a packet already acked or reported lost: just drop it */

    } else if ((po->po_frame_types & XQC_FRAME_BIT_DATAGRAM)
               && !(po->po_frame_types & ~dgram))
    {
        xqc_conn_pmtud_dgram_lost(conn, po);

    } else if (xqc_conn_pmtud_split_lost(conn, po) != XQC_OK) {
        return XQC_FALSE;
    }

    xqc_log(conn->log, XQC_LOG_DEBUG,
            "|PMTUD|oversize packet not sent|pn:%ui|copy:%d|refs:%ud|"
            "flag:%ud|inbuf:%d|size:%uz|used:%ud|to:%uz|frame:%s|",
            po->po_pkt.pkt_num, po->po_origin != NULL, po->po_origin_ref_cnt,
            po->po_flag, !!(po->po_flag & XQC_POF_IN_PATH_BUF_LIST),
            po->po_buf_size, po->po_used_size, conn->pkt_out_size,
            xqc_frame_type_2_str(conn->engine, po->po_frame_types));
    path = xqc_conn_find_path_by_path_id(conn, po->po_path_id);
    xqc_send_queue_maybe_remove_unacked(po, conn->conn_send_queue, path);
    return XQC_TRUE;
}

/*
 * After a black hole, the packets queued but not sent yet that do not fit
 * the new size: drop or split them all now. Left to the send loop, they
 * would go one congestion window per tick, and with a pacing congestion
 * controller the backlog at the old size can be thousands of packets, in
 * front of everything new.
 */
static void
xqc_conn_pmtud_drop_unsent(xqc_connection_t *conn)
{
    xqc_send_queue_t *sq = conn->conn_send_queue;
    xqc_list_head_t  *lists[] = {
        &sq->sndq_send_packets,
        &sq->sndq_send_packets_high_pri,
        &sq->sndq_lost_packets,
    };
    xqc_list_head_t  *pos, *next, *ppos, *pnext;
    xqc_path_ctx_t   *path;
    xqc_packet_out_t *po;

    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        xqc_list_for_each_safe(pos, next, lists[i])
        {
            po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
            xqc_conn_pmtud_drop_oversize(conn, po);
        }
    }

    xqc_list_for_each_safe(ppos, pnext, &conn->conn_paths_list)
    {
        path = xqc_list_entry(ppos, xqc_path_ctx_t, path_list);
        for (int t = 0; t < XQC_SEND_TYPE_N; t++) {
            xqc_list_for_each_safe(pos, next, &path->path_schedule_buf[t])
            {
                po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
                xqc_conn_pmtud_drop_oversize(conn, po);
            }
        }
    }
}

/*
 * After a black hole on @path, the packets in flight there that do not fit
 * the new size will never arrive. Nothing marks them lost either: that
 * needs a later packet acked, and new packets wait behind them in the
 * congestion window, while the PTO resends them at the size that fails.
 * Take them out of flight now: report lost datagrams, and resend the data
 * of the others in packets that fit.
 */
static void
xqc_conn_pmtud_drop_inflight(xqc_connection_t *conn, xqc_path_ctx_t *path)
{
    xqc_send_queue_t *sq = conn->conn_send_queue;
    xqc_list_head_t  *pos, *next;
    xqc_packet_out_t *po;

    xqc_list_for_each_safe(pos, next,
                           &sq->sndq_unacked_packets[XQC_PNS_APP_DATA])
    {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);

        if (po->po_path_id != path->path_id
            || !(po->po_flag & XQC_POF_IN_FLIGHT)
            || po->po_used_size <= conn->pkt_out_size || po->po_acked
            || (po->po_origin && po->po_origin->po_acked))
        {
            continue;
        }

        xqc_send_ctl_decrease_inflight(conn, po);
        if (po->po_flag & XQC_POF_PMTUD_PROBING) {
            xqc_send_queue_remove_unacked(po, sq);
            xqc_send_queue_insert_free(po, &sq->sndq_free_packets, sq);

        } else if ((po->po_frame_types & XQC_FRAME_BIT_DATAGRAM)
                   && !(po->po_frame_types & ~XQC_PMTUD_DGRAM_ONLY))
        {
            /*
             * a packet with only a DATAGRAM (and ACK, PING, PADDING):
             * nothing in it is resent, report it lost
             */
            xqc_conn_pmtud_dgram_lost(conn, po);
            xqc_send_queue_maybe_remove_unacked(po, sq, NULL);

        } else if (xqc_conn_pmtud_split_lost(conn, po) == XQC_OK) {
            xqc_send_queue_maybe_remove_unacked(po, sq, NULL);

        } else if (XQC_NEED_REPAIR(po->po_frame_types)) {
            xqc_send_queue_copy_to_lost(po, sq, XQC_TRUE);
        }
    }
}

/*
 * @path is validated and starts at the base size: until a probe shows it
 * carries more, the connection sends at that size, and searches the whole
 * range again. Queued packets built at the old size are dropped or split
 * as after a black hole, since any of them could go to the new path.
 */
void
xqc_conn_pmtud_on_new_path(xqc_connection_t *conn, xqc_path_ctx_t *path)
{
    if (path->curr_pkt_out_size >= conn->pkt_out_size) {
        return;
    }

    xqc_log(conn->log, XQC_LOG_INFO,
            "|PMTUD|new path|path:%ui|size:%uz|was:%uz|", path->path_id,
            path->curr_pkt_out_size, conn->pkt_out_size);

    conn->pkt_out_size = path->curr_pkt_out_size;
    conn->max_pkt_out_size = conn->conn_settings.probing_pkt_out_size;
    conn->probing_pkt_out_size
        = (conn->pkt_out_size + conn->max_pkt_out_size) >> 1;
    conn->probing_cnt = 0;
    conn->conn_flag |= XQC_CONN_FLAG_PMTUD_PROBING;
    xqc_timer_unset(&conn->conn_timer_manager, XQC_TIMER_PMTUD_PROBING);
    xqc_datagram_record_mss(conn);
    xqc_conn_pmtud_drop_unsent(conn);
}

/*
 * Packets above the base size no longer get through @path: go back to the
 * base size on it, so the connection sends what every path carries, and
 * search again from there, below the size that failed.
 */
void
xqc_conn_pmtud_on_blackhole(xqc_connection_t *conn, xqc_path_ctx_t *path,
                            const char *reason)
{
    xqc_path_ctx_t  *p;
    xqc_list_head_t *pos, *next;
    size_t           failed = path->curr_pkt_out_size;
    size_t           back_to = xqc_pmtud_big_size(conn, failed);
    size_t           min_pkt_out_size = 0;

    if (failed <= back_to) {
        /* already at the floor: nothing lower to go to */
        xqc_send_ctl_pmtud_bh_reset(path->path_send_ctl);
        return;
    }

    xqc_log(conn->log, XQC_LOG_WARN,
            "|PMTUD black hole|path:%ui|size:%uz|back to:%uz|"
            "reason:%s|big_lost:%ud|probes:%ud/%ud|pto:%ud|srtt:%ui|",
            path->path_id, failed, back_to, reason,
            path->path_send_ctl->ctl_big_lost_cnt,
            path->path_send_ctl->ctl_bh_probes_lost,
            path->path_send_ctl->ctl_bh_probes_sent,
            path->path_send_ctl->ctl_pto_count, path->path_send_ctl->ctl_srtt);

    path->curr_pkt_out_size = back_to;
    xqc_send_ctl_pmtud_bh_reset(path->path_send_ctl);
    conn->pmtud_blackhole_time = xqc_monotonic_timestamp();

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list)
    {
        p = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        if (p->path_state >= XQC_PATH_STATE_CLOSING) {
            continue;
        }
        if (min_pkt_out_size == 0 || p->curr_pkt_out_size < min_pkt_out_size) {
            min_pkt_out_size = p->curr_pkt_out_size;
        }
    }
    if (min_pkt_out_size == 0 || min_pkt_out_size >= conn->pkt_out_size) {
        /*
         * another path is smaller still: the connection already sends at
         * that size, keep the search below what failed here
         */
        if (failed - 1 < conn->max_pkt_out_size) {
            conn->max_pkt_out_size = xqc_max(failed - 1, conn->pkt_out_size);
        }
        /* and no probe above the new upper bound */
        if (conn->probing_pkt_out_size > conn->max_pkt_out_size) {
            conn->probing_pkt_out_size
                = (conn->pkt_out_size + conn->max_pkt_out_size) >> 1;
            conn->probing_cnt = 0;
        }
        return;
    }

    conn->pkt_out_size = min_pkt_out_size;
    conn->max_pkt_out_size = failed - 1;
    conn->probing_pkt_out_size
        = (conn->pkt_out_size + conn->max_pkt_out_size) >> 1;
    conn->probing_cnt = 0;
    conn->conn_flag |= XQC_CONN_FLAG_PMTUD_PROBING;
    xqc_timer_unset(&conn->conn_timer_manager, XQC_TIMER_PMTUD_PROBING);
    xqc_datagram_record_mss(conn);

    xqc_conn_pmtud_drop_inflight(conn, path);
    xqc_conn_pmtud_drop_unsent(conn);

    /* a small ack-eliciting packet, so ACKs flow again on this path */
    if (xqc_path_send_ping_to_probe(path, XQC_PNS_APP_DATA,
                                    XQC_PATH_SPECIFIED_BY_PTMUD)
        != XQC_OK)
    {
        xqc_log(conn->log, XQC_LOG_ERROR, "|PMTUD black hole|ping failed|");
    }
}
