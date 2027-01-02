// uvpp - signaling channel transport race implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_transport.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

#if UVPP_HAS_DNS
#include <uvpp/transport/dialer.h>
#endif
#if UVPP_HAS_TLS
#include <uvpp/transport/tls.h>
#include <fstream>
#include <sstream>
#endif
#if UVPP_HAS_NGTCP2
#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/transport/udp.h>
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
  TransportKind kind = TransportKind::kQuic;
  std::shared_ptr<Stream> stream;
  int error = 0;
};

// A free coroutine function (not a capturing lambda): every argument is copied
// into the coroutine frame, so nothing dangles across suspension points.
Task<void> RunCandidate(Loop* loop, SignalingEndpoint endpoint,
                        std::chrono::milliseconds connect_timeout, TransportKind kind,
                        std::chrono::milliseconds delay, DialFn dial_fun,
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

#if UVPP_HAS_NGTCP2
/// 拨出来的一条 QUIC 流，连同它自己的 UDP socket 与 ngtcp2 连接一起被持有。
///
/// `Ngtcp2Stream` 只持有 `Ngtcp2Backend*` 原始指针（后端被回收时它自己会置空），所以
/// "谁把 `stream()` 交出去，谁就得让后端活到流结束"。信令竞速的 `DialFn` 只能回一个
/// `shared_ptr<Stream>`，没有位置挂这两个依赖——这个壳子就是那个位置：流活 ⇒ socket 与
/// 连接活；流关（或最后一个引用消失）⇒ 两者一起收，端口不会漏。
class DialedQuicStream final : public Stream {
 public:
  static std::shared_ptr<DialedQuicStream> Create(std::shared_ptr<p2p::Ngtcp2Backend> backend,
                                                 std::shared_ptr<Udp> socket,
                                                 std::shared_ptr<Stream> inner) {
    if (backend == nullptr || socket == nullptr || inner == nullptr) return nullptr;
    return std::shared_ptr<DialedQuicStream>(
        new DialedQuicStream(std::move(backend), std::move(socket), std::move(inner)));
  }

  Loop* loop() const noexcept override { return inner_->loop(); }
  bool IsOpen() const noexcept override { return inner_->IsOpen(); }
  std::string LocalName() const override { return inner_->LocalName(); }
  std::string PeerName() const override { return inner_->PeerName(); }

  // `ReadChunk` 是 protected 的（只有派生类能读自己），所以这里转调公开的 `Read()`：
  // 外壳不该知道内层的缓冲区语义，它只是把字节搬过去。
  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override {
    co_return co_await inner_->Read(token);
  }
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override {
    co_return co_await inner_->WriteV(parts, token);
  }
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override {
    co_return co_await inner_->WriteShared(std::move(owner), slice, token);
  }
  Task<Result<void>> Shutdown(CancelToken token = {}) override {
    co_return co_await inner_->Shutdown(token);
  }
  Task<Result<void>> WaitClosed(CancelToken token = {}) override {
    co_return co_await inner_->WaitClosed(token);
  }

  void Close() noexcept override {
    inner_->Close();
    backend_->Close();
    socket_->RecvStop();
  }

 private:
  DialedQuicStream(std::shared_ptr<p2p::Ngtcp2Backend> backend, std::shared_ptr<Udp> socket,
                   std::shared_ptr<Stream> inner)
      : backend_(std::move(backend)), socket_(std::move(socket)), inner_(std::move(inner)) {}

  std::shared_ptr<p2p::Ngtcp2Backend> backend_;
  std::shared_ptr<Udp> socket_;
  std::shared_ptr<Stream> inner_;
};
#endif  // UVPP_HAS_NGTCP2


}  // namespace

TransportDialers TransportDialers::Default(Loop* loop, RacePolicy policy) {
  TransportDialers dialers;
  dialers.quic = [loop, policy](const SignalingEndpoint& endpoint, TransportKind kind,
                                CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    (void)kind;
#if UVPP_HAS_NGTCP2
    // 真 QUIC 拨号：一条自己的 UDP socket + 一个 `Ngtcp2Backend`。竞速的 kQuic 候选到
    // 这里才真的能拨——msquic 下线之后这里一直是 `UV_ENOTSUP`，QUIC 侧等于没参赛。
    if (loop == nullptr) co_return Error(UV_EINVAL);
    if (!endpoint.quic_endpoint.valid() || endpoint.quic_endpoint.port() == 0) {
      co_return Error(UV_EINVAL);
    }
    const std::string alpn = endpoint.alpn.empty() ? "uvpp-signal" : endpoint.alpn;
    // 通配地址（0.0.0.0 / [::]）不能当目的地：发是发得出去，回程的来源地址是具体地址，
    // ngtcp2 会把它当成"另一条路径"整条丢弃，最后表现成 3 s 定时器到期（ETIMEDOUT）。
    // 与其让人对着超时猜，不如在这里就把话说清楚。
    if (const auto* sa = endpoint.quic_endpoint.raw(); sa != nullptr) {
      bool unspecified = false;
      if (sa->sa_family == AF_INET) {
        unspecified = reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr == INADDR_ANY;
      } else if (sa->sa_family == AF_INET6) {
        unspecified = IN6_IS_ADDR_UNSPECIFIED(
            &reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr);
      }
      if (unspecified) co_return Error(UV_EINVAL);
    }
    int socket_error = 0;
    auto socket = Udp::Create(loop, &socket_error);
    if (socket == nullptr) co_return Error(socket_error != 0 ? socket_error : UV_EINVAL);
    // 客户端绑"与 peer 同族的通配地址、端口交给内核"。这里必须把 `local` 明确告诉 ngtcp2：
    // 留空时它自己推一个同族地址，但那是猜的，握手能发出去、回程对不上。
    const Endpoint bind_local = endpoint.quic_endpoint.family() == AF_INET6
                                    ? Endpoint::AnyIpv6(0)
                                    : Endpoint::AnyIpv4(0);
    if (const int bound = socket->Bind(bind_local); bound != 0) {
      co_return Error(bound);
    }
    p2p::Ngtcp2Options quic_options;
    quic_options.alpn = alpn;
    quic_options.verify_peer = endpoint.verify_peer;
    quic_options.sni = endpoint.server_name;
    if (endpoint.verify_peer && !endpoint.ca_file.empty()) {
      quic_options.cert_root_file = endpoint.ca_file;
    }
    quic_options.local = socket->Local();
    auto created = p2p::Ngtcp2Backend::Create(loop, std::move(quic_options));
    if (!created) co_return Error(created.error());
    std::shared_ptr<p2p::Ngtcp2Backend> backend = *created;

    p2p::QuicBackendContext context;
    context.peer = endpoint.quic_endpoint;
    context.security = SecurityMode::kTransportNative;
    context.alpn = alpn;
    context.send = [socket](const Endpoint& to, std::span<const std::uint8_t> bytes) {
      // `QuicSendFn` 的约定：0 = 发出去了，正数会被后端判成 UV_EIO。
      const int sent = socket->TrySend(
          to, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
      return sent < 0 ? sent : 0;
    };
    if (!backend->Attach(std::move(context))) {
      backend->Close();
      socket->RecvStop();
      co_return Error(UV_EINVAL);
    }
    if (const int recv = socket->RecvStart(
            [backend](int status, const Endpoint& from, std::string_view data) {
              if (status != 0) return;
              (void)backend->FeedDatagram(
                  from, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
            });
        recv != 0) {
      backend->Close();
      socket->RecvStop();
      co_return Error(recv);
    }

    auto connected = co_await backend->Connect(endpoint.quic_endpoint, token);
    if (!connected) {
      backend->Close();
      socket->RecvStop();
      co_return Error(connected.error() != 0 ? connected.error() : UV_ECONNREFUSED);
    }
    // `Connect()` 只把 Initial 塞进队列就返回：握手完成只能等 `ready()`。把手风琴式
    // 的超时压在这里，是因为 DialFn 的语义是"给我一条能读写的流"，不是"给我一个开始握手"。
    const auto deadline = std::chrono::steady_clock::now() +
                          (policy.handshake_timeout.count() > 0
                               ? policy.handshake_timeout
                               : std::chrono::milliseconds(3000));
    while (!backend->ready()) {
      if (token.cancelled()) {
        backend->Close();
        socket->RecvStop();
        co_return Error(UV_ECANCELED);
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        backend->Close();
        socket->RecvStop();
        co_return Error(UV_ETIMEDOUT);
      }
      co_await SleepFor(std::chrono::milliseconds(1));
    }
    if (backend->negotiated_alpn() != alpn) {
      backend->Close();
      socket->RecvStop();
      co_return Error(UV_EACCES);
    }
    auto inner = backend->stream();
    auto wrapped = DialedQuicStream::Create(backend, socket, std::move(inner));
    if (wrapped == nullptr) {
      backend->Close();
      socket->RecvStop();
      co_return Error(UV_EINVAL);
    }
    co_return std::shared_ptr<Stream>(std::move(wrapped));
#else
    // 没有 ngtcp2 就没有 QUIC 拨号：竞速只剩 TLS/TCP（浏览器侧走 WSS 网关）。
    (void)loop;
    (void)policy;
    (void)endpoint;
    (void)token;
    co_return Error(UV_ENOTSUP);
#endif
  };
  dialers.tls_tcp = [loop](const SignalingEndpoint& endpoint, TransportKind kind,
                           CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    (void)kind;
#if UVPP_HAS_TLS && UVPP_HAS_P2P_TCP && \
    UVPP_HAS_DNS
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

std::optional<TransportKind> TransportCache::Lookup(
    const SignalingEndpoint& endpoint, std::int64_t now_ms) const {
  const auto it = entries_.find(CacheKey(endpoint));
  if (it == entries_.end()) return std::nullopt;
  if (now_ms >= it->second.expires_ms) return std::nullopt;
  return it->second.kind;
}

void TransportCache::Store(const SignalingEndpoint& endpoint, TransportKind kind,
                                    std::int64_t now_ms, std::chrono::milliseconds ttl) {
  if (ttl.count() <= 0) {
    entries_.erase(CacheKey(endpoint));
    return;
  }
  entries_[CacheKey(endpoint)] = Entry{kind, now_ms + static_cast<std::int64_t>(ttl.count())};
}

void TransportCache::Erase(const SignalingEndpoint& endpoint) {
  entries_.erase(CacheKey(endpoint));
}

void TransportCache::Clear() { entries_.clear(); }

Keepalive::Keepalive(Loop* loop, std::shared_ptr<Stream> stream,
                                       TransportKind kind, Options options)
    : loop_(loop),
      stream_(std::move(stream)),
      kind_(kind),
      options_(options),
      last_activity_ms_(NowMs()) {}

Result<std::shared_ptr<Keepalive>> Keepalive::Create(
    Loop* loop, std::shared_ptr<Stream> stream, TransportKind kind) {
  return Create(loop, std::move(stream), kind, Options{});
}

Result<std::shared_ptr<Keepalive>> Keepalive::Create(
    Loop* loop, std::shared_ptr<Stream> stream, TransportKind kind, Options options) {
  if (loop == nullptr || !stream) return Error(UV_EINVAL);
  if (options.interval.count() <= 0 || options.max_missed == 0) return Error(UV_EINVAL);
  return std::shared_ptr<Keepalive>(
      new Keepalive(loop, std::move(stream), kind, options));
}

std::uint64_t Keepalive::NowMs() { return uvpp::signaling::NowMs(); }

void Keepalive::OnPong(std::uint64_t now_ms) {
  if (stopped_ || reason_ != 0) return;
  last_activity_ms_ = now_ms != 0 ? now_ms : NowMs();
}

void Keepalive::Touch(std::uint64_t now_ms) { OnPong(now_ms); }

std::uint32_t Keepalive::missed(std::uint64_t now_ms) const {
  const std::uint64_t now = now_ms != 0 ? now_ms : NowMs();
  if (now <= last_activity_ms_) return 0;
  const std::uint64_t interval = static_cast<std::uint64_t>(options_.interval.count());
  const std::uint64_t count = (now - last_activity_ms_) / interval;
  return count > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(count);
}

bool Keepalive::expired(std::uint64_t now_ms) const {
  if (reason_ == UV_ETIMEDOUT) return true;
  if (reason_ != 0 || stopped_) return false;
  return missed(now_ms) >= options_.max_missed;
}

void Keepalive::Stop() {
  stopped_ = true;
  if (reason_ == 0) reason_ = UV_ECANCELED;
}

Task<Result<void>> Keepalive::Wait(CancelToken token) {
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

TransportDialer::TransportDialer(Loop* loop, SignalingEndpoint endpoint,
                                                   RacePolicy policy,
                                                   TransportDialers dialers,
                                                   std::shared_ptr<TransportCache> cache)
    : loop_(loop),
      endpoint_(std::move(endpoint)),
      policy_(std::move(policy)),
      dialers_(std::move(dialers)),
      cache_(std::move(cache)) {}

Result<std::shared_ptr<TransportDialer>> TransportDialer::Create(
    Loop* loop, SignalingEndpoint endpoint, RacePolicy policy,
    TransportDialers dialers, std::shared_ptr<TransportCache> cache) {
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
  return std::shared_ptr<TransportDialer>(
      new TransportDialer(loop, std::move(endpoint), std::move(policy), std::move(dialers),
                                   std::move(cache)));
}

void TransportDialer::Close() noexcept { closed_ = true; }

Task<Result<Connection>> TransportDialer::DialRound(std::uint32_t round,
                                                                       bool use_cache,
                                                                       CancelToken token) {
  std::shared_ptr<TransportDialer> self = shared_from_this();
  std::shared_ptr<CancelSource> round_cancel =
      token.valid() ? std::make_shared<CancelSource>(CancelSource::Derived(token, loop_))
                    : std::make_shared<CancelSource>(loop_);
  // Keep the channel alive for detached candidate coroutines even if DialRound
  // returns early on caller cancellation.
  auto outcomes = std::make_shared<Channel<CandidateOutcome>>(2);

  std::optional<TransportKind> sticky;
  if (use_cache && cache_) sticky = cache_->Lookup(endpoint_, static_cast<std::int64_t>(NowMs()));
  const bool cache_hit = sticky.has_value();

  struct Candidate {
    TransportKind kind;
    std::chrono::milliseconds delay;
  };
  std::array<Candidate, 2> candidates{};
  candidates[0] = {TransportKind::kQuic, std::chrono::milliseconds(0)};
  candidates[1] = {TransportKind::kTlsTcp, std::chrono::milliseconds(0)};
  std::size_t candidate_count = 2;
  if (cache_hit) {
    stats_.cache_hits++;
    if (*sticky == TransportKind::kQuic) {
      candidates[0].delay = std::chrono::milliseconds(0);
      candidates[1].delay = policy_.happy_eyeballs_delay;
    } else {
      candidates[0].kind = TransportKind::kTlsTcp;
      candidates[0].delay = std::chrono::milliseconds(0);
      candidates[1].kind = TransportKind::kQuic;
      candidates[1].delay = policy_.happy_eyeballs_delay;
    }
    if (policy_.happy_eyeballs_delay.count() == 0) candidate_count = 2;
  }
  stats_.races++;

  for (std::size_t i = 0; i < candidate_count; ++i) {
    const Candidate initial = candidates[i];
    DialFn dial_fun =
        initial.kind == TransportKind::kQuic ? dialers_.quic : dialers_.tls_tcp;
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
      if (outcome.kind == TransportKind::kQuic) {
        stats_.quic_wins++;
      } else {
        stats_.tls_tcp_wins++;
      }
      if (cache_ && policy_.cache_ttl.count() > 0) {
        cache_->Store(endpoint_, outcome.kind, static_cast<std::int64_t>(NowMs()),
                      policy_.cache_ttl);
      }
      Connection connection;
      connection.kind = outcome.kind;
      connection.stream = outcome.stream;
      connection.attempts = candidate_count;
      connection.rounds = round;
      connection.from_cache = cache_hit;
      Keepalive::Options keepalive_options;
      keepalive_options.interval = policy_.keepalive_interval;
      keepalive_options.max_missed = policy_.keepalive_max_missed;
      auto keepalive = Keepalive::Create(loop_, outcome.stream, outcome.kind,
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

Task<Result<Connection>> TransportDialer::Dial(CancelToken token) {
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
