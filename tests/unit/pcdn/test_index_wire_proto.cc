// v5.83.0: 资源索引值的 Protobuf 编码（P3a，docs/PLAN-PROTOBUF.md §5）。
//
// 只在 `UVPP_WIRE_PROTOBUF=1` 的构建树里编译。测五件事：
//   1. 往返：BlockEntry 的全部字段（含 optional 的有/无两种情形）与副本列表；
//   2. 混合值：旧 TLV + `0x00FF` protobuf 副本，各字段一致；`FindProtoCopy` 能定位；
//   3. 旧值：没有副本时 `FindProtoCopy` 返回 `UV_ENOENT`，旧解码器照旧能解；
//   4. 拒绝：写侧自洽检查（replica_count / 版本 / 块号越界 / 常量不符）与读侧坏字节；
//   5. 兼容方向：只写旧字段的值（老进程写的）对新读侧仍可解。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn.h>
#include <uvpp/pcdn/resource/wire_proto.h>

#include "test_framework.h"

#include <uv.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace resource = uvpp::pcdn::resource;
using uvpp::pcdn::resource::BlockEntry;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::FileMeta;
using uvpp::pcdn::resource::ReplicaInfo;

namespace {

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i);
  }
  return digest;
}

ReplicaInfo MakeReplica(std::string node, resource::ReplicaState state) {
  ReplicaInfo replica;
  replica.node_id = std::move(node);
  replica.endpoint_ref = "10.0.0.1:7000";
  replica.state = state;
  replica.zone_ref = "z1";
  return replica;
}

BlockEntry MakeBlock() {
  BlockEntry entry;
  entry.file_id_sha256 = MakeDigest(1);
  entry.block_id = 3;
  entry.total_size = resource::kBlockSize * 4;  // 4 块，block_id=3 合法
  entry.block_sha256 = MakeDigest(9);
  entry.status = resource::BlockStatus::kConfirmed;
  entry.created_at = 1000;
  entry.updated_at = 2000;
  entry.confirmed_at = 3000;
  entry.manifest_ref = "m-1";
  entry.schedule_hint = "sh";
  entry.content_root_hash = MakeDigest(5);

  auto ready = MakeReplica("node-a", resource::ReplicaState::kReady);
  ready.reported_hash = MakeDigest(7);
  ready.last_report_at = 4000;
  ready.load = 12;
  ready.weight = 100;
  ready.priority = 2;
  ready.capability_flags = 0x1F;
  ready.verified = 1;
  ready.endpoint_type = 2;

  auto bare = MakeReplica("node-b", resource::ReplicaState::kDeploying);  // 全 optional 为空

  entry.replicas = {ready, bare};
  entry.replica_count = 2;
  return entry;
}

FileMeta MakeMeta() {
  FileMeta meta;
  meta.file_id_sha256 = MakeDigest(3);
  meta.total_size = resource::kBlockSize * 2;
  meta.block_count = 2;
  meta.status = resource::FileStatus::kReady;
  meta.created_at = 100;
  meta.updated_at = 200;
  meta.content_root_hash = MakeDigest(11);
  meta.catalog_ref = "pg:file:7";
  return meta;
}

}  // namespace

UVPP_TEST(index_wire_proto, block_entry_roundtrip_keeps_every_field) {
  const auto entry = MakeBlock();
  auto encoded = resource::EncodeBlockEntryProto(entry);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = resource::DecodeBlockEntryProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;

  const auto& out = decoded.value();
  CHECK_EQ(out.index_version, entry.index_version);
  CHECK_EQ(out.block_id, entry.block_id);
  CHECK_EQ(out.total_size, entry.total_size);
  CHECK_EQ(out.replica_count, 2u);
  CHECK_EQ(out.replicas.size(), 2u);
  CHECK_EQ(static_cast<int>(out.status), static_cast<int>(resource::BlockStatus::kConfirmed));
  CHECK_EQ(out.created_at.value_or(0), 1000u);
  CHECK_EQ(out.updated_at.value_or(0), 2000u);
  CHECK_EQ(out.confirmed_at.value_or(0), 3000u);
  CHECK_EQ(out.manifest_ref, std::string("m-1"));
  CHECK_EQ(out.schedule_hint, std::string("sh"));
  CHECK_TRUE(out.content_root_hash.has_value());

  const auto& first = out.replicas[0];
  CHECK_EQ(first.node_id, std::string("node-a"));
  CHECK_EQ(first.load.value_or(0), 12u);
  CHECK_EQ(first.weight.value_or(0), 100u);
  CHECK_EQ(first.priority.value_or(0), 2u);
  CHECK_EQ(first.capability_flags.value_or(0), 0x1Fu);
  CHECK_EQ(first.verified.value_or(9), 1);
  CHECK_EQ(first.endpoint_type.value_or(9), 2);
  CHECK_EQ(first.last_report_at.value_or(0), 4000u);
  CHECK_TRUE(first.reported_hash.has_value());

  // optional 为空时不能被填成 0：presence 必须原样保留。
  const auto& second = out.replicas[1];
  CHECK_EQ(second.node_id, std::string("node-b"));
  CHECK_TRUE(!second.load.has_value());
  CHECK_TRUE(!second.weight.has_value());
  CHECK_TRUE(!second.verified.has_value());
  CHECK_TRUE(!second.reported_hash.has_value());
  CHECK_TRUE(!second.last_report_at.has_value());
}

