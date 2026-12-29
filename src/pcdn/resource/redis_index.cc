// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/redis_index.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/pcdn/resource/wire_proto.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#include <uvpp/pcdn/resource/resource_codec.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

constexpr char kCrlf[] = "\r\n";

/// TLV tag 常量集中在这里，只在本文件出现一次。
namespace tag {
// §4.2 file meta
constexpr std::uint16_t kMetaVersion = 0x0001;
constexpr std::uint16_t kMetaDigest = 0x0002;
constexpr std::uint16_t kMetaTotalSize = 0x0003;
constexpr std::uint16_t kMetaBlockSize = 0x0004;
constexpr std::uint16_t kMetaPieceSize = 0x0005;
constexpr std::uint16_t kMetaBlockCount = 0x0006;
constexpr std::uint16_t kMetaStatus = 0x0007;
constexpr std::uint16_t kMetaCreatedAt = 0x0008;
constexpr std::uint16_t kMetaUpdatedAt = 0x0009;
constexpr std::uint16_t kMetaContentRoot = 0x000A;
constexpr std::uint16_t kMetaCatalogRef = 0x000B;
// §4.3 block value
constexpr std::uint16_t kBlockVersion = 0x0001;
constexpr std::uint16_t kBlockDigest = 0x0002;
constexpr std::uint16_t kBlockId = 0x0003;
constexpr std::uint16_t kBlockTotalSize = 0x0004;
constexpr std::uint16_t kBlockSha256 = 0x0005;
constexpr std::uint16_t kBlockStatus = 0x0006;
constexpr std::uint16_t kBlockCreatedAt = 0x0007;
constexpr std::uint16_t kBlockUpdatedAt = 0x0008;
constexpr std::uint16_t kBlockReplicaCount = 0x0009;
constexpr std::uint16_t kBlockReplica = 0x000A;
constexpr std::uint16_t kBlockManifestRef = 0x000B;
constexpr std::uint16_t kBlockContentRoot = 0x000C;
constexpr std::uint16_t kBlockScheduleHint = 0x000D;
constexpr std::uint16_t kBlockConfirmedAt = 0x000E;
// §4.4 replica
constexpr std::uint16_t kReplicaNodeId = 0x0101;
constexpr std::uint16_t kReplicaEndpointRef = 0x0102;
constexpr std::uint16_t kReplicaState = 0x0103;
constexpr std::uint16_t kReplicaReportedHash = 0x0104;
constexpr std::uint16_t kReplicaLastReportAt = 0x0105;
constexpr std::uint16_t kReplicaLoad = 0x0106;
constexpr std::uint16_t kReplicaWeight = 0x0107;
constexpr std::uint16_t kReplicaPriority = 0x0108;
constexpr std::uint16_t kReplicaCapabilities = 0x0109;
constexpr std::uint16_t kReplicaVerified = 0x010A;
constexpr std::uint16_t kReplicaEndpointType = 0x010B;
constexpr std::uint16_t kReplicaZoneRef = 0x010C;
}  // namespace tag

std::span<const std::uint8_t> Bytes(const Digest& digest) {
  return std::span<const std::uint8_t>(digest.data(), digest.size());
}

bool ToDigest(std::span<const std::uint8_t> in, Digest* out) {
  if (in.size() != kDigestBytes) {
    return false;
  }
  std::memcpy(out->data(), in.data(), kDigestBytes);
  return true;
}

std::string AsString(std::span<const std::uint8_t> in) {
  return std::string(reinterpret_cast<const char*>(in.data()), in.size());
}

/// 值里 block/total_size 自洽检查：越界 block_id 说明条目写错了文件，必须拒。
bool LayoutAccepts(std::uint64_t total_size, std::uint32_t block_id) {
  auto blocks = BlockLayout::Count(total_size);
  return blocks && block_id < *blocks;
}

}  // namespace

// ---------------------------------------------------------------------------
// 键空间
// ---------------------------------------------------------------------------

namespace {

bool IsLowerHex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool DecodeLowerHex(std::string_view hex, Digest& out) {
  if (hex.size() != kKeyHexDigestSize) {
    return false;
  }
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;  // 大写 hex 与任何非 [0-9a-f] 一律拒绝
  };
  for (std::size_t i = 0; i < kDigestBytes; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return true;
}

}  // namespace

std::string BlockKey(const Digest& file_id_sha256, std::uint32_t block_id) {
  std::string key;
  key.reserve(kBlockKeyPrefix.size() + kKeyHexDigestSize + 1 + 10);
  key.append(kBlockKeyPrefix);
  key.append(FormatDigestHex(file_id_sha256));
  key.push_back('.');
  key.append(std::to_string(block_id));
  return key;
}

std::string FileMetaKey(const Digest& file_id_sha256) {
  std::string key;
  key.reserve(kFileMetaKeyPrefix.size() + kKeyHexDigestSize);
  key.append(kFileMetaKeyPrefix);
  key.append(FormatDigestHex(file_id_sha256));
  return key;
}

Result<BlockKeyParts> ParseBlockKey(std::string_view key) {
  const std::size_t min_size = kBlockKeyPrefix.size() + kKeyHexDigestSize + 1 + 1;
  if (key.size() < min_size) {
    return Error(UV_EINVAL);
  }
  if (key.substr(0, kBlockKeyPrefix.size()) != kBlockKeyPrefix) {
    return Error(UV_EINVAL);
  }
  const auto hex_begin = kBlockKeyPrefix.size();
  BlockKeyParts parts;
  if (!DecodeLowerHex(key.substr(hex_begin, kKeyHexDigestSize), parts.file_id_sha256)) {
    return Error(UV_EINVAL);
  }
  const auto dot = hex_begin + kKeyHexDigestSize;
  if (key[dot] != '.') {
    return Error(UV_EINVAL);
  }
  const std::string_view digits = key.substr(dot + 1);
  if (digits.empty() || digits.size() > 10) {
    return Error(UV_EINVAL);
  }
  // 拒绝前导零与非十进制（多一个点号也在这里被拒）：这些写法生产端不会产生。
  if (digits.size() > 1 && digits.front() == '0') {
    return Error(UV_EINVAL);
  }
  std::uint64_t value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return Error(UV_EINVAL);
    }
    value = value * 10 + static_cast<std::uint64_t>(c - '0');
  }
  if (value > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EINVAL);
  }
  parts.block_id = static_cast<std::uint32_t>(value);
  return Result<BlockKeyParts>(parts);
}

Result<Digest> ParseFileMetaKey(std::string_view key) {
  if (key.size() != kFileMetaKeyPrefix.size() + kKeyHexDigestSize) {
    return Error(UV_EINVAL);
  }
  if (key.substr(0, kFileMetaKeyPrefix.size()) != kFileMetaKeyPrefix) {
    return Error(UV_EINVAL);
  }
  Digest digest{};
  if (!DecodeLowerHex(key.substr(kFileMetaKeyPrefix.size()), digest)) {
    return Error(UV_EINVAL);
  }
  return Result<Digest>(digest);
}

std::string FormatDigestHex(const Digest& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(kDigestBytes * 2);
  for (std::size_t i = 0; i < kDigestBytes; ++i) {
    out[i * 2] = kHex[digest[i] >> 4];
    out[i * 2 + 1] = kHex[digest[i] & 0x0F];
  }
  return out;
}

std::uint16_t Crc16Xmodem(std::string_view data) {
  std::uint16_t crc = 0;
  for (const char raw : data) {
    crc ^= static_cast<std::uint16_t>(static_cast<std::uint8_t>(raw)) << 8;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000) != 0 ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021)
                                : static_cast<std::uint16_t>(crc << 1);
    }
  }
  return crc;
}

std::uint16_t ClusterSlot(std::string_view key) {
  // hash tag：第一个 '{' 之后存在 '}' 且区间非空时，只哈希区间内字节。
  const auto open = key.find('{');
  if (open != std::string_view::npos) {
    const auto close = key.find('}', open + 1);
    if (close != std::string_view::npos && close > open + 1) {
      return static_cast<std::uint16_t>(Crc16Xmodem(key.substr(open + 1, close - open - 1)) %
                                        kRedisSlotCount);
    }
  }
  return static_cast<std::uint16_t>(Crc16Xmodem(key) % kRedisSlotCount);
}

// ---------------------------------------------------------------------------
// 状态判定
// ---------------------------------------------------------------------------

bool IsSchedulable(BlockStatus status) noexcept {
  return status == BlockStatus::kConfirmed || status == BlockStatus::kDegraded;
}

bool IsWeightedDown(BlockStatus status) noexcept {
  return status == BlockStatus::kDegraded;
}

bool IsValidBlockStatus(std::uint8_t raw) noexcept { return raw <= 5; }
bool IsValidFileStatus(std::uint8_t raw) noexcept { return raw <= 5; }
bool IsValidReplicaState(std::uint8_t raw) noexcept { return raw <= 6; }

// ---------------------------------------------------------------------------
// 值编解码
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeReplicaInfo(const ReplicaInfo& replica) {
  TlvWriter writer;
  writer.bytes(tag::kReplicaNodeId,
               std::span<const std::uint8_t>(
                   reinterpret_cast<const std::uint8_t*>(replica.node_id.data()),
                   replica.node_id.size()));
  writer.bytes(tag::kReplicaEndpointRef,
               std::span<const std::uint8_t>(
                   reinterpret_cast<const std::uint8_t*>(replica.endpoint_ref.data()),
                   replica.endpoint_ref.size()));
  writer.u8(tag::kReplicaState, static_cast<std::uint8_t>(replica.state));
  if (replica.reported_hash) {
    writer.digest(tag::kReplicaReportedHash, Bytes(*replica.reported_hash));
  }
  if (replica.last_report_at) {
    writer.u64(tag::kReplicaLastReportAt, *replica.last_report_at);
  }
  if (replica.load) {
    writer.u32(tag::kReplicaLoad, *replica.load);
  }
  if (replica.weight) {
    writer.u32(tag::kReplicaWeight, *replica.weight);
  }
  if (replica.priority) {
    writer.u32(tag::kReplicaPriority, *replica.priority);
  }
  if (replica.capability_flags) {
    writer.u64(tag::kReplicaCapabilities, *replica.capability_flags);
  }
  if (replica.verified) {
    writer.u8(tag::kReplicaVerified, *replica.verified);
  }
  if (replica.endpoint_type) {
    writer.u8(tag::kReplicaEndpointType, *replica.endpoint_type);
  }
  if (!replica.zone_ref.empty()) {
    writer.bytes(tag::kReplicaZoneRef,
                 std::span<const std::uint8_t>(
                     reinterpret_cast<const std::uint8_t*>(replica.zone_ref.data()),
                     replica.zone_ref.size()));
  }
  if (!writer.ok()) {
    return Error(writer.error());
  }
  return Result<std::vector<std::uint8_t>>(writer.take());
}

Result<ReplicaInfo> DecodeReplicaInfo(std::span<const std::uint8_t> body) {
  ReplicaInfo replica;
  bool has_node = false;
  bool has_endpoint = false;
  bool has_state = false;
  TlvReader reader(body);
  for (;;) {
    auto more = reader.Next();
    if (!more) {
      return Error(more.error());
    }
    if (!*more) {
      break;
    }
    switch (reader.tag()) {
      case tag::kReplicaNodeId: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        replica.node_id = AsString(*v);
        has_node = true;
        break;
      }
      case tag::kReplicaEndpointRef: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        replica.endpoint_ref = AsString(*v);
        has_endpoint = true;
        break;
      }
      case tag::kReplicaState: {
        auto v = reader.AsU8();
        if (!v) return Error(v.error());
        if (!IsValidReplicaState(*v)) return Error(UV_EPROTO);
        replica.state = static_cast<ReplicaState>(*v);
        has_state = true;
        break;
      }
      case tag::kReplicaReportedHash: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        replica.reported_hash = digest;
        break;
      }
      case tag::kReplicaLastReportAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        replica.last_report_at = *v;
        break;
      }
      case tag::kReplicaLoad: {
        auto v = reader.AsU32();
        if (!v) return Error(v.error());
        replica.load = *v;
        break;
      }
      case tag::kReplicaWeight: {
        auto v = reader.AsU32();
        if (!v) return Error(v.error());
        replica.weight = *v;
        break;
      }
      case tag::kReplicaPriority: {
        auto v = reader.AsU32();
        if (!v) return Error(v.error());
        replica.priority = *v;
        break;
      }
      case tag::kReplicaCapabilities: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        replica.capability_flags = *v;
        break;
      }
      case tag::kReplicaVerified: {
        auto v = reader.AsU8();
        if (!v) return Error(v.error());
        replica.verified = *v;
        break;
      }
      case tag::kReplicaEndpointType: {
        auto v = reader.AsU8();
        if (!v) return Error(v.error());
        replica.endpoint_type = *v;
        break;
      }
      case tag::kReplicaZoneRef: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        replica.zone_ref = AsString(*v);
        break;
      }
      default:
        break;  // 未知 Tag：跳过（向前兼容）
    }
  }
  if (!has_node || !has_endpoint || !has_state) {
    return Error(UV_EPROTO);
  }
  return Result<ReplicaInfo>(replica);
}

Result<std::vector<std::uint8_t>> EncodeBlockEntry(const BlockEntry& entry) {
  // 写侧自洽检查：这些是调用方的编程错误，不能写进 Redis 让读侧猜。
  if (entry.replica_count != entry.replicas.size()) {
    return Error(UV_EINVAL);
  }
  if (entry.index_version != kIndexFormatVersion) {
    return Error(UV_EINVAL);
  }
  if (!LayoutAccepts(entry.total_size, entry.block_id)) {
    return Error(UV_EINVAL);
  }
  TlvWriter writer;
  writer.u16(tag::kBlockVersion, entry.index_version);
  writer.digest(tag::kBlockDigest, Bytes(entry.file_id_sha256));
  writer.u32(tag::kBlockId, entry.block_id);
  writer.u64(tag::kBlockTotalSize, entry.total_size);
  writer.digest(tag::kBlockSha256, Bytes(entry.block_sha256));
  writer.u8(tag::kBlockStatus, static_cast<std::uint8_t>(entry.status));
  if (entry.created_at) writer.u64(tag::kBlockCreatedAt, *entry.created_at);
  if (entry.updated_at) writer.u64(tag::kBlockUpdatedAt, *entry.updated_at);
  writer.u32(tag::kBlockReplicaCount, entry.replica_count);
  for (const auto& replica : entry.replicas) {
    auto child = EncodeReplicaInfo(replica);
    if (!child) {
      return Error(child.error());
    }
    writer.record(tag::kBlockReplica, *child);
  }
  if (!entry.manifest_ref.empty()) {
    writer.bytes(tag::kBlockManifestRef,
                 std::span<const std::uint8_t>(
                     reinterpret_cast<const std::uint8_t*>(entry.manifest_ref.data()),
                     entry.manifest_ref.size()));
  }
  if (entry.content_root_hash) {
    writer.digest(tag::kBlockContentRoot, Bytes(*entry.content_root_hash));
  }
  if (!entry.schedule_hint.empty()) {
    writer.bytes(tag::kBlockScheduleHint,
                 std::span<const std::uint8_t>(
                     reinterpret_cast<const std::uint8_t*>(entry.schedule_hint.data()),
                     entry.schedule_hint.size()));
  }
  if (entry.confirmed_at) {
    writer.u64(tag::kBlockConfirmedAt, *entry.confirmed_at);
  }
  if (!writer.ok()) {
    return Error(writer.error());
  }
  return Result<std::vector<std::uint8_t>>(writer.take());
}

Result<BlockEntry> DecodeBlockEntry(std::span<const std::uint8_t> body) {
  BlockEntry entry;
  bool has_version = false;
  bool has_digest = false;
  bool has_block_id = false;
  bool has_total_size = false;
  bool has_hash = false;
  bool has_status = false;
  bool has_replica_count = false;

  TlvReader reader(body);
  for (;;) {
    auto more = reader.Next();
    if (!more) {
      return Error(more.error());
    }
    if (!*more) {
      break;
    }
    const std::uint16_t field = reader.tag();
    // 关键字段一律先做重复检测：重复的 BlockId 会让不同层各取一个。
    switch (field) {
      case tag::kBlockVersion:
      case tag::kBlockDigest:
      case tag::kBlockId:
      case tag::kBlockTotalSize:
      case tag::kBlockSha256:
      case tag::kBlockStatus:
      case tag::kBlockReplicaCount: {
        auto first = reader.RequireFirst(field);
        if (!first) {
          return Error(first.error());
        }
        break;
      }
      default:
        break;
    }
    switch (field) {
      case tag::kBlockVersion: {
        auto v = reader.AsU16();
        if (!v) return Error(v.error());
        if (*v != kIndexFormatVersion) return Error(UV_ENOTSUP);
        entry.index_version = *v;
        has_version = true;
        break;
      }
      case tag::kBlockDigest: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        entry.file_id_sha256 = digest;
        has_digest = true;
        break;
      }
      case tag::kBlockId: {
        auto v = reader.AsU32();
        if (!v) return Error(v.error());
        entry.block_id = *v;
        has_block_id = true;
        break;
      }
      case tag::kBlockTotalSize: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        entry.total_size = *v;
        has_total_size = true;
        break;
      }
      case tag::kBlockSha256: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        entry.block_sha256 = digest;
        has_hash = true;
        break;
      }
      case tag::kBlockStatus: {
        auto v = reader.AsU8();
        if (!v) return Error(v.error());
        if (!IsValidBlockStatus(*v)) return Error(UV_EPROTO);
        entry.status = static_cast<BlockStatus>(*v);
        has_status = true;
        break;
      }
      case tag::kBlockCreatedAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        entry.created_at = *v;
        break;
      }
      case tag::kBlockUpdatedAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        entry.updated_at = *v;
        break;
      }
      case tag::kBlockReplicaCount: {
        auto v = reader.AsU32();
        if (!v) return Error(v.error());
        entry.replica_count = *v;
        has_replica_count = true;
        break;
      }
      case tag::kBlockReplica: {
        auto child = DecodeReplicaInfo(reader.value());
        if (!child) return Error(child.error());
        entry.replicas.push_back(std::move(*child));
        break;
      }
      case tag::kBlockManifestRef: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        entry.manifest_ref = AsString(*v);
        break;
      }
      case tag::kBlockContentRoot: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        entry.content_root_hash = digest;
        break;
      }
      case tag::kBlockScheduleHint: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        entry.schedule_hint = AsString(*v);
        break;
      }
      case tag::kBlockConfirmedAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        entry.confirmed_at = *v;
        break;
      }
      default:
        break;
    }
  }

  if (!has_version || !has_digest || !has_block_id || !has_total_size || !has_hash ||
      !has_status || !has_replica_count) {
    return Error(UV_EPROTO);
  }
  if (entry.replica_count != entry.replicas.size()) {
    return Error(UV_EPROTO);
  }
  if (!LayoutAccepts(entry.total_size, entry.block_id)) {
    return Error(UV_EPROTO);
  }
  return Result<BlockEntry>(std::move(entry));
}

