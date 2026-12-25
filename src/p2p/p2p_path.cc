// uvpp - P2P path probing: binder, concurrent ping/pong, PMTU ladder, PathSet.
//
// Design: docs/PLAN-P2P-UNIFIED-NEGOTIATION.md §2.3 / §9 / §10 (v4.07).

#include "uvpp/p2p/p2p_path.h"

#include "uvpp/core/clock.h"
#include "uvpp/platform/random.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace uvpp {
namespace p2p {

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

namespace {

constexpr std::uint16_t kBinderReplyFlags = kUvnpFlagResponse;
constexpr std::uint16_t kBinderOutgoingMask = kUvnpFlagNomination | kUvnpFlagRelay;
constexpr std::uint16_t kProbeOutgoingMask =
    kUvnpFlagNomination | kUvnpFlagRelay | kUvnpFlagTrickle;
constexpr std::size_t kProbeMaxPayload =
    kUvnpMaxProbeBytes - kUvnpHeaderBytes - kUvnpProbeFixedBytes - kUvnpProbeMacBytes;

std::uint64_t RandomNonZero() noexcept {
  std::uint64_t v = 0;
  for (int i = 0; i < 4; ++i) {
    if (RandomUInt64(&v) == 0 && v != 0) return v;
  }
  if (v == 0) v = MonotonicNanos() ^ 0x9E3779B97F4A7C15ull;
  return v == 0 ? 1 : v;
}

std::uint32_t NowMs32() noexcept {
  return static_cast<std::uint32_t>(MonotonicNanos() / 1'000'000ull);
}

/// Encodes a probe with a k_path MAC over the packet bytes that precede the
/// trailing 16-byte tag (header flags already include kUvnpFlagAuthenticated).
Result<std::string> SignProbePacket(const PathProbeAuth& auth, UvnpProbeMessage probe) {
  if (!auth.sign) return Error(UV_EINVAL);
  probe.flags = static_cast<std::uint16_t>(probe.flags & ~kUvnpFlagAuthenticated);
  UvnpProbeMessage layout = probe;
  layout.flags = static_cast<std::uint16_t>(layout.flags | kUvnpFlagAuthenticated);
  const std::array<std::uint8_t, kUvnpProbeMacBytes> zeros{};
  auto template_packet = EncodeUvnpProbe(layout, zeros);
  if (!template_packet) return Error(template_packet.error());
  if (template_packet->size() <= kUvnpProbeMacBytes) return Error(UV_EINVAL);
  const auto mac_input = std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(template_packet->data()),
      template_packet->size() - kUvnpProbeMacBytes);
  auto mac = auth.sign(mac_input);
  if (!mac) return Error(mac.error());
  return EncodeUvnpProbe(probe,
                         std::span<const std::uint8_t>(mac->data(), kUvnpProbeMacBytes));
}

void EmitProbeEvent(const PathProbeOptions& options, P2pObservedEventType type, bool success,
                    std::uint64_t duration_us = 0, int status = 0) {
  if (!options.observer) return;
  P2pObservedEvent event;
  event.type = type;
  event.success = success;
  event.duration_us = duration_us;
  event.status = status;
  EmitP2pEvent(options.observer, event);
}

std::uint32_t PairPathId(const CandidatePair& pair) noexcept {
  if (pair.path_id != 0) return pair.path_id;
  return MakeP2pPathId(pair.local_candidate_id, pair.remote_candidate_id);
}

}  // namespace

// --- PathSet ---------------------------------------------------------------

PathSet::PathSet() : pair_cooldown_(std::chrono::seconds(30)) {}

PathSet::PathSet(std::chrono::milliseconds pair_cooldown) : pair_cooldown_(pair_cooldown) {}

bool PathSet::Better(const PathEntry& a, const PathEntry& b) noexcept {
  if (a.relay != b.relay) return !a.relay;
  if (a.direct_public != b.direct_public) return a.direct_public;
  if (a.rtt_ms != b.rtt_ms) return a.rtt_ms < b.rtt_ms;
  if (a.loss_rate != b.loss_rate) return a.loss_rate < b.loss_rate;
  if (a.priority != b.priority) return a.priority > b.priority;
  return a.pair.path_id < b.pair.path_id;
}

void PathSet::UpsertCandidate(const CandidatePair& pair_in, std::uint64_t now_ms) {
  CandidatePair pair = pair_in;
  pair.path_id = PairPathId(pair);
  auto it = std::find_if(entries_.begin(), entries_.end(), [&](const PathEntry& e) {
    return e.pair.path_id == pair.path_id;
  });
  if (it != entries_.end()) {
    it->pair = pair;
    it->relay = pair.relay;
    it->direct_public = pair.direct_public;
    it->priority = pair.priority;
    return;
  }
  PathEntry entry;
  entry.pair = pair;
  entry.relay = pair.relay;
  entry.direct_public = pair.direct_public;
  entry.priority = pair.priority;
  entry.updated_ms = now_ms;
  entries_.push_back(std::move(entry));
}

Result<void> PathSet::RecordProbe(const PathProbeResult& result_in, std::uint64_t now_ms) {
  PathProbeResult result = result_in;
  result.pair.path_id = PairPathId(result.pair);
  if (result.pair.path_id == 0 || !result.pair.remote.valid()) return Error(UV_EINVAL);
  auto it = std::find_if(entries_.begin(), entries_.end(), [&](const PathEntry& e) {
    return e.pair.path_id == result.pair.path_id;
  });
  const bool has_candidate_ids =
      result.pair.local_candidate_id != 0 || result.pair.remote_candidate_id != 0;
  if (it == entries_.end()) {
    PathEntry entry;
    entry.pair = result.pair;
    entries_.push_back(std::move(entry));
    it = entries_.end() - 1;
  } else if (has_candidate_ids) {
    it->pair = result.pair;
  } else {
    // Partial result (e.g. a metrics-only update): keep candidate attributes
    // registered by UpsertCandidate and only refresh identity/endpoint.
    it->pair.path_id = result.pair.path_id;
    if (result.pair.remote.valid()) it->pair.remote = result.pair.remote;
  }
  it->reachable = result.reachable;
  it->rtt_ms = result.rtt_ms;
  it->attempts = result.attempts;
  it->relay = it->pair.relay;
  it->direct_public = it->pair.direct_public;
  it->priority = it->pair.priority;
  it->loss_rate = result.attempts > 0
                      ? static_cast<double>(result.attempts - (result.reachable ? 1u : 0u)) /
                            static_cast<double>(result.attempts)
                      : 0.0;
  it->status = result.status;
  it->observed_from = result.observed_from;
  it->updated_ms = now_ms;
  if (result.reachable) {
    it->cooldown_until_ms = 0;
  } else {
    it->cooldown_until_ms =
        now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(0, pair_cooldown_.count()));
  }
  return Result<void>{};
}

void PathSet::MarkFailed(std::uint32_t path_id, std::uint64_t now_ms) {
  auto it = std::find_if(entries_.begin(), entries_.end(), [&](const PathEntry& e) {
    return e.pair.path_id == path_id;
  });
  if (it == entries_.end()) {
    PathEntry entry;
    entry.pair.path_id = path_id;
    entry.updated_ms = now_ms;
    entry.cooldown_until_ms =
        now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(0, pair_cooldown_.count()));
    entries_.push_back(std::move(entry));
    return;
  }
  it->reachable = false;
  it->updated_ms = now_ms;
  it->cooldown_until_ms =
      now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(0, pair_cooldown_.count()));
}

bool PathSet::InCooldown(std::uint32_t path_id, std::uint64_t now_ms) const {
  const PathEntry* entry = Find(path_id);
  return entry != nullptr && entry->cooldown_until_ms > now_ms;
}

const PathEntry* PathSet::Find(std::uint32_t path_id) const {
  for (const auto& e : entries_) {
    if (e.pair.path_id == path_id) return &e;
  }
  return nullptr;
}

