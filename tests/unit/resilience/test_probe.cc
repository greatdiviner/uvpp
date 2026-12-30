// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/coro_io.h>
#include <uvpp/transport/datagram.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/resilience/probe.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/uvpp.h>
#include <uvpp/resilience/throttle.h>

#if defined(UVPP_HAS_TLS)
#include "test_tls_certificate.h"
#include <uvpp/transport/tls.h>
#include <uvpp/transport/tcp_stream.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace {

using namespace std::chrono_literals;
using uvpp::CancelToken;
using uvpp::DatagramServer;
using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::probe::Kind;
using uvpp::probe::Prober;
using uvpp::probe::Report;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::Task;

struct Outcome {
  std::atomic<int> done{0};
  Report report;
};

Task<void> RunTcp(Prober* prober, Endpoint target, Outcome* out) {
  out->report = co_await prober->Tcp(target);
  out->done.store(1, std::memory_order_release);
}

Task<void> RunUdp(Prober* prober, Endpoint target, Outcome* out) {
  out->report = co_await prober->Udp(target);
  out->done.store(1, std::memory_order_release);
}

Task<void> RunDns(Prober* prober, std::string host, std::string service, Outcome* out) {
  out->report = co_await prober->Dns(std::move(host), std::move(service));
  out->done.store(1, std::memory_order_release);
}

Task<void> RunTls(Prober* prober, Endpoint target, std::string server_name, Outcome* out) {
  out->report = co_await prober->Tls(target, std::move(server_name));
  out->done.store(1, std::memory_order_release);
}

Task<void> RunHttp(Prober* prober, std::string url, Outcome* out) {
  out->report = co_await prober->Http(std::move(url));
  out->done.store(1, std::memory_order_release);
}

Task<void> RunIcmp(Prober* prober, std::string host, Outcome* out) {
  out->report = co_await prober->Icmp(std::move(host));
  out->done.store(1, std::memory_order_release);
}

std::shared_ptr<Prober> MakeProber(LoopThread& thread, uvpp::probe::Options options) {
  std::shared_ptr<Prober> prober;
  thread.RunInLoopSync([&]() {
    auto created = Prober::Create(thread.loop(), std::move(options));
    if (created) prober = *created;
  });
  return prober;
}

bool StartTcpEcho(LoopThread& thread, std::shared_ptr<TcpListener>* listener,
                  uvpp::SessionSet* sessions) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (!created) return;
    *listener = *created;
    UVPP_GO(thread.loop(), uvpp::Serve(*listener, *sessions,
                                      [](std::shared_ptr<uvpp::Stream> stream) -> Task<void> {
                                        auto request = co_await stream->Read();
                                        if (!request) co_return;
                                        auto written = co_await stream->Write(*request);
                                        (void)written;
                                        stream->Close();
                                        co_return;
                                      }));
    ok = true;
  });
  return ok;
}

bool StartHttpStatus(LoopThread& thread, int status, std::string body,
                     std::shared_ptr<TcpListener>* listener,
                     uvpp::SessionSet* sessions) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (!created) return;
    *listener = *created;
    UVPP_GO(thread.loop(),
            uvpp::Serve(*listener, *sessions,
                        [status, body](std::shared_ptr<uvpp::Stream> stream) -> Task<void> {
                          auto request = co_await stream->ReadUntil("\r\n\r\n", 8192);
                          if (!request) co_return;
                          const std::string response =
                              "HTTP/1.1 " + std::to_string(status) +
                              (status == 200 ? " OK" : " Error") +
                              "\r\nContent-Length: " + std::to_string(body.size()) +
                              "\r\nConnection: close\r\n\r\n" + body;
                          auto written = co_await stream->Write(response);
                          (void)written;
                          stream->Close();
                          co_return;
                        }));
    ok = true;
  });
  return ok;
}

}  // namespace