Result<std::vector<std::uint8_t>> EncodeFileMeta(const FileMeta& meta) {
  if (meta.index_version != kIndexFormatVersion) {
    return Error(UV_EINVAL);
  }
  if (meta.block_size != kBlockSize || meta.piece_size != kPieceSize) {
    return Error(UV_EINVAL);
  }
  auto blocks = BlockLayout::Count(meta.total_size);
  if (!blocks) {
    return Error(blocks.error());
  }
  if (meta.block_count != *blocks) {
    return Error(UV_EINVAL);
  }
  TlvWriter writer;
  writer.u16(tag::kMetaVersion, meta.index_version);
  writer.digest(tag::kMetaDigest, Bytes(meta.file_id_sha256));
  writer.u64(tag::kMetaTotalSize, meta.total_size);
  writer.u64(tag::kMetaBlockSize, meta.block_size);
  writer.u64(tag::kMetaPieceSize, meta.piece_size);
  writer.u64(tag::kMetaBlockCount, meta.block_count);
  writer.u8(tag::kMetaStatus, static_cast<std::uint8_t>(meta.status));
  if (meta.created_at) writer.u64(tag::kMetaCreatedAt, *meta.created_at);
  if (meta.updated_at) writer.u64(tag::kMetaUpdatedAt, *meta.updated_at);
  if (meta.content_root_hash) {
    writer.digest(tag::kMetaContentRoot, Bytes(*meta.content_root_hash));
  }
  if (!meta.catalog_ref.empty()) {
    writer.bytes(tag::kMetaCatalogRef,
                 std::span<const std::uint8_t>(
                     reinterpret_cast<const std::uint8_t*>(meta.catalog_ref.data()),
                     meta.catalog_ref.size()));
  }
  if (!writer.ok()) {
    return Error(writer.error());
  }
  return Result<std::vector<std::uint8_t>>(writer.take());
}

Result<FileMeta> DecodeFileMeta(std::span<const std::uint8_t> body) {
  FileMeta meta;
  bool has_version = false;
  bool has_digest = false;
  bool has_total_size = false;
  bool has_block_size = false;
  bool has_piece_size = false;
  bool has_block_count = false;
  bool has_status = false;

  TlvReader reader(body);
  for (;;) {
    auto more = reader.Next();
    if (!more) {
      return Error(more.error());
    }
    if (!*more) {
      break;
    }
    const std::uint16_t field = reader.tag();
    switch (field) {
      case tag::kMetaVersion:
      case tag::kMetaDigest:
      case tag::kMetaTotalSize:
      case tag::kMetaBlockSize:
      case tag::kMetaPieceSize:
      case tag::kMetaBlockCount:
      case tag::kMetaStatus: {
        auto first = reader.RequireFirst(field);
        if (!first) {
          return Error(first.error());
        }
        break;
      }
      default:
        break;
    }
    switch (field) {
      case tag::kMetaVersion: {
        auto v = reader.AsU16();
        if (!v) return Error(v.error());
        if (*v != kIndexFormatVersion) return Error(UV_ENOTSUP);
        meta.index_version = *v;
        has_version = true;
        break;
      }
      case tag::kMetaDigest: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        meta.file_id_sha256 = digest;
        has_digest = true;
        break;
      }
      case tag::kMetaTotalSize: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.total_size = *v;
        has_total_size = true;
        break;
      }
      case tag::kMetaBlockSize: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.block_size = *v;
        has_block_size = true;
        break;
      }
      case tag::kMetaPieceSize: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.piece_size = *v;
        has_piece_size = true;
        break;
      }
      case tag::kMetaBlockCount: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.block_count = *v;
        has_block_count = true;
        break;
      }
      case tag::kMetaStatus: {
        auto v = reader.AsU8();
        if (!v) return Error(v.error());
        if (!IsValidFileStatus(*v)) return Error(UV_EPROTO);
        meta.status = static_cast<FileStatus>(*v);
        has_status = true;
        break;
      }
      case tag::kMetaCreatedAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.created_at = *v;
        break;
      }
      case tag::kMetaUpdatedAt: {
        auto v = reader.AsU64();
        if (!v) return Error(v.error());
        meta.updated_at = *v;
        break;
      }
      case tag::kMetaContentRoot: {
        Digest digest{};
        auto v = reader.AsDigest();
        if (!v) return Error(v.error());
        if (!ToDigest(*v, &digest)) return Error(UV_EPROTO);
        meta.content_root_hash = digest;
        break;
      }
      case tag::kMetaCatalogRef: {
        auto v = reader.AsBytes();
        if (!v) return Error(v.error());
        meta.catalog_ref = AsString(*v);
        break;
      }
      default:
        break;
    }
  }

  if (!has_version || !has_digest || !has_total_size || !has_block_size || !has_piece_size ||
      !has_block_count || !has_status) {
    return Error(UV_EPROTO);
  }
  // 固定常量不得来自线上数据：对不上说明写入方用了别的方言，或数据被改过。
  if (meta.block_size != kBlockSize || meta.piece_size != kPieceSize) {
    return Error(UV_EPROTO);
  }
  auto blocks = BlockLayout::Count(meta.total_size);
  if (!blocks) {
    return Error(UV_EPROTO);
  }
  if (meta.block_count != *blocks) {
    return Error(UV_EPROTO);
  }
  return Result<FileMeta>(std::move(meta));
}