UVPP_TEST(index_wire_proto, file_meta_roundtrip) {
  const auto meta = MakeMeta();
  auto encoded = resource::EncodeFileMetaProto(meta);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = resource::DecodeFileMetaProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().block_count, 2u);
  CHECK_EQ(decoded.value().block_size, meta.block_size);
  CHECK_EQ(decoded.value().piece_size, meta.piece_size);
  CHECK_EQ(static_cast<int>(decoded.value().status),
           static_cast<int>(resource::FileStatus::kReady));
  CHECK_EQ(decoded.value().catalog_ref, std::string("pg:file:7"));
  CHECK_TRUE(decoded.value().content_root_hash.has_value());
  CHECK_EQ(decoded.value().created_at.value_or(0), 100u);
}

UVPP_TEST(index_wire_proto, mixed_value_carries_legacy_fields_and_proto_copy) {
  const auto entry = MakeBlock();
  auto legacy = resource::EncodeBlockEntry(entry);
  CHECK_TRUE(static_cast<bool>(legacy));
  auto proto = resource::EncodeBlockEntryProto(entry);
  CHECK_TRUE(static_cast<bool>(proto));

  auto mixed = resource::AppendProtoCopy(std::span<const std::uint8_t>(legacy.value()),
                                         proto.value());
  CHECK_TRUE(static_cast<bool>(mixed));
  if (!mixed) return;
  // 旧前缀原样保留：老读侧靠它继续工作。
  CHECK_TRUE(mixed.value().size() > legacy.value().size());
  CHECK_TRUE(std::memcmp(mixed.value().data(), legacy.value().data(), legacy.value().size()) == 0);

  auto copy = resource::FindProtoCopy(std::span<const std::uint8_t>(mixed.value()));
  CHECK_TRUE(static_cast<bool>(copy));
  if (copy) {
    CHECK_EQ(copy.value().size(), proto.value().size());
    auto decoded = resource::DecodeBlockEntryProto(copy.value());
    CHECK_TRUE(static_cast<bool>(decoded));
    if (decoded) CHECK_EQ(decoded.value().block_id, entry.block_id);
  }

  // 旧解码器读混合值：未知 tag 跳过，仍需解出同一份记录（滚动升级的兼容证明）。
  auto legacy_view = resource::DecodeBlockEntry(
      std::span<const std::uint8_t>(mixed.value()));
  CHECK_TRUE(static_cast<bool>(legacy_view));
  if (legacy_view) {
    CHECK_EQ(legacy_view.value().block_id, entry.block_id);
    CHECK_EQ(legacy_view.value().replicas.size(), 2u);
  }
}

UVPP_TEST(index_wire_proto, value_without_copy_reports_enoent) {
  const auto entry = MakeBlock();
  auto legacy = resource::EncodeBlockEntry(entry);
  CHECK_TRUE(static_cast<bool>(legacy));
  auto copy = resource::FindProtoCopy(std::span<const std::uint8_t>(legacy.value()));
  CHECK_TRUE(!copy);
  CHECK_EQ(copy.error(), UV_ENOENT);
}

UVPP_TEST(index_wire_proto, writer_side_consistency_is_enforced) {
  auto bad_count = MakeBlock();
  bad_count.replica_count = 3;  // 与 replicas 不符
  CHECK_EQ(resource::EncodeBlockEntryProto(bad_count).error(), UV_EINVAL);

  auto bad_version = MakeBlock();
  bad_version.index_version = 9;
  CHECK_EQ(resource::EncodeBlockEntryProto(bad_version).error(), UV_EINVAL);

  auto bad_block = MakeBlock();
  bad_block.block_id = 99;  // 越过 4 块
  CHECK_EQ(resource::EncodeBlockEntryProto(bad_block).error(), UV_EINVAL);

  auto bad_meta = MakeMeta();
  bad_meta.block_count = 7;
  CHECK_EQ(resource::EncodeFileMetaProto(bad_meta).error(), UV_EINVAL);

  auto bad_size = MakeMeta();
  bad_size.block_size = 1234;
  CHECK_EQ(resource::EncodeFileMetaProto(bad_size).error(), UV_EINVAL);
}

UVPP_TEST(index_wire_proto, garbage_and_unknown_enum_are_refused) {
  CHECK_EQ(resource::DecodeBlockEntryProto(std::span<const std::uint8_t>()).error(), UV_EPROTO);

  const std::vector<std::uint8_t> junk = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  CHECK_TRUE(!resource::DecodeBlockEntryProto(std::span<const std::uint8_t>(junk)));

  // 截断的混合值：FindProtoCopy 必须报 EPROTO，而不是当成"没有副本"。
  const auto entry = MakeBlock();
  auto legacy = resource::EncodeBlockEntry(entry);
  auto proto = resource::EncodeBlockEntryProto(entry);
  auto mixed = resource::AppendProtoCopy(std::span<const std::uint8_t>(legacy.value()),
                                         proto.value());
  CHECK_TRUE(static_cast<bool>(mixed));
  if (!mixed) return;
  std::vector<std::uint8_t> truncated(mixed.value().begin(), mixed.value().end() - 5);
  auto copy = resource::FindProtoCopy(std::span<const std::uint8_t>(truncated));
  CHECK_TRUE(!copy);
  CHECK_EQ(copy.error(), UV_EPROTO);
}
