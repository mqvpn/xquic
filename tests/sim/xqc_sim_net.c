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

    link->carried += len;
    return start + link->delay;
}

/* a QUIC variable-length integer; the caller checks the bounds after it */
static uint64_t
xqc_sim_vint(const unsigned char *buf, size_t len, size_t *pos)
{
    size_t   n = *pos < len ? (size_t)1 << (buf[*pos] >> 6) : 1, i;
    uint64_t v = *pos < len ? buf[*pos] & 0x3f : 0;

    for (i = 1; i < n && *pos + i < len; i++) {
        v = v << 8 | buf[*pos + i];
    }
    *pos += n;
    return v;
}

/*
 * Whether the datagram holds a Handshake or a 1-RTT packet, which only a
 * client that received the server's Initial can build (RFC 9000 Section 8.1)
 */
static xqc_bool_t
xqc_sim_past_initial(const unsigned char *buf, size_t len)
{
    size_t   pos = 0;
    uint64_t n;
    int      type;

    while (pos < len && (buf[pos] & 0x80)) {
        type = buf[pos] >> 4 & 3;
        if (type == XQC_PTYPE_HSK) {
            return XQC_TRUE;
        }

        pos += 5; /* the first byte and the version */
        pos += pos < len ? 1 + buf[pos] : 1;
        pos += pos < len ? 1 + buf[pos] : 1;
        if (type == XQC_PTYPE_INIT) {
            n = xqc_sim_vint(buf, len, &pos);
            pos += xqc_min(n, len);
        }
        n = xqc_sim_vint(buf, len, &pos);
        pos += xqc_min(n, len);
    }
    /* zeros after the last packet are padding, not a short header */
    return pos < len && (buf[pos] & 0x40);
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
    /* on a new path, only an answer can hold the PATH_RESPONSE */
    d->validates = path_id == XQC_INITIAL_PATH_ID
                       ? xqc_sim_past_initial(buf, len)
                       : g_sim.addr[path_id].answered;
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
