// wsc - a minimal, allocation-free WebSocket echo benchmark client.
//
// One blocking socket per thread, one pre-built masked frame resent verbatim, so
// whatever the number says is the server's cost and the loopback syscalls, not
// the client's. Same binary drives uvpp, uWebSockets and anything else that
// speaks RFC 6455, which is the only way the comparison means anything.
//
// The pipelined plain path batches a whole pipeline with one writev (the same
// iovec repeated, so nothing is copied) and reads replies through a buffered
// frame parser, because a write() plus two reads per frame made the *client*
// the bottleneck at ~4.5 us per message and capped every comparison at the
// client's own ceiling.
//
// build (plain):  cc -O2 -pthread -o wsc  wsc.c -lz
// build (TLS):    cc -O2 -pthread -DWSC_TLS -o wscs wsc.c -lz -lssl -lcrypto
// usage: wsc <port> <conns> <payload_bytes> <requests_per_conn> [pipeline] [path]
// env:   WS_DEFLATE=1 requests permessage-deflate
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <zlib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifdef WSC_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
static __thread SSL* g_ssl;  /* one per worker thread: 16 threads share nothing */
static SSL_CTX* g_ssl_ctx;
static int io_write(int fd, const void* buf, size_t n) {
  (void)fd;
  const int rc = SSL_write(g_ssl, buf, (int)n);
  return rc > 0 ? rc : -1;
}
static int io_read(int fd, void* buf, size_t n) {
  (void)fd;
  const int rc = SSL_read(g_ssl, buf, (int)n);
  return rc > 0 ? rc : -1;
}
#else
static int io_write(int fd, const void* buf, size_t n) {
  return (int)write(fd, buf, n);
}
static int io_read(int fd, void* buf, size_t n) {
  return (int)read(fd, buf, n);
}
#endif

static int g_port;
static size_t g_payload, g_requests, g_pipeline;
static int g_deflate = 0;
static const char* g_path = "/ws";
static long g_ok, g_err;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

typedef struct FrameReader {
  unsigned char* buf;
  size_t cap, pos, len;
} FrameReader;

// Refill the buffer; compacts when the tail is full. Returns 0 or -1.
static int reader_fill(FrameReader* r, int fd) {
  if (r->pos > 0) {
    if (r->pos == r->len) {
      r->pos = r->len = 0;
    } else if (r->len == r->cap) {
      memmove(r->buf, r->buf + r->pos, r->len - r->pos);
      r->len -= r->pos;
      r->pos = 0;
    }
  }
  if (r->len == r->cap) return -1;  /* a frame bigger than the buffer */
  const int n = io_read(fd, r->buf + r->len, r->cap - r->len);
  if (n <= 0) return -1;
  r->len += (size_t)n;
  return 0;
}

// Consumes exactly one server frame (server frames are never masked) and checks
// the payload length, which is enough to catch a truncated or desynchronised
// stream. The payload is validated in place, without copying it out.
static __thread z_stream g_inf;
static __thread int g_inf_ready = 0;

static int inflate_into(const unsigned char* in, size_t in_len, unsigned char* out, size_t cap,
                        size_t* out_len) {
  if (!g_inf_ready) {
    memset(&g_inf, 0, sizeof g_inf);
    if (inflateInit2(&g_inf, -15) != Z_OK) return -1;
    g_inf_ready = 1;
  }
  static const unsigned char tailed[4] = {0x00, 0x00, 0xff, 0xff};
  g_inf.next_in = (Bytef*)in;
  g_inf.avail_in = (uInt)in_len;
  g_inf.next_out = out;
  g_inf.avail_out = (uInt)cap;
  g_inf.total_out = 0;
  int rc = inflate(&g_inf, Z_NO_FLUSH);
  if (rc == Z_OK || rc == Z_STREAM_END || rc == Z_BUF_ERROR) {
    if (g_inf.avail_in == 0 && g_inf.total_out < cap) {
      g_inf.next_in = (Bytef*)tailed;
      g_inf.avail_in = 4;
      inflate(&g_inf, Z_SYNC_FLUSH);
    }
  }
  *out_len = (size_t)g_inf.total_out;
  return 0;
}

static int reader_frame(FrameReader* r, int fd, unsigned char* scratch, size_t cap) {
  for (;;) {
    const size_t avail = r->len - r->pos;
    if (avail < 2) {
      if (reader_fill(r, fd) != 0) return -1;
      continue;
    }
    const unsigned char* p = r->buf + r->pos;
    if ((p[1] & 0x80) != 0) return -1;  /* server must not mask */
    uint64_t len = p[1] & 0x7f;
    size_t hdr = 2;
    if (len == 126) {
      hdr = 4;
      if (avail < 4) {
        if (reader_fill(r, fd) != 0) return -1;
        continue;
      }
      len = ((uint64_t)p[2] << 8) | p[3];
    } else if (len == 127) {
      hdr = 10;
      if (avail < 10) {
        if (reader_fill(r, fd) != 0) return -1;
        continue;
      }
      len = 0;
      for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
    }
    if (avail < hdr + len) {
      if (reader_fill(r, fd) != 0) return -1;
      continue;
    }
    const unsigned char* payload = p + hdr;
    if ((p[0] & 0x40) != 0) {  /* RSV1: permessage-deflate payload */
      size_t plain_len = 0;
      if (inflate_into(payload, (size_t)len, scratch, cap, &plain_len) != 0) return -1;
      if (plain_len != g_payload) return -1;
    } else if (len != (uint64_t)g_payload) {
      return -1;
    }
    r->pos += hdr + (size_t)len;
    return 0;
  }
}

#ifndef WSC_TLS
// One writev for the whole pipeline: every iovec points at the same pre-built
// frame, so the bytes are not copied and the kernel sees one syscall.
static int write_pipeline(int fd, const unsigned char* frame, size_t frame_len, size_t batch) {
  const size_t total = frame_len * batch;
  size_t written = 0;
  struct iovec iov[64];
  while (written < total) {
    size_t done = written / frame_len;
    size_t off = written % frame_len;
    size_t n = 0;
    size_t i = done;
    if (off != 0) {
      iov[n].iov_base = (void*)(frame + off);
      iov[n].iov_len = frame_len - off;
      ++n;
      ++i;
    }
    for (; i < batch && n < 64; ++i) {
      iov[n].iov_base = (void*)frame;
      iov[n].iov_len = frame_len;
      ++n;
    }
    const ssize_t s = writev(fd, iov, (int)n);
    if (s <= 0) return -1;
    written += (size_t)s;
  }
  return 0;
}
#endif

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
#ifdef WSC_TLS
  g_ssl = SSL_new(g_ssl_ctx);
  if (g_ssl == NULL) { close(fd); w->err = -1; return NULL; }
  SSL_set_fd(g_ssl, fd);
  SSL_set_tlsext_host_name(g_ssl, "localhost");
  if (SSL_connect(g_ssl) != 1) { SSL_free(g_ssl); close(fd); w->err = -1; return NULL; }
#endif

  char request[768];
  int n = snprintf(request, sizeof request,
                   "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
                   "Connection: Upgrade\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"
                   "Sec-WebSocket-Version: 13\r\n"
                   "%s"
                   "\r\n",
                   g_path, g_port,
                   g_deflate ? "Sec-WebSocket-Extensions: permessage-deflate\r\n" : "");
  {
    size_t off = 0;
    while (off < (size_t)n) {
      const int wr = io_write(fd, request + off, (size_t)n - off);
      if (wr <= 0) { close(fd); w->err = -1; return NULL; }
      off += (size_t)wr;
    }
  }

  // Read the 101 response head without consuming bytes past it.
  char head[1024];
  size_t used = 0;
  for (;;) {
    const int r = io_read(fd, head + used, sizeof head - 1 - used);
    if (r <= 0) { close(fd); w->err = -1; return NULL; }
    used += (size_t)r;
    head[used] = 0;
    if (strstr(head, "\r\n\r\n") != NULL) break;
    if (used + 1 >= sizeof head) { close(fd); w->err = -1; return NULL; }
  }
  if (strncmp(head, "HTTP/1.1 101", 12) != 0) { close(fd); w->err = -1; return NULL; }
  if (g_deflate && strstr(head, "permessage-deflate") == NULL) {
    close(fd); w->err = -1; return NULL;  // asked for compression, got none
  }

  // One masked text frame, built once and resent as-is.
  unsigned char* body = NULL;
  size_t body_len = g_payload;
  if (g_deflate) {
    // RFC 7692: deflate the message and drop the trailing 00 00 FF FF.
    z_stream z;
    memset(&z, 0, sizeof z);
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      close(fd); w->err = -1; return NULL;
    }
    body = (unsigned char*)malloc(g_payload + 1024);
    if (body == NULL) { deflateEnd(&z); close(fd); w->err = -1; return NULL; }
    unsigned char* source = (unsigned char*)malloc(g_payload);
    if (source == NULL) { free(body); deflateEnd(&z); close(fd); w->err = -1; return NULL; }
    memset(source, 'x', g_payload);
    z.next_in = source;
    z.avail_in = (uInt)g_payload;
    z.next_out = body;
    z.avail_out = (uInt)(g_payload + 1024);
    const int rc = deflate(&z, Z_SYNC_FLUSH);
    free(source);
    if (rc != Z_OK) { free(body); deflateEnd(&z); close(fd); w->err = -1; return NULL; }
    body_len = (size_t)z.total_out;
    deflateEnd(&z);
    if (body_len >= 4) body_len -= 4;  // strip the sync tail
  }

  size_t frame_len = 0;
  unsigned char* frame = (unsigned char*)malloc(body_len + 14);
  if (frame == NULL) { close(fd); w->err = -1; return NULL; }
  frame[0] = 0x81 | (g_deflate ? 0x40 : 0x00);  // FIN + (RSV1 when compressed)
  if (body_len < 126) {
    frame[1] = (unsigned char)(0x80 | body_len);
    frame_len = 2;
  } else if (body_len <= 0xffff) {
    frame[1] = 0x80 | 126;
    frame[2] = (unsigned char)(body_len >> 8);
    frame[3] = (unsigned char)(body_len & 0xff);
    frame_len = 4;
  } else {
    frame[1] = 0x80 | 127;
    for (int i = 0; i < 8; ++i) frame[2 + i] = (unsigned char)((uint64_t)body_len >> (56 - 8 * i));
    frame_len = 10;
  }
  static const unsigned char key[4] = {0x11, 0x22, 0x33, 0x44};
  memcpy(frame + frame_len, key, 4);
  frame_len += 4;
  for (size_t i = 0; i < body_len; ++i) {
    const unsigned char byte = g_deflate ? body[i] : (unsigned char)'x';
    frame[frame_len + i] = (unsigned char)(byte ^ key[i % 4]);
  }
  frame_len += body_len;
  free(body);
  // A short write of one frame is not the thing being measured.
  const int chunk_limit = 1;
  (void)chunk_limit;

  unsigned char* scratch = (unsigned char*)malloc(g_payload + 1024);
  if (scratch == NULL) { free(frame); close(fd); w->err = -1; return NULL; }

  FrameReader rd;
  rd.cap = g_payload * 2 + 128 * 1024;
  rd.buf = (unsigned char*)malloc(rd.cap);
  rd.pos = rd.len = 0;
  if (rd.buf == NULL) { free(frame); free(scratch); close(fd); w->err = -1; return NULL; }

  long done = 0;
  while ((size_t)done < g_requests) {
    size_t batch = g_pipeline;
    if ((size_t)done + batch > g_requests) batch = g_requests - (size_t)done;
#ifdef WSC_TLS
    // SSL_write takes one buffer at a time: a pipelined frame stays its own call.
    for (size_t i = 0; i < batch; ++i) {
      size_t off = 0;
      while (off < frame_len) {
        const int s = io_write(fd, frame + off, frame_len - off);
        if (s <= 0) { w->err = -1; free(frame); free(scratch); free(rd.buf); close(fd); return NULL; }
        off += (size_t)s;
      }
    }
#else
    if (write_pipeline(fd, frame, frame_len, batch) != 0) {
      w->err = -1; free(frame); free(scratch); free(rd.buf); close(fd); return NULL;
    }
#endif
    for (size_t i = 0; i < batch; ++i) {
      if (reader_frame(&rd, fd, scratch, g_payload + 1024) != 0) {
        w->err = -1;
        free(frame); free(scratch); free(rd.buf); close(fd);
        return NULL;
      }
    }
    done += (long)batch;
  }
  free(rd.buf);
  free(frame);
  free(scratch);
  close(fd);
  w->ok = done;
  return NULL;
}

int main(int argc, char** argv) {
  if (argc < 5) {
    fprintf(stderr, "usage: %s <port> <conns> <payload> <requests_per_conn> [pipeline] [path]\n", argv[0]);
    return 2;
  }
#ifdef WSC_TLS
  SSL_library_init();
  g_ssl_ctx = SSL_CTX_new(TLS_client_method());
  if (g_ssl_ctx == NULL) return 2;
  SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_NONE, NULL);  // self-signed loopback
#endif
  g_port = atoi(argv[1]);
  int conns = atoi(argv[2]);
  g_payload = (size_t)atol(argv[3]);
  g_requests = (size_t)atol(argv[4]);
  g_pipeline = argc > 5 ? (size_t)atol(argv[5]) : 1;
  if (g_pipeline == 0) g_pipeline = 1;
  if (argc > 6) g_path = argv[6];
  {
    const char* d = getenv("WS_DEFLATE");
    g_deflate = (d != NULL && d[0] != '0');
  }

  pthread_t* threads = (pthread_t*)calloc((size_t)conns, sizeof(pthread_t));
  struct Worker* workers = (struct Worker*)calloc((size_t)conns, sizeof(struct Worker));
  double start = now_s();
  for (int i = 0; i < conns; ++i) {
    workers[i].id = i;
    pthread_create(&threads[i], NULL, run_worker, &workers[i]);
  }
  long ok = 0, err = 0;
  for (int i = 0; i < conns; ++i) {
    pthread_join(threads[i], NULL);
    if (workers[i].err != 0) err += 1; else ok += workers[i].ok;
  }
  double elapsed = now_s() - start;
  printf("done=%ld errors=%ld elapsed=%.3fs qps=%.0f\n", ok, err, elapsed, (double)ok / elapsed);
  return err == 0 ? 0 : 1;
}