std::vector<const PathEntry*> PathSet::Ranked() const {
  std::vector<const PathEntry*> out;
  out.reserve(entries_.size());
  for (const auto& e : entries_) {
    if (e.reachable && e.cooldown_until_ms == 0) out.push_back(&e);
  }
  std::sort(out.begin(), out.end(),
            [](const PathEntry* a, const PathEntry* b) { return Better(*a, *b); });
  return out;
}

const PathEntry* PathSet::Best() const {
  const PathEntry* best = nullptr;
  for (const auto& e : entries_) {
    if (!e.reachable || e.cooldown_until_ms != 0) continue;
    if (best == nullptr || Better(e, *best)) best = &e;
  }
  return best;
}

// --- PathProbe -------------------------------------------------------------

PathProbe::PathProbe(Loop* loop, std::shared_ptr<UdpMainSocket> socket,
                     std::uint64_t session_id, PathProbeOptions options)
    : loop_(loop),
      socket_(std::move(socket)),
      session_id_(session_id),
      options_(std::move(options)) {}

PathProbe::~PathProbe() {
  if (socket_) {
    socket_->SetSink(UvnpMsgType::kBinder, {});
    socket_->SetSink(UvnpMsgType::kProbePing, {});
  }
}

Result<std::shared_ptr<PathProbe>> PathProbe::Create(Loop* loop,
                                                     std::shared_ptr<UdpMainSocket> socket,
                                                     std::uint64_t session_id,
                                                     PathProbeOptions options) {
  if (loop == nullptr || !socket || !socket->bound() || socket->loop() != loop) {
    return Error(UV_EINVAL);
  }
  if (session_id == 0 || !options.auth.valid()) return Error(UV_EINVAL);
  if (options.retry_interval.count() <= 0 || options.check_timeout.count() <= 0 ||
      options.max_attempts == 0 || options.max_attempts > 16 || options.max_pairs == 0 ||
      options.max_pairs > 256 || options.probe_payload_bytes > kProbeMaxPayload) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<PathProbe> probe(
      new PathProbe(loop, std::move(socket), session_id, std::move(options)));
  // Capture raw |this|: the destructor clears these sinks.  Probes keep a
  // shared_ptr to this object alive through RunPairProbe.
  auto sock = probe->socket_;
  sock->SetSink(UvnpMsgType::kBinder,
                [raw = probe.get()](const Endpoint& from, std::span<const std::uint8_t> packet) {
                  raw->OnBinder(from, packet);
                });
  sock->SetSink(UvnpMsgType::kProbePing,
                [raw = probe.get()](const Endpoint& from, std::span<const std::uint8_t> packet) {
                  raw->OnProbe(from, packet);
                });
  return probe;
}

std::uint64_t PathProbe::NextTxid() {
  for (int i = 0; i < 8; ++i) {
    const std::uint64_t v = RandomNonZero();
    if (waiters_.find(v) == waiters_.end()) return v;
  }
  std::uint64_t v = 0;
  do {
    v = (++txid_counter_) ^ RandomNonZero();
  } while (v == 0 || waiters_.find(v) != waiters_.end());
  return v;
}

std::uint64_t PathProbe::NextChallenge() { return RandomNonZero(); }

int PathProbe::SendBinder(const Endpoint& remote, std::uint64_t txid, std::uint64_t challenge,
                          std::uint16_t flags, std::uint32_t priority) {
  if (!socket_ || !remote.valid()) return UV_EINVAL;
  UvnpBinderMessage binder;
  binder.session_id = session_id_;
  binder.flags = static_cast<std::uint16_t>(flags & kBinderOutgoingMask);
  binder.txid = txid != 0 ? txid : RandomNonZero();
  binder.challenge = challenge != 0 ? challenge : RandomNonZero();
  binder.priority = priority;
  binder.nonce = static_cast<std::uint32_t>(RandomNonZero() & 0xFFFFFFFFu);
  auto encoded = EncodeUvnpBinder(binder);
  if (!encoded) return encoded.error();
  const int rc = socket_->SendPacket(remote, *encoded);
  if (rc < 0) return rc;
  ++stats_.binders_sent;
  EmitProbeEvent(options_, P2pObservedEventType::kBinderTx, true);
  return 0;
}

