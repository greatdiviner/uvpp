// v4.10: end-to-end P2P negotiation walkthrough on one event loop.
//
//   1. signaling channel: QUIC-TLS / TCP-TLS Happy-Eyeballs race (injected
//      loopback dialers so the example is self-contained), winner cache,
//      Protobuf envelope fragmentation, typed error receipt + keepalive;
//   2. STUN binding against a local RFC 5780 responder;
//   3. one UDP main socket per peer: binder punch + signed Probe/PathSet;
//   4. capability intersection + deterministic selection + negotiation
//      state machine transcript;
//   5. adaptive QUIC/KCP/KCP+FEC hysteresis (policy-level) and coordinated
//      mode_switch over signaling with a capability rejection;
//   6. typed observability folded into ScenarioMetrics by fixed tag buckets.
//
// Production dialers are `SignalingTransportDialers::Default(loop, policy)`;
// the injected ones below only avoid requiring a second TLS/QUIC server in
// this local example.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using namespace uvpp;
using namespace uvpp::p2p;
using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::MockStream;
using uvpp::P2pAnswer;
using uvpp::P2pCandidate;
using uvpp::P2pCapability;
using uvpp::P2pCapabilitySet;
using uvpp::P2pCommit;
using uvpp::P2pDataMode;
using uvpp::P2pLocalEnvironment;
using uvpp::P2pObservedEvent;
using uvpp::P2pObservedEventType;
using uvpp::P2pOffer;
using uvpp::P2pReachability;
using uvpp::P2pSecurityMode;
using uvpp::P2pSelect;
using uvpp::P2pSelectionPolicy;
using uvpp::P2pTransport;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using namespace uvpp::p2p;

#if defined(UVPP_HAS_P2P_QUIC) && UVPP_HAS_P2P_QUIC
constexpr bool kQuicAvailable = true;
#else
constexpr bool kQuicAvailable = false;
#endif
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
constexpr bool kFecAvailable = true;
#else
constexpr bool kFecAvailable = false;
#endif

const char* EventName(P2pObservedEventType t) {
  switch (t) {
    case P2pObservedEventType::kStunResult: return "stun";
    case P2pObservedEventType::kBinderTx: return "binder_tx";
    case P2pObservedEventType::kBinderRx: return "binder_rx";
    case P2pObservedEventType::kPunchResult: return "punch";
    case P2pObservedEventType::kPathProbeSent: return "probe_tx";
    case P2pObservedEventType::kPathProbeReceived: return "probe_rx";
    case P2pObservedEventType::kPathProbeTimeout: return "probe_timeout";
    case P2pObservedEventType::kPathProbeFailed: return "probe_failed";
    case P2pObservedEventType::kPathProbePmtuFallback: return "pmtu_fallback";
    case P2pObservedEventType::kNegotiationPhase: return "negotiate_phase";
    case P2pObservedEventType::kNegotiationSelectedMode: return "selected_mode";
    case P2pObservedEventType::kModeSwitchRequest: return "switch_request";
    case P2pObservedEventType::kModeSwitch: return "switch_result";
    case P2pObservedEventType::kModeSwitchRollback: return "switch_rollback";
    case P2pObservedEventType::kMigrateResult: return "migrate";
    case P2pObservedEventType::kSocketPortRotated: return "port_rotated";
    case P2pObservedEventType::kUdpDrop: return "udp_drop";
    case P2pObservedEventType::kSignalingError: return "signaling_error";
    case P2pObservedEventType::kKeepaliveResult: return "keepalive";
  }
  return "event";
}

std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> ToyMac(std::span<const std::uint8_t> input,
                                                           std::uint64_t seed) {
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
      -> Result<std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes>> { return ToyMac(input, seed); };
  auth.verify = [seed](std::span<const std::uint8_t> input,
                       const std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes>& mac) {
    return ToyMac(input, seed) == mac;
  };
  return auth;
}

P2pCapability Cap(P2pTransport t, P2pSecurityMode s, bool fec = false, std::uint8_t pref = 0) {
  P2pCapability c;
  c.transport = t;
  c.security = s;
  c.supports_migration = true;
  c.supports_fec = fec;
  c.preference = pref;
  return c;
}

P2pCapabilitySet Caps() {
  P2pCapabilitySet caps;
  if (kQuicAvailable) caps.Add(Cap(P2pTransport::kQuic, P2pSecurityMode::kAead, false, 8));
  caps.Add(Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, kFecAvailable, 6));
  caps.Add(Cap(P2pTransport::kTcp, P2pSecurityMode::kTransportNative, false, 3));
  return caps;
}

P2pCandidate Cand(std::uint16_t id, unsigned short port, std::uint8_t mask) {
  P2pCandidate c;
  c.id = id;
  c.endpoint = Endpoint::LoopbackIpv4(port);
  c.transport_mask = mask;
  c.reachability = P2pReachability::kHost;
  c.direct_public = false;
  c.priority = id;
  c.latency_ms = 5;
  return c;
}

P2pLocalEnvironment Env() {
  P2pLocalEnvironment env;
  env.quic_available = kQuicAvailable;
  env.tcp_tls_available = true;
  env.kcp_fec_available = kFecAvailable;
  return env;
}

std::shared_ptr<uvpp::stun::Responder> StartStun(Loop* loop, uvpp::stun::Server* out) {
  for (unsigned port = 43410; port < 43460; ++port) {
    uvpp::stun::ResponderSpec spec;
    spec.primary.bind = Endpoint::FromString(("127.0.0.1:" + std::to_string(port)).c_str());
    spec.alternate_ip.bind = Endpoint::FromString(("127.0.0.2:" + std::to_string(port)).c_str());
    spec.alternate_port.bind = Endpoint::FromString("127.0.0.2:0");
    auto r = uvpp::stun::Responder::Listen(loop, spec);
    if (!r) continue;
    const auto& b = (*r)->spec();
    out->primary = b.primary.bind;
    out->alternate_ip = b.alternate_ip.bind;
    out->alternate_port = b.alternate_port.bind;
    return *r;
  }
  return nullptr;
}

Task<Result<void>> ExerciseSignaling(Loop* loop, P2pEventCallback observer) {
  signaling::SignalingEndpoint endpoint;
  endpoint.server_id = "local-signaling";
  endpoint.quic_endpoint = Endpoint::LoopbackIpv4(443);
  endpoint.tls_endpoint = Endpoint::LoopbackIpv4(443);
  endpoint.server_name = "localhost";
  signaling::SignalingRacePolicy policy;
  policy.connect_timeout = 1s;
  policy.happy_eyeballs_delay = 1ms;
  policy.max_race_rounds = 1;
  policy.backoff_initial = 10ms;
  policy.backoff_max = 50ms;
  std::shared_ptr<MockStream> winner_server;
  signaling::SignalingTransportDialers dialers;
  // Simulated QUIC-TLS dialer (wins at 10ms).
  dialers.quic = [loop, &winner_server](const signaling::SignalingEndpoint&,
                                        signaling::SignalingTransportKind,
                                        CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    auto s = co_await SleepFor(10ms, token);
    if (!s) co_return uvpp::Error(s.error());
    auto pair = MockStream::CreatePair(loop);
    winner_server = pair.server;
    co_return Result<std::shared_ptr<Stream>>{pair.client};
  };
  // Simulated TCP-TLS dialer (would lose at 60ms, cancelled by the winner).
  dialers.tls_tcp = [](const signaling::SignalingEndpoint&,
                       signaling::SignalingTransportKind,
                       CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    auto s = co_await SleepFor(60ms, token);
    if (!s) co_return uvpp::Error(s.error());
    co_return uvpp::Error(UV_ETIMEDOUT);
  };
  auto created = signaling::SignalingTransportDialer::Create(loop, endpoint, policy, dialers,
                                                              std::make_shared<signaling::SignalingTransportCache>());
  if (!created) co_return uvpp::Error(created.error());
  auto dialer = *created;
  auto raced = co_await dialer->Dial();
  if (!raced) co_return uvpp::Error(raced.error());
  std::printf("[1] signaling race: winner=%s quic_wins=%llu tls_wins=%llu cancelled=%llu\n",
              raced->kind == signaling::SignalingTransportKind::kQuic ? "quic-tls" : "tcp-tls",
              static_cast<unsigned long long>(dialer->stats().quic_wins),
              static_cast<unsigned long long>(dialer->stats().tls_tcp_wins),
              static_cast<unsigned long long>(dialer->stats().losing_attempts_cancelled));
  if (!winner_server) co_return uvpp::Error(UV_EPROTO);

  P2pSignalingChannelOptions co;
  co.max_chunk_bytes = 1000;
  co.observer = observer;
  P2pSignalingChannelOptions so = co;
  auto client = P2pSignalingChannel::Create(loop, raced->stream, 0x42, co);
  auto server = P2pSignalingChannel::Create(loop, winner_server, 0x42, so);
  if (!client || !server) co_return uvpp::Error(!client ? client.error() : server.error());

  P2pSignalingMessage identity;
  identity.kind = P2pSignalingKind::kIdentity;
  identity.peer_id = "peer-a";
  identity.token = "ticket-local";
  auto sent = co_await (*client)->Send(identity);
  if (!sent) co_return uvpp::Error(sent.error());
  auto recv = co_await (*server)->Receive();
  if (!recv || !recv->has_value() || (*recv)->peer_id != "peer-a")
    co_return uvpp::Error(UV_EPROTO);

  P2pSignalingMessage index;
  index.kind = P2pSignalingKind::kResourceIndex;
  index.resource_id = "https://cdn.example/f/large-index";
  std::vector<P2pCandidate> candidates;
  for (std::uint16_t i = 1; i <= 8; ++i) {
    candidates.push_back(Cand(i, static_cast<unsigned short>(7000 + i), 0x07));
  }
  for (const auto& c : candidates) {
    P2pCandidateSignal sig;
    sig.session_id = 0x42;
    sig.candidate = c;
    auto bytes = uvpp::EncodeP2pCandidateSignal(sig);
    if (!bytes) co_return uvpp::Error(bytes.error());
    index.extra_tlvs.push_back(P2pTlv{100, 0, *bytes});
  }
  index.payload.assign(6000, 'i');
  sent = co_await (*client)->Send(index);
  if (!sent) co_return uvpp::Error(sent.error());
  recv = co_await (*server)->Receive();
  if (!recv || !recv->has_value() || (*recv)->payload.size() != 6000)
    co_return uvpp::Error(UV_EPROTO);

  auto err = co_await (*client)->SendError(UV_ENOENT, 3, "resource slice missing");
  if (!err) co_return uvpp::Error(err.error());
  auto got_err = co_await (*server)->Receive();
  if (!got_err || !got_err->has_value()) co_return uvpp::Error(UV_EPROTO);
  auto detail = uvpp::DecodeP2pSignalingErrorPayload(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>((*got_err)->payload.data()), (*got_err)->payload.size()));
  if (!detail || detail->error_code != UV_ENOENT) co_return uvpp::Error(UV_EPROTO);

  auto ka = signaling::SignalingKeepalive::Create(loop, winner_server,
                                                  signaling::SignalingTransportKind::kTlsTcp);
  if (ka) (*server)->SetKeepalive(*ka);
  auto ping = co_await (*client)->SendKeepalive(P2pSignalingKeepaliveKind::kPing, 1, 99);
  if (!ping) co_return uvpp::Error(ping.error());
  P2pSignalingMessage tail;
  tail.kind = P2pSignalingKind::kSchedule;
  tail.payload = "done";
  sent = co_await (*client)->Send(tail);
  if (!sent) co_return uvpp::Error(sent.error());
  auto after = co_await (*server)->Receive();  // Ping handled + Pong auto-replied, skipped.
  if (!after || !after->has_value() || (*after)->payload != "done")
    co_return uvpp::Error(UV_EPROTO);
  std::printf("[1] channel: fragments_sent=%llu messages_sent=%llu server_pongs=%llu errors=%llu\n",
              static_cast<unsigned long long>((*client)->stats().fragments_sent),
              static_cast<unsigned long long>((*client)->stats().messages_sent),
              static_cast<unsigned long long>((*server)->stats().keepalive_pongs_sent),
              static_cast<unsigned long long>((*server)->stats().errors_received));
  if (ka) (*ka)->Stop();
  (*client)->Close();
  (*server)->Close();
  co_return Result<void>{};
}

Task<int> RunExample(Loop* loop, std::shared_ptr<uvpp::transport::ScenarioMetrics> metrics,
                     P2pEventCallback observer) {
  std::printf("[0] build: quic=%s kcp=%s fec=%s\n", kQuicAvailable ? "on" : "off",
              "on", kFecAvailable ? "on" : "off");

  auto sig = co_await ExerciseSignaling(loop, observer);
  if (!sig) co_return sig.error();

  // 2) STUN binding against a local responder.
  uvpp::stun::Server stun_server;
  auto responder = StartStun(loop, &stun_server);
  Endpoint reflexive;
  if (responder) {
    auto sc = uvpp::stun::Client::Create(loop, {.timeout = 300ms, .attempts = 2});
    if (sc) {
      const auto t0 = std::chrono::steady_clock::now();
      auto bound = co_await (*sc)->Bind(stun_server);
      const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - t0).count();
      P2pObservedEvent ev;
      ev.type = P2pObservedEventType::kStunResult;
      ev.duration_us = static_cast<std::uint64_t>(us > 0 ? us : 0);
      if (bound) {
        reflexive = *bound;
        ev.success = true;
        observer(ev);
        std::printf("[2] stun: reflexive=%s\n", reflexive.ToString().c_str());
      } else {
        ev.success = false;
        ev.status = bound.error();
        observer(ev);
        std::printf("[2] stun failed: %s\n", uvpp::StrError(bound.error()).c_str());
      }
    }
    responder->Close();
    responder.reset();
  }

  // 3) One UDP main socket per peer + signed binder/probe + PathSet.
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  std::shared_ptr<PathProbe> probe_a;
  std::shared_ptr<PathProbe> probe_b;
  PathSet path_set;
  PathProbeStats probe_stats;
  {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    uo.observer = observer;
    auto sa = UdpMainSocket::Create(loop, uo);
    auto sb = UdpMainSocket::Create(loop, uo);
    if (!sa || !sb) co_return(!sa ? sa.error() : sb.error());
    a = *sa;
    b = *sb;
    PathProbeOptions po;
    po.retry_interval = 50ms;
    po.max_attempts = 2;
    po.check_timeout = 2s;
    po.pair_cooldown = 100ms;
    po.auth = MakeAuth(77);
    po.observer = observer;
    auto pa = PathProbe::Create(loop, a, 0x42, po);
    auto pb = PathProbe::Create(loop, b, 0x42, po);
    if (!pa || !pb) co_return(!pa ? pa.error() : pb.error());
    probe_a = *pa;
    probe_b = *pb;
    CandidatePair pair;
    pair.local_candidate_id = 1;
    pair.remote_candidate_id = 1;
    pair.path_id = MakeP2pPathId(1, 1);
    pair.local = a->local_endpoint();
    pair.remote = b->local_endpoint();
    pair.reachability = P2pReachability::kHost;
    pair.priority = 100;
    auto probed = co_await probe_a->Probe({pair}, {});
    if (!probed) co_return probed.error();
    path_set = std::move(*probed);
    probe_stats = probe_a->stats();
    std::printf("[3] udp: local_ports=%u/%u best=%s rtt=%.2fms binders=%llu probes=%llu\n",
                a->port(), b->port(), path_set.Best() ? "reachable" : "none",
                path_set.Best() ? path_set.Best()->rtt_ms : 0.0,
                static_cast<unsigned long long>(probe_stats.binders_sent),
                static_cast<unsigned long long>(probe_stats.probes_sent));
    probe_a.reset();
    probe_b.reset();
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  }

  // 4) Capability intersection + deterministic selection + machine transcript.
  P2pOffer offer;
  offer.session_id = 0x42;
  offer.nonce = 0x1122334455667788ull;
  offer.expires_ms = 999999999ull;
  offer.local_peer_id = "peer-a";
  offer.key_share = "pub-a";
  offer.capabilities = Caps();
  const std::uint8_t mask = static_cast<std::uint8_t>(
      uvpp::P2pTransportBit(P2pTransport::kKcp) | uvpp::P2pTransportBit(P2pTransport::kTcp) |
      (kQuicAvailable ? uvpp::P2pTransportBit(P2pTransport::kQuic) : 0));
  offer.candidates.push_back(Cand(1, 0, mask));
  offer.modes = uvpp::P2pSupportedDataModes(offer.capabilities, Env());
  P2pAnswer answer;
  answer.session_id = offer.session_id;
  answer.nonce = offer.nonce;
  answer.local_peer_id = "peer-b";
  answer.key_share = "pub-b";
  answer.capabilities = Caps();
  answer.candidates.push_back(Cand(9, 0, mask));
  answer.modes = uvpp::P2pSupportedDataModes(answer.capabilities, Env());
  auto selection = uvpp::SelectP2pPath(offer, answer, P2pSelectionPolicy{}, Env());
  if (!selection) co_return selection.error();
  std::printf("[4] selection: mode=%u transport=%u security=%u path_id=%u\n",
              static_cast<unsigned>(selection->mode), static_cast<unsigned>(selection->transport),
              static_cast<unsigned>(selection->security), selection->path_id);
  P2pSelect select;
  select.session_id = offer.session_id;
  select.mode = selection->mode;
  select.transport = selection->transport;
  select.security = selection->security;
  select.path_id = selection->path_id;
  select.local_candidate_id = selection->local_candidate_id;
  select.remote_candidate_id = selection->remote_candidate_id;
  auto initiator = P2pNegotiationMachine::Create(offer.session_id, true);
  auto responder_m = P2pNegotiationMachine::Create(offer.session_id, false);
  if (!initiator || !responder_m)
    co_return(!initiator ? initiator.error() : responder_m.error());
  (*initiator)->SetObserver(observer);
  (*responder_m)->SetObserver(observer);
  if (!(*initiator)->SendOffer(offer) || !(*responder_m)->ReceiveOffer(offer) ||
      !(*responder_m)->SendAnswer(answer) || !(*initiator)->ReceiveAnswer(answer) ||
      !(*initiator)->SendSelect(select) || !(*responder_m)->ReceiveSelect(select))
    co_return UV_EPROTO;
  P2pCommit commit;
  commit.session_id = offer.session_id;
  commit.mode = selection->mode;
  commit.transport = selection->transport;
  commit.security = selection->security;
  commit.path_id = selection->path_id;
  commit.conv = 0x01020304;
  commit.session_tag = 0xAABBCCDD;
  if (!(*responder_m)->SendCommit(commit) || !(*initiator)->ReceiveCommit(commit))
    co_return UV_EPROTO;
  auto transcript = uvpp::EncodeP2pTranscript(offer, answer, select, commit);
  if (!transcript) co_return transcript.error();
  std::printf("[4] negotiation committed: mode=%u transcript_len=%zu\n",
              static_cast<unsigned>(commit.mode), transcript->size());

  // 5) Adaptive hysteresis (policy-level across all three modes) + coordinated switch.
  const std::uint8_t all = uvpp::kP2pModeBitQuicCipher | uvpp::kP2pModeBitKcpCipher |
                           uvpp::kP2pModeBitKcpCipherFec;
  P2pAdaptiveModeController ctl(P2pDataMode::kQuicCipher, all, 0);
  auto sample = [](double loss, double jitter) {
    P2pLinkMetrics m;
    m.loss_percent = loss;
    m.jitter_ms = jitter;
    m.rtt_ms = 24.0;
    return m;
  };
  std::uint64_t t = 0;
  auto weak = ctl.OnMetrics(sample(10.0, 20.0), t += 6000);
  if (weak.should_switch) ctl.ApplyMode(weak.target_mode, t);
  auto severe = ctl.OnMetrics(sample(24.0, 20.0), t += 6000);
  if (severe.should_switch) ctl.ApplyMode(severe.target_mode, t);
  P2pModeSwitchDecision back;
  for (int i = 0; i < 12; ++i) {
    back = ctl.OnMetrics(sample(1.0, 8.0), t += 1000);
    if (back.should_switch) {
      ctl.ApplyMode(back.target_mode, t);
      break;
    }
  }
  std::printf("[5] adaptive: weak->%u severe->%u return->%u final=%u\n",
              static_cast<unsigned>(weak.target_mode), static_cast<unsigned>(severe.target_mode),
              static_cast<unsigned>(back.target_mode), static_cast<unsigned>(ctl.current_mode()));
  P2pObservedEvent sel_ev;
  sel_ev.type = P2pObservedEventType::kNegotiationSelectedMode;
  sel_ev.success = true;
  sel_ev.value = static_cast<std::uint32_t>(selection->mode);
  sel_ev.target = static_cast<std::uint32_t>(selection->security);
  observer(sel_ev);

  const std::uint8_t common = static_cast<std::uint8_t>(
      uvpp::kP2pModeBitKcpCipher | (kFecAvailable ? uvpp::kP2pModeBitKcpCipherFec : 0));
  P2pModeCoordinator offerer(P2pModeCoordinatorRole::kOfferer, P2pDataMode::kKcpCipher, common, 0);
  P2pModeCoordinator answerer(P2pModeCoordinatorRole::kAnswerer, P2pDataMode::kKcpCipher, common, 0);
  offerer.SetObserver(observer);
  answerer.SetObserver(observer);
  const P2pDataMode target = kFecAvailable ? P2pDataMode::kKcpCipherFec : P2pDataMode::kKcpCipher;
  if (target != offerer.active_mode()) {
    bool accepted = false;
    auto req = offerer.BeginSwitch(target, 10000, 4);
    if (req) {
      auto ack = answerer.HandleRequest(*req, 10001);
      if (ack.accepted && offerer.HandleAck(ack, 10002)) {
        (void)offerer.ConfirmActive(10003);
        (void)answerer.ConfirmActive(10003);
        accepted = true;
      }
    }
    std::printf("[5] mode_switch accepted=%d active=%u\n", accepted ? 1 : 0,
                static_cast<unsigned>(offerer.active_mode()));
  } else {
    // Show capability rejection explicitly when FEC is compiled out.
    P2pModeSwitchMessage req;
    req.kind = P2pModeSwitchKind::kRequest;
    req.target_mode = P2pDataMode::kKcpCipherFec;
    req.epoch = 1;
    auto rej = answerer.HandleRequest(req, 10001);
    std::printf("[5] mode_switch rejected accepted=%d error=%d\n", rej.accepted ? 1 : 0,
                rej.error_code);
  }

  // 6) Summary from ScenarioMetrics (fixed tag bucket, no IP/peer labels).
  auto snap = metrics->TagSnapshot(uvpp::transport::ConnectionTag::kP2pPeer);
  std::printf("[6] metrics: stun_ok=%llu binder_tx=%llu binder_rx=%llu punch_ok=%llu "
              "probe_rx=%llu selected[%zu]=%llu switch_req=%llu switch_ok=%llu switch_rej=%llu\n",
              static_cast<unsigned long long>(snap.stun_success),
              static_cast<unsigned long long>(snap.binder_tx),
              static_cast<unsigned long long>(snap.binder_rx),
              static_cast<unsigned long long>(snap.punch_success),
              static_cast<unsigned long long>(snap.path_probe_received),
              snap.negotiate_selected_modes.size(),
              static_cast<unsigned long long>(
                  snap.negotiate_selected_modes[static_cast<std::size_t>(selection->mode)]),
              static_cast<unsigned long long>(snap.mode_switch_requested),
              static_cast<unsigned long long>(snap.mode_switch_accepted),
              static_cast<unsigned long long>(snap.mode_switch_rejected));
  co_return 0;
}

Task<void> RunAndStop(Loop* loop, std::shared_ptr<uvpp::transport::ScenarioMetrics> metrics,
                      P2pEventCallback observer, int* status) {
  *status = co_await RunExample(loop, metrics, observer);
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) return 1;
  auto created = uvpp::transport::ScenarioMetrics::Create();
  if (!created) return 1;
  auto metrics = *created;
  auto bridge = MakeP2pScenarioMetricsCallback(metrics);
  P2pEventCallback observer = [bridge](const P2pObservedEvent& ev) {
    std::printf("  event: %-16s ok=%d value=%u target=%u status=%d\n", EventName(ev.type),
                ev.success ? 1 : 0, ev.value, ev.target, ev.status);
    if (bridge) bridge(ev);
  };
  int status = -1;
  UVPP_GO(loop.get(), RunAndStop(loop.get(), metrics, observer, &status));
  loop->Run();
  if (status != 0) {
    std::fprintf(stderr, "p2p_negotiate failed: %s\n", uvpp::StrError(status).c_str());
    return 1;
  }
  return 0;
}
