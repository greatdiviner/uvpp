// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_session.h>

#include "detail/kcp_bytes_internal.h"

#include <uv.h>

#include <algorithm>
#include <utility>

namespace uvpp {

// ---------------------------------------------------------------------------
// Path validator
// ---------------------------------------------------------------------------

KcpPathValidator::KcpPathValidator(KcpPathOptions options, ChallengeSender sender,
                                       KcpSeedSource seed_source)
    : options_(options), sender_(std::move(sender)), seed_source_(std::move(seed_source)) {
  if (!seed_source_) seed_source_ = DefaultKcpSeedSource();
}

void KcpPathValidator::SetCurrentPath(const Endpoint& endpoint, std::uint64_t now_ms) {
  if (endpoint == current_) return;
  old_ = current_;
  old_valid_until_ms_ = now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(
                                        0, options_.old_path_retain.count()));
  current_ = endpoint;
}

KcpPathValidator::Candidate* KcpPathValidator::FindCandidate(const Endpoint& endpoint) {
  for (auto& c : candidates_) {
    if (c.endpoint == endpoint) return &c;
  }
  return nullptr;
}
const KcpPathValidator::Candidate* KcpPathValidator::FindCandidate(
    const Endpoint& endpoint) const {
  for (const auto& c : candidates_) {
    if (c.endpoint == endpoint) return &c;
  }
  return nullptr;
}

void KcpPathValidator::RemoveExpiredLocked(std::uint64_t now_ms) {
  const auto age_ms =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.path_age.count()));
  auto it = candidates_.begin();
  while (it != candidates_.end()) {
    if (now_ms >= it->first_seen_ms && now_ms - it->first_seen_ms >= age_ms) {
      if (!it->expired_counted) {
        ++stats_.challenge_fail;
        it->expired_counted = true;
      }
      it = candidates_.erase(it);
    } else {
      ++it;
    }
  }
}

bool KcpPathValidator::IssueChallengeLocked(Candidate& candidate, std::uint64_t now_ms) {
  if (!detail::EndpointIsValidForAad(candidate.endpoint)) return false;
  if (candidate.sent_count >= options_.max_retries) return false;
  // Conservative estimate: control header 8 + path payload 16 = 24 bytes.
  constexpr std::uint64_t kChallengeBytes = kKcpControlHeaderSize + 16;
  const std::uint64_t allowed = candidate.received_bytes * options_.amplification_factor;
  if (candidate.sent_bytes + kChallengeBytes > allowed) {
    ++stats_.amplification_denied;
    return false;
  }
  std::uint64_t nonce = detail::Random64();
  if (nonce == 0) {
    // Pure fallback to the injected source (keeps tests deterministic and still
    // CSPRNG-only in production). Treat failure as no challenge, never a weak id.
    std::uint32_t lo = 0;
    std::uint32_t hi = 0;
    if (!seed_source_ || seed_source_(&lo) != 0 || seed_source_(&hi) != 0) return false;
    nonce = (static_cast<std::uint64_t>(hi) << 32) | lo;
    if (nonce == 0) nonce = 1;
  }
  candidate.nonce = nonce;
  candidate.last_sent_ms = now_ms;
  candidate.sent_count += 1;
  candidate.sent_bytes += kChallengeBytes;
  candidate.challenge_pending = true;
  ++stats_.challenge_sent;
  if (sender_) {
    std::uint8_t bytes[8];
    detail::StoreLe64(bytes, nonce);
    sender_(candidate.endpoint, std::span<const std::uint8_t>(bytes, sizeof(bytes)));
  }
  return true;
}

bool KcpPathValidator::IssueChallenge(const Endpoint& dst, std::uint64_t now_ms) {
  RemoveExpiredLocked(now_ms);
  Candidate* candidate = FindCandidate(dst);
  if (candidate == nullptr) return false;
  if (candidate->challenge_pending) {
    const auto interval = static_cast<std::uint64_t>(
        std::max<std::int64_t>(0, options_.challenge_interval.count()));
    if (now_ms >= candidate->last_sent_ms &&
        now_ms - candidate->last_sent_ms < interval) {
      return false;
    }
  }
  return IssueChallengeLocked(*candidate, now_ms);
}