Task<Result<PathProbeResult>> PathProbe::ProbeOne(const CandidatePair& pair_in,
                                                  std::size_t payload_bytes,
                                                  std::uint32_t attempts, CancelToken token) {
  CandidatePair pair = pair_in;
  pair.path_id = PairPathId(pair);
  PathProbeResult result;
  result.pair = pair;
  result.payload_bytes = payload_bytes;
  if (payload_bytes > kProbeMaxPayload) co_return Error(UV_E2BIG);
  if (!socket_ || !pair.remote.valid() || pair.path_id == 0) co_return Error(UV_EINVAL);
  if ((token.valid() && token.cancelled()) || attempts == 0 || attempts > 16) {
    result.status = token.cancelled() ? UV_ECANCELED : UV_EINVAL;
    co_return result;
  }

  const std::uint64_t txid = NextTxid();
  const std::uint64_t challenge = NextChallenge();
  auto channel = std::make_shared<Channel<Reply>>(1);
  waiters_.emplace(txid, Waiter{channel, challenge});
  UVPP_DEFER(waiters_.erase(txid));

  const std::uint16_t base_flags =
      options_.nomination ? static_cast<std::uint16_t>(kUvnpFlagNomination) : 0;
  (void)SendBinder(pair.remote, txid, challenge,
                   static_cast<std::uint16_t>(base_flags & kBinderOutgoingMask), pair.priority);

  std::uint32_t attempt = 0;
  for (; attempt < attempts; ++attempt) {
    if (token.valid() && token.cancelled()) {
      result.attempts = attempt;
      result.status = UV_ECANCELED;
      co_return result;
    }
    UvnpProbeMessage probe;
    probe.session_id = session_id_;
    probe.flags = base_flags;
    probe.path_id = pair.path_id;
    probe.txid = txid;
    probe.challenge = challenge;
    probe.priority = pair.priority;
    probe.ttl_ms = static_cast<std::uint32_t>(std::max<std::int64_t>(1, options_.check_timeout.count()));
    probe.seq = attempt;
    probe.sent_ms = NowMs32();
    probe.payload.assign(payload_bytes, '\0');
    auto packet = SignProbePacket(options_.auth, probe);
    if (!packet) {
      result.attempts = attempt;
      result.status = packet.error();
      co_return result;
    }
    const std::uint64_t sent_ns = MonotonicNanos();
    const int rc = socket_->SendPacket(pair.remote, *packet);
    if (rc < 0) {
      result.attempts = attempt + 1;
      result.status = rc;
      EmitProbeEvent(options_, P2pObservedEventType::kPathProbeFailed, false, 0, rc);
      EmitProbeEvent(options_, P2pObservedEventType::kPunchResult, false, 0, rc);
      co_return result;
    }
    ++stats_.probes_sent;
    EmitProbeEvent(options_, P2pObservedEventType::kPathProbeSent, true);

    std::unique_ptr<Deadline> deadline;
    if (token.valid()) {
      deadline = std::make_unique<Deadline>(loop_, options_.retry_interval, token);
    } else {
      deadline = std::make_unique<Deadline>(loop_, options_.retry_interval);
    }
    auto reply = co_await channel->Recv(deadline->Token());
    if (reply) {
      const std::uint64_t now_ns = MonotonicNanos();
      result.reachable = true;
      result.rtt_ms = static_cast<double>(now_ns >= sent_ns ? now_ns - sent_ns : 0) / 1.0e6;
      result.attempts = attempt + 1;
      result.seq = attempt;
      result.observed_from = reply->from;
      result.status = 0;
      const std::uint64_t rtt_us = static_cast<std::uint64_t>(result.rtt_ms * 1000.0);
      EmitProbeEvent(options_, P2pObservedEventType::kPathProbeReceived, true, rtt_us);
      EmitProbeEvent(options_, P2pObservedEventType::kPunchResult, true, rtt_us);
      co_return result;
    }
    if (IsError(reply, UV_ECANCELED) && token.valid() && token.cancelled()) {
      result.attempts = attempt + 1;
      result.status = UV_ECANCELED;
      co_return result;
    }
    // Per-attempt timeout (Deadline cancellation) -> retry / final timeout.
    if (!IsError(reply, UV_ECANCELED)) {
      result.attempts = attempt + 1;
      result.status = reply.error();
      co_return result;
    }
    if (deadline->expired() && token.valid() && token.cancelled()) {
      result.attempts = attempt + 1;
      result.status = UV_ECANCELED;
      co_return result;
    }
  }
  result.attempts = attempts;
  result.status = UV_ETIMEDOUT;
  EmitProbeEvent(options_, P2pObservedEventType::kPathProbeTimeout, false, 0, UV_ETIMEDOUT);
  EmitProbeEvent(options_, P2pObservedEventType::kPunchResult, false, 0, UV_ETIMEDOUT);
  co_return result;
}

