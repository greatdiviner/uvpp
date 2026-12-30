// uvpp - unified P2P negotiation protocol (UVNP) message layer and selection.
//
// Design: docs/DESIGN.md §17.78 and docs/PLAN-P2P-UNIFIED-NEGOTIATION.md.
// This layer is transport-agnostic: fixed-limit wire messages, capability
// intersection, deterministic mode/path selection and a small negotiation state
// machine.  Data-plane dialing and key schedule are layered above/below it.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/endpoint.h>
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

enum class Transport : std::uint8_t {
  kKcp = 1,
  kQuic = 2,
  kTcp = 3,
};
using P2pTransport [[deprecated("use Transport")]] = Transport;


enum class SecurityMode : std::uint8_t {
  kAead = 1,            ///< 业务层 AEAD/HMAC 信封
  kTransportNative = 2, ///< QUIC TLS 1.3 或 TCP TLS 1.2/1.3
  kPlainTag = 3,        ///< KCP 明文 + 4 字节 session_tag（仅显式允许）
  kPlain = 4,           ///< 无认证明文（仅 loopback/调试，禁止自动选型）
};
using P2pSecurityMode [[deprecated("use SecurityMode")]] = SecurityMode;


enum class DataMode : std::uint8_t {
  kNone = 0,
  kQuicCipher = 1,
  kKcpCipher = 2,
  kKcpCipherFec = 3,
  /// T0 可选公网 TCP/TLS 快速路径（打洞前），不属于 UDP 打洞后的三模式。
  kTcpDirect = 4,
};
using P2pDataMode [[deprecated("use DataMode")]] = DataMode;


inline constexpr std::uint8_t kP2pModeBitQuicCipher = 1u << 0;
inline constexpr std::uint8_t kP2pModeBitKcpCipher = 1u << 1;
inline constexpr std::uint8_t kP2pModeBitKcpCipherFec = 1u << 2;
inline constexpr std::uint8_t kP2pModeBitTcpDirect = 1u << 3;

inline constexpr std::uint8_t P2pDataModeBit(DataMode mode) noexcept {
  switch (mode) {
    case DataMode::kQuicCipher:
      return kP2pModeBitQuicCipher;
    case DataMode::kKcpCipher:
      return kP2pModeBitKcpCipher;
    case DataMode::kKcpCipherFec:
      return kP2pModeBitKcpCipherFec;
    case DataMode::kTcpDirect:
      return kP2pModeBitTcpDirect;
    case DataMode::kNone:
      return 0;
  }
  return 0;
}

inline constexpr std::uint8_t P2pTransportBit(Transport transport) noexcept {
  switch (transport) {
    case Transport::kKcp:
      return 1u << 0;
    case Transport::kQuic:
      return 1u << 1;
    case Transport::kTcp:
      return 1u << 2;
  }
  return 0;
}

enum class Reachability : std::uint8_t {
  kHost = 1,
  kDirectPublic = 2,
  kReflexive = 3,
  kRelay = 4,
};
using P2pReachability [[deprecated("use Reachability")]] = Reachability;


inline constexpr std::uint16_t kP2pTlvFlagCritical = 0x0001;
inline constexpr std::uint16_t kP2pMsgFlagTrickle = 0x0001;
inline constexpr std::uint16_t kP2pMsgFlagNomination = 0x0002;
inline constexpr std::uint16_t kP2pMsgFlagRelayAllowed = 0x0004;
inline constexpr std::uint16_t kP2pMsgKnownFlags =
    kP2pMsgFlagTrickle | kP2pMsgFlagNomination | kP2pMsgFlagRelayAllowed;

struct UVPP_API Capability {
  Transport transport = Transport::kKcp;
  SecurityMode security = SecurityMode::kAead;
  bool supports_migration = false;
  bool supports_relay = false;
  bool supports_fec = false;
  /// 本端偏好 0..255；只在同层/同模式内参与评分。
  std::uint8_t preference = 0;
};
using P2pCapability [[deprecated("use Capability")]] = Capability;


/// 固定上限的能力集合（最多 8 项，不分配无界 vector）。
struct UVPP_API CapabilitySet {
  std::array<Capability, kP2pMaxCapabilities> items{};
  std::size_t size = 0;

