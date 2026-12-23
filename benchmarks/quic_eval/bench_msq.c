/*
 * bench_msq.c - minimal msquic benchmark peer used for the uvpp QUIC stack
 * evaluation (msquic / xquic / tquic under identical conditions).
 *
 *   bench_msq server <port> <cert.pem> <key.pem> <resp_bytes> [--plaintext]
 *       Accepts connections on 0.0.0.0:<port>, ALPN "uvpp-qbench".
 *       For every peer-initiated bidirectional stream: consumes the request
 *       bytes, then sends <resp_bytes> bytes (0x5a filled) and a graceful FIN.
 *       --plaintext: negotiate draft-ietf-quic-disable-1rtt-encryption
 *       (QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION); handshake stays encrypted.
 *
 *   bench_msq client download <host> <port> <resp_bytes> [--plaintext]
 *       One connection, one stream: sends 1 request byte + FIN, waits for
 *       <resp_bytes> + peer FIN.  Prints handshake time, total time, goodput
 *       and msquic connection statistics (QUIC_STATISTICS_V2).
 *
 *   bench_msq client seq <host> <port> <count> <resp_bytes> [--plaintext]
 *       One connection, <count> sequential request/response exchanges, one
 *       fresh stream per request (pipelining = 1).  Prints per-request
 *       latency min/avg/p50/p95/p99/max.
 *
 * Built against msquic v2.3.6 (the newest prebuilt Linux x64 release that
 * runs on this glibc 2.35 host; v2.4.7 prebuilt needs glibc 2.38).
 */
#define _GNU_SOURCE
#include <msquic.h>

#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const QUIC_API_TABLE* MsQuic;
static HQUIC Registration;
static HQUIC Configuration;
static BOOLEAN g_plaintext = FALSE;

static const char ALPN_STR[] = "uvpp-qbench";
#define ALPN_LEN ((uint32_t)(sizeof(ALPN_STR) - 1))

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmp_u64(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static void print_status(const char* what, QUIC_STATUS st) {
    fprintf(stderr, "msq: %s failed, status=0x%x\n", what, (unsigned)st);
}

static int setup_registration(const char* appname) {
    QUIC_REGISTRATION_CONFIG cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.AppName = appname;
    cfg.ExecutionProfile = QUIC_EXECUTION_PROFILE_LOW_LATENCY;
    QUIC_STATUS st = MsQuic->RegistrationOpen(&cfg, &Registration);
    if (QUIC_FAILED(st)) {
        print_status("RegistrationOpen", st);
        return -1;
    }
    return 0;
}

static int setup_server_config(const char* cert, const char* key, QUIC_SETTINGS* settings) {
    QUIC_BUFFER alpn;
    alpn.Buffer = (uint8_t*)ALPN_STR;
    alpn.Length = ALPN_LEN;
    QUIC_STATUS st = MsQuic->ConfigurationOpen(Registration, &alpn, 1, settings,
                                               sizeof(*settings), NULL, &Configuration);
    if (QUIC_FAILED(st)) {
        print_status("ConfigurationOpen(server)", st);
        return -1;
    }
    QUIC_CERTIFICATE_FILE files;
    files.CertificateFile = cert;
    files.PrivateKeyFile = key;
    QUIC_CREDENTIAL_CONFIG cred;
    memset(&cred, 0, sizeof(cred));
    cred.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    cred.Flags = QUIC_CREDENTIAL_FLAG_NONE;
    cred.CertificateFile = &files;
    st = MsQuic->ConfigurationLoadCredential(Configuration, &cred);
    if (QUIC_FAILED(st)) {
        print_status("ConfigurationLoadCredential(server)", st);
        return -1;
    }
    return 0;
}

static int setup_client_config(QUIC_SETTINGS* settings) {
    QUIC_BUFFER alpn;
    alpn.Buffer = (uint8_t*)ALPN_STR;
    alpn.Length = ALPN_LEN;
    QUIC_STATUS st = MsQuic->ConfigurationOpen(Registration, &alpn, 1, settings,
                                               sizeof(*settings), NULL, &Configuration);
    if (QUIC_FAILED(st)) {
        print_status("ConfigurationOpen(client)", st);
        return -1;
    }
    QUIC_CREDENTIAL_CONFIG cred;
    memset(&cred, 0, sizeof(cred));
    cred.Type = QUIC_CREDENTIAL_TYPE_NONE;
    cred.Flags = QUIC_CREDENTIAL_FLAG_CLIENT | QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    st = MsQuic->ConfigurationLoadCredential(Configuration, &cred);
    if (QUIC_FAILED(st)) {
        print_status("ConfigurationLoadCredential(client)", st);
        return -1;
    }
    return 0;
}

static void base_settings(QUIC_SETTINGS* s) {
    memset(s, 0, sizeof(*s));
    s->IsSet.IdleTimeoutMs = 1;
    s->IdleTimeoutMs = 30000;
    s->IsSet.HandshakeIdleTimeoutMs = 1;
    s->HandshakeIdleTimeoutMs = 10000;
    s->IsSet.PeerBidiStreamCount = 1;
    s->PeerBidiStreamCount = 64;
    s->IsSet.PeerUnidiStreamCount = 1;
    s->PeerUnidiStreamCount = 16;
    s->IsSet.SendBufferingEnabled = 1;
    s->SendBufferingEnabled = 1;
}

/* ------------------------------------------------------------------ */
/* server                                                             */
/* ------------------------------------------------------------------ */

typedef struct ServerCtx {
    uint64_t resp_bytes;
    uint8_t* payload; /* resp_bytes of 0x5a */
} ServerCtx;

typedef struct ServerStreamCtx {
    ServerCtx* server;
    HQUIC stream;
    int responded;
    QUIC_BUFFER* bufs; /* descriptors for the whole response (heap, kept alive) */
    uint32_t nbufs;
} ServerStreamCtx;

static QUIC_STATUS server_stream_cb(HQUIC Stream, void* Context, QUIC_STREAM_EVENT* Event);

static void server_start_response(ServerStreamCtx* sc) {
    HQUIC Stream = sc->stream;
    uint64_t total = sc->server->resp_bytes;
    sc->responded = 1;
    if (total == 0) {
        MsQuic->StreamShutdown(Stream, QUIC_STREAM_SHUTDOWN_FLAG_GRACEFUL, 0);
        return;
    }
    uint32_t n = (uint32_t)((total + 32767) / 32768);
    sc->bufs = (QUIC_BUFFER*)calloc(n, sizeof(QUIC_BUFFER));
    if (sc->bufs == NULL) return;
    sc->nbufs = n;
    uint64_t off = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t chunk = (uint32_t)((total - off) > 32768 ? 32768 : (total - off));
        sc->bufs[i].Buffer = sc->server->payload + off;
        sc->bufs[i].Length = chunk;
        off += chunk;
    }
    for (uint32_t i = 0; i < n; i++) {
        QUIC_SEND_FLAGS flags = (i + 1 == n) ? QUIC_SEND_FLAG_FIN : QUIC_SEND_FLAG_NONE;
        QUIC_STATUS st = MsQuic->StreamSend(Stream, &sc->bufs[i], 1, flags, sc);
        if (QUIC_FAILED(st)) {
            fprintf(stderr, "msq server: StreamSend failed 0x%x at chunk %u\n", (unsigned)st, i);
            break;
        }
    }
}

