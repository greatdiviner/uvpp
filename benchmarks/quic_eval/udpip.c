/*
 * udpip.c - tiny userspace UDP impairment proxy used for the uvpp QUIC stack
 * evaluation (msquic / xquic / tquic on one box, identical network conditions).
 *
 *   udpip <listen_port> <server_port> [--delay-ms D] [--jitter-ms J] [--loss P]
 *         [--bw-mbps B] [--queue Q] [--seed S] [--label L]
 *
 * Topology:
 *   client -> 127.0.0.1:<listen_port>  [socket A]
 *   proxy  -> 127.0.0.1:<server_port>  [socket B, ephemeral source port]
 *   server replies to socket B -> forwarded back to the (single) client.
 *
 * Impairment (applied independently to each direction):
 *   - loss   : Bernoulli drop at arrival
 *   - bw     : single FIFO bottleneck, serialization = len*8 / bw, tail-drop
 *              when more than Q packets are outstanding
 *   - delay  : fixed one-way propagation delay
 *   - jitter : extra uniform [0, J] one-way delay
 *
 * A SIGINT/SIGTERM prints a SUMMARY line on stderr.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define MAX_PKT 65536

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_state;
static uint64_t xrand(void) {
    uint64_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rng_state = x;
    return x;
}
static double rand01(void) { return (double)(xrand() >> 11) * (1.0 / 9007199254740992.0); }

typedef struct Pkt {
    uint64_t due;
    uint32_t len;
    uint8_t* data;
} Pkt;

typedef struct Dir {
    Pkt* heap;      /* binary min-heap on due */
    size_t count, cap;
    uint64_t next_free_ns;
    int out_sock;
    struct sockaddr_in dst;
    uint64_t rx_pkts, rx_bytes, drop_pkts, tx_pkts, tx_bytes;
    uint64_t delay_ns, jitter_ns;
    double loss;
    double bw_bps;
    size_t queue;
} Dir;

static void heap_push(Dir* d, Pkt p) {
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 1024;
        d->heap = (Pkt*)realloc(d->heap, d->cap * sizeof(Pkt));
        if (!d->heap) { perror("realloc"); exit(1); }
    }
    size_t i = d->count++;
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (d->heap[parent].due <= p.due) break;
        d->heap[i] = d->heap[parent];
        i = parent;
    }
    d->heap[i] = p;
}

static Pkt heap_pop(Dir* d) {
    Pkt top = d->heap[0];
    Pkt last = d->heap[--d->count];
    if (d->count > 0) {
        size_t i = 0;
        for (;;) {
            size_t l = 2 * i + 1, r = l + 1, m = i;
            if (l < d->count && d->heap[l].due < d->heap[m].due) m = l;
            if (r < d->count && d->heap[r].due < d->heap[m].due) m = r;
            if (m == i) break;
            d->heap[i] = d->heap[m];
            i = m;
        }
        d->heap[i] = last;
    }
    return top;
}

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static Dir g_dirs[2];