bool KcpPathValidator::ObserveIncoming(const Endpoint& src, std::size_t datagram_bytes,
                                         std::uint64_t now_ms) {
  RemoveExpiredLocked(now_ms);
  if (current_.valid() && src == current_) return true;
  if (options_.old_path_retain.count() > 0 && old_.valid() && src == old_ &&
      now_ms < old_valid_until_ms_) {
    return true;
  }
  if (!detail::EndpointIsValidForAad(src)) return false;

  Candidate* candidate = FindCandidate(src);
  if (candidate == nullptr) {
    if (candidates_.size() >= options_.max_candidates) {
      auto oldest = std::min_element(
          candidates_.begin(), candidates_.end(),
          [](const Candidate& a, const Candidate& b) {
            return a.first_seen_ms < b.first_seen_ms;
          });
      if (oldest != candidates_.end()) {
        candidates_.erase(oldest);
        ++stats_.candidates_evicted;
      }
    }
    Candidate fresh;
    fresh.endpoint = src;
    fresh.first_seen_ms = now_ms;
    candidates_.push_back(fresh);
    candidate = &candidates_.back();
  }
  candidate->received_bytes += datagram_bytes;

  const auto timeout =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.challenge_timeout.count()));
  const auto interval = static_cast<std::uint64_t>(
      std::max<std::int64_t>(0, options_.challenge_interval.count()));
  if (candidate->challenge_pending && now_ms >= candidate->last_sent_ms &&
      now_ms - candidate->last_sent_ms > timeout) {
    ++stats_.challenge_timeout;
    candidate->challenge_pending = false;
    if (candidate->sent_count >= options_.max_retries) {
      ++stats_.challenge_fail;
      const std::size_t index = static_cast<std::size_t>(candidate - candidates_.data());
      candidates_.erase(candidates_.begin() + static_cast<std::ptrdiff_t>(index));
      return false;
    }
  }
  if (!candidate->challenge_pending) {
    if (candidate->sent_count == 0 ||
        (now_ms >= candidate->last_sent_ms &&
         now_ms - candidate->last_sent_ms >= std::max(interval, timeout))) {
      if (!IssueChallengeLocked(*candidate, now_ms) &&
          candidate->sent_count >= options_.max_retries) {
        // Amplification denied or no entropy; retain candidate until aged out.
      }
    }
  }
  return false;
}

bool KcpPathValidator::HandleResponse(const Endpoint& src, std::uint64_t nonce,
                                       std::uint64_t now_ms) {
  RemoveExpiredLocked(now_ms);
  Candidate* candidate = FindCandidate(src);
  if (candidate == nullptr || !candidate->challenge_pending || candidate->nonce != nonce) {
    ++stats_.forged_or_invalid_response;
    return false;
  }
  const auto timeout =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.challenge_timeout.count()));
  if (now_ms >= candidate->last_sent_ms && now_ms - candidate->last_sent_ms > timeout) {
    ++stats_.challenge_timeout;
    ++stats_.challenge_fail;
    candidates_.erase(candidates_.begin() + (candidate - candidates_.data()));
    return false;
  }
  old_ = current_;
  old_valid_until_ms_ =
      now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.old_path_retain.count()));
  current_ = src;
  candidates_.erase(candidates_.begin() + (candidate - candidates_.data()));
  ++stats_.challenge_ok;
  return true;
}

void KcpPathValidator::Sweep(std::uint64_t now_ms) {
  RemoveExpiredLocked(now_ms);
  const auto timeout =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.challenge_timeout.count()));
  for (auto it = candidates_.begin(); it != candidates_.end();) {
    if (it->challenge_pending && now_ms >= it->last_sent_ms &&
        now_ms - it->last_sent_ms > timeout) {
      ++stats_.challenge_timeout;
      it->challenge_pending = false;
      if (it->sent_count >= options_.max_retries) {
        ++stats_.challenge_fail;
        it = candidates_.erase(it);
        continue;
      }
    }
    ++it;
  }
}

KcpPathStats KcpPathValidator::stats() const {
  KcpPathStats copy = stats_;
  copy.candidates = candidates_.size();
  return copy;
}

std::optional<std::uint64_t> KcpPathValidator::pending_nonce(const Endpoint& dst) const {
  const Candidate* c = FindCandidate(dst);
  if (c == nullptr || !c->challenge_pending) return std::nullopt;
  return c->nonce;
}

// ---------------------------------------------------------------------------
// Demux
// ---------------------------------------------------------------------------

std::string KcpDemux::EndpointKey(const Endpoint& endpoint) const {
  return endpoint.ToString();
}

KcpDemux::Session* KcpDemux::Find(std::uint64_t conv) {
  auto it = sessions_.find(conv);
  return it == sessions_.end() ? nullptr : &it->second;
}
const KcpDemux::Session* KcpDemux::Find(std::uint64_t conv) const {
  auto it = sessions_.find(conv);
  return it == sessions_.end() ? nullptr : &it->second;
}

Result<void> KcpDemux::AddSession(KcpSessionOptions config) {
  if (config.conv == 0) return Error(UV_EINVAL);
  if (sessions_.find(config.conv) != sessions_.end()) return Error(UV_EEXIST);
  if (!detail::EndpointIsValidForAad(config.local)) return Error(UV_EINVAL);
  if (config.ciphertext) {
    if (config.frame.provider == nullptr) return Error(UV_EACCES);
    bool any = false;
    for (const auto& k : config.frame.keys.key) any = any || !k.empty();
    if (!any) return Error(UV_EACCES);
    config.frame.ciphertext = true;
  } else {
    config.frame.ciphertext = false;
  }

  Session session;
  session.config = config;
  session.established = false;
  auto sender = [this, conv = config.conv](const Endpoint& dst,
                                           std::span<const std::uint8_t> nonce_bytes) {
    if (nonce_bytes.size() != 8) return;
    KcpControlMessage challenge;
    challenge.cmd = kKcpCmdPathChallenge;
    challenge.conv = conv;
    challenge.nonce = detail::LoadLe64(nonce_bytes.data());
    auto encoded = EncodeKcpControl(challenge);
    if (!encoded) return;
    if (challenge_sender_) {
      challenge_sender_(dst, std::span<const std::uint8_t>(
                                 reinterpret_cast<const std::uint8_t*>(encoded->data()),
                                 encoded->size()));
    }
  };
  session.path = std::make_unique<KcpPathValidator>(config.path_options, std::move(sender));
  if (config.current_path.valid()) {
    session.path->SetCurrentPath(config.current_path);
  }
  sessions_.emplace(config.conv, std::move(session));
  return Result<void>();
}

bool KcpDemux::RemoveSession(std::uint64_t conv) { return sessions_.erase(conv) != 0; }

std::optional<KcpSessionInfo> KcpDemux::FindSession(std::uint64_t conv) const {
  const Session* s = Find(conv);
  if (s == nullptr) return std::nullopt;
  KcpSessionInfo info;
  info.conv = conv;
  info.ciphertext = s->config.ciphertext;
  info.local = s->config.local;
  info.current_path = s->path ? s->path->current_path() : s->config.current_path;
  return info;
}

std::size_t KcpDemux::SessionCount() const { return sessions_.size(); }

std::uint64_t KcpDemux::AuthFailureCount(const Endpoint& src) const {
  const auto it = auth_fail_by_source_.find(EndpointKey(src));
  return it == auth_fail_by_source_.end() ? 0 : it->second;
}

void KcpDemux::RecordPathStats(const KcpPathValidator& validator, std::uint64_t /*now_ms*/) {
  const auto s = validator.stats();
  stats_.path_challenge_ok = s.challenge_ok;
  stats_.path_challenge_fail = s.challenge_fail;
  stats_.path_amplification_denied = s.amplification_denied;
}

void KcpDemux::OnDatagram(std::span<const std::uint8_t> datagram, const Endpoint& src,
                            const Endpoint& dst, std::uint64_t now_ms) {
  ++stats_.packets_in;
  // 1. Basic length gate: a non-control frame shorter than the 29-byte v2 data
  // header is dropped immediately. Control frames are checked by their fixed
  // magic first because a minimal PING (22 bytes) is shorter than 29.
  if (datagram.size() < kKcpWireHeaderSize && !IsKcpControlFrame(datagram)) {
    ++stats_.short_packet;
    return;
  }

  // 2. Control frames are fixed-layout and never carry the 29-byte data header.
  if (IsKcpControlFrame(datagram)) {
    auto control = DecodeKcpControl(datagram);
    if (!control) {
      ++stats_.malformed;
      return;
    }
    if (control->cmd == kKcpCmdPing) {
      if (negotiation_) {
        auto pong = negotiation_(datagram, src, now_ms);
        if (pong && reply_) {
          reply_(src, std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(pong->data()), pong->size()));
        }
      }
      return;
    }
    if (control->cmd == kKcpCmdPathResponse) {
      Session* session = Find(control->conv);
      if (session == nullptr || !session->path) {
        ++stats_.conv_unknown;
        return;
      }
      if (session->config.local.valid() && dst.valid() &&
          !(session->config.local == dst)) {
        ++stats_.malformed;
        return;
      }
      const bool ok = session->path->HandleResponse(src, control->nonce, now_ms);
      if (ok) {
        session->config.current_path = src;
      }
      RecordPathStats(*session->path, now_ms);
      return;
    }
    if (control->cmd == kKcpCmdPathChallenge) {
      Session* session = Find(control->conv);
      if (session == nullptr) {
        ++stats_.conv_unknown;
        return;
      }
      if (session->config.local.valid() && dst.valid() &&
          !(session->config.local == dst)) {
        ++stats_.malformed;
        return;
      }
      // Echo a PATH_RESPONSE with the same random nonce; this is the peer's
      // reachability proof for the path it is currently validating.
      if (reply_) {
        KcpControlMessage response;
        response.cmd = kKcpCmdPathResponse;
        response.conv = control->conv;
        response.nonce = control->nonce;
        auto encoded = EncodeKcpControl(response);
        if (encoded) {
          reply_(src, std::span<const std::uint8_t>(
                          reinterpret_cast<const std::uint8_t*>(encoded->data()),
                          encoded->size()));
        }
      }
      return;
    }
    ++stats_.control_unknown;
    return;
  }

  // 3. Data frame: conv lookup. No table + non-PING is counted unknown.
  KcpWireHeader header;
  if (!DecodeKcpWireHeader(datagram, &header)) {
    ++stats_.malformed;
    return;
  }
  Session* session = Find(header.conv);
  if (session == nullptr) {
    ++stats_.conv_unknown;
    return;
  }
  if (session->config.local.valid() && dst.valid() && !(session->config.local == dst)) {
    ++stats_.malformed;
    return;
  }

  // 4. For ciphertext, AEAD verification MUST happen before any state read or
  // write: no path hint, no sequence window, no RTT, no KCP input on auth fail.
  KcpDecodedFrame decoded;
  if (session->config.ciphertext) {
    auto opened = DecodeKcpFrame(datagram, src, dst, session->config.frame);
    if (!opened) {
      ++stats_.aead_fail;
      auth_fail_by_source_[EndpointKey(src)] += 1;
      stats_.auth_fail_sources = auth_fail_by_source_.size();
      return;
    }
    decoded = std::move(*opened);
  } else {
    auto opened = DecodeKcpFrame(datagram, src, dst, session->config.frame);
    if (!opened) {
      ++stats_.malformed;
      return;
    }
    decoded = std::move(*opened);
    const bool from_new = session->config.current_path.valid() &&
                          !(src == session->config.current_path);
    if (from_new && !session->config.plain_auto_migrate) {
      ++stats_.plaintext_migration_refused;
      return;
    }
  }

  // 5. Authenticated (or explicitly plaintext-migration-enabled): now, and only
  // now, observe the path and feed KCP.
  if (decoded.ciphertext) {
    ++stats_.ciphertext_accepted;
  } else {
    ++stats_.plaintext_accepted;
  }
  if (!session->established) {
    session->established = true;
    if (established_) established_(header.conv, now_ms);
  }

  bool on_current = true;
  if (session->path) {
    on_current = session->path->ObserveIncoming(src, datagram.size(), now_ms);
    if (on_current) session->config.current_path = src;
    RecordPathStats(*session->path, now_ms);
  }
  (void)on_current;

  if (frame_input_) {
    const auto payload = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(decoded.plaintext.data()),
        decoded.plaintext.size());
    frame_input_(header.conv, header, payload);
  } else if (input_) {
    const auto payload = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(decoded.plaintext.data()),
        decoded.plaintext.size());
    input_(header.conv, payload);
  }
}

void KcpDemux::Sweep(std::uint64_t now_ms) {
  // Path validators age independently of traffic.
  for (auto& [conv, session] : sessions_) {
    (void)conv;
    if (session.path) {
      session.path->Sweep(now_ms);
      RecordPathStats(*session.path, now_ms);
    }
  }
  if (negotiator_) negotiator_->Sweep(now_ms);
}

KcpSessionStats KcpDemux::stats() const {
  KcpSessionStats copy = stats_;
  if (space_) {
    const auto hi = space_->high_stats();
    const auto lo = space_->low_stats();
    copy.conv_dup_on_alloc = hi.dup_on_alloc + lo.dup_on_alloc;
    copy.conv_reseed = hi.reseed + lo.reseed;
    copy.csprng_fail += hi.csprng_fail + lo.csprng_fail;
  }
  if (negotiator_) {
    const auto ns = negotiator_->stats();
    copy.ping_rate_limited = ns.ping_rate_limited;
    copy.half_open_timeout = ns.half_open_timeout;
    copy.csprng_fail += ns.csprng_fail;
  }
  return copy;
}

}  // namespace uvpp
