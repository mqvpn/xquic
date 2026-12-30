/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * Whether a path can be used: its health, and what follows from it for the
 * data and the probes of the path.
 */

#ifndef XQC_PATH_HEALTH_H
#define XQC_PATH_HEALTH_H

#include "src/transport/xqc_multipath.h"

/*
 * Computed on each call, never stored. SILENT: the effective PTO count, which
 * includes expiries hidden by sends (xqc_send_ctl_get_effective_pto_count), is
 * at or above XQC_PATH_SILENT_PTO_COUNT.
 */
typedef enum {
    XQC_PATH_HEALTH_OFF,    /* not active, frozen, or with a socket error */
    XQC_PATH_HEALTH_SILENT, /* effective PTO count, see above */
    XQC_PATH_HEALTH_LIVE,
} xqc_path_health_t;

/*
 * PTOs in a row after which a path counts as silent, and its unacknowledged
 * data is sent again on the other paths (xqc_path_requeue_unacked_on_pto)
 */
#define XQC_PATH_SILENT_PTO_COUNT 3

xqc_path_health_t xqc_path_health(xqc_path_ctx_t *path);

/*
 * Is another path of the connection LIVE? With @primary_only, one that is
 * not STANDBY.
 */
xqc_bool_t xqc_path_has_live_peer(xqc_path_ctx_t *path,
                                  xqc_bool_t      primary_only);

/*
 * Does @path have a packet in flight that xqc_path_move_unack_packets_from_conn
 * sends again or drops?
 */
xqc_bool_t xqc_path_has_data_to_move(xqc_path_ctx_t *path);

void xqc_path_requeue_unacked_on_pto(xqc_path_ctx_t *path);

xqc_bool_t xqc_path_is_dead_with_alternative(xqc_path_ctx_t *path);

xqc_bool_t xqc_path_is_quiet_standby(xqc_path_ctx_t *path);

void xqc_conn_wake_quiet_standby(xqc_connection_t *conn);

#endif /* XQC_PATH_HEALTH_H */
