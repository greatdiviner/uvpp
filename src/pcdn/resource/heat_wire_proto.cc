// uvpp - heat 上报 / 分片元数据 <-> uvpp.v1 protobuf（protobuf-lite，P4）。
//
// 设计边界见 include/uvpp/pcdn/resource/heat_wire_proto.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/heat_wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/error.h>
#include <uvpp/proto.h>
#include <uvpp/v1/heat.pb.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <cstring>
#include <string>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace heat {
namespace {

using resource::Digest;
using resource::kDigestBytes;

constexpr std::size_t kMaxNodeIdBytes = 128;
constexpr std::size_t kMaxDeltas = 4096;        // 单条上报的 delta 条数上限

template <typename Message>
Result<Message> Parse(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) return Result<Message>{Error(UV_EPROTO)};
  Message parsed;
  google::protobuf::io::CodedInputStream input(bytes.data(), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kHeatReportMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<Message>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<Message>{Error(UV_EPROTO)};
  return parsed;
}

bool IsZeroDigest(const Digest& digest) {
  for (std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

Result<void> ValidateKey(const HeatKey& key) {
  switch (key.kind) {
    case HeatKind::kPiece:
      return Result<void>{};
    case HeatKind::kFile:
      if (IsZeroDigest(key.file_id_sha256)) return Error(UV_EINVAL);
      return Result<void>{};
  }
  return Error(UV_EINVAL);  // 0/3.. 一律拒，不降级成默认 kind
}

void SetKey(const HeatKey& key, v1::HeatKey* out) {
  out->set_kind(key.kind == HeatKind::kFile ? v1::HEAT_KIND_FILE : v1::HEAT_KIND_PIECE);
  if (key.kind == HeatKind::kPiece) {
    out->set_group(key.group);
    out->set_index(key.index);
    return;
  }
  out->mutable_file_id_sha256()->set_sha256(
      reinterpret_cast<const char*>(key.file_id_sha256.data()), key.file_id_sha256.size());
}

Result<HeatKey> ReadKey(const v1::HeatKey& in) {
  HeatKey key;
  switch (in.kind()) {
    case v1::HEAT_KIND_PIECE:
      key = HeatKey::Piece(in.group(), in.index());
      return key;
    case v1::HEAT_KIND_FILE: {
      const auto& bytes = in.file_id_sha256().sha256();
      if (bytes.size() != kDigestBytes) return Result<HeatKey>{Error(UV_EINVAL)};
      Digest digest{};
      std::memcpy(digest.data(), bytes.data(), kDigestBytes);
      key = HeatKey::File(digest);
      return key;
    }
    default:
      return Result<HeatKey>{Error(UV_ENOTSUP)};
  }
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeHeatReport(const HeatReport& report) {
  if (report.node_id.empty() || report.node_id.size() > kMaxNodeIdBytes) {
    return Error(UV_EINVAL);
  }
  if (report.deltas.size() > kMaxDeltas) return Error(UV_E2BIG);
  for (const HeatDelta& delta : report.deltas) {
    auto ok = ValidateKey(delta.key);
    if (!ok) return Error(ok.error());
  }

  v1::HeatReport out;
  out.set_node_id(report.node_id);
  out.set_epoch(report.epoch);
  out.set_seq(report.seq);
  for (const HeatDelta& delta : report.deltas) {
    auto* item = out.add_deltas();
    SetKey(delta.key, item->mutable_key());
    item->set_hits(delta.hits);
    item->set_bytes(delta.bytes);
  }

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kHeatReportMaxBytes) return Error(UV_EMSGSIZE);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<HeatReport> DecodeHeatReport(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > kHeatReportMaxBytes) return Error(UV_EMSGSIZE);
  auto parsed = Parse<v1::HeatReport>(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  HeatReport report;
  report.node_id = in.node_id();
  if (report.node_id.empty() || report.node_id.size() > kMaxNodeIdBytes) {
    return Error(UV_EINVAL);
  }
  report.epoch = in.epoch();
  report.seq = in.seq();
  if (in.deltas_size() > static_cast<int>(kMaxDeltas)) return Error(UV_E2BIG);
  report.deltas.reserve(in.deltas_size());
  for (const auto& item : in.deltas()) {
    HeatDelta delta;
    auto key = ReadKey(item.key());
    if (!key) return Error(key.error());
    delta.key = key.value();
    delta.hits = item.hits();
    delta.bytes = item.bytes();
    report.deltas.push_back(std::move(delta));
  }
  return report;
}

Result<std::vector<std::uint8_t>> EncodeShardMetaProto(const ShardMeta& meta) {
  v1::HeatShardMeta out;
  out.set_tick_60s(meta.tick_60s);
  out.set_tick_300s(meta.tick_300s);
  out.set_tick_3600s(meta.tick_3600s);
  out.set_top_projected_at(meta.top_projected_at);
  out.set_rollup_flushed_at(meta.rollup_flushed_at);

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<ShardMeta> DecodeShardMetaProto(std::span<const std::uint8_t> bytes) {
  auto parsed = Parse<v1::HeatShardMeta>(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  // `initialized` 不来自 protobuf：它表示"这条 meta 是否真的存在过"，
  // 由 Redis 侧"读出空 HASH"判定，编码里不重复存一份状态位。
  ShardMeta meta;
  meta.initialized = true;
  meta.tick_60s = in.tick_60s();
  meta.tick_300s = in.tick_300s();
  meta.tick_3600s = in.tick_3600s();
  meta.top_projected_at = in.top_projected_at();
  meta.rollup_flushed_at = in.rollup_flushed_at();
  return meta;
}

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
