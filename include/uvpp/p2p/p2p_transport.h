// uvpp - unified P2P data transport abstraction, adaptive mode switching and
// mode_switch coordination (UVNP v4.09).
//
// The three post-punch data modes are QUIC cipher, KCP cipher and KCP
// cipher+FEC.  This header keeps the data plane independent from any concrete
// QUIC library: a QUIC backend receives raw QUIC datagram bytes through
// FeedDatagram() and sends through a callback that wraps them in the v2
// TYPE_QUIC_PAYLOAD envelope on the shared UdpMainSocket.  KCP reuses the
// existing KcpHub.  Direct public TCP/TLS is a pre-punch fast path only and
// falls back to UDP hole punching on any failure.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_kcp.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/p2p_udp.h>
#include <uvpp/p2p/p2p_wire.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
#include <uvpp/transport/dialer.h>
#include <uvpp/transport/tls.h>
#endif

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

// ---------------------------------------------------------------------------
// Link quality + adaptive mode switching
// ---------------------------------------------------------------------------

/// Link sample used by the adaptive controller.  Loss is percent 0..100 and
/// jitter/RTT are milliseconds; samples are short-window aggregates supplied by
/// the active data plane.
struct UVPP_API LinkMetrics {
  double loss_percent = 0.0;
  double jitter_ms = 0.0;
  double rtt_ms = 0.0;
};
using P2pLinkMetrics [[deprecated("use LinkMetrics")]] = LinkMetrics;


enum class P2pLinkQuality : std::uint8_t {
  kGood = 1,    ///< loss < 3% and jitter < 30ms
  kMild = 2,    ///< 3% <= loss < 8% or 30ms <= jitter < 80ms
  kWeak = 3,    ///< loss >= 8% or jitter >= 80ms
  kSevere = 4,  ///< loss >= 20%
};

inline constexpr double kP2pGoodLossPercent = 3.0;
inline constexpr double kP2pGoodJitterMs = 30.0;
inline constexpr double kP2pWeakLossPercent = 8.0;
inline constexpr double kP2pWeakJitterMs = 80.0;
inline constexpr double kP2pSevereLossPercent = 20.0;
inline constexpr double kP2pFecDowngradeLossPercent = 12.0;
inline constexpr std::uint64_t kP2pMinModeDwellMs = 5000;
inline constexpr std::uint64_t kP2pKcpToQuicStableMs = 10000;
inline constexpr std::uint64_t kP2pFecDowngradeStableMs = 10000;

UVPP_API P2pLinkQuality ClassifyP2pLinkQuality(const LinkMetrics& metrics) noexcept;

struct UVPP_API AdaptiveSwitchPolicy {
  double good_loss_percent = kP2pGoodLossPercent;
  double good_jitter_ms = kP2pGoodJitterMs;
  double weak_loss_percent = kP2pWeakLossPercent;
  double weak_jitter_ms = kP2pWeakJitterMs;
  double severe_loss_percent = kP2pSevereLossPercent;
  double fec_downgrade_loss_percent = kP2pFecDowngradeLossPercent;
  std::uint64_t min_dwell_ms = kP2pMinModeDwellMs;
  std::uint64_t quic_return_stable_ms = kP2pKcpToQuicStableMs;
  std::uint64_t fec_downgrade_stable_ms = kP2pFecDowngradeStableMs;
};
using P2pAdaptiveSwitchPolicy [[deprecated("use AdaptiveSwitchPolicy")]] = AdaptiveSwitchPolicy;


enum class SwitchReason : std::uint16_t {
  kNone = 0,
  kLinkGood = 1,
  kLinkMild = 2,
  kLinkWeak = 3,
  kLinkSevere = 4,
  kFecHysteresis = 5,
  kQuicHysteresis = 6,
  kCapabilitySkipped = 7,
  kMinDwell = 8,
};
using P2pSwitchReason [[deprecated("use SwitchReason")]] = SwitchReason;