UVPP_TEST(probe, tcp_connect_reports_duration_and_uses_background_budget) {
  LoopThread thread("uvpp.probe.tcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<TcpListener> listener;
  uvpp::SessionSet sessions;
  CHECK_TRUE(StartTcpEcho(thread, &listener, &sessions));
  const Endpoint target = Endpoint::LoopbackIpv4(listener->handle()->Local().port());

  auto limiter_result = uvpp::throttle::Limiter::Create(uvpp::throttle::Options{});
  CHECK_TRUE(static_cast<bool>(limiter_result));
  auto limiter = std::make_shared<uvpp::throttle::Limiter>(std::move(*limiter_result));

  uvpp::probe::Options options;
  options.limiter = limiter;
  auto prober = MakeProber(thread, options);
  CHECK_TRUE(prober != nullptr);

  Outcome outcome;
  UVPP_GO(thread.loop(), RunTcp(prober.get(), target, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(outcome.report.ok);
  CHECK_EQ(outcome.report.status, 0);
  CHECK_EQ(static_cast<int>(outcome.report.kind), static_cast<int>(Kind::kTcp));
  CHECK_TRUE(outcome.report.duration_ns > 0);
  CHECK_TRUE(limiter->stats().served[static_cast<std::size_t>(
                 uvpp::throttle::Priority::kBackground)] > 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(probe, udp_reports_sent_received_and_rtt) {
  LoopThread thread("uvpp.probe.udp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<DatagramServer> server;
  thread.RunInLoopSync([&]() {
    auto listened = DatagramServer::Listen(
        thread.loop(), Endpoint::LoopbackIpv4(0),
        [&server](const Endpoint& from, std::string_view payload) -> Task<void> {
          std::string body(payload);
          if (server) (void)server->socket()->TrySend(from, body);
          co_return;
        });
    if (listened) {
      server = *listened;
      UVPP_GO(thread.loop(), server->Serve());
    }
  });
  CHECK_TRUE(server != nullptr);
  const Endpoint target = server->local_endpoint();

  uvpp::probe::Options options;
  options.attempts = 3;
  options.payload_bytes = 16;
  auto prober = MakeProber(thread, options);
  CHECK_TRUE(prober != nullptr);

  Outcome outcome;
  UVPP_GO(thread.loop(), RunUdp(prober.get(), target, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(outcome.report.ok);
  CHECK_EQ(outcome.report.status, 0);
  CHECK_EQ(outcome.report.sent, 3u);
  CHECK_EQ(outcome.report.received, 3u);
  CHECK_EQ(outcome.report.lost, 0u);
  CHECK_TRUE(outcome.report.bytes >= 3u * 16u);
  CHECK_TRUE(outcome.report.rtt_min_ns > 0);
  CHECK_TRUE(outcome.report.rtt_avg_ns >= outcome.report.rtt_min_ns);
  CHECK_TRUE(outcome.report.rtt_max_ns >= outcome.report.rtt_avg_ns);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(probe, dns_resolves_localhost) {
  LoopThread thread("uvpp.probe.dns");
  CHECK_EQ(thread.Start(), 0);
  auto prober = MakeProber(thread, uvpp::probe::Options{});
  CHECK_TRUE(prober != nullptr);
  Outcome outcome;
  UVPP_GO(thread.loop(), RunDns(prober.get(), "localhost", "80", &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
#if defined(UVPP_HAS_DNS)
  CHECK_TRUE(outcome.report.ok);
  CHECK_EQ(outcome.report.status, 0);
  CHECK_TRUE(outcome.report.bytes > 0);
#else
  CHECK_EQ(outcome.report.status, UV_ENOTSUP);
  CHECK_TRUE(outcome.report.capability_unavailable);
#endif
  thread.Stop();
  thread.Join();
}

UVPP_TEST(probe, tls_handshake_with_trusted_ca) {
#if defined(UVPP_HAS_TLS)
  LoopThread thread("uvpp.probe.tls");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<TcpListener> listener;
  uvpp::SessionSet sessions;
  thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (!created) return;
    listener = *created;
    auto context = uvpp_test::ServerTlsContext();
    UVPP_GO(thread.loop(),
            uvpp::Serve(listener, sessions,
                        [context](std::shared_ptr<uvpp::Stream> raw) -> Task<void> {
                          int error = 0;
                          auto tls = uvpp::TlsStream::Create(std::move(raw), context, &error);
                          if (!tls) co_return;
                          auto handshake = co_await tls->Handshake();
                          if (handshake) co_await uvpp::SleepFor(50ms);
                          tls->Close();
                          co_return;
                        }));
  });
  CHECK_TRUE(listener != nullptr);
  const Endpoint target = Endpoint::LoopbackIpv4(listener->handle()->Local().port());

  uvpp::probe::Options options;
  options.ca_pem = uvpp_test::kTestCertificatePem;
  options.verify_peer = true;
  auto prober = MakeProber(thread, options);
  CHECK_TRUE(prober != nullptr);
  Outcome outcome;
  UVPP_GO(thread.loop(), RunTls(prober.get(), target, "localhost", &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(outcome.report.ok);
  CHECK_EQ(outcome.report.status, 0);
  CHECK_TRUE(outcome.report.duration_ns > 0);
  thread.Stop();
  thread.Join();
#else
  LoopThread thread("uvpp.probe.tls.off");
  CHECK_EQ(thread.Start(), 0);
  auto prober = MakeProber(thread, uvpp::probe::Options{});
  CHECK_TRUE(prober != nullptr);
  Outcome outcome;
  UVPP_GO(thread.loop(), RunTls(prober.get(), Endpoint::LoopbackIpv4(443), "", &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_EQ(outcome.report.status, UV_ENOTSUP);
  CHECK_TRUE(outcome.report.capability_unavailable);
  thread.Stop();
  thread.Join();
#endif
}

UVPP_TEST(probe, http_reports_status_and_body_bytes) {
#if defined(UVPP_HAS_HTTP) && defined(UVPP_HAS_DNS)
  LoopThread thread("uvpp.probe.http");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<TcpListener> listener;
  uvpp::SessionSet sessions;
  CHECK_TRUE(StartHttpStatus(thread, 200, "ok", &listener, &sessions));
  const unsigned short port = listener->handle()->Local().port();
  auto prober = MakeProber(thread, uvpp::probe::Options{});
  CHECK_TRUE(prober != nullptr);

  Outcome outcome;
  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/probe";
  UVPP_GO(thread.loop(), RunHttp(prober.get(), url, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(outcome.report.ok);
  CHECK_EQ(outcome.report.status, 0);
  CHECK_EQ(outcome.report.http_status, 200);
  CHECK_EQ(outcome.report.bytes, 2u);
  thread.Stop();
  thread.Join();
#else
  CHECK_TRUE(true);
#endif
}

UVPP_TEST(probe, http_error_status_is_not_ok) {
#if defined(UVPP_HAS_HTTP) && defined(UVPP_HAS_DNS)
  LoopThread thread("uvpp.probe.http404");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<TcpListener> listener;
  uvpp::SessionSet sessions;
  CHECK_TRUE(StartHttpStatus(thread, 404, "no", &listener, &sessions));
  const unsigned short port = listener->handle()->Local().port();
  auto prober = MakeProber(thread, uvpp::probe::Options{});
  CHECK_TRUE(prober != nullptr);
  Outcome outcome;
  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/missing";
  UVPP_GO(thread.loop(), RunHttp(prober.get(), url, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(!outcome.report.ok);
  CHECK_EQ(outcome.report.http_status, 404);
  CHECK_EQ(outcome.report.status, 0);
  thread.Stop();
  thread.Join();
#else
  CHECK_TRUE(true);
#endif
}

UVPP_TEST(probe, icmp_reports_capability_unavailable_when_disabled) {
  LoopThread thread("uvpp.probe.icmp");
  CHECK_EQ(thread.Start(), 0);
  auto prober = MakeProber(thread, uvpp::probe::Options{});
  CHECK_TRUE(prober != nullptr);
  const auto caps = uvpp::probe::DetectCapabilities();
  Outcome outcome;
  UVPP_GO(thread.loop(), RunIcmp(prober.get(), "127.0.0.1", &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  if (!caps.icmp) {
    CHECK_EQ(outcome.report.status, UV_ENOTSUP);
    CHECK_TRUE(outcome.report.capability_unavailable);
  } else {
    CHECK_EQ(outcome.report.status, UV_ENOTSUP);
    CHECK_TRUE(outcome.report.capability_unavailable);
  }
  thread.Stop();
  thread.Join();
}