// ---------------------------------------------------------------------------
// RESP
// ---------------------------------------------------------------------------

void AppendCommand(std::string& out, std::span<const std::string_view> args) {
  out.push_back('*');
  out.append(std::to_string(args.size()));
  out.append(kCrlf);
  for (const auto& arg : args) {
    out.push_back('$');
    out.append(std::to_string(arg.size()));
    out.append(kCrlf);
    out.append(arg.data(), arg.size());
    out.append(kCrlf);
  }
}

std::string EncodePipeline(const std::vector<std::vector<std::string_view>>& commands) {
  std::string out;
  for (const auto& command : commands) {
    AppendCommand(out, command);
  }
  return out;
}

namespace {

/// 解析一个十进制整数（可为负）。`out_consumed` 回填 `\r\n` 之后的偏移。
bool ParseInteger(std::string_view buf, std::size_t begin, long long* value, std::size_t* end) {
  const auto crlf = buf.find(kCrlf, begin);
  if (crlf == std::string_view::npos) {
    return false;
  }
  if (crlf == begin) {
    return false;
  }
  bool negative = false;
  std::size_t i = begin;
  if (buf[i] == '-') {
    negative = true;
    ++i;
    if (i == crlf) {
      return false;
    }
  }
  long long parsed = 0;
  for (; i < crlf; ++i) {
    const char c = buf[i];
    if (c < '0' || c > '9') {
      return false;
    }
    if (parsed > (std::numeric_limits<long long>::max() - 9) / 10) {
      return false;
    }
    parsed = parsed * 10 + (c - '0');
  }
  *value = negative ? -parsed : parsed;
  *end = crlf + 2;
  return true;
}

Result<RedisReply> ParseReplyAt(std::string_view buf, std::size_t* pos, int depth) {
  if (depth > 8) {
    return Error(UV_EPROTO);  // 嵌套上限：防恶意深嵌套把栈打穿
  }
  if (*pos >= buf.size()) {
    return Error(UV_EAGAIN);
  }
  const char kind = buf[*pos];
  RedisReply reply;
  switch (kind) {
    case '+':
    case '-': {
      const auto crlf = buf.find(kCrlf, *pos + 1);
      if (crlf == std::string_view::npos) {
        return Error(UV_EAGAIN);
      }
      reply.type = kind == '+' ? RedisReply::Type::kStatus : RedisReply::Type::kError;
      reply.text.assign(buf.data() + *pos + 1, crlf - *pos - 1);
      *pos = crlf + 2;
      return Result<RedisReply>(std::move(reply));
    }
    case ':': {
      long long value = 0;
      std::size_t end = 0;
      if (!ParseInteger(buf, *pos + 1, &value, &end)) {
        // 分片没到齐和格式错误必须分开：前者继续读，后者断连。
        return buf.find(kCrlf, *pos + 1) == std::string_view::npos ? Error(UV_EAGAIN)
                                                                  : Error(UV_EPROTO);
      }
      reply.type = RedisReply::Type::kInteger;
      reply.integer = value;
      *pos = end;
      return Result<RedisReply>(std::move(reply));
    }
    case '$': {
      long long length = 0;
      std::size_t end = 0;
      if (!ParseInteger(buf, *pos + 1, &length, &end)) {
        return buf.find(kCrlf, *pos + 1) == std::string_view::npos ? Error(UV_EAGAIN)
                                                                  : Error(UV_EPROTO);
      }
      if (length < 0) {
        if (length != -1) {
          return Error(UV_EPROTO);
        }
        reply.type = RedisReply::Type::kNil;
        *pos = end;
        return Result<RedisReply>(std::move(reply));
      }
      const auto total = static_cast<std::size_t>(length);
      if (buf.size() - end < total + 2) {
        return Error(UV_EAGAIN);
      }
      if (buf[end + total] != '\r' || buf[end + total + 1] != '\n') {
        return Error(UV_EPROTO);
      }
      reply.type = RedisReply::Type::kBulk;
      reply.text.assign(buf.data() + end, total);
      *pos = end + total + 2;
      return Result<RedisReply>(std::move(reply));
    }
    case '*': {
      long long count = 0;
      std::size_t end = 0;
      if (!ParseInteger(buf, *pos + 1, &count, &end)) {
        return buf.find(kCrlf, *pos + 1) == std::string_view::npos ? Error(UV_EAGAIN)
                                                                  : Error(UV_EPROTO);
      }
      if (count < 0) {
        if (count != -1) {
          return Error(UV_EPROTO);
        }
        reply.type = RedisReply::Type::kNil;
        *pos = end;
        return Result<RedisReply>(std::move(reply));
      }
      if (count > 1 << 20) {
        return Error(UV_EMSGSIZE);
      }
      reply.type = RedisReply::Type::kArray;
      reply.array.reserve(static_cast<std::size_t>(count));
      std::size_t cursor = end;
      for (long long i = 0; i < count; ++i) {
        auto element = ParseReplyAt(buf, &cursor, depth + 1);
        if (!element) {
          return Error(element.error());
        }
        reply.array.push_back(std::move(*element));
      }
      *pos = cursor;
      return Result<RedisReply>(std::move(reply));
    }
    case '_': {
      // RESP3 null。客户端不发 HELLO 3，但部分代理会回 `_\r\n`，按 nil 处理。
      if (buf.size() < *pos + 3) {
        return Error(UV_EAGAIN);
      }
      if (buf[*pos + 1] != '\r' || buf[*pos + 2] != '\n') {
        return Error(UV_EPROTO);
      }
      reply.type = RedisReply::Type::kNil;
      *pos += 3;
      return Result<RedisReply>(std::move(reply));
    }
    default:
      return Error(UV_EPROTO);
  }
}

}  // namespace

Result<RedisReply> ParseReply(std::string_view buf, std::size_t& consumed) {
  std::size_t pos = 0;
  auto reply = ParseReplyAt(buf, &pos, 0);
  if (!reply) {
    return Error(reply.error());
  }
  consumed = pos;
  return reply;
}

Result<std::vector<RedisReply>> ParseReplies(std::string_view buf, std::size_t count,
                                            std::size_t* consumed) {
  std::vector<RedisReply> replies;
  replies.reserve(count);
  std::size_t pos = 0;
  for (std::size_t i = 0; i < count; ++i) {
    auto reply = ParseReplyAt(buf, &pos, 0);
    if (!reply) {
      return Error(reply.error());
    }
    replies.push_back(std::move(*reply));
  }
  if (consumed != nullptr) {
    *consumed = pos;
  }
  return Result<std::vector<RedisReply>>(std::move(replies));
}

Result<RedisRedirect> ParseRedirect(std::string_view error_text) {
  RedisRedirect redirect;
  std::string_view rest;
  if (error_text.substr(0, 6) == "MOVED ") {
    redirect.ask = false;
    rest = error_text.substr(6);
  } else if (error_text.substr(0, 4) == "ASK ") {
    redirect.ask = true;
    rest = error_text.substr(4);
  } else {
    return Error(UV_EINVAL);
  }
  const auto space = rest.find(' ');
  if (space == std::string_view::npos) {
    return Error(UV_EINVAL);
  }
  std::uint32_t slot = 0;
  for (const char c : rest.substr(0, space)) {
    if (c < '0' || c > '9') {
      return Error(UV_EINVAL);
    }
    slot = slot * 10 + static_cast<std::uint32_t>(c - '0');
    if (slot >= kRedisSlotCount) {
      return Error(UV_EINVAL);
    }
  }
  const auto endpoint = rest.substr(space + 1);
  if (endpoint.empty() || endpoint.find(':') == std::string_view::npos) {
    return Error(UV_EINVAL);
  }
  redirect.slot = static_cast<std::uint16_t>(slot);
  redirect.endpoint.assign(endpoint.data(), endpoint.size());
  return Result<RedisRedirect>(std::move(redirect));
}

// ---------------------------------------------------------------------------
// 索引仓库
// ---------------------------------------------------------------------------

RedisCommandPort::~RedisCommandPort() = default;

RedisIndex::RedisIndex(RedisCommandPort& port) : port_(port) {}

RedisIndex::RedisIndex(RedisCommandPort& port, Options options)
    : port_(port), options_(options) {}

RedisIndex::~RedisIndex() = default;

std::uint64_t RedisIndex::TtlMillis(BlockStatus status) const noexcept {
  // §4.5：中间态/异常态用短 TTL，让卡住的条目自己过期并被重试，而不是靠定时任务全库扫。
  const bool stable = status == BlockStatus::kConfirmed;
  const auto ttl = stable ? options_.stable_ttl : options_.transient_ttl;
  return ttl.count() > 0 ? static_cast<std::uint64_t>(ttl.count()) : 1;
}

Task<Result<std::vector<RedisReply>>> RedisIndex::RoundTripOne(std::string_view pipeline,
                                                              std::size_t expected) {
  auto raw = co_await port_.RoundTrip(pipeline);
  if (!raw) {
    ++stats_.errors;
    co_return Error(raw.error());
  }
  ++stats_.round_trips;
  auto replies = ParseReplies(*raw, expected, nullptr);
  if (!replies) {
    ++stats_.errors;
    // 短读（EAGAIN）在契约里是端口实现方的 bug：它必须读到 count 条为止。
    co_return Error(replies.error() == UV_EAGAIN ? UV_EPROTO : replies.error());
  }
  co_return replies;
}

Task<Result<std::vector<RedisReply>>> RedisIndex::Run(
    const std::vector<std::pair<std::uint16_t, std::string>>& commands) {
  std::vector<RedisReply> out(commands.size());
  if (commands.empty()) {
    co_return Result<std::vector<RedisReply>>(std::move(out));
  }

  // 分组：cluster 下必须保证每条 pipeline 只含一个 slot，否则服务端直接 CROSSSLOT。
  // 分组要稳定（同 slot 保持原相对顺序），并记住每条命令的原始下标以便按序回填。
  std::vector<std::pair<std::uint16_t, std::vector<std::size_t>>> groups;
  if (options_.cluster_mode) {
    for (std::size_t i = 0; i < commands.size(); ++i) {
      auto it = std::find_if(groups.begin(), groups.end(),
                             [&](const auto& g) { return g.first == commands[i].first; });
      if (it == groups.end()) {
        groups.emplace_back(commands[i].first, std::vector<std::size_t>{i});
      } else {
        it->second.push_back(i);
      }
    }
  } else {
    std::vector<std::size_t> all;
    all.reserve(commands.size());
    for (std::size_t i = 0; i < commands.size(); ++i) {
      all.push_back(i);
    }
    groups.emplace_back(std::uint16_t{0}, std::move(all));
  }

  const std::size_t limit = options_.max_commands_per_round_trip == 0
                                ? commands.size()
                                : options_.max_commands_per_round_trip;

  for (const auto& group : groups) {
    for (std::size_t begin = 0; begin < group.second.size(); begin += limit) {
      const std::size_t end = std::min(begin + limit, group.second.size());
      std::string pipeline;
      for (std::size_t i = begin; i < end; ++i) {
        pipeline.append(commands[group.second[i]].second);
      }
      stats_.commands += end - begin;
      auto replies = co_await RoundTripOne(pipeline, end - begin);
      if (!replies) {
        co_return Error(replies.error());
      }
      for (std::size_t i = begin; i < end; ++i) {
        const auto& reply = (*replies)[i - begin];
        if (reply.type == RedisReply::Type::kError) {
          ++stats_.errors;
          auto redirect = ParseRedirect(reply.text);
          if (redirect) {
            ++stats_.redirects;
            last_redirect_ = *redirect;
            co_return Error(kRedirect);
          }
          // 可重试类错误（主从切换、加载中、OOM 限流）用 EAGAIN 表达，
          // 让调用方退避重试；其余一律 IO 错误，不要把业务错误伪装成"数据不存在"。
          const std::string_view text(reply.text);
          const bool retryable = text.substr(0, 7) == "LOADING" || text.substr(0, 4) == "BUSY" ||
                                 text.substr(0, 7) == "TRYAGAIN" ||
                                 text.substr(0, 11) == "CLUSTERDOWN" ||
                                 text.substr(0, 10) == "MASTERDOWN";
          co_return Error(retryable ? UV_EAGAIN : UV_EIO);
        }
        out[group.second[i]] = std::move((*replies)[i - begin]);
      }
    }
  }
  co_return Result<std::vector<RedisReply>>(std::move(out));
}