struct UVPP_API ModeSwitchDecision {
  DataMode current_mode = DataMode::kNone;
  DataMode target_mode = DataMode::kNone;
  P2pLinkQuality quality = P2pLinkQuality::kGood;
  bool should_switch = false;
  SwitchReason reason = SwitchReason::kNone;
  std::uint64_t stable_ms = 0;
};
using P2pModeSwitchDecision [[deprecated("use ModeSwitchDecision")]] = ModeSwitchDecision;


/// Chooses the starting mode from the negotiated common-mode bitmask.  QUIC
/// cipher is preferred, then KCP cipher; severe initial loss (>=20%) with
/// mutual FEC support starts directly in KCP cipher+FEC.
UVPP_API DataMode ChooseP2pAdaptiveInitialMode(
    std::uint8_t common_modes, const LinkMetrics& initial_metrics,
    const AdaptiveSwitchPolicy& policy = {}) noexcept;

/// Pure deterministic mode-switch state machine (offerer/client side or paired
/// with ModeCoordinator on both ends).  All timing uses caller-provided
/// monotonic milliseconds.  Rules:
///  - QUIC: mild stays; weak -> KCP cipher; severe -> KCP+FEC (or KCP if no FEC)
///  - KCP:  severe -> KCP+FEC; good sustained 10s -> QUIC (if supported)
///  - KCP+FEC: loss < 12% sustained 10s -> KCP; good sustained 10s -> QUIC
///  - any switch requires >= 5s residence in the current mode
///  - targets outside |common_modes| are skipped, never silently selected
class UVPP_API AdaptiveModeController final {
 public:
  AdaptiveModeController(DataMode initial_mode, std::uint8_t common_modes,
                            std::uint64_t now_ms,
                            AdaptiveSwitchPolicy policy = {}) noexcept;

  /// Evaluates one link sample.  Returns a transition request; the controller
  /// keeps the current mode until ApplyMode()/Rollback() is called.
  ModeSwitchDecision OnMetrics(const LinkMetrics& metrics, std::uint64_t now_ms) noexcept;

  /// Commits a mode transition (resets dwell and hysteresis timers).
  void ApplyMode(DataMode mode, std::uint64_t now_ms) noexcept;
  /// Restores a previous mode after a failed switch attempt.
  void RollbackMode(DataMode mode, std::uint64_t now_ms) noexcept;

  DataMode current_mode() const noexcept { return current_; }
  std::uint8_t common_modes() const noexcept { return common_modes_; }
  const AdaptiveSwitchPolicy& policy() const noexcept { return policy_; }
  std::uint64_t mode_since_ms() const noexcept { return mode_since_ms_; }

 private:
  ModeSwitchDecision Evaluate(const LinkMetrics& metrics, std::uint64_t now_ms) noexcept;
  static bool ModeAllowed(DataMode mode, std::uint8_t common_modes) noexcept;

  DataMode current_ = DataMode::kNone;
  std::uint8_t common_modes_ = 0;
  AdaptiveSwitchPolicy policy_{};
  std::uint64_t mode_since_ms_ = 0;
  bool good_active_ = false;
  std::uint64_t good_since_ms_ = 0;
  bool fec_downgrade_active_ = false;
  std::uint64_t fec_downgrade_since_ms_ = 0;
};
using P2pAdaptiveModeController [[deprecated("use AdaptiveModeController")]] = AdaptiveModeController;


// ---------------------------------------------------------------------------
// mode_switch / mode_switch_ack coordination over the signaling channel
// ---------------------------------------------------------------------------

enum class ModeSwitchKind : std::uint8_t {
  kRequest = 1,
  kAck = 2,
};
using P2pModeSwitchKind [[deprecated("use ModeSwitchKind")]] = ModeSwitchKind;


inline constexpr std::size_t kP2pModeSwitchPayloadBytes = 22;

