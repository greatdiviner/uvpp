// hc - minimal blocking HTTP/1.1 keep-alive benchmark client.
//
// Same shape as wsc.c: one blocking socket per thread, pre-built request bytes
// resent verbatim, response parsing reduced to "header terminator + Content-
// Length". That keeps the client's cost out of the number, and it is the same
// binary for uvpp and nginx, which is the only way the comparison means anything.
//
// build (plain): cc -O2 -pthread -o hc  hc.c
// build (TLS):   cc -O2 -pthread -DHC_TLS -o hcs hc.c -lssl -lcrypto
// usage: hc <port> <conns> <requests_per_conn> [pipeline] [path]
// env:   HC_GZIP=1 sends Accept-Encoding: gzip
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef HC_TLS
#include <openssl/ssl.h>
static __thread SSL* g_ssl;
static SSL_CTX* g_ssl_ctx;
#endif

static int g_port;
static size_t g_requests, g_pipeline;
static const char* g_path = "/";
static int g_gzip = 0;

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int io_write(int fd, const void* buf, size_t n) {
#ifdef HC_TLS
  (void)fd;
  const int rc = SSL_write(g_ssl, buf, (int)n);
  return rc > 0 ? rc : -1;
#else
  return (int)write(fd, buf, n);
#endif
}

static int io_read(int fd, void* buf, size_t n) {
#ifdef HC_TLS
  (void)fd;
  return SSL_read(g_ssl, buf, (int)n);
#else
  return (int)read(fd, buf, n);
#endif
}

static int read_full(int fd, void* buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    const int r = io_read(fd, (char*)buf + got, n - got);
    if (r <= 0) return -1;
    got += (size_t)r;
  }
  return 0;
}

struct Buffer {
  char* data;
  size_t len;
};

/// Per-connection read buffer. Pipelining means one read() can carry several
/// responses, so the unconsumed tail has to survive across calls.
struct Reader {
  char* buf;
  size_t cap;
  size_t len;
};

/// Consumes one response: header terminator, then Content-Length bytes.
static int read_response(int fd, struct Reader* r, size_t* out_len) {
  for (;;) {
    // Anything already buffered?
    if (r->len > 0) {
      r->buf[r->len < r->cap ? r->len : r->cap - 1] = 0;
      char* end = strstr(r->buf, "\r\n\r\n");
      if (end != NULL) {
        const size_t head_len = (size_t)(end - r->buf) + 4;
        long content_length = 0;
        const char* cl = strcasestr(r->buf, "\r\nContent-Length:");
        if (cl != NULL && cl < end) content_length = atol(cl + 17);
        const size_t need = head_len + (size_t)content_length;
        if (r->len >= need) {
          *out_len = need;
          memmove(r->buf, r->buf + need, r->len - need);
          r->len -= need;
          return 0;
        }
        // Header seen, body still arriving: fall through and read more.
      }
    }
    if (r->len + 1 >= r->cap) return -1;
    const int got = io_read(fd, r->buf + r->len, r->cap - 1 - r->len);
    if (got <= 0) return -1;
    r->len += (size_t)got;
  }
}

struct Worker {
  int id;
  long ok, err;
};

static void* run_worker(void* arg) {
  struct Worker* w = (struct Worker*)arg;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) { w->err = -1; return NULL; }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)g_port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (struct sockaddr*)&addr, sizeof addr) != 0) { close(fd); w->err = -1; return NULL; }
#ifdef HC_TLS
  g_ssl = SSL_new(g_ssl_ctx);
  if (g_ssl == NULL) { close(fd); w->err = -1; return NULL; }
  SSL_set_fd(g_ssl, fd);
  SSL_set_tlsext_host_name(g_ssl, "localhost");
  if (SSL_connect(g_ssl) != 1) { SSL_free(g_ssl); close(fd); w->err = -1; return NULL; }
#endif

  char request[512];
  int n = snprintf(request, sizeof request,
                   "GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n%s\r\n",
                   g_path, g_gzip ? "Accept-Encoding: gzip\r\n" : "");
  if (n <= 0) { close(fd); w->err = -1; return NULL; }

  struct Reader reader;
  reader.cap = 64 * 1024;
  reader.len = 0;
  reader.buf = (char*)malloc(reader.cap);
  if (reader.buf == NULL) { close(fd); w->err = -1; return NULL; }

  long done = 0;
  while ((size_t)done < g_requests) {
    size_t batch = g_pipeline;
    if ((size_t)done + batch > g_requests) batch = g_requests - (size_t)done;
    for (size_t i = 0; i < batch; ++i) {
      size_t off = 0;
      while (off < (size_t)n) {
        const int wr = io_write(fd, request + off, (size_t)n - off);
        if (wr <= 0) { w->err = -1; free(reader.buf); close(fd); return NULL; }
        off += (size_t)wr;
      }
    }
    for (size_t i = 0; i < batch; ++i) {
      size_t len = 0;
      if (read_response(fd, &reader, &len) != 0) {
        w->err = -1;
        free(reader.buf);
        close(fd);
        return NULL;
      }
    }
    done += (long)batch;
  }
  free(reader.buf);
  close(fd);
  w->ok = done;
  return NULL;
}

int main(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s <port> <conns> <requests_per_conn> [pipeline] [path]\n", argv[0]);
    return 2;
  }
#ifdef HC_TLS
  SSL_library_init();
  g_ssl_ctx = SSL_CTX_new(TLS_client_method());
  if (g_ssl_ctx == NULL) return 2;
  SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_NONE, NULL);
#endif
  g_port = atoi(argv[1]);
  const int conns = atoi(argv[2]);
  g_requests = (size_t)atol(argv[3]);
  g_pipeline = argc > 4 ? (size_t)atol(argv[4]) : 1;
  if (g_pipeline == 0) g_pipeline = 1;
  if (argc > 5) g_path = argv[5];
  {
    const char* e = getenv("HC_GZIP");
    g_gzip = (e != NULL && e[0] != '0');
  }

  pthread_t* threads = (pthread_t*)calloc((size_t)conns, sizeof(pthread_t));
  struct Worker* workers = (struct Worker*)calloc((size_t)conns, sizeof(struct Worker));
  const double start = now_s();
  for (int i = 0; i < conns; ++i) {
    workers[i].id = i;
    pthread_create(&threads[i], NULL, run_worker, &workers[i]);
  }
  long ok = 0, err = 0;
  for (int i = 0; i < conns; ++i) {
    pthread_join(threads[i], NULL);
    if (workers[i].err != 0) err += 1; else ok += workers[i].ok;
  }
  const double elapsed = now_s() - start;
  printf("done=%ld errors=%ld elapsed=%.3fs qps=%.0f\n", ok, err, elapsed,
         elapsed > 0 ? (double)ok / elapsed : 0.0);
  free(threads);
  free(workers);
  return err == 0 ? 0 : 1;
}
