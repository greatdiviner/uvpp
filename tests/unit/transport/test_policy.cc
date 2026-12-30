// v3.71: AccessPolicy (CIDR/rate/quota), QosPolicy/BudgetPolicy, SecurityProfile
// (TLS/mTLS profiles, rotation, expiry).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/clock.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"
#if defined(UVPP_HAS_TLS)
#include "test_tls_certificate.h"
#endif

#if defined(UVPP_HAS_TRANSPORT_POLICY) && UVPP_HAS_TRANSPORT_POLICY

using namespace std::chrono_literals;

namespace {

using uvpp::BufferChain;
using uvpp::ByteBufferPool;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MonotonicNanos;
using uvpp::Task;
using uvpp::transport::AccessLease;
using uvpp::transport::AccessPolicy;
using uvpp::transport::AccessPolicyOptions;
using uvpp::transport::AccessPolicyStats;
using uvpp::transport::AccessRequest;
using uvpp::transport::Address;
using uvpp::transport::BudgetPolicy;
using uvpp::transport::BudgetPolicyOptions;
using uvpp::transport::Cidr;
using uvpp::transport::ConnectionTag;
using uvpp::transport::QosPolicy;
using uvpp::transport::QosPolicyOptions;
using uvpp::transport::SecurityProfile;
using uvpp::transport::SecurityProfileOptions;
using uvpp::transport::TrafficPriority;

Address RemoteAt(const char* ip, unsigned short port = 1234) {
  Endpoint endpoint;
  if (std::string(ip).find(':') != std::string::npos) {
    Endpoint::ParseIpv6(ip, port, &endpoint);
  } else {
    Endpoint::ParseIpv4(ip, port, &endpoint);
  }
  return Address::FromEndpoint(endpoint);
}

AccessRequest Request(const char* ip, ConnectionTag tag = ConnectionTag::kClient) {
  AccessRequest request;
  request.remote = RemoteAt(ip);
  request.tag = tag;
  return request;
}

Task<void> HoldProbe(Loop* loop, Endpoint target, std::chrono::milliseconds hold,
                     std::atomic<int>* done, uvpp_test::Cell<int>* status,
                     uvpp_test::Text* reply) {
  int error = 0;
  auto socket = uvpp::Tcp::Create(loop, &error);
  if (!socket) {
    *status = error;
    done->store(1, std::memory_order_release);
    co_return;
  }
  auto stream = uvpp::TcpStream::Create(socket);
  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    *status = connected.error();
    done->store(1, std::memory_order_release);
    co_return;
  }
  auto written = co_await stream->Write("ping\n");
  if (!written) {
    *status = written.error();
    done->store(1, std::memory_order_release);
    co_return;
  }
  auto line = co_await stream->ReadUntil("\n", 4096);
  if (!line) {
    *status = line.error();
    done->store(1, std::memory_order_release);
    co_return;
  }
  reply->assign(line->data(), line->size());
  *status = 0;
  done->store(1, std::memory_order_release);
  if (hold.count() > 0) co_await uvpp::SleepFor(hold);
  stream->Close();
}

BufferChain Slice(const std::shared_ptr<ByteBufferPool>& pool, char ch) {
  auto buffer = pool->Acquire(128);
  buffer->Append(std::string(100, ch));
  return BufferChain(buffer);
}

#if defined(UVPP_HAS_TLS)
Task<void> RunTlsHandshake(std::shared_ptr<uvpp::TlsStream> tls,
                           std::atomic<int>* done, uvpp_test::Cell<int>* status,
                           std::chrono::milliseconds timeout) {
  uvpp::Deadline deadline(Loop::Current(), timeout);
  auto handshake = co_await tls->Handshake(deadline.Token());
  *status = handshake ? 0 : handshake.error();
  done->store(1, std::memory_order_release);
}
#endif

}  // namespace

