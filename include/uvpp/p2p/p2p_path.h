// uvpp - P2P path probing: binder hole punching, concurrent ping/pong probes,
// PMTU fallback, PathSet ranking and failed-pair cooldown (UVNP v4.07).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/p2p_udp.h>
#include <uvpp/p2p/p2p_wire.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace uvpp {

class Loop;

namespace p2p {

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

inline constexpr std::uint32_t MakeP2pPathId(std::uint16_t local_id,
                                             std::uint16_t remote_id) noexcept {
  return (static_cast<std::uint32_t>(local_id) << 16) |
         static_cast<std::uint32_t>(remote_id);
}

/// k_path MAC hooks.  Built in v4.07 as callbacks so the key schedule (v4.08:
/// X25519+HKDF-SHA256) can be plugged in without touching path probing; path
/// probing fails closed when either hook is missing.
struct UVPP_API PathProbeAuth {
  using MacFn = std::function<Result<std::array<std::uint8_t, kUvnpProbeMacBytes>>(
      std::span<const std::uint8_t>)>;
  using VerifyFn = std::function<bool(std::span<const std::uint8_t>,
                                      const std::array<std::uint8_t, kUvnpProbeMacBytes>&)>;
  MacFn sign;
  VerifyFn verify;
  bool valid() const noexcept { return static_cast<bool>(sign) && static_cast<bool>(verify); }
};

struct UVPP_API CandidatePair {
  /// 0 asks probe callers to derive it from (local_candidate_id, remote_candidate_id).
  std::uint32_t path_id = 0;
  std::uint16_t local_candidate_id = 0;
  std::uint16_t remote_candidate_id = 0;
  Endpoint local;
  Endpoint remote;
  Reachability reachability = Reachability::kHost;
  bool direct_public = false;
  bool relay = false;
  std::uint32_t priority = 0;
  std::uint16_t transport_mask = 0;
};

struct UVPP_API PathProbeOptions {
  /// 200 ms x 3 attempts by default per candidate pair.
  std::chrono::milliseconds retry_interval{200};
  std::uint32_t max_attempts = 3;
  /// Whole-check budget for all candidate pairs (concurrent).
  std::chrono::milliseconds check_timeout{3000};
  /// Failed pairs stay out of PathSet::Best()/Ranked() for this long.
  std::chrono::milliseconds pair_cooldown{30000};
  std::size_t max_pairs = 64;
  /// Opaque padding bytes added to each probe for PMTU sampling.
  std::size_t probe_payload_bytes = 0;
  bool nomination = false;
  PathProbeAuth auth;
  /// Optional low-cardinality observability hook (binder/probe/punch events).
  EventCallback observer;
};

struct UVPP_API PathProbeResult {
  CandidatePair pair;
  bool reachable = false;
  double rtt_ms = 0.0;
  std::uint32_t attempts = 0;
  std::uint32_t seq = 0;
  std::size_t payload_bytes = 0;
  int status = 0;
  Endpoint observed_from;
};

struct UVPP_API PathProbeStats {
  std::uint64_t binders_received = 0;
  std::uint64_t binders_sent = 0;
  std::uint64_t probes_received = 0;
  std::uint64_t probes_sent = 0;
  std::uint64_t pongs_received = 0;
  std::uint64_t pongs_sent = 0;
  std::uint64_t auth_failures = 0;
  std::uint64_t malformed = 0;
};

struct UVPP_API PathEntry {
  CandidatePair pair;
  bool reachable = false;
  double rtt_ms = 0.0;
  double loss_rate = 0.0;
  std::uint32_t attempts = 0;
  bool relay = false;
  bool direct_public = false;
  std::uint32_t priority = 0;
  std::uint64_t cooldown_until_ms = 0;
  std::uint64_t updated_ms = 0;
  int status = 0;
  Endpoint observed_from;
};

/// Reachable path statistics and deterministic primary selection.
/// Ranking prefers non-relay, direct-public, lower RTT, lower loss, higher
/// priority and finally lower path_id.  Cooling-down paths are skipped.
class UVPP_API PathSet {
 public:
  PathSet();
  explicit PathSet(std::chrono::milliseconds pair_cooldown);

  void UpsertCandidate(const CandidatePair& pair, std::uint64_t now_ms);
  Result<void> RecordProbe(const PathProbeResult& result, std::uint64_t now_ms);
  void MarkFailed(std::uint32_t path_id, std::uint64_t now_ms);
  bool InCooldown(std::uint32_t path_id, std::uint64_t now_ms) const;
  const PathEntry* Find(std::uint32_t path_id) const;
  const PathEntry* Best() const;
  std::vector<const PathEntry*> Ranked() const;
  const std::vector<PathEntry>& entries() const noexcept { return entries_; }
  std::size_t size() const noexcept { return entries_.size(); }

 private:
  static bool Better(const PathEntry& a, const PathEntry& b) noexcept;

  std::chrono::milliseconds pair_cooldown_;
  std::vector<PathEntry> entries_;
};

/// UDP binder + ping/pong probing state.  All handlers run on the loop thread.
class UVPP_API PathProbe final : public std::enable_shared_from_this<PathProbe> {
 public:
  static Result<std::shared_ptr<PathProbe>> Create(Loop* loop,
                                                   std::shared_ptr<UdpMainSocket> socket,
                                                   std::uint64_t session_id,
                                                   PathProbeOptions options = {});
  ~PathProbe();

  PathProbe(const PathProbe&) = delete;
  PathProbe& operator=(const PathProbe&) = delete;

  Loop* loop() const noexcept { return loop_; }
  std::uint64_t session_id() const noexcept { return session_id_; }
  const PathProbeOptions& options() const noexcept { return options_; }
  const PathProbeStats& stats() const noexcept { return stats_; }
  std::shared_ptr<UdpMainSocket> socket() const noexcept { return socket_; }

  int SendBinder(const Endpoint& remote, std::uint64_t txid = 0, std::uint64_t challenge = 0,
                 std::uint16_t flags = 0, std::uint32_t priority = 0);

  /// Probes every pair concurrently within check_timeout; returns a PathSet
  /// populated with all results (including unreachable entries + cooldown).
  Task<Result<PathSet>> Probe(const std::vector<CandidatePair>& pairs, CancelToken token = {});

  /// One candidate pair: binder + up to max_attempts ping/pong attempts.
  Task<Result<PathProbeResult>> ProbePair(const CandidatePair& pair, CancelToken token = {});

  /// PMTU ladder: tries each payload size in order (default 1200, 1024, 512) and
  /// returns the first size that gets a valid Pong.  Never exceeds 1200 bytes.
  Task<Result<PathProbeResult>> ProbePmtu(const CandidatePair& pair,
                                          const std::vector<std::size_t>& steps = {},
                                          CancelToken token = {});

  void OnBinder(const Endpoint& from, std::span<const std::uint8_t> packet);
  void OnProbe(const Endpoint& from, std::span<const std::uint8_t> packet);

 private:
  struct Reply {
    Endpoint from;
    std::size_t payload_bytes = 0;
  };
  struct Waiter {
    std::shared_ptr<Channel<Reply>> channel;
    std::uint64_t challenge = 0;
  };

  PathProbe(Loop* loop, std::shared_ptr<UdpMainSocket> socket, std::uint64_t session_id,
            PathProbeOptions options);

  Task<Result<PathProbeResult>> ProbeOne(const CandidatePair& pair, std::size_t payload_bytes,
                                         std::uint32_t attempts, CancelToken token);
  std::uint64_t NextTxid();
  std::uint64_t NextChallenge();

  Loop* loop_ = nullptr;
  std::shared_ptr<UdpMainSocket> socket_;
  std::uint64_t session_id_ = 0;
  PathProbeOptions options_;
  PathProbeStats stats_{};
  std::unordered_map<std::uint64_t, Waiter> waiters_;
  std::uint64_t txid_counter_ = 0;
};

#endif  // UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp