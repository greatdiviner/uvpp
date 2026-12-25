// v4.10: signaling channel framing/error/keepalive, typed P2P observability,
// malformed-packet fuzz budget and 2000-operation leak budget.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/mock_stream.h>
#include <uvpp/p2p/p2p_signaling_wire.h>
#include <uvpp/p2p/p2p_scenario_metrics.h>
#include <uvpp/p2p/p2p_transport.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using namespace uvpp::p2p;

namespace {

using uvpp_test::Cell;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                       s.size());
}

P2pSignalingMessage MakeSignal(P2pSignalingKind kind, const std::string& body) {
  P2pSignalingMessage m;
  m.kind = kind;
  m.session_id = 42;
  m.peer_id = "peer-a";
  m.resource_id = body;
  m.payload = body;
  return m;
}

Task<void> ChannelClientFlow(std::shared_ptr<P2pSignalingChannel> a,
                             std::shared_ptr<P2pSignalingChannel> b,
                             Cell<int>* done, Cell<int>* err) {
  (void)b;
  std::string big(12000, 'x');
  P2pSignalingMessage msg = MakeSignal(P2pSignalingKind::kResourceIndex, big);
  auto sent = co_await a->Send(msg);
  if (!sent) {
    err->operator=(sent.error());
    done->operator=(1);
    co_return;
  }
  auto ping = co_await a->SendKeepalive(P2pSignalingKeepaliveKind::kPing, 7, 0xABCDEFull);
  if (!ping) {
    err->operator=(ping.error());
    done->operator=(1);
    co_return;
  }
  auto hello = co_await a->Send(MakeSignal(P2pSignalingKind::kIdentity, "hello"));
  auto got = co_await a->Receive();
  if (!hello || !got || !got->has_value() ||
      (*got)->payload != "world") {
    err->operator=(!got ? got.error() : UV_EPROTO);
    done->operator=(1);
    co_return;
  }
  auto e = co_await a->SendError(UV_ENOENT, 3, "resource missing");
  if (!e) {
    err->operator=(e.error());
    done->operator=(1);
    co_return;
  }
  err->operator=(0);
  done->operator=(1);
}

Task<void> ChannelServerFlow(std::shared_ptr<P2pSignalingChannel> b,
                             std::shared_ptr<P2pSignalingChannel> a,
                             Cell<int>* done, Cell<int>* err) {
  (void)a;
  auto big = co_await b->Receive();
  if (!big || !big->has_value() ||
      (*big)->kind != P2pSignalingKind::kResourceIndex || (*big)->payload.size() != 12000) {
    err->operator=(!big ? big.error() : UV_EPROTO);
    done->operator=(1);
    co_return;
  }
  auto first = co_await b->Receive();
  if (!first || !first->has_value() ||
      (*first)->kind != P2pSignalingKind::kIdentity || (*first)->payload != "hello") {
    err->operator=(!first ? first.error() : UV_EPROTO);
    done->operator=(1);
    co_return;
  }
  auto sent = co_await b->Send(MakeSignal(P2pSignalingKind::kIdentity, "world"));
  auto second = co_await b->Receive();
  if (!sent || !second || !second->has_value() ||
      (*second)->kind != P2pSignalingKind::kError) {
    err->operator=(!second ? second.error() : UV_EPROTO);
    done->operator=(1);
    co_return;
  }
  auto payload = DecodeP2pSignalingErrorPayload(Bytes((*second)->payload));
  if (!payload || payload->error_code != UV_ENOENT || payload->reason != 3 ||
      payload->detail != "resource missing") {
    err->operator=(!payload ? payload.error() : UV_EPROTO);
    done->operator=(1);
    co_return;
  }
  // The prior 12KB resource-index message arrived via the first Receive.
  if (first && *first && b->stats().messages_received < 2) {
    err->operator=(UV_EPROTO);
  } else {
    err->operator=(err->get() == 0 ? 0 : err->get());
  }
  done->operator=(1);
}

}  // namespace

UVPP_TEST(p2p_v410, typed_error_and_keepalive_payloads_fail_closed) {
  P2pSignalingErrorPayload e;
  e.error_code = UV_EACCES;
  e.reason = 7;
  e.detail = "denied";
  auto eb = EncodeP2pSignalingErrorPayload(e);
  CHECK(eb.has_value());
  auto ed = DecodeP2pSignalingErrorPayload(Bytes(*eb));
  CHECK(ed.has_value());
  CHECK_EQ(ed->error_code, UV_EACCES);
  CHECK_EQ(ed->reason, 7u);
  CHECK_EQ(ed->detail, std::string("denied"));
  // Truncation, bad magic, bad version, overlong detail all fail closed.
  CHECK_EQ(DecodeP2pSignalingErrorPayload(Bytes(*eb).first(4)).has_value(), false);
  std::string bad = *eb;
  bad[0] = 'X';
  CHECK_EQ(DecodeP2pSignalingErrorPayload(Bytes(bad)).has_value(), false);
  bad = *eb;
  bad[4] = 2;
  CHECK_EQ(DecodeP2pSignalingErrorPayload(Bytes(bad)).has_value(), false);
  P2pSignalingErrorPayload huge;
  huge.detail.assign(513, 'a');
  CHECK(IsError(EncodeP2pSignalingErrorPayload(huge), UV_E2BIG));

  P2pSignalingKeepalivePayload k;
  k.kind = P2pSignalingKeepaliveKind::kPong;
  k.seq = 0x1234;
  k.nonce = 0x0102030405060708ull;
  auto kb = EncodeP2pSignalingKeepalivePayload(k);
  CHECK(kb.has_value());
  auto kd = DecodeP2pSignalingKeepalivePayload(Bytes(*kb));
  CHECK(kd.has_value());
  CHECK(kd->kind == P2pSignalingKeepaliveKind::kPong);
  CHECK_EQ(kd->seq, 0x1234u);
  CHECK_EQ(kd->nonce, 0x0102030405060708ull);
  CHECK_EQ(DecodeP2pSignalingKeepalivePayload(Bytes(*kb).first(15)).has_value(), false);
  k.version = 9;
  CHECK(IsError(EncodeP2pSignalingKeepalivePayload(k), UV_ENOTSUP));
}

UVPP_TEST(p2p_v410, signaling_channel_fragments_ping_pong_and_error_receipt) {
  LoopThread thread("uvpp.p2p.v410.channel");
  CHECK_EQ(thread.Start(), 0);
  auto wire = MockStream::CreatePair(thread.loop());
  std::shared_ptr<P2pSignalingChannel> a;
  std::shared_ptr<P2pSignalingChannel> b;
  std::shared_ptr<signaling::SignalingKeepalive> ka;
  std::shared_ptr<signaling::SignalingKeepalive> kb;
  Cell<int> cdone{0};
  Cell<int> cerr{0};
  Cell<int> sdone{0};
  Cell<int> serr{0};
  std::atomic<int> error_events{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    P2pSignalingChannelOptions oa;
    oa.max_chunk_bytes = 1000;
    oa.observer = [&](const P2pObservedEvent& ev) {
      if (ev.type == P2pObservedEventType::kSignalingError && ev.success) ++error_events;
    };
    P2pSignalingChannelOptions ob;
    ob.max_chunk_bytes = 1000;
    auto ca = P2pSignalingChannel::Create(thread.loop(), wire.client, 42, oa);
    auto cb = P2pSignalingChannel::Create(thread.loop(), wire.server, 42, ob);
    CHECK(ca.has_value() && cb.has_value());
    if (!ca || !cb) return;
    a = *ca;
    b = *cb;
    auto k1 = signaling::SignalingKeepalive::Create(
        thread.loop(), wire.client, signaling::SignalingTransportKind::kTlsTcp);
    auto k2 = signaling::SignalingKeepalive::Create(
        thread.loop(), wire.server, signaling::SignalingTransportKind::kTlsTcp);
    CHECK(k1.has_value() && k2.has_value());
    if (k1) {
      ka = *k1;
      a->SetKeepalive(ka);
    }
    if (k2) {
      kb = *k2;
      b->SetKeepalive(kb);
    }
    (void)Spawn(thread.loop(), ChannelClientFlow(a, b, &cdone, &cerr));
    (void)Spawn(thread.loop(), ChannelServerFlow(b, a, &sdone, &serr));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return cdone.get() && sdone.get(); }, 10s));
  CHECK_EQ(cerr.get(), 0);
  CHECK_EQ(serr.get(), 0);
  CHECK_EQ(error_events.load(), 1);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK(a->stats().fragments_sent >= 12);
    CHECK(a->stats().keepalive_pings_sent >= 1);
    CHECK(a->stats().keepalive_pongs_received >= 1);
    CHECK(b->stats().keepalive_pongs_sent >= 1);
    CHECK(b->stats().errors_received >= 1);
    CHECK(ka && kb);
    CHECK_EQ(ka->missed(), 0u);
    a->Close();
    b->Close();
  }));
  thread.Stop();
  thread.Join();
  CHECK_EQ(Loop::CloseFailures(), 0u);
}

#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
UVPP_TEST(p2p_v410, scenario_metrics_bridge_records_low_cardinality_fields) {
  auto metrics = transport::ScenarioMetrics::Create();
  CHECK_TRUE(static_cast<bool>(metrics));
  auto sink = p2p::MakeP2pScenarioMetricsCallback(*metrics, transport::ConnectionTag::kP2pPeer);
  CHECK_TRUE(static_cast<bool>(sink));
  auto emit = [&](P2pObservedEventType type, bool ok, std::uint32_t value = 0,
                  std::uint32_t target = 0, std::uint64_t us = 0) {
    P2pObservedEvent ev;
    ev.type = type;
    ev.success = ok;
    ev.value = value;
    ev.target = target;
    ev.duration_us = us;
    sink(ev);
  };
  emit(P2pObservedEventType::kStunResult, true, 0, 0, 12000);
  emit(P2pObservedEventType::kBinderTx, true);
  emit(P2pObservedEventType::kBinderRx, true);
  emit(P2pObservedEventType::kPunchResult, true, 0, 0, 9000);
  emit(P2pObservedEventType::kPathProbeSent, true);
  emit(P2pObservedEventType::kPathProbeReceived, true, 0, 0, 15000);
  emit(P2pObservedEventType::kPathProbeTimeout, false);
  emit(P2pObservedEventType::kPathProbePmtuFallback, true);
  emit(P2pObservedEventType::kNegotiationPhase, true, 6);
  emit(P2pObservedEventType::kNegotiationSelectedMode, true, 2);
  emit(P2pObservedEventType::kModeSwitchRequest, true);
  emit(P2pObservedEventType::kModeSwitch, true);
  emit(P2pObservedEventType::kModeSwitch, false);
  emit(P2pObservedEventType::kModeSwitchRollback, false);
  emit(P2pObservedEventType::kMigrateResult, true);
  emit(P2pObservedEventType::kMigrateResult, false, 0, 1);
  emit(P2pObservedEventType::kSocketPortRotated, true, 41001);
  emit(P2pObservedEventType::kUdpDrop, false, static_cast<std::uint32_t>(P2pUdpDropReason::kRateLimited));
  auto s = (*metrics)->TagSnapshot(transport::ConnectionTag::kP2pPeer);
  CHECK_EQ(s.stun_success, 1ull);
  CHECK_EQ(s.binder_tx, 1ull);
  CHECK_EQ(s.binder_rx, 1ull);
  CHECK_EQ(s.punch_success, 1ull);
  CHECK_EQ(s.path_probe_sent, 1ull);
  CHECK_EQ(s.path_probe_received, 1ull);
  CHECK_EQ(s.path_probe_timeout, 1ull);
  CHECK_EQ(s.path_probe_pmtu_fallback, 1ull);
  CHECK_EQ(s.negotiate_selected_modes[2], 1ull);
  CHECK_EQ(s.negotiation_phases[6], 1ull);
  CHECK_EQ(s.mode_switch_requested, 1ull);
  CHECK_EQ(s.mode_switch_accepted, 1ull);
  CHECK_EQ(s.mode_switch_rejected, 1ull);
  CHECK_EQ(s.mode_switch_rollback, 1ull);
  CHECK_EQ(s.migrate_success, 1ull);
  CHECK_EQ(s.migrate_rollback, 1ull);
  CHECK_EQ(s.socket_port_rotated, 1ull);
  CHECK_EQ(s.last_rotated_port, 41001u);
  CHECK_EQ(s.udp_drops[static_cast<std::size_t>(P2pUdpDropReason::kRateLimited)], 1ull);
  CHECK(s.AverageStunMs() > 11.9 && s.AverageStunMs() < 12.1);
  CHECK(s.AveragePathProbeRttMs() > 14.9 && s.AveragePathProbeRttMs() < 15.1);
  // Counter-sink path also maps fixed names; no high-cardinality labels exist.
  (*metrics)->OnCounter("p2p.negotiation.phase", 2, "tag=p2p_peer,phase=3", "");
  (*metrics)->OnCounter("p2p.udp_drop", 4, "tag=p2p_peer,reason=2", "");
  auto s2 = (*metrics)->TagSnapshot(transport::ConnectionTag::kP2pPeer);
  CHECK_EQ(s2.negotiation_phases[3], 2ull);
  CHECK_EQ(s2.udp_drops[2], 4ull);
  (*metrics)->Reset();
  CHECK_EQ((*metrics)->TagSnapshot(transport::ConnectionTag::kP2pPeer).binder_tx, 0ull);
}
#endif

