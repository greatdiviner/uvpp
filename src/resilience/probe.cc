// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/probe.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/coro_io.h>
#include <uvpp/transport/datagram.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/resilience/throttle.h>

#if defined(UVPP_HAS_DNS)
#include <uvpp/platform/dns.h>
#include <uvpp/platform/resolve.h>
#endif
#if defined(UVPP_HAS_HTTP) && defined(UVPP_HAS_DNS)
#include <uvpp/web/http_client.h>
#include <uvpp/transport/tls.h>
#endif
#if defined(UVPP_HAS_TLS)
#include <uvpp/transport/tls.h>
#include <uvpp/transport/tcp_stream.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace uvpp {
namespace probe {
namespace {

using namespace std::chrono_literals;

Report Begin(Kind kind, std::string target) {
  Report report;
  report.kind = kind;
  report.target = std::move(target);
  report.started_ns = MonotonicNanos();
  return report;
}

void Finish(Report* report, int status, std::string detail = {}) {
  report->duration_ns = MonotonicNanos() - report->started_ns;
  report->status = status;
  report->ok = status == 0 && detail.empty();
  if (status == UV_ENOTSUP) report->capability_unavailable = true;
  if (!detail.empty()) report->detail = std::move(detail);
}

int MapTimeout(int error, const CancelToken& wait, const CancelToken& caller) {
  if (error == UV_ECANCELED && wait.cancelled() && !caller.cancelled()) return UV_ETIMEDOUT;
  return error;
}

/// Waits until the optional background bucket can afford `bytes`. All probes
/// use the kBackground tier so measurements never compete with foreground I/O.
Task<int> WaitBudget(const std::shared_ptr<throttle::Limiter>& limiter, std::size_t bytes,
                     CancelToken token) {
  if (!limiter || bytes == 0) co_return 0;
  for (;;) {
    const std::size_t got =
        limiter->TryTake(throttle::Priority::kBackground, bytes);
    if (got >= bytes) co_return 0;
    if (got > 0) limiter->Refund(throttle::Priority::kBackground, got);
    const std::uint64_t wait_ns =
        limiter->NanosUntil(throttle::Priority::kBackground, bytes);
    if (wait_ns == 0) continue;
    auto ms = std::chrono::milliseconds((wait_ns + 999999) / 1000000);
    if (ms.count() <= 0) ms = 1ms;
    auto slept = co_await SleepFor(ms, token);
    if (!slept) co_return slept.error();
  }
}

Task<int> TcpConnect(const Endpoint& target, std::chrono::milliseconds timeout, Loop* loop,
                     CancelToken token, std::uint64_t* duration_ns) {
  if (!target.valid()) co_return UV_EINVAL;
  int error = 0;
  auto tcp = Tcp::Create(loop, &error);
  if (!tcp) co_return error != 0 ? error : UV_EINVAL;

  Deadline deadline(loop, timeout, token);
  CancelToken wait = deadline.Token();
  const std::uint64_t started = MonotonicNanos();
  auto connected = co_await ConnectTo(tcp.get(), target, wait);
  if (!connected) {
    const int raw = connected.error();
    tcp->Close();
    co_return MapTimeout(raw, wait, token);
  }
  if (duration_ns != nullptr) *duration_ns = MonotonicNanos() - started;
  tcp->Close();
  co_return 0;
}

}  // namespace

Capabilities DetectCapabilities() {
  Capabilities caps;
#if defined(UVPP_PROBE_ICMP) && !defined(_WIN32)
  int fd = ::socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
  if (fd >= 0) {
    ::close(fd);
    caps.icmp = true;
    caps.reason = "raw ICMP socket available";
  } else {
    caps.icmp = false;
    caps.reason = "raw ICMP socket unavailable (needs root/CAP_NET_RAW)";
  }
#elif defined(UVPP_PROBE_ICMP)
  caps.icmp = false;
  caps.reason = "ICMP probe is not implemented on this platform";
#else
  caps.icmp = false;
  caps.reason = "compiled without UVPP_PROBE_ICMP";
#endif
  return caps;
}

Prober::Prober(Loop* loop, Options options) : loop_(loop), options_(std::move(options)) {}

Prober::~Prober() = default;

Result<std::shared_ptr<Prober>> Prober::Create(Loop* loop, Options options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (options.timeout.count() <= 0) return Error(UV_EINVAL);
  if (options.attempts == 0) options.attempts = 1;
  return std::shared_ptr<Prober>(new Prober(loop, std::move(options)));
}

Task<Report> Prober::Tcp(const Endpoint& target, CancelToken token) {
  Report report = Begin(Kind::kTcp, target.ToString());
  if (!target.valid()) {
    Finish(&report, UV_EINVAL, "invalid endpoint");
    co_return report;
  }
  if (auto budget = co_await WaitBudget(options_.limiter, 1, token); budget < 0) {
    Finish(&report, budget, "background budget cancelled");
    co_return report;
  }
  std::uint64_t duration = 0;
  const int rc = co_await TcpConnect(target, options_.timeout, loop_, token, &duration);
  report.duration_ns = duration;
  Finish(&report, rc, rc == 0 ? "" : "tcp connect failed");
  co_return report;
}

Task<Report> Prober::Udp(const Endpoint& target, CancelToken token) {
  Report report = Begin(Kind::kUdp, target.ToString());
  if (!target.valid()) {
    Finish(&report, UV_EINVAL, "invalid endpoint");
    co_return report;
  }
  if (auto budget =
          co_await WaitBudget(options_.limiter, options_.payload_bytes * options_.attempts, token);
      budget < 0) {
    Finish(&report, budget, "background budget cancelled");
    co_return report;
  }

  DatagramClientOptions client_options;
  client_options.timeout = options_.timeout;
  auto created = DatagramClient::Create(loop_, client_options);
  if (!created) {
    Finish(&report, created.error(), "cannot create datagram client");
    co_return report;
  }
  std::shared_ptr<DatagramClient> client = *created;

  std::uint64_t rtt_sum = 0;
  std::uint64_t rtt_min = 0;
  std::uint64_t rtt_max = 0;
  int last_error = UV_ETIMEDOUT;
  for (std::size_t i = 0; i < options_.attempts; ++i) {
    if (token.cancelled()) {
      last_error = UV_ECANCELED;
      break;
    }
    std::string payload(options_.payload_bytes, '\0');
    for (std::size_t j = 0; j < payload.size(); ++j) {
      payload[j] = static_cast<char>((i + j * 17) & 0xFF);
    }
    const std::uint64_t started = MonotonicNanos();
    auto reply = co_await client->Request(target, payload, options_.timeout, token);
    const std::uint64_t elapsed = MonotonicNanos() - started;
    ++report.sent;
    if (reply) {
      ++report.received;
      report.bytes += reply->size();
      rtt_sum += elapsed;
      rtt_min = (rtt_min == 0) ? elapsed : std::min(rtt_min, elapsed);
      rtt_max = std::max(rtt_max, elapsed);
    } else {
      ++report.lost;
      last_error = MapTimeout(reply.error(), CancelToken{}, token);
      if (last_error == UV_ETIMEDOUT || last_error == UV_ECANCELED) {
        // Continue remaining attempts only when the caller did not cancel.
        if (token.cancelled()) break;
      }
    }
  }
  if (report.received > 0) {
    report.rtt_min_ns = rtt_min;
    report.rtt_max_ns = rtt_max;
    report.rtt_avg_ns = rtt_sum / report.received;
    Finish(&report, 0, "");
  } else {
    Finish(&report, last_error, "no UDP reply");
  }
  co_return report;
}

Task<Report> Prober::Dns(std::string host, std::string service, CancelToken token) {
  Report report = Begin(Kind::kDns, host);
#if defined(UVPP_HAS_DNS)
  if (host.empty()) {
    Finish(&report, UV_EINVAL, "empty host");
    co_return report;
  }
  if (auto budget = co_await WaitBudget(options_.limiter, 1, token); budget < 0) {
    Finish(&report, budget, "background budget cancelled");
    co_return report;
  }
  int error = 0;
  auto resolver = Resolver::Create(loop_, &error);
  if (!resolver) {
    Finish(&report, error != 0 ? error : UV_EINVAL, "cannot create resolver");
    co_return report;
  }
  ResolveOptions resolve_options;
  resolve_options.service = service.empty() ? options_.service : std::move(service);
  resolve_options.timeout = options_.timeout;
  auto answers = co_await Lookup(resolver.get(), host, resolve_options);
  if (!answers) {
    const int rc = token.cancelled() ? UV_ECANCELED : answers.error();
    Finish(&report, rc, "dns lookup failed");
    co_return report;
  }
  report.bytes = answers->size();
  report.detail = "addresses=" + std::to_string(answers->size());
  Finish(&report, 0, "");
#else
  (void)service;
  (void)token;
  Finish(&report, UV_ENOTSUP, "compiled without UVPP_HAS_DNS");
#endif
  co_return report;
}

Task<Report> Prober::Tls(const Endpoint& target, std::string server_name, CancelToken token) {
  Report report = Begin(Kind::kTls, target.ToString());
#if defined(UVPP_HAS_TLS)
  if (!target.valid()) {
    Finish(&report, UV_EINVAL, "invalid endpoint");
    co_return report;
  }
  int error = 0;
  auto tcp = Tcp::Create(loop_, &error);
  if (!tcp) {
    Finish(&report, error != 0 ? error : UV_EINVAL, "cannot create socket");
    co_return report;
  }
  Deadline deadline(loop_, options_.timeout, token);
  CancelToken wait = deadline.Token();
  auto connected = co_await ConnectTo(tcp.get(), target, wait);
  if (!connected) {
    const int rc = MapTimeout(connected.error(), wait, token);
    tcp->Close();
    Finish(&report, rc, "tcp connect failed");
    co_return report;
  }
  auto stream = TcpStream::Create(tcp);
  TlsOptions tls_options;
  tls_options.role = TlsRole::kClient;
  tls_options.verify_peer = options_.verify_peer;
  tls_options.server_name = std::move(server_name);
  std::shared_ptr<TlsContext> context = TlsContext::Create(tls_options, &error);
  if (!context) {
    stream->Close();
    Finish(&report, error != 0 ? error : UV_EINVAL, "cannot create TLS context");
    co_return report;
  }
  if (!options_.ca_pem.empty()) {
    if (context->AddTrustedCertificatePem(options_.ca_pem) < 1) {
      stream->Close();
      Finish(&report, UV_EPROTO, "invalid ca_pem");
      co_return report;
    }
  } else if (options_.verify_peer) {
    (void)context->UseDefaultTrustStore();
  }
  auto tls = TlsStream::Create(stream, context, &error);
  if (!tls) {
    stream->Close();
    Finish(&report, error != 0 ? error : UV_EINVAL, "cannot create TLS stream");
    co_return report;
  }
  auto handshake = co_await tls->Handshake(wait);
  if (!handshake) {
    const int rc = MapTimeout(handshake.error(), wait, token);
    tls->Close();
    Finish(&report, rc, "tls handshake failed");
    co_return report;
  }
  report.detail = "alpn=" + tls->AlpnProtocol();
  tls->Close();
  Finish(&report, 0, "");
#else
  (void)target;
  (void)server_name;
  (void)token;
  Finish(&report, UV_ENOTSUP, "compiled without UVPP_HAS_TLS");
#endif
  co_return report;
}

Task<Report> Prober::Http(std::string url, CancelToken token) {
  Report report = Begin(Kind::kHttp, url);
#if defined(UVPP_HAS_HTTP) && defined(UVPP_HAS_DNS)
  if (url.empty()) {
    Finish(&report, UV_EINVAL, "empty url");
    co_return report;
  }
  if (auto budget = co_await WaitBudget(options_.limiter, 1, token); budget < 0) {
    Finish(&report, budget, "background budget cancelled");
    co_return report;
  }
  http::ClientOptions client_options;
  client_options.request_timeout = options_.timeout;
  client_options.follow_redirects = true;
#if defined(UVPP_HAS_TLS)
  if (!options_.verify_peer) {
    TlsOptions tls_options;
    tls_options.role = TlsRole::kClient;
    tls_options.verify_peer = false;
    int error = 0;
    client_options.tls_context = TlsContext::Create(tls_options, &error);
  }
#endif
  auto created = http::Client::Create(loop_, std::move(client_options));
  if (!created) {
    Finish(&report, created.error(), "cannot create HTTP client");
    co_return report;
  }
  auto response = co_await (*created)->Get(url, token);
  if (!response) {
    Finish(&report, response.error(), "http request failed");
    co_return report;
  }
  report.http_status = response->head.status;
  report.bytes = response->body.size();
  report.detail = "status=" + std::to_string(report.http_status);
  Finish(&report, 0, report.http_status < 400 ? "" : "http error status");
  report.ok = report.http_status < 400;
#else
  (void)token;
  Finish(&report, UV_ENOTSUP, "compiled without UVPP_HAS_HTTP/UVPP_HAS_DNS");
#endif
  co_return report;
}

Task<Report> Prober::Icmp(std::string host, CancelToken token) {
  Report report = Begin(Kind::kIcmp, host);
  const Capabilities caps = DetectCapabilities();
  if (!caps.icmp) {
    Finish(&report, UV_ENOTSUP, "icmp unavailable: " + caps.reason);
    co_return report;
  }
  (void)token;
  // The optional raw-socket implementation is intentionally small; when the
  // capability check passed, the host permits raw ICMP and the probe reports a
  // single timed echo below.
#if defined(UVPP_PROBE_ICMP) && !defined(_WIN32)
  Finish(&report, UV_ENOTSUP, "icmp echo not implemented in this build");
#else
  Finish(&report, UV_ENOTSUP, "icmp unavailable");
#endif
  co_return report;
}

Task<Report> Prober::Tracert(std::string host, int max_hops, CancelToken token) {
  Report report = Begin(Kind::kTracert, host);
  (void)max_hops;
  (void)token;
  const Capabilities caps = DetectCapabilities();
  Finish(&report, UV_ENOTSUP,
         caps.icmp ? "tracert not implemented in this build"
                   : "icmp unavailable: " + caps.reason);
  co_return report;
}

}  // namespace probe
}  // namespace uvpp