Task<Result<PathProbeResult>> PathProbe::ProbePair(const CandidatePair& pair, CancelToken token) {
  co_return co_await ProbeOne(pair, options_.probe_payload_bytes, options_.max_attempts, token);
}

Task<Result<PathProbeResult>> PathProbe::ProbePmtu(const CandidatePair& pair,
                                                   const std::vector<std::size_t>& steps,
                                                   CancelToken token) {
  // Ladder entries are total probe packet sizes (conservative 1200-byte
  // baseline); each is converted to opaque payload padding after the 76-byte
  // fixed overhead (20 header + 40 body + 16 MAC).
  constexpr std::size_t kProbeOverhead =
      kUvnpHeaderBytes + kUvnpProbeFixedBytes + kUvnpProbeMacBytes;
  std::vector<std::size_t> ladder = steps.empty()
                                        ? std::vector<std::size_t>{1200, 1024, 512}
                                        : steps;
  if (ladder.empty()) co_return Error(UV_EINVAL);
  int last_status = UV_ETIMEDOUT;
  for (std::size_t total : ladder) {
    if (total > kUvnpMaxProbeBytes) co_return Error(UV_E2BIG);
    if (total < kProbeOverhead) co_return Error(UV_EINVAL);
    auto result = co_await ProbeOne(pair, total - kProbeOverhead, 1, token);
    if (!result) co_return Error(result.error());
    if (result->status == UV_ECANCELED) co_return Error(UV_ECANCELED);
    if (result->reachable) co_return result;
    last_status = result->status != 0 ? result->status : UV_ETIMEDOUT;
    EmitProbeEvent(options_, P2pObservedEventType::kPathProbePmtuFallback, false, 0,
                   last_status);
  }
  co_return Error(last_status);
}

namespace {

struct ProbeRunState {
  std::vector<PathProbeResult> results;
};

Task<void> RunPairProbe(std::shared_ptr<PathProbe> self, CandidatePair pair, CancelToken token,
                        std::shared_ptr<ProbeRunState> state) {
  auto result = co_await self->ProbePair(pair, token);
  PathProbeResult value;
  if (result) {
    value = std::move(*result);
  } else {
    value.pair = pair;
    value.pair.path_id = PairPathId(value.pair);
    value.reachable = false;
    value.status = result.error();
  }
  state->results.push_back(std::move(value));
  co_return;
}

}  // namespace

