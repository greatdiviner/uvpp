// uvpp - unified P2P negotiation protocol (UVNP) message layer and selection.
//
// Design: docs/DESIGN.md §17.78 and docs/PLAN-P2P-UNIFIED-NEGOTIATION.md.
// This layer is transport-agnostic: fixed-limit wire messages, capability
// intersection, deterministic mode/path selection and a small negotiation state
// machine.  Data-plane dialing and key schedule are layered above/below it.

#pragma once

#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/core/result.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <utility>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

inline constexpr std::uint8_t kP2pNegotiationVersion = 1;
inline constexpr std::size_t kP2pMaxCapabilities = 8;
inline constexpr std::size_t kP2pMaxCandidates = 32;
inline constexpr std::size_t kP2pMaxExtraTlvs = 16;
inline constexpr std::size_t kP2pMaxTlvValue = 1024;
inline constexpr std::size_t kP2pMaxMessageBytes = 65535;

enum class P2pTransport : std::uint8_t {
  kKcp = 1,
  kQuic = 2,
  kTcp = 3,
};

enum class P2pSecurityMode : std::uint8_t {
  kAead = 1,            ///< 业务层 AEAD/HMAC 信封
  kTransportNative = 2, ///< QUIC TLS 1.3 或 TCP TLS 1.2/1.3
  kPlainTag = 3,        ///< KCP 明文 + 4 字节 session_tag（仅显式允许）
  kPlain = 4,           ///< 无认证明文（仅 loopback/调试，禁止自动选型）
};

enum class P2pDataMode : std::uint8_t {
  kNone = 0,
  kQuicCipher = 1,
  kKcpCipher = 2,
  kKcpCipherFec = 3,
  /// T0 可选公网 TCP/TLS 快速路径（打洞前），不属于 UDP 打洞后的三模式。
  kTcpDirect = 4,
};

inline constexpr std::uint8_t kP2pModeBitQuicCipher = 1u << 0;
inline constexpr std::uint8_t kP2pModeBitKcpCipher = 1u << 1;
inline constexpr std::uint8_t kP2pModeBitKcpCipherFec = 1u << 2;
inline constexpr std::uint8_t kP2pModeBitTcpDirect = 1u << 3;

inline constexpr std::uint8_t P2pDataModeBit(P2pDataMode mode) noexcept {
  switch (mode) {
    case P2pDataMode::kQuicCipher:
      return kP2pModeBitQuicCipher;
    case P2pDataMode::kKcpCipher:
      return kP2pModeBitKcpCipher;
    case P2pDataMode::kKcpCipherFec:
      return kP2pModeBitKcpCipherFec;
    case P2pDataMode::kTcpDirect:
      return kP2pModeBitTcpDirect;
    case P2pDataMode::kNone:
      return 0;
  }
  return 0;
}

inline constexpr std::uint8_t P2pTransportBit(P2pTransport transport) noexcept {
  switch (transport) {
    case P2pTransport::kKcp:
      return 1u << 0;
    case P2pTransport::kQuic:
      return 1u << 1;
    case P2pTransport::kTcp:
      return 1u << 2;
  }
  return 0;
}

enum class P2pReachability : std::uint8_t {
  kHost = 1,
  kDirectPublic = 2,
  kReflexive = 3,
  kRelay = 4,
};

inline constexpr std::uint16_t kP2pTlvFlagCritical = 0x0001;
inline constexpr std::uint16_t kP2pMsgFlagTrickle = 0x0001;
inline constexpr std::uint16_t kP2pMsgFlagNomination = 0x0002;
inline constexpr std::uint16_t kP2pMsgFlagRelayAllowed = 0x0004;
inline constexpr std::uint16_t kP2pMsgKnownFlags =
    kP2pMsgFlagTrickle | kP2pMsgFlagNomination | kP2pMsgFlagRelayAllowed;

struct UVPP_API P2pCapability {
  P2pTransport transport = P2pTransport::kKcp;
  P2pSecurityMode security = P2pSecurityMode::kAead;
  bool supports_migration = false;
  bool supports_relay = false;
  bool supports_fec = false;
  /// 本端偏好 0..255；只在同层/同模式内参与评分。
  std::uint8_t preference = 0;
};

