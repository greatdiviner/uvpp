// uvpp - multi-worker STUN service (S7): SO_REUSEPORT port sharing, fan-in
// counters, per-source admission, optional MESSAGE-INTEGRITY, Prometheus text.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Udp;
using uvpp::stun::Message;
using uvpp::stun::MessageType;
using uvpp::stun::ResponderSpec;
using uvpp::stun::Service;
using uvpp::stun::ServiceOptions;
using uvpp::stun::ServiceStats;
using uvpp::stun::TransactionId;

TransactionId Transaction(std::uint8_t seed) {
  TransactionId id{};
  for (std::size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<std::uint8_t>(seed + i);
  }
  return id;
}

ResponderSpec LoopbackSpec() {
  ResponderSpec spec;
  spec.primary.bind = Endpoint::LoopbackIpv4(0);
  return spec;
}

/// One loop thread holding N loopback client sockets, each with its own local
/// port (so the kernel hashes them to different reuseport workers).
struct ClientRig {
  LoopThread thread{"uvpp.stun.svc.client"};
  std::vector<std::shared_ptr<Udp>> sockets;
  std::atomic<int> received{0};
  std::atomic<int> non_zero_status{0};

  bool Start(std::size_t count) {
    if (thread.Start() != 0) {
      return false;
    }
    bool ok = true;
    thread.RunInLoopSync([&]() {
      for (std::size_t i = 0; i < count; ++i) {
        int rc = 0;
        auto sock = Udp::Create(thread.loop(), &rc);
        if (!sock || sock->Bind(Endpoint::LoopbackIpv4(0)) < 0) {
          ok = false;
          return;
        }
        sock->RecvStart([this](int status, const Endpoint&, std::string_view) {
          if (status == 0) {
            received.fetch_add(1);
          } else {
            non_zero_status.fetch_add(1);
          }
        });
        sockets.push_back(std::move(sock));
      }
    });
    return ok && !sockets.empty();
  }

  void Send(std::size_t index, const Endpoint& to, std::string_view wire) {
    thread.RunInLoopSync([&]() { sockets[index]->SendTo(to, wire); });
  }

  void SendRequest(std::size_t index, const Endpoint& to, std::uint8_t seed) {
    Message request(MessageType::kBindingRequest, Transaction(seed));
    const std::string wire = request.Encode();
    Send(index, to, wire);
  }

  ~ClientRig() {
    if (thread.IsRunning()) {
      thread.RunInLoopSync([this]() {
        for (auto& sock : sockets) {
          if (sock) {
            sock->RecvStop();
          }
        }
      });
    }
    thread.Stop();
    thread.Join();
  }
};

}  // namespace

UVPP_TEST(stun_service, single_worker_answers_and_counts) {
  ServiceOptions one;
  one.workers = 1;
  auto service = Service::Listen(LoopbackSpec(), one);
  CHECK_TRUE(static_cast<bool>(service));
  CHECK_EQ((*service)->workers(), 1u);
  CHECK_EQ((*service)->closed(), false);
  const Endpoint primary = (*service)->spec().primary.bind;
  CHECK_TRUE(primary.valid());
  CHECK_TRUE(primary.port() != 0);

  ClientRig rig;
  CHECK_TRUE(rig.Start(1));
  rig.SendRequest(0, primary, 0x10);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return rig.received.load() >= 1; }, 10s));
  CHECK_EQ(rig.non_zero_status.load(), 0);

  const ServiceStats stats = (*service)->stats();
  CHECK_EQ(stats.workers, 1u);
  CHECK_EQ(stats.requests, std::size_t{1});
  CHECK_EQ(stats.answered, std::size_t{1});
  CHECK_EQ(stats.answered_ipv4, std::size_t{1});
  CHECK_EQ(stats.answered_ipv6, std::size_t{0});
  CHECK_EQ(stats.malformed, std::size_t{0});
  CHECK_EQ(stats.rate_limited, std::size_t{0});
  CHECK_EQ(stats.unauthorized, std::size_t{0});

  const std::string metrics = (*service)->PrometheusMetrics();
  CHECK_TRUE(metrics.find("stun_binding_total{mapped_family=\"ipv4\",behavior=\"unknown\"} 1") !=
             std::string::npos);
  CHECK_TRUE(metrics.find("stun_binding_total{mapped_family=\"ipv6\",behavior=\"unknown\"} 0") !=
             std::string::npos);
  CHECK_TRUE(metrics.find("stun_requests_total 1") != std::string::npos);
  CHECK_TRUE(metrics.find("stun_rate_limited_total 0") != std::string::npos);
}

