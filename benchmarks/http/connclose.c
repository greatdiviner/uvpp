// connclose - one request per connection, and nothing else.
//
// The keep-alive cells never touch accept or teardown, so a server that is fine
// there can still be slow at connection churn. This client does exactly what curl
// with `Connection: close` does - connect, write, read to EOF, close - and prints
// qps plus its own CPU per request, so the figure can be read with the ruler's
// cost visible. Build:  cc -O2 -o connclose benchmarks/http/connclose.c
//
// History: measuring this cell with the uvpp bench client (--close) instead
// reported 40.6 us/conn of server CPU where this client reports 21.5; the extra
// 19 us was the client's close pattern, not the server. See docs/BENCH-E2E.md.
// Minimal one-request-per-connection client: connect, write a 100-byte request,
// read until the peer closes, close. Reports qps and its own CPU per request, so
// the server figure can be compared without the uvpp client in the way.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s <port> <conns> <requests_per_conn>\n", argv[0]);
    return 2;
  }
  int port = atoi(argv[1]), conns = atoi(argv[2]), per = atoi(argv[3]);
  const char* req = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  size_t reqlen = strlen(req);
  struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
  sa.sin_family = AF_INET; sa.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
  struct rusage r0, r1; getrusage(RUSAGE_SELF, &r0);
  double t0 = now();
  long ok = 0, err = 0, bytes = 0;
  for (int c = 0; c < conns; c++) {
    for (int i = 0; i < per; i++) {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) { err++; continue; }
      if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) { err++; close(fd); continue; }
      if (write(fd, req, reqlen) != (ssize_t)reqlen) { err++; close(fd); continue; }
      char buf[4096]; ssize_t n;
      while ((n = read(fd, buf, sizeof buf)) > 0) bytes += n;
      close(fd);
      ok++;
    }
  }
  double t1 = now();
  getrusage(RUSAGE_SELF, &r1);
  long total = (long)conns * per;
  double cpu = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + (r1.ru_utime.tv_usec - r0.ru_utime.tv_usec) / 1e6 +
               (r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) + (r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) / 1e6;
  printf("ok=%ld err=%ld qps=%.0f client_cpu_us=%.2f bytes/req=%.0f\n", ok, err, total / (t1 - t0),
         cpu * 1e6 / total, (double)bytes / total);
  return 0;
}
