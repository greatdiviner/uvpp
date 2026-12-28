// v4.09: P2P data transport abstraction + adaptive mode switching + QUIC/KCP
// single-socket adapters + optional direct-public TCP fast path.
// SPDX-License-Identifier: MIT

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/mock_stream.h>
#include <uvpp/p2p/p2p_signaling_wire.h>
#include <uvpp/p2p/p2p_transport.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using namespace uvpp::p2p;

namespace {

constexpr std::uint8_t kAll = kP2pModeBitQuicCipher | kP2pModeBitKcpCipher |
                              kP2pModeBitKcpCipherFec;

#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
constexpr bool kKcpFecOn = true;
#else
constexpr bool kKcpFecOn = false;
#endif

P2pLinkMetrics M(double loss, double jitter = 1.0) {
  P2pLinkMetrics m;
  m.loss_percent = loss;
  m.jitter_ms = jitter;
  m.rtt_ms = 20.0;
  return m;
}

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
class FakeQuicBackend final : public P2pQuicBackend {
 public:
  Result<void> Attach(P2pQuicBackendContext context) override {
    ctx = std::move(context);
    attached = true;
    stream_ = MockStream::Create(ctx.send ? nullptr : nullptr);
    return Result<void>{};
  }
  Task<Result<void>> Connect(const Endpoint& peer, CancelToken) override {
    if (fail_connect != 0) co_return Error(fail_connect);
    connected = true;
    current_peer = peer;
    stream_ = MockStream::Create(nullptr);
    co_return Result<void>{};
  }
  int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) override {
    last_from = from;
    last_datagram.assign(reinterpret_cast<const char*>(datagram.data()), datagram.size());
    ++received;
    return 0;
  }
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken) override {
    if (fail_migrate != 0) co_return Error(fail_migrate);
    current_peer = new_peer;
    ++migrations;
    co_return Result<void>{};
  }
  void Rollback() noexcept override { ++backend_rollbacks; }
  std::shared_ptr<Stream> stream() const override { return stream_; }
  Endpoint peer_endpoint() const override { return current_peer; }
  P2pQuicBackendStats stats() const override {
    P2pQuicBackendStats s;
    s.migrations = migrations;
    s.rollbacks = backend_rollbacks;
    s.tls13_verified = tls13_verified;
    return s;
  }
  P2pLinkMetrics link_metrics() const override { return link; }
  void Close() override { closed = true; }

  int Send(const Endpoint& to, std::string_view payload) {
    if (!ctx.send) return UV_EINVAL;
    return ctx.send(to, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(payload.data()),
                            payload.size()));
  }

  P2pQuicBackendContext ctx{};
  bool attached = false;
  bool connected = false;
  bool tls13_verified = true;
  bool closed = false;
  int fail_connect = 0;
  int fail_migrate = 0;
  std::uint64_t migrations = 0;
  std::uint64_t backend_rollbacks = 0;
  std::atomic<std::uint64_t> received{0};
  Endpoint current_peer{};
  Endpoint last_from{};
  std::string last_datagram;
  std::shared_ptr<Stream> stream_;
  P2pLinkMetrics link{};
};
#endif

std::size_t WriteQueueSizeFor(const std::shared_ptr<Stream>& s) { return s->WriteQueueSize(); }

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP
class FakeAuthProvider final : public KcpAuthProvider {
 public:
  Result<std::string> DeriveKey(std::string_view) const override {
    return std::string("0123456789abcdef");
  }
  Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                           std::string_view, std::string_view) const override {
    return std::string(reinterpret_cast<const char*>(plaintext.data()), plaintext.size());
  }
  Result<std::string> Open(std::span<const std::uint8_t> sealed,
                           std::string_view, std::string_view) const override {
    return std::string(reinterpret_cast<const char*>(sealed.data()), sealed.size());
  }
};

KcpOptions TestKcpConfig() {
  KcpOptions cfg = KcpOptions::Preset(KcpMode::kFast3);
  cfg.interval_ms = 10;
  cfg.send_window = 64;
  cfg.recv_window = 64;
  return cfg;
}

P2pKcpOptions TestKcpOptions(const Endpoint& peer, std::uint32_t conv) {
  P2pKcpOptions o;
  o.peer = peer;
  o.peer_id = "peer-transport";
  o.session_token = "tok-transport";
  o.conv = conv;
  o.session_tag = 0xCAFEBABEu;
  o.udp_session_id = 0x123456789ABCDEF0ull;
  o.config = TestKcpConfig();
  o.provider = std::make_shared<FakeAuthProvider>();
  return o;
}

#endif


#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
Task<void> ConnectResultHelper(std::shared_ptr<P2pQuicDataTransport> t,
                               uvpp_test::Cell<int>* done) {
  auto r = co_await t->Connect(CancelToken{});
  *done = r.has_value() ? 0 : r.error();
}

Task<void> ConnectQuicTwo(std::shared_ptr<P2pQuicDataTransport> a,
                          std::shared_ptr<P2pQuicDataTransport> b,
                          uvpp_test::Cell<int>* done) {
  auto r = co_await a->Connect(CancelToken{});
  if (!r.has_value()) {
    *done = r.error();
    co_return;
  }
  auto r2 = co_await b->Connect(CancelToken{});
  *done = r2.has_value() ? 0 : r2.error();
}
#endif

Task<void> MigrateTransportOne(std::shared_ptr<P2pDataTransport> t, Endpoint peer,
                               uvpp_test::Cell<int>* done) {
  auto r = co_await t->Migrate(peer, CancelToken{});
  *done = r.has_value() ? 0 : r.error();
}

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP
Task<void> ReadKcpOnce(std::shared_ptr<P2pKcpTransport> t, uvpp_test::Cell<int>* ok,
                       uvpp_test::Cell<int>* done) {
  auto r = co_await t->stream()->Read();
  if (!r) {
    *ok = r.error();
    *done = r.error();
    co_return;
  }
  *ok = (*r == "kcp-payload") ? 0 : 1;
  *done = 0;
}

Task<void> WriteKcpOnce(std::shared_ptr<P2pKcpTransport> t, std::string payload,
                        uvpp_test::Cell<int>* done) {
  auto w = co_await t->stream()->Write(std::string_view(payload));
  if (!w) *done = w.error();
}
#endif

Task<void> RunDirectTcp(P2pDirectTcpOptions opt, Endpoint peer, P2pTcpDialFn dialer,
                        uvpp_test::Cell<int>* outcome, uvpp_test::Cell<int>* error,
                        std::shared_ptr<Stream>* stream) {
  auto r = co_await TryP2pDirectTcp(opt, peer, std::move(dialer), CancelToken{});
  *outcome = static_cast<int>(r.outcome);
  if (error) *error = r.error;
  if (stream) *stream = r.stream;
}

}  // namespace

UVPP_TEST(p2p_transport, adaptive_controller_thresholds_hysteresis_and_capability) {
  CHECK(ClassifyP2pLinkQuality(M(2.9, 29.9)) == P2pLinkQuality::kGood);
  CHECK(ClassifyP2pLinkQuality(M(3.0, 10.0)) == P2pLinkQuality::kMild);
  CHECK(ClassifyP2pLinkQuality(M(1.0, 30.0)) == P2pLinkQuality::kMild);
  CHECK(ClassifyP2pLinkQuality(M(7.9, 79.9)) == P2pLinkQuality::kMild);
  CHECK(ClassifyP2pLinkQuality(M(8.0, 10.0)) == P2pLinkQuality::kWeak);
  CHECK(ClassifyP2pLinkQuality(M(1.0, 80.0)) == P2pLinkQuality::kWeak);
  CHECK(ClassifyP2pLinkQuality(M(20.0, 1.0)) == P2pLinkQuality::kSevere);

  CHECK(ChooseP2pAdaptiveInitialMode(kAll, M(0.5, 5.0)) == P2pDataMode::kQuicCipher);
  CHECK(ChooseP2pAdaptiveInitialMode(kAll, M(25.0, 5.0)) == P2pDataMode::kKcpCipherFec);
  CHECK(ChooseP2pAdaptiveInitialMode(kP2pModeBitKcpCipher, M(0.5, 5.0)) ==
        P2pDataMode::kKcpCipher);
  CHECK(ChooseP2pAdaptiveInitialMode(kP2pModeBitKcpCipher | kP2pModeBitKcpCipherFec,
                                      M(0.5, 5.0)) == P2pDataMode::kKcpCipher);

  // QUIC start -> mild stays -> weak switches at min dwell -> 10s good returns.
  P2pAdaptiveModeController c(P2pDataMode::kQuicCipher, kAll, 0);
  auto d = c.OnMetrics(M(5.0, 40.0), 1000);
  CHECK(!d.should_switch);
  CHECK_EQ(static_cast<int>(d.target_mode), static_cast<int>(P2pDataMode::kQuicCipher));
  d = c.OnMetrics(M(8.0, 10.0), 4000);
  CHECK(!d.should_switch);
  CHECK(d.reason == P2pSwitchReason::kMinDwell);
  d = c.OnMetrics(M(8.0, 10.0), 5000);
  CHECK(d.should_switch);
  CHECK(d.target_mode == P2pDataMode::kKcpCipher);
  CHECK(d.reason == P2pSwitchReason::kLinkWeak);
  c.ApplyMode(P2pDataMode::kKcpCipher, 5000);

  d = c.OnMetrics(M(1.0, 10.0), 10000);
  CHECK(!d.should_switch);
  d = c.OnMetrics(M(1.0, 10.0), 19999);
  CHECK(!d.should_switch);
  d = c.OnMetrics(M(1.0, 10.0), 20000);
  CHECK(d.should_switch);
  CHECK(d.target_mode == P2pDataMode::kQuicCipher);
  CHECK(d.reason == P2pSwitchReason::kQuicHysteresis);
  c.ApplyMode(P2pDataMode::kQuicCipher, 20000);

  // Severe on QUIC -> KCP+FEC at min dwell.
  P2pAdaptiveModeController s(P2pDataMode::kQuicCipher, kAll, 0);
  d = s.OnMetrics(M(25.0, 5.0), 4999);
  CHECK(!d.should_switch && d.reason == P2pSwitchReason::kMinDwell);
  d = s.OnMetrics(M(25.0, 5.0), 5000);
  CHECK(d.should_switch && d.target_mode == P2pDataMode::kKcpCipherFec &&
        d.reason == P2pSwitchReason::kLinkSevere);
  s.ApplyMode(P2pDataMode::kKcpCipherFec, 5000);

  // FEC downgrades to KCP only after 10s continuously below 12% loss.
  d = s.OnMetrics(M(11.9, 5.0), 10000);
  CHECK(!d.should_switch);
  d = s.OnMetrics(M(15.0, 5.0), 12000);  // resets timer
  CHECK(!d.should_switch);
  d = s.OnMetrics(M(11.0, 5.0), 13000);
  CHECK(!d.should_switch);
  d = s.OnMetrics(M(11.0, 5.0), 22999);
  CHECK(!d.should_switch);
  d = s.OnMetrics(M(11.0, 5.0), 23000);
  CHECK(d.should_switch && d.target_mode == P2pDataMode::kKcpCipher &&
        d.reason == P2pSwitchReason::kFecHysteresis);
  s.ApplyMode(P2pDataMode::kKcpCipher, 23000);

  // Capability intersection: no FEC -> severe falls back to KCP; QUIC-only does not switch.
  P2pAdaptiveModeController nofec(P2pDataMode::kQuicCipher,
                                  kP2pModeBitQuicCipher | kP2pModeBitKcpCipher, 0);
  d = nofec.OnMetrics(M(30.0, 1.0), 5000);
  CHECK(d.should_switch && d.target_mode == P2pDataMode::kKcpCipher);

  P2pAdaptiveModeController quic_only(P2pDataMode::kQuicCipher, kP2pModeBitQuicCipher, 0);
  d = quic_only.OnMetrics(M(30.0, 1.0), 5000);
  CHECK(!d.should_switch && d.reason == P2pSwitchReason::kCapabilitySkipped);

  P2pAdaptiveModeController kcp_only(P2pDataMode::kQuicCipher, kP2pModeBitKcpCipher, 0);
  CHECK(kcp_only.current_mode() == P2pDataMode::kKcpCipher);
}