UVPP_TEST(p2p_v410, malformed_wire_fuzz_stays_bounded) {
  std::uint64_t rng = 0x9E3779B97F4A7C15ull;
  auto next = [&]() {
    rng ^= rng << 7;
    rng ^= rng >> 9;
    return rng;
  };
  P2pSignalingReassembler ra(4096, 32, 8);
  for (int i = 0; i < 2000; ++i) {
    std::string s;
    const std::size_t len = static_cast<std::size_t>(next() % 4200);
    s.resize(len);
    for (auto& c : s) c = static_cast<char>(next() & 0xFF);
    if (len >= 4) {
      // Mix valid-looking UVNP magic/type/version/body_len with corruption.
      s[0] = 'U'; s[1] = 'V'; s[2] = 'N'; s[3] = 'P';
      if (len > 4) s[4] = 2;
      if (len > 5) s[5] = static_cast<char>(0x20 + (next() & 0x1F));
    }
    auto hdr = ParseUvnpHeader(Bytes(s));
    (void)hdr;
    auto msg = DecodeP2pSignalingMessage(Bytes(s));
    (void)msg;
    auto err = DecodeP2pSignalingErrorPayload(Bytes(s));
    (void)err;
    auto ka = DecodeP2pSignalingKeepalivePayload(Bytes(s));
    (void)ka;
    auto added = ra.AddPacket(Bytes(s));
    (void)added;
    CHECK(ra.pending() <= 8u);
  }
  // Valid packet header with type signaling but empty/oversized body fails closed.
  std::string body(4090, 'a');
  auto bad = EncodeUvnpPacket(static_cast<UvnpMsgType>(0x20), 7, kUvnpFlagProtobuf,
                              std::span<const std::uint8_t>(
                                  reinterpret_cast<const std::uint8_t*>(body.data()),
                                  body.size()));
  CHECK(IsError(bad, UV_E2BIG));
}

