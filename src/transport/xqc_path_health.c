/**
 * @copyright Copyright (c) 2026, mp0rta
 */

#include "src/transport/xqc_path_health.h"
#include "src/transport/xqc_conn.h"
#include "src/transport/xqc_packet_out.h"
#include "src/transport/xqc_send_ctl.h"
#include "src/transport/xqc_send_queue.h"
#include "src/transport/xqc_timer.h"
#include "src/common/xqc_time.h"

xqc_path_health_t
xqc_path_health(xqc_path_ctx_t *path)
{
    if (path->path_state != XQC_PATH_STATE_ACTIVE
        || path->app_path_status == XQC_APP_PATH_STATUS_FROZEN
        || (path->path_flag & XQC_PATH_FLAG_SOCKET_ERROR))
    {
        return XQC_PATH_HEALTH_OFF;
    }

    if (xqc_send_ctl_get_effective_pto_count(path->path_send_ctl)
        >= XQC_PATH_SILENT_PTO_COUNT)
    {
        return XQC_PATH_HEALTH_SILENT;
    }

    return XQC_PATH_HEALTH_LIVE;
}

/*
 * @primary_only leaves out the STANDBY paths: an idle backup has a PTO count
 * of 0 whether its link works or not.
 */
xqc_bool_t
xqc_path_has_live_peer(xqc_path_ctx_t *path, xqc_bool_t primary_only)
{
    xqc_connection_t *conn = path->parent_conn;
    xqc_list_head_t  *pos, *next;
    xqc_path_ctx_t   *other;

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list)
    {
        other = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        if (other != path
            && !(primary_only
                 && other->app_path_status == XQC_APP_PATH_STATUS_STANDBY)
            && xqc_path_health(other) == XQC_PATH_HEALTH_LIVE)
        {
            return XQC_TRUE;
        }
    }
    return XQC_FALSE;
}

/*
 * Does @path have a packet in flight that xqc_path_move_unack_packets_from_conn
 * sends again or drops? A PTO probe's copy counts: once a PTO fired with no
 * other path working, the copy is the only packet in flight with that data.
 */
xqc_bool_t
xqc_path_has_data_to_move(xqc_path_ctx_t *path)
{
    xqc_connection_t *conn = path->parent_conn;
    xqc_list_head_t  *pos;
    xqc_packet_out_t *po;

    xqc_list_for_each(
        pos, &conn->conn_send_queue->sndq_unacked_packets[XQC_PNS_APP_DATA])
    {
        po = xqc_list_entry(pos, xqc_packet_out_t, po_list);
        if (po->po_path_id == path->path_id && (po->po_flag & XQC_POF_IN_FLIGHT)
            && (XQC_NEED_REPAIR(po->po_frame_types)
                || (po->po_flag & XQC_POF_NOTIFY)
                || (po->po_frame_types & XQC_FRAME_BIT_DATAGRAM)))
        {
            return XQC_TRUE;
        }
    }

    return XQC_FALSE;
}

/*
 * A path that times out XQC_PATH_SILENT_PTO_COUNT times in a row while
 * another path still works has most likely stopped delivering (an outage
 * with the link and routes up). Nothing it sent can be declared lost by the
 * usual thresholds, since those need an ACK of a later packet on the same
 * path, and its PTO probes go down the same dead path. Until the path comes
 * back, the receiver then waits for every STREAM frame that was in flight
 * on it, and the stream stalls on the paths that work. Move the path's
 * unacknowledged packets to the lost queue now, so that their data is sent
 * again on the paths that work, as when a path is frozen.
 *
 * A PTO does not declare packets lost (RFC 9002 Section 6.2), but
 * draft-ietf-quic-multipath-21 Section 5.7 covers this case: on PTO
 * expiration an endpoint can retransmit the delayed packets on the other
 * paths.
 */
void
xqc_path_requeue_unacked_on_pto(xqc_path_ctx_t *path)
{
    xqc_connection_t *conn = path->parent_conn;
    unsigned          pto_count;

    if (!conn->enable_multipath || path->path_state != XQC_PATH_STATE_ACTIVE) {
        return;
    }

    /*
     * Called before the PTO that just expired is counted. Only PTOs that
     * fired count here, not those hidden by sends
     * (xqc_send_ctl_get_effective_pto_count): once nothing is in flight the
     * schedulers fall back to ctl_pto_count, which must then be high enough
     * to keep the path out of use, or the data would go straight back to
     * it.
     */
    pto_count = path->path_send_ctl->ctl_pto_count + 1;
    if (pto_count < XQC_PATH_SILENT_PTO_COUNT) {
        return;
    }

    if (xqc_path_has_live_peer(path, XQC_FALSE)) {
        xqc_log(conn->log, XQC_LOG_INFO,
                "|path:%ui|pto_count:%ud|inflight:%ud|requeue unacked|",
                path->path_id, pto_count,
                path->path_send_ctl->ctl_bytes_in_flight);
        xqc_path_move_unack_packets_from_conn(path, conn);
    }
}

/*
 * A path that timed out XQC_PATH_SILENT_PTO_COUNT times in a row while
 * another path works: its unacknowledged data was moved to the other paths
 * (xqc_path_requeue_unacked_on_pto), and new data sent on it would most
 * likely be lost too. Its PTO probes are sent on it directly, not through
 * the scheduler, so it is used again once one of them is acknowledged.
 */
xqc_bool_t
xqc_path_is_dead_with_alternative(xqc_path_ctx_t *path)
{
    return path->parent_conn->enable_multipath
           && xqc_send_ctl_get_effective_pto_count(path->path_send_ctl)
                  >= XQC_PATH_SILENT_PTO_COUNT
           && xqc_path_has_live_peer(path, XQC_FALSE);
}

/*
 * A STANDBY path left silent on purpose: standby probing is off
 * (standby_path_probe_timeout == 0) and a path that is not STANDBY works.
 * Neither the keep-alive PING nor the path idle timer touches it, so a
 * backup on a metered or battery-bound link (cellular) can stay idle until
 * it is needed. Another STANDBY path does not count as working: with two
 * idle backups, each would otherwise make the other quiet, and once the
 * primary goes silent with its link up nothing would keep the connection
 * alive.
 */
xqc_bool_t
xqc_path_is_quiet_standby(xqc_path_ctx_t *path)
{
    xqc_connection_t *conn = path->parent_conn;

    return conn->enable_multipath && path->path_state == XQC_PATH_STATE_ACTIVE
           && path->app_path_status == XQC_APP_PATH_STATUS_STANDBY
           && conn->conn_settings.standby_path_probe_timeout == 0
           && xqc_path_has_live_peer(path, XQC_TRUE);
}

/*
 * A quiet backup that stops being quiet, because its primary went silent,
 * has heard nothing from this end for as long as it was quiet, and its NAT
 * mapping may have expired: until this end sends on it, the peer's traffic
 * cannot reach it. Send it a PING at the first send round after it stops
 * being quiet, rather than at the next keep-alive, up to 15 s later. Like
 * the other probes, only when one packet fits its congestion window, since
 * the probe list does not check it. Its idle timer restarts only when a
 * packet is received, and none came while it was quiet: restart it here,
 * so that the peer has a full idle period to answer.
 */
void
xqc_conn_wake_quiet_standby(xqc_connection_t *conn)
{
    xqc_list_head_t *pos, *next;
    xqc_path_ctx_t  *path;
    xqc_packet_out_t probe;
    xqc_bool_t       quiet;

    if (conn->conn_state != XQC_CONN_STATE_ESTABED) {
        return;
    }

    xqc_list_for_each_safe(pos, next, &conn->conn_paths_list)
    {
        path = xqc_list_entry(pos, xqc_path_ctx_t, path_list);
        quiet = xqc_path_is_quiet_standby(path);
        if (path->path_was_quiet_standby && !quiet
            && path->path_state == XQC_PATH_STATE_ACTIVE)
        {
            xqc_timer_set(&path->path_send_ctl->path_timer_manager,
                          XQC_TIMER_PATH_IDLE, xqc_monotonic_timestamp(),
                          xqc_path_get_idle_timeout(path) * 1000);

            memset(&probe, 0, sizeof(probe));
            probe.po_used_size = path->curr_pkt_out_size;
            if (path->app_path_status == XQC_APP_PATH_STATUS_STANDBY
                && xqc_send_ctl_can_send(path->path_send_ctl, &probe,
                                         path->path_schedule_bytes)
                && xqc_path_send_ping_to_probe(path, XQC_PNS_APP_DATA,
                                               XQC_PATH_SPECIFIED_BY_PQP)
                       == XQC_OK)
            {
                xqc_log(conn->log, XQC_LOG_INFO,
                        "|path:%ui|quiet standby woken|", path->path_id);
            }
        }
        path->path_was_quiet_standby = quiet;
    }
}