UVPP_TEST(p2p_transport, mode_switch_payload_codec_fail_closed) {
  P2pModeSwitchMessage req;
  req.kind = P2pModeSwitchKind::kRequest;
  req.target_mode = P2pDataMode::kKcpCipher;
  req.reason = 7;
  req.epoch = 0x0102030405060708ull;
  auto enc = EncodeP2pModeSwitchPayload(req);
  CHECK(enc.has_value());
  CHECK_EQ(enc->size(), kP2pModeSwitchPayloadBytes);
  CHECK_EQ(enc->size(), static_cast<std::size_t>(22));
  auto dec = DecodeP2pModeSwitchPayload(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(enc->data()),
                                    enc->size()));
  CHECK(dec.has_value());
  CHECK(dec->version == 1);
  CHECK(dec->kind == P2pModeSwitchKind::kRequest);
  CHECK(dec->target_mode == P2pDataMode::kKcpCipher);
  CHECK_EQ(dec->reason, 7);
  CHECK_EQ(dec->epoch, req.epoch);

  P2pModeSwitchMessage ack;
  ack.kind = P2pModeSwitchKind::kAck;
  ack.target_mode = P2pDataMode::kKcpCipherFec;
  ack.accepted = false;
  ack.error_code = UV_ENOTSUP;
  ack.epoch = 9;
  auto aenc = EncodeP2pModeSwitchPayload(ack);
  CHECK(aenc.has_value());
  auto adec = DecodeP2pModeSwitchPayload(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(aenc->data()),
                                    aenc->size()));
  CHECK(adec.has_value());
  CHECK(adec->kind == P2pModeSwitchKind::kAck);
  CHECK(!adec->accepted);
  CHECK_EQ(adec->error_code, UV_ENOTSUP);

  auto bytes = *enc;
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() - 1))
                .error(),
            UV_EINVAL);
  auto bad = bytes;
  bad[0] = 'X';
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_EINVAL);
  bad = bytes;
  bad[4] = 2;
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_ENOTSUP);
  bad = bytes;
  bad[5] = 9;
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_EINVAL);
  bad = bytes;
  bad[6] = static_cast<std::uint8_t>(P2pDataMode::kTcpDirect);
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_EINVAL);
  bad = bytes;
  bad[7] = 2;
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_EINVAL);
  bad = bytes;
  for (int i = 14; i < 22; ++i) bad[i] = 0;
  CHECK_EQ(DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()))
                .error(),
            UV_EINVAL);
  // The same payload is carried on the reliable signaling channel as kind 8/9.
  P2pSignalingMessage sig;
  sig.kind = P2pSignalingKind::kModeSwitch;
  sig.session_id = 0xABCD;
  sig.peer_id = "peer-tx";
  sig.payload = *enc;
  auto sig_bytes = EncodeP2pSignalingMessage(sig);
  CHECK(sig_bytes.has_value());
  auto sig_dec = DecodeP2pSignalingMessage(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(sig_bytes->data()), sig_bytes->size()));
  CHECK(sig_dec.has_value());
  CHECK(sig_dec->kind == P2pSignalingKind::kModeSwitch);
  CHECK(sig_dec->payload == *enc);
  auto sig_ack = sig;
  sig_ack.kind = P2pSignalingKind::kModeSwitchAck;
  sig_ack.payload = *aenc;
  auto sig_ack_bytes = EncodeP2pSignalingMessage(sig_ack);
  CHECK(sig_ack_bytes.has_value());
  auto sig_ack_dec = DecodeP2pSignalingMessage(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(sig_ack_bytes->data()), sig_ack_bytes->size()));
  CHECK(sig_ack_dec.has_value());
  CHECK(sig_ack_dec->kind == P2pSignalingKind::kModeSwitchAck);

  P2pModeSwitchMessage invalid = req;
  invalid.version = 2;
  CHECK_EQ(EncodeP2pModeSwitchPayload(invalid).error(), UV_ENOTSUP);
  invalid = req;
  invalid.epoch = 0;
  CHECK_EQ(EncodeP2pModeSwitchPayload(invalid).error(), UV_EINVAL);
  invalid = req;
  invalid.target_mode = P2pDataMode::kTcpDirect;
  CHECK_EQ(EncodeP2pModeSwitchPayload(invalid).error(), UV_EINVAL);
}

