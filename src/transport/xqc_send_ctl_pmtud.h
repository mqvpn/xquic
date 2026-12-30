/**
 * @copyright Copyright (c) 2022, Alibaba Group Holding Limited
 * @copyright Copyright (c) 2026, mp0rta
 */

#ifndef XQC_SEND_CTL_PMTUD_H
#define XQC_SEND_CTL_PMTUD_H

#include "src/transport/xqc_send_ctl.h"

/*
 * What one loss detection scan found about the path size. One scan can lose
 * both a search probe and a black hole probe.
 */
typedef struct {
    int blackhole;
    int bh_outage;
    int search_probe_lost;
} xqc_pmtud_loss_t;

static inline xqc_packet_number_t
xqc_send_ctl_pmtud_acked_above(xqc_send_ctl_t *send_ctl, size_t size);
static inline void xqc_pmtud_loss_observe(xqc_send_ctl_t         *send_ctl,
                                          const xqc_packet_out_t *po,
                                          xqc_pkt_num_space_t     pns,
                                          xqc_usec_t              now,
                                          xqc_pmtud_loss_t       *scan);
static inline void xqc_pmtud_loss_finish(xqc_send_ctl_t         *send_ctl,
                                         const xqc_pmtud_loss_t *scan,
                                         xqc_usec_t              now);

/*
 * The largest packet number acked among large packets at least as large as
 * size. Above the current size, the ACK room has one entry per byte. These
 * entries start over when the current size changes.
 */
static inline xqc_packet_number_t
xqc_send_ctl_pmtud_acked_above(xqc_send_ctl_t *send_ctl, size_t size)
{
    size_t curr = send_ctl->ctl_path->curr_pkt_out_size;

    if (send_ctl->ctl_spill_acked_curr != curr) {
        xqc_memzero(send_ctl->ctl_spill_acked,
                    sizeof(send_ctl->ctl_spill_acked));
        send_ctl->ctl_spill_acked_curr = curr;
    }
    if (size <= curr) {
        return send_ctl->ctl_largest_big_acked;
    }
    return send_ctl->ctl_spill_acked[xqc_min(size - curr, XQC_ACK_SPACE) - 1];
}

/* Take the loss of one in-flight packet into account, probe or not. */
static inline void
xqc_pmtud_loss_observe(xqc_send_ctl_t *send_ctl, const xqc_packet_out_t *po,
                       xqc_pkt_num_space_t pns, xqc_usec_t now,
                       xqc_pmtud_loss_t *scan)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    if (po->po_flag & XQC_POF_PMTUD_PROBING) {
        if (send_ctl->ctl_bh_suspect_time
            && po->po_sent_time >= send_ctl->ctl_bh_suspect_time
            && po->po_buf_size == send_ctl->ctl_path->curr_pkt_out_size)
        {
            /*
             * a probe at the current size, sent to check a suspected black
             * hole. RFC 8899 s4.3: a black hole loses it while the packets
             * sent right after it get through. When those were lost too,
             * the path was down, not smaller.
             */
            if (send_ctl->ctl_largest_acked_sent_time[pns]
                <= po->po_sent_time + send_ctl->ctl_srtt
                       + 4 * send_ctl->ctl_rttvar)
            {
                if (++send_ctl->ctl_bh_probes_lost
                    >= XQC_PMTUD_BLACKHOLE_PROBES)
                {
                    scan->blackhole = 1;
                }

            } else {
                scan->bh_outage = 1;
            }

        } else if (conn->enable_pmtud
                   && po->po_buf_size == conn->probing_pkt_out_size)
        {
            /*
             * RFC 9000 s14.3: a search probe that QUIC declares lost does
             * not fit; try again soon
             */
            scan->search_probe_lost = 1;
        }
        return;
    }

    /*
     * RFC 8899 s4.3: large packets keep getting lost (the losses are
     * detected from the ACKs of smaller ones). Packets sent before the last
     * acked large one are ordinary losses and do not count. A queue overflow
     * also loses many in a row, so this only makes the path suspect: probes
     * at the current size decide, in xqc_pmtud_loss_finish().
     */
    if (conn->enable_pmtud && pns == XQC_PNS_APP_DATA
        && send_ctl->ctl_bh_suspect_time == 0
        && po->po_used_size
               > xqc_pmtud_big_size(conn, send_ctl->ctl_path->curr_pkt_out_size)
        && po->po_pkt.pkt_num
               > xqc_send_ctl_pmtud_acked_above(send_ctl, po->po_used_size))
    {
        send_ctl->ctl_big_lost_size
            = xqc_max(send_ctl->ctl_big_lost_size, po->po_used_size);
        if (++send_ctl->ctl_big_lost_cnt >= XQC_PMTUD_BLACKHOLE_LOSSES) {
            send_ctl->ctl_bh_suspect_time = now;
            send_ctl->ctl_bh_probe_time = now;
        }
    }
}

/* Act on the scan, once, after its last use of the packets it lost. */
static inline void
xqc_pmtud_loss_finish(xqc_send_ctl_t *send_ctl, const xqc_pmtud_loss_t *scan,
                      xqc_usec_t now)
{
    xqc_connection_t *conn = send_ctl->ctl_conn;

    if (scan->blackhole) {
        xqc_conn_pmtud_on_blackhole(conn, send_ctl->ctl_path, "loss");

    } else if (scan->bh_outage) {
        xqc_log(conn->log, XQC_LOG_INFO,
                "|PMTUD|outage, not a black hole|path:%ui|size:%uz|",
                send_ctl->ctl_path->path_id,
                send_ctl->ctl_path->curr_pkt_out_size);
        xqc_send_ctl_pmtud_bh_reset(send_ctl);

    } else {
        xqc_send_ctl_pmtud_bh_maybe_probe(send_ctl, now);
    }

    /*
     * the next search attempt one RTT after the loss, without waiting for
     * the probe timer
     */
    if (scan->search_probe_lost && !scan->blackhole) {
        xqc_timer_set(&conn->conn_timer_manager, XQC_TIMER_PMTUD_PROBING, now,
                      xqc_max(send_ctl->ctl_srtt, 1));
    }
}

#endif /* XQC_SEND_CTL_PMTUD_H */