Task<Result<void>> RedisIndex::PutBlock(const BlockEntry& entry) {
  co_return co_await PutBlocks(std::span<const BlockEntry>(&entry, 1));
}

namespace {

/// 写侧统一出口（P3a）：先拿旧 TLV 字节（对外契约不变），再追加一份 protobuf 副本。
///
/// 追加而不是替换，是因为滚动升级期间老副本读的是旧字段（未知 tag 跳过），
/// 只写 protobuf 会让它把整条索引当成缺失。P6 删旧字段后这里只剩 protobuf。
Result<std::vector<std::uint8_t>> BuildBlockValue(const BlockEntry& entry) {
  auto legacy = EncodeBlockEntry(entry);
  if (!legacy) return legacy;
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto proto = EncodeBlockEntryProto(entry);
  if (!proto) return Error(proto.error());
  return AppendProtoCopy(std::span<const std::uint8_t>(legacy.value()), proto.value());
#else
  return legacy;
#endif
}

Result<std::vector<std::uint8_t>> BuildFileMetaValue(const FileMeta& meta) {
  auto legacy = EncodeFileMeta(meta);
  if (!legacy) return legacy;
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto proto = EncodeFileMetaProto(meta);
  if (!proto) return Error(proto.error());
  return AppendProtoCopy(std::span<const std::uint8_t>(legacy.value()), proto.value());
#else
  return legacy;
#endif
}

/// 读侧统一入口：有 protobuf 副本就按它解，没有才回落旧 TLV（旧写新读）。
Result<BlockEntry> DecodeBlockValue(std::span<const std::uint8_t> value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto copy = FindProtoCopy(value);
  if (copy) return DecodeBlockEntryProto(copy.value());
  if (copy.error() != UV_ENOENT) return Error(copy.error());
#endif
  return DecodeBlockEntry(value);
}

Result<FileMeta> DecodeFileMetaValue(std::span<const std::uint8_t> value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto copy = FindProtoCopy(value);
  if (copy) return DecodeFileMetaProto(copy.value());
  if (copy.error() != UV_ENOENT) return Error(copy.error());
#endif
  return DecodeFileMeta(value);
}

}  // namespace

Task<Result<void>> RedisIndex::PutBlocks(std::span<const BlockEntry> entries) {
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.reserve(entries.size());
  for (const auto& entry : entries) {
    auto value = BuildBlockValue(entry);
    if (!value) {
      co_return Error(value.error());
    }
    const std::string key = BlockKey(entry.file_id_sha256, entry.block_id);
    const std::string ttl = std::to_string(TtlMillis(entry.status));
    const std::string_view payload(reinterpret_cast<const char*>(value->data()), value->size());
    std::string command;
    AppendCommand(command, std::vector<std::string_view>{"SET", key, payload, "PX", ttl});
    commands.emplace_back(ClusterSlot(key), std::move(command));
  }
  auto replies = co_await Run(commands);
  if (!replies) {
    co_return Error(replies.error());
  }
  co_return Result<void>{};
}

namespace {

/// 读侧统一处理：nil → miss；解码失败 / key-value 不一致 / 版本不符 → 损坏（当 miss）。
enum class ReadOutcome { kHit, kMiss, kCorrupt };

ReadOutcome DecodeBlockReply(const RedisReply& reply, const Digest& file_id_sha256,
                             std::uint32_t block_id, BlockEntry* out) {
  if (reply.type == RedisReply::Type::kNil) {
    return ReadOutcome::kMiss;
  }
  if (reply.type != RedisReply::Type::kBulk) {
    return ReadOutcome::kCorrupt;
  }
  const auto* data = reinterpret_cast<const std::uint8_t*>(reply.text.data());
  auto decoded = DecodeBlockValue(std::span<const std::uint8_t>(data, reply.text.size()));
  if (!decoded) {
    return ReadOutcome::kCorrupt;
  }
  // key 与 value 必须互相印证：串行写入的条目比读不到更危险，直接丢弃。
  if (decoded->block_id != block_id) {
    return ReadOutcome::kCorrupt;
  }
  bool digest_matches = true;
  for (std::size_t i = 0; i < kDigestBytes; ++i) {
    if (decoded->file_id_sha256[i] != file_id_sha256[i]) {
      digest_matches = false;
      break;
    }
  }
  if (!digest_matches) {
    return ReadOutcome::kCorrupt;
  }
  *out = std::move(*decoded);
  return ReadOutcome::kHit;
}

}  // namespace

Task<Result<std::optional<BlockEntry>>> RedisIndex::GetBlock(const Digest& file_id_sha256,
                                                            std::uint32_t block_id) {
  co_return co_await GetBlock(file_id_sha256, block_id, FetchOptions{}, nullptr);
}

Task<Result<std::optional<BlockEntry>>> RedisIndex::GetBlock(const Digest& file_id_sha256,
                                                            std::uint32_t block_id,
                                                            FetchOptions fetch,
                                                            RedisRedirect* redirect) {
  const std::uint32_t id = block_id;
  auto many = co_await GetBlocks(file_id_sha256, std::span<const std::uint32_t>(&id, 1), fetch,
                                 redirect);
  if (!many) {
    co_return Error(many.error());
  }
  co_return Result<std::optional<BlockEntry>>(std::move((*many)[0]));
}

Task<Result<std::vector<std::optional<BlockEntry>>>> RedisIndex::GetBlocks(
    const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids) {
  co_return co_await GetBlocks(file_id_sha256, block_ids, FetchOptions{}, nullptr);
}

Task<Result<std::vector<std::optional<BlockEntry>>>> RedisIndex::GetBlocks(
    const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids, FetchOptions fetch,
    RedisRedirect* redirect) {
  std::vector<std::optional<BlockEntry>> out(block_ids.size());
  if (block_ids.empty()) {
    co_return Result<std::vector<std::optional<BlockEntry>>>(std::move(out));
  }
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.reserve(block_ids.size());
  for (const std::uint32_t id : block_ids) {
    const std::string key = BlockKey(file_id_sha256, id);
    std::string command;
    if (fetch.asking) {
      // ASK 重定向要求同连接、且在命令**之前**发 ASKING，所以拼进同一条 pipeline。
      AppendCommand(command, std::vector<std::string_view>{"ASKING"});
    }
    AppendCommand(command, std::vector<std::string_view>{"GET", key});
    commands.emplace_back(ClusterSlot(key), std::move(command));
  }
  auto replies = co_await Run(commands);
  if (!replies) {
    if (replies.error() == kRedirect && redirect != nullptr && last_redirect_) {
      *redirect = *last_redirect_;
    }
    co_return Error(replies.error());
  }
  for (std::size_t i = 0; i < block_ids.size(); ++i) {
    BlockEntry entry;
    const auto outcome = DecodeBlockReply((*replies)[i], file_id_sha256, block_ids[i], &entry);
    switch (outcome) {
      case ReadOutcome::kHit:
        ++stats_.hits;
        out[i] = std::move(entry);
        break;
      case ReadOutcome::kMiss:
        ++stats_.misses;
        break;
      case ReadOutcome::kCorrupt:
        ++stats_.corrupt;
        break;
    }
  }
  co_return Result<std::vector<std::optional<BlockEntry>>>(std::move(out));
}

Task<Result<void>> RedisIndex::PutFileMeta(const FileMeta& meta) {
  auto value = BuildFileMetaValue(meta);
  if (!value) {
    co_return Error(value.error());
  }
  const std::string key = FileMetaKey(meta.file_id_sha256);
  const std::string ttl = std::to_string(TtlMillis(BlockStatus::kConfirmed));
  const std::string_view payload(reinterpret_cast<const char*>(value->data()), value->size());
  std::string command;
  AppendCommand(command, std::vector<std::string_view>{"SET", key, payload, "PX", ttl});
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.emplace_back(ClusterSlot(key), std::move(command));
  auto replies = co_await Run(commands);
  if (!replies) {
    co_return Error(replies.error());
  }
  co_return Result<void>{};
}

Task<Result<std::optional<FileMeta>>> RedisIndex::GetFileMeta(const Digest& file_id_sha256) {
  co_return co_await GetFileMeta(file_id_sha256, nullptr);
}

Task<Result<std::optional<FileMeta>>> RedisIndex::GetFileMeta(const Digest& file_id_sha256,
                                                             RedisRedirect* redirect) {
  const std::string key = FileMetaKey(file_id_sha256);
  std::string command;
  AppendCommand(command, std::vector<std::string_view>{"GET", key});
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.emplace_back(ClusterSlot(key), std::move(command));
  auto replies = co_await Run(commands);
  if (!replies) {
    if (replies.error() == kRedirect && redirect != nullptr && last_redirect_) {
      *redirect = *last_redirect_;
    }
    co_return Error(replies.error());
  }
  const auto& reply = (*replies)[0];
  if (reply.type == RedisReply::Type::kNil) {
    ++stats_.misses;
    co_return Result<std::optional<FileMeta>>(std::nullopt);
  }
  if (reply.type != RedisReply::Type::kBulk) {
    ++stats_.corrupt;
    co_return Result<std::optional<FileMeta>>(std::nullopt);
  }
  const auto* data = reinterpret_cast<const std::uint8_t*>(reply.text.data());
  auto decoded = DecodeFileMetaValue(std::span<const std::uint8_t>(data, reply.text.size()));
  if (!decoded) {
    ++stats_.corrupt;
    co_return Result<std::optional<FileMeta>>(std::nullopt);
  }
  bool digest_matches = true;
  for (std::size_t i = 0; i < kDigestBytes; ++i) {
    if (decoded->file_id_sha256[i] != file_id_sha256[i]) {
      digest_matches = false;
      break;
    }
  }
  if (!digest_matches) {
    ++stats_.corrupt;
    co_return Result<std::optional<FileMeta>>(std::nullopt);
  }
  ++stats_.hits;
  co_return Result<std::optional<FileMeta>>(std::move(*decoded));
}

Task<Result<void>> RedisIndex::DeleteBlock(const Digest& file_id_sha256, std::uint32_t block_id) {
  const std::uint32_t id = block_id;
  co_return co_await DeleteBlocks(file_id_sha256, std::span<const std::uint32_t>(&id, 1));
}

Task<Result<void>> RedisIndex::DeleteBlocks(const Digest& file_id_sha256,
                                            std::span<const std::uint32_t> block_ids) {
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.reserve(block_ids.size());
  for (const std::uint32_t id : block_ids) {
    const std::string key = BlockKey(file_id_sha256, id);
    std::string command;
    AppendCommand(command, std::vector<std::string_view>{"DEL", key});
    commands.emplace_back(ClusterSlot(key), std::move(command));
  }
  auto replies = co_await Run(commands);
  if (!replies) {
    co_return Error(replies.error());
  }
  co_return Result<void>{};
}

Task<Result<void>> RedisIndex::DeleteFile(const Digest& file_id_sha256, std::uint64_t block_count) {
  if (block_count > std::numeric_limits<std::uint32_t>::max()) {
    // 索引里不可能有第 2^32 块：v1 在布局层就拒绝了，这里显式拒绝而不是截断。
    co_return Error(UV_EOVERFLOW);
  }
  std::vector<std::pair<std::uint16_t, std::string>> commands;
  commands.reserve(static_cast<std::size_t>(block_count) + 1);
  const std::string meta_key = FileMetaKey(file_id_sha256);
  std::string meta_command;
  AppendCommand(meta_command, std::vector<std::string_view>{"DEL", meta_key});
  commands.emplace_back(ClusterSlot(meta_key), std::move(meta_command));
  for (std::uint64_t id = 0; id < block_count; ++id) {
    const std::string key = BlockKey(file_id_sha256, static_cast<std::uint32_t>(id));
    std::string command;
    AppendCommand(command, std::vector<std::string_view>{"DEL", key});
    commands.emplace_back(ClusterSlot(key), std::move(command));
  }
  auto replies = co_await Run(commands);
  if (!replies) {
    co_return Error(replies.error());
  }
  co_return Result<void>{};
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
