// uvpp - 资源索引值 <-> uvpp.v1 protobuf（protobuf-lite，P3a）。
//
// 只在 UVPP_HAS_WIRE_PROTOBUF=1 时编译。设计边界见 include/uvpp/pcdn/resource/wire_proto.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/error.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/proto.h>
#include <uvpp/v1/index.pb.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <cstring>
#include <string>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

// 值里字符串字段的宽松上限：这些字段是运维侧填的引用/提示，不是用户输入，
// 但也不能让一条坏记录撑爆内存（与 TlvLimits::max_field_bytes 同量级）。
constexpr std::size_t kMaxRefBytes = 1u << 20;

std::span<const std::uint8_t> DigestBytes(const Digest& digest) {
  return std::span<const std::uint8_t>(digest.data(), digest.size());
}

void SetDigest(const Digest& in, v1::Digest* out) {
  out->set_sha256(reinterpret_cast<const char*>(in.data()), in.size());
}

bool ReadDigest(const v1::Digest& in, Digest* out) {
  const auto& bytes = in.sha256();
  if (bytes.size() != kDigestBytes) return false;
  std::memcpy(out->data(), bytes.data(), kDigestBytes);
  return true;
}

bool ReadDigest(const std::string& bytes, Digest* out) {
  if (bytes.size() != kDigestBytes) return false;
  std::memcpy(out->data(), bytes.data(), kDigestBytes);
  return true;
}

bool TooLong(const std::string& text) { return text.size() > kMaxRefBytes; }

v1::BlockStatus ToProto(BlockStatus status) {
  switch (status) {
    case BlockStatus::kDisputed:
      return v1::BLOCK_STATUS_DISPUTED;
    case BlockStatus::kConfirmed:
      return v1::BLOCK_STATUS_CONFIRMED;
    case BlockStatus::kDegraded:
      return v1::BLOCK_STATUS_DEGRADED;
    case BlockStatus::kDisabled:
      return v1::BLOCK_STATUS_DISABLED;
    case BlockStatus::kDeleted:
      return v1::BLOCK_STATUS_DELETED;
    default:
      return v1::BLOCK_STATUS_PENDING_VERIFICATION;
  }
}

Result<BlockStatus> FromProto(v1::BlockStatus status) {
  switch (status) {
    case v1::BLOCK_STATUS_PENDING_VERIFICATION:
      return BlockStatus::kPendingVerification;
    case v1::BLOCK_STATUS_DISPUTED:
      return BlockStatus::kDisputed;
    case v1::BLOCK_STATUS_CONFIRMED:
      return BlockStatus::kConfirmed;
    case v1::BLOCK_STATUS_DEGRADED:
      return BlockStatus::kDegraded;
    case v1::BLOCK_STATUS_DISABLED:
      return BlockStatus::kDisabled;
    case v1::BLOCK_STATUS_DELETED:
      return BlockStatus::kDeleted;
    default:
      return Result<BlockStatus>{Error(UV_ENOTSUP)};
  }
}

v1::FileStatus ToProto(FileStatus status) {
  switch (status) {
    case FileStatus::kDeploying:
      return v1::FILE_STATUS_DEPLOYING;
    case FileStatus::kReady:
      return v1::FILE_STATUS_READY;
    case FileStatus::kPartial:
      return v1::FILE_STATUS_PARTIAL;
    case FileStatus::kDisputed:
      return v1::FILE_STATUS_DISPUTED;
    case FileStatus::kDisabled:
      return v1::FILE_STATUS_DISABLED;
    default:
      return v1::FILE_STATUS_PENDING;
  }
}

Result<FileStatus> FromProto(v1::FileStatus status) {
  switch (status) {
    case v1::FILE_STATUS_PENDING:
      return FileStatus::kPending;
    case v1::FILE_STATUS_DEPLOYING:
      return FileStatus::kDeploying;
    case v1::FILE_STATUS_READY:
      return FileStatus::kReady;
    case v1::FILE_STATUS_PARTIAL:
      return FileStatus::kPartial;
    case v1::FILE_STATUS_DISPUTED:
      return FileStatus::kDisputed;
    case v1::FILE_STATUS_DISABLED:
      return FileStatus::kDisabled;
    default:
      return Result<FileStatus>{Error(UV_ENOTSUP)};
  }
}

v1::ReplicaState ToProto(ReplicaState state) {
  switch (state) {
    case ReplicaState::kDeploying:
      return v1::REPLICA_STATE_DEPLOYING;
    case ReplicaState::kReady:
      return v1::REPLICA_STATE_READY;
    case ReplicaState::kChecking:
      return v1::REPLICA_STATE_CHECKING;
    case ReplicaState::kBad:
      return v1::REPLICA_STATE_BAD;
    case ReplicaState::kDisabled:
      return v1::REPLICA_STATE_DISABLED;
    case ReplicaState::kDeleting:
      return v1::REPLICA_STATE_DELETING;
    default:
      return v1::REPLICA_STATE_UNKNOWN;
  }
}

Result<ReplicaState> FromProto(v1::ReplicaState state) {
  switch (state) {
    case v1::REPLICA_STATE_UNKNOWN:
      return ReplicaState::kUnknown;
    case v1::REPLICA_STATE_DEPLOYING:
      return ReplicaState::kDeploying;
    case v1::REPLICA_STATE_READY:
      return ReplicaState::kReady;
    case v1::REPLICA_STATE_CHECKING:
      return ReplicaState::kChecking;
    case v1::REPLICA_STATE_BAD:
      return ReplicaState::kBad;
    case v1::REPLICA_STATE_DISABLED:
      return ReplicaState::kDisabled;
    case v1::REPLICA_STATE_DELETING:
      return ReplicaState::kDeleting;
    default:
      return Result<ReplicaState>{Error(UV_ENOTSUP)};
  }
}

Result<v1::BlockEntry> ParseBlockEntry(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > kIndexValueMaxBytes) return Result<v1::BlockEntry>{Error(UV_EMSGSIZE)};
  // 空值不是"全默认消息"，是坏数据：直接拒，别让下游拿到一条 index_version=0 的条目。
  if (bytes.empty()) return Result<v1::BlockEntry>{Error(UV_EPROTO)};
  v1::BlockEntry parsed;
  google::protobuf::io::CodedInputStream input(bytes.data(), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kIndexValueMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<v1::BlockEntry>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<v1::BlockEntry>{Error(UV_EPROTO)};
  return parsed;
}

Result<v1::FileMeta> ParseFileMeta(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > kIndexValueMaxBytes) return Result<v1::FileMeta>{Error(UV_EMSGSIZE)};
  // 空值不是"全默认消息"，是坏数据：直接拒，别让下游拿到一条 index_version=0 的条目。
  if (bytes.empty()) return Result<v1::FileMeta>{Error(UV_EPROTO)};
  v1::FileMeta parsed;
  google::protobuf::io::CodedInputStream input(bytes.data(), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kIndexValueMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<v1::FileMeta>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<v1::FileMeta>{Error(UV_EPROTO)};
  return parsed;
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeBlockEntryProto(const BlockEntry& entry) {
  // 与旧编码同口径的写侧自洽检查：这些是调用方错误，不能写进 Redis 让读侧猜。
  if (entry.index_version != kIndexFormatVersion) return Error(UV_EINVAL);
  if (entry.replica_count != entry.replicas.size()) return Error(UV_EINVAL);
  auto blocks = BlockLayout::Count(entry.total_size);
  if (!blocks) return Error(blocks.error());
  if (entry.block_id >= blocks.value()) return Error(UV_EINVAL);
  if (TooLong(entry.manifest_ref) || TooLong(entry.schedule_hint)) return Error(UV_EMSGSIZE);

  v1::BlockEntry out;
  out.set_index_version(entry.index_version);
  SetDigest(entry.file_id_sha256, out.mutable_file_id_sha256());
  out.set_block_id(entry.block_id);
  out.set_total_size(entry.total_size);
  SetDigest(entry.block_sha256, out.mutable_block_sha256());
  out.set_status(ToProto(entry.status));
  if (entry.created_at) out.mutable_created_at()->set_value(*entry.created_at);
  if (entry.updated_at) out.mutable_updated_at()->set_value(*entry.updated_at);
  out.set_replica_count(entry.replica_count);
  for (const auto& replica : entry.replicas) {
    if (TooLong(replica.node_id) || TooLong(replica.endpoint_ref) ||
        TooLong(replica.zone_ref))
      return Error(UV_EMSGSIZE);
    auto* item = out.add_replicas();
    item->set_node_id(replica.node_id);
    item->set_endpoint_ref(replica.endpoint_ref);
    item->set_state(ToProto(replica.state));
    if (replica.reported_hash) SetDigest(*replica.reported_hash, item->mutable_reported_hash());
    if (replica.last_report_at) item->mutable_last_report_at()->set_value(*replica.last_report_at);
    if (replica.load) item->mutable_load()->set_value(*replica.load);
    if (replica.weight) item->mutable_weight()->set_value(*replica.weight);
    if (replica.priority) item->mutable_priority()->set_value(*replica.priority);
    if (replica.capability_flags)
      item->mutable_capability_flags()->set_value(*replica.capability_flags);
    if (replica.verified) item->mutable_verified()->set_value(*replica.verified);
    if (replica.endpoint_type) item->mutable_endpoint_type()->set_value(*replica.endpoint_type);
    item->set_zone_ref(replica.zone_ref);
  }
  out.set_manifest_ref(entry.manifest_ref);
  if (entry.content_root_hash) SetDigest(*entry.content_root_hash, out.mutable_content_root_hash());
  out.set_schedule_hint(entry.schedule_hint);
  if (entry.confirmed_at) out.mutable_confirmed_at()->set_value(*entry.confirmed_at);

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kIndexValueMaxBytes) return Error(UV_EMSGSIZE);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<BlockEntry> DecodeBlockEntryProto(std::span<const std::uint8_t> bytes) {
  auto parsed = ParseBlockEntry(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  BlockEntry entry;
  if (in.index_version() > 0xFFFF) return Error(UV_EPROTO);
  entry.index_version = static_cast<std::uint16_t>(in.index_version());
  if (entry.index_version != kIndexFormatVersion) return Error(UV_ENOTSUP);
  if (!ReadDigest(in.file_id_sha256(), &entry.file_id_sha256)) return Error(UV_EINVAL);
  if (!ReadDigest(in.block_sha256(), &entry.block_sha256)) return Error(UV_EINVAL);
  entry.block_id = in.block_id();
  entry.total_size = in.total_size();
  auto blocks = BlockLayout::Count(entry.total_size);
  if (!blocks) return Error(blocks.error());
  if (entry.block_id >= blocks.value()) return Error(UV_EINVAL);
  auto status = FromProto(in.status());
  if (!status) return Error(status.error());
  entry.status = status.value();
  if (in.has_created_at()) entry.created_at = in.created_at().value();
  if (in.has_updated_at()) entry.updated_at = in.updated_at().value();
  entry.replica_count = in.replica_count();
  if (entry.replica_count != static_cast<std::uint32_t>(in.replicas_size()))
    return Error(UV_EINVAL);
  entry.replicas.reserve(in.replicas_size());
  for (const auto& item : in.replicas()) {
    ReplicaInfo replica;
    replica.node_id = item.node_id();
    replica.endpoint_ref = item.endpoint_ref();
    auto state = FromProto(item.state());
    if (!state) return Error(state.error());
    replica.state = state.value();
    if (item.has_reported_hash()) {
      Digest digest{};
      if (!ReadDigest(item.reported_hash(), &digest)) return Error(UV_EINVAL);
      replica.reported_hash = digest;
    }
    if (item.has_last_report_at()) replica.last_report_at = item.last_report_at().value();
    if (item.has_load()) {
      if (item.load().value() > 0xFFFFFFFFu) return Error(UV_EPROTO);
      replica.load = item.load().value();
    }
    if (item.has_weight()) replica.weight = item.weight().value();
    if (item.has_priority()) replica.priority = item.priority().value();
    if (item.has_capability_flags()) replica.capability_flags = item.capability_flags().value();
    if (item.has_verified()) {
      if (item.verified().value() > 0xFFu) return Error(UV_EPROTO);
      replica.verified = static_cast<std::uint8_t>(item.verified().value());
    }
    if (item.has_endpoint_type()) {
      if (item.endpoint_type().value() > 0xFFu) return Error(UV_EPROTO);
      replica.endpoint_type = static_cast<std::uint8_t>(item.endpoint_type().value());
    }
    replica.zone_ref = item.zone_ref();
    entry.replicas.push_back(std::move(replica));
  }
  entry.manifest_ref = in.manifest_ref();
  if (in.has_content_root_hash()) {
    Digest digest{};
    if (!ReadDigest(in.content_root_hash(), &digest)) return Error(UV_EINVAL);
    entry.content_root_hash = digest;
  }
  entry.schedule_hint = in.schedule_hint();
  if (in.has_confirmed_at()) entry.confirmed_at = in.confirmed_at().value();
  return entry;
}

Result<std::vector<std::uint8_t>> EncodeFileMetaProto(const FileMeta& meta) {
  if (meta.index_version != kIndexFormatVersion) return Error(UV_EINVAL);
  if (meta.block_size != kBlockSize || meta.piece_size != kPieceSize) return Error(UV_EINVAL);
  auto blocks = BlockLayout::Count(meta.total_size);
  if (!blocks) return Error(blocks.error());
  if (meta.block_count != blocks.value()) return Error(UV_EINVAL);
  if (TooLong(meta.catalog_ref)) return Error(UV_EMSGSIZE);

  v1::FileMeta out;
  out.set_index_version(meta.index_version);
  SetDigest(meta.file_id_sha256, out.mutable_file_id_sha256());
  out.set_total_size(meta.total_size);
  out.set_block_size(meta.block_size);
  out.set_piece_size(meta.piece_size);
  out.set_block_count(meta.block_count);
  out.set_status(ToProto(meta.status));
  if (meta.created_at) out.mutable_created_at()->set_value(*meta.created_at);
  if (meta.updated_at) out.mutable_updated_at()->set_value(*meta.updated_at);
  if (meta.content_root_hash) SetDigest(*meta.content_root_hash, out.mutable_content_root_hash());
  out.set_catalog_ref(meta.catalog_ref);

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kIndexValueMaxBytes) return Error(UV_EMSGSIZE);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<FileMeta> DecodeFileMetaProto(std::span<const std::uint8_t> bytes) {
  auto parsed = ParseFileMeta(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  FileMeta meta;
  if (in.index_version() > 0xFFFF) return Error(UV_EPROTO);
  meta.index_version = static_cast<std::uint16_t>(in.index_version());
  if (meta.index_version != kIndexFormatVersion) return Error(UV_ENOTSUP);
  if (!ReadDigest(in.file_id_sha256(), &meta.file_id_sha256)) return Error(UV_EINVAL);
  meta.total_size = in.total_size();
  meta.block_size = in.block_size();
  meta.piece_size = in.piece_size();
  meta.block_count = in.block_count();
  if (meta.block_size != kBlockSize || meta.piece_size != kPieceSize) return Error(UV_EINVAL);
  auto blocks = BlockLayout::Count(meta.total_size);
  if (!blocks) return Error(blocks.error());
  if (meta.block_count != blocks.value()) return Error(UV_EINVAL);
  auto status = FromProto(in.status());
  if (!status) return Error(status.error());
  meta.status = status.value();
  if (in.has_created_at()) meta.created_at = in.created_at().value();
  if (in.has_updated_at()) meta.updated_at = in.updated_at().value();
  if (in.has_content_root_hash()) {
    Digest digest{};
    if (!ReadDigest(in.content_root_hash(), &digest)) return Error(UV_EINVAL);
    meta.content_root_hash = digest;
  }
  meta.catalog_ref = in.catalog_ref();
  return meta;
}

Result<std::vector<std::uint8_t>> AppendProtoCopy(std::span<const std::uint8_t> legacy,
                                                 std::span<const std::uint8_t> proto_body) {
  if (proto_body.size() > kIndexValueMaxBytes) return Error(UV_EMSGSIZE);
  const std::size_t total = legacy.size() + 6 + proto_body.size();
  if (total > kIndexValueMaxBytes) return Error(UV_EMSGSIZE);

  std::vector<std::uint8_t> out;
  out.reserve(total);
  out.insert(out.end(), legacy.begin(), legacy.end());
  out.push_back(static_cast<std::uint8_t>((kProtoCopyTag >> 8) & 0xFF));
  out.push_back(static_cast<std::uint8_t>(kProtoCopyTag & 0xFF));
  const auto len = static_cast<std::uint32_t>(proto_body.size());
  out.push_back(static_cast<std::uint8_t>((len >> 24) & 0xFF));
  out.push_back(static_cast<std::uint8_t>((len >> 16) & 0xFF));
  out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
  out.push_back(static_cast<std::uint8_t>(len & 0xFF));
  out.insert(out.end(), proto_body.begin(), proto_body.end());
  return out;
}

Result<std::span<const std::uint8_t>> FindProtoCopy(std::span<const std::uint8_t> value) {
  std::size_t pos = 0;
  while (pos + 6 <= value.size()) {
    const auto tag = static_cast<std::uint16_t>((value[pos] << 8) | value[pos + 1]);
    const auto len = (static_cast<std::uint32_t>(value[pos + 2]) << 24) |
                     (static_cast<std::uint32_t>(value[pos + 3]) << 16) |
                     (static_cast<std::uint32_t>(value[pos + 4]) << 8) |
                     static_cast<std::uint32_t>(value[pos + 5]);
    const std::size_t body = pos + 6;
    if (body + len > value.size()) return Result<std::span<const std::uint8_t>>{Error(UV_EPROTO)};
    if (tag == kProtoCopyTag) return value.subspan(body, len);
    pos = body + len;
  }
  if (pos != value.size()) return Result<std::span<const std::uint8_t>>{Error(UV_EPROTO)};
  return Result<std::span<const std::uint8_t>>{Error(UV_ENOENT)};
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF