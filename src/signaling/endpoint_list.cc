// uvpp - EndpointList 实现（PLAN-SIGNALING §14 L4）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/endpoint_list.h>

#include <uvpp/core/error.h>
#include <uvpp/core/hash.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

namespace uvpp {
namespace signaling {
namespace {

constexpr std::size_t kMaxNodeIdLength = 128;
constexpr std::size_t kMaxRegionLength = 64;
constexpr std::size_t kMaxZoneLength = 64;
constexpr std::size_t kMaxIspLength = 64;
constexpr std::size_t kMaxHostLength = 255;
constexpr std::uint32_t kDefaultWeight = 100;
constexpr std::uint32_t kMaxWeight = 10000;

bool ValidText(std::string_view text, std::size_t limit, bool allow_empty) {
  if (text.empty()) return allow_empty;
  if (text.size() > limit) return false;
  for (char c : text) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc < 0x20 || uc == 0x7f || c == '=') return false;
  }
  return true;
}

void PutU32(std::string* out, std::uint32_t value) {
  out->push_back(static_cast<char>((value >> 24) & 0xff));
  out->push_back(static_cast<char>((value >> 16) & 0xff));
  out->push_back(static_cast<char>((value >> 8) & 0xff));
  out->push_back(static_cast<char>(value & 0xff));
}

void PutU64(std::string* out, std::uint64_t value) {
  PutU32(out, static_cast<std::uint32_t>(value >> 32));
  PutU32(out, static_cast<std::uint32_t>(value & 0xffffffffu));
}

void PutString(std::string* out, std::string_view value) {
  PutU32(out, static_cast<std::uint32_t>(value.size()));
  out->append(value);
}

std::string CanonicalPayload(const EndpointList& list) {
  std::string out;
  out.reserve(256);
  PutU64(&out, list.version);
  PutU32(&out, static_cast<std::uint32_t>(list.groups.size()));
  for (const auto& group : list.groups) {
    PutString(&out, group.region);
    PutString(&out, group.isp);
    PutU32(&out, static_cast<std::uint32_t>(group.endpoints.size()));
    for (const auto& rec : group.endpoints) {
      PutString(&out, rec.node_id);
      PutString(&out, rec.region);
      PutString(&out, rec.isp);
      PutString(&out, rec.zone);
      PutString(&out, rec.host);
      PutU32(&out, rec.port);
      PutU32(&out, rec.transport_mask);
      PutU32(&out, rec.weight);
      PutU64(&out, rec.list_version);
    }
  }
  return out;
}

std::string ToHex(std::string_view bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (char c : bytes) {
    const auto b = static_cast<unsigned char>(c);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

Result<std::string> Sha256Raw(std::string_view data) {
  const auto span = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(data.data()), data.size());
  return hash::Digest(hash::Algorithm::kSha256, span);
}

/// 用 core::hash 的 SHA-256 拼 RFC 2104 HMAC，不依赖 OpenSSL（所有构型可用）。
Result<std::string> HmacSha256Raw(std::string_view key, std::string_view data) {
  std::array<unsigned char, 64> block{};
  if (key.size() > block.size()) {
    auto hashed = Sha256Raw(key);
    if (!hashed) return hashed;
    std::memcpy(block.data(), hashed.value().data(),
                std::min(block.size(), hashed.value().size()));
  } else {
    std::memcpy(block.data(), key.data(), key.size());
  }
  std::string inner;
  inner.resize(block.size() + data.size());
  for (std::size_t i = 0; i < block.size(); ++i) {
    inner[i] = static_cast<char>(block[i] ^ 0x36);
  }
  if (!data.empty()) {
    std::memcpy(inner.data() + block.size(), data.data(), data.size());
  }
  auto inner_hash = Sha256Raw(inner);
  if (!inner_hash) return inner_hash;

  std::string outer;
  outer.resize(block.size() + inner_hash.value().size());
  for (std::size_t i = 0; i < block.size(); ++i) {
    outer[i] = static_cast<char>(block[i] ^ 0x5c);
  }
  std::memcpy(outer.data() + block.size(), inner_hash.value().data(),
              inner_hash.value().size());
  return Sha256Raw(outer);
}

bool ConstantTimeEqual(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
  }
  return diff == 0;
}

std::shared_ptr<const EndpointList> MakeSignedList(
    std::uint64_t version, std::vector<EndpointListGroup> groups,
    std::string_view hmac_key) {
  auto list = std::make_shared<EndpointList>();
  list->version = version;
  list->groups = std::move(groups);
  auto signature = SignEndpointList(*list, hmac_key);
  if (signature) list->signature = signature.value();
  return list;
}

const char* TransportSuffix(std::uint32_t bit) {
  switch (bit) {
    case kTransportFlagTlsTcp:
      return "tls_tcp";
    case kTransportFlagQuic:
      return "quic";
    case kTransportFlagWss:
      return "wss";
    default:
      return "unknown";
  }
}

wire::TransportType TransportTypeForBit(std::uint32_t bit) {
  switch (bit) {
    case kTransportFlagTlsTcp:
      return wire::TransportType::kTlsTcp;
    case kTransportFlagQuic:
      return wire::TransportType::kQuic;
    case kTransportFlagWss:
      return wire::TransportType::kWss;
    default:
      return wire::TransportType::kUnspecified;
  }
}

void AppendEndpointsForRecord(const EndpointListRecord& rec, std::uint32_t mask,
                              std::vector<wire::Endpoint>* out) {
  for (std::uint32_t bit : {kTransportFlagTlsTcp, kTransportFlagQuic,
                            kTransportFlagWss}) {
    if ((mask & bit) == 0) continue;
    wire::Endpoint ep;
    ep.endpoint_id = rec.node_id;
    ep.endpoint_id.push_back(':');
    ep.endpoint_id.append(TransportSuffix(bit));
    ep.host = rec.host;
    ep.port = rec.port;
    ep.transport = TransportTypeForBit(bit);
    ep.weight = rec.weight;
    ep.region = rec.region;
    ep.zone = rec.zone;
    ep.isp = rec.isp;
    ep.priority = 0;
    ep.expire_at_ms = 0;
    out->push_back(std::move(ep));
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// 键与记录
// ---------------------------------------------------------------------------

std::string EndpointListKeys::Endpoints(std::string_view region) const {
  std::string out = prefix;
  out.append(":endpoints:");
  out.append(region);
  return out;
}

bool EndpointListRecord::operator==(const EndpointListRecord& other) const noexcept {
  return node_id == other.node_id && region == other.region && isp == other.isp &&
         zone == other.zone && host == other.host && port == other.port &&
         transport_mask == other.transport_mask && weight == other.weight &&
         list_version == other.list_version;
}

// ---------------------------------------------------------------------------
// EndpointList 查询
// ---------------------------------------------------------------------------

bool EndpointList::empty() const noexcept {
  for (const auto& g : groups) {
    if (!g.endpoints.empty()) return false;
  }
  return true;
}

std::vector<EndpointListRecord> EndpointList::Records() const {
  std::vector<EndpointListRecord> out;
  for (const auto& g : groups) {
    out.insert(out.end(), g.endpoints.begin(), g.endpoints.end());
  }
  return out;
}

const EndpointListGroup* EndpointList::FindGroup(std::string_view region,
                                                 std::string_view isp) const {
  for (const auto& g : groups) {
    if (g.region == region && g.isp == isp) return &g;
  }
  return nullptr;
}

std::vector<wire::Endpoint> EndpointList::Endpoints(
    std::string_view region, std::string_view isp,
    std::uint32_t required_transport_mask) const {
  std::vector<wire::Endpoint> out;
  const auto* group = FindGroup(region, isp);
  if (group == nullptr) return out;
  for (const auto& rec : group->endpoints) {
    auto mask = rec.transport_mask;
    if (required_transport_mask != 0) {
      mask &= required_transport_mask;
      if (mask == 0) continue;
    }
    AppendEndpointsForRecord(rec, mask, &out);
  }
  return out;
}

std::vector<wire::Endpoint> EndpointList::AllEndpoints(
    std::uint32_t required_transport_mask) const {
  std::vector<wire::Endpoint> out;
  for (const auto& g : groups) {
    for (const auto& rec : g.endpoints) {
      auto mask = rec.transport_mask;
      if (required_transport_mask != 0) {
        mask &= required_transport_mask;
        if (mask == 0) continue;
      }
      AppendEndpointsForRecord(rec, mask, &out);
    }
  }
  return out;
}

std::optional<EndpointListRecord> EndpointList::Select(
    std::string_view region, std::string_view isp, std::uint64_t random,
    std::uint32_t required_transport_mask) const {
  const auto* group = FindGroup(region, isp);
  if (group == nullptr) return std::nullopt;
  std::uint64_t total = 0;
  for (const auto& rec : group->endpoints) {
    if (rec.weight == 0) continue;
    if (required_transport_mask != 0 &&
        (rec.transport_mask & required_transport_mask) == 0) {
      continue;
    }
    total += rec.weight;
  }
  if (total == 0) return std::nullopt;
  std::uint64_t slot = random % total;
  for (const auto& rec : group->endpoints) {
    if (rec.weight == 0) continue;
    if (required_transport_mask != 0 &&
        (rec.transport_mask & required_transport_mask) == 0) {
      continue;
    }
    if (slot < rec.weight) return rec;
    slot -= rec.weight;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// 签名
// ---------------------------------------------------------------------------

Result<std::string> SignEndpointList(const EndpointList& list,
                                      std::string_view hmac_key) {
  if (hmac_key.empty()) return Result<std::string>{Error(UV_EINVAL)};
  auto raw = HmacSha256Raw(hmac_key, CanonicalPayload(list));
  if (!raw) return raw;
  return ToHex(raw.value());
}

bool VerifyEndpointListSignature(const EndpointList& list,
                                 std::string_view hmac_key) {
  if (hmac_key.empty() || list.signature.size() != 64) return false;
  auto expected = SignEndpointList(list, hmac_key);
  if (!expected) return false;
  return ConstantTimeEqual(list.signature, expected.value());
}

// ---------------------------------------------------------------------------
// Publisher
// ---------------------------------------------------------------------------

Result<std::shared_ptr<EndpointListPublisher>> EndpointListPublisher::Create(
    std::string_view hmac_key, EndpointListPublisherOptions options) {
  if (hmac_key.empty()) return Result<std::shared_ptr<EndpointListPublisher>>{
      Error(UV_EINVAL)};
  auto initial = MakeSignedList(0, {}, hmac_key);
  if (initial->signature.empty()) {
    return Result<std::shared_ptr<EndpointListPublisher>>{Error(UV_EIO)};
  }
  return std::shared_ptr<EndpointListPublisher>{new EndpointListPublisher(
      std::string(hmac_key), std::move(options), std::move(initial))};
}

EndpointListPublisher::EndpointListPublisher(
    std::string hmac_key, EndpointListPublisherOptions options,
    std::shared_ptr<const EndpointList> initial)
    : hmac_key_(std::move(hmac_key)),
      options_(std::move(options)),
      current_(std::move(initial)) {}

Result<void> EndpointListPublisher::OnChange(ChangeCallback callback) {
  if (!callback) return Result<void>{Error(UV_EINVAL)};
  callbacks_.push_back(std::move(callback));
  return Result<void>{};
}

std::optional<wire::ConfigPush> EndpointListPublisher::ConfigPushFor(
    std::uint64_t known_version) const {
  if (!current_ || known_version >= current_->version) return std::nullopt;
  wire::ConfigPush push;
  push.endpoint_list_version = current_->version;
  push.endpoints = current_->AllEndpoints();
  push.heartbeat_interval_sec = options_.heartbeat_interval_sec;
  push.tenant_config = options_.tenant_config;
  return push;
}

Result<EndpointListUpdate> EndpointListPublisher::Publish(
    std::vector<EndpointListEntry> entries) {
  std::vector<EndpointListRecord> records;
  records.reserve(entries.size());
  std::set<std::string, std::less<>> seen_ids;
  for (auto& entry : entries) {
    if (entry.state != EndpointListState::kReady) continue;  // DRAINING/OFFLINE 摘除
    if (!ValidText(entry.node_id, kMaxNodeIdLength, false) ||
        !ValidText(entry.region, kMaxRegionLength, true) ||
        !ValidText(entry.isp, kMaxIspLength, true) ||
        !ValidText(entry.zone, kMaxZoneLength, true) ||
        !ValidText(entry.host, kMaxHostLength, false) || entry.port == 0 ||
        entry.port > 65535) {
      return Result<EndpointListUpdate>{Error(UV_EINVAL)};
    }
    const auto mask =
        entry.transport_mask == 0 ? kTransportFlagTlsTcp : entry.transport_mask;
    if ((mask & ~kTransportFlagsAll) != 0) {
      return Result<EndpointListUpdate>{Error(UV_EINVAL)};
    }
    if (entry.weight == 0 || entry.weight > kMaxWeight) {
      return Result<EndpointListUpdate>{Error(UV_EINVAL)};
    }
    if (!seen_ids.insert(entry.node_id).second) {
      return Result<EndpointListUpdate>{Error(UV_EINVAL)};
    }
    EndpointListRecord record;
    record.node_id = std::move(entry.node_id);
    record.region = std::move(entry.region);
    record.isp = std::move(entry.isp);
    record.zone = std::move(entry.zone);
    record.host = std::move(entry.host);
    record.port = entry.port;
    record.transport_mask = mask;
    record.weight = entry.weight;
    record.list_version = entry.list_version;
    records.push_back(std::move(record));
  }

  std::sort(records.begin(), records.end(),
            [](const EndpointListRecord& a, const EndpointListRecord& b) {
              if (a.region != b.region) return a.region < b.region;
              if (a.isp != b.isp) return a.isp < b.isp;
              return a.node_id < b.node_id;
            });

  std::vector<EndpointListGroup> groups;
  for (auto& rec : records) {
    if (groups.empty() || groups.back().region != rec.region ||
        groups.back().isp != rec.isp) {
      EndpointListGroup group;
      group.region = rec.region;
      group.isp = rec.isp;
      groups.push_back(std::move(group));
    }
    groups.back().endpoints.push_back(std::move(rec));
  }

  const auto old_records = current_->Records();
  std::vector<EndpointListRecord> flat;
  for (const auto& g : groups) {
    flat.insert(flat.end(), g.endpoints.begin(), g.endpoints.end());
  }
  if (flat == old_records) {
    return EndpointListUpdate{current_, false, std::nullopt};
  }
  if (current_->version == std::numeric_limits<std::uint64_t>::max()) {
    return Result<EndpointListUpdate>{Error(UV_EOVERFLOW)};
  }

  const auto new_version = current_->version + 1;
  auto next = MakeSignedList(new_version, std::move(groups), hmac_key_);
  if (next->signature.empty()) {
    return Result<EndpointListUpdate>{Error(UV_EIO)};
  }
  wire::ConfigPush push;
  push.endpoint_list_version = next->version;
  push.endpoints = next->AllEndpoints();
  push.heartbeat_interval_sec = options_.heartbeat_interval_sec;
  push.tenant_config = options_.tenant_config;

  current_ = next;
  const auto callbacks = callbacks_;
  for (const auto& cb : callbacks) {
    cb(*current_, push);
  }
  return EndpointListUpdate{current_, true, std::move(push)};
}

}  // namespace signaling
}  // namespace uvpp
