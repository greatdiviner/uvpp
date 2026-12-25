// uvpp - signaling channel transport race implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_transport.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
#include <uvpp/transport/dialer.h>
#endif
#if defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
#include <uvpp/transport/tls.h>
#include <fstream>
#include <sstream>
#endif
#if defined(UVPP_HAS_QUIC) && UVPP_HAS_QUIC
#include <uvpp/transport/quic.h>
#endif

namespace uvpp {
namespace signaling {
namespace {

std::string CacheKey(const SignalingEndpoint& endpoint) {
  std::string key;
  key.reserve(endpoint.server_id.size() + endpoint.server_name.size() + endpoint.alpn.size() + 80);
  key += endpoint.server_id;
  key.push_back('\x1f');
  key += endpoint.quic_endpoint.ToString();
  key.push_back('\x1f');
  key += endpoint.tls_endpoint.ToString();
  key.push_back('\x1f');
  key += endpoint.server_name;
  key.push_back('\x1f');
  key += endpoint.alpn;
  return key;
}

std::uint64_t NowMs() { return MonotonicNanos() / 1'000'000ull; }

bool IsSecurityFailure(int error) noexcept { return error == UV_EPROTO || error == UV_EACCES; }

std::chrono::milliseconds BackoffDelay(std::chrono::milliseconds initial,
                                       std::chrono::milliseconds max_delay, double jitter,
                                       std::uint32_t round) noexcept {
  const double base = static_cast<double>(initial.count());
  const double exponent = static_cast<double>(std::min<std::uint32_t>(round, 20));
  double delay = base * std::pow(2.0, exponent);
  double max_ms = static_cast<double>(max_delay.count());
  if (delay > max_ms) delay = max_ms;
  if (jitter > 0.0) {
    const double j = std::min(1.0, jitter);
    std::uint64_t h = static_cast<std::uint64_t>(NowMs()) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 33;
    const double unit = static_cast<double>(h & 0xFFFFFFu) / static_cast<double>(0xFFFFFFu);
    delay *= 1.0 - j + 2.0 * j * unit;
  }
  if (delay < 0.0) delay = 0.0;
  return std::chrono::milliseconds(static_cast<std::int64_t>(delay + 0.5));
}

struct CandidateOutcome {
  SignalingTransportKind kind = SignalingTransportKind::kQuic;
  std::shared_ptr<Stream> stream;
  int error = 0;
};

// A free coroutine function (not a capturing lambda): every argument is copied
// into the coroutine frame, so nothing dangles across suspension points.
Task<void> RunCandidate(Loop* loop, SignalingEndpoint endpoint,
                        std::chrono::milliseconds connect_timeout, SignalingTransportKind kind,
                        std::chrono::milliseconds delay, SignalingDialFn dial_fun,
                        std::shared_ptr<CancelSource> round_cancel,
                        std::shared_ptr<Channel<CandidateOutcome>> outcomes) {
  if (delay.count() > 0) {
    auto slept = co_await SleepFor(delay, round_cancel->Token());
    if (!slept) co_return;
  }
  CandidateOutcome outcome;
  outcome.kind = kind;
  if (round_cancel->cancelled()) co_return;
  if (!dial_fun) {
    outcome.error = UV_ENOTSUP;
    co_await outcomes->Send(std::move(outcome), round_cancel->Token());
    co_return;
  }
  Deadline deadline(loop, connect_timeout, round_cancel->Token());
  auto result = co_await dial_fun(endpoint, kind, deadline.Token());
  if (round_cancel->cancelled()) {
    if (result && *result && (*result)->IsOpen()) (*result)->Close();
    co_return;
  }
  if (result) {
    outcome.stream = std::move(*result);
    outcome.error = 0;
  } else if (deadline.expired()) {
    outcome.error = UV_ETIMEDOUT;
  } else {
    outcome.error = result.error() != 0 ? result.error() : UV_ECONNREFUSED;
  }
  co_await outcomes->Send(std::move(outcome), round_cancel->Token());
}

}  // namespace

SignalingTransportDialers SignalingTransportDialers::Default(Loop* loop, SignalingRacePolicy policy) {
  SignalingTransportDialers dialers;
  (void)policy;
  dialers.quic = [loop](const SignalingEndpoint& endpoint, SignalingTransportKind kind,
                        CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    (void)kind;
#if defined(UVPP_HAS_QUIC) && UVPP_HAS_QUIC && defined(UVPP_HAS_P2P_QUIC) && UVPP_HAS_P2P_QUIC
    if (!endpoint.quic_endpoint.valid()) co_return Error(UV_EINVAL);
    quic::Options options;
    options.alpn = endpoint.alpn.empty() ? std::string("uvpp-signal") : endpoint.alpn;
    options.ca_file = endpoint.ca_file;
    options.verify_peer = endpoint.verify_peer;
    options.allow_plaintext = false;
    auto client = quic::Client::Create(loop, std::move(options));
    if (!client) co_return Error(client.error());
    auto session = co_await (*client)->DialEndpoint(endpoint.quic_endpoint, token);
    if (!session) co_return Error(session.error());
    co_return std::shared_ptr<Stream>(std::move(*session));
#else
    (void)loop;
    (void)endpoint;
    (void)token;
    co_return Error(UV_ENOTSUP);
#endif
  };
  dialers.tls_tcp = [loop](const SignalingEndpoint& endpoint, SignalingTransportKind kind,
                           CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    (void)kind;
#if defined(UVPP_HAS_TLS) && UVPP_HAS_TLS && defined(UVPP_HAS_P2P_TCP) && UVPP_HAS_P2P_TCP && \
    defined(UVPP_HAS_DNS) && UVPP_HAS_DNS
    (void)loop;
    if (!endpoint.tls_endpoint.valid()) co_return Error(UV_EINVAL);
    std::shared_ptr<TlsContext> context = endpoint.tls_context;
    if (!context) {
      TlsOptions options;
      options.role = TlsRole::kClient;
      options.verify_peer = endpoint.verify_peer;
      options.server_name = endpoint.server_name;
      if (!endpoint.alpn.empty()) options.alpn_protocols.push_back(endpoint.alpn);
      int ctx_error = 0;
      context = TlsContext::Create(std::move(options), &ctx_error);
      if (!context) co_return Error(ctx_error != 0 ? ctx_error : UV_EINVAL);
      if (endpoint.verify_peer) {
        if (!endpoint.ca_file.empty()) {
          std::ifstream file(endpoint.ca_file, std::ios::binary);
          if (!file) co_return Error(UV_ENOENT);
          std::ostringstream buffer;
          buffer << file.rdbuf();
          const std::string pem = buffer.str();
          if (pem.empty() || context->AddTrustedCertificatePem(pem) <= 0) {
            co_return Error(UV_EACCES);
          }
        } else {
          context->UseDefaultTrustStore();
        }
      }
    }
    auto dialer = Dialer::Create();
    if (!dialer) co_return Error(UV_EINVAL);
    auto tcp = co_await dialer->DialEndpoint(endpoint.tls_endpoint, token);
    if (!tcp) co_return Error(tcp.error());
    int tls_error = 0;
    auto tls = TlsStream::Create(std::move(tcp.value().stream), context, &tls_error);
    if (!tls) co_return Error(tls_error != 0 ? tls_error : UV_EINVAL);
    auto hs = co_await tls->Handshake(token);
    if (!hs) {
      tls->Close();
      co_return Error(token.cancelled() ? UV_ECANCELED : UV_EACCES);
    }
    if (!endpoint.alpn.empty() && tls->AlpnProtocol() != endpoint.alpn) {
      tls->Close();
      co_return Error(UV_EACCES);
    }
    co_return std::shared_ptr<Stream>(std::move(tls));
#else
    (void)loop;
    (void)endpoint;
    (void)token;
    co_return Error(UV_ENOTSUP);
#endif
  };
  return dialers;
}

std::optional<SignalingTransportKind> SignalingTransportCache::Lookup(
    const SignalingEndpoint& endpoint, std::int64_t now_ms) const {
  const auto it = entries_.find(CacheKey(endpoint));
  if (it == entries_.end()) return std::nullopt;
  if (now_ms >= it->second.expires_ms) return std::nullopt;
  return it->second.kind;
}

void SignalingTransportCache::Store(const SignalingEndpoint& endpoint, SignalingTransportKind kind,
                                    std::int64_t now_ms, std::chrono::milliseconds ttl) {
  if (ttl.count() <= 0) {
    entries_.erase(CacheKey(endpoint));
    return;
  }
  entries_[CacheKey(endpoint)] = Entry{kind, now_ms + static_cast<std::int64_t>(ttl.count())};
}

void SignalingTransportCache::Erase(const SignalingEndpoint& endpoint) {
  entries_.erase(CacheKey(endpoint));
}

void SignalingTransportCache::Clear() { entries_.clear(); }

SignalingKeepalive::SignalingKeepalive(Loop* loop, std::shared_ptr<Stream> stream,
                                       SignalingTransportKind kind, Options options)
    : loop_(loop),
      stream_(std::move(stream)),
      kind_(kind),
      options_(options),
      last_activity_ms_(NowMs()) {}

Result<std::shared_ptr<SignalingKeepalive>> SignalingKeepalive::Create(
    Loop* loop, std::shared_ptr<Stream> stream, SignalingTransportKind kind) {
  return Create(loop, std::move(stream), kind, Options{});
}

Result<std::shared_ptr<SignalingKeepalive>> SignalingKeepalive::Create(
    Loop* loop, std::shared_ptr<Stream> stream, SignalingTransportKind kind, Options options) {
  if (loop == nullptr || !stream) return Error(UV_EINVAL);
  if (options.interval.count() <= 0 || options.max_missed == 0) return Error(UV_EINVAL);
  return std::shared_ptr<SignalingKeepalive>(
      new SignalingKeepalive(loop, std::move(stream), kind, options));
}

std::uint64_t SignalingKeepalive::NowMs() { return uvpp::signaling::NowMs(); }

void SignalingKeepalive::OnPong(std::uint64_t now_ms) {
  if (stopped_ || reason_ != 0) return;
  last_activity_ms_ = now_ms != 0 ? now_ms : NowMs();
}

void SignalingKeepalive::Touch(std::uint64_t now_ms) { OnPong(now_ms); }

std::uint32_t SignalingKeepalive::missed(std::uint64_t now_ms) const {
  const std::uint64_t now = now_ms != 0 ? now_ms : NowMs();
  if (now <= last_activity_ms_) return 0;
  const std::uint64_t interval = static_cast<std::uint64_t>(options_.interval.count());
  const std::uint64_t count = (now - last_activity_ms_) / interval;
  return count > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(count);
}

bool SignalingKeepalive::expired(std::uint64_t now_ms) const {
  if (reason_ == UV_ETIMEDOUT) return true;
  if (reason_ != 0 || stopped_) return false;
  return missed(now_ms) >= options_.max_missed;
}

void SignalingKeepalive::Stop() {
  stopped_ = true;
  if (reason_ == 0) reason_ = UV_ECANCELED;
}

Task<Result<void>> SignalingKeepalive::Wait(CancelToken token) {
  for (;;) {
    if (reason_ != 0) co_return Error(reason_);
    if (stopped_) co_return Error(UV_ECANCELED);
    if (expired(0)) {
      reason_ = UV_ETIMEDOUT;
      if (stream_ && stream_->IsOpen()) stream_->Close();
      co_return Error(UV_ETIMEDOUT);
    }
    auto slept = co_await SleepFor(options_.interval, token);
    if (!slept) {
      if (token.cancelled()) co_return Error(UV_ECANCELED);
      co_return Error(slept.error());
    }
  }
}

SignalingTransportDialer::SignalingTransportDialer(Loop* loop, SignalingEndpoint endpoint,
                                                   SignalingRacePolicy policy,
                                                   SignalingTransportDialers dialers,
                                                   std::shared_ptr<SignalingTransportCache> cache)
    : loop_(loop),
      endpoint_(std::move(endpoint)),
      policy_(std::move(policy)),
      dialers_(std::move(dialers)),
      cache_(std::move(cache)) {}

Result<std::shared_ptr<SignalingTransportDialer>> SignalingTransportDialer::Create(
    Loop* loop, SignalingEndpoint endpoint, SignalingRacePolicy policy,
    SignalingTransportDialers dialers, std::shared_ptr<SignalingTransportCache> cache) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (endpoint.server_id.empty() && !endpoint.quic_endpoint.valid() &&
      !endpoint.tls_endpoint.valid()) {
    return Error(UV_EINVAL);
  }
  if (policy.connect_timeout.count() <= 0 || policy.happy_eyeballs_delay.count() < 0 ||
      policy.backoff_initial.count() <= 0 || policy.backoff_max.count() < policy.backoff_initial.count() ||
      policy.cache_ttl.count() < 0 || policy.keepalive_interval.count() <= 0 ||
      policy.keepalive_max_missed == 0 || policy.backoff_jitter < 0.0 ||
      policy.backoff_jitter > 1.0) {
    return Error(UV_EINVAL);
  }
  if (!dialers.quic && !dialers.tls_tcp) return Error(UV_EINVAL);
  return std::shared_ptr<SignalingTransportDialer>(
      new SignalingTransportDialer(loop, std::move(endpoint), std::move(policy), std::move(dialers),
                                   std::move(cache)));
}

void SignalingTransportDialer::Close() noexcept { closed_ = true; }

Task<Result<SignalingConnection>> SignalingTransportDialer::DialRound(std::uint32_t round,
                                                                       bool use_cache,
                                                                       CancelToken token) {
  std::shared_ptr<SignalingTransportDialer> self = shared_from_this();
  std::shared_ptr<CancelSource> round_cancel =
      token.valid() ? std::make_shared<CancelSource>(CancelSource::Derived(token, loop_))
                    : std::make_shared<CancelSource>(loop_);
  // Keep the channel alive for detached candidate coroutines even if DialRound
  // returns early on caller cancellation.
  auto outcomes = std::make_shared<Channel<CandidateOutcome>>(2);

  std::optional<SignalingTransportKind> sticky;
  if (use_cache && cache_) sticky = cache_->Lookup(endpoint_, static_cast<std::int64_t>(NowMs()));
  const bool cache_hit = sticky.has_value();

  struct Candidate {
    SignalingTransportKind kind;
    std::chrono::milliseconds delay;
  };
  std::array<Candidate, 2> candidates{};
  candidates[0] = {SignalingTransportKind::kQuic, std::chrono::milliseconds(0)};
  candidates[1] = {SignalingTransportKind::kTlsTcp, std::chrono::milliseconds(0)};
  std::size_t candidate_count = 2;
  if (cache_hit) {
    stats_.cache_hits++;
    if (*sticky == SignalingTransportKind::kQuic) {
      candidates[0].delay = std::chrono::milliseconds(0);
      candidates[1].delay = policy_.happy_eyeballs_delay;
    } else {
      candidates[0].kind = SignalingTransportKind::kTlsTcp;
      candidates[0].delay = std::chrono::milliseconds(0);
      candidates[1].kind = SignalingTransportKind::kQuic;
      candidates[1].delay = policy_.happy_eyeballs_delay;
    }
    if (policy_.happy_eyeballs_delay.count() == 0) candidate_count = 2;
  }
  stats_.races++;

  for (std::size_t i = 0; i < candidate_count; ++i) {
    const Candidate initial = candidates[i];
    SignalingDialFn dial_fun =
        initial.kind == SignalingTransportKind::kQuic ? dialers_.quic : dialers_.tls_tcp;
    UVPP_GO(loop_, RunCandidate(loop_, endpoint_, policy_.connect_timeout, initial.kind,
                                initial.delay, std::move(dial_fun), round_cancel, outcomes));
  }

  std::size_t completed = 0;
  int last_error = UV_ECONNREFUSED;
  while (completed < candidate_count) {
    auto received = co_await outcomes->Recv(token);
    if (!received) {
      round_cancel->Cancel(UV_ECANCELED);
      co_return Error(token.cancelled() ? UV_ECANCELED : received.error());
    }
    CandidateOutcome outcome = std::move(*received);
    ++completed;
    if (outcome.stream) {
      round_cancel->Cancel(0);
      if (completed < candidate_count) {
        stats_.losing_attempts_cancelled += candidate_count - completed;
      }
      if (outcome.kind == SignalingTransportKind::kQuic) {
        stats_.quic_wins++;
      } else {
        stats_.tls_tcp_wins++;
      }
      if (cache_ && policy_.cache_ttl.count() > 0) {
        cache_->Store(endpoint_, outcome.kind, static_cast<std::int64_t>(NowMs()),
                      policy_.cache_ttl);
      }
      SignalingConnection connection;
      connection.kind = outcome.kind;
      connection.stream = outcome.stream;
      connection.attempts = candidate_count;
      connection.rounds = round;
      connection.from_cache = cache_hit;
      SignalingKeepalive::Options keepalive_options;
      keepalive_options.interval = policy_.keepalive_interval;
      keepalive_options.max_missed = policy_.keepalive_max_missed;
      auto keepalive = SignalingKeepalive::Create(loop_, outcome.stream, outcome.kind,
                                                  keepalive_options);
      if (keepalive) connection.keepalive = std::move(*keepalive);
      co_return connection;
    }
    last_error = outcome.error != 0 ? outcome.error : UV_ECONNREFUSED;
    if (IsSecurityFailure(last_error)) {
      round_cancel->Cancel(last_error);
      stats_.secure_failures++;
      co_return Error(last_error);
    }
  }
  round_cancel->Cancel(UV_ECONNREFUSED);
  stats_.round_failures++;
  co_return Error(last_error);
}

Task<Result<SignalingConnection>> SignalingTransportDialer::Dial(CancelToken token) {
  if (closed_) co_return Error(UV_EINVAL);
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  stats_.dials++;
  for (std::uint32_t round = 0;; ++round) {
    auto result = co_await DialRound(round, true, token);
    if (result) co_return std::move(result);
    const int error = result.error();
    if (error == UV_ECANCELED || error == UV_EPROTO || error == UV_EACCES) {
      co_return std::move(result);
    }
    if (policy_.max_race_rounds != 0 && round + 1 >= policy_.max_race_rounds) {
      co_return std::move(result);
    }
    if (closed_) co_return Error(UV_EINVAL);
    stats_.retries++;
    const auto delay = BackoffDelay(policy_.backoff_initial, policy_.backoff_max,
                                    policy_.backoff_jitter, round);
    auto slept = co_await SleepFor(delay, token);
    if (!slept) {
      co_return Error(token.cancelled() ? UV_ECANCELED : slept.error());
    }
  }
}

}  // namespace signaling
}  // namespace uvpp