struct UVPP_API ModeSwitchMessage {
  ModeSwitchKind kind = ModeSwitchKind::kRequest;
  std::uint8_t version = 1;
  DataMode target_mode = DataMode::kNone;
  bool accepted = true;
  std::uint16_t reason = 0;
  std::int32_t error_code = 0;
  std::uint64_t epoch = 0;
};
using P2pModeSwitchMessage [[deprecated("use ModeSwitchMessage")]] = ModeSwitchMessage;


/// Fixed-binary 21-byte mode_switch payload carried in
/// SignalingMessage::payload with kind kModeSwitch/kModeSwitchAck.
UVPP_API Result<std::string> EncodeP2pModeSwitchPayload(const ModeSwitchMessage& message);
UVPP_API Result<ModeSwitchMessage> DecodeP2pModeSwitchPayload(
    std::span<const std::uint8_t> bytes);

enum class ModeCoordinatorRole : std::uint8_t {
  kOfferer = 1,
  kAnswerer = 2,
};
using P2pModeCoordinatorRole [[deprecated("use ModeCoordinatorRole")]] = ModeCoordinatorRole;


/// Offerer-only switch initiator with answerer capability validation + ACK and
/// explicit confirm/rollback.  Handles stale/duplicate epochs, unsupported
/// target modes and concurrent requests deterministically.
class UVPP_API ModeCoordinator final {
 public:
  ModeCoordinator(ModeCoordinatorRole role, DataMode initial_mode,
                     std::uint8_t common_modes, std::uint64_t now_ms,
                     AdaptiveSwitchPolicy policy = {}) noexcept;

  /// Offerer: evaluates link metrics; returns a decision only (does not send).
  ModeSwitchDecision Evaluate(const LinkMetrics& metrics, std::uint64_t now_ms) noexcept;

  /// Offerer: starts one switch epoch. Fails if a switch is pending, target is
  /// the current mode, target is outside common_modes, or min dwell has not
  /// elapsed (UV_EAGAIN).
  Result<ModeSwitchMessage> BeginSwitch(DataMode target_mode, std::uint64_t now_ms,
                                           std::uint16_t reason = 0);

  /// Answerer: validates capability/epoch and returns the ACK message.  Never
  /// throws; rejection carries accepted=false and an error code.
  ModeSwitchMessage HandleRequest(const ModeSwitchMessage& request,
                                     std::uint64_t now_ms) noexcept;

  /// Offerer: consumes an ACK.  A rejected ACK clears the pending switch and
  /// returns its error code; an accepted ACK marks the new mode ready for
  /// ConfirmActive().
  Result<void> HandleAck(const ModeSwitchMessage& ack, std::uint64_t now_ms) noexcept;

  /// Commits the pending mode (both roles) after reachability validation.
  Result<void> ConfirmActive(std::uint64_t now_ms) noexcept;

  /// Drops a pending switch or restores the previous mode after a confirmed
  /// switch fails.  Idempotent when no rollback target exists.
  void Rollback(std::uint64_t now_ms) noexcept;

  DataMode active_mode() const noexcept { return active_mode_; }
  DataMode pending_mode() const noexcept { return pending_mode_; }
  bool switch_pending() const noexcept { return pending_mode_ != DataMode::kNone; }
  bool ack_received() const noexcept { return ack_received_; }
  void SetObserver(EventCallback observer) { observer_ = std::move(observer); }
  std::uint64_t epoch() const noexcept { return epoch_; }
  std::uint64_t rollback_count() const noexcept { return rollback_count_; }
  const AdaptiveModeController& controller() const noexcept { return controller_; }

 private:
  ModeCoordinatorRole role_;
  std::uint8_t common_modes_ = 0;
  DataMode active_mode_ = DataMode::kNone;
  DataMode previous_mode_ = DataMode::kNone;
  DataMode pending_mode_ = DataMode::kNone;
  bool previous_available_ = false;
  bool ack_received_ = false;
  std::uint64_t epoch_ = 0;
  std::uint64_t pending_epoch_ = 0;
  std::uint64_t last_epoch_ = 0;
  std::uint64_t last_switch_ms_ = 0;
  std::uint64_t rollback_count_ = 0;
  EventCallback observer_;
  AdaptiveModeController controller_;
};
using P2pModeCoordinator [[deprecated("use ModeCoordinator")]] = ModeCoordinator;