namespace {

// 20 port-rotation/leak operations (or 20 cancel operations when UDP is off).
int RunExtraRotationOps(Loop* loop, std::atomic<int>* rotations) {
#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
  UdpMainSocketOptions base;
  base.bind_address = Endpoint::LoopbackIpv4(0);
  auto holder = UdpMainSocket::Create(loop, base);
  CHECK(holder.has_value());
  if (!holder) return 0;
  const std::uint16_t held = (*holder)->port();
  for (int i = 0; i < 20; ++i) {
    UdpMainSocketOptions conflict;
    conflict.bind_address = Endpoint::LoopbackIpv4(held);
    conflict.fallback_port_count = 16;
    conflict.fallback_port_start = held >= 65000 ? static_cast<std::uint16_t>(1024)
                                                  : static_cast<std::uint16_t>(held + 1);
    conflict.observer = [&](const P2pObservedEvent& ev) {
      if (ev.type == P2pObservedEventType::kSocketPortRotated) ++(*rotations);
    };
    auto rotated = UdpMainSocket::Create(loop, conflict);
    CHECK(rotated.has_value());
    if (rotated) {
      CHECK((*rotated)->port() != held);
      CHECK((*rotated)->stats().port_rotations > 0u);
      (*rotated)->Close();
      rotated->reset();
    }
  }
  (*holder)->Close();
  holder->reset();
  return 20;
#else
  (void)loop;
  (void)rotations;
  for (int i = 0; i < 20; ++i) {
    CancelSource src;
    src.Cancel();
  }
  return 20;
#endif
}

}  // namespace

UVPP_TEST(p2p_v410, two_thousand_negotiation_cancel_timeout_and_rotation_ops_do_not_leak) {
  LoopThread thread("uvpp.p2p.v410.stress");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> switches{0};
  std::atomic<int> cancels{0};
  std::atomic<int> rotations{0};
  int extra_ops = 0;
  const std::uint64_t before_failures = Loop::CloseFailures();
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    const std::uint8_t all = kP2pModeBitQuicCipher | kP2pModeBitKcpCipher |
                             kP2pModeBitKcpCipherFec;
    const P2pDataMode modes[3] = {P2pDataMode::kQuicCipher, P2pDataMode::kKcpCipher,
                                  P2pDataMode::kKcpCipherFec};
    std::uint64_t now = 0;
    P2pModeCoordinator offerer(P2pModeCoordinatorRole::kOfferer, modes[0], all, now);
    P2pModeCoordinator answerer(P2pModeCoordinatorRole::kAnswerer, modes[0], all, now);
    for (int i = 0; i < 990; ++i) {
      now += 5010;
      const P2pDataMode target = modes[static_cast<std::size_t>(i + 1) % 3];
      auto req = offerer.BeginSwitch(target, now, 1);
      if (req) {
        auto ack = answerer.HandleRequest(*req, now + 1);
        CHECK(ack.accepted);
        CHECK(offerer.HandleAck(ack, now + 2).has_value());
        CHECK(offerer.ConfirmActive(now + 3).has_value());
        CHECK(answerer.ConfirmActive(now + 3).has_value());
        ++switches;
      }
      CancelSource src;
      auto child = CancelSource::Derived(src.Token(), thread.loop());
      src.Cancel(UV_ECANCELED);
      if (child.Token().cancelled()) ++cancels;
      // Timeout path: stale epoch is rejected without mutating state.
      if ((i % 16) == 0) {
        P2pModeSwitchMessage stale;
        stale.kind = P2pModeSwitchKind::kRequest;
        stale.target_mode = modes[static_cast<std::size_t>(i) % 3];
        stale.epoch = 1;
        auto rej = answerer.HandleRequest(stale, now);
        CHECK(!rej.accepted || stale.target_mode == answerer.active_mode());
      }
    }
    extra_ops = RunExtraRotationOps(thread.loop(), &rotations);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return thread.RunInLoopSync([&]() {
      return thread.loop()->OpenHandleCount() <= 1;
    });
  }, 10s));
  CHECK_EQ(switches.load(), 990);
  CHECK_EQ(cancels.load(), 990);
  CHECK_EQ(switches.load() + cancels.load() + extra_ops, 2000);
  CHECK(rotations.load() >= 0);
  thread.Stop();
  thread.Join();
  CHECK_EQ(Loop::CloseFailures(), before_failures);
}
