// uvpp - KCP sessions over shared UdpMainSocket + optional built-in FEC (v4.08).
// SPDX-License-Identifier: MIT

#include <uvpp/p2p_kcp.h>
#include <uvpp/clock.h>
#include <uvpp/p2p_wire.h>
#include <uvpp/timer.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION && \
    defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

#include <uv.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <unordered_set>
#include <utility>

namespace uvpp {
namespace p2p {
namespace {

constexpr std::uint8_t kFecMagic[4] = {'U', 'F', 'E', 'C'};
constexpr std::size_t kFecHeaderBytes = 24;
constexpr std::size_t kFecMaxPendingGroups = 64;
constexpr std::size_t kFecDeliveredWindow = 128;
constexpr std::uint32_t kFecMaxGroupAge = 64;
constexpr char kFecAadDomain[] = "uvpp-kcp-fec-aad-v1";

std::uint32_t LoadLe32(std::span<const std::uint8_t> bytes) noexcept {
  return static_cast<std::uint32_t>(bytes[0]) |
         (static_cast<std::uint32_t>(bytes[1]) << 8) |
         (static_cast<std::uint32_t>(bytes[2]) << 16) |
         (static_cast<std::uint32_t>(bytes[3]) << 24);
}
bool IsFecBody(std::span<const std::uint8_t> body) noexcept {
  return body.size() >= kFecHeaderBytes && body[4] == 'U' && body[5] == 'F' &&
         body[6] == 'E' && body[7] == 'C';
}
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
std::uint16_t LoadLe16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}
std::uint32_t LoadLe32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}
void StoreLe16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFF);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}
void StoreLe32(std::uint8_t* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & 0xFF);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
}
void AppendLe16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}
void AppendLe32(std::string* out, std::uint32_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
  out->push_back(static_cast<char>((v >> 16) & 0xFF));
  out->push_back(static_cast<char>((v >> 24) & 0xFF));
}
#endif  // UVPP_HAS_KCP_FEC

Result<std::uint32_t> RandomConv() {
  std::uint32_t conv = 0;
  for (int attempt = 0; attempt < 4; ++attempt) {
    std::uint32_t raw = 0;
    if (uv_random(nullptr, nullptr, &raw, sizeof(raw), 0, nullptr) != 0) {
      return Error(UV_EIO);
    }
    conv = raw & 0x7FFFFFFFu;
    if (conv != 0) return conv;
  }
  return Error(UV_EIO);
}

Result<void> ValidateFecOptions(const P2pKcpFecOptions& options) {
  if (!options.enabled) return Result<void>{};
  if (options.data_shards < 2 || options.data_shards > 8) return Error(UV_EINVAL);
  if (options.parity_shards != 1) return Error(UV_ENOTSUP);
  if (options.max_shard_bytes < 64 || options.max_shard_bytes > 1400) {
    return Error(UV_EINVAL);
  }
  if (options.flush_interval.count() <= 0) return Error(UV_EINVAL);
  return Result<void>{};
}

#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
std::string BuildFecAad(std::uint32_t conv, std::uint32_t group_id,
                        std::uint16_t shard_index, std::uint16_t data_shards,
                        std::uint16_t parity_shards) {
  std::string aad(kFecAadDomain);
  aad.push_back(static_cast<char>(1));  // version
  aad.push_back(static_cast<char>(0));  // flags
  AppendLe32(&aad, conv);
  AppendLe32(&aad, group_id);
  AppendLe16(&aad, shard_index);
  AppendLe16(&aad, data_shards);
  AppendLe16(&aad, parity_shards);
  return aad;
}

Result<std::string> MakeFecEnvelope(std::uint32_t conv, std::uint32_t group_id,
                                    std::uint16_t shard_index, std::uint16_t data_shards,
                                    std::uint16_t parity_shards,
                                    const std::shared_ptr<KcpAuthProvider>& provider,
                                    std::string_view session_key,
                                    std::span<const std::uint8_t> plaintext) {
  const std::string aad = BuildFecAad(conv, group_id, shard_index, data_shards, parity_shards);
  auto sealed = provider->Seal(plaintext, session_key, aad);
  if (!sealed) return Error(sealed.error());
  if (sealed->size() > 0xFFFFu) return Error(UV_E2BIG);
  std::string out(kFecHeaderBytes + sealed->size(), '\0');
  auto* p = reinterpret_cast<std::uint8_t*>(out.data());
  StoreLe32(p, conv);
  std::memcpy(p + 4, kFecMagic, sizeof(kFecMagic));
  p[8] = 1;  // version
  p[9] = 0;  // flags
  p[10] = 0;
  p[11] = 0;
  StoreLe32(p + 12, group_id);
  StoreLe16(p + 16, shard_index);
  StoreLe16(p + 18, data_shards);
  StoreLe16(p + 20, parity_shards);
  StoreLe16(p + 22, static_cast<std::uint16_t>(sealed->size()));
  std::memcpy(p + kFecHeaderBytes, sealed->data(), sealed->size());
  return out;
}

struct ParsedFecHeader {
  std::uint32_t conv = 0;
  std::uint32_t group_id = 0;
  std::uint16_t shard_index = 0;
  std::uint16_t data_shards = 0;
  std::uint16_t parity_shards = 0;
  std::uint16_t sealed_len = 0;
};

Result<ParsedFecHeader> ParseFecHeader(std::span<const std::uint8_t> body) {
  if (!IsFecBody(body)) return Error(UV_EINVAL);
  const auto* p = body.data();
  const std::uint8_t version = p[8];
  const std::uint8_t flags = p[9];
  const std::uint16_t reserved = LoadLe16(p + 10);
  if (version != 1 || flags != 0 || reserved != 0) return Error(UV_EPROTO);
  ParsedFecHeader h;
  h.conv = LoadLe32(p);
  h.group_id = LoadLe32(p + 12);
  h.shard_index = LoadLe16(p + 16);
  h.data_shards = LoadLe16(p + 18);
  h.parity_shards = LoadLe16(p + 20);
  h.sealed_len = LoadLe16(p + 22);
  if (h.sealed_len != body.size() - kFecHeaderBytes) return Error(UV_EPROTO);
  if (h.parity_shards != 1) return Error(UV_ENOTSUP);
  if (h.data_shards < 2 || h.data_shards > 8) return Error(UV_EPROTO);
  if (h.shard_index >= static_cast<std::uint16_t>(h.data_shards + h.parity_shards)) {
    return Error(UV_EPROTO);
  }
  return h;
}
#endif  // UVPP_HAS_KCP_FEC

}  // namespace

// ---------------------------------------------------------------------------
// FEC encoder (public helper, also used by P2pKcpHub)
// ---------------------------------------------------------------------------
Result<std::vector<std::string>> EncodeP2pKcpFecGroup(
    std::uint32_t conv, std::uint32_t group_id, const P2pKcpFecOptions& options,
    const std::shared_ptr<KcpAuthProvider>& provider, std::string_view session_token,
    std::span<const std::string_view> payloads) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  if (provider == nullptr || session_token.empty()) return Error(UV_EACCES);
  if (conv == 0) return Error(UV_EINVAL);
  auto opt_ok = ValidateFecOptions(options);
  if (!opt_ok) return Error(opt_ok.error());
  if (options.enabled == false) return Error(UV_EINVAL);
  const std::size_t n = payloads.size();
  if (n < 2 || n > options.data_shards) return Error(UV_EINVAL);
  std::size_t shard_size = 0;
  for (const auto& payload : payloads) {
    if (payload.empty() || payload.size() + 2 > options.max_shard_bytes) {
      return Error(UV_E2BIG);
    }
    shard_size = std::max(shard_size, payload.size() + 2);
  }
  auto key = provider->DeriveKey(session_token);
  if (!key || key->empty()) return Error(UV_EACCES);

  std::vector<std::string> data_plain(n);
  std::string parity(shard_size, '\0');
  for (std::size_t i = 0; i < n; ++i) {
    std::string padded(shard_size, '\0');
    StoreLe16(reinterpret_cast<std::uint8_t*>(padded.data()),
              static_cast<std::uint16_t>(payloads[i].size()));
    std::memcpy(padded.data() + 2, payloads[i].data(), payloads[i].size());
    for (std::size_t j = 0; j < shard_size; ++j) {
      parity[j] = static_cast<char>(static_cast<std::uint8_t>(parity[j]) ^
                                    static_cast<std::uint8_t>(padded[j]));
    }
    data_plain[i] = std::move(padded);
  }
  std::vector<std::string> bodies;
  bodies.reserve(n + 1);
  for (std::size_t i = 0; i < n; ++i) {
    auto body = MakeFecEnvelope(
        conv, group_id, static_cast<std::uint16_t>(i), static_cast<std::uint16_t>(n), 1,
        provider, *key,
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(data_plain[i].data()), data_plain[i].size()));
    if (!body) return Error(body.error());
    bodies.push_back(std::move(*body));
  }
  std::string parity_plain;
  parity_plain.reserve(2 + shard_size);
  AppendLe16(&parity_plain, static_cast<std::uint16_t>(shard_size));
  parity_plain.append(parity);
  auto parity_body = MakeFecEnvelope(
      conv, group_id, static_cast<std::uint16_t>(n), static_cast<std::uint16_t>(n), 1,
      provider, *key,
      std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(parity_plain.data()), parity_plain.size()));
  if (!parity_body) return Error(parity_body.error());
  bodies.push_back(std::move(*parity_body));
  return bodies;
#else
  (void)conv;
  (void)group_id;
  (void)options;
  (void)provider;
  (void)session_token;
  (void)payloads;
  return Error(UV_ENOTSUP);
#endif
}

// ---------------------------------------------------------------------------
// FEC decoder
// ---------------------------------------------------------------------------
struct P2pKcpFecDecoder::Group {
  Endpoint endpoint;
  std::uint16_t data_shards = 0;
  std::uint16_t parity_shards = 0;
  std::size_t shard_size = 0;
  std::vector<std::string> data;
  std::string parity;
  std::uint32_t data_received = 0;
  bool parity_received = false;
};

struct P2pKcpFecDecoder::Impl {
  std::uint32_t conv = 0;
  P2pKcpFecOptions options{};
  std::shared_ptr<KcpAuthProvider> provider;
  std::string session_key;
  P2pKcpFecStats stats{};
  std::map<std::uint32_t, Group> groups;
  bool has_max_group = false;
  std::uint32_t max_group_id = 0;
  std::deque<std::uint32_t> delivered_order;
  std::unordered_set<std::uint32_t> delivered_set;

  void RecordDelivered(std::uint32_t group_id) {
    delivered_set.insert(group_id);
    delivered_order.push_back(group_id);
    while (delivered_order.size() > kFecDeliveredWindow) {
      delivered_set.erase(delivered_order.front());
      delivered_order.pop_front();
    }
  }
  bool WasDelivered(std::uint32_t group_id) const {
    return delivered_set.find(group_id) != delivered_set.end();
  }
};

#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
namespace {

Result<void> ValidateShardPlaintext(std::size_t shard_size, std::size_t max_shard_bytes,
                                    const std::string& plaintext, std::size_t* data_len) {
  if (plaintext.size() < 2 || plaintext.size() > max_shard_bytes ||
      plaintext.size() != shard_size) {
    return Error(UV_EPROTO);
  }
  const std::uint16_t len = LoadLe16(reinterpret_cast<const std::uint8_t*>(plaintext.data()));
  if (len == 0 || static_cast<std::size_t>(len) + 2 > shard_size) return Error(UV_EPROTO);
  for (std::size_t i = 2 + len; i < shard_size; ++i) {
    if (plaintext[i] != '\0') return Error(UV_EPROTO);
  }
  *data_len = len;
  return Result<void>{};
}

}  // namespace
#endif

P2pKcpFecDecoder::P2pKcpFecDecoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
P2pKcpFecDecoder::~P2pKcpFecDecoder() = default;

Result<std::unique_ptr<P2pKcpFecDecoder>> P2pKcpFecDecoder::Create(
    std::uint32_t conv, const P2pKcpFecOptions& options,
    std::shared_ptr<KcpAuthProvider> provider, std::string_view session_token) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  auto opt_ok = ValidateFecOptions(options);
  if (!opt_ok) return Error(opt_ok.error());
  if (!options.enabled || conv == 0) return Error(UV_EINVAL);
  if (provider == nullptr || session_token.empty()) return Error(UV_EACCES);
  auto key = provider->DeriveKey(session_token);
  if (!key || key->empty()) return Error(UV_EACCES);
  auto impl = std::make_unique<Impl>();
  impl->conv = conv;
  impl->options = options;
  impl->provider = std::move(provider);
  impl->session_key = std::move(*key);
  return std::unique_ptr<P2pKcpFecDecoder>(new P2pKcpFecDecoder(std::move(impl)));
#else
  (void)conv;
  (void)options;
  (void)provider;
  (void)session_token;
  return Error(UV_ENOTSUP);
#endif
}

P2pKcpFecStats P2pKcpFecDecoder::stats() const noexcept {
  return impl_ ? impl_->stats : P2pKcpFecStats{};
}

std::size_t P2pKcpFecDecoder::pending_groups() const noexcept {
  return impl_ ? impl_->groups.size() : 0;
}

Result<std::vector<std::string>> P2pKcpFecDecoder::AddBody(
    const Endpoint& from, std::span<const std::uint8_t> body) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  if (!impl_ || impl_->provider == nullptr) return Error(UV_EACCES);
  auto parsed = ParseFecHeader(body);
  if (!parsed) {
    ++impl_->stats.malformed;
    return Error(parsed.error());
  }
  const ParsedFecHeader& h = *parsed;
  if (h.conv != impl_->conv || h.data_shards > impl_->options.data_shards ||
      h.shard_index >= static_cast<std::uint16_t>(h.data_shards + h.parity_shards)) {
    ++impl_->stats.malformed;
    return Error(UV_EPROTO);
  }
  // Bound before allocating/opening: sealed plaintext <= max_shard_bytes+2, tag 16.
  if (body.size() > kFecHeaderBytes + 2 + impl_->options.max_shard_bytes + 64) {
    ++impl_->stats.malformed;
    return Error(UV_E2BIG);
  }
  const std::string aad =
      BuildFecAad(h.conv, h.group_id, h.shard_index, h.data_shards, h.parity_shards);
  auto opened = impl_->provider->Open(body.subspan(kFecHeaderBytes), impl_->session_key, aad);
  if (!opened) {
    // Authentication failed: do not touch FEC group state or stats except the
    // dedicated rejection counter.
    ++impl_->stats.auth_failed;
    return Error(UV_EACCES);
  }
  ++impl_->stats.shards_received;

  // Replay window over monotonic group ids.
  if (impl_->has_max_group) {
    if (h.group_id < impl_->max_group_id &&
        impl_->max_group_id - h.group_id > kFecMaxGroupAge) {
      ++impl_->stats.replay_dropped;
      return std::vector<std::string>{};
    }
  } else {
    impl_->has_max_group = true;
    impl_->max_group_id = h.group_id;
  }
  if (h.group_id > impl_->max_group_id) impl_->max_group_id = h.group_id;
  if (impl_->WasDelivered(h.group_id)) {
    ++impl_->stats.replay_dropped;
    return std::vector<std::string>{};
  }

  auto it = impl_->groups.find(h.group_id);
  if (it == impl_->groups.end()) {
    if (impl_->groups.size() >= kFecMaxPendingGroups) {
      impl_->groups.erase(impl_->groups.begin());
    }
    Group fresh;
    fresh.endpoint = from;
    fresh.data_shards = h.data_shards;
    fresh.parity_shards = h.parity_shards;
    fresh.data.resize(h.data_shards);
    it = impl_->groups.emplace(h.group_id, std::move(fresh)).first;
  }
  Group& group = it->second;
  auto drop_group = [&](int status) -> Result<std::vector<std::string>> {
    impl_->groups.erase(it);
    ++impl_->stats.malformed;
    return Error(status);
  };
  if (group.data_shards != h.data_shards || group.parity_shards != h.parity_shards) {
    return drop_group(UV_EPROTO);
  }
  if (!(group.endpoint == from)) {
    // Never combine shards observed from different endpoints.
    ++impl_->stats.malformed;
    return Error(UV_EACCES);
  }

  const bool is_parity = h.shard_index == h.data_shards;
  if (is_parity) {
    if (opened->size() < 2) return drop_group(UV_EPROTO);
    const std::uint16_t shard_size = LoadLe16(reinterpret_cast<const std::uint8_t*>(opened->data()));
    if (shard_size < 2 || shard_size > impl_->options.max_shard_bytes ||
        opened->size() != static_cast<std::size_t>(shard_size) + 2) {
      return drop_group(UV_EPROTO);
    }
    if (group.shard_size != 0 && group.shard_size != shard_size) {
      return drop_group(UV_EPROTO);
    }
    group.shard_size = shard_size;
    if (!group.parity_received) {
      group.parity.assign(opened->data() + 2, shard_size);
      group.parity_received = true;
    }
  } else {
    if (opened->size() < 2 || opened->size() > impl_->options.max_shard_bytes) {
      return drop_group(UV_E2BIG);
    }
    if (group.shard_size != 0 && group.shard_size != opened->size()) {
      return drop_group(UV_EPROTO);
    }
    std::size_t data_len = 0;
    auto ok = ValidateShardPlaintext(opened->size(), impl_->options.max_shard_bytes, *opened,
                                     &data_len);
    if (!ok) return drop_group(ok.error());
    (void)data_len;
    group.shard_size = opened->size();
    if (group.data[h.shard_index].empty()) {
      group.data[h.shard_index] = *opened;
      ++group.data_received;
    }
  }

  const bool all_data = group.data_received == group.data_shards;
  const bool recoverable = group.parity_received && group.shard_size != 0 &&
                           group.data_received + 1 == group.data_shards;
  if (!all_data && !recoverable) return std::vector<std::string>{};
  if (group.shard_size == 0) return drop_group(UV_EPROTO);
  if (!all_data) {
    // Find the single missing data shard and XOR it out of the parity shard.
    std::size_t missing = group.data_shards;
    for (std::size_t i = 0; i < group.data_shards; ++i) {
      if (group.data[i].empty()) {
        missing = i;
        break;
      }
    }
    if (missing == group.data_shards || group.parity.size() != group.shard_size) {
      return drop_group(UV_EPROTO);
    }
    std::string recovered = group.parity;
    for (std::size_t i = 0; i < group.data_shards; ++i) {
      if (i == missing) continue;
      if (group.data[i].size() != group.shard_size) return drop_group(UV_EPROTO);
      for (std::size_t j = 0; j < group.shard_size; ++j) {
        recovered[j] = static_cast<char>(static_cast<std::uint8_t>(recovered[j]) ^
                                         static_cast<std::uint8_t>(group.data[i][j]));
      }
    }
    std::size_t data_len = 0;
    auto ok = ValidateShardPlaintext(group.shard_size, impl_->options.max_shard_bytes, recovered,
                                     &data_len);
    if (!ok) return drop_group(ok.error());
    group.data[missing] = std::move(recovered);
    ++impl_->stats.shards_recovered;
  }
  std::vector<std::string> payloads;
  payloads.reserve(group.data_shards);
  for (std::size_t i = 0; i < group.data_shards; ++i) {
    const std::string& plain = group.data[i];
    if (plain.size() < 2) return drop_group(UV_EPROTO);
    const std::uint16_t len = LoadLe16(reinterpret_cast<const std::uint8_t*>(plain.data()));
    if (len == 0 || static_cast<std::size_t>(len) + 2 > plain.size()) {
      return drop_group(UV_EPROTO);
    }
    payloads.emplace_back(plain.data() + 2, len);
  }
  impl_->groups.erase(it);
  impl_->RecordDelivered(h.group_id);
  ++impl_->stats.groups_delivered;
  return payloads;
#else
  (void)from;
  (void)body;
  return Error(UV_ENOTSUP);
#endif
}

// ---------------------------------------------------------------------------
// Transport / Hub
// ---------------------------------------------------------------------------
struct P2pKcpHub::TimerOpaque {
  std::shared_ptr<Timer> timer;
};

P2pKcpTransport::~P2pKcpTransport() = default;

std::uint32_t P2pKcpTransport::conv() const noexcept {
  return stream_ ? stream_->conv() : 0;
}

Endpoint P2pKcpTransport::peer_endpoint() const {
  return stream_ ? stream_->peer_endpoint() : Endpoint{};
}

KcpMigrationStats P2pKcpTransport::migration_stats() const {
  return stream_ ? stream_->migration_stats() : KcpMigrationStats{};
}

P2pKcpFecStats P2pKcpTransport::fec_stats() const noexcept {
  P2pKcpFecStats out = fec_out_stats_;
  if (fec_decoder_) {
    const auto in = fec_decoder_->stats();
    out.shards_received = in.shards_received;
    out.auth_failed = in.auth_failed;
    out.malformed = in.malformed;
    out.replay_dropped = in.replay_dropped;
    out.groups_delivered = in.groups_delivered;
    out.shards_recovered = in.shards_recovered;
  }
  return out;
}

std::size_t P2pKcpTransport::WriteQueueSize() const noexcept {
  return stream_ ? stream_->WriteQueueSize() : 0;
}

void P2pKcpTransport::Feed(const Endpoint& from, std::span<const std::uint8_t> datagram) {
  if (stream_) (void)stream_->Feed(datagram, from);
}

Result<std::vector<std::string>> P2pKcpTransport::FeedFec(
    const Endpoint& from, std::span<const std::uint8_t> body) {
  if (!fec_enabled_ || !fec_decoder_) return Error(UV_ENOTSUP);
  auto payloads = fec_decoder_->AddBody(from, body);
  if (!payloads) return Error(payloads.error());
  for (const auto& payload : *payloads) {
    if (stream_) {
      (void)stream_->Feed(
          std::span<const std::uint8_t>(
              reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()),
          from);
    }
  }
  return payloads;
}

Result<std::shared_ptr<P2pKcpHub>> P2pKcpHub::Create(Loop* loop,
                                                     std::shared_ptr<UdpMainSocket> socket) {
  if (loop == nullptr || socket == nullptr || !socket->bound()) return Error(UV_EINVAL);
  auto hub = std::shared_ptr<P2pKcpHub>(new P2pKcpHub(loop, std::move(socket)));
  std::weak_ptr<P2pKcpHub> weak = hub;
  hub->socket_->SetSink(UvnpMsgType::kKcpPayload,
                        [weak](const Endpoint& from, std::span<const std::uint8_t> packet) {
                          if (auto self = weak.lock()) self->Feed(from, packet);
                        });
  return hub;
}

P2pKcpHub::~P2pKcpHub() {
  if (fec_timer_ && fec_timer_->timer) fec_timer_->timer->Stop();
  fec_timer_.reset();
}

int P2pKcpHub::EnsureFecTimer() {
  if (fec_timer_ && fec_timer_->timer) return 0;
  int error = 0;
  auto timer = Timer::Create(loop_, &error);
  if (!timer) return error != 0 ? error : UV_ENOMEM;
  std::weak_ptr<P2pKcpHub> weak = shared_from_this();
  if (auto rc = timer->Start(std::chrono::milliseconds(10), std::chrono::milliseconds(10),
                             [weak]() {
                               if (auto self = weak.lock()) self->FlushAllFec();
                             });
      rc < 0) {
    return rc;
  }
  fec_timer_ = std::make_shared<TimerOpaque>();
  fec_timer_->timer = std::move(timer);
  return 0;
}

void P2pKcpHub::FlushFec(P2pKcpTransport& transport, const Endpoint& to) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  if (transport.fec_pending_.empty()) return;
  const std::weak_ptr<UdpMainSocket> weak_socket = socket_;
  auto send_body = [&](const std::string& body) {
    auto sock = weak_socket.lock();
    if (!sock) return;
    auto packet = EncodeUvnpPacket(UvnpMsgType::kKcpPayload, transport.udp_session_id_, 0,
                                   std::span<const std::uint8_t>(
                                       reinterpret_cast<const std::uint8_t*>(body.data()),
                                       body.size()));
    if (packet) (void)sock->SendPacket(to, *packet);
  };
  if (transport.fec_pending_.size() == 1) {
    // A lone datagram has nothing to XOR with: send the raw KCP body so a
    // single-packet write never pays FEC duplication overhead.
    send_body(transport.fec_pending_[0]);
    transport.fec_pending_.clear();
    transport.fec_pending_since_ns_ = 0;
    return;
  }
  std::vector<std::string_view> views;
  views.reserve(transport.fec_pending_.size());
  for (const auto& p : transport.fec_pending_) views.push_back(p);
  auto bodies = EncodeP2pKcpFecGroup(transport.conv(), transport.fec_next_group_id_++,
                                     transport.fec_options_, transport.fec_provider_,
                                     transport.fec_session_token_, views);
  transport.fec_pending_.clear();
  transport.fec_pending_since_ns_ = 0;
  if (!bodies) {
    ++transport.fec_out_stats_.malformed;
    return;
  }
  for (const auto& body : *bodies) send_body(body);
  ++transport.fec_out_stats_.groups_sent;
  transport.fec_out_stats_.shards_sent += bodies->size();
#else
  (void)transport;
  (void)to;
#endif
}

void P2pKcpHub::FlushAllFec() {
  const std::uint64_t now = MonotonicNanos();
  std::vector<std::pair<std::uint32_t, Endpoint>> flush;
  for (auto& [conv, weak] : sessions_) {
    auto transport = weak.lock();
    if (!transport || !transport->fec_enabled_ || transport->fec_pending_.empty()) continue;
    const auto interval_ns =
        static_cast<std::uint64_t>(transport->fec_options_.flush_interval.count()) * 1000000ull;
    if (transport->fec_pending_.size() >= transport->fec_options_.data_shards ||
        now - transport->fec_pending_since_ns_ >= interval_ns) {
      flush.emplace_back(conv, transport->peer_endpoint());
    }
  }
  for (const auto& [conv, to] : flush) {
    auto it = sessions_.find(conv);
    if (it == sessions_.end()) continue;
    auto transport = it->second.lock();
    if (transport) FlushFec(*transport, to);
  }
}

int P2pKcpHub::SendKcpDatagram(std::uint32_t conv, const Endpoint& to,
                               std::span<const std::uint8_t> datagram) {
  auto it = sessions_.find(conv);
  auto transport = it == sessions_.end() ? nullptr : it->second.lock();
  if (!transport || !socket_) return UV_ENOTCONN;
  if (transport->fec_enabled_) {
    transport->fec_pending_.emplace_back(reinterpret_cast<const char*>(datagram.data()),
                                         datagram.size());
    if (transport->fec_pending_.size() == 1) {
      transport->fec_pending_since_ns_ = MonotonicNanos();
    }
    if (transport->fec_pending_.size() >= transport->fec_options_.data_shards) {
      FlushFec(*transport, to);
    }
    return 0;
  }
  auto packet = EncodeUvnpPacket(UvnpMsgType::kKcpPayload, transport->udp_session_id_, 0,
                                 datagram);
  if (!packet) return packet.error();
  return socket_->SendPacket(to, *packet);
}

Result<std::shared_ptr<P2pKcpTransport>> P2pKcpHub::Open(P2pKcpOptions options) {
  if (loop_ == nullptr || socket_ == nullptr || !options.peer.valid()) {
    return Error(UV_EINVAL);
  }
  if (options.migration.payload_auth) {
    if (options.provider == nullptr) return Error(UV_EINVAL);
    if (options.session_token.empty()) return Error(UV_EACCES);
  }
  if (auto fec_ok = ValidateFecOptions(options.fec); !fec_ok) {
    return Error(fec_ok.error());
  }
  if (options.fec.enabled) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
    if (!options.migration.payload_auth) return Error(UV_EACCES);
#else
    return Error(UV_ENOTSUP);
#endif
  }
  std::uint32_t conv = options.conv;
  if (conv == 0) {
    auto generated = RandomConv();
    if (!generated) return Error(generated.error());
    conv = *generated;
  }
  if (auto it = sessions_.find(conv); it != sessions_.end() && !it->second.expired()) {
    return Error(UV_EADDRINUSE);
  }

  auto registry = options.registry;
  bool registry_activated = false;
  if (registry) {
    auto activated = registry->ActivateNegotiated(conv, options.peer_id, options.session_tag,
                                                   options.session_token);
    if (!activated) return Error(activated.error());
    registry_activated = true;
  }
  auto provider_copy = options.provider;
  auto fec_options = options.fec;
  std::string token_copy = options.session_token;
  std::unique_ptr<P2pKcpFecDecoder> decoder;
  if (fec_options.enabled) {
    auto created = P2pKcpFecDecoder::Create(conv, fec_options, provider_copy, token_copy);
    if (!created) {
      if (registry_activated) registry->ReleaseConv(conv);
      return Error(created.error());
    }
    decoder = std::move(*created);
    if (auto timer_rc = EnsureFecTimer(); timer_rc < 0) {
      if (registry_activated) registry->ReleaseConv(conv);
      return Error(timer_rc);
    }
  }

  std::weak_ptr<P2pKcpHub> weak_hub = shared_from_this();
  KcpDatagramSendFn send = [weak_hub, conv](const Endpoint& to,
                                            std::span<const std::uint8_t> datagram) -> int {
    auto hub = weak_hub.lock();
    if (!hub) return UV_ENOTCONN;
    return hub->SendKcpDatagram(conv, to, datagram);
  };
  auto stream = KcpStream::AdoptDatagramTransport(loop_, socket_->local_endpoint(), options.peer,
                                                  options.config, conv, std::move(send));
  if (!stream) {
    if (registry_activated) registry->ReleaseConv(conv);
    return Error(stream.error());
  }
  auto configured = (*stream)->ConfigureMigration(
      std::move(options.peer_id), std::move(options.session_token), options.session_tag,
      options.migration, std::move(options.provider));
  if (!configured) {
    (*stream)->Abort();
    if (registry_activated) registry->ReleaseConv(conv);
    return Error(configured.error());
  }
  if (registry) (*stream)->AttachConvRegistry(std::move(registry));
  auto transport = std::shared_ptr<P2pKcpTransport>(
      new P2pKcpTransport(shared_from_this(), std::move(*stream)));
  transport->udp_session_id_ = options.udp_session_id;
  transport->fec_enabled_ = fec_options.enabled;
  transport->fec_options_ = fec_options;
  transport->fec_provider_ = std::move(provider_copy);
  transport->fec_session_token_ = std::move(token_copy);
  transport->fec_decoder_ = std::move(decoder);
  sessions_[conv] = transport;
  return transport;
}

std::size_t P2pKcpHub::session_count() const noexcept {
  std::size_t count = 0;
  for (const auto& [conv, weak] : sessions_) {
    (void)conv;
    if (!weak.expired()) ++count;
  }
  return count;
}

void P2pKcpHub::Feed(const Endpoint& from, std::span<const std::uint8_t> packet) {
  ++stats_.datagrams;
  auto header = ParseUvnpHeader(packet);
  if (!header || header->version != kUvnpVersion2 ||
      header->type != static_cast<std::uint8_t>(UvnpMsgType::kKcpPayload)) {
    ++stats_.malformed;
    return;
  }
  const auto datagram = packet.subspan(kUvnpHeaderBytes, header->body_len);
  if (datagram.size() < 4) {
    ++stats_.malformed;
    return;
  }
  const std::uint32_t conv = LoadLe32(datagram);
  auto it = sessions_.find(conv);
  if (it == sessions_.end()) {
    ++stats_.unknown_conv;
    return;
  }
  auto transport = it->second.lock();
  if (!transport) {
    sessions_.erase(it);
    ++stats_.unknown_conv;
    return;
  }
  if (transport->fec_enabled_ && IsFecBody(datagram)) {
    auto payloads = transport->FeedFec(from, datagram);
    if (!payloads) {
      ++stats_.malformed;
      return;
    }
    stats_.delivered += payloads->size();
    return;
  }
  ++stats_.delivered;
  transport->Feed(from, datagram);
}

}  // namespace p2p
}  // namespace uvpp

#endif