// ---------------------------------------------------------------------------
// Data transport abstraction
// ---------------------------------------------------------------------------

struct UVPP_API DataTransportStats {
  LinkMetrics link{};
  std::uint64_t datagrams_sent = 0;
  std::uint64_t datagrams_received = 0;
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t auth_failures = 0;
};
using P2pDataTransportStats [[deprecated("use DataTransportStats")]] = DataTransportStats;


class UVPP_API DataTransport {
 public:
  virtual ~DataTransport() = default;

  virtual Loop* loop() const noexcept = 0;
  virtual DataMode mode() const noexcept = 0;
  virtual SecurityMode security() const noexcept = 0;
  virtual Endpoint peer_endpoint() const = 0;
  virtual std::shared_ptr<Stream> stream() const = 0;
  virtual std::size_t WriteQueueSize() const noexcept = 0;
  virtual DataTransportStats stats() const = 0;
  virtual void SetLinkMetrics(const LinkMetrics& metrics) noexcept = 0;
  /// Initiates a path migration.  Implementations keep the old path on failure
  /// and record a rollback in stats.
  virtual Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) = 0;
  virtual void Abort() noexcept = 0;
};
using P2pDataTransport [[deprecated("use DataTransport")]] = DataTransport;


// ---------------------------------------------------------------------------
// KCP data transport adapter
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP && \
    defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

struct UVPP_API KcpDataOptions {
  P2pKcpOptions kcp{};
  SecurityMode security = SecurityMode::kAead;
  LinkMetrics initial_metrics{};
  EventCallback observer;
};
using P2pKcpDataOptions [[deprecated("use KcpDataOptions")]] = KcpDataOptions;


class UVPP_API KcpDataTransport final : public DataTransport,
                                           public std::enable_shared_from_this<KcpDataTransport> {
 public:
  static Result<std::shared_ptr<KcpDataTransport>> Open(
      std::shared_ptr<KcpHub> hub, KcpDataOptions options);
  static Result<std::shared_ptr<KcpDataTransport>> Wrap(
      std::shared_ptr<KcpHub> hub, std::shared_ptr<KcpTransport> transport,
      SecurityMode security = SecurityMode::kAead,
      LinkMetrics initial_metrics = {}, EventCallback observer = {});

  ~KcpDataTransport() override = default;

  Loop* loop() const noexcept override;
  DataMode mode() const noexcept override;
  SecurityMode security() const noexcept override { return security_; }
  Endpoint peer_endpoint() const override;
  std::shared_ptr<Stream> stream() const override;
  std::size_t WriteQueueSize() const noexcept override;
  DataTransportStats stats() const override;
  void SetLinkMetrics(const LinkMetrics& metrics) noexcept override;
  /// KCP migration is authenticated reactively from inbound packets; initiating
  /// an outbound path switch is not a KCP primitive (returns UV_ENOTSUP).
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

  const std::shared_ptr<KcpTransport>& kcp() const noexcept { return kcp_; }

 private:
  KcpDataTransport(std::shared_ptr<KcpHub> hub, std::shared_ptr<KcpTransport> kcp,
                      SecurityMode security, LinkMetrics metrics,
                      EventCallback observer)
      : hub_(std::move(hub)),
        kcp_(std::move(kcp)),
        security_(security),
        metrics_(metrics),
        observer_(std::move(observer)) {}

  std::shared_ptr<KcpHub> hub_;
  std::shared_ptr<KcpTransport> kcp_;
  SecurityMode security_ = SecurityMode::kAead;
  LinkMetrics metrics_{};
  mutable std::uint64_t migration_seen_ = 0;
  std::uint64_t rollback_seen_ = 0;
  EventCallback observer_;
};
using P2pKcpDataTransport [[deprecated("use KcpDataTransport")]] = KcpDataTransport;


#endif  // P2P_UDP && KCP && KCP_CONV_MIGRATION

// ---------------------------------------------------------------------------
// QUIC callback-driven data transport (single UdpMainSocket)
// ---------------------------------------------------------------------------

inline constexpr std::size_t kP2pQuicCidBytes = 8;
inline constexpr std::size_t kP2pQuicResetTokenBytes = 16;
/// Largest **inner** QUIC datagram: RFC 9000 §14.1 pads a client Initial to at
/// least 1200 bytes and every compliant stack emits exactly that, so this is a
/// floor the stack itself imposes and cannot be lowered.  With the 2-byte data
/// prefix the outer UDP payload is 1202, which still fits the smallest real path
/// (IPv6's 1280-byte MTU leaves 1232 bytes of UDP payload).
///
/// The earlier 1198 value treated this number as a *path MTU* and subtracted the
/// prefix; that arithmetic was wrong twice over - a 1200-byte path MTU would cap
/// the UDP payload at 1172, so even an unprefixed 1200-byte Initial would not
/// fit - and it made a compliant backend fail closed instead of sending.
inline constexpr std::size_t kP2pQuicMaxDatagramBytes = 1200;
/// Inner datagram plus the outer `0xA5 | type` prefix: what actually leaves the
/// shared socket for one QUIC packet.
inline constexpr std::size_t kP2pQuicMaxOuterDatagramBytes =
    kP2pQuicMaxDatagramBytes + kUvnpDataHeaderBytes;

struct UVPP_API QuicIds {
  std::string cid;          ///< destination connection id (8 bytes if generated)
  std::string scid;         ///< source connection id (8 bytes if generated)
  std::string reset_token;  ///< stateless reset token (16 bytes if generated)
};
using P2pQuicIds [[deprecated("use QuicIds")]] = QuicIds;


struct UVPP_API QuicTransportOptions {
  Endpoint peer{};
  std::uint64_t session_id = 0;
  /// Only kTransportNative (TLS 1.3) or kAead (TLS + business AEAD double
  /// protection) are accepted; plain/tag modes are rejected fail-closed.
  SecurityMode security = SecurityMode::kTransportNative;
  std::uint16_t flags = 0;
  std::string alpn = "uvpp";
  QuicIds ids{};  ///< empty fields are filled with CSPRNG bytes at Create
  EventCallback observer;
};
using P2pQuicTransportOptions [[deprecated("use QuicTransportOptions")]] = QuicTransportOptions;


using QuicSendFn = std::function<int(const Endpoint&, std::span<const std::uint8_t>)>;
using P2pQuicSendFn [[deprecated("use QuicSendFn")]] = QuicSendFn;


struct UVPP_API QuicBackendContext {
  std::uint64_t session_id = 0;
  Endpoint peer{};
  SecurityMode security = SecurityMode::kTransportNative;
  std::string alpn;
  QuicIds ids{};
  /// Largest **inner** QUIC datagram the backend may hand to `send` (the outer
  /// 2-byte prefix is added by the adapter, after this check).  A backend must
  /// refuse a smaller value: 1200 is the RFC 9000 Initial-padding floor, and
  /// clamping below it stops the handshake instead of shrinking the packet.
  std::size_t max_datagram_bytes = kP2pQuicMaxDatagramBytes;
  /// Sends one raw QUIC datagram; the adapter prepends the 2-byte data prefix
  /// (`0xA5 | kQuicPayload`) and transmits through the shared UdpMainSocket.
  QuicSendFn send;
};
using P2pQuicBackendContext [[deprecated("use QuicBackendContext")]] = QuicBackendContext;


struct UVPP_API QuicBackendStats {
  std::uint64_t path_challenges_sent = 0;
  std::uint64_t path_responses_received = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  bool tls13_verified = false;
};
using P2pQuicBackendStats [[deprecated("use QuicBackendStats")]] = QuicBackendStats;


/// Pluggable QUIC protocol backend.  A backend owns QUIC framing/TLS 1.3/path
/// validation (PATH_CHALLENGE/PATH_RESPONSE) and talks raw UDP payload bytes
/// through Attach().send and FeedDatagram(); it never opens a socket itself
/// when attached to QuicDataTransport.  Both directions see the QUIC
/// datagram only: the adapter adds the 2-byte data prefix on send and strips it
/// on receive, so the backend must not assume it can read the shared socket.  When msquic is compiled in it has no
/// external socket injection, so the default build keeps this adapter on the
/// shared socket and treats a dedicated-port backend as explicit opt-in only.
class UVPP_API QuicBackend {
 public:
  virtual ~QuicBackend() = default;
  virtual Result<void> Attach(QuicBackendContext context) = 0;
  virtual Task<Result<void>> Connect(const Endpoint& peer, CancelToken token = {}) = 0;
  /// Receives one raw QUIC datagram body (outer UVNP header already stripped).
  virtual int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) = 0;
  /// Runs native path validation to |new_peer|.  On failure the backend must
  /// keep the old path usable; the adapter calls Rollback() immediately.
  virtual Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) = 0;
  virtual void Rollback() noexcept = 0;
  virtual std::shared_ptr<Stream> stream() const = 0;
  virtual Endpoint peer_endpoint() const = 0;
  virtual QuicBackendStats stats() const = 0;
  virtual LinkMetrics link_metrics() const = 0;
  virtual void Close() = 0;
};
using P2pQuicBackend [[deprecated("use QuicBackend")]] = QuicBackend;


#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

class UVPP_API QuicDataTransport final : public DataTransport,
                                            public std::enable_shared_from_this<QuicDataTransport> {
 public:
  static Result<std::shared_ptr<QuicDataTransport>> Create(
      Loop* loop, std::shared_ptr<UdpMainSocket> socket,
      QuicTransportOptions options, std::shared_ptr<QuicBackend> backend);

  ~QuicDataTransport() override;

  /// Performs TLS 1.3 handshake + initial path validation through the backend.
  Task<Result<void>> Connect(CancelToken token = {});

  Loop* loop() const noexcept override { return loop_; }
  DataMode mode() const noexcept override { return DataMode::kQuicCipher; }
  SecurityMode security() const noexcept override { return options_.security; }
  Endpoint peer_endpoint() const override;
  std::shared_ptr<Stream> stream() const override;
  std::size_t WriteQueueSize() const noexcept override;
  DataTransportStats stats() const override;
  void SetLinkMetrics(const LinkMetrics& metrics) noexcept override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

  bool connected() const noexcept { return connected_; }
  const QuicIds& ids() const noexcept { return options_.ids; }
  const std::shared_ptr<QuicBackend>& backend() const noexcept { return backend_; }

 private:
  QuicDataTransport(Loop* loop, std::shared_ptr<UdpMainSocket> socket,
                       QuicTransportOptions options, std::shared_ptr<QuicBackend> backend)
      : loop_(loop),
        socket_(std::move(socket)),
        options_(std::move(options)),
        backend_(std::move(backend)) {}

  int SendRaw(const Endpoint& to, std::span<const std::uint8_t> datagram);
  void OnDatagram(const Endpoint& from, std::span<const std::uint8_t> packet);
  void ClearSink() noexcept;

  Loop* loop_ = nullptr;
  std::shared_ptr<UdpMainSocket> socket_;
  QuicTransportOptions options_{};
  std::shared_ptr<QuicBackend> backend_;
  bool connected_ = false;
  bool closed_ = false;
  LinkMetrics metrics_{};
  std::uint64_t datagrams_sent_ = 0;
  std::uint64_t datagrams_received_ = 0;
  std::uint64_t bytes_sent_ = 0;
  std::uint64_t bytes_received_ = 0;
  std::uint64_t migrations_ = 0;
  std::uint64_t rollbacks_ = 0;
  EventCallback observer_;
};
using P2pQuicDataTransport [[deprecated("use QuicDataTransport")]] = QuicDataTransport;


#endif  // UVPP_HAS_P2P_UDP

