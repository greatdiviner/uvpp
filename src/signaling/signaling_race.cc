// uvpp - signaling L5 client race alignment implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_race.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/go.h>
#include <uvpp/platform/random.h>
#include <uvpp/version.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <set>
#include <span>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

std::uint64_t NowMs() { return MonotonicNanos() / 1'000'000ull; }

std::string EndpointKey(const SignalingEndpoint& endpoint) {
  std::string key;
  key.reserve(endpoint.server_id.size() + endpoint.server_name.size() + endpoint.alpn.size() + 96);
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

const char* TransportToken(SignalingTransportKind kind) {
  switch (kind) {
    case SignalingTransportKind::kQuic:
      return "quic";
    case SignalingTransportKind::kTlsTcp:
      return "tls_tcp";
    case SignalingTransportKind::kTlsWs:
      return "tls_ws";
  }
  return "unknown";
}

wire::TransportType ToWireTransport(SignalingTransportKind kind) {
  switch (kind) {
    case SignalingTransportKind::kQuic:
      return wire::TransportType::kQuic;
    case SignalingTransportKind::kTlsTcp:
      return wire::TransportType::kTlsTcp;
    case SignalingTransportKind::kTlsWs:
      return wire::TransportType::kWss;
  }
  return wire::TransportType::kUnspecified;
}

int MapWireError(std::uint32_t code) noexcept {
  switch (static_cast<wire::ErrorCode>(code)) {
    case wire::ErrorCode::kProtocolVersionUnsupported:
    case wire::ErrorCode::kHandshakeFailed:
      return UV_EPROTO;
    case wire::ErrorCode::kPeerAuthFailed:
    case wire::ErrorCode::kPeerIdRetired:
    case wire::ErrorCode::kPeerBanned:
    case wire::ErrorCode::kSessionInvalid:
    case wire::ErrorCode::kSessionExpired:
    case wire::ErrorCode::kTenantUnauthorized:
      return UV_EACCES;
    case wire::ErrorCode::kPeerRateLimited:
    case wire::ErrorCode::kRateLimited:
    case wire::ErrorCode::kServerBusy:
    case wire::ErrorCode::kOverloaded:
      return UV_EAGAIN;
    case wire::ErrorCode::kMessageTooLarge:
      return UV_EMSGSIZE;
    case wire::ErrorCode::kTenantNotFound:
      return UV_ENOENT;
    case wire::ErrorCode::kInternalError:
    case wire::ErrorCode::kUnspecified:
      return UV_EPROTO;
  }
  return UV_EPROTO;
}

std::uint64_t NextPacketId() {
  static std::atomic<std::uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

wire::SignalingPacket MakeRequestPacket(wire::PacketType type) {
  wire::SignalingPacket packet;
  const std::uint64_t id = NextPacketId();
  packet.header.packet_id = id;
  packet.header.version = wire::kProtocolVersion;
  packet.header.type = type;
  packet.header.payload_encoding = wire::kPayloadProtobuf;
  packet.header.timestamp_ms = UnixMillis();
  packet.header.request_id = "race-" + std::to_string(id);
  return packet;
}

Task<Result<wire::SignalingPacket>> ExchangePacket(Stream& stream, SignalingTransportKind kind,
                                                    wire::SignalingPacket request,
                                                    CancelToken token) {
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  const wire::TransportType wire_transport = ToWireTransport(kind);
  auto encoded = wire::EncodeFramedPacket(wire_transport, request);
  if (!encoded) co_return Error(encoded.error());
  auto written = co_await stream.Write(*encoded, token);
  if (!written) co_return Error(written.error());
  if (*written != encoded->size()) co_return Error(UV_EIO);

  wire::FrameDecoder decoder(wire_transport);
  while (true) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    auto chunk = co_await stream.Read(token);
    if (!chunk) co_return Error(chunk.error());
    if (chunk->empty()) {
      if (!stream.IsOpen()) co_return Error(UV_EPIPE);
      continue;
    }
    auto appended = decoder.Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) co_return Error(appended.error());
    while (true) {
      auto frame = decoder.Next();
      if (!frame) co_return Error(frame.error());
      if (!frame->has_value()) break;
      auto packet = wire::DecodeSignalingPacket(**frame);
      if (!packet) co_return Error(packet.error());
      co_return std::move(*packet);
    }
  }
}