UVPP_TEST(transport_policy, cidr_parse_and_match_v4_v6_and_mapped) {
  auto v4 = Cidr::Parse("10.0.0.0/8");
  CHECK_TRUE(v4.has_value());
  CHECK_TRUE(v4->Valid());
  CHECK_TRUE(v4->Matches(RemoteAt("10.1.2.3")));
  CHECK_TRUE(!v4->Matches(RemoteAt("192.168.1.1")));
  CHECK_EQ(v4->ToString(), std::string("10.0.0.0/8"));

  auto single = Cidr::Parse("192.168.1.7");
  CHECK_TRUE(single.has_value());
  CHECK_TRUE(single->Matches(RemoteAt("192.168.1.7", 9999)));
  CHECK_TRUE(!single->Matches(RemoteAt("192.168.1.8")));

  auto v6 = Cidr::Parse("2001:db8::/32");
  CHECK_TRUE(v6.has_value());
  CHECK_TRUE(v6->Matches(RemoteAt("2001:db8:abcd::1")));
  CHECK_TRUE(!v6->Matches(RemoteAt("2001:db9::1")));
  // ::ffff:10.0.0.1 is IPv4-mapped and matches an IPv4 CIDR.
  CHECK_TRUE(v4->Matches(RemoteAt("::ffff:10.9.8.7")));
  CHECK_TRUE(!v4->Matches(RemoteAt("::ffff:192.0.2.1")));

  CHECK_EQ(Cidr::Parse("").error(), UV_EINVAL);
  CHECK_EQ(Cidr::Parse("10.0.0.0/33").error(), UV_EINVAL);
  CHECK_EQ(Cidr::Parse("not-an-ip/8").error(), UV_EINVAL);
  CHECK_EQ(Cidr::Parse("10.0.0.0/-1").error(), UV_EINVAL);
  CHECK_EQ(Cidr::Parse("2001:db8::/129").error(), UV_EINVAL);
}

UVPP_TEST(transport_policy, access_acl_allow_deny_and_default_deny) {
  AccessPolicyOptions options;
  options.allowlist.push_back(*Cidr::Parse("10.0.0.0/8"));
  options.denylist.push_back(*Cidr::Parse("10.1.0.0/16"));
  auto created = AccessPolicy::Create(options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  auto policy = *created;

  CHECK_TRUE(policy->CheckAcl(RemoteAt("10.2.3.4")).has_value());
  auto denied = policy->CheckAcl(RemoteAt("10.1.2.3"));
  CHECK_TRUE(!denied.has_value());
  CHECK_EQ(denied.error(), UV_EACCES);
  auto outside = policy->Admit(Request("192.168.1.1"));
  CHECK_EQ(outside.error(), UV_EACCES);
  CHECK_EQ(policy->Stats().acl_denied, 1u);
  CHECK_EQ(policy->ActiveTotal(), 0u);

  AccessPolicyOptions locked = AccessPolicyOptions::AllowlistOnly();
  locked.allowlist.push_back(*Cidr::Parse("127.0.0.0/8"));
  auto locked_result = AccessPolicy::Create(locked);
  CHECK_TRUE(locked_result.has_value());
  if (!locked_result) return;
  CHECK_TRUE((*locked_result)->CheckAcl(RemoteAt("127.0.0.1")).has_value());
  CHECK_EQ((*locked_result)->CheckAcl(RemoteAt("10.0.0.1")).error(), UV_EACCES);

  // Invalid CIDRs are rejected at creation.
  AccessPolicyOptions bad;
  bad.allowlist.push_back(Cidr{});
  CHECK_EQ(AccessPolicy::Create(bad).error(), UV_EINVAL);
  AccessPolicyOptions bad_rate;
  bad_rate.per_ip_rate_per_second = 10.0;
  bad_rate.max_tracked_peers = 0;
  CHECK_EQ(AccessPolicy::Create(bad_rate).error(), UV_EINVAL);
}

UVPP_TEST(transport_policy, access_quota_per_tag_total_and_raii_lease) {
  AccessPolicyOptions options;
  options.max_connections_by_tag = {0, 2, 0, 1};
  options.max_total_connections = 3;
  auto created = AccessPolicy::Create(options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  auto policy = *created;

  auto first = policy->Acquire(Request("10.0.0.1", ConnectionTag::kClient));
  auto second = policy->Acquire(Request("10.0.0.2", ConnectionTag::kClient));
  CHECK_TRUE(first.has_value());
  CHECK_TRUE(second.has_value());
  auto third = policy->Acquire(Request("10.0.0.3", ConnectionTag::kClient));
  CHECK_TRUE(!third.has_value());
  if (!third.has_value()) CHECK_EQ(third.error(), UV_EMFILE);
  CHECK_EQ(policy->Active(ConnectionTag::kClient), 2u);
  CHECK_EQ(policy->Stats().quota_rejected, 1u);

  auto server = policy->Acquire(Request("10.0.0.4", ConnectionTag::kServerToServer));
  CHECK_TRUE(server.has_value());
  CHECK_EQ(policy->ActiveTotal(), 3u);
  // Per-tag cap for server_to_server is 1.
  auto server2 = policy->Admit(Request("10.0.0.5", ConnectionTag::kServerToServer));
  CHECK_EQ(server2.error(), UV_EMFILE);
  // Total cap reached even though P2P tag is unlimited.
  auto p2p = policy->Admit(Request("10.0.0.6", ConnectionTag::kP2pPeer));
  CHECK_EQ(p2p.error(), UV_EMFILE);

  // Releasing one lease makes room immediately.
  first->Reset();
  CHECK_TRUE(!first->active());
  CHECK_EQ(policy->ActiveTotal(), 2u);
  auto p2p_again = policy->Admit(Request("10.0.0.6", ConnectionTag::kP2pPeer));
  CHECK_TRUE(p2p_again.has_value());
  policy->Release(ConnectionTag::kP2pPeer);
  CHECK_EQ(policy->ActiveTotal(), 2u);

  // Move transfers ownership; the moved-from lease must not double-release.
  AccessLease moved = std::move(*second);
  CHECK_TRUE(moved.active());
  CHECK_TRUE(!second->active());
  second->Reset();
  CHECK_EQ(policy->Active(ConnectionTag::kClient), 1u);
  moved.Reset();
  CHECK_EQ(policy->Active(ConnectionTag::kClient), 0u);
  CHECK_EQ(policy->Stats().released, 3u);
}

UVPP_TEST(transport_policy, access_per_ip_and_global_rate_limits) {
  AccessPolicyOptions options;
  options.per_ip_rate_per_second = 2.0;
  options.per_ip_burst = 2.0;
  options.global_rate_per_second = 3.0;
  options.global_burst = 3.0;
  auto created = AccessPolicy::Create(options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  auto policy = *created;
  const std::uint64_t base = MonotonicNanos() + 10'000'000'000ull;

  AccessRequest a1 = Request("10.0.0.1");
  CHECK_TRUE(policy->Admit(a1, base).has_value());
  CHECK_TRUE(policy->Admit(a1, base + 1).has_value());
  auto limited = policy->Admit(a1, base + 2);
  CHECK_TRUE(!limited.has_value());
  if (!limited.has_value()) CHECK_EQ(limited.error(), UV_EAGAIN);
  CHECK_EQ(policy->Stats().rate_limited, 1u);

  // A different source has its own bucket (global still has 1 token).
  AccessRequest b1 = Request("10.0.0.2");
  CHECK_TRUE(policy->Admit(b1, base + 3).has_value());
  auto global_limited = policy->Admit(b1, base + 4);
  CHECK_TRUE(!global_limited.has_value());
  if (!global_limited.has_value()) CHECK_EQ(global_limited.error(), UV_EAGAIN);
  CHECK_EQ(policy->Stats().global_rate_limited, 1u);

  // One second later all buckets refill: global 3 tokens, source A 2, source B 2.
  const std::uint64_t later = base + 1'000'000'000ull;
  CHECK_TRUE(policy->Admit(a1, later).has_value());          // global 2, A 1
  CHECK_TRUE(policy->Admit(b1, later + 1).has_value());      // global 1, B 1
  CHECK_TRUE(policy->Admit(b1, later + 2).has_value());      // global 0, B 0
  auto again = policy->Admit(b1, later + 3);
  CHECK_TRUE(!again.has_value());
  if (!again.has_value()) CHECK_EQ(again.error(), UV_EAGAIN);
  CHECK_EQ(policy->Stats().global_rate_limited, 2u);

  policy->Reset();
  CHECK_EQ(policy->ActiveTotal(), 0u);
  CHECK_EQ(policy->Stats().admitted, 0u);

  // Presets: strict client is tighter than server-to-server.
  auto strict = AccessPolicyOptions::StrictClient();
  auto server = AccessPolicyOptions::ServerToServer();
  CHECK_TRUE(strict.per_ip_rate_per_second > 0.0);
  CHECK_EQ(server.per_ip_rate_per_second, 0.0);
  CHECK_TRUE(server.max_connections_by_tag[3] > strict.max_connections_by_tag[3]);
  CHECK_TRUE(AccessPolicyOptions::Default().default_allow);
}

UVPP_TEST(transport_policy, node_listen_enforces_access_policy_and_releases_lease) {
  AccessPolicyOptions policy_options;
  policy_options.max_connections_by_tag = {0, 1, 0, 0};
  auto policy = AccessPolicy::Create(policy_options);
  CHECK_TRUE(policy.has_value());
  if (!policy) return;

  LoopThread thread("uvpp.policy.node");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::transport::Node> node;
  thread.RunInLoopSync([&]() {
    uvpp::transport::NodeOptions options;
    options.accept_tag = ConnectionTag::kClient;
    options.manager.sweep_interval = 10s;
    options.access_policy = *policy;
    auto created = uvpp::transport::Node::Create(thread.loop(), options);
    if (created) node = *created;
  });
  CHECK_TRUE(node != nullptr);
  if (!node) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::shared_ptr<uvpp::StreamServer> server;
  Endpoint endpoint;
  std::atomic<int> accepted{0};
  thread.RunInLoopSync([&]() {
    auto listened = node->Listen(
        Endpoint::LoopbackIpv4(0),
        [&accepted](std::shared_ptr<uvpp::Stream> stream) -> Task<void> {
          accepted.fetch_add(1, std::memory_order_release);
          for (;;) {
            auto line = co_await stream->ReadUntil("\n", 4096);
            if (!line) co_return;
            auto written = co_await stream->Write(*line);
            if (!written) co_return;
          }
        });
    if (listened) {
      server = *listened;
      endpoint = server->local_endpoint();
    }
  });
  CHECK_TRUE(server != nullptr && endpoint.valid());

  std::atomic<int> hold_done{0};
  uvpp_test::Cell<int> hold_status{-1};
  uvpp_test::Text hold_reply;
  UVPP_GO(thread.loop(), HoldProbe(thread.loop(), endpoint, 250ms, &hold_done,
                                   &hold_status, &hold_reply));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return hold_done.load() == 1; }, 5s));
  CHECK_EQ(hold_status.get(), 0);
  CHECK_EQ(hold_reply.str(), std::string("ping\n"));
  CHECK_EQ((*policy)->Active(ConnectionTag::kClient), 1u);
  CHECK_EQ(accepted.load(), 1);

  // While the first lease is held, a second client is closed before the
  // user handler runs.
  std::atomic<int> blocked_done{0};
  uvpp_test::Cell<int> blocked_status{-1};
  uvpp_test::Text blocked_reply;
  UVPP_GO(thread.loop(), HoldProbe(thread.loop(), endpoint, 0ms, &blocked_done,
                                   &blocked_status, &blocked_reply));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return blocked_done.load() == 1; }, 5s));
  CHECK_TRUE(blocked_status.get() != 0);
  CHECK_EQ(accepted.load(), 1);
  CHECK_EQ((*policy)->Stats().quota_rejected, 1u);

  // After the holding stream closes, its lease is released and a new client
  // is admitted again.
  CHECK_TRUE(uvpp_test::WaitFor([&] { return (*policy)->ActiveTotal() == 0; }, 5s));
  std::atomic<int> next_done{0};
  uvpp_test::Cell<int> next_status{-1};
  uvpp_test::Text next_reply;
  UVPP_GO(thread.loop(), HoldProbe(thread.loop(), endpoint, 0ms, &next_done,
                                   &next_status, &next_reply));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return next_done.load() == 1; }, 5s));
  CHECK_EQ(next_status.get(), 0);
  CHECK_EQ(next_reply.str(), std::string("ping\n"));
  CHECK_EQ(accepted.load(), 2);

  thread.RunInLoopSync([&]() {
    node->Close();
    node.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transport_policy, qos_weights_and_weighted_queue_no_starvation) {
  auto policy_result = QosPolicy::Create(QosPolicyOptions::SignalingFirst());
  CHECK_TRUE(policy_result.has_value());
  if (!policy_result) return;
  auto policy = *policy_result;
  CHECK_TRUE(policy.Classify(TrafficPriority::kSignaling) == uvpp::throttle::Priority::kHigh);
  CHECK_TRUE(policy.Classify(TrafficPriority::kHigh) == uvpp::throttle::Priority::kHigh);
  CHECK_TRUE(policy.Classify(TrafficPriority::kNormal) == uvpp::throttle::Priority::kNormal);
  CHECK_TRUE(policy.Classify(TrafficPriority::kLow) == uvpp::throttle::Priority::kNormal);
  CHECK_TRUE(policy.Classify(TrafficPriority::kBackground) ==
             uvpp::throttle::Priority::kBackground);
  CHECK_EQ(policy.WeightFor(TrafficPriority::kSignaling), 16.0);
  CHECK_EQ(policy.WeightFor(TrafficPriority::kNormal), 2.0);
  CHECK_EQ(policy.WeightFor(TrafficPriority::kBackground), 1.0);
  CHECK_EQ(policy.QueueOptions().weights[0], 16.0);

  auto queue_result = policy.CreateQueue();
  CHECK_TRUE(queue_result.has_value());
  if (!queue_result) return;
  auto queue = std::move(*queue_result);
  auto pool = ByteBufferPool::Create(8);
  for (int i = 0; i < 80; ++i) {
    for (int j = 0; j < 8; ++j) {
      CHECK_TRUE(policy.Push(queue, TrafficPriority::kSignaling, Slice(pool, 'h')).has_value());
    }
    for (int j = 0; j < 2; ++j) {
      CHECK_TRUE(policy.Push(queue, TrafficPriority::kNormal, Slice(pool, 'n')).has_value());
    }
    CHECK_TRUE(policy.Push(queue, TrafficPriority::kBackground, Slice(pool, 'b')).has_value());
  }
  BufferChain out;
  std::uint64_t high = 0, normal = 0, background = 0;
  std::uint64_t first_32_high = 0, first_32_normal = 0, first_32_background = 0;
  std::uint64_t popped = 0;
  while (queue.TryPop(&out)) {
    const std::string flat = out.Flatten();
    CHECK_EQ(flat.size(), std::size_t{100});
    const char ch = flat.empty() ? '?' : flat[0];
    if (ch == 'h') ++high;
    if (ch == 'n') ++normal;
    if (ch == 'b') ++background;
    if (popped < 32) {
      if (ch == 'h') ++first_32_high;
      if (ch == 'n') ++first_32_normal;
      if (ch == 'b') ++first_32_background;
    }
    ++popped;
  }
  CHECK_EQ(popped, std::uint64_t{80 * 11});
  CHECK_EQ(high, std::uint64_t{80 * 8});
  CHECK_EQ(normal, std::uint64_t{80 * 2});
  CHECK_EQ(background, std::uint64_t{80});
  CHECK_TRUE(first_32_high > first_32_normal);
  CHECK_TRUE(first_32_normal > first_32_background);
  CHECK_TRUE(first_32_background > 0);  // background is never starved

  // ConnectionContext overload uses the context priority.
  auto queue2_result = policy.CreateQueue();
  CHECK_TRUE(queue2_result.has_value());
  if (queue2_result) {
    uvpp::transport::ConnectionContext context;
    context.priority = TrafficPriority::kBackground;
    CHECK_TRUE(policy.Push(*queue2_result, context, Slice(pool, 'z')).has_value());
    (void)queue2_result;
  }
  QosPolicyOptions bad;
  bad.weights[0] = 0.0;
  CHECK_EQ(QosPolicy::Create(bad).error(), UV_EINVAL);
}

UVPP_TEST(transport_policy, budget_policy_per_tag_buckets_refund_and_unlimited) {
  BudgetPolicyOptions options;
  options.rate_bytes_per_second[1] = 1000.0;  // client
  options.burst_bytes[1] = 100.0;
  options.rate_bytes_per_second[2] = 500.0;   // p2p
  options.burst_bytes[2] = 200.0;
  // server_to_server index 3 stays unlimited.
  auto created = BudgetPolicy::Create(options);
  CHECK_TRUE(created.has_value());
  if (!created) return;
  auto budget = std::move(*created);
  CHECK_TRUE(budget.Unlimited(ConnectionTag::kServerToServer));
  CHECK_TRUE(!budget.Unlimited(ConnectionTag::kClient));

  const std::uint64_t base = MonotonicNanos() + 1'000'000'000ull;
  CHECK_TRUE(budget.TryConsume(ConnectionTag::kClient, 100, base).has_value());
  auto exhausted = budget.TryConsume(ConnectionTag::kClient, 100, base + 1);
  CHECK_TRUE(!exhausted.has_value());
  if (!exhausted.has_value()) CHECK_EQ(exhausted.error(), UV_EAGAIN);
  CHECK_EQ(budget.Stats().rejected[1], 1u);
  CHECK_EQ(budget.Stats().consumed_bytes[1], 100u);

  // 50 ms at 1000 B/s refills 50 bytes.
  const std::uint64_t wait = budget.NanosUntil(ConnectionTag::kClient, 50, base + 1);
  CHECK_TRUE(wait > 0 && wait <= 50'000'000ull);
  CHECK_TRUE(budget.TryConsume(ConnectionTag::kClient, 50, base + 1 + wait).has_value());
  // Refund returns tokens for a cancelled send.
  budget.Refund(ConnectionTag::kClient, 50, base + 1 + wait);
  CHECK_EQ(budget.Stats().refunded_bytes[1], 50u);
  CHECK_TRUE(budget.TryConsume(ConnectionTag::kClient, 50, base + 1 + wait).has_value());

  // Per-tag buckets are independent.
  CHECK_TRUE(budget.TryConsume(ConnectionTag::kP2pPeer, 200, base).has_value());
  CHECK_EQ(budget.TryConsume(ConnectionTag::kP2pPeer, 1, base).error(), UV_EAGAIN);
  CHECK_TRUE(budget.TryConsume(ConnectionTag::kServerToServer, 10'000'000, base).has_value());
  CHECK_EQ(budget.NanosUntil(ConnectionTag::kServerToServer, 10'000'000, base), 0u);
  // A chunk larger than a finite bucket can never fit.
  CHECK_EQ(budget.NanosUntil(ConnectionTag::kClient, 1000, base + 1), UINT64_MAX);
  CHECK_EQ(budget.TryConsume(ConnectionTag::kClient, 1000, base + 1).error(), UV_EAGAIN);

  BudgetPolicyOptions bad;
  bad.rate_bytes_per_second[0] = -1.0;
  CHECK_EQ(BudgetPolicy::Create(bad).error(), UV_EINVAL);
}

#if defined(UVPP_HAS_TLS)
UVPP_TEST(transport_policy, security_profile_tls_client_server_rotation_and_expiry) {
  using namespace uvpp_test;
  auto server_profile = SecurityProfile::Create(
      SecurityProfileOptions::TlsServer(kTestCertificatePem, kTestPrivateKeyPem));
  CHECK_TRUE(server_profile.has_value());
  if (!server_profile) return;
  CHECK_TRUE((*server_profile)->HasContext());
  CHECK_TRUE(!(*server_profile)->requires_client_certificate());
  CHECK_TRUE(!(*server_profile)->verifies_peer());

  auto client_profile = SecurityProfile::Create(
      SecurityProfileOptions::TlsClient("localhost", kTestCertificatePem));
  CHECK_TRUE(client_profile.has_value());
  if (!client_profile) return;
  CHECK_TRUE((*client_profile)->HasContext());
  CHECK_TRUE((*client_profile)->verifies_peer());
  CHECK_TRUE(!(*client_profile)->requires_client_certificate());

  // Validation failures.
  auto missing_cert =
      SecurityProfile::Create(SecurityProfileOptions::TlsServer("", ""));
  CHECK_EQ(missing_cert.error(), UV_EINVAL);
  auto missing_ca = SecurityProfile::Create(
      SecurityProfileOptions::MutualTlsServer(kTestCertificatePem, kTestPrivateKeyPem, ""));
  CHECK_EQ(missing_ca.error(), UV_EINVAL);
  auto half_cert = SecurityProfile::Create(SecurityProfileOptions::TlsServer(
      kTestCertificatePem, ""));
  CHECK_EQ(half_cert.error(), UV_EINVAL);

  // Expiry report uses injected time; the embedded cert is valid until 2126.
  auto context = (*server_profile)->context();
  CHECK_TRUE(context != nullptr);
  const std::int64_t not_after = context->NotAfterUnix();
  CHECK_TRUE(not_after > 0);
  auto early = (*server_profile)->CheckExpiry(30, not_after - 365 * 86400);
  CHECK_TRUE(early.has_value());
  if (early) {
    CHECK_TRUE(early->tls_available);
    CHECK_TRUE(early->cert_loaded);
    CHECK_TRUE(!early->expiring_soon);
    CHECK_TRUE(early->days_remaining >= 364);
  }
  auto late = (*server_profile)->CheckExpiry(30, not_after - 10 * 86400);
  CHECK_TRUE(late.has_value());
  if (late) {
    CHECK_TRUE(late->expiring_soon);
    CHECK_EQ(late->warning_days, 30);
  }

  // Rotation swaps in a new context and rejects bad PEM without losing the old.
  auto before = (*server_profile)->context();
  auto rotated = (*server_profile)->RotateCertificate(kTestCertificatePem,
                                                      kTestPrivateKeyPem);
  CHECK_TRUE(rotated.has_value());
  auto after = (*server_profile)->context();
  CHECK_TRUE(after != nullptr);
  CHECK_TRUE(after.get() != before.get());
  auto bad_rotation = (*server_profile)->RotateCertificate("not a cert", "not a key");
  CHECK_TRUE(!bad_rotation.has_value());
  CHECK_TRUE((*server_profile)->context().get() == after.get());
}

UVPP_TEST(transport_policy, security_profile_mtls_handshake_success_and_rejection) {
  using namespace uvpp_test;
  auto server = SecurityProfile::Create(SecurityProfileOptions::MutualTlsServer(
      kTestCertificatePem, kTestPrivateKeyPem, kTestCertificatePem));
  CHECK_TRUE(server.has_value());
  auto client = SecurityProfile::Create(SecurityProfileOptions::MutualTlsClient(
      kTestCertificatePem, kTestPrivateKeyPem, kTestCertificatePem, "localhost"));
  CHECK_TRUE(client.has_value());
  if (!server || !client) return;
  CHECK_TRUE((*server)->requires_client_certificate());
  CHECK_TRUE((*server)->verifies_peer());
  CHECK_TRUE(!(*server)->options().certificate_pem.empty());

  LoopThread thread("uvpp.policy.mtls");
  CHECK_EQ(thread.Start(), 0);
  uvpp::MockStream::Pair pair;
  thread.RunInLoopSync([&]() { pair = uvpp::MockStream::CreatePair(thread.loop()); });
  CHECK_TRUE(pair.client != nullptr && pair.server != nullptr);

  std::shared_ptr<uvpp::TlsStream> client_tls;
  std::shared_ptr<uvpp::TlsStream> server_tls;
  thread.RunInLoopSync([&]() {
    int error = 0;
    client_tls = uvpp::TlsStream::Create(pair.client, (*client)->context(), &error);
    CHECK_TRUE(client_tls != nullptr);
    server_tls = uvpp::TlsStream::Create(pair.server, (*server)->context(), &error);
    CHECK_TRUE(server_tls != nullptr);
  });
  CHECK_TRUE(client_tls != nullptr && server_tls != nullptr);
  std::atomic<int> client_done{0};
  std::atomic<int> server_done{0};
  uvpp_test::Cell<int> client_status{-1};
  uvpp_test::Cell<int> server_status{-1};
  UVPP_GO(thread.loop(), RunTlsHandshake(client_tls, &client_done, &client_status, 3s));
  UVPP_GO(thread.loop(), RunTlsHandshake(server_tls, &server_done, &server_status, 3s));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] { return client_done.load() == 1 && server_done.load() == 1; }, 5s));
  CHECK_EQ(client_status.get(), 0);
  CHECK_EQ(server_status.get(), 0);

  // A client without a certificate is rejected by the mTLS server.
  uvpp::MockStream::Pair weak_pair;
  thread.RunInLoopSync([&]() { weak_pair = uvpp::MockStream::CreatePair(thread.loop()); });
  auto weak_client = SecurityProfile::Create(
      SecurityProfileOptions::TlsClient("localhost", kTestCertificatePem));
  CHECK_TRUE(weak_client.has_value());
  if (!weak_client) return;
  std::shared_ptr<uvpp::TlsStream> weak_client_tls;
  std::shared_ptr<uvpp::TlsStream> reject_server_tls;
  thread.RunInLoopSync([&]() {
    int error = 0;
    weak_client_tls = uvpp::TlsStream::Create(weak_pair.client, (*weak_client)->context(), &error);
    reject_server_tls = uvpp::TlsStream::Create(weak_pair.server, (*server)->context(), &error);
    CHECK_TRUE(weak_client_tls != nullptr);
    CHECK_TRUE(reject_server_tls != nullptr);
  });
  std::atomic<int> weak_done{0};
  std::atomic<int> reject_done{0};
  uvpp_test::Cell<int> weak_status{-1};
  uvpp_test::Cell<int> reject_status{-1};
  UVPP_GO(thread.loop(), RunTlsHandshake(weak_client_tls, &weak_done, &weak_status, 600ms));
  UVPP_GO(thread.loop(), RunTlsHandshake(reject_server_tls, &reject_done, &reject_status, 600ms));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] { return weak_done.load() == 1 && reject_done.load() == 1; }, 5s));
  CHECK_TRUE(reject_status.get() != 0);
  CHECK_TRUE(weak_status.get() != 0 || reject_status.get() != 0);
}
#endif  // UVPP_HAS_TLS

#endif  // UVPP_HAS_TRANSPORT_POLICY
