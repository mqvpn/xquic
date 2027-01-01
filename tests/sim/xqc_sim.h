/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * A client and a server engine of one process, on a virtual clock, over
 * simulated links that a seed drives. The invariants of xqc_sim_check.c are
 * checked at an end each time its engine has run. See README.md.
 */

#ifndef XQC_SIM_H
#define XQC_SIM_H

#include <inttypes.h>
#include <xquic/xquic.h>

#include "src/transport/xqc_conn.h"
#include "tests/unittest/xqc_test_clock.h"

#define XQC_SIM_NEVER XQC_MAX_UINT64_VALUE
#define XQC_SIM_MS ((xqc_usec_t)1000)
#define XQC_SIM_LINKS 2
#define XQC_SIM_PATH_MAX 256

/* of the scenarios with one link */
#define XQC_SIM_LOAD_FROM (3000 * XQC_SIM_MS) /* the connection has settled */

typedef enum {
    XQC_SIM_INFLIGHT,     /* bytes in flight == the path's unacked packets */
    XQC_SIM_REFCOUNT,     /* reference count of a packet == its copies */
    XQC_SIM_PACKETS_USED, /* packets in use == packets on the lists */
    XQC_SIM_SCHED_BYTES,  /* scheduled bytes == the path's send buffers */
    XQC_SIM_LOSS_TIMER,   /* packets in flight => a loss detection timer */
    XQC_SIM_CLOSED_PATH,  /* a closed path leaves no packet behind */
    XQC_SIM_WAKEUP,       /* the next wakeup is not after a timer */
    XQC_SIM_STALL,        /* packets to send, none in flight => it sends */
    XQC_SIM_AMPLIFY,      /* 3 times the bytes received, until validated */
    XQC_SIM_RESUME,       /* datagrams arrive while a path is usable */
    XQC_SIM_CONNECTED,    /* the connection opens, and lasts until closed */
    XQC_SIM_STREAM,       /* the data of the streams arrives */
    XQC_SIM_MIN_RTT,      /* BBR's min_rtt of a quiet path == its round trip */
    XQC_SIM_RATE,         /* bulk data fills a steady link */
    XQC_SIM_QUEUE,        /* bulk data keeps the queue of a steady link short */
    XQC_SIM_CHECK_N,
} xqc_sim_check_id_t;

/*
 * What xquic violates today, by the defect behind it; README.md describes
 * them. xqc_sim_check.c tells each one by the state of the connection.
 */
typedef enum {
    XQC_SIM_NEW, /* not known */
    XQC_SIM_DEFECT_N,
} xqc_sim_defect_t;

typedef enum {
    XQC_SIM_CLIENT,
    XQC_SIM_SERVER,
    XQC_SIM_END_N,
} xqc_sim_side_t;

/* one direction of a link */
typedef struct {
    xqc_usec_t delay;
    unsigned   loss_pct;
    uint64_t   rate_bps; /* 0: no bottleneck */
    xqc_usec_t queue;    /* what the bottleneck buffers, as time */
    size_t     mtu;      /* largest UDP payload carried, 0: any */
    xqc_usec_t down_from;
    xqc_usec_t down_to;
    xqc_usec_t busy_until;
    uint64_t   carried; /* bytes */
} xqc_sim_link_t;

typedef struct xqc_sim_dgram_s {
    struct xqc_sim_dgram_s *next;
    xqc_usec_t              arrival;
    uint64_t                path_id;
    xqc_bool_t              validates; /* the address it comes from */
    xqc_sim_side_t          to;
    size_t                  len;
    unsigned char           buf[XQC_CONN_MAX_UDP_PAYLOAD_SIZE];
} xqc_sim_dgram_t;

/*
 * What the server exchanged on a path, and whether the client has proven its
 * address there. The simulation decides that by itself, from the datagrams.
 */
typedef struct {
    uint64_t   recv;
    uint64_t   sent;
    xqc_bool_t answered; /* a datagram of the server reached the client */
    xqc_bool_t validated;
} xqc_sim_addr_t;

/* the known defect behind a wait that lasts too long */
typedef struct {
    xqc_sim_defect_t defect;
    xqc_usec_t       at; /* when it was last seen */
} xqc_sim_cause_t;

/* since when packets wait, with nothing sent meanwhile */
typedef struct {
    xqc_usec_t      since;
    uint64_t        sent;
    xqc_sim_cause_t cause;
} xqc_sim_stall_t;