Task<Result<wire::SignalingPacket>> RequestAndExpect(Stream& stream, SignalingTransportKind kind,
                                                      wire::SignalingPacket request,
                                                      wire::PacketType expected,
                                                      CancelToken token) {
  auto packet = co_await ExchangePacket(stream, kind, std::move(request), token);
  if (!packet) co_return Error(packet.error());
  if (packet->header.type == wire::PacketType::kError) {
    auto error = wire::DecodeError(packet->payload);
    if (!error) co_return Error(UV_EPROTO);
    co_return Error(MapWireError(error->code));
  }
  if (packet->header.type != expected) co_return Error(UV_EPROTO);
  if (wire::CheckPacketVersion(packet->header) != 0) co_return Error(UV_EPROTO);
  co_return std::move(*packet);
}

Task<Result<wire::HandshakeResponse>> DefaultHandshakeImpl(
    wire::HandshakeRequest request_template, SignalingTransportKind kind, Stream& stream,
    CancelToken token) {
  wire::HandshakeRequest request = std::move(request_template);
  if (request.client_version == 0) request.client_version = UVPP_VERSION_NUMBER;
  if (request.client_time_ms == 0) request.client_time_ms = UnixMillis();
  if (request.nonce.empty()) {
    if (RandomHex(&request.nonce, 16) != 0) co_return Error(UV_EIO);
  }
  if (request.supported_transports == 0) {
    request.supported_transports = kTransportFlagTlsTcp | kTransportFlagQuic;
  }
  auto payload = wire::EncodeHandshakeRequest(request);
  if (!payload) co_return Error(payload.error());
  auto packet = MakeRequestPacket(wire::PacketType::kHandshakeRequest);
  packet.payload = std::move(*payload);
  auto response = co_await RequestAndExpect(stream, kind, std::move(packet),
                                            wire::PacketType::kHandshakeResponse, token);
  if (!response) co_return Error(response.error());
  auto decoded = wire::DecodeHandshakeResponse(response->payload);
  if (!decoded) co_return Error(decoded.error());
  co_return std::move(*decoded);
}

Task<Result<wire::RegisterResponse>> DefaultRegisterImpl(
    const wire::RegisterRequest& request, SignalingTransportKind kind, Stream& stream,
    CancelToken token) {
  auto payload = wire::EncodeRegisterRequest(request);
  if (!payload) co_return Error(payload.error());
  auto packet = MakeRequestPacket(wire::PacketType::kRegisterRequest);
  packet.payload = std::move(*payload);
  auto response = co_await RequestAndExpect(stream, kind, std::move(packet),
                                            wire::PacketType::kRegisterResponse, token);
  if (!response) co_return Error(response.error());
  auto decoded = wire::DecodeRegisterResponse(response->payload);
  if (!decoded) co_return Error(decoded.error());
  co_return std::move(*decoded);
}

Result<std::vector<SignalingRaceCandidate>> PrepareCandidates(
    const std::vector<SignalingRaceCandidate>& input, std::size_t max_candidates) {
  if (input.empty() || max_candidates == 0) return Error(UV_EINVAL);
  std::set<std::string> ids;
  for (const auto& candidate : input) {
    if (candidate.candidate_id.empty() || candidate.endpoint.server_id.empty()) {
      return Error(UV_EINVAL);
    }
    if (!ids.insert(candidate.candidate_id).second) return Error(UV_EINVAL);
    if (candidate.transport != SignalingTransportKind::kQuic &&
        candidate.transport != SignalingTransportKind::kTlsTcp) {
      return Error(UV_EINVAL);
    }
    const Endpoint& endpoint = candidate.transport == SignalingTransportKind::kQuic
                                   ? candidate.endpoint.quic_endpoint
                                   : candidate.endpoint.tls_endpoint;
    if (!endpoint.valid() || endpoint.port() == 0) return Error(UV_EINVAL);
  }
  std::vector<SignalingRaceCandidate> selected = input;
  if (selected.size() > max_candidates) {
    std::stable_sort(selected.begin(), selected.end(),
                     [](const SignalingRaceCandidate& a, const SignalingRaceCandidate& b) {
                       if (a.priority != b.priority) return a.priority < b.priority;
                       return a.candidate_id < b.candidate_id;
                     });
    selected.resize(max_candidates);
  }
  return selected;
}

}  // namespace

// ---------------------------------------------------------------------------
// Candidate / breaker public helpers
// ---------------------------------------------------------------------------

