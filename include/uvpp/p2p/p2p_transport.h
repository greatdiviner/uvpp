// uvpp - unified P2P data transport abstraction, adaptive mode switching and
// mode_switch coordination (UVNP v4.09).
//
// The three post-punch data modes are QUIC cipher, KCP cipher and KCP
// cipher+FEC.  This header keeps the data plane independent from any concrete
// QUIC library: a QUIC backend receives raw QUIC datagram bytes through
// FeedDatagram() and sends through a callback that wraps them in the v2
// TYPE_QUIC_PAYLOAD envelope on the shared UdpMainSocket.  KCP reuses the
// existing P2pKcpHub.  Direct public TCP/TLS is a pre-punch fast path only and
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
struct UVPP_API P2pLinkMetrics {
  double loss_percent = 0.0;
  double jitter_ms = 0.0;
  double rtt_ms = 0.0;
};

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

UVPP_API P2pLinkQuality ClassifyP2pLinkQuality(const P2pLinkMetrics& metrics) noexcept;

struct UVPP_API P2pAdaptiveSwitchPolicy {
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

enum class P2pSwitchReason : std::uint16_t {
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

struct UVPP_API P2pModeSwitchDecision {
  P2pDataMode current_mode = P2pDataMode::kNone;
  P2pDataMode target_mode = P2pDataMode::kNone;
  P2pLinkQuality quality = P2pLinkQuality::kGood;
  bool should_switch = false;
  P2pSwitchReason reason = P2pSwitchReason::kNone;
  std::uint64_t stable_ms = 0;
};

/// Chooses the starting mode from the negotiated common-mode bitmask.  QUIC
/// cipher is preferred, then KCP cipher; severe initial loss (>=20%) with
/// mutual FEC support starts directly in KCP cipher+FEC.
UVPP_API P2pDataMode ChooseP2pAdaptiveInitialMode(
    std::uint8_t common_modes, const P2pLinkMetrics& initial_metrics,
    const P2pAdaptiveSwitchPolicy& policy = {}) noexcept;

/// Pure deterministic mode-switch state machine (offerer/client side or paired
/// with P2pModeCoordinator on both ends).  All timing uses caller-provided
/// monotonic milliseconds.  Rules:
///  - QUIC: mild stays; weak -> KCP cipher; severe -> KCP+FEC (or KCP if no FEC)
///  - KCP:  severe -> KCP+FEC; good sustained 10s -> QUIC (if supported)
///  - KCP+FEC: loss < 12% sustained 10s -> KCP; good sustained 10s -> QUIC
///  - any switch requires >= 5s residence in the current mode
///  - targets outside |common_modes| are skipped, never silently selected
class UVPP_API P2pAdaptiveModeController final {
 public:
  P2pAdaptiveModeController(P2pDataMode initial_mode, std::uint8_t common_modes,
                            std::uint64_t now_ms,
                            P2pAdaptiveSwitchPolicy policy = {}) noexcept;

  /// Evaluates one link sample.  Returns a transition request; the controller
  /// keeps the current mode until ApplyMode()/Rollback() is called.
  P2pModeSwitchDecision OnMetrics(const P2pLinkMetrics& metrics, std::uint64_t now_ms) noexcept;

  /// Commits a mode transition (resets dwell and hysteresis timers).
  void ApplyMode(P2pDataMode mode, std::uint64_t now_ms) noexcept;
  /// Restores a previous mode after a failed switch attempt.
  void RollbackMode(P2pDataMode mode, std::uint64_t now_ms) noexcept;

  P2pDataMode current_mode() const noexcept { return current_; }
  std::uint8_t common_modes() const noexcept { return common_modes_; }
  const P2pAdaptiveSwitchPolicy& policy() const noexcept { return policy_; }
  std::uint64_t mode_since_ms() const noexcept { return mode_since_ms_; }

 private:
  P2pModeSwitchDecision Evaluate(const P2pLinkMetrics& metrics, std::uint64_t now_ms) noexcept;
  static bool ModeAllowed(P2pDataMode mode, std::uint8_t common_modes) noexcept;

  P2pDataMode current_ = P2pDataMode::kNone;
  std::uint8_t common_modes_ = 0;
  P2pAdaptiveSwitchPolicy policy_{};
  std::uint64_t mode_since_ms_ = 0;
  bool good_active_ = false;
  std::uint64_t good_since_ms_ = 0;
  bool fec_downgrade_active_ = false;
  std::uint64_t fec_downgrade_since_ms_ = 0;
};

// ---------------------------------------------------------------------------
// mode_switch / mode_switch_ack coordination over the signaling channel
// ---------------------------------------------------------------------------

enum class P2pModeSwitchKind : std::uint8_t {
  kRequest = 1,
  kAck = 2,
};

inline constexpr std::size_t kP2pModeSwitchPayloadBytes = 22;

struct UVPP_API P2pModeSwitchMessage {
  P2pModeSwitchKind kind = P2pModeSwitchKind::kRequest;
  std::uint8_t version = 1;
  P2pDataMode target_mode = P2pDataMode::kNone;
  bool accepted = true;
  std::uint16_t reason = 0;
  std::int32_t error_code = 0;
  std::uint64_t epoch = 0;
};

/// Fixed-binary 21-byte mode_switch payload carried in
/// P2pSignalingMessage::payload with kind kModeSwitch/kModeSwitchAck.
UVPP_API Result<std::string> EncodeP2pModeSwitchPayload(const P2pModeSwitchMessage& message);
UVPP_API Result<P2pModeSwitchMessage> DecodeP2pModeSwitchPayload(
    std::span<const std::uint8_t> bytes);

enum class P2pModeCoordinatorRole : std::uint8_t {
  kOfferer = 1,
  kAnswerer = 2,
};

/// Offerer-only switch initiator with answerer capability validation + ACK and
/// explicit confirm/rollback.  Handles stale/duplicate epochs, unsupported
/// target modes and concurrent requests deterministically.
class UVPP_API P2pModeCoordinator final {
 public:
  P2pModeCoordinator(P2pModeCoordinatorRole role, P2pDataMode initial_mode,
                     std::uint8_t common_modes, std::uint64_t now_ms,
                     P2pAdaptiveSwitchPolicy policy = {}) noexcept;

  /// Offerer: evaluates link metrics; returns a decision only (does not send).
  P2pModeSwitchDecision Evaluate(const P2pLinkMetrics& metrics, std::uint64_t now_ms) noexcept;

  /// Offerer: starts one switch epoch. Fails if a switch is pending, target is
  /// the current mode, target is outside common_modes, or min dwell has not
  /// elapsed (UV_EAGAIN).
  Result<P2pModeSwitchMessage> BeginSwitch(P2pDataMode target_mode, std::uint64_t now_ms,
                                           std::uint16_t reason = 0);

  /// Answerer: validates capability/epoch and returns the ACK message.  Never
  /// throws; rejection carries accepted=false and an error code.
  P2pModeSwitchMessage HandleRequest(const P2pModeSwitchMessage& request,
                                     std::uint64_t now_ms) noexcept;

  /// Offerer: consumes an ACK.  A rejected ACK clears the pending switch and
  /// returns its error code; an accepted ACK marks the new mode ready for
  /// ConfirmActive().
  Result<void> HandleAck(const P2pModeSwitchMessage& ack, std::uint64_t now_ms) noexcept;

  /// Commits the pending mode (both roles) after reachability validation.
  Result<void> ConfirmActive(std::uint64_t now_ms) noexcept;

  /// Drops a pending switch or restores the previous mode after a confirmed
  /// switch fails.  Idempotent when no rollback target exists.
  void Rollback(std::uint64_t now_ms) noexcept;

  P2pDataMode active_mode() const noexcept { return active_mode_; }
  P2pDataMode pending_mode() const noexcept { return pending_mode_; }
  bool switch_pending() const noexcept { return pending_mode_ != P2pDataMode::kNone; }
  bool ack_received() const noexcept { return ack_received_; }
  void SetObserver(P2pEventCallback observer) { observer_ = std::move(observer); }
  std::uint64_t epoch() const noexcept { return epoch_; }
  std::uint64_t rollback_count() const noexcept { return rollback_count_; }
  const P2pAdaptiveModeController& controller() const noexcept { return controller_; }

 private:
  P2pModeCoordinatorRole role_;
  std::uint8_t common_modes_ = 0;
  P2pDataMode active_mode_ = P2pDataMode::kNone;
  P2pDataMode previous_mode_ = P2pDataMode::kNone;
  P2pDataMode pending_mode_ = P2pDataMode::kNone;
  bool previous_available_ = false;
  bool ack_received_ = false;
  std::uint64_t epoch_ = 0;
  std::uint64_t pending_epoch_ = 0;
  std::uint64_t last_epoch_ = 0;
  std::uint64_t last_switch_ms_ = 0;
  std::uint64_t rollback_count_ = 0;
  P2pEventCallback observer_;
  P2pAdaptiveModeController controller_;
};

// ---------------------------------------------------------------------------
// Data transport abstraction
// ---------------------------------------------------------------------------

struct UVPP_API P2pDataTransportStats {
  P2pLinkMetrics link{};
  std::uint64_t datagrams_sent = 0;
  std::uint64_t datagrams_received = 0;
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t auth_failures = 0;
};

class UVPP_API P2pDataTransport {
 public:
  virtual ~P2pDataTransport() = default;

  virtual Loop* loop() const noexcept = 0;
  virtual P2pDataMode mode() const noexcept = 0;
  virtual P2pSecurityMode security() const noexcept = 0;
  virtual Endpoint peer_endpoint() const = 0;
  virtual std::shared_ptr<Stream> stream() const = 0;
  virtual std::size_t WriteQueueSize() const noexcept = 0;
  virtual P2pDataTransportStats stats() const = 0;
  virtual void SetLinkMetrics(const P2pLinkMetrics& metrics) noexcept = 0;
  /// Initiates a path migration.  Implementations keep the old path on failure
  /// and record a rollback in stats.
  virtual Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) = 0;
  virtual void Abort() noexcept = 0;
};

// ---------------------------------------------------------------------------
// KCP data transport adapter
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP && \
    defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

struct UVPP_API P2pKcpDataOptions {
  P2pKcpOptions kcp{};
  P2pSecurityMode security = P2pSecurityMode::kAead;
  P2pLinkMetrics initial_metrics{};
  P2pEventCallback observer;
};

class UVPP_API P2pKcpDataTransport final : public P2pDataTransport,
                                           public std::enable_shared_from_this<P2pKcpDataTransport> {
 public:
  static Result<std::shared_ptr<P2pKcpDataTransport>> Open(
      std::shared_ptr<P2pKcpHub> hub, P2pKcpDataOptions options);
  static Result<std::shared_ptr<P2pKcpDataTransport>> Wrap(
      std::shared_ptr<P2pKcpHub> hub, std::shared_ptr<P2pKcpTransport> transport,
      P2pSecurityMode security = P2pSecurityMode::kAead,
      P2pLinkMetrics initial_metrics = {}, P2pEventCallback observer = {});

  ~P2pKcpDataTransport() override = default;

  Loop* loop() const noexcept override;
  P2pDataMode mode() const noexcept override;
  P2pSecurityMode security() const noexcept override { return security_; }
  Endpoint peer_endpoint() const override;
  std::shared_ptr<Stream> stream() const override;
  std::size_t WriteQueueSize() const noexcept override;
  P2pDataTransportStats stats() const override;
  void SetLinkMetrics(const P2pLinkMetrics& metrics) noexcept override;
  /// KCP migration is authenticated reactively from inbound packets; initiating
  /// an outbound path switch is not a KCP primitive (returns UV_ENOTSUP).
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

  const std::shared_ptr<P2pKcpTransport>& kcp() const noexcept { return kcp_; }

 private:
  P2pKcpDataTransport(std::shared_ptr<P2pKcpHub> hub, std::shared_ptr<P2pKcpTransport> kcp,
                      P2pSecurityMode security, P2pLinkMetrics metrics,
                      P2pEventCallback observer)
      : hub_(std::move(hub)),
        kcp_(std::move(kcp)),
        security_(security),
        metrics_(metrics),
        observer_(std::move(observer)) {}

  std::shared_ptr<P2pKcpHub> hub_;
  std::shared_ptr<P2pKcpTransport> kcp_;
  P2pSecurityMode security_ = P2pSecurityMode::kAead;
  P2pLinkMetrics metrics_{};
  mutable std::uint64_t migration_seen_ = 0;
  std::uint64_t rollback_seen_ = 0;
  P2pEventCallback observer_;
};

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

struct UVPP_API P2pQuicIds {
  std::string cid;          ///< destination connection id (8 bytes if generated)
  std::string scid;         ///< source connection id (8 bytes if generated)
  std::string reset_token;  ///< stateless reset token (16 bytes if generated)
};

struct UVPP_API P2pQuicTransportOptions {
  Endpoint peer{};
  std::uint64_t session_id = 0;
  /// Only kTransportNative (TLS 1.3) or kAead (TLS + business AEAD double
  /// protection) are accepted; plain/tag modes are rejected fail-closed.
  P2pSecurityMode security = P2pSecurityMode::kTransportNative;
  std::uint16_t flags = 0;
  std::string alpn = "uvpp";
  P2pQuicIds ids{};  ///< empty fields are filled with CSPRNG bytes at Create
  P2pEventCallback observer;
};

using P2pQuicSendFn = std::function<int(const Endpoint&, std::span<const std::uint8_t>)>;

struct UVPP_API P2pQuicBackendContext {
  std::uint64_t session_id = 0;
  Endpoint peer{};
  P2pSecurityMode security = P2pSecurityMode::kTransportNative;
  std::string alpn;
  P2pQuicIds ids{};
  /// Largest **inner** QUIC datagram the backend may hand to `send` (the outer
  /// 2-byte prefix is added by the adapter, after this check).  A backend must
  /// refuse a smaller value: 1200 is the RFC 9000 Initial-padding floor, and
  /// clamping below it stops the handshake instead of shrinking the packet.
  std::size_t max_datagram_bytes = kP2pQuicMaxDatagramBytes;
  /// Sends one raw QUIC datagram; the adapter prepends the 2-byte data prefix
  /// (`0xA5 | kQuicPayload`) and transmits through the shared UdpMainSocket.
  P2pQuicSendFn send;
};

struct UVPP_API P2pQuicBackendStats {
  std::uint64_t path_challenges_sent = 0;
  std::uint64_t path_responses_received = 0;
  std::uint64_t migrations = 0;
  std::uint64_t rollbacks = 0;
  bool tls13_verified = false;
};

/// Pluggable QUIC protocol backend.  A backend owns QUIC framing/TLS 1.3/path
/// validation (PATH_CHALLENGE/PATH_RESPONSE) and talks raw UDP payload bytes
/// through Attach().send and FeedDatagram(); it never opens a socket itself
/// when attached to P2pQuicDataTransport.  Both directions see the QUIC
/// datagram only: the adapter adds the 2-byte data prefix on send and strips it
/// on receive, so the backend must not assume it can read the shared socket.  When msquic is compiled in it has no
/// external socket injection, so the default build keeps this adapter on the
/// shared socket and treats a dedicated-port backend as explicit opt-in only.
class UVPP_API P2pQuicBackend {
 public:
  virtual ~P2pQuicBackend() = default;
  virtual Result<void> Attach(P2pQuicBackendContext context) = 0;
  virtual Task<Result<void>> Connect(const Endpoint& peer, CancelToken token = {}) = 0;
  /// Receives one raw QUIC datagram body (outer UVNP header already stripped).
  virtual int FeedDatagram(const Endpoint& from, std::span<const std::uint8_t> datagram) = 0;
  /// Runs native path validation to |new_peer|.  On failure the backend must
  /// keep the old path usable; the adapter calls Rollback() immediately.
  virtual Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) = 0;
  virtual void Rollback() noexcept = 0;
  virtual std::shared_ptr<Stream> stream() const = 0;
  virtual Endpoint peer_endpoint() const = 0;
  virtual P2pQuicBackendStats stats() const = 0;
  virtual P2pLinkMetrics link_metrics() const = 0;
  virtual void Close() = 0;
};

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

class UVPP_API P2pQuicDataTransport final : public P2pDataTransport,
                                            public std::enable_shared_from_this<P2pQuicDataTransport> {
 public:
  static Result<std::shared_ptr<P2pQuicDataTransport>> Create(
      Loop* loop, std::shared_ptr<UdpMainSocket> socket,
      P2pQuicTransportOptions options, std::shared_ptr<P2pQuicBackend> backend);

  ~P2pQuicDataTransport() override;

  /// Performs TLS 1.3 handshake + initial path validation through the backend.
  Task<Result<void>> Connect(CancelToken token = {});

  Loop* loop() const noexcept override { return loop_; }
  P2pDataMode mode() const noexcept override { return P2pDataMode::kQuicCipher; }
  P2pSecurityMode security() const noexcept override { return options_.security; }
  Endpoint peer_endpoint() const override;
  std::shared_ptr<Stream> stream() const override;
  std::size_t WriteQueueSize() const noexcept override;
  P2pDataTransportStats stats() const override;
  void SetLinkMetrics(const P2pLinkMetrics& metrics) noexcept override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

  bool connected() const noexcept { return connected_; }
  const P2pQuicIds& ids() const noexcept { return options_.ids; }
  const std::shared_ptr<P2pQuicBackend>& backend() const noexcept { return backend_; }

 private:
  P2pQuicDataTransport(Loop* loop, std::shared_ptr<UdpMainSocket> socket,
                       P2pQuicTransportOptions options, std::shared_ptr<P2pQuicBackend> backend)
      : loop_(loop),
        socket_(std::move(socket)),
        options_(std::move(options)),
        backend_(std::move(backend)) {}

  int SendRaw(const Endpoint& to, std::span<const std::uint8_t> datagram);
  void OnDatagram(const Endpoint& from, std::span<const std::uint8_t> packet);
  void ClearSink() noexcept;

  Loop* loop_ = nullptr;
  std::shared_ptr<UdpMainSocket> socket_;
  P2pQuicTransportOptions options_{};
  std::shared_ptr<P2pQuicBackend> backend_;
  bool connected_ = false;
  bool closed_ = false;
  P2pLinkMetrics metrics_{};
  std::uint64_t datagrams_sent_ = 0;
  std::uint64_t datagrams_received_ = 0;
  std::uint64_t bytes_sent_ = 0;
  std::uint64_t bytes_received_ = 0;
  std::uint64_t migrations_ = 0;
  std::uint64_t rollbacks_ = 0;
  P2pEventCallback observer_;
};

#endif  // UVPP_HAS_P2P_UDP

// ---------------------------------------------------------------------------
// Optional direct public TCP/TLS fast path (pre-punch only)
// ---------------------------------------------------------------------------

struct UVPP_API P2pDirectTcpOptions {
  bool prefer_direct_public_tcp = false;
  P2pReachability reachability = P2pReachability::kReflexive;
  P2pSecurityMode security = P2pSecurityMode::kTransportNative;
  std::uint8_t common_modes = 0;  ///< must include kP2pModeBitTcpDirect
};

enum class P2pDirectTcpOutcome : std::uint8_t {
  kDisabled = 0,       ///< policy switch off
  kNotEligible = 1,    ///< private/reflexive candidate, mode or security not eligible
  kFailed = 2,         ///< dial/TLS failed: caller proceeds to UDP hole punching
  kConnected = 3,      ///< direct TCP/TLS data path established
};

struct UVPP_API P2pDirectTcpResult {
  P2pDirectTcpOutcome outcome = P2pDirectTcpOutcome::kDisabled;
  int error = 0;
  std::shared_ptr<Stream> stream;
};

using P2pTcpDialResult = Result<std::shared_ptr<Stream>>;
using P2pTcpDialFn =
    std::function<Task<P2pTcpDialResult>(const Endpoint&, CancelToken)>;

/// Tries the pre-punch TCP/TLS fast path.  Never throws; any dial/TLS error is
/// returned as kFailed so the caller enters the normal UVNP punch flow.  TCP is
/// not a fallback mode after punching.
UVPP_API Task<P2pDirectTcpResult> TryP2pDirectTcp(const P2pDirectTcpOptions& options,
                                                  const Endpoint& peer,
                                                  P2pTcpDialFn dialer,
                                                  CancelToken token = {});

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
/// Ready-made dialer helper: TCP dial through |dialer| then TLS handshake with
/// |tls| (hostname verification/SNI come from the context).  Injectable into
/// TryP2pDirectTcp().
UVPP_API Task<Result<std::shared_ptr<Stream>>> DialP2pTlsTcp(
    std::shared_ptr<Dialer> dialer, std::shared_ptr<TlsContext> tls, Endpoint peer,
    CancelToken token = {});
#endif

class UVPP_API P2pTcpDirectTransport final : public P2pDataTransport {
 public:
  static Result<std::shared_ptr<P2pTcpDirectTransport>> Create(
      Endpoint peer, std::shared_ptr<Stream> stream,
      P2pSecurityMode security = P2pSecurityMode::kTransportNative);

  ~P2pTcpDirectTransport() override = default;

  Loop* loop() const noexcept override;
  P2pDataMode mode() const noexcept override { return P2pDataMode::kTcpDirect; }
  P2pSecurityMode security() const noexcept override { return security_; }
  Endpoint peer_endpoint() const override { return peer_; }
  std::shared_ptr<Stream> stream() const override { return stream_; }
  std::size_t WriteQueueSize() const noexcept override;
  P2pDataTransportStats stats() const override;
  void SetLinkMetrics(const P2pLinkMetrics& metrics) noexcept override;
  Task<Result<void>> Migrate(const Endpoint& new_peer, CancelToken token = {}) override;
  void Abort() noexcept override;

 private:
  P2pTcpDirectTransport(Endpoint peer, std::shared_ptr<Stream> stream,
                        P2pSecurityMode security)
      : peer_(peer), stream_(std::move(stream)), security_(security) {}

  Endpoint peer_{};
  std::shared_ptr<Stream> stream_;
  P2pSecurityMode security_ = P2pSecurityMode::kTransportNative;
  P2pLinkMetrics metrics_{};
};

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace p2p
}  // namespace uvpp