static void enqueue(Dir* d, const uint8_t* data, uint32_t len, uint64_t t) {
    d->rx_pkts++;
    d->rx_bytes += len;
    if (d->loss > 0 && rand01() < d->loss) {
        d->drop_pkts++;
        return;
    }
    uint64_t tx_end = t;
    if (d->bw_bps > 0) {
        uint64_t start = t > d->next_free_ns ? t : d->next_free_ns;
        uint64_t ser = (uint64_t)((double)len * 8.0 / d->bw_bps * 1e9);
        tx_end = start + ser;
        d->next_free_ns = tx_end;
    }
    uint64_t jitter = d->jitter_ns ? (uint64_t)(rand01() * (double)d->jitter_ns) : 0;
    uint64_t due = tx_end + d->delay_ns + jitter;
    if (d->bw_bps > 0 && d->count >= d->queue) {
        d->drop_pkts++; /* tail drop */
        return;
    }
    Pkt p;
    p.due = due;
    p.len = len;
    p.data = (uint8_t*)malloc(len ? len : 1);
    if (!p.data) { perror("malloc"); exit(1); }
    memcpy(p.data, data, len);
    heap_push(d, p);
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <listen_port> <server_port> [--delay-ms D] [--jitter-ms J] "
                        "[--loss P] [--bw-mbps B] [--queue Q] [--seed S] [--label L]\n", argv[0]);
        return 1;
    }
    int listen_port = atoi(argv[1]);
    int server_port = atoi(argv[2]);
    double delay_ms = 0, jitter_ms = 0, loss = 0, bw_mbps = 0;
    size_t queue = 1024;
    uint64_t seed = 88172645463325252ull;
    const char* label = "run";
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--delay-ms")) delay_ms = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--jitter-ms")) jitter_ms = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--loss")) loss = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--bw-mbps")) bw_mbps = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--queue")) queue = (size_t)atoll(argv[i + 1]);
        else if (!strcmp(argv[i], "--seed")) seed = strtoull(argv[i + 1], NULL, 10);
        else if (!strcmp(argv[i], "--label")) label = argv[i + 1];
    }
    rng_state = seed ? seed : 1;

    int sk_a = socket(AF_INET, SOCK_DGRAM, 0);
    int sk_b = socket(AF_INET, SOCK_DGRAM, 0);
    if (sk_a < 0 || sk_b < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(sk_a, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int rcvbuf = 8 * 1024 * 1024, sndbuf = 8 * 1024 * 1024;
    setsockopt(sk_a, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(sk_b, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(sk_a, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    setsockopt(sk_b, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    struct sockaddr_in a_addr, b_dst;
    memset(&a_addr, 0, sizeof(a_addr));
    a_addr.sin_family = AF_INET;
    a_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a_addr.sin_port = htons((uint16_t)listen_port);
    if (bind(sk_a, (struct sockaddr*)&a_addr, sizeof(a_addr)) < 0) { perror("bind listen"); return 1; }

    memset(&b_dst, 0, sizeof(b_dst));
    b_dst.sin_family = AF_INET;
    b_dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    b_dst.sin_port = htons((uint16_t)server_port);

    memset(g_dirs, 0, sizeof(g_dirs));
    /* dir 0: client -> server */
    g_dirs[0].out_sock = sk_b;
    g_dirs[0].dst = b_dst;
    g_dirs[0].delay_ns = (uint64_t)(delay_ms * 1e6);
    g_dirs[0].jitter_ns = (uint64_t)(jitter_ms * 1e6);
    g_dirs[0].loss = loss;
    g_dirs[0].bw_bps = bw_mbps * 1e6;
    g_dirs[0].queue = queue;
    /* dir 1: server -> client */
    g_dirs[1].out_sock = sk_a;
    memset(&g_dirs[1].dst, 0, sizeof(struct sockaddr_in));
    g_dirs[1].delay_ns = (uint64_t)(delay_ms * 1e6);
    g_dirs[1].jitter_ns = (uint64_t)(jitter_ms * 1e6);
    g_dirs[1].loss = loss;
    g_dirs[1].bw_bps = bw_mbps * 1e6;
    g_dirs[1].queue = queue;

    set_nonblock(sk_a);
    set_nonblock(sk_b);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    int ep = epoll_create1(0);
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = sk_a; epoll_ctl(ep, EPOLL_CTL_ADD, sk_a, &ev);
    ev.data.fd = sk_b; epoll_ctl(ep, EPOLL_CTL_ADD, sk_b, &ev);
    ev.data.fd = tfd; epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    fprintf(stderr, "udpip[%s]: listen=%d server=%d delay=%.1fms jitter=%.1fms loss=%.4f bw=%.1fMbps q=%zu\n",
            label, listen_port, server_port, delay_ms, jitter_ms, loss, bw_mbps, queue);
    fflush(stderr);

    static uint8_t buf[MAX_PKT];
    int have_client = 0;
    int timer_armed = 0;
    uint64_t timer_at = 0;

    while (!g_stop) {
        int timeout_ms = 50;
        if (timer_armed) {
            uint64_t n = now_ns();
            if (timer_at <= n) timeout_ms = 0;
            else {
                uint64_t d = (timer_at - n + 999999) / 1000000;
                timeout_ms = d > 50 ? 50 : (int)d;
            }
        }
        struct epoll_event evs[8];
        int nr = epoll_wait(ep, evs, 8, timeout_ms);
        if (nr < 0 && errno != EINTR) break;

        for (int i = 0; i < nr; i++) {
            int fd = evs[i].data.fd;
            if (fd == tfd) {
                uint64_t v;
                while (read(tfd, &v, sizeof(v)) > 0) {}
                timer_armed = 0;
            } else if (fd == sk_a) {
                for (;;) {
                    struct sockaddr_in src;
                    socklen_t sl = sizeof(src);
                    ssize_t n = recvfrom(sk_a, buf, sizeof(buf), 0, (struct sockaddr*)&src, &sl);
                    if (n < 0) break;
                    g_dirs[1].dst = src; /* reply target */
                    have_client = 1;
                    enqueue(&g_dirs[0], buf, (uint32_t)n, now_ns());
                }
            } else if (fd == sk_b) {
                if (!have_client) {
                    /* server sending before client seen: drop */
                    for (;;) {
                        ssize_t n = recv(sk_b, buf, sizeof(buf), 0);
                        if (n < 0) break;
                    }
                } else {
                    for (;;) {
                        ssize_t n = recv(sk_b, buf, sizeof(buf), 0);
                        if (n < 0) break;
                        enqueue(&g_dirs[1], buf, (uint32_t)n, now_ns());
                    }
                }
            }
        }

        /* deliver everything that is due */
        uint64_t n = now_ns();
        for (int d = 0; d < 2; d++) {
            Dir* dir = &g_dirs[d];
            while (dir->count > 0 && dir->heap[0].due <= n) {
                Pkt p = heap_pop(dir);
                ssize_t s = sendto(dir->out_sock, p.data, p.len, 0, (struct sockaddr*)&dir->dst, sizeof(dir->dst));
                if (s >= 0) { dir->tx_pkts++; dir->tx_bytes += p.len; }
                else { dir->drop_pkts++; }
                free(p.data);
            }
        }
        /* re-arm timer for the earliest pending packet */
        uint64_t earliest = 0;
        int any = 0;
        for (int d = 0; d < 2; d++) {
            Dir* dir = &g_dirs[d];
            if (dir->count > 0) {
                if (!any || dir->heap[0].due < earliest) earliest = dir->heap[0].due;
                any = 1;
            }
        }
        if (any) {
            struct itimerspec its;
            memset(&its, 0, sizeof(its));
            if (earliest > now_ns()) {
                uint64_t rel = earliest - now_ns();
                its.it_value.tv_sec = rel / 1000000000ull;
                its.it_value.tv_nsec = rel % 1000000000ull;
                if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0) its.it_value.tv_nsec = 1000;
            } else {
                its.it_value.tv_nsec = 1000;
            }
            timerfd_settime(tfd, 0, &its, NULL);
            timer_armed = 1;
            timer_at = earliest;
        } else {
            timer_armed = 0;
        }
    }

    fprintf(stderr, "SUMMARY label=%s c2s_rx=%llu c2s_drop=%llu c2s_tx=%llu s2c_rx=%llu s2c_drop=%llu s2c_tx=%llu\n",
            label, (unsigned long long)g_dirs[0].rx_pkts, (unsigned long long)g_dirs[0].drop_pkts,
            (unsigned long long)g_dirs[0].tx_pkts, (unsigned long long)g_dirs[1].rx_pkts,
            (unsigned long long)g_dirs[1].drop_pkts, (unsigned long long)g_dirs[1].tx_pkts);
    fflush(stderr);
    return 0;
}