std::string SignalingRaceCandidateKey(const SignalingRaceCandidate& candidate) {
  std::string key = EndpointKey(candidate.endpoint);
  key.push_back('\x1f');
  key += TransportToken(candidate.transport);
  return key;
}

SignalingCircuitBreaker::SignalingCircuitBreaker(std::uint32_t failure_threshold,
                                                 std::chrono::milliseconds window,
                                                 std::chrono::milliseconds half_open_after)
    : threshold_(failure_threshold == 0 ? 1 : failure_threshold),
      window_(window.count() < 0 ? std::chrono::milliseconds(0) : window),
      half_open_after_(half_open_after.count() < 0 ? std::chrono::milliseconds(0)
                                                   : half_open_after) {}

void SignalingCircuitBreaker::Prune(Entry* entry, std::uint64_t now_ms) {
  if (entry == nullptr) return;
  const std::uint64_t window_ms =
      window_.count() > 0 ? static_cast<std::uint64_t>(window_.count()) : 0;
  auto keep_end = std::remove_if(entry->failures.begin(), entry->failures.end(),
                                 [&](std::uint64_t at) {
                                   if (window_ms == 0) return true;
                                   return now_ms > at && now_ms - at > window_ms;
                                 });
  entry->failures.erase(keep_end, entry->failures.end());
}

bool SignalingCircuitBreaker::Allow(const std::string& key, std::uint64_t now_ms) {
  Entry& entry = entries_[key];
  Prune(&entry, now_ms);
  if (entry.state == State::kClosed) {
    entry.trial_in_flight = false;
    return true;
  }
  if (entry.state == State::kOpen) {
    if (now_ms < entry.open_until_ms) return false;
    entry.state = State::kHalfOpen;
    entry.trial_in_flight = true;
    return true;
  }
  if (entry.trial_in_flight) return false;
  entry.trial_in_flight = true;
  return true;
}

void SignalingCircuitBreaker::OnSuccess(const std::string& key, std::uint64_t now_ms) {
  (void)now_ms;
  Entry& entry = entries_[key];
  entry.state = State::kClosed;
  entry.open_until_ms = 0;
  entry.trial_in_flight = false;
  entry.failures.clear();
}

void SignalingCircuitBreaker::OnFailure(const std::string& key, std::uint64_t now_ms) {
  Entry& entry = entries_[key];
  Prune(&entry, now_ms);
  const std::uint64_t cooldown_ms = half_open_after_.count() > 0
                                        ? static_cast<std::uint64_t>(half_open_after_.count())
                                        : 0;
  if (entry.state == State::kHalfOpen) {
    entry.state = State::kOpen;
    entry.open_until_ms = now_ms + cooldown_ms;
    entry.trial_in_flight = false;
    entry.failures.clear();
    entry.failures.push_back(now_ms);
    return;
  }
  if (entry.state == State::kOpen) return;
  entry.failures.push_back(now_ms);
  if (entry.failures.size() >= threshold_) {
    entry.state = State::kOpen;
    entry.open_until_ms = now_ms + cooldown_ms;
    entry.trial_in_flight = false;
    entry.failures.clear();
  }
}

SignalingCircuitBreaker::State SignalingCircuitBreaker::StateOf(const std::string& key,
                                                                 std::uint64_t now_ms) {
  auto it = entries_.find(key);
  if (it == entries_.end()) return State::kClosed;
  Prune(&it->second, now_ms);
  return it->second.state;
}

void SignalingCircuitBreaker::Reset(const std::string& key) { entries_.erase(key); }
void SignalingCircuitBreaker::Clear() { entries_.clear(); }

// ---------------------------------------------------------------------------
// Nested phase structures
// ---------------------------------------------------------------------------

struct SignalingRaceClient::Success {
  std::size_t index = 0;
  SignalingRaceCandidate candidate;
  std::shared_ptr<Stream> stream;
  wire::HandshakeResponse handshake;
  SignalingRaceAttempt attempt;
};

struct SignalingRaceClient::PhaseResult {
  std::vector<Success> successes;
  std::vector<SignalingRaceAttempt> attempts;
  int last_error = 0;
};

namespace {

struct CandidateOutcome {
  std::size_t index = 0;
  SignalingRaceCandidate candidate;
  std::shared_ptr<Stream> stream;
  wire::HandshakeResponse handshake;
  SignalingRaceAttempt attempt;
};

Task<void> SendOutcome(std::shared_ptr<Channel<CandidateOutcome>> outcomes,
                       CancelToken token, CandidateOutcome value) {
  auto sent = co_await outcomes->Send(value, token);
  if (!sent && value.stream && value.stream->IsOpen()) value.stream->Close();
  co_return;
}

Task<void> RunRaceCandidate(Loop* loop, std::size_t index, SignalingRaceCandidate candidate,
                            std::chrono::milliseconds connect_timeout,
                            std::chrono::milliseconds handshake_timeout,
                            SignalingDialFn dial_fun, SignalingRaceHandshakeFn handshake_fun,
                            std::shared_ptr<CancelSource> round_cancel,
                            std::shared_ptr<Channel<CandidateOutcome>> outcomes) {
  CandidateOutcome outcome;
  outcome.index = index;
  outcome.candidate = candidate;
  outcome.attempt.candidate_id = candidate.candidate_id;
  outcome.attempt.transport = candidate.transport;

  if (round_cancel->cancelled()) co_return;
  if (!dial_fun) {
    outcome.attempt.failure_stage = SignalingRaceStage::kDial;
    outcome.attempt.error = UV_ENOTSUP;
    co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
    co_return;
  }

  SignalingRaceAttempt& attempt = outcome.attempt;
  const std::uint64_t dial_start = NowMs();
  Deadline dial_deadline(loop, connect_timeout, round_cancel->Token());
  auto dialed = co_await dial_fun(candidate.endpoint, candidate.transport, dial_deadline.Token());
  const std::uint64_t t1 = NowMs() - dial_start;
  if (round_cancel->cancelled()) {
    if (dialed && *dialed && (*dialed)->IsOpen()) (*dialed)->Close();
    co_return;
  }
  attempt.t1_ms = t1;
  if (!dialed) {
    attempt.failure_stage = SignalingRaceStage::kDial;
    attempt.error = dial_deadline.expired() ? UV_ETIMEDOUT
                                            : (dialed.error() != 0 ? dialed.error() : UV_ECONNREFUSED);
    co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
    co_return;
  }
  std::shared_ptr<Stream> stream = std::move(*dialed);
  if (!stream || !stream->IsOpen()) {
    if (stream && stream->IsOpen()) stream->Close();
    attempt.failure_stage = SignalingRaceStage::kDial;
    attempt.error = UV_EPIPE;
    co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
    co_return;
  }
  attempt.dial_ok = true;

  if (!handshake_fun) {
    stream->Close();
    attempt.failure_stage = SignalingRaceStage::kHandshake;
    attempt.error = UV_ENOTSUP;
    co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
    co_return;
  }
  const std::uint64_t handshake_start = NowMs();
  Deadline handshake_deadline(loop, handshake_timeout, round_cancel->Token());
  auto handshake =
      co_await handshake_fun(candidate, *stream, handshake_deadline.Token());
  const std::uint64_t t2 = NowMs() - handshake_start;
  if (round_cancel->cancelled()) {
    if (stream->IsOpen()) stream->Close();
    co_return;
  }
  attempt.t2_ms = t2;
  attempt.race_ms = attempt.t1_ms + attempt.t2_ms;
  attempt.total_ms = attempt.race_ms;
  if (!handshake) {
    stream->Close();
    attempt.failure_stage = SignalingRaceStage::kHandshake;
    attempt.error = handshake_deadline.expired()
                        ? UV_ETIMEDOUT
                        : (handshake.error() != 0 ? handshake.error() : UV_EPROTO);
    co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
    co_return;
  }
  attempt.handshake_ok = true;
  outcome.stream = std::move(stream);
  outcome.handshake = std::move(*handshake);
  co_await SendOutcome(outcomes, round_cancel->Token(), std::move(outcome));
}

}  // namespace

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

SignalingRaceClient::SignalingRaceClient(Loop* loop, SignalingRacePolicy policy,
                                         SignalingRaceClientOptions options)
    : loop_(loop),
      policy_(std::move(policy)),
      options_(std::move(options)),
      breaker_(policy_.circuit_breaker_failure_threshold, policy_.circuit_breaker_window,
               policy_.circuit_breaker_half_open_after) {}

Result<std::shared_ptr<SignalingRaceClient>> SignalingRaceClient::Create(
    Loop* loop, SignalingRacePolicy policy, SignalingRaceClientOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (policy.connect_timeout.count() <= 0 || policy.handshake_timeout.count() <= 0 ||
      policy.register_timeout.count() <= 0) {
    return Error(UV_EINVAL);
  }
  if (policy.race_collect_window.count() < 0 || policy.max_race_candidates == 0) {
    return Error(UV_EINVAL);
  }
  if (policy.circuit_breaker_failure_threshold == 0 ||
      policy.circuit_breaker_window.count() <= 0 ||
      policy.circuit_breaker_half_open_after.count() <= 0) {
    return Error(UV_EINVAL);
  }
  if (policy.good_horse_consecutive_wins == 0 || policy.good_horse_sample_window == 0 ||
      !(policy.good_horse_improvement_ratio > 0.0 &&
        policy.good_horse_improvement_ratio < 1.0)) {
    return Error(UV_EINVAL);
  }
  if (!options.dialers.quic && !options.dialers.tls_tcp) {
    options.dialers = SignalingTransportDialers::Default(loop, policy);
  }
  std::shared_ptr<SignalingRaceClient> client(
      new SignalingRaceClient(loop, policy, options));
  if (client->options_.handshake) {
    client->handshake_ = client->options_.handshake;
  } else {
    const wire::HandshakeRequest templ = client->options_.handshake_request;
    client->handshake_ = [templ](const SignalingRaceCandidate& candidate, Stream& stream,
                                 CancelToken token) -> Task<Result<wire::HandshakeResponse>> {
      return DefaultHandshakeImpl(templ, candidate.transport, stream, token);
    };
  }
  client->register_ = client->options_.register_fn ? client->options_.register_fn
                                                   : DefaultRegisterHandler();
  return client;
}

SignalingRaceHandshakeFn SignalingRaceClient::DefaultHandshakeHandler() {
  return [](const SignalingRaceCandidate& candidate, Stream& stream,
            CancelToken token) -> Task<Result<wire::HandshakeResponse>> {
    return DefaultHandshakeImpl(wire::HandshakeRequest{}, candidate.transport, stream, token);
  };
}

SignalingRaceRegisterFn SignalingRaceClient::DefaultRegisterHandler() {
  return [](const SignalingRaceCandidate& candidate, Stream& stream,
            const wire::HandshakeResponse&, const wire::RegisterRequest& request,
            CancelToken token) -> Task<Result<wire::RegisterResponse>> {
    return DefaultRegisterImpl(request, candidate.transport, stream, token);
  };
}

void SignalingRaceClient::NoteCircuitFailure(const std::string& key, std::uint64_t now_ms) {
  const auto before = breaker_.StateOf(key, now_ms);
  breaker_.OnFailure(key, now_ms);
  if (before != SignalingCircuitBreaker::State::kOpen &&
      breaker_.StateOf(key, now_ms) == SignalingCircuitBreaker::State::kOpen) {
    ++stats_.circuit_opens;
  }
}

void SignalingRaceClient::RecordQuality(const std::string& key, std::uint64_t race_ms) {
  if (key.empty()) return;
  auto& series = quality_[key];
  series.samples.push_back(race_ms);
  const std::size_t max_samples = policy_.good_horse_sample_window;
  if (series.samples.size() > max_samples) {
    series.samples.erase(series.samples.begin(),
                         series.samples.begin() +
                             static_cast<std::ptrdiff_t>(series.samples.size() - max_samples));
  }
}

std::uint32_t SignalingRaceClient::SampleCount(const std::string& key) const {
  auto it = quality_.find(key);
  return it == quality_.end() ? 0u : static_cast<std::uint32_t>(it->second.samples.size());
}

std::uint64_t SignalingRaceClient::ComputeP95(const std::string& key) const {
  auto it = quality_.find(key);
  if (it == quality_.end() || it->second.samples.empty()) return 0;
  std::vector<std::uint64_t> sorted = it->second.samples;
  std::sort(sorted.begin(), sorted.end());
  const std::size_t rank =
      static_cast<std::size_t>(std::ceil(0.95 * static_cast<double>(sorted.size())));
  const std::size_t index = rank == 0 ? 0 : std::min(rank - 1, sorted.size() - 1);
  return sorted[index];
}

SignalingConnection SignalingRaceClient::MakeConnection(const SignalingRaceCandidate& candidate,
                                                        SignalingTransportKind kind,
                                                        std::shared_ptr<Stream> stream,
                                                        std::size_t attempts) const {
  SignalingConnection connection;
  connection.kind = kind;
  connection.stream = std::move(stream);
  connection.attempts = attempts;
  connection.rounds = 1;
  connection.from_cache = false;
  SignalingKeepalive::Options keepalive_options;
  keepalive_options.interval = policy_.keepalive_interval;
  keepalive_options.max_missed = policy_.keepalive_max_missed;
  auto keepalive = SignalingKeepalive::Create(loop_, connection.stream, kind, keepalive_options);
  if (keepalive) connection.keepalive = std::move(*keepalive);
  (void)candidate;
  return connection;
}

Task<Result<SignalingRaceClient::PhaseResult>> SignalingRaceClient::RunRacePhase(
    std::vector<SignalingRaceCandidate> candidates, CancelToken token) {
  PhaseResult phase;
  const std::size_t count = candidates.size();
  phase.attempts.resize(count);
  for (std::size_t i = 0; i < count; ++i) {
    phase.attempts[i].candidate_id = candidates[i].candidate_id;
    phase.attempts[i].transport = candidates[i].transport;
  }
  if (count == 0) co_return Error(UV_EINVAL);
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  auto round_cancel =
      token.valid() ? std::make_shared<CancelSource>(CancelSource::Derived(token, loop_))
                    : std::make_shared<CancelSource>(loop_);
  auto outcomes = std::make_shared<Channel<CandidateOutcome>>(count);
  std::vector<bool> launched(count, false);
  std::size_t launched_count = 0;

  for (std::size_t i = 0; i < count; ++i) {
    const auto& candidate = candidates[i];
    const std::string key = SignalingRaceCandidateKey(candidate);
    const std::uint64_t now = NowMs();
    const auto before = breaker_.StateOf(key, now);
    const bool allowed = breaker_.Allow(key, now);
    if (!allowed) {
      ++stats_.circuit_open_rejects;
      phase.attempts[i].failure_stage = SignalingRaceStage::kCircuitOpen;
      phase.attempts[i].error = UV_EAGAIN;
      phase.last_error = UV_EAGAIN;
      continue;
    }
    if (before == SignalingCircuitBreaker::State::kOpen) {
      ++stats_.circuit_half_open_probes;
    }
    launched[i] = true;
    ++launched_count;
    SignalingDialFn dial_fun = candidate.transport == SignalingTransportKind::kQuic
                                   ? options_.dialers.quic
                                   : options_.dialers.tls_tcp;
    UVPP_GO(loop_, RunRaceCandidate(loop_, i, candidate, policy_.connect_timeout,
                                    policy_.handshake_timeout, std::move(dial_fun), handshake_,
                                    round_cancel, outcomes));
  }
  if (launched_count == 0) {
    co_return Error(phase.last_error != 0 ? phase.last_error : UV_EAGAIN);
  }

  std::size_t completed = 0;
  bool have_success = false;
  std::uint64_t collect_deadline_ms = 0;
  std::vector<Success> successes;
  auto process = [&](CandidateOutcome&& outcome) {
    ++completed;
    phase.attempts[outcome.index] = outcome.attempt;
    const std::string key = SignalingRaceCandidateKey(outcome.candidate);
    const std::uint64_t now = NowMs();
    if (outcome.attempt.handshake_ok) {
      ++stats_.handshakes_ok;
      breaker_.OnSuccess(key, now);
      if (outcome.stream) {
        Success success;
        success.index = outcome.index;
        success.candidate = outcome.candidate;
        success.stream = std::move(outcome.stream);
        success.handshake = std::move(outcome.handshake);
        success.attempt = outcome.attempt;
        successes.push_back(std::move(success));
      }
      if (!have_success) {
        have_success = true;
        collect_deadline_ms =
            now + static_cast<std::uint64_t>(
                      std::max<std::int64_t>(0, policy_.race_collect_window.count()));
      }
    } else {
      if (outcome.attempt.failure_stage == SignalingRaceStage::kDial) ++stats_.dial_failures;
      if (outcome.attempt.failure_stage == SignalingRaceStage::kHandshake) {
        ++stats_.handshake_failures;
      }
      phase.last_error =
          outcome.attempt.error != 0 ? outcome.attempt.error : UV_ECONNREFUSED;
      if (outcome.attempt.error != UV_ECANCELED) NoteCircuitFailure(key, now);
      if (outcome.stream && outcome.stream->IsOpen()) outcome.stream->Close();
    }
  };

  while (true) {
    for (;;) {
      auto received = outcomes->TryRecv();
      if (!received) break;
      process(std::move(*received));
    }
    if (completed >= launched_count) break;
    if (token.cancelled()) break;
    if (have_success) {
      if (policy_.race_collect_window.count() <= 0) break;
      if (NowMs() >= collect_deadline_ms) break;
    }
    auto slept = co_await SleepFor(std::chrono::milliseconds(1), token);
    if (!slept) break;
  }
  for (;;) {
    auto received = outcomes->TryRecv();
    if (!received) break;
    process(std::move(*received));
  }
  if (token.cancelled()) {
    round_cancel->Cancel(UV_ECANCELED);
    for (auto& success : successes) {
      if (success.stream && success.stream->IsOpen()) success.stream->Close();
    }
    co_return Error(UV_ECANCELED);
  }

  round_cancel->Cancel(0);
  for (std::size_t i = 0; i < count; ++i) {
    if (!launched[i]) continue;
    auto& attempt = phase.attempts[i];
    if (!attempt.dial_ok && !attempt.handshake_ok && attempt.error == 0 &&
        attempt.failure_stage == SignalingRaceStage::kNone) {
      attempt.cancelled = true;
      attempt.error = UV_ECANCELED;
    }
  }
  if (successes.empty()) {
    co_return Error(phase.last_error != 0 ? phase.last_error : UV_ECONNREFUSED);
  }
  std::sort(successes.begin(), successes.end(), [](const Success& a, const Success& b) {
    if (a.attempt.race_ms != b.attempt.race_ms) return a.attempt.race_ms < b.attempt.race_ms;
    if (a.candidate.priority != b.candidate.priority) {
      return a.candidate.priority < b.candidate.priority;
    }
    return a.candidate.candidate_id < b.candidate.candidate_id;
  });
  phase.successes = std::move(successes);
  co_return phase;
}

Task<Result<SignalingRaceResult>> SignalingRaceClient::Connect(
    std::vector<SignalingRaceCandidate> candidates, wire::RegisterRequest register_request,
    CancelToken token) {
  ++stats_.races;
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  auto prepared = PrepareCandidates(candidates, policy_.max_race_candidates);
  if (!prepared) co_return Error(prepared.error());
  auto phase = co_await RunRacePhase(std::move(*prepared), token);
  if (!phase) co_return Error(phase.error());
  auto& result_phase = *phase;
  std::size_t failed_registers = 0;
  int last_error = UV_ECONNREFUSED;

  for (std::size_t rank = 0; rank < result_phase.successes.size(); ++rank) {
    auto& success = result_phase.successes[rank];
    if (token.cancelled()) {
      for (std::size_t i = rank; i < result_phase.successes.size(); ++i) {
        auto& remaining = result_phase.successes[i];
        if (remaining.stream && remaining.stream->IsOpen()) remaining.stream->Close();
      }
      co_return Error(UV_ECANCELED);
    }
    auto& attempt = result_phase.attempts[success.index];
    attempt.register_attempted = true;
    ++stats_.register_attempts;

    const std::uint64_t register_start = NowMs();
    Deadline register_deadline(loop_, policy_.register_timeout, token);
    auto registered = co_await register_(success.candidate, *success.stream, success.handshake,
                                        register_request, register_deadline.Token());
    const std::uint64_t t3 = NowMs() - register_start;
    attempt.t3_ms = t3;
    attempt.race_ms = attempt.t1_ms + attempt.t2_ms;
    attempt.total_ms = attempt.race_ms + t3;
    const std::string key = SignalingRaceCandidateKey(success.candidate);

    if (registered) {
      attempt.register_ok = true;
      ++stats_.register_successes;
      breaker_.OnSuccess(key, NowMs());

      SignalingRaceResult result;
      result.connection = MakeConnection(success.candidate, success.candidate.transport,
                                         success.stream, result_phase.attempts.size());
      result.candidate = success.candidate;
      result.handshake = success.handshake;
      result.registration = std::move(*registered);
      result.metrics.t1_ms = attempt.t1_ms;
      result.metrics.t2_ms = attempt.t2_ms;
      result.metrics.t3_ms = t3;
      result.metrics.race_ms = attempt.race_ms;
      result.metrics.total_ms = attempt.total_ms;
      result.attempts = result_phase.attempts;
      result.fallbacks_tried = static_cast<std::uint32_t>(failed_registers);

      for (std::size_t i = 0; i < result_phase.successes.size(); ++i) {
        if (i == rank) continue;
        auto& loser = result_phase.successes[i];
        if (loser.stream && loser.stream->IsOpen()) {
          loser.stream->Close();
          ++stats_.losing_streams_closed;
        }
      }
      RecordQuality(key, attempt.race_ms);
      champion_key_ = key;
      if (preferred_key_.empty()) preferred_key_ = key;
      consecutive_better_.clear();
      co_return result;
    }

    attempt.register_ok = false;
    attempt.failure_stage = SignalingRaceStage::kRegister;
    last_error = register_deadline.expired()
                     ? UV_ETIMEDOUT
                     : (registered.error() != 0 ? registered.error() : UV_EPROTO);
    attempt.error = last_error;
    ++stats_.register_failures;
    if (last_error != UV_ECANCELED) NoteCircuitFailure(key, NowMs());
    if (success.stream && success.stream->IsOpen()) success.stream->Close();
    ++failed_registers;
    if (last_error == UV_ECANCELED || token.cancelled()) {
      for (std::size_t i = rank + 1; i < result_phase.successes.size(); ++i) {
        auto& remaining = result_phase.successes[i];
        if (remaining.stream && remaining.stream->IsOpen()) remaining.stream->Close();
      }
      co_return Error(UV_ECANCELED);
    }
  }
  co_return Error(last_error != 0 ? last_error : UV_ECONNREFUSED);
}

Task<Result<SignalingRaceProbeResult>> SignalingRaceClient::ProbeGoodHorse(
    std::vector<SignalingRaceCandidate> candidates, CancelToken token) {
  ++stats_.good_horse_probes;
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  auto prepared = PrepareCandidates(candidates, policy_.max_race_candidates);
  if (!prepared) co_return Error(prepared.error());
  std::vector<SignalingRaceCandidate> selected = *prepared;
  auto phase = co_await RunRacePhase(selected, token);
  if (!phase) co_return Error(phase.error());
  auto& result_phase = *phase;

  SignalingRaceProbeResult result;
  result.champion_candidate_key = champion_key_;
  result.outcomes.reserve(result_phase.attempts.size());
  const std::uint64_t champion_p95 = champion_key_.empty() ? 0 : ComputeP95(champion_key_);

  for (std::size_t i = 0; i < result_phase.attempts.size(); ++i) {
    const auto& attempt = result_phase.attempts[i];
    SignalingRaceProbeOutcome outcome;
    outcome.candidate_id = attempt.candidate_id;
    outcome.transport = attempt.transport;
    outcome.t1_ms = attempt.t1_ms;
    outcome.t2_ms = attempt.t2_ms;
    outcome.race_ms = attempt.race_ms;
    outcome.handshake_ok = attempt.handshake_ok;
    outcome.error = attempt.error;
    if (attempt.handshake_ok) {
      const auto& candidate = selected[i];
      const std::string key = SignalingRaceCandidateKey(candidate);
      if (key != champion_key_) RecordQuality(key, attempt.race_ms);
      outcome.samples = SampleCount(key);
      outcome.candidate_p95_ms = ComputeP95(key);
      outcome.champion_p95_ms = champion_p95;
      if (!champion_key_.empty() && key != champion_key_ && champion_p95 > 0 &&
          static_cast<double>(outcome.candidate_p95_ms) <
              static_cast<double>(champion_p95) * policy_.good_horse_improvement_ratio) {
        ++consecutive_better_[key];
        outcome.consecutive_better = consecutive_better_[key];
        if (consecutive_better_[key] >= policy_.good_horse_consecutive_wins) {
          outcome.should_switch = true;
          preferred_key_ = key;
          ++stats_.good_horse_switches;
          consecutive_better_[key] = 0;
        }
      } else if (key != champion_key_) {
        consecutive_better_.erase(key);
      }
    }
    result.outcomes.push_back(std::move(outcome));
  }
  for (auto& success : result_phase.successes) {
    if (success.stream && success.stream->IsOpen()) {
      success.stream->Close();
      ++stats_.losing_streams_closed;
    }
  }
  result.preferred_candidate_key = preferred_key_;
  co_return result;
}

}  // namespace signaling
}  // namespace uvpp
