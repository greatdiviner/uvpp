// v4.07: binder + ping/pong path probing, PathSet ranking/cooldown, auth fail
// closed, concurrent pair probing and PMTU ladder fallback.
//
// SPDX-License-Identifier: MIT

#include <array>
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
using uvpp::Error;
using uvpp::IsError;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::P2pReachability;
using uvpp::Result;
using uvpp::Task;
using uvpp::UvnpMsgType;
using uvpp::UvnpProbeMessage;
using namespace uvpp::p2p;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.p2p.path") {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  void RunInLoopSync(const std::function<void()>& fn) { thread_.RunInLoopSync(fn); }

 private:
  LoopThread thread_;
};

std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> ToyMac(
    std::span<const std::uint8_t> input, std::uint64_t seed) {
  std::uint64_t h = 1469598103934665603ull ^ (seed * 0x9E3779B97F4A7C15ull);
  for (std::uint8_t b : input) {
    h ^= b;
    h *= 1099511628211ull;
  }
  std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> mac{};
  for (int i = 0; i < 8; ++i) {
    mac[i] = static_cast<std::uint8_t>((h >> (8 * i)) & 0xFF);
    mac[8 + i] = static_cast<std::uint8_t>(((h >> (8 * i)) & 0xFF) ^ 0xA5);
  }
  return mac;
}

PathProbeAuth MakeAuth(std::uint64_t seed) {
  PathProbeAuth auth;
  auth.sign = [seed](std::span<const std::uint8_t> input)
      -> Result<std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes>> {
    return ToyMac(input, seed);
  };
  auth.verify = [seed](std::span<const std::uint8_t> input,
                       const std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes>& mac) {
    return ToyMac(input, seed) == mac;
  };
  return auth;
}

CandidatePair MakePair(std::uint16_t local, std::uint16_t remote, const Endpoint& remote_ep,
                       bool relay = false, bool direct = true, std::uint32_t priority = 100) {
  CandidatePair pair;
  pair.local_candidate_id = local;
  pair.remote_candidate_id = remote;
  pair.path_id = MakeP2pPathId(local, remote);
  pair.remote = remote_ep;
  pair.relay = relay;
  pair.direct_public = direct;
  pair.priority = priority;
  pair.reachability = direct ? P2pReachability::kDirectPublic : P2pReachability::kRelay;
  return pair;
}

Endpoint Ep() {
  Endpoint ep;
  CHECK_EQ(Endpoint::ParseIpv4("203.0.113.10", 6881, &ep), 0);
  return ep;
}

PathProbeResult ProbeResult(std::uint32_t path_id, bool reachable, double rtt,
                            std::uint32_t attempts, int status = 0) {
  PathProbeResult r;
  r.pair.path_id = path_id;
  r.pair.remote = Ep();
  r.reachable = reachable;
  r.rtt_ms = rtt;
  r.attempts = attempts;
  r.status = status;
  return r;
}

struct ProbeOutcome {
  bool done = false;
  bool ok = false;
  int error = 0;
  PathSet set;
};

struct PmtuOutcome {
  bool done = false;
  bool ok = false;
  int error = 0;
  PathProbeResult result;
};

Task<void> RunProbeTask(std::shared_ptr<PathProbe> probe, std::vector<CandidatePair> pairs,
                        uvpp_test::Guarded<ProbeOutcome>* out) {
  auto r = co_await probe->Probe(pairs, {});
  out->with([&](ProbeOutcome& o) {
    o.done = true;
    if (r) {
      o.ok = true;
      o.set = std::move(*r);
    } else {
      o.ok = false;
      o.error = r.error();
    }
  });
  co_return;
}

Task<void> RunPmtuTask(std::shared_ptr<PathProbe> probe, CandidatePair pair,
                       std::vector<std::size_t> steps, uvpp_test::Guarded<PmtuOutcome>* out) {
  auto r = co_await probe->ProbePmtu(pair, steps, {});
  out->with([&](PmtuOutcome& o) {
    o.done = true;
    if (r) {
      o.ok = true;
      o.result = std::move(*r);
    } else {
      o.ok = false;
      o.error = r.error();
    }
  });
  co_return;
}

Result<std::string> MakeSignedPong(const UvnpProbeMessage& request, std::uint64_t seed) {
  UvnpProbeMessage pong = request;
  pong.flags = static_cast<std::uint16_t>(
      (request.flags & (uvpp::kUvnpFlagNomination | uvpp::kUvnpFlagRelay |
                        uvpp::kUvnpFlagTrickle)) |
      uvpp::kUvnpFlagResponse);
  pong.sent_ms = 1;
  UvnpProbeMessage layout = pong;
  layout.flags = static_cast<std::uint16_t>(layout.flags | uvpp::kUvnpFlagAuthenticated);
  const std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> zeros{};
  auto tmpl = uvpp::EncodeUvnpProbe(layout, zeros);
  if (!tmpl) return Error(tmpl.error());
  const auto input = std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(tmpl->data()),
      tmpl->size() - uvpp::kUvnpProbeMacBytes);
  const auto mac = ToyMac(input, seed);
  return uvpp::EncodeUvnpProbe(pong,
                               std::span<const std::uint8_t>(mac.data(), mac.size()));
}

}  // namespace

UVPP_TEST(p2p_path, path_set_ranks_direct_low_rtt_and_applies_cooldown) {
  PathSet set(30s);
  const std::uint32_t direct_id = MakeP2pPathId(1, 1);
  const std::uint32_t relay_id = MakeP2pPathId(1, 2);
  const std::uint32_t fast_direct_id = MakeP2pPathId(1, 3);
  const auto remote = Ep();
  set.UpsertCandidate(MakePair(1, 1, remote, false, true, 100), 1000);
  set.UpsertCandidate(MakePair(1, 2, remote, true, false, 900), 1000);
  set.UpsertCandidate(MakePair(1, 3, remote, false, true, 50), 1000);
  CHECK_EQ(set.size(), std::size_t{3});

  // Relay has the lowest RTT but must never beat a direct path.
  CHECK(set.RecordProbe(ProbeResult(direct_id, true, 40.0, 1), 1000).has_value());
  CHECK(set.RecordProbe(ProbeResult(relay_id, true, 5.0, 1), 1000).has_value());
  auto best = set.Best();
  CHECK(best != nullptr);
  CHECK_EQ(best->pair.path_id, direct_id);
  CHECK_FALSE(best->relay);

  // A faster direct path wins; attempts include lost probes in the loss rate.
  CHECK(set.RecordProbe(ProbeResult(fast_direct_id, true, 10.0, 4), 1000).has_value());
  const auto* fast = set.Find(fast_direct_id);
  CHECK(fast != nullptr);
  CHECK_EQ(fast->loss_rate, 0.75);
  best = set.Best();
  CHECK(best != nullptr);
  CHECK_EQ(best->pair.path_id, fast_direct_id);
  auto ranked = set.Ranked();
  CHECK_EQ(ranked.size(), std::size_t{3});
  CHECK_EQ(ranked[0]->pair.path_id, fast_direct_id);
  CHECK_EQ(ranked[1]->pair.path_id, direct_id);
  CHECK_EQ(ranked[2]->pair.path_id, relay_id);

  // Failed probe enters cooldown and is excluded from Best()/Ranked().
  CHECK(set.RecordProbe(ProbeResult(fast_direct_id, false, 0.0, 3, UV_ETIMEDOUT), 1000)
            .has_value());
  CHECK(set.InCooldown(fast_direct_id, 1000));
  CHECK(set.InCooldown(fast_direct_id, 30999));
  CHECK_FALSE(set.InCooldown(fast_direct_id, 31000));
  CHECK_EQ(set.Ranked().size(), std::size_t{2});
  best = set.Best();
  CHECK(best != nullptr);
  CHECK_EQ(best->pair.path_id, direct_id);
  CHECK_FALSE(set.Find(fast_direct_id)->reachable);

  // MarkFailed applies cooldown immediately, including for an unknown path.
  set.MarkFailed(direct_id, 2000);
  CHECK(set.InCooldown(direct_id, 2000));
  best = set.Best();
  CHECK(best != nullptr);
  CHECK_EQ(best->pair.path_id, relay_id);
  set.MarkFailed(relay_id, 2000);
  CHECK(set.Best() == nullptr);
  set.MarkFailed(0x00090009u, 2000);
  CHECK(set.InCooldown(0x00090009u, 2000));

  // Validation: zero path id / invalid endpoint rejected.
  PathProbeResult bad;
  bad.pair.remote = Ep();
  CHECK(IsError(set.RecordProbe(bad, 2000), UV_EINVAL));
  bad.pair.path_id = 0x0101;
  bad.pair.remote = Endpoint();
  CHECK(IsError(set.RecordProbe(bad, 2000), UV_EINVAL));
}