UVPP_TEST(stun_service, multi_worker_shares_one_port_and_answers_all) {
  ServiceOptions options;
  options.workers = 3;
  auto service = Service::Listen(LoopbackSpec(), options);
  CHECK_TRUE(static_cast<bool>(service));
  CHECK_EQ((*service)->workers(), 3u);
  const Endpoint primary = (*service)->spec().primary.bind;
  CHECK_TRUE(primary.port() != 0);

  constexpr std::size_t kClients = 12;
  ClientRig rig;
  CHECK_TRUE(rig.Start(kClients));
  for (std::size_t i = 0; i < kClients; ++i) {
    rig.SendRequest(i, primary, static_cast<std::uint8_t>(0x20 + i));
  }
  CHECK_TRUE(uvpp_test::WaitFor([&] { return rig.received.load() >= static_cast<int>(kClients); },
                                10s));
  // Every worker bound the same address/port: the service's worker 0 spec is the
  // shared one, and all replies came back without an error status.
  CHECK_EQ(rig.non_zero_status.load(), 0);

  // Give the counters a beat to settle (they are bumped before the send returns).
  CHECK_TRUE(uvpp_test::WaitFor([&] {
    const ServiceStats s = (*service)->stats();
    return s.requests == kClients && s.answered == kClients;
  }, 10s));
  const ServiceStats stats = (*service)->stats();
  CHECK_EQ(stats.workers, 3u);
  CHECK_EQ(stats.answered_ipv4, kClients);
  CHECK_EQ(stats.malformed, std::size_t{0});
}

UVPP_TEST(stun_service, per_source_rate_limit_drops_silently) {
  ServiceOptions options;
  options.workers = 1;
  options.responder.per_source_pps = 4.0;
  options.responder.per_source_burst = 4.0;
  options.responder.dedup = false;
  auto service = Service::Listen(LoopbackSpec(), options);
  CHECK_TRUE(static_cast<bool>(service));
  const Endpoint primary = (*service)->spec().primary.bind;

  ClientRig rig;
  CHECK_TRUE(rig.Start(1));
  constexpr int kSent = 12;
  for (int i = 0; i < kSent; ++i) {
    rig.SendRequest(0, primary, static_cast<std::uint8_t>(0x40 + i));
  }
  CHECK_TRUE(uvpp_test::WaitFor([&] {
    const ServiceStats s = (*service)->stats();
    return s.answered + s.rate_limited >= static_cast<std::size_t>(kSent);
  }, 10s));

  const ServiceStats stats = (*service)->stats();
  CHECK_EQ(stats.answered, std::size_t{4});
  CHECK_EQ(stats.rate_limited, std::size_t{kSent - 4});
  // Only the admitted requests were answered: a limited packet produces no
  // reply at all (silent drop, no amplification).
  CHECK_TRUE(uvpp_test::WaitFor([&] { return rig.received.load() >= 4; }, 2s));
  CHECK_EQ(rig.received.load(), 4);
}

