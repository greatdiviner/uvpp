// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/kcp_conv.h>

#include <uvpp/error.h>
#include <uvpp/random.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace uvpp {
namespace {

constexpr std::uint8_t kControlMagic[4] = {0x55, 0x56, 0x4B, 0x43};  // "UVKC"
constexpr std::uint8_t kControlVersion = 1;
constexpr std::size_t kBaseHeader = 24;
constexpr std::size_t kMaxField = 4096;
constexpr std::size_t kMaxDatagram = 16384;

std::uint16_t LoadLe16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0]) | static_cast<std::uint16_t>(p[1] << 8);
}
std::uint32_t LoadLe32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t LoadLe64(const std::uint8_t* p) {
  std::uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
  return v;
}
void AppendLe16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}
void AppendLe32(std::string* out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void AppendLe64(std::string* out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

bool ReadField(std::span<const std::uint8_t> bytes, std::size_t* offset, std::string* out) {
  if (*offset + 2 > bytes.size()) return false;
  const std::size_t size = LoadLe16(bytes.data() + *offset);
  *offset += 2;
  if (size > kMaxField || *offset + size > bytes.size()) return false;
  out->assign(reinterpret_cast<const char*>(bytes.data() + *offset), size);
  *offset += size;
  return true;
}


}  // namespace

// ---------------------------------------------------------------------------
// KcpSessionRegistry
// ---------------------------------------------------------------------------

Result<std::shared_ptr<KcpSessionRegistry>> KcpSessionRegistry::Create() {
  return std::shared_ptr<KcpSessionRegistry>(new KcpSessionRegistry());
}

std::size_t KcpSessionRegistry::SweepExpiredLocked(std::uint64_t now_ms, std::uint64_t timeout_ms) {
  if (timeout_ms == 0) return 0;
  std::size_t removed = 0;
  for (auto it = pending_conv_.begin(); it != pending_conv_.end();) {
    if (now_ms >= it->second.created_ms && now_ms - it->second.created_ms >= timeout_ms) {
      pending_high16_.erase(it->second.a);
      pending_low16_.erase(it->second.b);
      it = pending_conv_.erase(it);
      ++stats_.expired;
      ++removed;
    } else {
      ++it;
    }
  }
  for (auto it = pending_a_.begin(); it != pending_a_.end();) {
    if (now_ms >= it->second && now_ms - it->second >= timeout_ms) {
      it = pending_a_.erase(it);
      ++stats_.expired;
      ++removed;
    } else {
      ++it;
    }
  }
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
  stats_.active_count = active_.size();
  return removed;
}

std::size_t KcpSessionRegistry::SweepExpired(std::uint64_t now_ms, std::uint64_t timeout_ms) {
  std::lock_guard<std::mutex> lock(mu_);
  return SweepExpiredLocked(now_ms, timeout_ms);
}

Result<std::uint16_t> KcpSessionRegistry::AllocateInitiator(std::uint64_t now_ms,
                                                            std::uint64_t timeout_ms) {
  (void)timeout_ms;
  std::lock_guard<std::mutex> lock(mu_);
  for (std::uint32_t i = 0; i < 65536; ++i) {
    const std::uint16_t cand = next_a_++;
    if (active_high16_.count(cand) != 0 || pending_a_.count(cand) != 0 ||
        pending_high16_.count(cand) != 0) {
      continue;
    }
    pending_a_.emplace(cand, now_ms);
    ++stats_.initiator_allocated;
    stats_.pending_count = pending_conv_.size() + pending_a_.size();
    return cand;
  }
  ++stats_.exhausted;
  return Error(UV_EADDRINUSE);
}

void KcpSessionRegistry::ReleaseInitiator(std::uint16_t a) {
  std::lock_guard<std::mutex> lock(mu_);
  pending_a_.erase(a);
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
}

Result<KcpConvOffer> KcpSessionRegistry::ConfirmInitiator(std::uint16_t a, std::uint16_t b,
                                                          std::string peer_id,
                                                          std::uint64_t now_ms) {
  if (peer_id.empty()) return Error(UV_EINVAL);
  std::lock_guard<std::mutex> lock(mu_);
  if (pending_a_.count(a) == 0) return Error(UV_EINVAL);
  pending_a_.erase(a);
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
  const std::uint32_t conv = (static_cast<std::uint32_t>(a) << 16) | b;
  if (conv == 0) return Error(UV_EINVAL);

  KcpConvOffer offer;
  offer.b = b;
  offer.conv = conv;
  auto active = active_.find(conv);
  if (active != active_.end()) {
    if (active->second.peer_id == peer_id) {
      offer.status = KcpConvOfferStatus::kReconnectSamePeer;
      ++stats_.reconnects;
    } else {
      offer.status = KcpConvOfferStatus::kConflictPeer;
      ++stats_.conflicts_peer;
    }
    return offer;
  }
  if (pending_conv_.count(conv) != 0) {
    offer.status = KcpConvOfferStatus::kPending;
    ++stats_.conflicts_pending;
    return offer;
  }
  pending_conv_.emplace(conv, PendingRecord{a, b, peer_id, now_ms});
  pending_high16_.insert(a);
  pending_low16_.insert(b);
  ++stats_.confirmed;
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
  offer.status = KcpConvOfferStatus::kReserved;
  return offer;
}

Result<KcpConvOffer> KcpSessionRegistry::OfferResponder(std::uint16_t a, std::string peer_id,
                                                        std::uint64_t now_ms,
                                                        std::uint64_t timeout_ms) {
  if (peer_id.empty()) return Error(UV_EINVAL);
  (void)timeout_ms;
  std::lock_guard<std::mutex> lock(mu_);
  for (std::uint32_t i = 0; i < 65536; ++i) {
    const std::uint16_t cand = next_b_++;
    if (active_low16_.count(cand) != 0 || pending_low16_.count(cand) != 0) continue;
    const std::uint32_t conv = (static_cast<std::uint32_t>(a) << 16) | cand;
    if (conv == 0) continue;

    KcpConvOffer offer;
    offer.b = cand;
    offer.conv = conv;
    auto active = active_.find(conv);
    if (active != active_.end()) {
      next_b_ = static_cast<std::uint16_t>(cand + 1);
      if (active->second.peer_id == peer_id) {
        offer.status = KcpConvOfferStatus::kReconnectSamePeer;
        ++stats_.reconnects;
      } else {
        offer.status = KcpConvOfferStatus::kConflictPeer;
        ++stats_.conflicts_peer;
      }
      return offer;
    }
    if (pending_conv_.count(conv) != 0) {
      next_b_ = static_cast<std::uint16_t>(cand + 1);
      offer.status = KcpConvOfferStatus::kPending;
      ++stats_.conflicts_pending;
      return offer;
    }
    next_b_ = static_cast<std::uint16_t>(cand + 1);
    pending_conv_.emplace(conv, PendingRecord{a, cand, peer_id, now_ms});
    pending_high16_.insert(a);
    pending_low16_.insert(cand);
    ++stats_.responder_offered;
    stats_.pending_count = pending_conv_.size() + pending_a_.size();
    offer.status = KcpConvOfferStatus::kReserved;
    return offer;
  }
  ++stats_.exhausted;
  return Error(UV_EADDRINUSE);
}

Result<void> KcpSessionRegistry::Activate(std::uint32_t conv, std::string peer_id,
                                          std::uint32_t session_tag, std::string session_token) {
  if (conv == 0 || peer_id.empty()) return Error(UV_EINVAL);
  std::lock_guard<std::mutex> lock(mu_);
  auto pending = pending_conv_.find(conv);
  if (pending == pending_conv_.end()) {
    auto active = active_.find(conv);
    if (active != active_.end() && active->second.peer_id == peer_id) return Result<void>{};
    return Error(UV_ENOENT);
  }
  if (pending->second.peer_id != peer_id) return Error(UV_EACCES);
  pending_high16_.erase(static_cast<std::uint16_t>(conv >> 16));
  pending_low16_.erase(static_cast<std::uint16_t>(conv & 0xFFFF));
  pending_conv_.erase(pending);
  active_conv_.insert(conv);
  active_high16_.insert(static_cast<std::uint16_t>(conv >> 16));
  active_low16_.insert(static_cast<std::uint16_t>(conv & 0xFFFF));
  active_.emplace(conv, ActiveRecord{std::move(peer_id), session_tag, std::move(session_token)});
  ++stats_.activated;
  stats_.active_count = active_.size();
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
  return Result<void>{};
}

Result<void> KcpSessionRegistry::ActivateNegotiated(std::uint32_t conv, std::string peer_id,
                                                      std::uint32_t session_tag,
                                                      std::string session_token) {
  if (conv == 0 || peer_id.empty()) return Error(UV_EINVAL);
  const auto hi = static_cast<std::uint16_t>(conv >> 16);
  const auto lo = static_cast<std::uint16_t>(conv & 0xFFFF);
  std::lock_guard<std::mutex> lock(mu_);
  auto active = active_.find(conv);
  if (active != active_.end()) {
    if (active->second.peer_id == peer_id) return Result<void>{};
    ++stats_.conflicts_peer;
    return Error(UV_EADDRINUSE);
  }
  if (pending_conv_.find(conv) != pending_conv_.end() ||
      active_high16_.find(hi) != active_high16_.end() ||
      active_low16_.find(lo) != active_low16_.end() ||
      pending_a_.find(hi) != pending_a_.end() ||
      pending_low16_.find(lo) != pending_low16_.end()) {
    ++stats_.conflicts_pending;
    return Error(UV_EADDRINUSE);
  }
  active_conv_.insert(conv);
  active_high16_.insert(hi);
  active_low16_.insert(lo);
  active_.emplace(conv, ActiveRecord{std::move(peer_id), session_tag, std::move(session_token)});
  ++stats_.activated;
  stats_.active_count = active_.size();
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
  return Result<void>{};
}

void KcpSessionRegistry::ReleaseConv(std::uint32_t conv) {
  if (conv == 0) return;
  std::lock_guard<std::mutex> lock(mu_);
  bool removed = false;
  auto pending = pending_conv_.find(conv);
  if (pending != pending_conv_.end()) {
    pending_high16_.erase(pending->second.a);
    pending_low16_.erase(pending->second.b);
    pending_conv_.erase(pending);
    removed = true;
  }
  auto active = active_.find(conv);
  if (active != active_.end()) {
    active_.erase(active);
    active_conv_.erase(conv);
    active_high16_.erase(static_cast<std::uint16_t>(conv >> 16));
    active_low16_.erase(static_cast<std::uint16_t>(conv & 0xFFFF));
    removed = true;
  }
  if (removed) ++stats_.released;
  stats_.active_count = active_.size();
  stats_.pending_count = pending_conv_.size() + pending_a_.size();
}

void KcpSessionRegistry::ReleaseAll() {
  std::lock_guard<std::mutex> lock(mu_);
  stats_.released += active_.size() + pending_conv_.size();
  active_.clear();
  active_conv_.clear();
  active_high16_.clear();
  active_low16_.clear();
  pending_conv_.clear();
  pending_high16_.clear();
  pending_low16_.clear();
  pending_a_.clear();
  stats_.active_count = 0;
  stats_.pending_count = 0;
}

bool KcpSessionRegistry::IsActive(std::uint32_t conv) const {
  std::lock_guard<std::mutex> lock(mu_);
  return active_.count(conv) != 0;
}
bool KcpSessionRegistry::IsPending(std::uint32_t conv) const {
  std::lock_guard<std::mutex> lock(mu_);
  return pending_conv_.count(conv) != 0;
}
bool KcpSessionRegistry::HasActiveHigh(std::uint16_t a) const {
  std::lock_guard<std::mutex> lock(mu_);
  return active_high16_.count(a) != 0;
}
bool KcpSessionRegistry::HasActiveLow(std::uint16_t b) const {
  std::lock_guard<std::mutex> lock(mu_);
  return active_low16_.count(b) != 0;
}
std::size_t KcpSessionRegistry::ActiveCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return active_.size();
}
std::size_t KcpSessionRegistry::PendingCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return pending_conv_.size() + pending_a_.size();
}
std::optional<KcpSessionInfo> KcpSessionRegistry::FindActive(std::uint32_t conv) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = active_.find(conv);
  if (it == active_.end()) return std::nullopt;
  return KcpSessionInfo{conv, it->second.peer_id, it->second.session_tag,
                        it->second.session_token};
}
KcpConvStats KcpSessionRegistry::stats() const {
  std::lock_guard<std::mutex> lock(mu_);
  KcpConvStats copy = stats_;
  copy.active_count = active_.size();
  copy.pending_count = pending_conv_.size() + pending_a_.size();
  return copy;
}