UVPP_TEST(p2p_path, probe_pair_reaches_through_binder_and_ping_pong) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  std::shared_ptr<PathProbe> probe_a;
  std::shared_ptr<PathProbe> probe_b;
  uvpp_test::Guarded<ProbeOutcome> outcome;
  std::uint64_t session = 0xABCDEF0123456789ull;

  fixture.RunInLoopSync([&]() {
    auto opts = UdpMainSocketOptions{};
    opts.bind_address = Endpoint::LoopbackIpv4(0);
    auto a_sock = UdpMainSocket::Create(fixture.loop(), opts);
    auto b_sock = UdpMainSocket::Create(fixture.loop(), opts);
    CHECK(a_sock.has_value() && b_sock.has_value());
    if (!a_sock || !b_sock) return;
    a = *a_sock;
    b = *b_sock;

    PathProbeOptions po;
    po.retry_interval = 50ms;
    po.max_attempts = 2;
    po.check_timeout = 1500ms;
    po.pair_cooldown = 100ms;
    po.auth = MakeAuth(42);
    auto pa = PathProbe::Create(fixture.loop(), a, session, po);
    auto pb = PathProbe::Create(fixture.loop(), b, session, po);
    CHECK(pa.has_value() && pb.has_value());
    if (!pa || !pb) return;
    probe_a = *pa;
    probe_b = *pb;

    CandidatePair pair = MakePair(1, 1, b->local_endpoint(), false, true, 123);
    pair.local = a->local_endpoint();
    (void)uvpp::Spawn(fixture.loop(), RunProbeTask(probe_a, {pair}, &outcome));
  });

  CHECK(uvpp_test::WaitFor([&]() {
    return outcome.with([](const ProbeOutcome& o) { return o.done; });
  }));
  outcome.with([&](const ProbeOutcome& o) {
    CHECK(o.ok);
    CHECK_EQ(o.error, 0);
    CHECK_EQ(o.set.size(), std::size_t{1});
    const auto* best = o.set.Best();
    CHECK(best != nullptr);
    if (!best) return;
    CHECK_EQ(best->pair.path_id, MakeP2pPathId(1, 1));
    CHECK(best->reachable);
    CHECK_GE(best->rtt_ms, 0.0);
    CHECK(best->rtt_ms < 1000.0);
    CHECK_GE(best->attempts, std::uint32_t{1});
    CHECK_EQ(best->status, 0);
    CHECK_EQ(best->observed_from.ToString(), b->local_endpoint().ToString());
  });

  PathProbeStats stats_a{};
  PathProbeStats stats_b{};
  fixture.RunInLoopSync([&]() {
    stats_a = probe_a->stats();
    stats_b = probe_b->stats();
    probe_a.reset();
    probe_b.reset();
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  });
  CHECK_GE(stats_a.binders_sent, std::uint64_t{1});
  CHECK_GE(stats_a.probes_sent, std::uint64_t{1});
  CHECK_GE(stats_a.pongs_received, std::uint64_t{1});
  CHECK_GE(stats_b.binders_received, std::uint64_t{1});
  CHECK_GE(stats_b.binders_sent, std::uint64_t{1});
  CHECK_GE(stats_b.probes_received, std::uint64_t{1});
  CHECK_GE(stats_b.pongs_sent, std::uint64_t{1});
  CHECK_EQ(stats_a.auth_failures, std::uint64_t{0});
  CHECK_EQ(stats_b.auth_failures, std::uint64_t{0});
}

UVPP_TEST(p2p_path, bad_mac_is_dropped_and_unreachable_pair_enters_cooldown) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  std::shared_ptr<PathProbe> probe_a;
  std::shared_ptr<PathProbe> probe_b;
  uvpp_test::Guarded<ProbeOutcome> outcome;

  fixture.RunInLoopSync([&]() {
    auto opts = UdpMainSocketOptions{};
    opts.bind_address = Endpoint::LoopbackIpv4(0);
    auto a_sock = UdpMainSocket::Create(fixture.loop(), opts);
    auto b_sock = UdpMainSocket::Create(fixture.loop(), opts);
    CHECK(a_sock.has_value() && b_sock.has_value());
    if (!a_sock || !b_sock) return;
    a = *a_sock;
    b = *b_sock;

    PathProbeOptions pa_opts;
    pa_opts.retry_interval = 30ms;
    pa_opts.max_attempts = 1;
    pa_opts.check_timeout = 500ms;
    pa_opts.pair_cooldown = 200ms;
    pa_opts.auth = MakeAuth(1);
    PathProbeOptions pb_opts = pa_opts;
    pb_opts.auth = MakeAuth(2);  // different k_path seed -> MAC mismatch
    auto pa = PathProbe::Create(fixture.loop(), a, 0x7777, pa_opts);
    auto pb = PathProbe::Create(fixture.loop(), b, 0x7777, pb_opts);
    CHECK(pa.has_value() && pb.has_value());
    if (!pa || !pb) return;
    probe_a = *pa;
    probe_b = *pb;

    CandidatePair pair = MakePair(2, 3, b->local_endpoint(), false, true, 10);
    (void)uvpp::Spawn(fixture.loop(), RunProbeTask(probe_a, {pair}, &outcome));
  });

  CHECK(uvpp_test::WaitFor([&]() {
    return outcome.with([](const ProbeOutcome& o) { return o.done; });
  }));
  const std::uint64_t now_ms = uvpp::MonotonicNanos() / 1'000'000ull;
  outcome.with([&](const ProbeOutcome& o) {
    CHECK(o.ok);
    CHECK_EQ(o.set.size(), std::size_t{1});
    CHECK(o.set.Best() == nullptr);
    const auto* entry = o.set.Find(MakeP2pPathId(2, 3));
    CHECK(entry != nullptr);
    if (!entry) return;
    CHECK_FALSE(entry->reachable);
    CHECK_EQ(entry->status, UV_ETIMEDOUT);
    CHECK_EQ(entry->attempts, std::uint32_t{1});
    CHECK(o.set.InCooldown(entry->pair.path_id, now_ms));
    CHECK_FALSE(o.set.InCooldown(entry->pair.path_id, now_ms + 1000));
  });

  PathProbeStats stats_a{};
  PathProbeStats stats_b{};
  fixture.RunInLoopSync([&]() {
    stats_a = probe_a->stats();
    stats_b = probe_b->stats();
    probe_a.reset();
    probe_b.reset();
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  });
  CHECK_GE(stats_a.probes_sent, std::uint64_t{1});
  CHECK_EQ(stats_a.pongs_received, std::uint64_t{0});
  CHECK_GE(stats_b.probes_received, std::uint64_t{0});
  CHECK_GE(stats_b.auth_failures, std::uint64_t{1});
  CHECK_EQ(stats_b.pongs_sent, std::uint64_t{0});
}

UVPP_TEST(p2p_path, validation_concurrency_limit_and_pmtu_fallback) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  std::shared_ptr<PathProbe> probe_a;
  std::atomic<std::uint64_t> dropped_over_800{0};
  std::uint16_t b_port = 0;

  fixture.RunInLoopSync([&]() {
    auto opts = UdpMainSocketOptions{};
    opts.bind_address = Endpoint::LoopbackIpv4(0);
    auto a_sock = UdpMainSocket::Create(fixture.loop(), opts);
    auto b_sock = UdpMainSocket::Create(fixture.loop(), opts);
    CHECK(a_sock.has_value() && b_sock.has_value());
    if (!a_sock || !b_sock) return;
    a = *a_sock;
    b = *b_sock;
    b_port = b->port();

    PathProbeOptions po;
    po.retry_interval = 40ms;
    po.max_attempts = 2;
    po.check_timeout = 1500ms;
    po.auth = MakeAuth(5);
    CHECK(IsError(PathProbe::Create(fixture.loop(), a, 0, po), UV_EINVAL));
    PathProbeOptions no_auth = po;
    no_auth.auth = {};
    CHECK(IsError(PathProbe::Create(fixture.loop(), a, 0x55, no_auth), UV_EINVAL));
    po.probe_payload_bytes = 5000;
    CHECK(IsError(PathProbe::Create(fixture.loop(), a, 0x55, po), UV_EINVAL));
    po.probe_payload_bytes = 0;

    auto created = PathProbe::Create(fixture.loop(), a, 0x55, po);
    CHECK(created.has_value());
    if (!created) return;
    probe_a = *created;

    // A manual responder for this test: validates the Ping MAC, drops any
    // packet larger than 800 bytes (simulated PMTU limit) and echoes valid Pongs.
    UdpMainSocket* b_raw = b.get();
    b->SetSink(UvnpMsgType::kProbePing,
               [b_raw, &dropped_over_800](const Endpoint& from,
                                          std::span<const std::uint8_t> packet) {
                 auto parsed = uvpp::DecodeUvnpProbe(packet);
                 if (!parsed || !parsed->has_mac) return;
                 auto input = uvpp::UvnpProbeMacInput(packet);
                 if (!input) return;
                 if (ToyMac(*input, 5) != parsed->mac) return;
                 if (packet.size() > 800) {
                   dropped_over_800.fetch_add(1);
                   return;
                 }
                 auto pong = MakeSignedPong(*parsed, 5);
                 if (!pong) return;
                 (void)b_raw->SendPacket(from, *pong);
               });
  });

  // Invalid argument validation through the coroutine entry points.
  uvpp_test::Guarded<ProbeOutcome> empty_out;
  uvpp_test::Guarded<ProbeOutcome> too_many_out;
  uvpp_test::Guarded<PmtuOutcome> too_big_out;
  uvpp_test::Guarded<PmtuOutcome> too_small_out;
  fixture.RunInLoopSync([&]() {
    (void)uvpp::Spawn(fixture.loop(), RunProbeTask(probe_a, {}, &empty_out));
    std::vector<CandidatePair> many;
    for (std::uint16_t i = 0; i < static_cast<std::uint16_t>(uvpp::p2p::PathProbeOptions{}.max_pairs + 1);
         ++i) {
      many.push_back(MakePair(1, static_cast<std::uint16_t>(i + 1), b->local_endpoint()));
    }
    (void)uvpp::Spawn(fixture.loop(), RunProbeTask(probe_a, many, &too_many_out));
    CandidatePair pair = MakePair(3, 4, b->local_endpoint());
    (void)uvpp::Spawn(fixture.loop(), RunPmtuTask(probe_a, pair, {1300}, &too_big_out));
    (void)uvpp::Spawn(fixture.loop(), RunPmtuTask(probe_a, pair, {60}, &too_small_out));
  });
  CHECK(uvpp_test::WaitFor([&]() {
    return empty_out.with([](const ProbeOutcome& o) { return o.done; }) &&
           too_many_out.with([](const ProbeOutcome& o) { return o.done; }) &&
           too_big_out.with([](const PmtuOutcome& o) { return o.done; }) &&
           too_small_out.with([](const PmtuOutcome& o) { return o.done; });
  }));
  empty_out.with([](const ProbeOutcome& o) {
    CHECK_FALSE(o.ok);
    CHECK_EQ(o.error, UV_EINVAL);
  });
  too_many_out.with([](const ProbeOutcome& o) {
    CHECK_FALSE(o.ok);
    CHECK_EQ(o.error, UV_E2BIG);
  });
  too_big_out.with([](const PmtuOutcome& o) {
    CHECK_FALSE(o.ok);
    CHECK_EQ(o.error, UV_E2BIG);
  });
  too_small_out.with([](const PmtuOutcome& o) {
    CHECK_FALSE(o.ok);
    CHECK_EQ(o.error, UV_EINVAL);
  });

  // PMTU ladder: 1200 and 1024 are dropped by the peer, 512 succeeds.
  uvpp_test::Guarded<PmtuOutcome> pmtu_out;
  fixture.RunInLoopSync([&]() {
    CandidatePair pair = MakePair(3, 4, b->local_endpoint());
    pair.local = a->local_endpoint();
    (void)uvpp::Spawn(fixture.loop(), RunPmtuTask(probe_a, pair, {}, &pmtu_out));
  });
  CHECK(uvpp_test::WaitFor([&]() {
    return pmtu_out.with([](const PmtuOutcome& o) { return o.done; });
  }));
  pmtu_out.with([&](const PmtuOutcome& o) {
    CHECK(o.ok);
    CHECK(o.result.reachable);
    CHECK_EQ(o.result.payload_bytes, std::size_t{512 - 20 - 40 - 16});
    CHECK_GE(o.result.rtt_ms, 0.0);
    CHECK(o.result.rtt_ms < 1000.0);
    CHECK_EQ(o.result.observed_from.ToString(), b->local_endpoint().ToString());
  });
  CHECK_GE(dropped_over_800.load(), std::uint64_t{2});

  fixture.RunInLoopSync([&]() {
    probe_a.reset();
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  });
  CHECK_EQ(b_port > 0, true);
}
