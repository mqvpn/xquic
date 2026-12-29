/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * The simulated links: delay, loss, bottleneck, MTU and outages.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tests/sim/xqc_sim.h"

xqc_usec_t
xqc_sim_elapsed(void)
{
    return g_sim.now - XQC_TEST_CLOCK_EPOCH;
}

/* xorshift64* */
uint64_t
xqc_sim_random(void)
{
    g_sim.rng ^= g_sim.rng >> 12;
    g_sim.rng ^= g_sim.rng << 25;
    g_sim.rng ^= g_sim.rng >> 27;
    return g_sim.rng * 0x2545F4914F6CDD1DULL;
}

static xqc_bool_t
xqc_sim_link_down(const xqc_sim_link_t *link)
{
    return xqc_sim_elapsed() >= link->down_from
           && xqc_sim_elapsed() < link->down_to;
}

xqc_bool_t
xqc_sim_net_up(int link)
{
    return !xqc_sim_link_down(&g_sim.link[link][XQC_SIM_CLIENT])
           && !xqc_sim_link_down(&g_sim.link[link][XQC_SIM_SERVER]);
}

static void
xqc_sim_trace(uint64_t v)
{
    g_sim.trace = (g_sim.trace ^ v) * 1099511628211ULL;
}

/* when a datagram sent now arrives, XQC_SIM_NEVER if the link loses it */
static xqc_usec_t
xqc_sim_link_arrival(xqc_sim_link_t *link, size_t len)
{
    xqc_bool_t lost = xqc_sim_random() % 100 < link->loss_pct;
    xqc_usec_t start = g_sim.now;

    if (lost || xqc_sim_link_down(link) || (link->mtu != 0 && len > link->mtu))
    {
        return XQC_SIM_NEVER;
    }

    if (link->rate_bps != 0) {
        start = xqc_max(link->busy_until, start);
        if (start - g_sim.now > link->queue) {
            return XQC_SIM_NEVER;
        }

        start += len * 8 * 1000000 / link->rate_bps;
        link->busy_until = start;
    }

    return start + link->delay;
}

void
xqc_sim_net_send(xqc_sim_side_t from, uint64_t path_id,
                 const unsigned char *buf, size_t len)
{
    xqc_sim_dgram_t **pos, *d;
    xqc_usec_t        arrival;

    if (path_id >= XQC_SIM_PATH_MAX || len > sizeof(d->buf)) {
        fprintf(stderr, "xqc_sim: cannot carry path %" PRIu64 " len %zu\n",
                path_id, len);
        abort();
    }

    if (g_sim.path_link[path_id] == 0) {
        g_sim.path_link[path_id] = g_sim.new_path_link + 1;
    }

    arrival = xqc_sim_link_arrival(
        &g_sim.link[g_sim.path_link[path_id] - 1][from], len);

    g_sim.end[from].sent++;
    xqc_sim_trace(g_sim.now);
    xqc_sim_trace(path_id * 2 + from);
    xqc_sim_trace(len);
    if (g_sim.opt.verbose) {
        printf("%10" PRIu64 " %s path %" PRIu64 " %4zu bytes%s\n",
               xqc_sim_elapsed(), from == XQC_SIM_SERVER ? "server" : "client",
               path_id, len, arrival == XQC_SIM_NEVER ? " lost" : "");
    }

    if (arrival == XQC_SIM_NEVER) {
        g_sim.dropped++;
        return;
    }

    d = malloc(sizeof(*d));
    if (d == NULL) {
        abort();
    }

    memcpy(d->buf, buf, len);
    d->len = len;
    d->path_id = path_id;
    d->to = !from;
    d->arrival = arrival;

    pos = &g_sim.queue;
    while (*pos != NULL && (*pos)->arrival <= arrival) {
        pos = &(*pos)->next;
    }
    d->next = *pos;
    *pos = d;
}

xqc_usec_t
xqc_sim_net_next(void)
{
    return g_sim.queue != NULL ? g_sim.queue->arrival : XQC_SIM_NEVER;
}

/* the next datagram that has arrived, for the caller to free */
xqc_sim_dgram_t *
xqc_sim_net_recv(void)
{
    xqc_sim_dgram_t *d = g_sim.queue;

    if (d == NULL || d->arrival > g_sim.now) {
        return NULL;
    }

    g_sim.queue = d->next;
    return d;
}

void
xqc_sim_net_clear(void)
{
    xqc_sim_dgram_t *d;

    while ((d = g_sim.queue) != NULL) {
        g_sim.queue = d->next;
        free(d);
    }
}