// ---------------------------------------------------------------------------
// Control datagram codec
// ---------------------------------------------------------------------------

bool IsKcpControl(std::span<const std::uint8_t> datagram) noexcept {
  return datagram.size() >= 4 && std::memcmp(datagram.data(), kControlMagic, 4) == 0;
}

Result<std::string> EncodeKcpControl(const KcpControlMessage& message) {
  if ((message.type != KcpControlMessage::Type::kPing &&
       message.type != KcpControlMessage::Type::kPong) ||
      message.peer_id.size() > kMaxField || message.session_token.size() > kMaxField ||
      message.signature.size() > kMaxField) {
    return Error(UV_EMSGSIZE);
  }
  std::string out;
  out.reserve(kBaseHeader + 6 + message.peer_id.size() + message.session_token.size() +
              message.signature.size());
  out.append(reinterpret_cast<const char*>(kControlMagic), sizeof(kControlMagic));
  out.push_back(static_cast<char>(kControlVersion));
  out.push_back(static_cast<char>(message.type));
  out.push_back(static_cast<char>(message.accept ? 1 : 0));
  out.push_back('\0');
  AppendLe16(&out, message.a);
  AppendLe16(&out, message.b);
  AppendLe32(&out, message.session_tag);
  AppendLe64(&out, message.challenge);
  for (const std::string* field : {&message.peer_id, &message.session_token, &message.signature}) {
    AppendLe16(&out, static_cast<std::uint16_t>(field->size()));
    out.append(field->data(), field->size());
  }
  if (out.size() > kMaxDatagram) return Error(UV_EMSGSIZE);
  return out;
}

Result<KcpControlMessage> DecodeKcpControl(std::span<const std::uint8_t> datagram) {
  if (datagram.size() < kBaseHeader || datagram.size() > kMaxDatagram ||
      std::memcmp(datagram.data(), kControlMagic, 4) != 0) {
    return Error(UV_EPROTO);
  }
  if (datagram[4] != kControlVersion || (datagram[6] & ~0x01u) != 0 || datagram[7] != 0) {
    return Error(UV_EPROTO);
  }
  KcpControlMessage msg;
  const auto type = static_cast<std::uint8_t>(datagram[5]);
  if (type != static_cast<std::uint8_t>(KcpControlMessage::Type::kPing) &&
      type != static_cast<std::uint8_t>(KcpControlMessage::Type::kPong)) {
    return Error(UV_EPROTO);
  }
  msg.type = static_cast<KcpControlMessage::Type>(type);
  msg.accept = (datagram[6] & 0x01u) != 0;
  msg.a = LoadLe16(datagram.data() + 8);
  msg.b = LoadLe16(datagram.data() + 10);
  msg.session_tag = LoadLe32(datagram.data() + 12);
  msg.challenge = LoadLe64(datagram.data() + 16);
  std::size_t offset = kBaseHeader;
  if (!ReadField(datagram, &offset, &msg.peer_id) ||
      !ReadField(datagram, &offset, &msg.session_token) ||
      !ReadField(datagram, &offset, &msg.signature) || offset != datagram.size()) {
    return Error(UV_EPROTO);
  }
  return msg;
}

// ---------------------------------------------------------------------------
// KcpConvNegotiator
// ---------------------------------------------------------------------------

KcpConvNegotiator::KcpConvNegotiator(std::shared_ptr<KcpSessionRegistry> registry,
                                     KcpConvOptions options)
    : registry_(std::move(registry)), options_(std::move(options)) {}

Result<std::shared_ptr<KcpConvNegotiator>> KcpConvNegotiator::Create(
    std::shared_ptr<KcpSessionRegistry> registry, KcpConvOptions options) {
  if (registry == nullptr) return Error(UV_EINVAL);
  if (options.handshake_timeout.count() <= 0) return Error(UV_EINVAL);
  return std::shared_ptr<KcpConvNegotiator>(new KcpConvNegotiator(std::move(registry), std::move(options)));
}

std::uint64_t KcpConvNegotiator::TimeoutMs() const noexcept {
  return static_cast<std::uint64_t>(std::max<std::int64_t>(options_.handshake_timeout.count(), 1));
}

Result<void> KcpConvNegotiator::Authenticate(KcpControlMessage* message, bool sign) const {
  if (options_.authenticator == nullptr) return Result<void>{};
  if (message == nullptr) return Error(UV_EINVAL);
  if (sign) return options_.authenticator->Sign(message);
  return options_.authenticator->Verify(*message);
}

Result<std::string> KcpConvNegotiator::BeginInitiator(std::string peer_id,
                                                       std::string session_token,
                                                       std::uint64_t now_ms) {
  if (peer_id.empty() || session_token.empty()) return Error(UV_EINVAL);
  SweepExpired(now_ms);
  auto a = registry_->AllocateInitiator(now_ms, TimeoutMs());
  if (!a) return Error(a.error());

  std::array<std::uint8_t, kKcpSessionTagSize> tag_bytes{};
  std::array<std::uint8_t, 8> challenge_bytes{};
  if (auto rc = RandomBytes(tag_bytes.data(), tag_bytes.size()); rc < 0) {
    registry_->ReleaseInitiator(*a);
    return Error(rc);
  }
  if (auto rc = RandomBytes(challenge_bytes.data(), challenge_bytes.size()); rc < 0) {
    registry_->ReleaseInitiator(*a);
    return Error(rc);
  }
  KcpControlMessage ping;
  ping.type = KcpControlMessage::Type::kPing;
  ping.a = *a;
  ping.session_tag = LoadLe32(tag_bytes.data());
  ping.challenge = LoadLe64(challenge_bytes.data());
  ping.peer_id = std::move(peer_id);
  ping.session_token = std::move(session_token);
  if (auto rc = Authenticate(&ping, true); !rc) {
    const int error = rc.error();
    registry_->ReleaseInitiator(*a);
    return Error(error);
  }
  auto encoded = EncodeKcpControl(ping);
  if (!encoded) {
    registry_->ReleaseInitiator(*a);
    return Error(encoded.error());
  }

  PendingInit pending;
  pending.a = *a;
  pending.session_tag = ping.session_tag;
  pending.peer_id = ping.peer_id;
  pending.session_token = ping.session_token;
  pending.deadline_ms = now_ms + TimeoutMs();
  {
    std::lock_guard<std::mutex> lock(mu_);
    pending_.emplace(ping.challenge, std::move(pending));
  }
  return encoded;
}

KcpHandshakeReply KcpConvNegotiator::HandleControl(std::span<const std::uint8_t> datagram,
                                                   std::uint64_t now_ms) {
  SweepExpired(now_ms);
  auto decoded = DecodeKcpControl(datagram);
  if (!decoded) {
    KcpHandshakeReply reply;
    reply.status = decoded.error();
    return reply;
  }
  if (options_.authenticator != nullptr) {
    if (auto rc = Authenticate(&*decoded, false); !rc) {
      KcpHandshakeReply reply;
      reply.status = rc.error();
      return reply;
    }
  }
  if ((*decoded).type == KcpControlMessage::Type::kPing) {
    return HandlePing(*decoded, now_ms);
  }
  return HandlePong(*decoded, now_ms);
}

KcpHandshakeReply KcpConvNegotiator::HandlePing(const KcpControlMessage& ping,
                                                std::uint64_t now_ms) {
  KcpHandshakeReply reply;
  reply.peer_id = ping.peer_id;
  reply.session_tag = ping.session_tag;
  if (ping.peer_id.empty() || (options_.authenticator != nullptr && ping.session_token.empty())) {
    reply.status = UV_EACCES;
    return reply;
  }

  KcpControlMessage pong;
  pong.type = KcpControlMessage::Type::kPong;
  pong.a = ping.a;
  pong.session_tag = ping.session_tag;
  pong.challenge = ping.challenge;
  pong.peer_id = ping.peer_id;
  pong.session_token = ping.session_token;

  auto offer = registry_->OfferResponder(ping.a, ping.peer_id, now_ms, TimeoutMs());
  if (!offer) {
    pong.accept = false;
    pong.b = 0;
    if (auto rc = Authenticate(&pong, true); !rc) {
      reply.status = rc.error();
      return reply;
    }
    auto encoded = EncodeKcpControl(pong);
    if (encoded) {
      reply.send_control = true;
      reply.control_datagram = *encoded;
    }
    reply.status = offer.error();
    return reply;
  }

  if ((*offer).status == KcpConvOfferStatus::kReserved) {
    if (auto activated = registry_->Activate((*offer).conv, ping.peer_id, ping.session_tag,
                             ping.session_token);
        !activated) {
      registry_->ReleaseConv((*offer).conv);
      reply.status = activated.error();
      return reply;
    }
    pong.accept = true;
    pong.b = (*offer).b;
    if (auto rc = Authenticate(&pong, true); !rc) {
      registry_->ReleaseConv((*offer).conv);
      reply.status = rc.error();
      return reply;
    }
    auto encoded = EncodeKcpControl(pong);
    if (!encoded) {
      registry_->ReleaseConv((*offer).conv);
      reply.status = encoded.error();
      return reply;
    }
    reply.send_control = true;
    reply.control_datagram = *encoded;
    reply.established = true;
    reply.conv = (*offer).conv;
    return reply;
  }

  if ((*offer).status == KcpConvOfferStatus::kReconnectSamePeer) {
    pong.accept = true;
    pong.b = (*offer).b;
    if (auto rc = Authenticate(&pong, true); !rc) {
      reply.status = rc.error();
      return reply;
    }
    auto encoded = EncodeKcpControl(pong);
    if (!encoded) {
      reply.status = encoded.error();
      return reply;
    }
    reply.send_control = true;
    reply.control_datagram = *encoded;
    reply.established = true;
    reply.reconnect = true;
    reply.conv = (*offer).conv;
    return reply;
  }

  // Cross-node collision: different peer_id or a conv already in a handshake.
  pong.accept = false;
  pong.b = (*offer).b;
  if (auto rc = Authenticate(&pong, true); !rc) {
    reply.status = rc.error();
    return reply;
  }
  auto encoded = EncodeKcpControl(pong);
  if (encoded) {
    reply.send_control = true;
    reply.control_datagram = *encoded;
  }
  reply.status = (*offer).status == KcpConvOfferStatus::kReconnectSamePeer ? 0
                 : (*offer).status == KcpConvOfferStatus::kPending       ? UV_EBUSY
                                                                         : UV_EEXIST;
  return reply;
}

KcpHandshakeReply KcpConvNegotiator::HandlePong(const KcpControlMessage& pong,
                                                std::uint64_t now_ms) {
  (void)now_ms;
  KcpHandshakeReply reply;
  PendingInit pending;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = pending_.find(pong.challenge);
    if (it != pending_.end()) {
      pending = it->second;
      pending_.erase(it);
      found = true;
    }
  }
  if (!found) {
    reply.status = UV_ENOENT;
    return reply;
  }
  reply.peer_id = pending.peer_id;

  if (pong.a != pending.a || pong.session_tag != pending.session_tag ||
      pong.peer_id != pending.peer_id) {
    registry_->ReleaseInitiator(pending.a);
    reply.status = UV_EPROTO;
    return reply;
  }
  if (!pong.accept) {
    registry_->ReleaseInitiator(pending.a);
    reply.status = UV_ECONNREFUSED;
    return reply;
  }

  auto offer = registry_->ConfirmInitiator(pending.a, pong.b, pending.peer_id, now_ms);
  if (!offer) {
    registry_->ReleaseInitiator(pending.a);
    reply.status = offer.error();
    return reply;
  }
  reply.conv = (*offer).conv;
  reply.session_tag = pending.session_tag;
  if ((*offer).status == KcpConvOfferStatus::kReserved) {
    if (auto activated = registry_->Activate((*offer).conv, pending.peer_id, pending.session_tag,
                             pending.session_token);
        !activated) {
      registry_->ReleaseConv((*offer).conv);
      reply.status = activated.error();
      return reply;
    }
    reply.established = true;
    return reply;
  }
  if ((*offer).status == KcpConvOfferStatus::kReconnectSamePeer) {
    reply.established = true;
    reply.reconnect = true;
    return reply;
  }
  reply.status = (*offer).status == KcpConvOfferStatus::kPending ? UV_EBUSY : UV_EEXIST;
  return reply;
}

void KcpConvNegotiator::CancelInitiator(std::uint16_t a) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (it->second.a == a) {
      registry_->ReleaseInitiator(a);
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
}

std::size_t KcpConvNegotiator::SweepExpired(std::uint64_t now_ms) {
  std::size_t removed = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = pending_.begin(); it != pending_.end();) {
      if (now_ms >= it->second.deadline_ms) {
        const std::uint16_t a = it->second.a;
        registry_->ReleaseInitiator(a);
        it = pending_.erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
  }
  removed += registry_->SweepExpired(now_ms, TimeoutMs());
  return removed;
}

KcpConvStats KcpConvNegotiator::stats() const { return registry_->stats(); }

}  // namespace uvpp
