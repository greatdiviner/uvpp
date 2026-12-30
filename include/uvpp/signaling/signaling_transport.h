// uvpp - signaling channel transport race (QUIC/TLS-TCP Happy Eyeballs).
//
// Implements the v4.06 policy from docs/PLAN-P2P-UNIFIED-NEGOTIATION.md:
//   * candidates: encrypted QUIC and encrypted TCP (TLS), raced concurrently;
//   * first secure handshake wins, the loser is cancelled immediately;
//   * a failed round is retried with exponential backoff + bounded jitter;
//   * the winning transport is cached per stable endpoint tuple and becomes
//     the sticky first attempt on the next dial;
//   * QUIC relies on native idle timeout, TCP uses application ping/pong
//     accounting handled by Keepalive.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace uvpp {

class Loop;
class TlsContext;

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

namespace signaling {

enum class TransportKind : std::uint8_t {
  kQuic = 1,
  kTlsTcp = 2,
  /// Browser transport: RFC 6455 WebSocket over TLS (see signaling_wss.h).
  /// Native clients keep dialing kQuic / kTlsTcp; WSS is never part of their
  /// race — it exists so a browser page can open a signaling session.
  kTlsWs = 3,
};
using SignalingTransportKind [[deprecated("use TransportKind")]] = TransportKind;


/// Stable tuple describing one signaling server. The cache key is derived from
/// all fields except |tls_context| (a runtime object, not identity).
struct UVPP_API SignalingEndpoint {
  std::string server_id;
  Endpoint quic_endpoint;
  Endpoint tls_endpoint;
  std::string server_name;
  std::string alpn = "uvpp-signal";
  std::shared_ptr<TlsContext> tls_context;
  std::string ca_file;
  bool verify_peer = true;
};

struct UVPP_API RacePolicy {
  std::chrono::milliseconds connect_timeout{3000};
  /// Delay before the non-sticky candidate starts when a cached winner exists.
  std::chrono::milliseconds happy_eyeballs_delay{250};
  /// Public networks must never fall back to plaintext signaling.
  bool allow_plaintext = false;
  std::chrono::milliseconds backoff_initial{500};
  std::chrono::milliseconds backoff_max{30000};
  /// Fraction in [0, 1]; the effective delay is in [1-j, 1+j] of the base.
  double backoff_jitter = 0.2;
  std::chrono::milliseconds cache_ttl{600000};
  /// 0 = unlimited retry rounds; tests set 1 to observe a single race.
  std::uint32_t max_race_rounds = 0;
  /// Keepalive cadence. For QUIC this is the expected activity window; for
  /// TCP it is the application ping interval.
  std::chrono::milliseconds keepalive_interval{15000};
  std::uint32_t keepalive_max_missed = 3;

  // --- L5 signaling race alignment (signaling_race.h) ---------------------
  /// RTT2 (HandshakeRequest/Response) budget per candidate.
  std::chrono::milliseconds handshake_timeout{3000};
  /// RTT3 (RegisterRequest/Response) budget for the champion / fallback order.
  std::chrono::milliseconds register_timeout{5000};
  /// How long to keep collecting already-finished handshake candidates after
  /// the first one arrives (so a champion registration failure can fall back
  /// to the next-ranked candidate without a fresh race). 0 = collect only
  /// whatever is already queued when the first success arrives.
  std::chrono::milliseconds race_collect_window{50};
  /// Maximum number of candidates launched in one race round (the rest are
  /// dropped after deterministic priority ordering).
  std::size_t max_race_candidates = 4;
  /// Circuit breaker: open after this many failures inside |window|.
  std::uint32_t circuit_breaker_failure_threshold = 5;
  std::chrono::milliseconds circuit_breaker_window{30000};
  /// Open -> half-open cool-down before a single trial is allowed.
  std::chrono::milliseconds circuit_breaker_half_open_after{30000};
  /// Good-horse probe: candidate P95 must be below ratio * champion P95 for
  /// this many consecutive probes before it becomes the preferred candidate.
  std::uint32_t good_horse_consecutive_wins = 3;
  double good_horse_improvement_ratio = 0.8;
  /// Rolling sample window used to compute P95 quality scores.
  std::size_t good_horse_sample_window = 16;
};
using SignalingRacePolicy [[deprecated("use RacePolicy")]] = RacePolicy;


/// One transport attempt. Implementations must return a securely handshaken
/// stream or an error; returning a plaintext stream is a contract violation.
using DialFn = std::function<Task<Result<std::shared_ptr<Stream>>>(
    const SignalingEndpoint&, TransportKind, CancelToken)>;
using SignalingDialFn [[deprecated("use DialFn")]] = DialFn;


/// Pluggable transport adapters. The msquic QUIC leg is gone; the default quic
/// adapter returns UV_ENOTSUP and TLS-TCP builds on
/// Dialer + TlsStream; tests inject fakes to exercise race/cancel/backoff logic.
struct UVPP_API TransportDialers {
  DialFn quic;
  DialFn tls_tcp;

  static TransportDialers Default(Loop* loop, RacePolicy policy = {});
};
using SignalingTransportDialers [[deprecated("use TransportDialers")]] = TransportDialers;


/// Loop-thread bounded cache of the last winning transport.
class UVPP_API TransportCache {
 public:
  std::optional<TransportKind> Lookup(const SignalingEndpoint& endpoint,
                                               std::int64_t now_ms) const;
  void Store(const SignalingEndpoint& endpoint, TransportKind kind, std::int64_t now_ms,
             std::chrono::milliseconds ttl);
  void Erase(const SignalingEndpoint& endpoint);
  void Clear();
  std::size_t size() const noexcept { return entries_.size(); }

 private:
  struct Entry {
    TransportKind kind = TransportKind::kQuic;
    std::int64_t expires_ms = 0;
  };
  std::map<std::string, Entry> entries_;
};
using SignalingTransportCache [[deprecated("use TransportCache")]] = TransportCache;


/// Per-connection keepalive accounting.
///
/// * TCP: the session sends application pings every |interval|; every pong (or
///   inbound frame) calls OnPong()/Touch(). Missing |max_missed| intervals
///   expires the connection.
/// * QUIC: native idle timeout handles probing; the same activity accounting
///   watches for a silently dead path.
///
/// Wait() is a cooperative monitor that resolves when the connection expires
/// (reason() == UV_ETIMEDOUT) or when the token is cancelled.
class UVPP_API Keepalive final
    : public std::enable_shared_from_this<Keepalive> {
 public:
  struct Options {
    std::chrono::milliseconds interval{15000};
    std::uint32_t max_missed{3};
  };

  static Result<std::shared_ptr<Keepalive>> Create(
      Loop* loop, std::shared_ptr<Stream> stream, TransportKind kind);
  static Result<std::shared_ptr<Keepalive>> Create(
      Loop* loop, std::shared_ptr<Stream> stream, TransportKind kind, Options options);

  /// Records peer activity (pong, any inbound signaling frame, QUIC activity).
  void OnPong(std::uint64_t now_ms = 0);
  /// Same as OnPong(); explicit alias for non-pong traffic.
  void Touch(std::uint64_t now_ms = 0);
  /// Number of whole intervals elapsed since the last recorded activity.
  std::uint32_t missed(std::uint64_t now_ms = 0) const;
  bool expired(std::uint64_t now_ms = 0) const;
  /// 0 while healthy, UV_ETIMEDOUT after expiry, UV_ECANCELED after Stop().
  int reason() const noexcept { return reason_; }
  TransportKind kind() const noexcept { return kind_; }
  const std::shared_ptr<Stream>& stream() const noexcept { return stream_; }
  std::uint64_t last_activity_ms() const noexcept { return last_activity_ms_; }

  /// Monitor loop: sleeps in interval steps until expired, stopped or cancelled.
  /// On expiry returns Error(UV_ETIMEDOUT) (and attempts to close |stream|).
  Task<Result<void>> Wait(CancelToken token = {});
  /// Stops monitoring without touching the stream (idempotent).
  void Stop();

 private:
  Keepalive(Loop* loop, std::shared_ptr<Stream> stream, TransportKind kind,
                     Options options);
  static std::uint64_t NowMs();

  Loop* loop_ = nullptr;
  std::shared_ptr<Stream> stream_;
  TransportKind kind_ = TransportKind::kQuic;
  Options options_{};
  std::uint64_t last_activity_ms_ = 0;
  int reason_ = 0;
  bool stopped_ = false;
};
using SignalingKeepalive [[deprecated("use Keepalive")]] = Keepalive;


struct UVPP_API Connection {
  TransportKind kind = TransportKind::kQuic;
  std::shared_ptr<Stream> stream;
  std::shared_ptr<Keepalive> keepalive;
  /// Candidate attempts started in the winning round (1 or 2).
  std::size_t attempts = 0;
  /// How many race rounds were spent before success.
  std::uint32_t rounds = 0;
  /// True when the winning transport came from the sticky cache.
  bool from_cache = false;
};
using SignalingConnection [[deprecated("use Connection")]] = Connection;


struct UVPP_API DialerStats {
  std::uint64_t dials = 0;
  std::uint64_t races = 0;
  std::uint64_t quic_wins = 0;
  std::uint64_t tls_tcp_wins = 0;
  std::uint64_t round_failures = 0;
  std::uint64_t secure_failures = 0;
  std::uint64_t cache_hits = 0;
  std::uint64_t retries = 0;
  std::uint64_t losing_attempts_cancelled = 0;
};
using SignalingDialerStats [[deprecated("use DialerStats")]] = DialerStats;


/// Races signaling transports according to RacePolicy.
///
/// One instance is reusable on its loop; it owns the endpoint/policy and holds
/// no per-dial state other than the optional shared cache and counters.
class UVPP_API TransportDialer final
    : public std::enable_shared_from_this<TransportDialer> {
 public:
  static Result<std::shared_ptr<TransportDialer>> Create(
      Loop* loop, SignalingEndpoint endpoint, RacePolicy policy,
      TransportDialers dialers, std::shared_ptr<TransportCache> cache = nullptr);

  /// Performs the race with backoff until a secure channel is established,
  /// the token is cancelled, a security failure occurs, or max_race_rounds is
  /// reached.
  Task<Result<Connection>> Dial(CancelToken token = {});

  /// Cancels every in-flight race (e.g. owner shutdown). Idempotent.
  void Close() noexcept;

  const SignalingEndpoint& endpoint() const noexcept { return endpoint_; }
  const RacePolicy& policy() const noexcept { return policy_; }
  const DialerStats& stats() const noexcept { return stats_; }

 private:
  TransportDialer(Loop* loop, SignalingEndpoint endpoint, RacePolicy policy,
                           TransportDialers dialers,
                           std::shared_ptr<TransportCache> cache);

  Task<Result<Connection>> DialRound(std::uint32_t round, bool use_cache,
                                              CancelToken token);

  Loop* loop_ = nullptr;
  SignalingEndpoint endpoint_;
  RacePolicy policy_;
  TransportDialers dialers_;
  std::shared_ptr<TransportCache> cache_;
  DialerStats stats_;
  bool closed_ = false;
};
using SignalingTransportDialer [[deprecated("use TransportDialer")]] = TransportDialer;


}  // namespace signaling
#endif  // UVPP_HAS_P2P_NEGOTIATION

}  // namespace uvpp