/// 固定上限的能力集合（最多 8 项，不分配无界 vector）。
struct UVPP_API P2pCapabilitySet {
  std::array<P2pCapability, kP2pMaxCapabilities> items{};
  std::size_t size = 0;

  Result<void> Add(const P2pCapability& capability);
  bool Contains(P2pTransport transport, P2pSecurityMode security) const noexcept;
  const P2pCapability* Find(P2pTransport transport, P2pSecurityMode security) const noexcept;
  bool empty() const noexcept { return size == 0; }
};

UVPP_API P2pCapabilitySet MakeP2pCapabilities(std::initializer_list<P2pCapability> items);

struct UVPP_API P2pCandidate {
  /// 1..65535；仅在本端候选表内唯一。与对端候选组合成 32-bit path_id。
  std::uint16_t id = 0;
  Endpoint endpoint;
  std::uint8_t transport_mask = 0;
  P2pReachability reachability = P2pReachability::kHost;
  bool direct_public = false;
  std::uint32_t priority = 0;
  /// 最近一次探测/缓存的延迟估计与丢包（毫秒 / 千分比）。
  std::uint16_t latency_ms = 0;
  std::uint16_t loss_permille = 0;
  /// 中继额外成本；直连为 0。
  std::uint16_t relay_cost = 0;
};

/// 未知可选 TLV：flags 含 kP2pTlvFlagCritical 时解码端必须拒绝（UV_ENOTSUP）。
struct UVPP_API P2pTlv {
  std::uint16_t id = 0;
  std::uint16_t flags = 0;
  std::string value;
};

enum class P2pMessageType : std::uint8_t {
  kOffer = 1,
  kAnswer = 2,
  kCandidate = 3,
  kSelect = 4,
  kCommit = 5,
  kAbort = 6,
};

struct UVPP_API P2pOffer {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::uint64_t nonce = 0;
  std::uint64_t expires_ms = 0;
  std::uint32_t preferred_order = 0;
  std::uint8_t tie_breaker = 0;
  /// 本端支持的 P2pDataMode 位图（P2pDataModeBit 的组合）。
  std::uint8_t modes = 0;
  std::string local_peer_id;
  std::string signaling_ticket;
  std::string key_share;
  P2pCapabilitySet capabilities;
  std::vector<P2pCandidate> candidates;
  std::vector<P2pTlv> extra_tlvs;
};

struct UVPP_API P2pAnswer {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::uint64_t nonce = 0;
  std::uint8_t modes = 0;
  std::string local_peer_id;
  std::string key_share;
  P2pCapabilitySet capabilities;
  std::vector<P2pCandidate> candidates;
  /// 响应方可接受的发起方候选 id 集合（空 = 不限制）。
  std::vector<std::uint16_t> accepted_candidate_ids;
  std::int32_t error_code = 0;
  std::vector<P2pTlv> extra_tlvs;
};

struct UVPP_API P2pCandidateSignal {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  P2pCandidate candidate;
  std::vector<P2pTlv> extra_tlvs;
};

struct UVPP_API P2pSelect {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  P2pDataMode mode = P2pDataMode::kKcpCipher;
  P2pTransport transport = P2pTransport::kKcp;
  P2pSecurityMode security = P2pSecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint16_t local_candidate_id = 0;
  std::uint16_t remote_candidate_id = 0;
  std::uint8_t tie_breaker = 0;
  std::vector<P2pTlv> extra_tlvs;
};

struct UVPP_API P2pCommit {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  P2pDataMode mode = P2pDataMode::kKcpCipher;
  P2pTransport transport = P2pTransport::kKcp;
  P2pSecurityMode security = P2pSecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint64_t conv = 0;
  std::uint32_t session_tag = 0;
  std::vector<P2pTlv> extra_tlvs;
};

struct UVPP_API P2pAbort {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::int32_t error_code = 0;
  std::string reason;
  std::vector<P2pTlv> extra_tlvs;
};

using P2pNegotiationMessage =
    std::variant<P2pOffer, P2pAnswer, P2pCandidateSignal, P2pSelect, P2pCommit, P2pAbort>;

UVPP_API Result<std::string> EncodeP2pOffer(const P2pOffer& offer);
UVPP_API Result<P2pOffer> DecodeP2pOffer(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pAnswer(const P2pAnswer& answer);
UVPP_API Result<P2pAnswer> DecodeP2pAnswer(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pCandidateSignal(const P2pCandidateSignal& signal);
UVPP_API Result<P2pCandidateSignal> DecodeP2pCandidateSignal(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pSelect(const P2pSelect& select);
UVPP_API Result<P2pSelect> DecodeP2pSelect(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pCommit(const P2pCommit& commit);
UVPP_API Result<P2pCommit> DecodeP2pCommit(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pAbort(const P2pAbort& abort);
UVPP_API Result<P2pAbort> DecodeP2pAbort(std::span<const std::uint8_t> bytes);

UVPP_API Result<std::string> EncodeP2pMessage(const P2pNegotiationMessage& message);
UVPP_API Result<P2pNegotiationMessage> DecodeP2pMessage(std::span<const std::uint8_t> bytes);
UVPP_API Result<P2pMessageType> PeekP2pMessageType(std::span<const std::uint8_t> bytes);
UVPP_API bool IsP2pNegotiationMessage(std::span<const std::uint8_t> bytes) noexcept;

/// 规范 transcript：domain separator + 四个 canonical 编码的长度前缀拼接。
UVPP_API Result<std::string> EncodeP2pTranscript(const P2pOffer& offer, const P2pAnswer& answer,
                                                 const P2pSelect& select, const P2pCommit& commit);

/// 当前构建/运行环境的可用能力（编译开关映射；可在测试/嵌入方覆盖）。
struct UVPP_API P2pLocalEnvironment {
  bool quic_available = false;
  bool tcp_tls_available = false;
  bool kcp_fec_available = false;
};

UVPP_API P2pLocalEnvironment DefaultP2pEnvironment() noexcept;

/// 由本端能力+环境推导可声明的 data-mode 位图。
UVPP_API std::uint8_t P2pSupportedDataModes(const P2pCapabilitySet& capabilities,
                                            const P2pLocalEnvironment& environment) noexcept;

/// 重新验证 Offer/Answer 的 (transport,security) 交集，返回双方都支持且本端环境可用的模式位图。
UVPP_API std::uint8_t P2pIntersectDataModes(const P2pOffer& offer, const P2pAnswer& answer,
                                            const P2pLocalEnvironment& environment) noexcept;

struct UVPP_API P2pSelectionWeights {
  int migration_bonus = 10000;
  int preference_local = 1000;
  int preference_remote = 1000;
  int latency_bucket = 200;
  int loss_bucket = 100;
};

struct UVPP_API P2pSelectionPolicy {
  bool require_secure = true;
  /// 仅受控内网显式允许；任何自动选型永远不会落到 kPlainTag/kPlain。
  bool allow_plaintext = false;
  bool prefer_direct_public_tcp = false;
  std::uint32_t preferred_order = 0;
  /// 起始链路丢包百分比（用于恶劣链路直达 KCP 密文+FEC）。
  double initial_loss_percent = 0.0;
  P2pSelectionWeights weights{};
};

struct UVPP_API P2pSelection {
  P2pDataMode mode = P2pDataMode::kNone;
  P2pTransport transport = P2pTransport::kKcp;
  P2pSecurityMode security = P2pSecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint16_t local_candidate_id = 0;
  std::uint16_t remote_candidate_id = 0;
  std::int64_t score = 0;
  std::uint8_t common_modes = 0;
};

/// 起步模式：默认 QUIC 密文 → KCP 密文；初始丢包 >=20% 且双方支持时直达 KCP 密文+FEC。
UVPP_API Result<P2pDataMode> ChooseP2pInitialMode(const P2pOffer& offer, const P2pAnswer& answer,
                                                  const P2pSelectionPolicy& policy,
                                                  const P2pLocalEnvironment& environment);

/// 确定性选型：T0 可选公网 TCP/TLS → T1 QUIC 密文 → T2 KCP 密文 → T3 仅显式策略。
/// 主备路径按固定整数评分与 tie-break 选出，双方独立计算结果一致。
UVPP_API Result<P2pSelection> SelectP2pPath(const P2pOffer& offer, const P2pAnswer& answer,
                                            const P2pSelectionPolicy& policy,
                                            const P2pLocalEnvironment& environment);

/// 响应方校验 offerer 的 Select 是否落在能力交集与可达候选内。
UVPP_API Result<void> ValidateP2pSelect(const P2pOffer& offer, const P2pAnswer& answer,
                                        const P2pSelect& select, const P2pSelectionPolicy& policy,
                                        const P2pLocalEnvironment& environment);

enum class P2pNegotiationState : std::uint8_t {
  kIdle = 0,
  kOfferSent = 1,
  kAnswerReceived = 2,
  kOfferReceived = 3,
  kAnswerSent = 4,
  kSelected = 5,
  kCommitted = 6,
  kFailed = 7,
  kClosed = 8,
};

struct UVPP_API P2pNegotiationTimeouts {
  std::chrono::milliseconds offer_answer{5000};
  std::chrono::milliseconds committing{2000};
  std::chrono::milliseconds handshake{15000};
};

enum class P2pTransitionKind : std::uint8_t {
  kAccepted = 1,
  kDuplicate = 2,
  kIgnored = 3,
};

struct UVPP_API P2pTransition {
  P2pTransitionKind kind = P2pTransitionKind::kAccepted;
  P2pNegotiationState state = P2pNegotiationState::kIdle;
};

/// 无 I/O 的协商状态机：校验 session/顺序/重复/超时；资源与重试由上层负责。
class UVPP_API P2pNegotiationMachine final
    : public std::enable_shared_from_this<P2pNegotiationMachine> {
 public:
  static Result<std::shared_ptr<P2pNegotiationMachine>> Create(
      std::uint64_t session_id, bool initiator, P2pNegotiationTimeouts timeouts = {});

  P2pNegotiationState state() const noexcept { return state_; }
  std::uint64_t session_id() const noexcept { return session_id_; }
  bool initiator() const noexcept { return initiator_; }
  std::uint64_t deadline_ms() const noexcept { return deadline_ms_; }
  int last_error() const noexcept { return last_error_; }
  /// Optional fixed-cardinality observability hook (phase + selected mode).
  void SetObserver(P2pEventCallback observer) { observer_ = std::move(observer); }

  Result<P2pTransition> SendOffer(const P2pOffer& offer);
  Result<P2pTransition> ReceiveOffer(const P2pOffer& offer);
  Result<P2pTransition> SendAnswer(const P2pAnswer& answer);
  Result<P2pTransition> ReceiveAnswer(const P2pAnswer& answer);
  Result<P2pTransition> ReceiveCandidate(const P2pCandidateSignal& candidate);
  Result<P2pTransition> SendSelect(const P2pSelect& select);
  Result<P2pTransition> ReceiveSelect(const P2pSelect& select);
  Result<P2pTransition> SendCommit(const P2pCommit& commit);
  Result<P2pTransition> ReceiveCommit(const P2pCommit& commit);
  Result<P2pTransition> ReceiveAbort(const P2pAbort& abort);
  Result<P2pTransition> Cancel();
  Result<P2pTransition> Expire(std::uint64_t now_ms);

 private:
  P2pNegotiationMachine(std::uint64_t session_id, bool initiator, P2pNegotiationTimeouts timeouts);

  bool terminal() const noexcept;
  P2pTransition Make(P2pTransitionKind kind) const noexcept;
  bool HasOfferCandidate(std::uint16_t id) const noexcept;
  bool HasAnswerCandidate(std::uint16_t id) const noexcept;
  void TouchDeadline(std::chrono::milliseconds phase);

  std::uint64_t session_id_ = 0;
  bool initiator_ = false;
  P2pNegotiationTimeouts timeouts_{};
  std::uint64_t created_ms_ = 0;
  std::uint64_t phase_deadline_ms_ = 0;
  std::uint64_t deadline_ms_ = 0;
  P2pNegotiationState state_ = P2pNegotiationState::kIdle;
  int last_error_ = 0;
  std::optional<P2pOffer> offer_;
  std::optional<P2pAnswer> answer_;
  std::optional<P2pSelect> select_;
  std::optional<P2pCommit> commit_;
  P2pEventCallback observer_;
};

#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp
