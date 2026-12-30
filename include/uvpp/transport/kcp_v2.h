// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/transport/kcp_auth.h>
#include <uvpp/core/result.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

/// KCP v2 wire format (PLAN-CONV64 v1.0).
///
/// v1 and v2 MUST NOT share a socket: v1 is 24-byte header + 32-bit conv + 4-byte
/// session tag, v2 is the 29-byte header below with a 64-bit conv and no session
/// tag. A deployment runs them on separate ports, or forces one version per peer.
///
/// Unified 29-byte little-endian data header:
///
///   0..7   conv64
///   8      ctrl       bits 5..4 = keyphase (0..3); all other bits reserved (0)
///   9      cmd        KCP command
///   10     frg
///   11..12 wnd
///   13..16 ts
///   17..20 sn
///   21..24 una
///   25..28 len        payload length, excludes the 16-byte AEAD tag
///
/// Plaintext frame  : header(29) || payload(len)
/// Ciphertext frame : header(29) || AEAD(key[phase], nonce=sn,
///                    AAD=header||src||dst, plaintext=payload) || tag(16)
///
/// The header is never encrypted. Any received ciphertext MUST pass AEAD
/// verification before its sequence window, path state, RTT, or KCP input are
/// touched -- see KcpV2Demux::OnDatagram().
inline constexpr std::size_t kKcpV2HeaderSize = 29;
inline constexpr std::size_t kKcpV2TagSize = 16;
inline constexpr std::size_t kKcpV2MinFrameSize = kKcpV2HeaderSize;

/// Control frames are fixed-layout and do NOT use the 29-byte data header.
///   magic "UVK2" | ver(1)=1 | cmd(1) | len(2) | payload(len)
/// This makes the control/data split unambiguous after the 64-bit conv lookup
/// fails, without parsing a guessed header version.
inline constexpr std::uint8_t kKcpV2ControlMagic[4] = {0x55, 0x56, 0x4B, 0x32};
inline constexpr std::uint8_t kKcpV2ControlVersion = 1;
inline constexpr std::size_t kKcpV2ControlHeaderSize = 8;
inline constexpr std::size_t kKcpV2ControlMaxPayload = 512;

inline constexpr std::uint8_t kKcpV2CmdPing = 0xC1;
inline constexpr std::uint8_t kKcpV2CmdPong = 0xC2;
inline constexpr std::uint8_t kKcpV2CmdConfirm = 0xC3;
/// Path-validation extension commands (control frames, random 16-byte nonce).
inline constexpr std::uint8_t kKcpV2CmdPathChallenge = 0xC4;
inline constexpr std::uint8_t kKcpV2CmdPathResponse = 0xC5;

inline constexpr std::uint8_t kKcpV2CtrlKeyPhaseMask = 0x30;
inline constexpr std::uint8_t kKcpV2CtrlKeyPhaseShift = 4;

struct KcpV2Header {
  std::uint64_t conv = 0;
  std::uint8_t ctrl = 0;
  std::uint8_t cmd = 0;
  std::uint8_t frg = 0;
  std::uint16_t wnd = 0;
  std::uint32_t ts = 0;
  std::uint32_t sn = 0;
  std::uint32_t una = 0;
  std::uint32_t len = 0;

  constexpr std::uint8_t key_phase() const noexcept {
    return static_cast<std::uint8_t>((ctrl & kKcpV2CtrlKeyPhaseMask) >> kKcpV2CtrlKeyPhaseShift);
  }
  void set_key_phase(std::uint8_t phase) noexcept {
    ctrl = static_cast<std::uint8_t>((ctrl & ~kKcpV2CtrlKeyPhaseMask) |
                                     ((phase & 0x03u) << kKcpV2CtrlKeyPhaseShift));
  }
};

/// Serializes exactly 29 bytes. Caller must ensure payload size == header.len.
UVPP_API void EncodeKcpV2Header(const KcpV2Header& header, std::uint8_t* out29) noexcept;
/// Decodes exactly 29 bytes. Returns false when |in| is shorter than 29 bytes.
UVPP_API bool DecodeKcpV2Header(std::span<const std::uint8_t> in, KcpV2Header* out) noexcept;
/// Returns true when |in| begins with a valid v2 control frame header.
UVPP_API bool IsKcpV2Control(std::span<const std::uint8_t> in) noexcept;

/// Key material for the four key phases. Empty keys fail closed.
struct KcpV2Keys {
  std::array<std::string, 4> key;
};

/// Encrypted/plaintext frame configuration. Ciphertext always requires a
/// KcpAuthProvider and a non-empty key for the selected phase.
struct KcpV2FrameOptions {
  bool ciphertext = true;
  KcpV2Keys keys;
  std::shared_ptr<KcpAuthProvider> provider;
  bool peer_id_as_aad = false;
  std::string peer_id;
};

using KcpV2FrameConfig [[deprecated("use KcpV2FrameOptions")]] = KcpV2FrameOptions;

/// Deterministic AAD: 29-byte wire header || canonical src endpoint ||
/// canonical dst endpoint. Canonical endpoint = family(1) | address bytes |
/// port(2 LE); IPv4 uses 4 address bytes, IPv6 uses 16.
UVPP_API std::string BuildKcpV2Aad(std::span<const std::uint8_t> wire_header,
                                   const Endpoint& src, const Endpoint& dst);

struct KcpV2DecodedFrame {
  KcpV2Header header;
  std::string plaintext;
  bool ciphertext = false;
};

UVPP_API Result<std::string> EncodeKcpV2Frame(const KcpV2Header& header,
                                              std::span<const std::uint8_t> payload,
                                              const Endpoint& src, const Endpoint& dst,
                                              const KcpV2FrameOptions& config,
                                              std::uint8_t key_phase = 0);

UVPP_API Result<KcpV2DecodedFrame> DecodeKcpV2Frame(std::span<const std::uint8_t> datagram,
                                                    const Endpoint& src, const Endpoint& dst,
                                                    const KcpV2FrameOptions& config);

// ---------------------------------------------------------------------------
// 64-bit conv allocation
// ---------------------------------------------------------------------------

/// CSPRNG seed source used to create an allocator. Returns 0 on success or a
/// negative libuv error; uvpp never falls back to time/rand/PID on failure.
using KcpV2SeedSource = std::function<int(std::uint32_t* seed)>;
UVPP_API KcpV2SeedSource DefaultKcpV2SeedSource();

struct KcpV2AllocatorStats {
  std::uint64_t allocated = 0;
  std::uint64_t dup_on_alloc = 0;
  std::uint64_t reseed = 0;
  std::uint64_t csprng_fail = 0;
  std::uint64_t released = 0;
  std::size_t active = 0;
  std::uint64_t used = 0;
  std::uint32_t seed = 0;
};

/// One 32-bit half allocator.
///
/// State: seed (CSPRNG, once at creation), next, used. Allocation increments
/// next by one, checks the node-wide active set for this half, and only inserts
/// when free. When used reaches 2^32 the allocator reseeds (fail closed if the
/// CSPRNG fails). The active set is global to the node per half, not per peer.
class UVPP_API KcpV2HalfAllocator final {
 public:
  /// Creates an allocator seeded by |source| (default: OS CSPRNG). Fails closed
  /// when the seed cannot be obtained.
  static Result<std::shared_ptr<KcpV2HalfAllocator>> Create(KcpV2SeedSource source = {});
  /// Deterministic construction for tests only. |source| is used only on reseed.
  static Result<std::shared_ptr<KcpV2HalfAllocator>> CreateWithSeed(
      std::uint32_t seed, KcpV2SeedSource source = {},
      std::uint64_t capacity = (1ull << 32));

  KcpV2HalfAllocator(const KcpV2HalfAllocator&) = delete;
  KcpV2HalfAllocator& operator=(const KcpV2HalfAllocator&) = delete;

  Result<std::uint32_t> Allocate();
  /// Idempotent removal from the half's active set.
  void Release(std::uint32_t value);
  bool IsActive(std::uint32_t value) const;
  KcpV2AllocatorStats stats() const;
  std::uint32_t seed() const;
  std::uint32_t next() const;

 private:
  KcpV2HalfAllocator(std::uint32_t seed, KcpV2SeedSource source, std::uint64_t capacity);
  bool ReseedLocked();

  mutable std::mutex mutex_;
  std::uint32_t seed_ = 0;
  std::uint32_t next_ = 0;
  std::uint64_t used_ = 0;
  std::uint64_t capacity_ = (1ull << 32);
  std::unordered_set<std::uint32_t> active_;
  KcpV2SeedSource source_;
  KcpV2AllocatorStats stats_;
};

/// Node-wide pair of high/low half allocators. An initiator allocates the high
/// 32 bits; a responder allocates the low 32 bits.
class UVPP_API KcpV2ConvSpace final {
 public:
  static Result<std::shared_ptr<KcpV2ConvSpace>> Create(KcpV2SeedSource source = {});
  static Result<std::shared_ptr<KcpV2ConvSpace>> CreateWithSeeds(std::uint32_t high_seed,
                                                                 std::uint32_t low_seed,
                                                                 KcpV2SeedSource source = {});

  Result<std::uint32_t> AllocateHigh();
  Result<std::uint32_t> AllocateLow();
  void ReleaseHigh(std::uint32_t high);
  void ReleaseLow(std::uint32_t low);
  void ReleaseConv(std::uint64_t conv);
  bool IsHighActive(std::uint32_t high) const;
  bool IsLowActive(std::uint32_t low) const;
  KcpV2AllocatorStats high_stats() const;
  KcpV2AllocatorStats low_stats() const;

 private:
  KcpV2ConvSpace(std::shared_ptr<KcpV2HalfAllocator> high,
                 std::shared_ptr<KcpV2HalfAllocator> low);
  std::shared_ptr<KcpV2HalfAllocator> high_;
  std::shared_ptr<KcpV2HalfAllocator> low_;
};

// ---------------------------------------------------------------------------
// Control frames + responder negotiation
// ---------------------------------------------------------------------------

struct KcpV2ControlMessage {
  std::uint8_t cmd = 0;
  /// PING: conv_hi. PONG: conv_lo.
  std::uint32_t half_conv = 0;
  std::uint64_t nonce = 0;
  std::string public_key;
  /// CONFIRM: complete conv64. PATH_CHALLENGE/RESPONSE: nonce in |nonce|.
  std::uint64_t conv = 0;
  std::string data;
};

UVPP_API Result<std::string> EncodeKcpV2Control(const KcpV2ControlMessage& message);
UVPP_API Result<KcpV2ControlMessage> DecodeKcpV2Control(std::span<const std::uint8_t> frame);

struct KcpV2NegotiatorOptions {
  std::chrono::milliseconds ping_rate_limit{5000};
  std::chrono::milliseconds idempotency_ttl{10000};
  std::chrono::milliseconds half_open_timeout{10000};
  std::size_t max_pending_pings = 4096;
  std::size_t max_public_key_size = 256;
  std::string local_public_key;
};

struct KcpV2NegotiatorStats {
  std::uint64_t pings_accepted = 0;
  std::uint64_t idempotent_hits = 0;
  std::uint64_t ping_rate_limited = 0;
  std::uint64_t ping_queue_overflow = 0;
  std::uint64_t malformed = 0;
  std::uint64_t half_open_created = 0;
  std::uint64_t half_open_established = 0;
  std::uint64_t half_open_timeout = 0;
  std::uint64_t csprng_fail = 0;
  std::uint64_t conv_dup_on_alloc = 0;
  std::uint64_t conv_reseed = 0;
  std::size_t active_half_open = 0;
  std::size_t pending_keys = 0;
};

/// Responder-side PING/PONG negotiator.
///
/// Order on PING: expire old state -> queue bound -> per-source rate limit ->
/// idempotent (conv_hi, nonce) lookup -> allocate conv_lo in low_set -> answer.
/// Any refusal (rate limit, queue full, CSPRNG failure) is silent: no reply.
class UVPP_API KcpV2Negotiator final {
 public:
  static Result<std::shared_ptr<KcpV2Negotiator>> Create(
      KcpV2NegotiatorOptions options = {}, KcpV2SeedSource seed_source = {});

  KcpV2Negotiator(const KcpV2Negotiator&) = delete;
  KcpV2Negotiator& operator=(const KcpV2Negotiator&) = delete;

  /// Handles one incoming PING frame. Returns an encoded PONG on success and
  /// nullopt when silently dropped (never an error packet).
  std::optional<std::string> HandlePing(std::span<const std::uint8_t> frame,
                                        const Endpoint& src, std::uint64_t now_ms);
  /// Called once the initiator's CONFIRM or first authenticated data arrives.
  bool MarkEstablished(std::uint64_t conv, std::uint64_t now_ms = 0);
  /// Reclaims expired half-open allocations and idempotency records.
  void Sweep(std::uint64_t now_ms);
  std::size_t ActiveHalfOpen() const;
  std::size_t PendingKeys() const;
  KcpV2NegotiatorStats stats() const;
  std::shared_ptr<KcpV2ConvSpace> space() const { return space_; }

 private:
  struct PendingKey {
    std::uint32_t conv_hi = 0;
    std::uint64_t nonce = 0;
    std::uint32_t conv_lo = 0;
    std::uint64_t created_ms = 0;
    bool operator==(const PendingKey& o) const noexcept {
      return conv_hi == o.conv_hi && nonce == o.nonce;
    }
  };
  struct PendingKeyHash {
    std::size_t operator()(const PendingKey& k) const noexcept {
      std::uint64_t h = (static_cast<std::uint64_t>(k.conv_hi) << 32) ^ k.nonce;
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      h ^= h >> 33;
      return static_cast<std::size_t>(h);
    }
  };
  struct HalfOpen {
    std::uint32_t conv_hi = 0;
    std::uint32_t conv_lo = 0;
    std::uint64_t created_ms = 0;
  };
  struct RateRecord {
    std::uint64_t last_ms = 0;
    bool seen = false;
  };

  KcpV2Negotiator(KcpV2NegotiatorOptions options, std::shared_ptr<KcpV2ConvSpace> space);

  void SweepLocked(std::uint64_t now_ms);

  KcpV2NegotiatorOptions options_;
  std::shared_ptr<KcpV2ConvSpace> space_;
  std::unordered_map<PendingKey, PendingKey, PendingKeyHash> idempotency_;
  std::unordered_map<std::string, RateRecord> rate_;
  std::unordered_map<std::uint64_t, HalfOpen> half_open_;
  KcpV2NegotiatorStats stats_;
};

// ---------------------------------------------------------------------------
// Path validation + authenticated demux
// ---------------------------------------------------------------------------

struct KcpV2PathOptions {
  std::chrono::milliseconds challenge_interval{5000};
  std::chrono::milliseconds challenge_timeout{1000};
  std::chrono::milliseconds path_age{30000};
  std::chrono::milliseconds old_path_retain{0};
  std::uint32_t max_candidates = 4;
  std::uint32_t max_retries = 3;
  std::uint64_t amplification_factor = 3;
};

struct KcpV2PathStats {
  std::uint64_t challenge_sent = 0;
  std::uint64_t challenge_ok = 0;
  std::uint64_t challenge_fail = 0;
  std::uint64_t challenge_timeout = 0;
  std::uint64_t amplification_denied = 0;
  std::uint64_t candidates_evicted = 0;
  std::uint64_t forged_or_invalid_response = 0;
  std::size_t candidates = 0;
};

/// Per-session path validation gate.
///
/// A datagram from a new source address only creates a *candidate*; the session
/// current path is switched only after a PATH_RESPONSE matching the random
/// challenge nonce. Constraints: at most 4 candidates, one challenge per 5 s
/// per path, 1 s timeout, 3 retries, 30 s aging, and outgoing challenge bytes
/// never exceed 3x bytes received on the unvalidated path.
class UVPP_API KcpV2PathValidator final {
 public:
  using ChallengeSender = std::function<void(const Endpoint&, std::span<const std::uint8_t>)>;

  explicit KcpV2PathValidator(KcpV2PathOptions options = {},
                              ChallengeSender sender = {},
                              KcpV2SeedSource seed_source = {});
  KcpV2PathValidator(const KcpV2PathValidator&) = delete;
  KcpV2PathValidator& operator=(const KcpV2PathValidator&) = delete;

  void SetCurrentPath(const Endpoint& endpoint, std::uint64_t now_ms = 0);
  /// Observes one authenticated datagram from |src|; may emit a challenge via
  /// the sender callback. Returns true when |src| is the current/validated path.
  bool ObserveIncoming(const Endpoint& src, std::size_t datagram_bytes, std::uint64_t now_ms);
  /// Handles a PATH_RESPONSE from |src| carrying |nonce|.
  bool HandleResponse(const Endpoint& src, std::uint64_t nonce, std::uint64_t now_ms);
  /// Emits a PATH_CHALLENGE for the candidate matching |dst| if currently due.
  bool IssueChallenge(const Endpoint& dst, std::uint64_t now_ms);
  void Sweep(std::uint64_t now_ms);
  const Endpoint& current_path() const noexcept { return current_; }
  KcpV2PathStats stats() const;
  std::optional<std::uint64_t> pending_nonce(const Endpoint& dst) const;

 private:
  struct Candidate {
    Endpoint endpoint;
    std::uint64_t nonce = 0;
    std::uint64_t first_seen_ms = 0;
    std::uint64_t last_sent_ms = 0;
    std::uint64_t received_bytes = 0;
    std::uint64_t sent_bytes = 0;
    std::uint32_t sent_count = 0;
    bool challenge_pending = false;
    bool expired_counted = false;
  };
  Candidate* FindCandidate(const Endpoint& endpoint);
  const Candidate* FindCandidate(const Endpoint& endpoint) const;
  void RemoveExpiredLocked(std::uint64_t now_ms);
  bool IssueChallengeLocked(Candidate& candidate, std::uint64_t now_ms);

  KcpV2PathOptions options_;
  ChallengeSender sender_;
  KcpV2SeedSource seed_source_;
  Endpoint current_;
  Endpoint old_;
  std::uint64_t old_valid_until_ms_ = 0;
  std::vector<Candidate> candidates_;
  KcpV2PathStats stats_;
};

struct KcpV2Stats {
  std::uint64_t packets_in = 0;
  std::uint64_t malformed = 0;
  std::uint64_t short_packet = 0;
  std::uint64_t conv_unknown = 0;
  std::uint64_t aead_fail = 0;
  std::uint64_t plaintext_accepted = 0;
  std::uint64_t ciphertext_accepted = 0;
  std::uint64_t plaintext_migration_refused = 0;
  std::uint64_t control_unknown = 0;
  std::uint64_t conv_dup_on_alloc = 0;
  std::uint64_t conv_reseed = 0;
  std::uint64_t csprng_fail = 0;
  std::uint64_t ping_rate_limited = 0;
  std::uint64_t half_open_timeout = 0;
  std::uint64_t path_challenge_ok = 0;
  std::uint64_t path_challenge_fail = 0;
  std::uint64_t path_amplification_denied = 0;
  std::uint64_t auth_fail_sources = 0;
};

struct KcpV2SessionOptions {
  std::uint64_t conv = 0;
  bool ciphertext = true;
  KcpV2FrameOptions frame;
  Endpoint local;
  Endpoint current_path;
  bool plain_auto_migrate = false;
  KcpV2PathOptions path_options;
};

using KcpV2SessionConfig [[deprecated("use KcpV2SessionOptions")]] = KcpV2SessionOptions;

/// One demultiplexed KCP v2 session. `OnInput` receives only authenticated
/// payload bytes; the demux guarantees AEAD verification precedes it.
struct UVPP_API KcpV2SessionInfo {
  std::uint64_t conv = 0;
  bool ciphertext = true;
  Endpoint local;
  Endpoint current_path;
};

class UVPP_API KcpV2Demux final {
 public:
  using InputCallback =
      std::function<void(std::uint64_t conv, std::span<const std::uint8_t> payload)>;
  /// Optional richer input callback: receives the decoded 29-byte header
  /// alongside the authenticated plaintext payload, so a KCP v2 kernel can
  /// reconstruct/consume the frame without re-parsing the wire header.
  using FrameInputCallback = std::function<void(std::uint64_t conv,
                                                const KcpV2Header& header,
                                                std::span<const std::uint8_t> payload)>;
  using NegotiationCallback =
      std::function<std::optional<std::string>(std::span<const std::uint8_t> ping,
                                               const Endpoint& src, std::uint64_t now_ms)>;
  using ChallengeSender = std::function<bool(const Endpoint& dst,
                                             std::span<const std::uint8_t> frame)>;
  using ReplySender = std::function<void(const Endpoint& dst,
                                         std::span<const std::uint8_t> packet)>;
  using EstablishedCallback = std::function<void(std::uint64_t conv, std::uint64_t now_ms)>;

  KcpV2Demux() = default;
  KcpV2Demux(const KcpV2Demux&) = delete;
  KcpV2Demux& operator=(const KcpV2Demux&) = delete;

  void SetInputCallback(InputCallback callback) { input_ = std::move(callback); }
  /// Takes precedence over SetInputCallback() when non-null.
  void SetFrameInputCallback(FrameInputCallback callback) { frame_input_ = std::move(callback); }
  void SetNegotiationCallback(NegotiationCallback callback) { negotiation_ = std::move(callback); }
  void SetChallengeSender(ChallengeSender callback) { challenge_sender_ = std::move(callback); }
  void SetReplySender(ReplySender callback) { reply_ = std::move(callback); }
  void SetEstablishedCallback(EstablishedCallback callback) { established_ = std::move(callback); }
  /// Optional shared allocator/negotiator used to aggregate node-wide counters
  /// (conv_dup_on_alloc/conv_reseed/csprng_fail/ping_rate_limited/half_open_timeout)
  /// into stats(). The demux does not take ownership semantics beyond shared_ptr.
  void SetConvSpace(std::shared_ptr<KcpV2ConvSpace> space) { space_ = std::move(space); }
  void SetNegotiator(std::shared_ptr<KcpV2Negotiator> negotiator) {
    negotiator_ = std::move(negotiator);
  }

  Result<void> AddSession(KcpV2SessionOptions config);
  bool RemoveSession(std::uint64_t conv);
  std::optional<KcpV2SessionInfo> FindSession(std::uint64_t conv) const;
  std::size_t SessionCount() const;
  /// Per-source authentication failure counter (keyed by src endpoint text).
  std::uint64_t AuthFailureCount(const Endpoint& src) const;

  /// Main UDP entry for one v2 socket. Strict order:
  /// length -> control/data classify -> conv lookup (or PING queue) ->
  /// authenticate ciphertext -> only then update path/state and invoke input.
  void OnDatagram(std::span<const std::uint8_t> datagram, const Endpoint& src,
                  const Endpoint& dst, std::uint64_t now_ms);
  /// Reclaims path candidates / pending half-open sessions if a negotiator is set.
  void Sweep(std::uint64_t now_ms);
  KcpV2Stats stats() const;

 private:
  struct Session {
    KcpV2SessionOptions config;
    std::unique_ptr<KcpV2PathValidator> path;
    bool established = true;
  };

  Session* Find(std::uint64_t conv);
  const Session* Find(std::uint64_t conv) const;
  std::string EndpointKey(const Endpoint& endpoint) const;
  void RecordPathStats(const KcpV2PathValidator& validator, std::uint64_t now_ms);

  std::unordered_map<std::uint64_t, Session> sessions_;
  std::unordered_map<std::string, std::uint64_t> auth_fail_by_source_;
  InputCallback input_;
  FrameInputCallback frame_input_;
  NegotiationCallback negotiation_;
  ChallengeSender challenge_sender_;
  ReplySender reply_;
  EstablishedCallback established_;
  std::shared_ptr<KcpV2ConvSpace> space_;
  std::shared_ptr<KcpV2Negotiator> negotiator_;
  KcpV2Stats stats_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION