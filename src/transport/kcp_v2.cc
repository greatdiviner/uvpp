// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_v2.h>

#include <uvpp/core/util/codec.h>
#include <uvpp/core/error.h>
#include <uvpp/platform/random.h>

#include <uv.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace uvpp {
namespace {

constexpr std::uint8_t kFamilyNone = 0;
constexpr std::uint8_t kFamilyIpv4 = 4;
constexpr std::uint8_t kFamilyIpv6 = 6;

std::uint64_t LoadLe64(const std::uint8_t* p) { return util::codec::load_u64_le(p); }
void StoreLe64(std::uint8_t* p, std::uint64_t v) { util::codec::store_u64_le(p, v); }

void AppendEndpoint(std::string* out, const Endpoint& endpoint) {
  const sockaddr* sa = endpoint.raw();
  const unsigned family = endpoint.family();
  if (family == AF_INET) {
    out->push_back(static_cast<char>(kFamilyIpv4));
    const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&in->sin_addr);
    out->append(reinterpret_cast<const char*>(bytes), 4);
    std::uint8_t port[2];
    util::codec::store_u16_le(port, endpoint.port());
    out->append(reinterpret_cast<const char*>(port), 2);
    return;
  }
  if (family == AF_INET6) {
    out->push_back(static_cast<char>(kFamilyIpv6));
    const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
    out->append(reinterpret_cast<const char*>(in6->sin6_addr.s6_addr), 16);
    std::uint8_t port[2];
    util::codec::store_u16_le(port, endpoint.port());
    out->append(reinterpret_cast<const char*>(port), 2);
    return;
  }
  out->push_back(static_cast<char>(kFamilyNone));
}

bool EndpointIsValidForAad(const Endpoint& endpoint) {
  return endpoint.family() == AF_INET || endpoint.family() == AF_INET6;
}

void AppendLe16(std::string* out, std::uint16_t value) {
  std::uint8_t bytes[2];
  util::codec::store_u16_le(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), 2);
}
void AppendLe32(std::string* out, std::uint32_t value) {
  std::uint8_t bytes[4];
  util::codec::store_u32_le(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), 4);
}

std::uint64_t Random64() {
  std::uint64_t value = 0;
  if (RandomBytes(&value, sizeof(value)) != 0) return 0;
  return value;
}

}  // namespace

// ---------------------------------------------------------------------------
// Header + frame codec
// ---------------------------------------------------------------------------

void EncodeKcpV2Header(const KcpV2Header& header, std::uint8_t* out29) noexcept {
  StoreLe64(out29 + 0, header.conv);
  out29[8] = header.ctrl;
  out29[9] = header.cmd;
  out29[10] = header.frg;
  util::codec::store_u16_le(out29 + 11, header.wnd);
  util::codec::store_u32_le(out29 + 13, header.ts);
  util::codec::store_u32_le(out29 + 17, header.sn);
  util::codec::store_u32_le(out29 + 21, header.una);
  util::codec::store_u32_le(out29 + 25, header.len);
}

bool DecodeKcpV2Header(std::span<const std::uint8_t> in, KcpV2Header* out) noexcept {
  if (out == nullptr || in.size() < kKcpV2HeaderSize) return false;
  const std::uint8_t* p = in.data();
  out->conv = LoadLe64(p + 0);
  out->ctrl = p[8];
  out->cmd = p[9];
  out->frg = p[10];
  out->wnd = util::codec::load_u16_le(p + 11);
  out->ts = util::codec::load_u32_le(p + 13);
  out->sn = util::codec::load_u32_le(p + 17);
  out->una = util::codec::load_u32_le(p + 21);
  out->len = util::codec::load_u32_le(p + 25);
  return true;
}

bool IsKcpV2Control(std::span<const std::uint8_t> in) noexcept {
  return in.size() >= kKcpV2ControlHeaderSize &&
         std::memcmp(in.data(), kKcpV2ControlMagic, sizeof(kKcpV2ControlMagic)) == 0;
}

std::string BuildKcpV2Aad(std::span<const std::uint8_t> wire_header,
                          const Endpoint& src, const Endpoint& dst) {
  std::string aad;
  aad.reserve(wire_header.size() + 2 * 24);
  aad.append(reinterpret_cast<const char*>(wire_header.data()), wire_header.size());
  AppendEndpoint(&aad, src);
  AppendEndpoint(&aad, dst);
  return aad;
}

Result<std::string> EncodeKcpV2Frame(const KcpV2Header& header,
                                     std::span<const std::uint8_t> payload,
                                     const Endpoint& src, const Endpoint& dst,
                                     const KcpV2FrameOptions& config,
                                     std::uint8_t key_phase) {
  if (header.conv == 0) return Error(UV_EINVAL);
  if (!EndpointIsValidForAad(src) || !EndpointIsValidForAad(dst)) return Error(UV_EINVAL);
  if (payload.size() > std::numeric_limits<std::uint32_t>::max()) return Error(UV_E2BIG);
  if (key_phase > 3) return Error(UV_EINVAL);

  KcpV2Header wire = header;
  if (key_phase > 3) return Error(UV_EINVAL);
  // Reserved control bits are zero on the wire; keyphase occupies bits 5..4.
  wire.ctrl = static_cast<std::uint8_t>((key_phase & 0x03u) << kKcpV2CtrlKeyPhaseShift);
  wire.len = static_cast<std::uint32_t>(payload.size());

  std::uint8_t header_bytes[kKcpV2HeaderSize];
  EncodeKcpV2Header(wire, header_bytes);
  const auto header_span = std::span<const std::uint8_t>(header_bytes, sizeof(header_bytes));

  if (!config.ciphertext) {
    std::string out(kKcpV2HeaderSize + payload.size(), '\0');
    std::memcpy(out.data(), header_bytes, kKcpV2HeaderSize);
    if (!payload.empty()) {
      std::memcpy(out.data() + kKcpV2HeaderSize, payload.data(), payload.size());
    }
    return out;
  }

  if (config.provider == nullptr) return Error(UV_EACCES);
  const std::string& key = config.keys.key[key_phase];
  if (key.empty()) return Error(UV_EACCES);
  const std::string aad = BuildKcpV2Aad(header_span, src, dst);
  auto sealed = config.provider->Seal(payload, key, aad);
  if (!sealed) return Error(sealed.error());
  if (sealed->size() != payload.size() + kKcpV2TagSize) return Error(UV_EPROTO);

  std::string out(kKcpV2HeaderSize + sealed->size(), '\0');
  std::memcpy(out.data(), header_bytes, kKcpV2HeaderSize);
  if (!sealed->empty()) {
    std::memcpy(out.data() + kKcpV2HeaderSize, sealed->data(), sealed->size());
  }
  return out;
}

Result<KcpV2DecodedFrame> DecodeKcpV2Frame(std::span<const std::uint8_t> datagram,
                                           const Endpoint& src, const Endpoint& dst,
                                           const KcpV2FrameOptions& config) {
  if (datagram.size() < kKcpV2HeaderSize) return Error(UV_EPROTO);
  KcpV2DecodedFrame result;
  if (!DecodeKcpV2Header(datagram, &result.header)) return Error(UV_EPROTO);
  if ((result.header.ctrl & ~kKcpV2CtrlKeyPhaseMask) != 0) return Error(UV_EPROTO);
  if (result.header.conv == 0) return Error(UV_EPROTO);
  if (!EndpointIsValidForAad(src) || !EndpointIsValidForAad(dst)) return Error(UV_EPROTO);
  const std::uint64_t declared = result.header.len;
  if (declared > std::numeric_limits<std::size_t>::max() - kKcpV2HeaderSize) {
    return Error(UV_EPROTO);
  }

  if (!config.ciphertext) {
    if (datagram.size() != kKcpV2HeaderSize + static_cast<std::size_t>(declared)) {
      return Error(UV_EPROTO);
    }
    result.ciphertext = false;
    result.plaintext.assign(reinterpret_cast<const char*>(datagram.data() + kKcpV2HeaderSize),
                            static_cast<std::size_t>(declared));
    return result;
  }

  if (config.provider == nullptr) return Error(UV_EACCES);
  const std::uint8_t phase = result.header.key_phase();
  const std::string& key = config.keys.key[phase];
  if (key.empty()) return Error(UV_EACCES);
  const std::size_t expected =
      kKcpV2HeaderSize + static_cast<std::size_t>(declared) + kKcpV2TagSize;
  if (datagram.size() != expected) return Error(UV_EPROTO);
  const std::string aad = BuildKcpV2Aad(datagram.first(kKcpV2HeaderSize), src, dst);
  const auto sealed = datagram.subspan(kKcpV2HeaderSize);
  auto opened = config.provider->Open(sealed, key, aad);
  if (!opened) return Error(opened.error());
  if (opened->size() != static_cast<std::size_t>(declared)) return Error(UV_EPROTO);
  result.ciphertext = true;
  result.plaintext = std::move(*opened);
  return result;
}

// ---------------------------------------------------------------------------
// Conv allocator
// ---------------------------------------------------------------------------

KcpV2SeedSource DefaultKcpV2SeedSource() {
  return [](std::uint32_t* seed) -> int {
    if (seed == nullptr) return UV_EINVAL;
    return RandomBytes(seed, sizeof(*seed));
  };
}

KcpV2HalfAllocator::KcpV2HalfAllocator(std::uint32_t seed, KcpV2SeedSource source,
                                       std::uint64_t capacity)
    : seed_(seed), next_(seed), capacity_(capacity == 0 ? (1ull << 32) : capacity),
      source_(std::move(source)) {
  if (!source_) source_ = DefaultKcpV2SeedSource();
  stats_.seed = seed;
}

Result<std::shared_ptr<KcpV2HalfAllocator>> KcpV2HalfAllocator::Create(
    KcpV2SeedSource source) {
  if (!source) source = DefaultKcpV2SeedSource();
  std::uint32_t seed = 0;
  const int rc = source(&seed);
  if (rc != 0) return Error(rc);
  return std::shared_ptr<KcpV2HalfAllocator>(new KcpV2HalfAllocator(seed, std::move(source), 1ull << 32));
}

Result<std::shared_ptr<KcpV2HalfAllocator>> KcpV2HalfAllocator::CreateWithSeed(
    std::uint32_t seed, KcpV2SeedSource source, std::uint64_t capacity) {
  if (!source) source = DefaultKcpV2SeedSource();
  return std::shared_ptr<KcpV2HalfAllocator>(
      new KcpV2HalfAllocator(seed, std::move(source), capacity));
}

bool KcpV2HalfAllocator::ReseedLocked() {
  std::uint32_t fresh = 0;
  if (!source_ || source_(&fresh) != 0) {
    ++stats_.csprng_fail;
    return false;
  }
  seed_ = fresh;
  next_ = fresh;
  used_ = 0;
  stats_.seed = fresh;
  ++stats_.reseed;
  return true;
}

Result<std::uint32_t> KcpV2HalfAllocator::Allocate() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (;;) {
    if (used_ >= capacity_) {
      if (!ReseedLocked()) return Error(UV_EIO);
    }
    ++next_;  // unsigned wrap is intentional
    ++used_;
    const std::uint32_t candidate = next_;
    if (active_.find(candidate) != active_.end()) {
      ++stats_.dup_on_alloc;
      continue;
    }
    active_.insert(candidate);
    ++stats_.allocated;
    stats_.active = active_.size();
    stats_.used = used_;
    stats_.seed = seed_;
    return candidate;
  }
}

void KcpV2HalfAllocator::Release(std::uint32_t value) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (active_.erase(value) != 0) {
    ++stats_.released;
    stats_.active = active_.size();
  }
}

bool KcpV2HalfAllocator::IsActive(std::uint32_t value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_.find(value) != active_.end();
}

KcpV2AllocatorStats KcpV2HalfAllocator::stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  KcpV2AllocatorStats copy = stats_;
  copy.active = active_.size();
  copy.used = used_;
  copy.seed = seed_;
  return copy;
}

std::uint32_t KcpV2HalfAllocator::seed() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return seed_;
}

std::uint32_t KcpV2HalfAllocator::next() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return next_;
}

KcpV2ConvSpace::KcpV2ConvSpace(std::shared_ptr<KcpV2HalfAllocator> high,
                               std::shared_ptr<KcpV2HalfAllocator> low)
    : high_(std::move(high)), low_(std::move(low)) {}

Result<std::shared_ptr<KcpV2ConvSpace>> KcpV2ConvSpace::Create(KcpV2SeedSource source) {
  auto high = KcpV2HalfAllocator::Create(source);
  if (!high) return Error(high.error());
  auto low = KcpV2HalfAllocator::Create(std::move(source));
  if (!low) return Error(low.error());
  return std::shared_ptr<KcpV2ConvSpace>(new KcpV2ConvSpace(std::move(*high), std::move(*low)));
}

Result<std::shared_ptr<KcpV2ConvSpace>> KcpV2ConvSpace::CreateWithSeeds(
    std::uint32_t high_seed, std::uint32_t low_seed, KcpV2SeedSource source) {
  auto high = KcpV2HalfAllocator::CreateWithSeed(high_seed, source);
  if (!high) return Error(high.error());
  auto low = KcpV2HalfAllocator::CreateWithSeed(low_seed, std::move(source));
  if (!low) return Error(low.error());
  return std::shared_ptr<KcpV2ConvSpace>(new KcpV2ConvSpace(std::move(*high), std::move(*low)));
}

Result<std::uint32_t> KcpV2ConvSpace::AllocateHigh() { return high_->Allocate(); }
Result<std::uint32_t> KcpV2ConvSpace::AllocateLow() { return low_->Allocate(); }
void KcpV2ConvSpace::ReleaseHigh(std::uint32_t high) { high_->Release(high); }
void KcpV2ConvSpace::ReleaseLow(std::uint32_t low) { low_->Release(low); }
void KcpV2ConvSpace::ReleaseConv(std::uint64_t conv) {
  high_->Release(static_cast<std::uint32_t>(conv >> 32));
  low_->Release(static_cast<std::uint32_t>(conv & 0xFFFFFFFFu));
}
bool KcpV2ConvSpace::IsHighActive(std::uint32_t high) const { return high_->IsActive(high); }
bool KcpV2ConvSpace::IsLowActive(std::uint32_t low) const { return low_->IsActive(low); }
KcpV2AllocatorStats KcpV2ConvSpace::high_stats() const { return high_->stats(); }
KcpV2AllocatorStats KcpV2ConvSpace::low_stats() const { return low_->stats(); }

// ---------------------------------------------------------------------------
// Control frames + negotiator
// ---------------------------------------------------------------------------

Result<std::string> EncodeKcpV2Control(const KcpV2ControlMessage& message) {
  std::string payload;
  if (message.cmd == kKcpV2CmdPing || message.cmd == kKcpV2CmdPong) {
    if (message.public_key.size() > kKcpV2ControlMaxPayload) return Error(UV_E2BIG);
    payload.reserve(14 + message.public_key.size());
    AppendLe32(&payload, message.half_conv);
    std::uint8_t nonce[8];
    StoreLe64(nonce, message.nonce);
    payload.append(reinterpret_cast<const char*>(nonce), sizeof(nonce));
    AppendLe16(&payload, static_cast<std::uint16_t>(message.public_key.size()));
    payload.append(message.public_key);
  } else if (message.cmd == kKcpV2CmdConfirm) {
    if (8 + message.data.size() > kKcpV2ControlMaxPayload) return Error(UV_E2BIG);
    payload.reserve(8 + message.data.size());
    std::uint8_t conv[8];
    StoreLe64(conv, message.conv);
    payload.append(reinterpret_cast<const char*>(conv), sizeof(conv));
    payload.append(message.data);
  } else if (message.cmd == kKcpV2CmdPathChallenge || message.cmd == kKcpV2CmdPathResponse) {
    payload.resize(16);
    auto* p = reinterpret_cast<std::uint8_t*>(payload.data());
    StoreLe64(p, message.conv);
    StoreLe64(p + 8, message.nonce);
  } else {
    return Error(UV_EINVAL);
  }

  if (payload.size() > kKcpV2ControlMaxPayload) return Error(UV_E2BIG);
  std::string out(kKcpV2ControlHeaderSize + payload.size(), '\0');
  auto* p = reinterpret_cast<std::uint8_t*>(out.data());
  std::memcpy(p, kKcpV2ControlMagic, sizeof(kKcpV2ControlMagic));
  p[4] = kKcpV2ControlVersion;
  p[5] = message.cmd;
  util::codec::store_u16_le(p + 6, static_cast<std::uint16_t>(payload.size()));
  if (!payload.empty()) {
    std::memcpy(out.data() + kKcpV2ControlHeaderSize, payload.data(), payload.size());
  }
  return out;
}

Result<KcpV2ControlMessage> DecodeKcpV2Control(std::span<const std::uint8_t> frame) {
  if (frame.size() < kKcpV2ControlHeaderSize || !IsKcpV2Control(frame)) {
    return Error(UV_EPROTO);
  }
  const std::uint8_t* p = frame.data();
  if (p[4] != kKcpV2ControlVersion) return Error(UV_EPROTO);
  const std::uint16_t len = util::codec::load_u16_le(p + 6);
  if (len > kKcpV2ControlMaxPayload || frame.size() != kKcpV2ControlHeaderSize + len) {
    return Error(UV_EPROTO);
  }
  const std::span<const std::uint8_t> payload = frame.subspan(kKcpV2ControlHeaderSize, len);
  KcpV2ControlMessage message;
  message.cmd = p[5];

  if (message.cmd == kKcpV2CmdPing || message.cmd == kKcpV2CmdPong) {
    if (payload.size() < 14) return Error(UV_EPROTO);
    message.half_conv = util::codec::load_u32_le(payload.data());
    message.nonce = LoadLe64(payload.data() + 4);
    const std::uint16_t key_len = util::codec::load_u16_le(payload.data() + 12);
    if (payload.size() != static_cast<std::size_t>(14) + key_len) return Error(UV_EPROTO);
    message.public_key.assign(reinterpret_cast<const char*>(payload.data() + 14), key_len);
    return message;
  }
  if (message.cmd == kKcpV2CmdConfirm) {
    if (payload.size() < 8) return Error(UV_EPROTO);
    message.conv = LoadLe64(payload.data());
    message.data.assign(reinterpret_cast<const char*>(payload.data() + 8), payload.size() - 8);
    return message;
  }
  if (message.cmd == kKcpV2CmdPathChallenge || message.cmd == kKcpV2CmdPathResponse) {
    if (payload.size() != 16) return Error(UV_EPROTO);
    message.conv = LoadLe64(payload.data());
    message.nonce = LoadLe64(payload.data() + 8);
    return message;
  }
  // Unknown command: structurally valid control frame, classified by the demux
  // as control_unknown and dropped (never parsed as a data conv lookup).
  return message;
}

Result<std::shared_ptr<KcpV2Negotiator>> KcpV2Negotiator::Create(
    KcpV2NegotiatorOptions options, KcpV2SeedSource seed_source) {
  auto space = KcpV2ConvSpace::Create(std::move(seed_source));
  if (!space) return Error(space.error());
  return std::shared_ptr<KcpV2Negotiator>(
      new KcpV2Negotiator(std::move(options), std::move(*space)));
}

KcpV2Negotiator::KcpV2Negotiator(KcpV2NegotiatorOptions options,
                                 std::shared_ptr<KcpV2ConvSpace> space)
    : options_(std::move(options)), space_(std::move(space)) {}

void KcpV2Negotiator::SweepLocked(std::uint64_t now_ms) {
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

std::optional<std::string> KcpV2Negotiator::HandlePing(std::span<const std::uint8_t> frame,
                                                       const Endpoint& src, std::uint64_t now_ms) {
  auto decoded = DecodeKcpV2Control(frame);
  if (!decoded || decoded->cmd != kKcpV2CmdPing ||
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

  KcpV2ControlMessage pong;
  pong.cmd = kKcpV2CmdPong;
  pong.half_conv = conv_lo;
  pong.nonce = decoded->nonce;
  pong.public_key = options_.local_public_key;
  auto encoded = EncodeKcpV2Control(pong);
  if (!encoded) return std::nullopt;
  return *encoded;
}

bool KcpV2Negotiator::MarkEstablished(std::uint64_t conv, std::uint64_t now_ms) {
  SweepLocked(now_ms);
  const auto it = half_open_.find(conv);
  if (it == half_open_.end()) return false;
  half_open_.erase(it);
  ++stats_.half_open_established;
  return true;
}

void KcpV2Negotiator::Sweep(std::uint64_t now_ms) {
  SweepLocked(now_ms);
}

std::size_t KcpV2Negotiator::ActiveHalfOpen() const { return half_open_.size(); }
std::size_t KcpV2Negotiator::PendingKeys() const { return idempotency_.size(); }

KcpV2NegotiatorStats KcpV2Negotiator::stats() const {
  KcpV2NegotiatorStats copy = stats_;
  const auto low = space_->low_stats();
  copy.conv_dup_on_alloc = low.dup_on_alloc;
  copy.conv_reseed = low.reseed;
  copy.csprng_fail += low.csprng_fail;
  copy.active_half_open = half_open_.size();
  copy.pending_keys = idempotency_.size();
  return copy;
}

// ---------------------------------------------------------------------------
// Path validator
// ---------------------------------------------------------------------------

KcpV2PathValidator::KcpV2PathValidator(KcpV2PathOptions options, ChallengeSender sender,
                                       KcpV2SeedSource seed_source)
    : options_(options), sender_(std::move(sender)), seed_source_(std::move(seed_source)) {
  if (!seed_source_) seed_source_ = DefaultKcpV2SeedSource();
}

void KcpV2PathValidator::SetCurrentPath(const Endpoint& endpoint, std::uint64_t now_ms) {
  if (endpoint == current_) return;
  old_ = current_;
  old_valid_until_ms_ = now_ms + static_cast<std::uint64_t>(std::max<std::int64_t>(
                                        0, options_.old_path_retain.count()));
  current_ = endpoint;
}

KcpV2PathValidator::Candidate* KcpV2PathValidator::FindCandidate(const Endpoint& endpoint) {
  for (auto& c : candidates_) {
    if (c.endpoint == endpoint) return &c;
  }
  return nullptr;
}
const KcpV2PathValidator::Candidate* KcpV2PathValidator::FindCandidate(
    const Endpoint& endpoint) const {
  for (const auto& c : candidates_) {
    if (c.endpoint == endpoint) return &c;
  }
  return nullptr;
}

void KcpV2PathValidator::RemoveExpiredLocked(std::uint64_t now_ms) {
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

bool KcpV2PathValidator::IssueChallengeLocked(Candidate& candidate, std::uint64_t now_ms) {
  if (!EndpointIsValidForAad(candidate.endpoint)) return false;
  if (candidate.sent_count >= options_.max_retries) return false;
  // Conservative estimate: control header 8 + path payload 16 = 24 bytes.
  constexpr std::uint64_t kChallengeBytes = kKcpV2ControlHeaderSize + 16;
  const std::uint64_t allowed = candidate.received_bytes * options_.amplification_factor;
  if (candidate.sent_bytes + kChallengeBytes > allowed) {
    ++stats_.amplification_denied;
    return false;
  }
  std::uint64_t nonce = Random64();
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
    StoreLe64(bytes, nonce);
    sender_(candidate.endpoint, std::span<const std::uint8_t>(bytes, sizeof(bytes)));
  }
  return true;
}

bool KcpV2PathValidator::IssueChallenge(const Endpoint& dst, std::uint64_t now_ms) {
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

bool KcpV2PathValidator::ObserveIncoming(const Endpoint& src, std::size_t datagram_bytes,
                                         std::uint64_t now_ms) {
  RemoveExpiredLocked(now_ms);
  if (current_.valid() && src == current_) return true;
  if (options_.old_path_retain.count() > 0 && old_.valid() && src == old_ &&
      now_ms < old_valid_until_ms_) {
    return true;
  }
  if (!EndpointIsValidForAad(src)) return false;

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

bool KcpV2PathValidator::HandleResponse(const Endpoint& src, std::uint64_t nonce,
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

void KcpV2PathValidator::Sweep(std::uint64_t now_ms) {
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

KcpV2PathStats KcpV2PathValidator::stats() const {
  KcpV2PathStats copy = stats_;
  copy.candidates = candidates_.size();
  return copy;
}

std::optional<std::uint64_t> KcpV2PathValidator::pending_nonce(const Endpoint& dst) const {
  const Candidate* c = FindCandidate(dst);
  if (c == nullptr || !c->challenge_pending) return std::nullopt;
  return c->nonce;
}

// ---------------------------------------------------------------------------
// Demux
// ---------------------------------------------------------------------------

std::string KcpV2Demux::EndpointKey(const Endpoint& endpoint) const {
  return endpoint.ToString();
}

KcpV2Demux::Session* KcpV2Demux::Find(std::uint64_t conv) {
  auto it = sessions_.find(conv);
  return it == sessions_.end() ? nullptr : &it->second;
}
const KcpV2Demux::Session* KcpV2Demux::Find(std::uint64_t conv) const {
  auto it = sessions_.find(conv);
  return it == sessions_.end() ? nullptr : &it->second;
}

Result<void> KcpV2Demux::AddSession(KcpV2SessionOptions config) {
  if (config.conv == 0) return Error(UV_EINVAL);
  if (sessions_.find(config.conv) != sessions_.end()) return Error(UV_EEXIST);
  if (!EndpointIsValidForAad(config.local)) return Error(UV_EINVAL);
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
    KcpV2ControlMessage challenge;
    challenge.cmd = kKcpV2CmdPathChallenge;
    challenge.conv = conv;
    challenge.nonce = LoadLe64(nonce_bytes.data());
    auto encoded = EncodeKcpV2Control(challenge);
    if (!encoded) return;
    if (challenge_sender_) {
      challenge_sender_(dst, std::span<const std::uint8_t>(
                                 reinterpret_cast<const std::uint8_t*>(encoded->data()),
                                 encoded->size()));
    }
  };
  session.path = std::make_unique<KcpV2PathValidator>(config.path_options, std::move(sender));
  if (config.current_path.valid()) {
    session.path->SetCurrentPath(config.current_path);
  }
  sessions_.emplace(config.conv, std::move(session));
  return Result<void>();
}

bool KcpV2Demux::RemoveSession(std::uint64_t conv) { return sessions_.erase(conv) != 0; }

std::optional<KcpV2SessionInfo> KcpV2Demux::FindSession(std::uint64_t conv) const {
  const Session* s = Find(conv);
  if (s == nullptr) return std::nullopt;
  KcpV2SessionInfo info;
  info.conv = conv;
  info.ciphertext = s->config.ciphertext;
  info.local = s->config.local;
  info.current_path = s->path ? s->path->current_path() : s->config.current_path;
  return info;
}

std::size_t KcpV2Demux::SessionCount() const { return sessions_.size(); }

std::uint64_t KcpV2Demux::AuthFailureCount(const Endpoint& src) const {
  const auto it = auth_fail_by_source_.find(EndpointKey(src));
  return it == auth_fail_by_source_.end() ? 0 : it->second;
}

void KcpV2Demux::RecordPathStats(const KcpV2PathValidator& validator, std::uint64_t /*now_ms*/) {
  const auto s = validator.stats();
  stats_.path_challenge_ok = s.challenge_ok;
  stats_.path_challenge_fail = s.challenge_fail;
  stats_.path_amplification_denied = s.amplification_denied;
}

void KcpV2Demux::OnDatagram(std::span<const std::uint8_t> datagram, const Endpoint& src,
                            const Endpoint& dst, std::uint64_t now_ms) {
  ++stats_.packets_in;
  // 1. Basic length gate: a non-control frame shorter than the 29-byte v2 data
  // header is dropped immediately. Control frames are checked by their fixed
  // magic first because a minimal PING (22 bytes) is shorter than 29.
  if (datagram.size() < kKcpV2HeaderSize && !IsKcpV2Control(datagram)) {
    ++stats_.short_packet;
    return;
  }

  // 2. Control frames are fixed-layout and never carry the 29-byte data header.
  if (IsKcpV2Control(datagram)) {
    auto control = DecodeKcpV2Control(datagram);
    if (!control) {
      ++stats_.malformed;
      return;
    }
    if (control->cmd == kKcpV2CmdPing) {
      if (negotiation_) {
        auto pong = negotiation_(datagram, src, now_ms);
        if (pong && reply_) {
          reply_(src, std::span<const std::uint8_t>(
                           reinterpret_cast<const std::uint8_t*>(pong->data()), pong->size()));
        }
      }
      return;
    }
    if (control->cmd == kKcpV2CmdPathResponse) {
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
    if (control->cmd == kKcpV2CmdPathChallenge) {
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
        KcpV2ControlMessage response;
        response.cmd = kKcpV2CmdPathResponse;
        response.conv = control->conv;
        response.nonce = control->nonce;
        auto encoded = EncodeKcpV2Control(response);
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
  KcpV2Header header;
  if (!DecodeKcpV2Header(datagram, &header)) {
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
  KcpV2DecodedFrame decoded;
  if (session->config.ciphertext) {
    auto opened = DecodeKcpV2Frame(datagram, src, dst, session->config.frame);
    if (!opened) {
      ++stats_.aead_fail;
      auth_fail_by_source_[EndpointKey(src)] += 1;
      stats_.auth_fail_sources = auth_fail_by_source_.size();
      return;
    }
    decoded = std::move(*opened);
  } else {
    auto opened = DecodeKcpV2Frame(datagram, src, dst, session->config.frame);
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

void KcpV2Demux::Sweep(std::uint64_t now_ms) {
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

KcpV2Stats KcpV2Demux::stats() const {
  KcpV2Stats copy = stats_;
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