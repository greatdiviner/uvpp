// uvpp - signaling L5 client race alignment (two-stage race + champion register).
//
// Ranking follows the task sheet §6/§7:
//   * RTT1: transport connect (QUIC / TLS-TCP), measured as t1;
//   * RTT2: HandshakeRequest/Response (no auth), measured as t2;
//   * race_ms = t1 + t2 ranks the candidates; only the champion sends
//     RegisterRequest (RTT3, measured as t3, never part of ranking);
//   * losers never Register; if the champion's Register fails, the remaining
//     already-handshaken candidates are tried in race_ms order;
//   * per-candidate circuit breaker (5 failures / 30 s, half-open trial);
//   * good-horse probe only runs transport + Handshake (never Register) and
//     recommends switching after 3 consecutive probes whose P95 is 20% lower.

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/signaling_transport.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Loop;

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

namespace signaling {

struct UVPP_API SignalingRaceCandidate {
  std::string candidate_id;
  SignalingEndpoint endpoint;
  /// Native clients race kQuic / kTlsTcp only; kTlsWs is browser-only.
  SignalingTransportKind transport = SignalingTransportKind::kTlsTcp;
  /// Lower value wins ties and priority truncation at max_race_candidates.
  std::uint32_t priority = 0;
};

/// Stable circuit-breaker / quality key derived from the candidate endpoint
/// tuple and transport (not the caller's candidate_id).
UVPP_API std::string SignalingRaceCandidateKey(const SignalingRaceCandidate& candidate);

enum class SignalingRaceStage : std::uint8_t {
  kNone = 0,
  kCircuitOpen = 1,
  kDial = 2,
  kHandshake = 3,
  kRegister = 4,
};

struct UVPP_API SignalingRaceMetrics {
  std::uint64_t t1_ms = 0;
  std::uint64_t t2_ms = 0;
  std::uint64_t t3_ms = 0;
  /// t1 + t2 only; this is the ranking score.
  std::uint64_t race_ms = 0;
  /// race_ms + t3.
  std::uint64_t total_ms = 0;
};

struct UVPP_API SignalingRaceAttempt {
  std::string candidate_id;
  SignalingTransportKind transport = SignalingTransportKind::kTlsTcp;
  std::uint64_t t1_ms = 0;
  std::uint64_t t2_ms = 0;
  std::uint64_t t3_ms = 0;
  std::uint64_t race_ms = 0;
  std::uint64_t total_ms = 0;
  bool dial_ok = false;
  bool handshake_ok = false;
  bool register_attempted = false;
  bool register_ok = false;
  /// Candidate was cancelled before its outcome was collected (e.g. it lost
  /// the collection window while still in flight).
  bool cancelled = false;
  SignalingRaceStage failure_stage = SignalingRaceStage::kNone;
  int error = 0;
};

struct UVPP_API SignalingRaceResult {
  SignalingConnection connection;
  SignalingRaceCandidate candidate;
  wire::HandshakeResponse handshake;
  wire::RegisterResponse registration;
  SignalingRaceMetrics metrics;
  std::vector<SignalingRaceAttempt> attempts;
  /// 0 = champion registered on the first try; N = N fallback candidates were
  /// tried (and failed) before registration succeeded.
  std::uint32_t fallbacks_tried = 0;
};

struct UVPP_API SignalingRaceProbeOutcome {
  std::string candidate_id;
  SignalingTransportKind transport = SignalingTransportKind::kTlsTcp;
  std::uint64_t t1_ms = 0;
  std::uint64_t t2_ms = 0;
  std::uint64_t race_ms = 0;
  bool handshake_ok = false;
  int error = 0;
  std::uint32_t samples = 0;
  std::uint64_t candidate_p95_ms = 0;
  std::uint64_t champion_p95_ms = 0;
  std::uint32_t consecutive_better = 0;
  bool should_switch = false;
};

struct UVPP_API SignalingRaceProbeResult {
  std::vector<SignalingRaceProbeOutcome> outcomes;
  std::string champion_candidate_key;
  std::string preferred_candidate_key;
};

/// Circuit breaker keyed by stable endpoint+transport key. Time is injected as
/// monotonic milliseconds so tests are deterministic.
class UVPP_API SignalingCircuitBreaker {
 public:
  enum class State : std::uint8_t {
    kClosed = 0,
    kOpen = 1,
    kHalfOpen = 2,
  };

  explicit SignalingCircuitBreaker(std::uint32_t failure_threshold = 5,
                                   std::chrono::milliseconds window = std::chrono::milliseconds(30000),
                                   std::chrono::milliseconds half_open_after =
                                       std::chrono::milliseconds(30000));

  /// Returns true when a trial is allowed at |now_ms|. In half-open state only
  /// the first caller gets the single trial; concurrent callers are rejected
  /// until that trial reports OnSuccess/OnFailure.
  bool Allow(const std::string& key, std::uint64_t now_ms);
  void OnSuccess(const std::string& key, std::uint64_t now_ms);
  void OnFailure(const std::string& key, std::uint64_t now_ms);
  State StateOf(const std::string& key, std::uint64_t now_ms);
  void Reset(const std::string& key);
  void Clear();
  std::size_t size() const noexcept { return entries_.size(); }

  std::uint32_t failure_threshold() const noexcept { return threshold_; }
  std::chrono::milliseconds window() const noexcept { return window_; }
  std::chrono::milliseconds half_open_after() const noexcept { return half_open_after_; }

 private:
  struct Entry {
    State state = State::kClosed;
    std::uint64_t open_until_ms = 0;
    bool trial_in_flight = false;
    std::vector<std::uint64_t> failures;
  };

  void Prune(Entry* entry, std::uint64_t now_ms);

  std::uint32_t threshold_ = 5;
  std::chrono::milliseconds window_{30000};
  std::chrono::milliseconds half_open_after_{30000};
  std::map<std::string, Entry, std::less<>> entries_;
};

struct UVPP_API SignalingRaceStats {
  std::uint64_t races = 0;
  std::uint64_t circuit_open_rejects = 0;
  std::uint64_t circuit_half_open_probes = 0;
  std::uint64_t circuit_opens = 0;
  std::uint64_t dial_failures = 0;
  std::uint64_t handshake_failures = 0;
  std::uint64_t handshakes_ok = 0;
  std::uint64_t register_attempts = 0;
  std::uint64_t register_successes = 0;
  std::uint64_t register_failures = 0;
  std::uint64_t losing_streams_closed = 0;
  std::uint64_t good_horse_probes = 0;
  std::uint64_t good_horse_switches = 0;
};

/// Per-candidate RTT2 callback. Implementations must honour |token| and return
/// the decoded HandshakeResponse or an error.
using SignalingRaceHandshakeFn = std::function<Task<Result<wire::HandshakeResponse>>(
    const SignalingRaceCandidate&, Stream&, CancelToken)>;

/// Per-candidate RTT3 callback (only invoked for the champion / fallback order).
using SignalingRaceRegisterFn = std::function<Task<Result<wire::RegisterResponse>>(
    const SignalingRaceCandidate&, Stream&, const wire::HandshakeResponse&,
    const wire::RegisterRequest&, CancelToken)>;

struct UVPP_API SignalingRaceClientOptions {
  SignalingTransportDialers dialers;
  SignalingRaceHandshakeFn handshake;
  SignalingRaceRegisterFn register_fn;
  /// Template for the default wire HandshakeRequest (client_version / nonce
  /// are filled when empty).
  wire::HandshakeRequest handshake_request;
};

/// Two-stage signaling race client (L5).
class UVPP_API SignalingRaceClient {
 public:
  static Result<std::shared_ptr<SignalingRaceClient>> Create(
      Loop* loop, SignalingRacePolicy policy, SignalingRaceClientOptions options = {});

  /// Runs transport+Handshake for up to max_race_candidates candidates, ranks
  /// by race_ms = t1+t2, then sends RegisterRequest only for the champion (and
  /// on failure, for the remaining already-handshaken candidates in order).
  Task<Result<SignalingRaceResult>> Connect(std::vector<SignalingRaceCandidate> candidates,
                                            wire::RegisterRequest register_request,
                                            CancelToken token = {});

  /// Good-horse probe: transport+Handshake only, never Register. Updates the
  /// rolling quality scores and flips preferred_candidate_key() after
  /// good_horse_consecutive_wins consecutive probes beat the champion P95 by
  /// good_horse_improvement_ratio.
  Task<Result<SignalingRaceProbeResult>> ProbeGoodHorse(
      std::vector<SignalingRaceCandidate> candidates, CancelToken token = {});

  SignalingRaceStats stats() const noexcept { return stats_; }
  SignalingCircuitBreaker& circuit_breaker() noexcept { return breaker_; }
  const SignalingCircuitBreaker& circuit_breaker() const noexcept { return breaker_; }
  const std::string& preferred_candidate_key() const noexcept { return preferred_key_; }
  const std::string& champion_candidate_key() const noexcept { return champion_key_; }

  /// Default wire-protocol handlers used when options callbacks are empty.
  static SignalingRaceHandshakeFn DefaultHandshakeHandler();
  static SignalingRaceRegisterFn DefaultRegisterHandler();

 private:
  struct Success;
  struct PhaseResult;

  explicit SignalingRaceClient(Loop* loop, SignalingRacePolicy policy,
                               SignalingRaceClientOptions options);

  Task<Result<PhaseResult>> RunRacePhase(std::vector<SignalingRaceCandidate> candidates,
                                         CancelToken token);
  void RecordQuality(const std::string& key, std::uint64_t race_ms);
  std::uint64_t ComputeP95(const std::string& key) const;
  std::uint32_t SampleCount(const std::string& key) const;
  void NoteCircuitFailure(const std::string& key, std::uint64_t now_ms);
  SignalingConnection MakeConnection(const SignalingRaceCandidate& candidate,
                                     SignalingTransportKind kind,
                                     std::shared_ptr<Stream> stream,
                                     std::size_t attempts) const;

  Loop* loop_ = nullptr;
  SignalingRacePolicy policy_;
  SignalingRaceClientOptions options_;
  SignalingRaceHandshakeFn handshake_;
  SignalingRaceRegisterFn register_;
  SignalingCircuitBreaker breaker_;
  SignalingRaceStats stats_;

  struct QualitySeries {
    std::vector<std::uint64_t> samples;
  };
  std::map<std::string, QualitySeries, std::less<>> quality_;
  std::map<std::string, std::uint32_t, std::less<>> consecutive_better_;
  std::string champion_key_;
  std::string preferred_key_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_P2P_NEGOTIATION