UVPP_TEST(p2p_transport, coordinator_negotiates_ack_confirm_rollback_and_rejects) {
  P2pModeCoordinator offerer(P2pModeCoordinatorRole::kOfferer, P2pDataMode::kQuicCipher,
                             kAll, 0);
  P2pModeCoordinator answerer(P2pModeCoordinatorRole::kAnswerer, P2pDataMode::kQuicCipher,
                              kAll, 0);

  // Min dwell gate, then request -> ack -> confirm.
  CHECK_EQ(offerer.BeginSwitch(P2pDataMode::kKcpCipher, 4999).error(), UV_EAGAIN);
  auto req = offerer.BeginSwitch(P2pDataMode::kKcpCipher, 5000, 3);
  CHECK(req.has_value());
  CHECK_EQ(req->epoch, static_cast<std::uint64_t>(1));
  CHECK(offerer.switch_pending());
  CHECK_EQ(offerer.BeginSwitch(P2pDataMode::kKcpCipherFec, 6000).error(), UV_EBUSY);
  auto pbytes = EncodeP2pModeSwitchPayload(*req);
  CHECK(pbytes.has_value());
  auto wire_req = DecodeP2pModeSwitchPayload(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pbytes->data()),
                                    pbytes->size()));
  CHECK(wire_req.has_value());
  auto ack = answerer.HandleRequest(*wire_req, 5100);
  CHECK(ack.accepted);
  CHECK(ack.kind == P2pModeSwitchKind::kAck);
  CHECK_EQ(ack.epoch, req->epoch);
  auto abytes = EncodeP2pModeSwitchPayload(ack);
  CHECK(abytes.has_value());
  auto wire_ack = DecodeP2pModeSwitchPayload(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(abytes->data()),
                                    abytes->size()));
  CHECK(wire_ack.has_value());

  // Duplicate request is idempotently accepted.
  auto dup = answerer.HandleRequest(*wire_req, 5150);
  CHECK(dup.accepted);
  CHECK_EQ(dup.epoch, req->epoch);

  CHECK(offerer.HandleAck(*wire_ack, 5200).has_value());
  CHECK(offerer.ack_received());
  CHECK(offerer.ConfirmActive(5300).has_value());
  CHECK(offerer.active_mode() == P2pDataMode::kKcpCipher);
  CHECK(answerer.ConfirmActive(5300).has_value());
  CHECK(answerer.active_mode() == P2pDataMode::kKcpCipher);
  CHECK(!offerer.switch_pending());

  // Answerer cannot initiate.
  CHECK_EQ(answerer.BeginSwitch(P2pDataMode::kQuicCipher, 6000).error(), UV_EACCES);
  // Offerer receiving a request rejects it.
  auto wrong_role = offerer.HandleRequest(*wire_req, 6000);
  CHECK(!wrong_role.accepted);
  CHECK_EQ(wrong_role.error_code, UV_EACCES);

  // Confirmed switch then rollback restores previous mode.
  auto req2 = offerer.BeginSwitch(P2pDataMode::kQuicCipher, 12000);
  CHECK(req2.has_value());
  CHECK_EQ(req2->epoch, static_cast<std::uint64_t>(2));
  auto ack2 = answerer.HandleRequest(*req2, 12100);
  CHECK(ack2.accepted);
  CHECK(answerer.ConfirmActive(12200).has_value());
  CHECK(offerer.HandleAck(ack2, 12200).has_value());
  CHECK(offerer.ConfirmActive(12200).has_value());
  CHECK(offerer.active_mode() == P2pDataMode::kQuicCipher);
  CHECK(answerer.active_mode() == P2pDataMode::kQuicCipher);
  offerer.Rollback(12300);
  CHECK(offerer.active_mode() == P2pDataMode::kKcpCipher);
  CHECK_EQ(offerer.rollback_count(), static_cast<std::uint64_t>(1));
  offerer.Rollback(12400);  // idempotent
  CHECK_EQ(offerer.rollback_count(), static_cast<std::uint64_t>(1));

  // FEC mode switch + failed path rollback returns to KCP.
  CHECK(offerer.ConfirmActive(12500).has_value() == false);  // nothing pending
  auto req3 = offerer.BeginSwitch(P2pDataMode::kKcpCipherFec, 20000);
  CHECK(req3.has_value());
  auto ack3 = answerer.HandleRequest(*req3, 20100);
  CHECK(ack3.accepted);
  CHECK(answerer.ConfirmActive(20200).has_value());
  CHECK(offerer.HandleAck(ack3, 20200).has_value());
  CHECK(offerer.ConfirmActive(20200).has_value());
  CHECK(offerer.active_mode() == P2pDataMode::kKcpCipherFec);
  CHECK(answerer.active_mode() == P2pDataMode::kKcpCipherFec);
  offerer.Rollback(20300);
  CHECK(offerer.active_mode() == P2pDataMode::kKcpCipher);
  CHECK_EQ(offerer.rollback_count(), static_cast<std::uint64_t>(2));

  // Stale / busy / unsupported / rejected ACK flows.
  P2pModeCoordinator restricted_answerer(P2pModeCoordinatorRole::kAnswerer,
                                         P2pDataMode::kKcpCipher,
                                         kP2pModeBitKcpCipher, 0);
  P2pModeSwitchMessage unsupported;
  unsupported.kind = P2pModeSwitchKind::kRequest;
  unsupported.target_mode = P2pDataMode::kQuicCipher;
  unsupported.epoch = 5;
  auto rejected = restricted_answerer.HandleRequest(unsupported, 100);
  CHECK(!rejected.accepted);
  CHECK_EQ(rejected.error_code, UV_ENOTSUP);

  CHECK_EQ(offerer.BeginSwitch(P2pDataMode::kKcpCipherFec, 21000).error(), UV_EAGAIN);
  P2pModeCoordinator nofec(P2pModeCoordinatorRole::kOfferer, P2pDataMode::kQuicCipher,
                           kP2pModeBitQuicCipher | kP2pModeBitKcpCipher, 0);
  CHECK_EQ(nofec.BeginSwitch(P2pDataMode::kKcpCipherFec, 5000).error(), UV_ENOTSUP);

  P2pModeCoordinator a_offer(P2pModeCoordinatorRole::kOfferer, P2pDataMode::kQuicCipher,
                             kAll, 0);
  auto r = a_offer.BeginSwitch(P2pDataMode::kKcpCipher, 5000);
  CHECK(r.has_value());
  P2pModeSwitchMessage rej_ack;
  rej_ack.kind = P2pModeSwitchKind::kAck;
  rej_ack.target_mode = P2pDataMode::kKcpCipher;
  rej_ack.epoch = r->epoch;
  rej_ack.accepted = false;
  rej_ack.error_code = UV_ENOTSUP;
  CHECK_EQ(a_offer.HandleAck(rej_ack, 5100).error(), UV_ENOTSUP);
  CHECK(!a_offer.switch_pending());
  // Stale ACK for an epoch that is no longer pending is rejected.
  CHECK_EQ(a_offer.HandleAck(rej_ack, 5200).error(), UV_EBUSY);

  // Busy + stale requests on the answerer.
  P2pModeCoordinator busy_answerer(P2pModeCoordinatorRole::kAnswerer,
                                   P2pDataMode::kQuicCipher, kAll, 0);
  P2pModeSwitchMessage r1;
  r1.kind = P2pModeSwitchKind::kRequest;
  r1.target_mode = P2pDataMode::kKcpCipher;
  r1.epoch = 3;
  CHECK(busy_answerer.HandleRequest(r1, 100).accepted);
  P2pModeSwitchMessage r2 = r1;
  r2.target_mode = P2pDataMode::kKcpCipherFec;
  auto busy = busy_answerer.HandleRequest(r2, 110);
  CHECK(!busy.accepted);
  CHECK_EQ(busy.error_code, UV_EBUSY);
  P2pModeSwitchMessage stale = r1;
  stale.epoch = 2;
  auto st = busy_answerer.HandleRequest(stale, 120);
  CHECK(!st.accepted);
  CHECK_EQ(st.error_code, UV_EBUSY);
}

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP
UVPP_TEST(p2p_transport, kcp_adapter_modes_validation_and_metrics) {
  LoopThread thread("uvpp.p2p.transport.kcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<P2pKcpDataTransport> aead;
  std::shared_ptr<P2pKcpDataTransport> fec_t;
  std::shared_ptr<P2pKcpDataTransport> tag;
  std::shared_ptr<P2pKcpTransport> kcp_transport;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sa = UdpMainSocket::Create(thread.loop(), uo);
    auto sb = UdpMainSocket::Create(thread.loop(), uo);
    CHECK(sa.has_value() && sb.has_value());
    auto hub = P2pKcpHub::Create(thread.loop(), *sa);
    CHECK(hub.has_value());

    P2pKcpDataOptions oa;
    oa.kcp = TestKcpOptions((*sb)->local_endpoint(), 0x1111);
    oa.security = P2pSecurityMode::kAead;
    oa.initial_metrics = M(4.0, 12.0);
    auto opened = P2pKcpDataTransport::Open(*hub, oa);
    CHECK(opened.has_value());
    aead = *opened;
    CHECK(aead->mode() == P2pDataMode::kKcpCipher);
    CHECK(aead->security() == P2pSecurityMode::kAead);
    CHECK(aead->loop() == thread.loop());
    CHECK(aead->peer_endpoint() == (*sb)->local_endpoint());
    CHECK(aead->stream() != nullptr);
    CHECK_EQ(static_cast<int>(aead->stats().link.loss_percent), 4);
    aead->SetLinkMetrics(M(9.0, 50.0));
    CHECK_EQ(aead->stats().link.loss_percent, 9.0);
    CHECK(WriteQueueSizeFor(aead->stream()) == aead->WriteQueueSize());

    P2pKcpDataOptions bad = oa;
    bad.kcp.conv = 0x1112;
    bad.security = P2pSecurityMode::kTransportNative;
    CHECK_EQ(P2pKcpDataTransport::Open(*hub, bad).error(), UV_EACCES);
    bad = oa;
    bad.kcp.conv = 0x1113;
    bad.kcp.migration.payload_auth = false;
    CHECK_EQ(P2pKcpDataTransport::Open(*hub, bad).error(), UV_EINVAL);

    P2pKcpDataOptions ot;
    ot.kcp = TestKcpOptions((*sb)->local_endpoint(), 0x1114);
    ot.kcp.provider = nullptr;
    ot.kcp.session_token.clear();
    ot.kcp.migration.payload_auth = false;
    ot.kcp.migration.kcp_plain_auto_migrate = true;
    ot.security = P2pSecurityMode::kPlainTag;
    auto tag_open = P2pKcpDataTransport::Open(*hub, ot);
    CHECK(tag_open.has_value());
    tag = *tag_open;
    CHECK(tag->security() == P2pSecurityMode::kPlainTag);
    CHECK(tag->mode() == P2pDataMode::kKcpCipher);

    ot.kcp.conv = 0x1115;
    ot.kcp.migration.kcp_plain_auto_migrate = false;
    CHECK_EQ(P2pKcpDataTransport::Open(*hub, ot).error(), UV_EINVAL);
  }));

  // Wrapped legacy-equivalent transport can be adapted, and FEC maps to mode 3.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto sa = UdpMainSocket::Create(thread.loop(), UdpMainSocketOptions{
                                                      .bind_address = Endpoint::LoopbackIpv4(0)});
    auto sb = UdpMainSocket::Create(thread.loop(), UdpMainSocketOptions{
                                                      .bind_address = Endpoint::LoopbackIpv4(0)});
    CHECK(sa.has_value() && sb.has_value());
    auto hub = P2pKcpHub::Create(thread.loop(), *sa);
    CHECK(hub.has_value());
    P2pKcpOptions ok = TestKcpOptions((*sb)->local_endpoint(), 0x2222);
    if (kKcpFecOn) {
      ok.fec.enabled = true;
      ok.fec.data_shards = 2;
      ok.fec.parity_shards = 1;
      ok.fec.flush_interval = 15ms;
    }
    auto raw = (*hub)->Open(ok);
    CHECK(raw.has_value());
    kcp_transport = *raw;
    auto wrapped = P2pKcpDataTransport::Wrap(*hub, *raw, P2pSecurityMode::kAead, M(1, 1));
    CHECK(wrapped.has_value());
    CHECK((*wrapped)->mode() ==
          (kKcpFecOn ? P2pDataMode::kKcpCipherFec : P2pDataMode::kKcpCipher));
    (void)fec_t;
  }));

  uvpp_test::Cell<int> done{-1};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), MigrateTransportOne(aead, Endpoint::LoopbackIpv4(1), &done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done != -1; }, 5s));
  CHECK_EQ(done.get(), UV_ENOTSUP);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    aead->Abort();
    tag->Abort();
    if (kcp_transport) kcp_transport->stream()->Abort();
  }));
}
#endif

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
UVPP_TEST(p2p_transport, quic_adapter_shared_socket_dispatch_connect_migrate_rollback) {
  LoopThread thread("uvpp.p2p.transport.quic");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<P2pQuicDataTransport> ta;
  std::shared_ptr<P2pQuicDataTransport> tb;
  std::shared_ptr<FakeQuicBackend> ba = std::make_shared<FakeQuicBackend>();
  std::shared_ptr<FakeQuicBackend> bb = std::make_shared<FakeQuicBackend>();
  std::shared_ptr<UdpMainSocket> sock_a;
  std::shared_ptr<UdpMainSocket> sock_b;
  Endpoint ep_a{};
  Endpoint ep_b{};
  uvpp_test::Cell<int> conn_done{-1};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sa = UdpMainSocket::Create(thread.loop(), uo);
    auto sb = UdpMainSocket::Create(thread.loop(), uo);
    CHECK(sa.has_value() && sb.has_value());
    sock_a = *sa;
    sock_b = *sb;
    ep_a = sock_a->local_endpoint();
    ep_b = sock_b->local_endpoint();
    CHECK(ep_a != ep_b);

    P2pQuicTransportOptions oa;
    oa.peer = ep_b;
    oa.session_id = 0xA1B2C3D4ull;
    oa.security = P2pSecurityMode::kTransportNative;
    auto ra = P2pQuicDataTransport::Create(thread.loop(), *sa, oa, ba);
    CHECK(ra.has_value());
    ta = *ra;

    P2pQuicTransportOptions ob = oa;
    ob.peer = ep_a;
    ob.security = P2pSecurityMode::kAead;
    auto rb = P2pQuicDataTransport::Create(thread.loop(), *sb, ob, bb);
    CHECK(rb.has_value());
    tb = *rb;
    CHECK_EQ(ta->ids().cid.size(), kP2pQuicCidBytes);
    CHECK_EQ(ta->ids().scid.size(), kP2pQuicCidBytes);
    CHECK_EQ(ta->ids().reset_token.size(), kP2pQuicResetTokenBytes);
    CHECK(ta->ids().cid != tb->ids().cid);
    CHECK(ta->security() == P2pSecurityMode::kTransportNative);
    CHECK(tb->security() == P2pSecurityMode::kAead);
    CHECK(ta->mode() == P2pDataMode::kQuicCipher);

    // Plain/PlainTag rejected; explicit bad token length rejected.
    P2pQuicTransportOptions bad = oa;
    bad.security = P2pSecurityMode::kPlain;
    CHECK_EQ(P2pQuicDataTransport::Create(thread.loop(), *sa, bad, ba).error(), UV_EACCES);
    bad.security = P2pSecurityMode::kPlainTag;
    CHECK_EQ(P2pQuicDataTransport::Create(thread.loop(), *sa, bad, ba).error(), UV_EACCES);
    bad = oa;
    bad.ids.reset_token = "short";
    CHECK_EQ(P2pQuicDataTransport::Create(thread.loop(), *sa, bad, ba).error(), UV_EINVAL);

  }));

  // Re-run with a clean socket C for the TLS failure path.
  std::shared_ptr<P2pQuicDataTransport> bad_t;
  std::shared_ptr<FakeQuicBackend> bad_backend = std::make_shared<FakeQuicBackend>();
  bad_backend->tls13_verified = false;
  uvpp_test::Cell<int> bad_done{-1};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto sc = UdpMainSocket::Create(thread.loop(), UdpMainSocketOptions{
                                                      .bind_address = Endpoint::LoopbackIpv4(0)});
    CHECK(sc.has_value());
    P2pQuicTransportOptions bo;
    bo.peer = ep_b;
    bo.session_id = 0x55;
    auto r = P2pQuicDataTransport::Create(thread.loop(), *sc, bo, bad_backend);
    CHECK(r.has_value());
    bad_t = *r;
    UVPP_GO(thread.loop(), ConnectResultHelper(bad_t, &bad_done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bad_done != -1; }, 5s));
  CHECK_EQ(bad_done.get(), UV_EPROTO);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK(!bad_t->connected());
    CHECK_TRUE(bad_backend->closed);
  }));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), ConnectQuicTwo(ta, tb, &conn_done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return conn_done != -1; }, 5s));
  CHECK_EQ(conn_done.get(), 0);

  // Raw QUIC datagram from A -> B receives body through TYPE_QUIC_PAYLOAD on the
  // shared socket, and reply B -> A works.
  CHECK_EQ(ba->Send(ep_b, "quic-to-b"), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return bb->received.load() == 1;
  }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(bb->last_datagram, "quic-to-b");
    CHECK(bb->last_from == ep_a);
    CHECK_EQ(ba->Send(ep_b, "second"), 0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return bb->received.load() == 2;
  }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(tb->stats().bytes_received, static_cast<std::uint64_t>(9 + 6));
    CHECK_EQ(tb->stats().datagrams_received, static_cast<std::uint64_t>(2));
    // Reply B -> A.
    CHECK_EQ(bb->Send(ep_a, "quic-to-a"), 0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return ba->received.load() == 1;
  }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(ba->last_datagram, "quic-to-a");
    CHECK(ba->last_from == ep_b);
    CHECK(ta->stats().bytes_received == 9);
    // The 2-byte data prefix carries no session id, so a QUIC payload is no
    // longer filtered by session before the backend: the connection id and the
    // TLS 1.3 keys inside the datagram are the only authority, and a datagram
    // for another connection is rejected there.  What the dispatcher still
    // guarantees is protocol isolation - a datagram typed as KCP must never
    // reach this backend.
    std::array<std::uint8_t, 8> kcp_body{'k', 'c', 'p', '-', 'b', 'o', 'd', 'y'};
    CHECK_EQ(sock_b->SendPrivate(ep_a, UvnpMsgType::kKcpPayload, 0, 0, kcp_body), 0);
    // Fence: a valid QUIC datagram behind it proves the KCP-typed one was
    // dropped rather than merely not delivered yet.
    CHECK_EQ(bb->Send(ep_a, "fence"), 0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return ba->received.load() == 2;
  }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(ba->last_datagram, "fence");
    CHECK_EQ(ta->stats().datagrams_received, static_cast<std::uint64_t>(2));
    CHECK_EQ(ta->stats().bytes_received, static_cast<std::uint64_t>(9 + 5));
    CHECK_EQ(ta->stats().auth_failures, static_cast<std::uint64_t>(0));
  }));

  uvpp_test::Cell<int> mig_done{-1};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    const Endpoint new_peer = Endpoint::LoopbackIpv4(44444);
    ba->fail_migrate = UV_ETIMEDOUT;
    UVPP_GO(thread.loop(), MigrateTransportOne(ta, new_peer, &mig_done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return mig_done != -1; }, 5s));
  CHECK_EQ(mig_done.get(), UV_ETIMEDOUT);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(ba->backend_rollbacks, static_cast<std::uint64_t>(1));
    CHECK_EQ(ta->stats().rollbacks, static_cast<std::uint64_t>(1));
    CHECK_EQ(ta->stats().migrations, static_cast<std::uint64_t>(0));
    CHECK(ta->peer_endpoint() == ep_b);
    ba->fail_migrate = 0;
    mig_done = -1;
    const Endpoint new_peer = ep_a;
    UVPP_GO(thread.loop(), MigrateTransportOne(ta, new_peer, &mig_done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return mig_done != -1; }, 5s));
  CHECK_EQ(mig_done.get(), 0);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(ta->stats().migrations, static_cast<std::uint64_t>(1));
    CHECK(ta->peer_endpoint() == ep_a);
    CHECK(ta->stats().datagrams_sent >= 2u);
    ta->Abort();
    tb->Abort();
    CHECK_TRUE(ba->closed);
    CHECK_TRUE(bb->closed);
  }));
}
#endif

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP
UVPP_TEST(p2p_transport, single_udp_socket_dispatches_quic_and_kcp) {
  LoopThread thread("uvpp.p2p.transport.mux");
  CHECK_EQ(thread.Start(), 0);
  uvpp_test::Cell<int> done{-1};
  uvpp_test::Cell<int> kcp_ok{0};
  std::shared_ptr<P2pQuicDataTransport> quic_a;
  std::shared_ptr<P2pQuicDataTransport> quic_b;
  std::shared_ptr<P2pKcpTransport> kcp_keep_a;
  std::shared_ptr<P2pKcpTransport> kcp_keep_b;
  std::shared_ptr<FakeQuicBackend> ba = std::make_shared<FakeQuicBackend>();
  std::shared_ptr<FakeQuicBackend> bb = std::make_shared<FakeQuicBackend>();
  Endpoint kcp_ba_endpoint{};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sa_r = UdpMainSocket::Create(thread.loop(), uo);
    auto sb_r = UdpMainSocket::Create(thread.loop(), uo);
    CHECK(sa_r.has_value() && sb_r.has_value());
    auto sa = *sa_r;
    auto sb = *sb_r;
    kcp_ba_endpoint = sa->local_endpoint();
    auto hub_a = P2pKcpHub::Create(thread.loop(), sa);
    auto hub_b = P2pKcpHub::Create(thread.loop(), sb);
    CHECK(hub_a.has_value() && hub_b.has_value());
    auto MakePlain = [](const Endpoint& peer) {
      P2pKcpOptions o = TestKcpOptions(peer, 0x3333);
      o.provider = nullptr;
      o.session_token.clear();
      o.peer_id = "peer-plain-mux";
      o.session_tag = 0x01020304u;
      o.migration.payload_auth = false;
      o.migration.kcp_plain_auto_migrate = true;
      return o;
    };
    auto kcp_a = (*hub_a)->Open(MakePlain(sb->local_endpoint()));
    auto kcp_b = (*hub_b)->Open(MakePlain(sa->local_endpoint()));
    CHECK(kcp_a.has_value() && kcp_b.has_value());

    P2pQuicTransportOptions oa;
    oa.peer = sb->local_endpoint();
    oa.session_id = 0x777;
    auto qa = P2pQuicDataTransport::Create(thread.loop(), sa, oa, ba);
    CHECK(qa.has_value());
    P2pQuicTransportOptions ob = oa;
    ob.peer = sa->local_endpoint();
    auto qb = P2pQuicDataTransport::Create(thread.loop(), sb, ob, bb);
    CHECK(qb.has_value());

    quic_a = *qa;
    quic_b = *qb;
    kcp_keep_a = *kcp_a;
    kcp_keep_b = *kcp_b;

    // KCP traffic and QUIC traffic share socket A/B and dispatch by msg_type.
    UVPP_GO(thread.loop(), ReadKcpOnce(*kcp_b, &kcp_ok, &done));
    UVPP_GO(thread.loop(), WriteKcpOnce(*kcp_a, "kcp-payload", &done));
    CHECK_EQ(ba->Send(sb->local_endpoint(), "quic-payload"), 0);

    (void)kcp_a;
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return bb->received.load() > 0 && done != -1;
  }, 10s));
  CHECK_EQ(done.get(), 0);
  CHECK_EQ(kcp_ok.get(), 0);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(bb->last_datagram, "quic-payload");
    CHECK(bb->last_from == kcp_ba_endpoint);
    kcp_keep_a->stream()->Abort();
    kcp_keep_b->stream()->Abort();
    quic_a->Abort();
    quic_b->Abort();
  }));
}

UVPP_TEST(p2p_transport, quic_dedicated_socket_opt_in_is_compile_time_flag) {
  // Default build: shared UDP socket is the only path; a dedicated port is only
  // available through the explicit UVPP_P2P_QUIC_DEDICATED_SOCKET build opt-in.
  const bool opt_in =
#if defined(UVPP_HAS_P2P_QUIC_DEDICATED_SOCKET) && UVPP_HAS_P2P_QUIC_DEDICATED_SOCKET
      true;
#else
      false;
#endif
  (void)opt_in;
  CHECK(kP2pQuicCidBytes == 8 && kP2pQuicResetTokenBytes == 16);
}
#endif

UVPP_TEST(p2p_transport, direct_public_tcp_fastpath_eligibility_fallback_and_adapter) {
  const Endpoint peer = Endpoint::LoopbackIpv4(5050);
  uvpp_test::Cell<int> state{-1};
  auto run = [&](const P2pDirectTcpOptions& opt, P2pTcpDialFn dialer) {
    state = -1;
    LoopThread thread("uvpp.p2p.transport.tcp");
    CHECK_EQ(thread.Start(), 0);
    uvpp_test::Cell<int> outcome{-1};
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), RunDirectTcp(opt, peer, dialer, &outcome, nullptr, nullptr));
    }));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome != -1; }, 5s));
    state = outcome.get();
  };

  P2pDirectTcpOptions opt;
  P2pTcpDialFn should_not_call = [&](const Endpoint&, CancelToken) -> Task<P2pTcpDialResult> {
    state = 999;
    co_return Error(UV_ECANCELED);
  };
  run(opt, should_not_call);
  CHECK_EQ(state.get(), static_cast<int>(P2pDirectTcpOutcome::kDisabled));

  opt.prefer_direct_public_tcp = true;
  opt.reachability = P2pReachability::kReflexive;
  opt.common_modes = kAll | kP2pModeBitTcpDirect;
  run(opt, should_not_call);
  CHECK_EQ(state.get(), static_cast<int>(P2pDirectTcpOutcome::kNotEligible));

  opt.reachability = P2pReachability::kDirectPublic;
  opt.common_modes = kAll;  // missing TCP bit
  run(opt, should_not_call);
  CHECK_EQ(state.get(), static_cast<int>(P2pDirectTcpOutcome::kNotEligible));

  opt.common_modes = kAll | kP2pModeBitTcpDirect;
  opt.security = P2pSecurityMode::kPlain;
  run(opt, should_not_call);
  CHECK_EQ(state.get(), static_cast<int>(P2pDirectTcpOutcome::kNotEligible));

  opt.security = P2pSecurityMode::kTransportNative;
  P2pTcpDialFn refuse = [](const Endpoint&, CancelToken) -> Task<P2pTcpDialResult> {
    co_return Error(UV_ECONNREFUSED);
  };
  LoopThread thread("uvpp.p2p.transport.tcp2");
  CHECK_EQ(thread.Start(), 0);
  uvpp_test::Cell<int> outcome{-1};
  uvpp_test::Cell<int> error{0};
  uvpp_test::Cell<int> dials{0};
  std::shared_ptr<Stream> connected_stream;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunDirectTcp(opt, peer, refuse, &outcome, &error, nullptr));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome != -1; }, 5s));
  CHECK_EQ(outcome.get(), static_cast<int>(P2pDirectTcpOutcome::kFailed));
  CHECK_EQ(error.get(), UV_ECONNREFUSED);

  // Dialer returns a stream -> connected; wrap in P2pTcpDirectTransport.
  P2pTcpDialFn ok = [&](const Endpoint&, CancelToken) -> Task<P2pTcpDialResult> {
    auto s = MockStream::Create(nullptr);
    connected_stream = s;
    co_return std::static_pointer_cast<Stream>(s);
  };
  outcome = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunDirectTcp(opt, peer, ok, &outcome, &error, &connected_stream));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome != -1; }, 5s));
  CHECK_EQ(outcome.get(), static_cast<int>(P2pDirectTcpOutcome::kConnected));
  CHECK_EQ(error.get(), 0);
  CHECK(connected_stream != nullptr);
  auto t = P2pTcpDirectTransport::Create(peer, connected_stream, P2pSecurityMode::kAead);
  CHECK(t.has_value());
  CHECK((*t)->mode() == P2pDataMode::kTcpDirect);
  CHECK((*t)->security() == P2pSecurityMode::kAead);
  CHECK((*t)->peer_endpoint() == peer);
  CHECK((*t)->stream() == connected_stream);
  CHECK_EQ((*t)->WriteQueueSize(), WriteQueueSizeFor(connected_stream));

  // Plain security refused at wrapper creation.
  auto bad_t = P2pTcpDirectTransport::Create(peer, connected_stream, P2pSecurityMode::kPlain);
  CHECK_EQ(bad_t.error(), UV_EACCES);

  uvpp_test::Cell<int> mig{-1};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), MigrateTransportOne(*t, peer, &mig));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return mig != -1; }, 5s));
  CHECK_EQ(mig.get(), UV_ENOTSUP);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    (*t)->Abort();
    CHECK(!connected_stream->IsOpen());
    (void)dials;
  }));
}

UVPP_TEST(p2p_transport, mode_switch_with_fec_and_rollback_sequence) {
  P2pModeCoordinator offerer(P2pModeCoordinatorRole::kOfferer, P2pDataMode::kQuicCipher,
                             kAll, 0);
  P2pModeCoordinator answerer(P2pModeCoordinatorRole::kAnswerer, P2pDataMode::kQuicCipher,
                              kAll, 0);
  auto req = offerer.BeginSwitch(P2pDataMode::kKcpCipherFec, 5000, 4);
  CHECK(req.has_value());
  auto ack = answerer.HandleRequest(*req, 5100);
  CHECK(ack.accepted);
  CHECK(answerer.ConfirmActive(5200).has_value());
  CHECK(offerer.HandleAck(ack, 5200).has_value());
  CHECK(offerer.ConfirmActive(5200).has_value());
  CHECK(offerer.active_mode() == P2pDataMode::kKcpCipherFec);
  CHECK(answerer.active_mode() == P2pDataMode::kKcpCipherFec);
  offerer.Rollback(5300);
  CHECK(offerer.active_mode() == P2pDataMode::kQuicCipher);
  // Encode/decode the reject ack path for an unsupported target too.
  P2pModeCoordinator only_kcp(P2pModeCoordinatorRole::kAnswerer, P2pDataMode::kKcpCipher,
                              kP2pModeBitKcpCipher, 0);
  P2pModeSwitchMessage m;
  m.kind = P2pModeSwitchKind::kRequest;
  m.target_mode = P2pDataMode::kKcpCipherFec;
  m.epoch = 11;
  auto rej = only_kcp.HandleRequest(m, 100);
  CHECK(!rej.accepted);
  auto bytes = EncodeP2pModeSwitchPayload(rej);
  CHECK(bytes.has_value());
  auto back = DecodeP2pModeSwitchPayload(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()));
  CHECK(back.has_value() && !back->accepted && back->error_code == UV_ENOTSUP);
}