#if defined(UVPP_HAS_TLS)
UVPP_TEST(stun_service, integrity_secret_rejects_unsigned_and_signs_replies) {
  ServiceOptions options;
  options.workers = 1;
  options.responder.integrity_secret = "s3cr3t";
  auto service = Service::Listen(LoopbackSpec(), options);
  CHECK_TRUE(static_cast<bool>(service));
  const Endpoint primary = (*service)->spec().primary.bind;

  ClientRig rig;
  CHECK_TRUE(rig.Start(1));

  // Unsigned request: dropped silently and counted.
  rig.SendRequest(0, primary, 0x60);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return (*service)->stats().unauthorized >= 1; }, 10s));
  CHECK_EQ((*service)->stats().requests, std::size_t{0});
  CHECK_EQ((*service)->stats().answered, std::size_t{0});
  CHECK_EQ(rig.received.load(), 0);

  // Signed request (SHA-1 key): answered, and the reply verifies under the same key.
  Message request(MessageType::kBindingRequest, Transaction(0x61));
  auto signed_request =
      request.EncodeWithIntegrity(uvpp::stun::IntegrityKey{"s3cr3t", uvpp::stun::IntegrityAlgorithm::kSha1});
  CHECK_TRUE(static_cast<bool>(signed_request));

  std::string reply_wire;
  std::atomic<bool> got_reply{false};
  rig.thread.RunInLoopSync([&]() {
    rig.sockets[0]->RecvStop();
    rig.sockets[0]->RecvStart([&](int status, const Endpoint&, std::string_view data) {
      if (status == 0 && !got_reply.exchange(true)) {
        reply_wire.assign(data.data(), data.size());
      }
    });
  });
  rig.Send(0, primary, *signed_request);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return got_reply.load(); }, 10s));

  auto verified = uvpp::stun::VerifyIntegrity(reply_wire, "s3cr3t");
  CHECK_TRUE(static_cast<bool>(verified));
  CHECK_TRUE(*verified == uvpp::stun::IntegrityAlgorithm::kSha1);
  auto decoded = Message::Decode(reply_wire);
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_TRUE((*decoded).type() == MessageType::kBindingSuccess);
  CHECK_TRUE((*decoded).has_message_integrity());
  CHECK_TRUE((*decoded).transaction() == Transaction(0x61));

  const ServiceStats stats = (*service)->stats();
  CHECK_EQ(stats.unauthorized, std::size_t{1});
  CHECK_EQ(stats.requests, std::size_t{1});
  CHECK_EQ(stats.answered, std::size_t{1});
}
#endif  // UVPP_HAS_TLS

UVPP_TEST(stun_service, close_is_idempotent_and_stats_freeze) {
  auto service = Service::Listen(LoopbackSpec());
  CHECK_TRUE(static_cast<bool>(service));
  const Endpoint primary = (*service)->spec().primary.bind;

  ClientRig rig;
  CHECK_TRUE(rig.Start(1));
  rig.SendRequest(0, primary, 0x70);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return (*service)->stats().answered >= 1; }, 10s));
  const ServiceStats before = (*service)->stats();

  (*service)->Close();
  CHECK_TRUE((*service)->closed());
  (*service)->Close();  // idempotent
  const ServiceStats after = (*service)->stats();
  CHECK_EQ(after.answered, before.answered);
  CHECK_EQ(after.requests, before.requests);
  CHECK_EQ(after.workers, before.workers);
  CHECK_TRUE((*service)->PrometheusMetrics().find("stun_binding_total") != std::string::npos);

  // After close the port is released: a fresh single-worker service can bind it.
  ResponderSpec again;
  again.primary.bind = primary;
  auto rebound = Service::Listen(again);
  CHECK_TRUE(static_cast<bool>(rebound));
  (*rebound)->Close();
}

UVPP_TEST(stun_service, rejects_invalid_spec_and_defaults_workers) {
  ResponderSpec empty;
  auto bad = Service::Listen(empty);
  CHECK_TRUE(uvpp::IsError(bad, UV_EINVAL));

  ServiceOptions defaults;
  CHECK_EQ(defaults.responder.per_source_pps, 2000.0);
  CHECK_EQ(defaults.responder.per_source_burst, 4000.0);
  CHECK_EQ(defaults.responder.global_pps, 0.0);
  CHECK_EQ(defaults.responder.integrity_secret, std::string());

  // workers = 0 means hardware_concurrency clamped to [1, 64]; whatever it is,
  // Listen succeeds and reports a consistent count.
  auto service = Service::Listen(LoopbackSpec());
  CHECK_TRUE(static_cast<bool>(service));
  CHECK_TRUE((*service)->workers() >= 1u && (*service)->workers() <= 64u);
  CHECK_EQ((*service)->workers(), (*service)->stats().workers);
}