Task<Result<PathSet>> PathProbe::Probe(const std::vector<CandidatePair>& pairs,
                                       CancelToken token) {
  if (pairs.empty()) co_return Error(UV_EINVAL);
  if (pairs.size() > options_.max_pairs) co_return Error(UV_E2BIG);
  if (token.valid() && token.cancelled()) co_return Error(UV_ECANCELED);

  std::vector<CandidatePair> unique;
  unique.reserve(pairs.size());
  for (std::size_t i = 0; i < pairs.size(); ++i) {
    CandidatePair pair = pairs[i];
    if (!pair.remote.valid()) co_return Error(UV_EINVAL);
    pair.path_id = PairPathId(pair);
    if (pair.path_id == 0) pair.path_id = static_cast<std::uint32_t>(i) + 1;
    const bool duplicate = std::any_of(unique.begin(), unique.end(), [&](const CandidatePair& p) {
      return p.path_id == pair.path_id;
    });
    if (!duplicate) unique.push_back(std::move(pair));
  }

  std::shared_ptr<Deadline> deadline;
  if (token.valid()) {
    deadline = std::make_shared<Deadline>(loop_, options_.check_timeout, token);
  } else {
    deadline = std::make_shared<Deadline>(loop_, options_.check_timeout);
  }
  auto state = std::make_shared<ProbeRunState>();
  std::vector<JoinHandle> handles;
  handles.reserve(unique.size());
  for (const auto& pair : unique) {
    handles.push_back(Spawn(loop_, RunPairProbe(shared_from_this(), pair, deadline->Token(), state)));
  }
  auto all = co_await WhenAll(std::move(handles));
  if (!all) co_return Error(all.error());
  if (token.valid() && token.cancelled()) co_return Error(UV_ECANCELED);

  PathSet set(options_.pair_cooldown);
  const std::uint64_t now_ms = MonotonicNanos() / 1'000'000ull;
  for (const auto& pair : unique) set.UpsertCandidate(pair, now_ms);
  for (const auto& result : state->results) {
    auto recorded = set.RecordProbe(result, now_ms);
    if (!recorded) co_return Error(recorded.error());
  }
  co_return set;
}

void PathProbe::OnBinder(const Endpoint& from, std::span<const std::uint8_t> packet) {
  auto binder = DecodeUvnpBinder(packet);
  if (!binder) {
    ++stats_.malformed;
    return;
  }
  if (binder->session_id != session_id_) return;
  ++stats_.binders_received;
  EmitProbeEvent(options_, P2pObservedEventType::kBinderRx, true);
  if ((binder->flags & kBinderReplyFlags) != 0) return;
  if (!socket_) return;
  UvnpBinderMessage reply = *binder;
  reply.flags = static_cast<std::uint16_t>(
      (binder->flags & kBinderOutgoingMask) | kBinderReplyFlags);
  auto encoded = EncodeUvnpBinder(reply);
  if (!encoded) return;
  if (socket_->SendPacket(from, *encoded) >= 0) {
    ++stats_.binders_sent;
    EmitProbeEvent(options_, P2pObservedEventType::kBinderTx, true);
  }
}

void PathProbe::OnProbe(const Endpoint& from, std::span<const std::uint8_t> packet) {
  auto probe = DecodeUvnpProbe(packet);
  if (!probe) {
    ++stats_.malformed;
    return;
  }
  if (probe->session_id != session_id_) return;
  if (!probe->has_mac) {
    ++stats_.auth_failures;
    return;
  }
  auto mac_input = UvnpProbeMacInput(packet);
  if (!mac_input) {
    ++stats_.malformed;
    return;
  }
  if (!options_.auth.verify(*mac_input, probe->mac)) {
    ++stats_.auth_failures;
    return;
  }
  if ((probe->flags & kUvnpFlagResponse) != 0) {
    ++stats_.pongs_received;
    auto it = waiters_.find(probe->txid);
    if (it == waiters_.end() || it->second.challenge != probe->challenge) return;
    Reply reply;
    reply.from = from;
    reply.payload_bytes = probe->payload.size();
    (void)it->second.channel->TrySend(reply);
    return;
  }
  ++stats_.probes_received;
  if (!socket_) return;
  // Anti-amplification: Pong echoes exactly the Ping payload, so its size is
  // never larger than Ping + 64 bytes (in fact it is equal).
  UvnpProbeMessage pong = *probe;
  pong.flags = static_cast<std::uint16_t>((probe->flags & kProbeOutgoingMask) |
                                          kUvnpFlagResponse);
  pong.sent_ms = NowMs32();
  auto encoded = SignProbePacket(options_.auth, pong);
  if (!encoded) return;
  if (socket_->SendPacket(from, *encoded) >= 0) ++stats_.pongs_sent;
}

#endif  // UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp
