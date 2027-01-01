/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * What the seed decides: the links, their faults and the traffic. Times are
 * from the start of the run.
 */

#include <stdio.h>
#include <string.h>

#include "tests/sim/xqc_sim.h"

#define XQC_SIM_TICK (2 * XQC_SIM_MS)
#define XQC_SIM_STREAM_END (6000 * XQC_SIM_MS)
#define XQC_SIM_CLOSE_AFTER (5000 * XQC_SIM_MS)
#define XQC_SIM_LOSS_END (8000 * XQC_SIM_MS) /* of the handshake scenario */

const char *const xqc_sim_scenarios[] = {
    "clean",     /* no fault */
    "mix",       /* loss, and an outage of either link */
    "blackhole", /* link 0 goes down for good */
    "deadpath",  /* link 1 never works: the path fails its validation */
    "blackout",  /* the client's one or two links go down, then come back */
    "narrow",    /* links slower than the traffic */
    "mtu",       /* with PMTUD, link 0 stops carrying large datagrams */
    "readd",     /* the client closes path 0, then opens another one */
    "handshake", /* the handshake meets heavy loss */
    "bigcert",   /* a certificate flight above the anti-amplification limit */
    "close",     /* the client closes during an outage of both links */
    "idle",      /* one link, and a few bytes twice a second */
    "steady",    /* one link slower than the bulk data it carries */
    NULL,
};

const xqc_sim_sched_t xqc_sim_scheds[] = {
    {"minrtt", &xqc_minrtt_scheduler_cb},
    {"wlb", &xqc_wlb_scheduler_cb},
    {"backup", &xqc_backup_scheduler_cb, XQC_TRUE},
#if defined(XQC_ENABLE_FEC) && defined(XQC_ENABLE_XOR)
    {"backup_fec", &xqc_backup_fec_scheduler_cb, XQC_TRUE, XQC_TRUE},
#endif
    {NULL},
};

static xqc_bool_t
xqc_sim_is(const char *scenario)
{
    return strcmp(g_sim.opt.scenario, scenario) == 0;
}

/* the scenarios of xqc_sim_check_load(): no datagrams, and no second path */
xqc_bool_t
xqc_sim_one_link(void)
{
    return xqc_sim_is("idle") || xqc_sim_is("steady");
}

/* between from and to milliseconds */
static xqc_usec_t
xqc_sim_random_ms(unsigned from, unsigned to)
{
    return (from + xqc_sim_random() % (to - from + 1)) * XQC_SIM_MS;
}

static void
xqc_sim_down(int link, xqc_usec_t from, xqc_usec_t to)
{
    int side;

    for (side = 0; side < XQC_SIM_END_N; side++) {
        g_sim.link[link][side].down_from = from;
        g_sim.link[link][side].down_to = to;
    }
}

static void
xqc_sim_links(void)
{
    static const xqc_usec_t delay[] = {10 * XQC_SIM_MS, 30 * XQC_SIM_MS};
    xqc_sim_link_t         *link;
    xqc_usec_t              from, to;
    unsigned                loss;
    uint64_t                rate = 0;
    int                     i, side;

    /* the other scenarios keep the random numbers they had */
    if (xqc_sim_one_link()) {
        rate = 5000000 + xqc_sim_random() % 45000000;
        g_sim.load_delay = xqc_sim_random_ms(5, 50);
        g_sim.want_path[1] = XQC_FALSE;
    }

    loss = xqc_sim_is("mix") || xqc_sim_is("deadpath") || xqc_sim_is("readd")
               ? xqc_sim_random() % 8
               : 0;
    for (i = 0; i < XQC_SIM_LINKS; i++) {
        for (side = 0; side < XQC_SIM_END_N; side++) {
            link = &g_sim.link[i][side];
            link->delay = delay[i];
            link->loss_pct = loss;
            if (xqc_sim_is("handshake")) {
                link->loss_pct = 30 + xqc_sim_random() % 21;
            }
            if (xqc_sim_is("narrow")) {
                link->rate_bps = 1000000 + xqc_sim_random() % 3000000;
                link->queue = 50 * XQC_SIM_MS;
            }
            if (xqc_sim_is("steady")) {
                link->rate_bps = rate;
                link->queue = 100 * XQC_SIM_MS;
            }
            if (xqc_sim_one_link()) {
                link->delay = g_sim.load_delay;
            }
        }
    }

    from = xqc_sim_random_ms(1000, 3000);
    to = from + xqc_sim_random_ms(500, 5000);
    if (xqc_sim_is("mix")) {
        xqc_sim_down(xqc_sim_random() % XQC_SIM_LINKS, from, to);

    } else if (xqc_sim_is("blackhole")) {
        xqc_sim_down(0, from, XQC_SIM_NEVER);

    } else if (xqc_sim_is("deadpath")) {
        xqc_sim_down(1, 0, XQC_SIM_NEVER);

    } else if (xqc_sim_is("blackout")) {
        to = from + xqc_sim_random_ms(1000, 3000);
        g_sim.want_path[1] = xqc_sim_random() % 2;
        xqc_sim_down(0, from, to);
        xqc_sim_down(1, from, to);

    } else if (xqc_sim_is("close")) {
        xqc_sim_down(0, from, XQC_SIM_NEVER);
        xqc_sim_down(1, from, XQC_SIM_NEVER);

    } else if (xqc_sim_is("amplify")) {
        /* the first datagram of the client arrives, and nothing after it */
        for (i = 0; i < XQC_SIM_LINKS; i++) {
            g_sim.link[i][XQC_SIM_CLIENT].down_from = 1;
            g_sim.link[i][XQC_SIM_CLIENT].down_to = XQC_SIM_NEVER;
        }
    }
}

void
xqc_sim_begin(const xqc_sim_opt_t *opt)
{
    memset(&g_sim, 0, sizeof(g_sim));
    g_sim.opt = *opt;
    g_sim.rng = (opt->seed + 1) * 0x9E3779B97F4A7C15ULL;
    g_sim.trace = 14695981039346656037ULL;
    xqc_test_clock_start();
    g_sim.now = xqc_test_clock_now();
    g_sim.outage_from = g_sim.now;
    g_sim.want_path[1] = XQC_TRUE;
    xqc_sim_links();
}

/* faults that a link does not carry out by itself */
static void
xqc_sim_step(void)
{
    xqc_sim_end_t *client = &g_sim.end[XQC_SIM_CLIENT];
    xqc_usec_t     t = xqc_sim_elapsed();
    int            i;

    if (xqc_sim_is("handshake") && t == XQC_SIM_LOSS_END) {
        for (i = 0; i < XQC_SIM_LINKS; i++) {
            g_sim.link[i][XQC_SIM_CLIENT].loss_pct = 0;
            g_sim.link[i][XQC_SIM_SERVER].loss_pct = 0;
        }
    }

    if (xqc_sim_is("mtu") && t == 3000 * XQC_SIM_MS) {
        g_sim.link[0][XQC_SIM_CLIENT].mtu = 1350;
        g_sim.link[0][XQC_SIM_SERVER].mtu = 1350;
    }

    if (client->conn == NULL) {
        return;
    }

    if (xqc_sim_is("readd") && t == 3000 * XQC_SIM_MS) {
        xqc_conn_close_path(client->engine, &client->cid, 0);
    }

    if (xqc_sim_is("close") && t == XQC_SIM_CLOSE_AFTER) {
        xqc_sim_check_connected();
        xqc_conn_close(client->engine, &client->cid);
    }

    for (i = 0; i < XQC_SIM_LINKS && client->conn != NULL; i++) {
        if (g_sim.want_path[i] && g_sim.now >= g_sim.path_retry[i]
            && xqc_sim_host_create_path(i) == XQC_OK)
        {
            g_sim.want_path[i] = XQC_FALSE;
        }
    }
}

/*
 * An ACK that heavy loss delays makes an RTT sample as long as the loss, and
 * the PTO three times that (RFC 9002 Sections 5.3 and 6.2.1)
 */
xqc_usec_t
xqc_sim_duration(void)
{
    if (xqc_sim_is("idle")) {
        /* BBR keeps a min_rtt for 10 seconds, then looks for a new one */
        return 32000 * XQC_SIM_MS;
    }
    return xqc_sim_is("handshake") ? 6 * XQC_SIM_LOSS_END : 12000 * XQC_SIM_MS;
}

/* the traffic of the scenarios with one link, all of it from the server */
static void
xqc_sim_load(xqc_usec_t t)
{
    xqc_sim_end_t *server = &g_sim.end[XQC_SIM_SERVER];

    if (xqc_sim_is("idle")) {
        if (t % (500 * XQC_SIM_MS) == 0) {
            xqc_sim_host_send_stream(XQC_SIM_SERVER, 100);
        }

    } else if (server->stream_todo < 1000000) {
        xqc_sim_host_send_stream(XQC_SIM_SERVER, 1000000);
    }
}

/*
 * Once its handshake is done, each end sends a datagram every 4 ms, as a
 * tunnel does, and for the first seconds data on a stream
 */
xqc_int_t
xqc_sim_traffic(xqc_usec_t until)
{
    xqc_usec_t t;
    int        side;

    if (xqc_sim_host_open() != XQC_OK) {
        return -XQC_ERROR;
    }

    while ((t = xqc_sim_elapsed()) < until) {
        xqc_sim_step();
        if (xqc_sim_one_link()) {
            xqc_sim_load(t);
            xqc_sim_host_run(g_sim.now + XQC_SIM_TICK);
            xqc_sim_check_load();
            continue;
        }

        side = t / XQC_SIM_TICK % XQC_SIM_END_N;
        xqc_sim_host_send_dgram(side, 200 + xqc_sim_random() % 900);
        if (t < XQC_SIM_STREAM_END && t % (50 * XQC_SIM_MS) == 0) {
            xqc_sim_host_send_stream(XQC_SIM_CLIENT, 20000);
            xqc_sim_host_send_stream(XQC_SIM_SERVER, 20000);
        }
        xqc_sim_host_run(g_sim.now + XQC_SIM_TICK);
        xqc_sim_check_resume();
    }
    return XQC_OK;
}

void
xqc_sim_end(xqc_sim_result_t *result)
{
    xqc_sim_host_close();
    xqc_test_clock_stop();
    result->violated = g_sim.violated;
    result->defects = g_sim.defects;
    result->trace = g_sim.trace;
    result->done = 1;
}