typedef struct {
    xqc_engine_t     *engine;
    xqc_connection_t *conn; /* NULL once the connection is gone */
    xqc_cid_t         cid;
    xqc_usec_t        wake;
    uint64_t          sent; /* datagrams on the wire */
    xqc_sim_stall_t   stall;
    xqc_sim_stall_t   path_stall[XQC_SIM_PATH_MAX];

    /* the traffic of the application */
    xqc_stream_t *stream;
    uint64_t      stream_todo;
    uint64_t      stream_sent;
    uint64_t      stream_recv;
    uint64_t      dgram_sent;
    uint64_t      dgram_recv;
    xqc_usec_t    dgram_start; /* when this end began to send them */
    xqc_usec_t    dgram_last;  /* arrival of the last one */
    xqc_usec_t    dgram_gap;   /* the longest wait while a path is usable */

    xqc_sim_cause_t dgram_cause;
} xqc_sim_end_t;

typedef struct {
    const char                     *name;
    const xqc_scheduler_callback_t *cb;
    xqc_bool_t                      standby; /* path 1 is a standby path */
    xqc_bool_t                      fec;
} xqc_sim_sched_t;

typedef struct {
    uint64_t               seed;
    const xqc_sim_sched_t *sched;
    const char            *scenario;
    int                    verbose;
} xqc_sim_opt_t;

typedef struct {
    int      done;
    unsigned violated; /* bits of xqc_sim_check_id_t, but for the defects */
    unsigned defects;  /* bits of xqc_sim_defect_t */
    uint64_t trace;    /* hash of every datagram sent: when, where, size */
} xqc_sim_result_t;

typedef struct {
    xqc_sim_opt_t opt;
    xqc_usec_t    now;
    uint64_t      rng;
    uint64_t      trace;
    uint64_t      dropped;
    unsigned      violated;
    unsigned      defects;
    uint64_t      violations;

    /* by link, then by the end that sends */
    xqc_sim_link_t   link[XQC_SIM_LINKS][XQC_SIM_END_N];
    xqc_sim_dgram_t *queue;                       /* in the order of arrival */
    int              path_link[XQC_SIM_PATH_MAX]; /* link + 1, 0: not used */
    int              new_path_link; /* of the path the client is creating */
    xqc_sim_addr_t   addr[XQC_SIM_PATH_MAX];

    xqc_sim_end_t end[XQC_SIM_END_N];
    xqc_usec_t    resume_from; /* datagrams have to arrive from then on */
    xqc_usec_t    outage_from; /* the last time no path was usable */
    uint64_t      paths_removed;
    xqc_usec_t    path_retry[XQC_SIM_LINKS]; /* when to create it again */
    xqc_bool_t    want_path[XQC_SIM_LINKS];

    /* of the scenarios with one link, once the connection has settled */
    uint64_t   load_carried; /* what the link had carried by then */
    xqc_usec_t load_min_rtt; /* the highest min_rtt of BBR since then */
    xqc_usec_t load_srtt;    /* the highest smoothed RTT since then */
    xqc_usec_t load_delay;   /* of the link, one way */
} xqc_sim_t;

/* the run of this process: the clock callback of the library takes no data */
extern xqc_sim_t         g_sim;
extern const char *const xqc_sim_check_name[XQC_SIM_CHECK_N];
extern const char *const xqc_sim_defect_name[XQC_SIM_DEFECT_N];

/* time since the start of the run */
xqc_usec_t xqc_sim_elapsed(void);
uint64_t   xqc_sim_random(void);

/* xqc_sim_net.c */
void             xqc_sim_net_send(xqc_sim_side_t from, uint64_t path_id,
                                  const unsigned char *buf, size_t len);
xqc_sim_dgram_t *xqc_sim_net_recv(void);
xqc_usec_t       xqc_sim_net_next(void);
xqc_bool_t       xqc_sim_net_up(int link);
void             xqc_sim_net_clear(void);

/* xqc_sim_host.c */
xqc_int_t xqc_sim_host_open(void);
void      xqc_sim_host_close(void);
void      xqc_sim_host_run(xqc_usec_t until);
xqc_int_t xqc_sim_host_create_path(int link);
void      xqc_sim_host_send_dgram(xqc_sim_side_t side, size_t len);
void      xqc_sim_host_send_stream(xqc_sim_side_t side, size_t len);

/* xqc_sim_check.c */
void xqc_sim_check(xqc_sim_side_t side);
void xqc_sim_check_amplification(uint64_t path_id);
void xqc_sim_check_resume(void);
void xqc_sim_check_connected(void);
void xqc_sim_check_load(void);
void xqc_sim_check_end(void);
int  xqc_sim_self_test(void);

/* xqc_sim_scenario.c */
extern const char *const     xqc_sim_scenarios[];
extern const xqc_sim_sched_t xqc_sim_scheds[];
xqc_bool_t                   xqc_sim_one_link(void);
void                         xqc_sim_begin(const xqc_sim_opt_t *opt);
xqc_usec_t                   xqc_sim_duration(void);
xqc_int_t                    xqc_sim_traffic(xqc_usec_t until);
void                         xqc_sim_end(xqc_sim_result_t *result);

#endif /* XQC_SIM_H */
