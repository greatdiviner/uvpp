/* Reference epoll echo server/client, same protocol as benchmarks/io_path.cc:
 * 64-byte message, server echoes whatever it read back to the sender.
 *
 * Both sides are single-threaded, non-blocking, epoll-driven, and the client
 * supports pipelining (send N before reading any) so it can be compared with
 * uvpp under the same shape.
 *
 *   ./ref_echo2 server <port>
 *   ./ref_echo2 client <port> <conns> <requests-per-conn> <pipeline>
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MSG 64
#define MAX_CONN 1024

static long long now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void set_nb(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

/* ---------------------------------------------------------------- server --- */

struct conn {
  char buf[MSG * 64];
  size_t len;
  size_t sent;
};

static struct conn conns[MAX_CONN];

static void serve(int port) {
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((unsigned short)port);
  if (bind(lfd, (struct sockaddr *)&a, sizeof a) != 0) return;
  listen(lfd, 512);
  set_nb(lfd);
  int ep = epoll_create1(0);
  struct epoll_event ev;
  ev.events = EPOLLIN;
  ev.data.fd = lfd;
  epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev);
  printf("server listening on %d\n", port);
  fflush(stdout);
  struct epoll_event evs[256];
  for (;;) {
    int n = epoll_wait(ep, evs, 256, -1);
    for (int i = 0; i < n; i++) {
      int fd = evs[i].data.fd;
      if (fd == lfd) {
        for (;;) {
          int c = accept(lfd, NULL, NULL);
          if (c < 0) break;
          set_nb(c);
          conns[c].len = conns[c].sent = 0;
          ev.events = EPOLLIN;
          ev.data.fd = c;
          epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev);
        }
        continue;
      }
      struct conn *k = &conns[fd];
      for (;;) {
        ssize_t r = read(fd, k->buf + k->len, sizeof k->buf - k->len);
        if (r > 0) {
          k->len += (size_t)r;
          if (k->len >= sizeof k->buf) break;
          continue;
        }
        if (r == 0) {
          epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL);
          close(fd);
          k->len = k->sent = 0;
          break;
        }
        break;
      }
      if (k->len > k->sent) {
        ssize_t w = write(fd, k->buf + k->sent, k->len - k->sent);
        if (w > 0) k->sent += (size_t)w;
        if (k->sent == k->len) {
          k->len = k->sent = 0;
        }
      }
      ev.events = k->len > k->sent ? (EPOLLIN | EPOLLOUT) : EPOLLIN;
      ev.data.fd = fd;
      epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
    }
  }
}

/* ---------------------------------------------------------------- client --- */

struct cstate {
  int fd;
  int want;      /* total requests for this connection */
  int done;      /* completed request/response pairs */
  int inflight;  /* requests sent but not yet answered */
  int pipeline;
  size_t rlen;
  char rbuf[MSG * 128];
  char sbuf[MSG]; /* pre-filled payload */
};

static int total_done = 0;

static void client(int port, int nconns, int per_conn, int pipeline) {
  int ep = epoll_create1(0);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons((unsigned short)port);
  struct cstate *cs = calloc((size_t)nconns, sizeof *cs);
  int *fdmap = calloc(1u << 20, sizeof(int));
  for (int i = 0; i < nconns; i++) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    set_nb(fd);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    cs[i].fd = fd;
    cs[i].want = per_conn;
    cs[i].pipeline = pipeline;
    memset(cs[i].sbuf, 'e', MSG);
    fdmap[fd] = i + 1;
    struct epoll_event ev;
    ev.events = EPOLLOUT;
    ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
  }
  long long t0 = now_ns();
  struct epoll_event evs[256];
  int finished = 0;
  while (finished < nconns) {
    int n = epoll_wait(ep, evs, 256, -1);
    for (int i = 0; i < n; i++) {
      int fd = evs[i].data.fd;
      struct cstate *c = &cs[fdmap[fd] - 1];
      /* send up to pipeline outstanding requests */
      while (c->inflight < c->pipeline && c->inflight + c->done < c->want) {
        ssize_t w = write(fd, c->sbuf, MSG);
        if (w <= 0) break;
        c->inflight++;
      }
      /* read answers */
      for (;;) {
        ssize_t r = read(fd, c->rbuf + c->rlen, sizeof c->rbuf - c->rlen);
        if (r <= 0) break;
        c->rlen += (size_t)r;
        while (c->rlen >= MSG) {
          c->rlen -= MSG;
          memmove(c->rbuf, c->rbuf + MSG, c->rlen);
          c->inflight--;
          c->done++;
          total_done++;
        }
      }
      if (c->done >= c->want) {
        epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL);
        close(fd);
        finished++;
        continue;
      }
      struct epoll_event ev;
      ev.events = EPOLLIN | (c->inflight < c->pipeline ? EPOLLOUT : 0);
      ev.data.fd = fd;
      epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
    }
  }
  long long t1 = now_ns();
  double secs = (double)(t1 - t0) / 1e9;
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  double cpu = (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6 +
               (double)ru.ru_stime.tv_sec + (double)ru.ru_stime.tv_usec / 1e6;
  printf("done=%d elapsed=%.3fs qps=%.0f cpu/request user=%.2fus sys=%.2fus total=%.2fus\n",
         total_done, secs, (double)total_done / secs, (double)ru.ru_utime.tv_sec * 1e6 +
         (double)ru.ru_utime.tv_usec / (double)total_done,
         (double)ru.ru_stime.tv_sec * 1e6 + (double)ru.ru_stime.tv_usec / (double)total_done,
         cpu * 1e6 / (double)total_done);
}

int main(int argc, char **argv) {
  if (argc >= 3 && strcmp(argv[1], "server") == 0) {
    serve(atoi(argv[2]));
    return 0;
  }
  if (argc >= 6 && strcmp(argv[1], "client") == 0) {
    client(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
    return 0;
  }
  fprintf(stderr, "usage: %s server <port> | client <port> <conns> <per-conn> <pipeline>\n", argv[0]);
  return 2;
}
