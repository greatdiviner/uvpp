// Run a few background diagnostics and print one line per probe.
//
// Usage: probe_diag [host] [ip:port]
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <string>

#include <uvpp/uvpp.h>

namespace {

using namespace std::chrono_literals;

void Print(const char* name, const uvpp::probe::Report& report) {
  std::printf("%-8s ok=%d status=%d target=%s duration=%.2fms sent=%llu recv=%llu lost=%llu"
              " bytes=%llu http=%d%s%s\n",
              name, report.ok ? 1 : 0, report.status, report.target.c_str(),
              static_cast<double>(report.duration_ns) / 1e6,
              static_cast<unsigned long long>(report.sent),
              static_cast<unsigned long long>(report.received),
              static_cast<unsigned long long>(report.lost),
              static_cast<unsigned long long>(report.bytes), report.http_status,
              report.detail.empty() ? "" : " detail=", report.detail.c_str());
}

uvpp::Task<void> Run(uvpp::Loop* loop, std::string host, uvpp::Endpoint endpoint) {
  uvpp::probe::Options options;
  options.timeout = 500ms;
  options.attempts = 3;
  auto created = uvpp::probe::Prober::Create(loop, options);
  if (!created) {
    std::printf("prober create failed: %s\n", uvpp::StrError(created.error()).c_str());
    loop->Stop();
    co_return;
  }
  auto prober = *created;

  Print("tcp", co_await prober->Tcp(endpoint));
  Print("udp", co_await prober->Udp(endpoint));
  Print("dns", co_await prober->Dns(host, "80"));
  Print("tls", co_await prober->Tls(endpoint, host));
  Print("http", co_await prober->Http("http://" + endpoint.ToString() + "/"));
  Print("icmp", co_await prober->Icmp(host));
  Print("tracert", co_await prober->Tracert(host));
  loop->Stop();
}

}  // namespace

int main(int argc, char** argv) {
  std::string host = argc > 1 ? argv[1] : "localhost";
  std::string target = argc > 2 ? argv[2] : "127.0.0.1:80";
  auto endpoint = uvpp::Endpoint::FromString(target.c_str());
  if (!endpoint.valid()) {
    std::printf("invalid target: %s\n", target.c_str());
    return 2;
  }
  uvpp::LoopThread thread("uvpp.example.probe_diag");
  if (thread.Start() != 0) {
    std::printf("cannot start loop thread\n");
    return 1;
  }
  UVPP_GO(thread.loop(), Run(thread.loop(), host, endpoint));
  thread.Join();
  return 0;
}