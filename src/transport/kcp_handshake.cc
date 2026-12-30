// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_handshake.h>

#include "detail/kcp_bytes_internal.h"

#include <uv.h>

#include <algorithm>
#include <utility>

namespace uvpp {

// ---------------------------------------------------------------------------
// Control frames + negotiator
// ---------------------------------------------------------------------------

Result<std::string> EncodeKcpControl(const KcpControlMessage& message) {
  std::string payload;
  if (message.cmd == kKcpCmdPing || message.cmd == kKcpCmdPong) {
    if (message.public_key.size() > kKcpControlMaxPayload) return Error(UV_E2BIG);
    payload.reserve(14 + message.public_key.size());
    detail::AppendLe32(&payload, message.half_conv);
    std::uint8_t nonce[8];
    detail::StoreLe64(nonce, message.nonce);
    payload.append(reinterpret_cast<const char*>(nonce), sizeof(nonce));
    detail::AppendLe16(&payload, static_cast<std::uint16_t>(message.public_key.size()));
    payload.append(message.public_key);
  } else if (message.cmd == kKcpCmdConfirm) {
    if (8 + message.data.size() > kKcpControlMaxPayload) return Error(UV_E2BIG);
    payload.reserve(8 + message.data.size());
    std::uint8_t conv[8];
    detail::StoreLe64(conv, message.conv);
    payload.append(reinterpret_cast<const char*>(conv), sizeof(conv));
    payload.append(message.data);
  } else if (message.cmd == kKcpCmdPathChallenge || message.cmd == kKcpCmdPathResponse) {
    payload.resize(16);
    auto* p = reinterpret_cast<std::uint8_t*>(payload.data());
    detail::StoreLe64(p, message.conv);
    detail::StoreLe64(p + 8, message.nonce);
  } else {
    return Error(UV_EINVAL);
  }

  if (payload.size() > kKcpControlMaxPayload) return Error(UV_E2BIG);
  std::string out(kKcpControlHeaderSize + payload.size(), '\0');
  auto* p = reinterpret_cast<std::uint8_t*>(out.data());
  std::memcpy(p, kKcpControlMagic, sizeof(kKcpControlMagic));
  p[4] = kKcpControlVersion;
  p[5] = message.cmd;
  util::codec::store_u16_le(p + 6, static_cast<std::uint16_t>(payload.size()));
  if (!payload.empty()) {
    std::memcpy(out.data() + kKcpControlHeaderSize, payload.data(), payload.size());
  }
  return out;
}

Result<KcpControlMessage> DecodeKcpControl(std::span<const std::uint8_t> frame) {
  if (frame.size() < kKcpControlHeaderSize || !IsKcpControlFrame(frame)) {
    return Error(UV_EPROTO);
  }
  const std::uint8_t* p = frame.data();
  if (p[4] != kKcpControlVersion) return Error(UV_EPROTO);
  const std::uint16_t len = util::codec::load_u16_le(p + 6);
  if (len > kKcpControlMaxPayload || frame.size() != kKcpControlHeaderSize + len) {
    return Error(UV_EPROTO);
  }
  const std::span<const std::uint8_t> payload = frame.subspan(kKcpControlHeaderSize, len);
  KcpControlMessage message;
  message.cmd = p[5];

  if (message.cmd == kKcpCmdPing || message.cmd == kKcpCmdPong) {
    if (payload.size() < 14) return Error(UV_EPROTO);
    message.half_conv = util::codec::load_u32_le(payload.data());
    message.nonce = detail::LoadLe64(payload.data() + 4);
    const std::uint16_t key_len = util::codec::load_u16_le(payload.data() + 12);
    if (payload.size() != static_cast<std::size_t>(14) + key_len) return Error(UV_EPROTO);
    message.public_key.assign(reinterpret_cast<const char*>(payload.data() + 14), key_len);
    return message;
  }
  if (message.cmd == kKcpCmdConfirm) {
    if (payload.size() < 8) return Error(UV_EPROTO);
    message.conv = detail::LoadLe64(payload.data());
    message.data.assign(reinterpret_cast<const char*>(payload.data() + 8), payload.size() - 8);
    return message;
  }
  if (message.cmd == kKcpCmdPathChallenge || message.cmd == kKcpCmdPathResponse) {
    if (payload.size() != 16) return Error(UV_EPROTO);
    message.conv = detail::LoadLe64(payload.data());
    message.nonce = detail::LoadLe64(payload.data() + 8);
    return message;
  }
  // Unknown command: structurally valid control frame, classified by the demux
  // as control_unknown and dropped (never parsed as a data conv lookup).
  return message;
}

Result<std::shared_ptr<KcpNegotiator>> KcpNegotiator::Create(
    KcpNegotiatorOptions options, KcpSeedSource seed_source) {
  auto space = KcpConvSpace::Create(std::move(seed_source));
  if (!space) return Error(space.error());
  return std::shared_ptr<KcpNegotiator>(
      new KcpNegotiator(std::move(options), std::move(*space)));
}

KcpNegotiator::KcpNegotiator(KcpNegotiatorOptions options,
                                 std::shared_ptr<KcpConvSpace> space)
    : options_(std::move(options)), space_(std::move(space)) {}

void KcpNegotiator::SweepLocked(std::uint64_t now_ms) {
  const auto ttl = static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.idempotency_ttl.count()));
  for (auto it = idempotency_.begin(); it != idempotency_.end();) {
    if (now_ms >= it->second.created_ms && now_ms - it->second.created_ms > ttl) {
      it = idempotency_.erase(it);
    } else {
      ++it;
    }
  }
  const auto timeout =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.half_open_timeout.count()));
  for (auto it = half_open_.begin(); it != half_open_.end();) {
    if (now_ms >= it->second.created_ms && now_ms - it->second.created_ms >= timeout) {
      space_->ReleaseLow(it->second.conv_lo);
      ++stats_.half_open_timeout;
      it = half_open_.erase(it);
    } else {
      ++it;
    }
  }
  // Keep the per-source rate table bounded without changing the 5 s semantics.
  const auto rate_limit =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.ping_rate_limit.count()));
  for (auto it = rate_.begin(); it != rate_.end();) {
    if (now_ms >= it->second.last_ms && now_ms - it->second.last_ms > rate_limit * 4 + 60000) {
      it = rate_.erase(it);
    } else {
      ++it;
    }
  }
}

std::optional<std::string> KcpNegotiator::HandlePing(std::span<const std::uint8_t> frame,
                                                       const Endpoint& src, std::uint64_t now_ms) {
  auto decoded = DecodeKcpControl(frame);
  if (!decoded || decoded->cmd != kKcpCmdPing ||
      decoded->public_key.size() > options_.max_public_key_size) {
    ++stats_.malformed;
    return std::nullopt;
  }

  SweepLocked(now_ms);
  PendingKey key{decoded->half_conv, decoded->nonce, 0, 0};
  const bool known = idempotency_.find(key) != idempotency_.end();
  if (!known && idempotency_.size() >= options_.max_pending_pings) {
    ++stats_.ping_queue_overflow;
    return std::nullopt;  // silent drop
  }

  const std::string source_key = src.ToString();
  const auto rate_limit =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options_.ping_rate_limit.count()));
  auto rate_it = rate_.find(source_key);
  if (rate_it != rate_.end() && rate_it->second.seen &&
      !(now_ms >= rate_it->second.last_ms &&
        now_ms - rate_it->second.last_ms >= rate_limit)) {
    ++stats_.ping_rate_limited;
    return std::nullopt;
  }

  std::uint32_t conv_lo = 0;
  if (known) {
    conv_lo = idempotency_[key].conv_lo;
    ++stats_.idempotent_hits;
  } else {
    auto allocated = space_->AllocateLow();
    if (!allocated) {
      ++stats_.csprng_fail;
      return std::nullopt;  // fail closed: no allocation, no reply
    }
    conv_lo = *allocated;
    idempotency_[key] = PendingKey{decoded->half_conv, decoded->nonce, conv_lo, now_ms};
    half_open_[static_cast<std::uint64_t>(decoded->half_conv) << 32 | conv_lo] =
        HalfOpen{decoded->half_conv, conv_lo, now_ms};
    ++stats_.half_open_created;
  }

  // Only an accepted PING refreshes the per-source token bucket.
  auto& record = rate_[source_key];
  record.last_ms = now_ms;
  record.seen = true;
  ++stats_.pings_accepted;

  KcpControlMessage pong;
  pong.cmd = kKcpCmdPong;
  pong.half_conv = conv_lo;
  pong.nonce = decoded->nonce;
  pong.public_key = options_.local_public_key;
  auto encoded = EncodeKcpControl(pong);
  if (!encoded) return std::nullopt;
  return *encoded;
}

bool KcpNegotiator::MarkEstablished(std::uint64_t conv, std::uint64_t now_ms) {
  SweepLocked(now_ms);
  const auto it = half_open_.find(conv);
  if (it == half_open_.end()) return false;
  half_open_.erase(it);
  ++stats_.half_open_established;
  return true;
}

void KcpNegotiator::Sweep(std::uint64_t now_ms) {
  SweepLocked(now_ms);
}

std::size_t KcpNegotiator::ActiveHalfOpen() const { return half_open_.size(); }
std::size_t KcpNegotiator::PendingKeys() const { return idempotency_.size(); }

KcpNegotiatorStats KcpNegotiator::stats() const {
  KcpNegotiatorStats copy = stats_;
  const auto low = space_->low_stats();
  copy.conv_dup_on_alloc = low.dup_on_alloc;
  copy.conv_reseed = low.reseed;
  copy.csprng_fail += low.csprng_fail;
  copy.active_half_open = half_open_.size();
  copy.pending_keys = idempotency_.size();
  return copy;
}

}  // namespace uvpp