// ---------------------------------------------------------------------------
// Optional direct public TCP/TLS fast path (pre-punch only)
// ---------------------------------------------------------------------------

struct UVPP_API DirectTcpOptions {
  bool prefer_direct_public_tcp = false;
  Reachability reachability = Reachability::kReflexive;
  SecurityMode security = SecurityMode::kTransportNative;
  std::uint8_t common_modes = 0;  ///< must include kP2pModeBitTcpDirect
};
using P2pDirectTcpOptions [[deprecated("use DirectTcpOptions")]] = DirectTcpOptions;


enum class DirectTcpOutcome : std::uint8_t {
  kDisabled = 0,       ///< policy switch off
  kNotEligible = 1,    ///< private/reflexive candidate, mode or security not eligible
  kFailed = 2,         ///< dial/TLS failed: caller proceeds to UDP hole punching
  kConnected = 3,      ///< direct TCP/TLS data path established
};
using P2pDirectTcpOutcome [[deprecated("use DirectTcpOutcome")]] = DirectTcpOutcome;


struct UVPP_API DirectTcpResult {
  DirectTcpOutcome outcome = DirectTcpOutcome::kDisabled;
  int error = 0;
  std::shared_ptr<Stream> stream;
};
using P2pDirectTcpResult [[deprecated("use DirectTcpResult")]] = DirectTcpResult;


using TcpDialResult = Result<std::shared_ptr<Stream>>;
using P2pTcpDialResult [[deprecated("use TcpDialResult")]] = TcpDialResult;

using TcpDialFn =
    std::function<Task<TcpDialResult>(const Endpoint&, CancelToken)>;
using P2pTcpDialFn [[deprecated("use TcpDialFn")]] = TcpDialFn;


/// Tries the pre-punch TCP/TLS fast path.  Never throws; any dial/TLS error is
/// returned as kFailed so the caller enters the normal UVNP punch flow.  TCP is
/// not a fallback mode after punching.
UVPP_API Task<DirectTcpResult> TryP2pDirectTcp(const DirectTcpOptions& options,
                                                  const Endpoint& peer,
                                                  TcpDialFn dialer,
                                                  CancelToken token = {});

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
/// Ready-made dialer helper: TCP dial through |dialer| then TLS handshake with
/// |tls| (hostname verification/SNI come from the context).  Injectable into
/// TryP2pDirectTcp().
UVPP_API Task<Result<std::shared_ptr<Stream>>> DialP2pTlsTcp(
    std::shared_ptr<Dialer> dialer, std::shared_ptr<TlsContext> tls, Endpoint peer,
    CancelToken token = {});
#endif

class UVPP_API TcpDirectTransport final : public DataTransport {
 public:
  static Result<std::shared_ptr<TcpDirectTransport>> Create(
      Endpoint peer, std::shared_ptr<Stream> stream,
      SecurityMode security = SecurityMode::kTransportNative);

  ~TcpDirectTransport() override = default;

  Loop* loop() const noexcept override;
  DataMode mode() const noexcept override { return DataMode::kTcpDirect; }
  SecurityMode security() const noexcept override { return security_; }
  Endpoint peer_endpoint() const override { return peer_; }
  std::shared_ptr<Stream> stream() const override { return stream_; }
  std::size_t WriteQueueSize() const noexcept override;
  DataTransportStats stats() const override;
  void SetLinkMetrics(const LinkMetrics& metrics) noexcept override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

 private:
  TcpDirectTransport(Endpoint peer, std::shared_ptr<Stream> stream,
                        SecurityMode security)
      : peer_(peer), stream_(std::move(stream)), security_(security) {}

  Endpoint peer_{};
  std::shared_ptr<Stream> stream_;
  SecurityMode security_ = SecurityMode::kTransportNative;
  LinkMetrics metrics_{};
};
using P2pTcpDirectTransport [[deprecated("use TcpDirectTransport")]] = TcpDirectTransport;


#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace p2p
}  // namespace uvpp