static QUIC_STATUS server_conn_cb(HQUIC Connection, void* Context, QUIC_CONNECTION_EVENT* Event) {
    ServerCtx* ctx = (ServerCtx*)Context;
    switch (Event->Type) {
    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        ServerStreamCtx* sc = (ServerStreamCtx*)calloc(1, sizeof(*sc));
        if (sc == NULL) {
            MsQuic->StreamShutdown(Event->PEER_STREAM_STARTED.Stream,
                                   QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 1);
            break;
        }
        sc->server = ctx;
        sc->stream = Event->PEER_STREAM_STARTED.Stream;
        MsQuic->SetCallbackHandler(sc->stream, (void*)server_stream_cb, sc);
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        MsQuic->ConnectionClose(Connection);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

static QUIC_STATUS server_stream_cb(HQUIC Stream, void* Context, QUIC_STREAM_EVENT* Event) {
    ServerStreamCtx* sc = (ServerStreamCtx*)Context;
    switch (Event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE:
        /* request bytes are consumed by returning without pending; start the
         * response on first data */
        if (!sc->responded) server_start_response(sc);
        return QUIC_STATUS_SUCCESS;
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        if (!sc->responded) server_start_response(sc);
        return QUIC_STATUS_SUCCESS;
    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        MsQuic->StreamClose(Stream);
        free(sc->bufs);
        free(sc);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

static QUIC_STATUS server_listener_cb(HQUIC Listener, void* Context, QUIC_LISTENER_EVENT* Event) {
    (void)Listener;
    if (Event->Type == QUIC_LISTENER_EVENT_NEW_CONNECTION) {
        HQUIC conn = Event->NEW_CONNECTION.Connection;
        MsQuic->SetCallbackHandler(conn, (void*)server_conn_cb, Context);
        if (g_plaintext) {
            BOOLEAN on = TRUE;
            QUIC_STATUS ps = MsQuic->SetParam(conn, QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION,
                                              sizeof(on), &on);
            if (QUIC_FAILED(ps)) print_status("SetParam(DISABLE_1RTT_ENCRYPTION)", ps);
        }
        QUIC_STATUS st = MsQuic->ConnectionSetConfiguration(conn, Configuration);
        if (QUIC_FAILED(st)) {
            fprintf(stderr, "msq server: ConnectionSetConfiguration failed 0x%x\n", (unsigned)st);
        }
    }
    return QUIC_STATUS_SUCCESS;
}

static volatile sig_atomic_t g_server_stop = 0;
static void on_sig(int sig) {
    (void)sig;
    g_server_stop = 1;
}

static int run_server(int port, const char* cert, const char* key, uint64_t resp_bytes) {
    ServerCtx sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.resp_bytes = resp_bytes;
    if (resp_bytes > 0) {
        sctx.payload = (uint8_t*)malloc((size_t)resp_bytes);
        if (sctx.payload == NULL) return 1;
        memset(sctx.payload, 0x5a, (size_t)resp_bytes);
    }

    if (setup_registration("uvpp-qbench-server") != 0) return 1;
    QUIC_SETTINGS settings;
    base_settings(&settings);
    if (setup_server_config(cert, key, &settings) != 0) return 1;

    HQUIC listener = NULL;
    QUIC_STATUS st = MsQuic->ListenerOpen(Registration, server_listener_cb, &sctx, &listener);
    if (QUIC_FAILED(st)) {
        print_status("ListenerOpen", st);
        return 1;
    }
    QUIC_ADDR addr;
    memset(&addr, 0, sizeof(addr));
    QuicAddrSetFamily(&addr, QUIC_ADDRESS_FAMILY_INET);
    QuicAddrSetPort(&addr, (uint16_t)port);
    QUIC_BUFFER alpn_buf;
    alpn_buf.Buffer = (uint8_t*)ALPN_STR;
    alpn_buf.Length = ALPN_LEN;
    st = MsQuic->ListenerStart(listener, &alpn_buf, 1, &addr);
    if (QUIC_FAILED(st)) {
        print_status("ListenerStart", st);
        return 1;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    fprintf(stderr, "msq server: listening on 0.0.0.0:%d alpn=%s resp_bytes=%" PRIu64 " plaintext=%d\n",
            port, ALPN_STR, resp_bytes, (int)g_plaintext);
    fflush(stderr);

    while (!g_server_stop) {
        usleep(50000);
    }
    MsQuic->ListenerClose(listener);
    MsQuic->ConfigurationClose(Configuration);
    MsQuic->RegistrationClose(Registration);
    free(sctx.payload);
    return 0;
}

/* ------------------------------------------------------------------ */
/* client                                                             */
/* ------------------------------------------------------------------ */

typedef struct ClientCtx {
    volatile int connected;
    volatile int shutdown;
    uint64_t t_start;
    uint64_t t_connected;
    QUIC_STATUS transport_status;
    QUIC_UINT62 transport_error;
    int plaintext_negotiated;
} ClientCtx;

static QUIC_STATUS client_conn_cb(HQUIC Connection, void* Context, QUIC_CONNECTION_EVENT* Event) {
    ClientCtx* ctx = (ClientCtx*)Context;
    switch (Event->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED: {
        ctx->t_connected = now_ns();
        ctx->connected = 1;
        if (g_plaintext) {
            BOOLEAN val = FALSE;
            uint32_t sz = sizeof(val);
            if (QUIC_SUCCEEDED(MsQuic->GetParam(Connection, QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION,
                                                &sz, &val))) {
                ctx->plaintext_negotiated = val ? 1 : 0;
            }
        }
        break;
    }
    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        ctx->transport_status = Event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status;
        ctx->transport_error = Event->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode;
        break;
    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        ctx->shutdown = 1;
        MsQuic->ConnectionClose(Connection);
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

typedef struct ClientStreamCtx {
    ClientCtx* cc;
    uint64_t t0;
    uint64_t recv_bytes;
    uint64_t want;
    volatile int done;
    uint64_t t_done;
    int fin;
} ClientStreamCtx;

static QUIC_STATUS client_stream_cb(HQUIC Stream, void* Context, QUIC_STREAM_EVENT* Event) {
    ClientStreamCtx* sc = (ClientStreamCtx*)Context;
    (void)Stream;
    switch (Event->Type) {
    case QUIC_STREAM_EVENT_RECEIVE: {
        sc->recv_bytes += Event->RECEIVE.TotalBufferLength;
        if ((Event->RECEIVE.Flags & QUIC_RECEIVE_FLAG_FIN) != 0) sc->fin = 1;
        if (!sc->done && sc->recv_bytes >= sc->want) {
            sc->t_done = now_ns();
            sc->done = 1;
        }
        return QUIC_STATUS_SUCCESS;
    }
    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        sc->fin = 1;
        if (!sc->done) {
            sc->t_done = now_ns();
            sc->done = 1;
        }
        break;
    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        if (!sc->done) {
            sc->t_done = now_ns();
            sc->done = 1;
        }
        break;
    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

static int open_stream(HQUIC conn, ClientCtx* cc, ClientStreamCtx* sc, HQUIC* out_stream) {
    memset(sc, 0, sizeof(*sc));
    sc->cc = cc;
    QUIC_STATUS st = MsQuic->StreamOpen(conn, QUIC_STREAM_OPEN_FLAG_NONE, client_stream_cb, sc, out_stream);
    if (QUIC_FAILED(st)) {
        print_status("StreamOpen", st);
        return -1;
    }
    st = MsQuic->StreamStart(*out_stream, QUIC_STREAM_START_FLAG_IMMEDIATE);
    if (QUIC_FAILED(st)) {
        print_status("StreamStart", st);
        return -1;
    }
    return 0;
}

static int run_client(const char* mode, const char* host, int port, uint64_t a, uint64_t b) {
    ClientCtx cc;
    memset(&cc, 0, sizeof(cc));
    if (setup_registration("uvpp-qbench-client") != 0) return 1;
    QUIC_SETTINGS settings;
    base_settings(&settings);
    if (setup_client_config(&settings) != 0) return 1;

    HQUIC conn = NULL;
    QUIC_STATUS st = MsQuic->ConnectionOpen(Registration, client_conn_cb, &cc, &conn);
    if (QUIC_FAILED(st)) {
        print_status("ConnectionOpen", st);
        return 1;
    }
    if (g_plaintext) {
        BOOLEAN on = TRUE;
        st = MsQuic->SetParam(conn, QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION, sizeof(on), &on);
        if (QUIC_FAILED(st)) print_status("SetParam(DISABLE_1RTT_ENCRYPTION)", st);
    }
    cc.t_start = now_ns();
    st = MsQuic->ConnectionStart(conn, Configuration, QUIC_ADDRESS_FAMILY_INET, host, (uint16_t)port);
    if (QUIC_FAILED(st)) {
        print_status("ConnectionStart", st);
        return 1;
    }

    uint64_t wait_start = now_ns();
    while (!cc.connected && !cc.shutdown) {
        usleep(200);
        if (now_ns() - wait_start > 20000000000ull) {
            fprintf(stderr, "msq client: connect timeout\n");
            return 2;
        }
    }
    if (!cc.connected) {
        fprintf(stderr, "msq client: connection failed status=0x%x err=%" PRIu64 "\n",
                (unsigned)cc.transport_status, (uint64_t)cc.transport_error);
        return 2;
    }
    double hs_ms = (double)(cc.t_connected - cc.t_start) / 1e6;
    if (strcmp(mode, "download") == 0) {
        uint64_t resp_bytes = a;
        ClientStreamCtx sc;
        HQUIC stream = NULL;
        if (open_stream(conn, &cc, &sc, &stream) != 0) return 1;
        sc.want = resp_bytes;
        uint8_t req[1] = {0x51};
        QUIC_BUFFER rbuf;
        rbuf.Buffer = req;
        rbuf.Length = 1;
        uint64_t t_req = now_ns();
        st = MsQuic->StreamSend(stream, &rbuf, 1, QUIC_SEND_FLAG_FIN, NULL);
        if (QUIC_FAILED(st)) {
            print_status("StreamSend", st);
            return 1;
        }
        uint64_t end_wait = now_ns();
        while (!sc.done) {
            usleep(100);
            if (now_ns() - end_wait > 120000000000ull) {
                fprintf(stderr, "msq client: download timeout, recv=%" PRIu64 "\n", sc.recv_bytes);
                return 3;
            }
        }
        uint64_t t_done = sc.t_done;
        double total_ms = (double)(t_done - cc.t_start) / 1e6;
        double xfer_ms = (double)(t_done - t_req) / 1e6;
        double mbps = xfer_ms > 0 ? (double)sc.recv_bytes * 8.0 / (xfer_ms / 1000.0) / 1e6 : 0.0;
        QUIC_STATISTICS_V2 stats;
        uint32_t sz = sizeof(stats);
        memset(&stats, 0, sizeof(stats));
        MsQuic->GetParam(conn, QUIC_PARAM_CONN_STATISTICS_V2, &sz, &stats);
        printf("RESULT msquic mode=download bytes=%" PRIu64 " plaintext=%d hs_ms=%.3f total_ms=%.3f "
               "xfer_ms=%.3f mbps=%.2f rtt_us=%u min_rtt_us=%u max_rtt_us=%u send_pkts=%" PRIu64
               " recv_pkts=%" PRIu64 " suspected_lost=%" PRIu64 " spurious_lost=%" PRIu64
               " send_bytes=%" PRIu64 " recv_bytes=%" PRIu64 " cwin=%u mtu=%u\n",
               sc.recv_bytes, cc.plaintext_negotiated, hs_ms, total_ms, xfer_ms, mbps, stats.Rtt,
               stats.MinRtt, stats.MaxRtt, stats.SendTotalPackets, stats.RecvTotalPackets,
               stats.SendSuspectedLostPackets, stats.SendSpuriousLostPackets, stats.SendTotalBytes,
               stats.RecvTotalBytes, stats.SendCongestionWindow, (unsigned)stats.SendPathMtu);
        fflush(stdout);
        _exit(0);
    } else if (strcmp(mode, "seq") == 0) {
        uint64_t count = a;
        uint64_t resp_bytes = b;
        uint64_t* lat = (uint64_t*)malloc((size_t)count * sizeof(uint64_t));
        if (lat == NULL) return 1;
        uint64_t t_first = 0, t_last = 0;
        for (uint64_t i = 0; i < count; i++) {
            ClientStreamCtx sc;
            HQUIC stream = NULL;
            if (open_stream(conn, &cc, &sc, &stream) != 0) return 1;
            sc.want = resp_bytes > 0 ? resp_bytes : 1;
            uint8_t req[1] = {0x51};
            QUIC_BUFFER rbuf;
            rbuf.Buffer = req;
            rbuf.Length = 1;
            uint64_t t0 = now_ns();
            st = MsQuic->StreamSend(stream, &rbuf, 1, QUIC_SEND_FLAG_FIN, NULL);
            if (QUIC_FAILED(st)) {
                print_status("StreamSend(seq)", st);
                return 1;
            }
            uint64_t w = now_ns();
            while (!sc.done) {
                usleep(50);
                if (now_ns() - w > 30000000000ull) {
                    fprintf(stderr, "msq client: seq timeout at %" PRIu64 "\n", i);
                    return 3;
                }
            }
            lat[i] = sc.t_done - t0;
            if (i == 0) t_first = t0;
            t_last = sc.t_done;
            MsQuic->StreamClose(stream);
        }
        qsort(lat, (size_t)count, sizeof(uint64_t), cmp_u64);
        double sum = 0;
        for (uint64_t i = 0; i < count; i++) sum += (double)lat[i];
        double avg_us = sum / (double)count / 1000.0;
        double total_ms = (double)(t_last - t_first) / 1e6;
        printf("RESULT msquic mode=seq count=%" PRIu64 " resp_bytes=%" PRIu64 " plaintext=%d hs_ms=%.3f "
               "total_ms=%.3f lat_us(min/avg/p50/p95/p99/max)=%.1f/%.1f/%.1f/%.1f/%.1f/%.1f\n",
               count, resp_bytes, cc.plaintext_negotiated, hs_ms, total_ms, (double)lat[0] / 1000.0,
               avg_us, (double)lat[count / 2] / 1000.0,
               (double)lat[(uint64_t)((double)(count - 1) * 0.95)] / 1000.0,
               (double)lat[(uint64_t)((double)(count - 1) * 0.99)] / 1000.0,
               (double)lat[count - 1] / 1000.0);
        fflush(stdout);
        free(lat);
        _exit(0);
    }
    fprintf(stderr, "unknown client mode %s\n", mode);
    return 1;
}

int main(int argc, char** argv) {
    /* scan for the optional --plaintext switch */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--plaintext") == 0) g_plaintext = TRUE;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s server <port> <cert> <key> <resp_bytes> [--plaintext]\n"
                        "       %s client download <host> <port> <resp_bytes> [--plaintext]\n"
                        "       %s client seq <host> <port> <count> <resp_bytes> [--plaintext]\n",
                argv[0], argv[0], argv[0]);
        return 1;
    }
    QUIC_STATUS st = MsQuicOpen2(&MsQuic);
    if (QUIC_FAILED(st) || MsQuic == NULL) {
        fprintf(stderr, "MsQuicOpen2 failed 0x%x\n", (unsigned)st);
        return 1;
    }
    int rc = 1;
    if (strcmp(argv[1], "server") == 0 && argc >= 6) {
        rc = run_server(atoi(argv[2]), argv[3], argv[4], strtoull(argv[5], NULL, 10));
    } else if (strcmp(argv[1], "client") == 0) {
        if (strcmp(argv[2], "download") == 0 && argc >= 6) {
            rc = run_client("download", argv[3], atoi(argv[4]), strtoull(argv[5], NULL, 10), 0);
        } else if (strcmp(argv[2], "seq") == 0 && argc >= 7) {
            rc = run_client("seq", argv[3], atoi(argv[4]), strtoull(argv[5], NULL, 10),
                            strtoull(argv[6], NULL, 10));
        }
    }
    MsQuicClose(MsQuic);
    return rc;
}