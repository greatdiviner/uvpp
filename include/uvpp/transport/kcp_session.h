// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/kcp_conv.h>
#include <uvpp/transport/kcp_frame.h>
#include <uvpp/transport/kcp_handshake.h>
#include <uvpp/transport/kcp_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#if UVPP_HAS_KCP_CONV_MIGRATION

namespace uvpp {

// ---------------------------------------------------------------------------
// Path validation + authenticated demux
// ---------------------------------------------------------------------------

struct KcpPathOptions {
  std::chrono::milliseconds challenge_interval{5000};
  std::chrono::milliseconds challenge_timeout{1000};
  std::chrono::milliseconds path_age{30000};
  std::chrono::milliseconds old_path_retain{0};
  std::uint32_t max_candidates = 4;
  std::uint32_t max_retries = 3;
  std::uint64_t amplification_factor = 3;
};

struct KcpPathStats {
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
class UVPP_API KcpPathValidator final {
 public:
  using ChallengeSender = std::function<void(const Endpoint&, std::span<const std::uint8_t>)>;

  explicit KcpPathValidator(KcpPathOptions options = {},
                              ChallengeSender sender = {},
                              KcpSeedSource seed_source = {});
  KcpPathValidator(const KcpPathValidator&) = delete;
  KcpPathValidator& operator=(const KcpPathValidator&) = delete;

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
  KcpPathStats stats() const;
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

  KcpPathOptions options_;
  ChallengeSender sender_;
  KcpSeedSource seed_source_;
  Endpoint current_;
  Endpoint old_;
  std::uint64_t old_valid_until_ms_ = 0;
  std::vector<Candidate> candidates_;
  KcpPathStats stats_;
};

struct KcpSessionStats {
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

struct KcpSessionOptions {
  std::uint64_t conv = 0;
  bool ciphertext = true;
  KcpFrameOptions frame;
  Endpoint local;
  Endpoint current_path;
  bool plain_auto_migrate = false;
  KcpPathOptions path_options;
};


/// One demultiplexed KCP v2 session. `OnInput` receives only authenticated
/// payload bytes; the demux guarantees AEAD verification precedes it.
struct UVPP_API KcpSessionInfo {
  std::uint64_t conv = 0;
  bool ciphertext = true;
  Endpoint local;
  Endpoint current_path;
};

class UVPP_API KcpDemux final {
 public:
  using InputCallback =
      std::function<void(std::uint64_t conv, std::span<const std::uint8_t> payload)>;
  /// Optional richer input callback: receives the decoded 29-byte header
  /// alongside the authenticated plaintext payload, so a KCP v2 kernel can
  /// reconstruct/consume the frame without re-parsing the wire header.
  using FrameInputCallback = std::function<void(std::uint64_t conv,
                                                const KcpWireHeader& header,
                                                std::span<const std::uint8_t> payload)>;
  using NegotiationCallback =
      std::function<std::optional<std::string>(std::span<const std::uint8_t> ping,
                                               const Endpoint& src, std::uint64_t now_ms)>;
  using ChallengeSender = std::function<bool(const Endpoint& dst,
                                             std::span<const std::uint8_t> frame)>;
  using ReplySender = std::function<void(const Endpoint& dst,
                                         std::span<const std::uint8_t> packet)>;
  using EstablishedCallback = std::function<void(std::uint64_t conv, std::uint64_t now_ms)>;

  KcpDemux() = default;
  KcpDemux(const KcpDemux&) = delete;
  KcpDemux& operator=(const KcpDemux&) = delete;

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
  void SetConvSpace(std::shared_ptr<KcpConvSpace> space) { space_ = std::move(space); }
  void SetNegotiator(std::shared_ptr<KcpNegotiator> negotiator) {
    negotiator_ = std::move(negotiator);
  }

  Result<void> AddSession(KcpSessionOptions config);
  bool RemoveSession(std::uint64_t conv);
  std::optional<KcpSessionInfo> FindSession(std::uint64_t conv) const;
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
  KcpSessionStats stats() const;

 private:
  struct Session {
    KcpSessionOptions config;
    std::unique_ptr<KcpPathValidator> path;
    bool established = true;
  };

  Session* Find(std::uint64_t conv);
  const Session* Find(std::uint64_t conv) const;
  std::string EndpointKey(const Endpoint& endpoint) const;
  void RecordPathStats(const KcpPathValidator& validator, std::uint64_t now_ms);

  std::unordered_map<std::uint64_t, Session> sessions_;
  std::unordered_map<std::string, std::uint64_t> auth_fail_by_source_;
  InputCallback input_;
  FrameInputCallback frame_input_;
  NegotiationCallback negotiation_;
  ChallengeSender challenge_sender_;
  ReplySender reply_;
  EstablishedCallback established_;
  std::shared_ptr<KcpConvSpace> space_;
  std::shared_ptr<KcpNegotiator> negotiator_;
  KcpSessionStats stats_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP_CONV_MIGRATION

#endif  // UVPP_HAS_KCP
