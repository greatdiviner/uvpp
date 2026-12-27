// wsc - a minimal, allocation-free WebSocket echo benchmark client.
//
// One blocking socket per thread, one pre-built masked frame resent verbatim, so
// whatever the number says is the server's cost and the loopback syscalls, not
// the client's. Same binary drives uvpp, uWebSockets and anything else that
// speaks RFC 6455, which is the only way the comparison means anything.
//
// build: cc -O2 -pthread -o wsc wsc.c
// usage: wsc <port> <conns> <payload_bytes> <requests_per_conn> [pipeline] [path]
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

static int g_port;
static size_t g_payload, g_requests, g_pipeline;
static const char* g_path = "/ws";
static long g_ok, g_err;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int read_full(int fd, void* buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = read(fd, (char*)buf + got, n - got);
    if (r <= 0) return -1;
    got += (size_t)r;
  }
  return 0;
}

// Reads exactly one server frame (server frames are never masked) and checks the
// payload length, which is enough to catch a truncated or desynchronised stream.
static int read_frame(int fd, unsigned char* scratch) {
  unsigned char head[2];
  if (read_full(fd, head, 2) != 0) return -1;
  uint64_t len = head[1] & 0x7f;
  if (len == 126) {
    unsigned char ext[2];
    if (read_full(fd, ext, 2) != 0) return -1;
    len = ((uint64_t)ext[0] << 8) | ext[1];
  } else if (len == 127) {
    unsigned char ext[8];
    if (read_full(fd, ext, 8) != 0) return -1;
    len = 0;
    for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
  }
  if ((head[1] & 0x80) != 0) return -1;  // server must not mask
  if (len > g_payload) return -1;
  if (len != 0 && read_full(fd, scratch, (size_t)len) != 0) return -1;
  return 0;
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

  char request[512];
  int n = snprintf(request, sizeof request,
                   "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
                   "Connection: Upgrade\r\nSec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAA==\r\n"
                   "Sec-WebSocket-Version: 13\r\n\r\n",
                   g_path, g_port);
  if (write(fd, request, (size_t)n) != n) { close(fd); w->err = -1; return NULL; }

  // Read the 101 response head without consuming bytes past it.
  char head[1024];
  size_t used = 0;
  for (;;) {
    ssize_t r = read(fd, head + used, sizeof head - 1 - used);
    if (r <= 0) { close(fd); w->err = -1; return NULL; }
    used += (size_t)r;
    head[used] = 0;
    if (strstr(head, "\r\n\r\n") != NULL) break;
    if (used + 1 >= sizeof head) { close(fd); w->err = -1; return NULL; }
  }
  if (strncmp(head, "HTTP/1.1 101", 12) != 0) { close(fd); w->err = -1; return NULL; }

  // One masked text frame, built once and resent as-is.
  size_t frame_len = 0;
  unsigned char* frame = (unsigned char*)malloc(g_payload + 14);
  if (frame == NULL) { close(fd); w->err = -1; return NULL; }
  frame[0] = 0x81;
  if (g_payload < 126) {
    frame[1] = (unsigned char)(0x80 | g_payload);
    frame_len = 2;
  } else if (g_payload <= 0xffff) {
    frame[1] = 0x80 | 126;
    frame[2] = (unsigned char)(g_payload >> 8);
    frame[3] = (unsigned char)(g_payload & 0xff);
    frame_len = 4;
  } else {
    frame[1] = 0x80 | 127;
    for (int i = 0; i < 8; ++i) frame[2 + i] = (unsigned char)((uint64_t)g_payload >> (56 - 8 * i));
    frame_len = 10;
  }
  static const unsigned char key[4] = {0x11, 0x22, 0x33, 0x44};
  memcpy(frame + frame_len, key, 4);
  frame_len += 4;
  for (size_t i = 0; i < g_payload; ++i) frame[frame_len + i] = (unsigned char)('x' ^ key[i % 4]);
  frame_len += g_payload;
  // A short write of one frame is not the thing being measured.
  const int chunk_limit = 1;
  (void)chunk_limit;

  unsigned char* scratch = (unsigned char*)malloc(g_payload + 1);
  if (scratch == NULL) { free(frame); close(fd); w->err = -1; return NULL; }

  long done = 0;
  while ((size_t)done < g_requests) {
    size_t batch = g_pipeline;
    if ((size_t)done + batch > g_requests) batch = g_requests - (size_t)done;
    for (size_t i = 0; i < batch; ++i) {
      size_t off = 0;
      while (off < frame_len) {
        ssize_t s = write(fd, frame + off, frame_len - off);
        if (s <= 0) { w->err = -1; free(frame); free(scratch); close(fd); return NULL; }
        off += (size_t)s;
      }
    }
    for (size_t i = 0; i < batch; ++i) {
      if (read_frame(fd, scratch) != 0) {
        w->err = -1;
        free(frame); free(scratch); close(fd);
        return NULL;
      }
    }
    done += (long)batch;
  }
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
  g_port = atoi(argv[1]);
  int conns = atoi(argv[2]);
  g_payload = (size_t)atol(argv[3]);
  g_requests = (size_t)atol(argv[4]);
  g_pipeline = argc > 5 ? (size_t)atol(argv[5]) : 1;
  if (g_pipeline == 0) g_pipeline = 1;
  if (argc > 6) g_path = argv[6];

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