  Result<void> Add(const Capability& capability);
  bool Contains(Transport transport, SecurityMode security) const noexcept;
  const Capability* Find(Transport transport, SecurityMode security) const noexcept;
  bool empty() const noexcept { return size == 0; }
};
using P2pCapabilitySet [[deprecated("use CapabilitySet")]] = CapabilitySet;


UVPP_API CapabilitySet MakeP2pCapabilities(std::initializer_list<Capability> items);

struct UVPP_API P2pCandidate {
  /// 1..65535；仅在本端候选表内唯一。与对端候选组合成 32-bit path_id。
  std::uint16_t id = 0;
  Endpoint endpoint;
  std::uint8_t transport_mask = 0;
  Reachability reachability = Reachability::kHost;
  bool direct_public = false;
  std::uint32_t priority = 0;
  /// 最近一次探测/缓存的延迟估计与丢包（毫秒 / 千分比）。
  std::uint16_t latency_ms = 0;
  std::uint16_t loss_permille = 0;
  /// 中继额外成本；直连为 0。
  std::uint16_t relay_cost = 0;
};

/// 未知可选 TLV：flags 含 kP2pTlvFlagCritical 时解码端必须拒绝（UV_ENOTSUP）。
struct UVPP_API Tlv {
  std::uint16_t id = 0;
  std::uint16_t flags = 0;
  std::string value;
};
using P2pTlv [[deprecated("use Tlv")]] = Tlv;


enum class MessageType : std::uint8_t {
  kOffer = 1,
  kAnswer = 2,
  kCandidate = 3,
  kSelect = 4,
  kCommit = 5,
  kAbort = 6,
};
using P2pMessageType [[deprecated("use MessageType")]] = MessageType;


struct UVPP_API Offer {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::uint64_t nonce = 0;
  std::uint64_t expires_ms = 0;
  std::uint32_t preferred_order = 0;
  std::uint8_t tie_breaker = 0;
  /// 本端支持的 DataMode 位图（P2pDataModeBit 的组合）。
  std::uint8_t modes = 0;
  std::string local_peer_id;
  std::string signaling_ticket;
  std::string key_share;
  CapabilitySet capabilities;
  std::vector<P2pCandidate> candidates;
  std::vector<Tlv> extra_tlvs;
};
using P2pOffer [[deprecated("use Offer")]] = Offer;


struct UVPP_API Answer {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::uint64_t nonce = 0;
  std::uint8_t modes = 0;
  std::string local_peer_id;
  std::string key_share;
  CapabilitySet capabilities;
  std::vector<P2pCandidate> candidates;
  /// 响应方可接受的发起方候选 id 集合（空 = 不限制）。
  std::vector<std::uint16_t> accepted_candidate_ids;
  std::int32_t error_code = 0;
  std::vector<Tlv> extra_tlvs;
};
using P2pAnswer [[deprecated("use Answer")]] = Answer;


struct UVPP_API CandidateSignal {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  P2pCandidate candidate;
  std::vector<Tlv> extra_tlvs;
};
using P2pCandidateSignal [[deprecated("use CandidateSignal")]] = CandidateSignal;


struct UVPP_API P2pSelect {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  DataMode mode = DataMode::kKcpCipher;
  Transport transport = Transport::kKcp;
  SecurityMode security = SecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint16_t local_candidate_id = 0;
  std::uint16_t remote_candidate_id = 0;
  std::uint8_t tie_breaker = 0;
  std::vector<Tlv> extra_tlvs;
};


struct UVPP_API Commit {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  DataMode mode = DataMode::kKcpCipher;
  Transport transport = Transport::kKcp;
  SecurityMode security = SecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint64_t conv = 0;
  std::uint32_t session_tag = 0;
  std::vector<Tlv> extra_tlvs;
};
using P2pCommit [[deprecated("use Commit")]] = Commit;


struct UVPP_API Abort {
  std::uint8_t version = kP2pNegotiationVersion;
  std::uint16_t flags = 0;
  std::uint64_t session_id = 0;
  std::int32_t error_code = 0;
  std::string reason;
  std::vector<Tlv> extra_tlvs;
};
using P2pAbort [[deprecated("use Abort")]] = Abort;


using NegotiationMessage =
    std::variant<Offer, Answer, CandidateSignal, P2pSelect, Commit, Abort>;
using P2pNegotiationMessage [[deprecated("use NegotiationMessage")]] = NegotiationMessage;


UVPP_API Result<std::string> EncodeP2pOffer(const Offer& offer);
UVPP_API Result<Offer> DecodeP2pOffer(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pAnswer(const Answer& answer);
UVPP_API Result<Answer> DecodeP2pAnswer(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pCandidateSignal(const CandidateSignal& signal);
UVPP_API Result<CandidateSignal> DecodeP2pCandidateSignal(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pSelect(const P2pSelect& select);
UVPP_API Result<P2pSelect> DecodeP2pSelect(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pCommit(const Commit& commit);
UVPP_API Result<Commit> DecodeP2pCommit(std::span<const std::uint8_t> bytes);
UVPP_API Result<std::string> EncodeP2pAbort(const Abort& abort);
UVPP_API Result<Abort> DecodeP2pAbort(std::span<const std::uint8_t> bytes);

UVPP_API Result<std::string> EncodeP2pMessage(const NegotiationMessage& message);
UVPP_API Result<NegotiationMessage> DecodeP2pMessage(std::span<const std::uint8_t> bytes);
UVPP_API Result<MessageType> PeekP2pMessageType(std::span<const std::uint8_t> bytes);
UVPP_API bool IsP2pNegotiationMessage(std::span<const std::uint8_t> bytes) noexcept;

/// 规范 transcript：domain separator + 四个 canonical 编码的长度前缀拼接。
UVPP_API Result<std::string> EncodeP2pTranscript(const Offer& offer, const Answer& answer,
                                                 const P2pSelect& select, const Commit& commit);

/// 当前构建/运行环境的可用能力（编译开关映射；可在测试/嵌入方覆盖）。
struct UVPP_API LocalEnvironment {
  bool quic_available = false;
  bool tcp_tls_available = false;
  bool kcp_fec_available = false;
};
using P2pLocalEnvironment [[deprecated("use LocalEnvironment")]] = LocalEnvironment;


UVPP_API LocalEnvironment DefaultP2pEnvironment() noexcept;

/// 由本端能力+环境推导可声明的 data-mode 位图。
UVPP_API std::uint8_t P2pSupportedDataModes(const CapabilitySet& capabilities,
                                            const LocalEnvironment& environment) noexcept;

/// 重新验证 Offer/Answer 的 (transport,security) 交集，返回双方都支持且本端环境可用的模式位图。
UVPP_API std::uint8_t P2pIntersectDataModes(const Offer& offer, const Answer& answer,
                                            const LocalEnvironment& environment) noexcept;

struct UVPP_API SelectionWeights {
  int migration_bonus = 10000;
  int preference_local = 1000;
  int preference_remote = 1000;
  int latency_bucket = 200;
  int loss_bucket = 100;
};
using P2pSelectionWeights [[deprecated("use SelectionWeights")]] = SelectionWeights;


struct UVPP_API SelectionPolicy {
  bool require_secure = true;
  /// 仅受控内网显式允许；任何自动选型永远不会落到 kPlainTag/kPlain。
  bool allow_plaintext = false;
  bool prefer_direct_public_tcp = false;
  std::uint32_t preferred_order = 0;
  /// 起始链路丢包百分比（用于恶劣链路直达 KCP 密文+FEC）。
  double initial_loss_percent = 0.0;
  SelectionWeights weights{};
};
using P2pSelectionPolicy [[deprecated("use SelectionPolicy")]] = SelectionPolicy;

struct UVPP_API Selection {
  DataMode mode = DataMode::kNone;
  Transport transport = Transport::kKcp;
  SecurityMode security = SecurityMode::kAead;
  std::uint32_t path_id = 0;
  std::uint16_t local_candidate_id = 0;
  std::uint16_t remote_candidate_id = 0;
  std::int64_t score = 0;
  std::uint8_t common_modes = 0;
};
using P2pSelection [[deprecated("use Selection")]] = Selection;


/// 起步模式：默认 QUIC 密文 → KCP 密文；初始丢包 >=20% 且双方支持时直达 KCP 密文+FEC。
UVPP_API Result<DataMode> ChooseP2pInitialMode(const Offer& offer, const Answer& answer,
                                                  const SelectionPolicy& policy,
                                                  const LocalEnvironment& environment);

/// 确定性选型：T0 可选公网 TCP/TLS → T1 QUIC 密文 → T2 KCP 密文 → T3 仅显式策略。
/// 主备路径按固定整数评分与 tie-break 选出，双方独立计算结果一致。
UVPP_API Result<Selection> SelectP2pPath(const Offer& offer, const Answer& answer,
                                            const SelectionPolicy& policy,
                                            const LocalEnvironment& environment);

/// 响应方校验 offerer 的 P2pSelect 是否落在能力交集与可达候选内。
UVPP_API Result<void> ValidateP2pSelect(const Offer& offer, const Answer& answer,
                                        const P2pSelect& select, const SelectionPolicy& policy,
                                        const LocalEnvironment& environment);

enum class NegotiationState : std::uint8_t {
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
using P2pNegotiationState [[deprecated("use NegotiationState")]] = NegotiationState;


struct UVPP_API NegotiationTimeouts {
  std::chrono::milliseconds offer_answer{5000};
  std::chrono::milliseconds committing{2000};
  std::chrono::milliseconds handshake{15000};
};
using P2pNegotiationTimeouts [[deprecated("use NegotiationTimeouts")]] = NegotiationTimeouts;


enum class TransitionKind : std::uint8_t {
  kAccepted = 1,
  kDuplicate = 2,
  kIgnored = 3,
};
using P2pTransitionKind [[deprecated("use TransitionKind")]] = TransitionKind;


struct UVPP_API Transition {
  TransitionKind kind = TransitionKind::kAccepted;
  NegotiationState state = NegotiationState::kIdle;
};
using P2pTransition [[deprecated("use Transition")]] = Transition;


/// 无 I/O 的协商状态机：校验 session/顺序/重复/超时；资源与重试由上层负责。
class UVPP_API NegotiationMachine final
    : public std::enable_shared_from_this<NegotiationMachine> {
 public:
  static Result<std::shared_ptr<NegotiationMachine>> Create(
      std::uint64_t session_id, bool initiator, NegotiationTimeouts timeouts = {});

  NegotiationState state() const noexcept { return state_; }
  std::uint64_t session_id() const noexcept { return session_id_; }
  bool initiator() const noexcept { return initiator_; }
  std::uint64_t deadline_ms() const noexcept { return deadline_ms_; }
  int last_error() const noexcept { return last_error_; }
  /// Optional fixed-cardinality observability hook (phase + selected mode).
  void SetObserver(EventCallback observer) { observer_ = std::move(observer); }

  Result<Transition> SendOffer(const Offer& offer);
  Result<Transition> ReceiveOffer(const Offer& offer);
  Result<Transition> SendAnswer(const Answer& answer);
  Result<Transition> ReceiveAnswer(const Answer& answer);
  Result<Transition> ReceiveCandidate(const CandidateSignal& candidate);
  Result<Transition> SendSelect(const P2pSelect& select);
  Result<Transition> ReceiveSelect(const P2pSelect& select);
  Result<Transition> SendCommit(const Commit& commit);
  Result<Transition> ReceiveCommit(const Commit& commit);
  Result<Transition> ReceiveAbort(const Abort& abort);
  Result<Transition> Cancel();
  Result<Transition> Expire(std::uint64_t now_ms);

 private:
  NegotiationMachine(std::uint64_t session_id, bool initiator, NegotiationTimeouts timeouts);

  bool terminal() const noexcept;
  Transition Make(TransitionKind kind) const noexcept;
  bool HasOfferCandidate(std::uint16_t id) const noexcept;
  bool HasAnswerCandidate(std::uint16_t id) const noexcept;
  void TouchDeadline(std::chrono::milliseconds phase);

  std::uint64_t session_id_ = 0;
  bool initiator_ = false;
  NegotiationTimeouts timeouts_{};
  std::uint64_t created_ms_ = 0;
  std::uint64_t phase_deadline_ms_ = 0;
  std::uint64_t deadline_ms_ = 0;
  NegotiationState state_ = NegotiationState::kIdle;
  int last_error_ = 0;
  std::optional<Offer> offer_;
  std::optional<Answer> answer_;
  std::optional<P2pSelect> select_;
  std::optional<Commit> commit_;
  EventCallback observer_;
};
using P2pNegotiationMachine [[deprecated("use NegotiationMachine")]] = NegotiationMachine;


#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp
