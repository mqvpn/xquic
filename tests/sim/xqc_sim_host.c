/**
 * @copyright Copyright (c) 2026, mp0rta
 *
 * The two ends: real engines, their callbacks, and the event loop.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "src/transport/xqc_engine.h"
#include "src/transport/xqc_stream.h"
#include "tests/sim/xqc_sim.h"

#define XQC_SIM_ALPN "transport"
#define XQC_SIM_SERVER_PORT 4433
#define XQC_SIM_CLIENT_PORT 5555 /* of path 0, path n adds n */
#define XQC_SIM_STREAM_MAX 32768
#define XQC_SIM_CERT "./server.crt"
#define XQC_SIM_BIG_CERT_N 6 /* above three Initials of 1200 bytes */

static void
xqc_sim_addr(struct sockaddr_in *addr, uint64_t path_id, xqc_sim_side_t side)
{
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port
        = htons(side == XQC_SIM_SERVER ? XQC_SIM_SERVER_PORT
                                       : XQC_SIM_CLIENT_PORT + path_id);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

static ssize_t
xqc_sim_client_write_ex(uint64_t path_id, const unsigned char *buf, size_t size,
                        const struct sockaddr *peer_addr,
                        socklen_t peer_addrlen, void *user_data)
{
    xqc_sim_net_send(XQC_SIM_CLIENT, path_id, buf, size);
    return size;
}

static ssize_t
xqc_sim_client_write(const unsigned char *buf, size_t size,
                     const struct sockaddr *peer_addr, socklen_t peer_addrlen,
                     void *user_data)
{
    xqc_sim_net_send(XQC_SIM_CLIENT, 0, buf, size);
    return size;
}

static ssize_t
xqc_sim_server_write_ex(uint64_t path_id, const unsigned char *buf, size_t size,
                        const struct sockaddr *peer_addr,
                        socklen_t peer_addrlen, void *user_data)
{
    if (path_id < XQC_SIM_PATH_MAX) {
        g_sim.addr[path_id].sent += size;
        xqc_sim_check_amplification(path_id);
    }
    xqc_sim_net_send(XQC_SIM_SERVER, path_id, buf, size);
    return size;
}

static ssize_t
xqc_sim_server_write(const unsigned char *buf, size_t size,
                     const struct sockaddr *peer_addr, socklen_t peer_addrlen,
                     void *user_data)
{
    return xqc_sim_server_write_ex(0, buf, size, peer_addr, peer_addrlen,
                                   user_data);
}

static void
xqc_sim_set_timer(xqc_usec_t wake_after, void *engine_user_data)
{
    xqc_sim_end_t *end = engine_user_data;

    end->wake = g_sim.now + wake_after;
}

static void
xqc_sim_log(xqc_log_level_t lvl, const void *buf, size_t size,
            void *engine_user_data)
{
    if (g_sim.opt.verbose > 1) {
        printf("%s %.*s\n",
               engine_user_data == &g_sim.end[XQC_SIM_SERVER] ? "server"
                                                              : "client",
               (int)size, (const char *)buf);
    }
}

static int
xqc_sim_accept(xqc_engine_t *engine, xqc_connection_t *conn,
               const xqc_cid_t *cid, void *user_data)
{
    g_sim.end[XQC_SIM_SERVER].conn = conn;
    g_sim.end[XQC_SIM_SERVER].cid = *cid;
    return 0;
}

static void
xqc_sim_save_token(const unsigned char *token, uint32_t token_len,
                   void *user_data)
{
}

static void
xqc_sim_save_string(const char *data, size_t data_len, void *user_data)
{
}

static void
xqc_sim_path_removed(const xqc_cid_t *scid, uint64_t path_id, void *user_data)
{
    int link = g_sim.path_link[path_id] - 1;

    /* only the client creates paths; it tries the link again later */
    if (xqc_cid_is_equal(scid, &g_sim.end[XQC_SIM_CLIENT].cid) == XQC_OK
        && link >= 0)
    {
        g_sim.paths_removed++;
        g_sim.want_path[link] = XQC_TRUE;
        g_sim.path_retry[link] = g_sim.now + 1000 * XQC_SIM_MS;
    }
}

static int
xqc_sim_conn_create(xqc_connection_t *conn, const xqc_cid_t *cid,
                    void *user_data, void *proto_data)
{
    return 0;
}

static int
xqc_sim_conn_close(xqc_connection_t *conn, const xqc_cid_t *cid,
                   void *user_data, void *proto_data)
{
    int side;

    for (side = 0; side < XQC_SIM_END_N; side++) {
        if (g_sim.end[side].conn == conn) {
            g_sim.end[side].conn = NULL;
        }
    }
    return 0;
}

static void
xqc_sim_dgram_read(xqc_connection_t *conn, void *user_data, const void *data,
                   size_t data_len, uint64_t unix_ts)
{
    xqc_sim_end_t *end
        = &g_sim.end[conn->conn_type == XQC_CONN_TYPE_SERVER ? XQC_SIM_SERVER
                                                             : XQC_SIM_CLIENT];

    end->dgram_recv++;
    end->dgram_recv_bytes += data_len;
    end->dgram_last = g_sim.now;
}

/*
 * As mqvpn writes again once the backlog drains. It runs inside the engine,
 * whose wakeup is not set yet: the host checks the state once it returns.
 */
static void
xqc_sim_dgram_write(xqc_connection_t *conn, void *user_data)
{
    if (strcmp(g_sim.opt.scenario, "tunnel") == 0
        && conn == g_sim.end[XQC_SIM_SERVER].conn)
    {
        xqc_sim_host_fill_dgram(XQC_SIM_SERVER, XQC_FALSE);
    }
}

static void
xqc_sim_stream_push(xqc_sim_end_t *end)
{
    static unsigned char data[XQC_SIM_STREAM_MAX];
    ssize_t              n;

    while (end->stream_todo > 0) {
        n = xqc_stream_send(end->stream, data,
                            xqc_min(end->stream_todo, sizeof(data)), 0);
        if (n <= 0) {
            break;
        }
        end->stream_todo -= n;
        end->stream_sent += n;
    }
}

static xqc_sim_end_t *
xqc_sim_stream_end(xqc_stream_t *stream)
{
    return &g_sim.end[stream->stream_conn->conn_type == XQC_CONN_TYPE_SERVER
                          ? XQC_SIM_SERVER
                          : XQC_SIM_CLIENT];
}

static xqc_int_t
xqc_sim_stream_write(xqc_stream_t *stream, void *user_data)
{
    xqc_sim_end_t *end = xqc_sim_stream_end(stream);

    if (stream == end->stream) {
        xqc_sim_stream_push(end);
    }
    return 0;
}

static xqc_int_t
xqc_sim_stream_read(xqc_stream_t *stream, void *user_data)
{
    unsigned char buf[4096];
    uint8_t       fin = 0;
    ssize_t       n;

    while ((n = xqc_stream_recv(stream, buf, sizeof(buf), &fin)) > 0) {
        xqc_sim_stream_end(stream)->stream_recv += n;
    }
    return 0;
}

static xqc_int_t
xqc_sim_stream_create(xqc_stream_t *stream, void *user_data)
{
    return 0;
}

static xqc_int_t
xqc_sim_stream_close(xqc_stream_t *stream, void *user_data)
{
    xqc_sim_end_t *end = xqc_sim_stream_end(stream);

    if (stream == end->stream) {
        end->stream = NULL;
    }
    return 0;
}

/* a chain that holds the certificate several times, in a file of its own */
static xqc_int_t
xqc_sim_big_cert(char *path)
{
    char   buf[8192];
    size_t n = 0;
    FILE  *in = fopen(XQC_SIM_CERT, "r");
    FILE  *out;
    int    i, fd;

    if (in != NULL) {
        n = fread(buf, 1, sizeof(buf), in);
        fclose(in);
    }

    fd = n > 0 && n < sizeof(buf) ? mkstemp(path) : -1;
    out = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (out == NULL) {
        return -XQC_ERROR;
    }

    for (i = 0; i < XQC_SIM_BIG_CERT_N; i++) {
        fwrite(buf, 1, n, out);
    }
    return fclose(out) == 0 ? XQC_OK : -XQC_ERROR;
}

static xqc_engine_t *
xqc_sim_engine(xqc_sim_side_t side)
{
    xqc_bool_t        server = side == XQC_SIM_SERVER;
    xqc_engine_type_t type = server ? XQC_ENGINE_SERVER : XQC_ENGINE_CLIENT;
    xqc_engine_t     *engine;
    xqc_config_t      config;
    xqc_engine_ssl_config_t   ssl;
    xqc_app_proto_callbacks_t ap;
    char                      big_cert[] = "./sim_cert_XXXXXX";
    xqc_engine_callback_t     cb = {
        .log_callbacks = {
            .xqc_log_write_err = xqc_sim_log,
        },
        .set_event_timer = xqc_sim_set_timer,
    };
    xqc_transport_callbacks_t tcbs = {
        .write_socket = server ? xqc_sim_server_write : xqc_sim_client_write,
        .write_socket_ex
        = server ? xqc_sim_server_write_ex : xqc_sim_client_write_ex,
        .server_accept = xqc_sim_accept,
        .save_token = xqc_sim_save_token,
        .save_session_cb = xqc_sim_save_string,
        .save_tp_cb = xqc_sim_save_string,
        .path_removed_notify = xqc_sim_path_removed,
    };

    memset(&ssl, 0, sizeof(ssl));
    ssl.private_key_file = "./server.key";
    ssl.cert_file = XQC_SIM_CERT;
    ssl.ciphers = XQC_TLS_CIPHERS;
    ssl.groups = XQC_TLS_GROUPS;
    if (server && strcmp(g_sim.opt.scenario, "bigcert") == 0) {
        if (xqc_sim_big_cert(big_cert) != XQC_OK) {
            return NULL;
        }
        ssl.cert_file = big_cert;
    }

    if (xqc_engine_get_default_config(&config, type) != XQC_OK) {
        return NULL;
    }
    config.cfg_log_level
        = g_sim.opt.verbose > 1 ? XQC_LOG_DEBUG : XQC_LOG_FATAL;

    engine
        = xqc_engine_create(type, &config, &ssl, &cb, &tcbs, &g_sim.end[side]);
    if (ssl.cert_file == big_cert) {
        unlink(big_cert);
    }
    if (engine == NULL) {
        return NULL;
    }

    memset(&ap, 0, sizeof(ap));
    ap.conn_cbs.conn_create_notify = xqc_sim_conn_create;
    ap.conn_cbs.conn_close_notify = xqc_sim_conn_close;
    ap.dgram_cbs.datagram_read_notify = xqc_sim_dgram_read;
    ap.dgram_cbs.datagram_write_notify = xqc_sim_dgram_write;
    ap.stream_cbs.stream_create_notify = xqc_sim_stream_create;
    ap.stream_cbs.stream_close_notify = xqc_sim_stream_close;
    ap.stream_cbs.stream_read_notify = xqc_sim_stream_read;
    ap.stream_cbs.stream_write_notify = xqc_sim_stream_write;
    if (xqc_engine_register_alpn(engine, XQC_SIM_ALPN, strlen(XQC_SIM_ALPN),
                                 &ap, NULL)
        != XQC_OK)
    {
        xqc_engine_destroy(engine);
        return NULL;
    }
    return engine;
}

/* the settings that mqvpn runs with */
static void
xqc_sim_settings(xqc_conn_settings_t *settings)
{
    memset(settings, 0, sizeof(*settings));
    settings->proto_version = XQC_VERSION_V1;
    settings->enable_multipath = 1;
    settings->mp_ping_on = 1;
    settings->ping_on = 1;
    settings->pacing_on = 1;
    settings->max_datagram_frame_size = 65535;
    settings->init_idle_time_out = 10000;
    settings->idle_time_out = 120000;
    settings->max_stream_unsent_packets = 1024;
    settings->max_dgram_unsent_packets = 256;
    settings->path_send_ahead_ms = 5;
    settings->so_sndbuf = 8 * 1024 * 1024;
    settings->sndq_packets_used_max = 16384;
    settings->max_path_id_grant_max_value = XQC_SIM_PATH_MAX - 1;
#ifdef XQC_ENABLE_BBR2
    settings->cong_ctrl_callback = xqc_bbr2_cb;
    settings->cc_params.cc_optimization_flags
        = XQC_BBR2_FLAG_RTTVAR_COMPENSATION | XQC_BBR2_FLAG_FAST_CONVERGENCE;
#else
    settings->cong_ctrl_callback = xqc_bbr_cb;
#endif
    if (xqc_sim_is_bbr()) {
        settings->cong_ctrl_callback = xqc_bbr_cb;
        settings->cc_params.cc_optimization_flags
            = XQC_BBR_FLAG_RTTVAR_COMPENSATION;
    }
    if (strcmp(g_sim.opt.scenario, "mtu") == 0) {
        settings->enable_pmtud = 3;
        settings->max_pkt_out_size = 1300;
        settings->probing_pkt_out_size = 1436;
    }

    if (strcmp(g_sim.opt.scenario, "amplify") == 0) {
        settings->anti_amplification_limit = 10;
    }
    if (strcmp(g_sim.opt.scenario, "handshake") == 0) {
        /* or the loss alone can end the handshake */
        settings->init_idle_time_out = 60000;
    }

    if (strcmp(g_sim.opt.scenario, "blackout") == 0) {
        settings->mp_ack_on_any_path = 1;
    }

    settings->scheduler_callback = *g_sim.opt.sched->cb;
#if defined(XQC_ENABLE_FEC) && defined(XQC_ENABLE_XOR)
    if (g_sim.opt.sched->fec) {
        settings->enable_encode_fec = 1;
        settings->enable_decode_fec = 1;
        settings->fec_params.fec_encoder_schemes_num = 1;
        settings->fec_params.fec_encoder_schemes[0] = XQC_XOR_CODE;
        settings->fec_params.fec_decoder_schemes_num = 1;
        settings->fec_params.fec_decoder_schemes[0] = XQC_XOR_CODE;
        settings->fec_params.fec_code_rate = 0.1f;
        settings->fec_params.fec_max_symbol_num_per_block = 3;
        settings->fec_params.fec_mp_mode = XQC_FEC_MP_USE_STB;
    }
#endif
}

xqc_int_t
xqc_sim_host_open(void)
{
    xqc_sim_end_t        *client = &g_sim.end[XQC_SIM_CLIENT];
    xqc_sim_end_t        *server = &g_sim.end[XQC_SIM_SERVER];
    xqc_conn_settings_t   settings;
    xqc_conn_ssl_config_t conn_ssl;
    struct sockaddr_in    addr;
    const xqc_cid_t      *cid;

    client->wake = server->wake = XQC_SIM_NEVER;
    client->engine = xqc_sim_engine(XQC_SIM_CLIENT);
    server->engine = xqc_sim_engine(XQC_SIM_SERVER);
    if (client->engine == NULL || server->engine == NULL) {
        fprintf(stderr, "xqc_sim: no engine; server.key and server.crt "
                        "must be in the current directory\n");
        return -XQC_ERROR;
    }

    xqc_sim_settings(&settings);
    xqc_server_set_conn_settings(server->engine, &settings);

    memset(&conn_ssl, 0, sizeof(conn_ssl));
    xqc_sim_addr(&addr, 0, XQC_SIM_SERVER);
    cid = xqc_connect(client->engine, &settings, NULL, 0, "", 0, &conn_ssl,
                      (struct sockaddr *)&addr, sizeof(addr), XQC_SIM_ALPN,
                      NULL);
    if (cid == NULL) {
        return -XQC_ERROR;
    }

    client->cid = *cid;
    client->conn = xqc_engine_conns_hash_find(client->engine, cid, 's');
    return client->conn != NULL ? XQC_OK : -XQC_ERROR;
}

void
xqc_sim_host_close(void)
{
    int side;

    for (side = 0; side < XQC_SIM_END_N; side++) {
        if (g_sim.end[side].engine != NULL) {
            xqc_engine_destroy(g_sim.end[side].engine);
        }
    }
    xqc_sim_net_clear();
}

xqc_int_t
xqc_sim_host_create_path(int link)
{
    xqc_sim_end_t *client = &g_sim.end[XQC_SIM_CLIENT];
    uint64_t       path_id;

    g_sim.new_path_link = link;
    return xqc_conn_create_path(client->engine, &client->cid, &path_id,
                                link == 1 && g_sim.opt.sched->standby);
}

static xqc_bool_t
xqc_sim_dgram_send(xqc_sim_side_t side, size_t len)
{
    static unsigned char data[XQC_CONN_MAX_UDP_PAYLOAD_SIZE];
    xqc_sim_end_t       *end = &g_sim.end[side];
    uint64_t             id;

    if (end->conn == NULL || end->conn->conn_state != XQC_CONN_STATE_ESTABED) {
        return XQC_FALSE;
    }

    if (end->dgram_start == 0) {
        end->dgram_start = g_sim.now;
    }

    /* four flows, for the schedulers that keep a flow on its path */
    xqc_conn_set_dgram_flow_hash(end->conn, 1 + xqc_sim_random() % 4);
    if (xqc_datagram_send(end->conn, data, len, &id, XQC_DATA_QOS_HIGH)
        != XQC_OK)
    {
        return XQC_FALSE;
    }
    end->dgram_sent++;
    return XQC_TRUE;
}

void
xqc_sim_host_send_dgram(xqc_sim_side_t side, size_t len)
{
    xqc_sim_dgram_send(side, len);
    xqc_sim_check(side);
}

/* inner packets of 1100 bytes, as a tunnel writes them, until one is refused */
void
xqc_sim_host_fill_dgram(xqc_sim_side_t side, xqc_bool_t check)
{
    while (xqc_sim_dgram_send(side, 1100)) {
    }
    if (check) {
        xqc_sim_check(side);
    }
}

void
xqc_sim_host_send_stream(xqc_sim_side_t side, size_t len)
{
    xqc_sim_end_t *end = &g_sim.end[side];

    if (end->conn == NULL || end->conn->conn_state != XQC_CONN_STATE_ESTABED) {
        return;
    }

    if (end->stream == NULL && end->stream_sent == 0) {
        end->stream = xqc_stream_create_with_direction(end->conn,
                                                       XQC_STREAM_BIDI, NULL);
    }

    if (end->stream != NULL) {
        end->stream_todo += len;
        xqc_sim_stream_push(end);
        xqc_sim_check(side);
    }
}

static void
xqc_sim_deliver(xqc_sim_dgram_t *d)
{
    xqc_sim_end_t     *end = &g_sim.end[d->to];
    struct sockaddr_in local, peer;

    xqc_sim_addr(&local, d->path_id, d->to);
    xqc_sim_addr(&peer, d->path_id, !d->to);
    if (d->to == XQC_SIM_SERVER) {
        g_sim.addr[d->path_id].recv += d->len;
        g_sim.addr[d->path_id].validated |= d->validates;

    } else {
        g_sim.addr[d->path_id].answered = XQC_TRUE;
    }

    xqc_engine_packet_process(
        end->engine, d->buf, d->len, (struct sockaddr *)&local, sizeof(local),
        (struct sockaddr *)&peer, sizeof(peer), g_sim.now, NULL);
    xqc_engine_finish_recv(end->engine);
    xqc_sim_check(d->to);
}

/* run both ends until the clock reads until */
void
xqc_sim_host_run(xqc_usec_t until)
{
    xqc_sim_dgram_t *d;
    xqc_usec_t       next;
    int              side;

    for (;;) {
        next = xqc_min(xqc_sim_net_next(),
                       xqc_min(g_sim.end[XQC_SIM_CLIENT].wake,
                               g_sim.end[XQC_SIM_SERVER].wake));
        if (next > until) {
            break;
        }

        g_sim.now = xqc_max(g_sim.now, next);
        xqc_test_clock_set(g_sim.now);
        while ((d = xqc_sim_net_recv()) != NULL) {
            xqc_sim_deliver(d);
            free(d);
        }

        for (side = 0; side < XQC_SIM_END_N; side++) {
            if (g_sim.end[side].wake <= g_sim.now) {
                g_sim.end[side].wake = XQC_SIM_NEVER;
                xqc_engine_main_logic(g_sim.end[side].engine);
                xqc_sim_check(side);
            }
        }
    }

    g_sim.now = xqc_max(g_sim.now, until);
    xqc_test_clock_set(g_sim.now);
}
