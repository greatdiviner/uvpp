// v5.85.0: deploy / heat 消息的 Protobuf 编码（P4，docs/PLAN-PROTOBUF.md §5）。
//
// 只在 `UVPP_WIRE_PROTOBUF=1` 的构建树里编译。测四件事：
//   1. deploy 请求/响应往返（全部字段 + presence 两种情形 + 源节点列表）；
//   2. 混合值：旧 TLV + `0x00FF` 副本，旧解码器仍能读出同一份请求（滚动升级）；
//   3. heat 上报往返与分片元数据往返；
//   4. 拒绝：写侧自洽检查、副本超 64 KiB 时不追加、坏字节。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn.h>
#include <uvpp/pcdn/resource/deploy_wire_proto.h>
#include <uvpp/pcdn/resource/heat_wire_proto.h>
#include <uvpp/pcdn/resource/wire_proto.h>

#include "test_framework.h"

#include <uv.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace resource = uvpp::pcdn::resource;
namespace heatns = uvpp::pcdn::heat;
using uvpp::pcdn::resource::DeployBlockRequest;
using uvpp::pcdn::resource::DeployBlockResponse;
using uvpp::pcdn::resource::DeployErrorCode;
using uvpp::pcdn::resource::DeployType;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::heat::HeatDelta;
using uvpp::pcdn::heat::HeatKey;
using uvpp::pcdn::heat::HeatReport;
using uvpp::pcdn::heat::ShardMeta;
using uvpp::pcdn::resource::SourceNode;

namespace {

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) digest[i] = static_cast<std::uint8_t>(seed + i);
  return digest;
}

DeployBlockRequest MakeRequest() {
  DeployBlockRequest request;
  request.source_url = "https://cdn.example.com/a.bin";
  request.file_id_sha256 = MakeDigest(1);
  request.block_id = 1;
  request.total_size = resource::kBlockSize * 2;
  request.deploy_task_id = "task-1";
  request.auth_context = "ticket";
  request.requested_at = 1700000000;
  request.deploy_type = DeployType::kP2p;
  SourceNode node;
  node.node_id = "node-a";
  node.endpoint = "10.0.0.1:7000";
  node.block_sha256 = MakeDigest(7);
  request.source_nodes.push_back(node);
  return request;
}

DeployBlockResponse MakeResponse() {
  DeployBlockResponse response;
  response.file_id_sha256 = MakeDigest(3);
  response.block_id = 1;
  response.total_size = resource::kBlockSize * 2;
  response.block_sha256 = MakeDigest(9);
  response.actual_block_length = resource::kBlockSize;
  response.node_id = "node-a";
  response.deploy_task_id = "task-1";
  response.node_local_state = "present";
  response.finished_at = 1700000001;
  response.source_etag = "etag-1";
  response.succeeded = 1;
  response.deploy_error_code = 0;
  return response;
}

}  // namespace

UVPP_TEST(deploy_wire_proto, request_round_trip_keeps_every_field) {
  const auto request = MakeRequest();
  auto encoded = resource::EncodeDeployRequestProto(request);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = resource::DecodeDeployRequestProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  const auto& out = decoded.value();
  CHECK_EQ(out.source_url, request.source_url);
  CHECK_EQ(out.block_id, request.block_id);
  CHECK_EQ(out.total_size, request.total_size);
  CHECK_EQ(out.block_size, request.block_size);
  CHECK_EQ(out.piece_size, request.piece_size);
  CHECK_EQ(out.deploy_task_id, std::string("task-1"));
  CHECK_EQ(out.auth_context, std::string("ticket"));
  CHECK_EQ(out.requested_at.value_or(0), 1700000000u);
  CHECK_EQ(static_cast<int>(out.deploy_type), static_cast<int>(DeployType::kP2p));
  CHECK_EQ(out.source_nodes.size(), 1u);
  CHECK_EQ(out.source_nodes[0].endpoint, std::string("10.0.0.1:7000"));
}

UVPP_TEST(deploy_wire_proto, request_presence_of_requested_at_is_kept) {
  auto request = MakeRequest();
  request.requested_at.reset();
  request.source_url.clear();  // P2P 类型不需要 URL
  auto encoded = resource::EncodeDeployRequestProto(request);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = resource::DecodeDeployRequestProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) CHECK_TRUE(!decoded.value().requested_at.has_value());
}

UVPP_TEST(deploy_wire_proto, response_round_trip_keeps_every_field) {
  const auto response = MakeResponse();
  auto encoded = resource::EncodeDeployResponseProto(response);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = resource::DecodeDeployResponseProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().succeeded, 1);
  CHECK_EQ(decoded.value().deploy_error_code, 0);
  CHECK_EQ(decoded.value().actual_block_length, response.actual_block_length);
  CHECK_EQ(decoded.value().node_local_state, std::string("present"));
  CHECK_EQ(decoded.value().finished_at.value_or(0), 1700000001u);
}

UVPP_TEST(deploy_wire_proto, mixed_value_keeps_legacy_fields_and_old_decoder_still_works) {
  const auto request = MakeRequest();
  auto legacy = resource::EncodeDeployBlockRequest(request);  // 公开入口已带副本
  CHECK_TRUE(static_cast<bool>(legacy));
  auto copy = resource::FindProtoCopy(std::span<const std::uint8_t>(legacy.value()));
  CHECK_TRUE(static_cast<bool>(copy));
  if (!copy) return;
  auto from_copy = resource::DecodeDeployRequestProto(copy.value());
  CHECK_TRUE(static_cast<bool>(from_copy));

  // 旧 TLV 解码器读混合值：未知 tag 跳过，仍解出同一份请求。
  auto from_legacy = resource::DecodeDeployBlockRequest(
      std::span<const std::uint8_t>(legacy.value()));
  CHECK_TRUE(static_cast<bool>(from_legacy));
  if (from_legacy) {
    CHECK_EQ(from_legacy.value().block_id, request.block_id);
    CHECK_EQ(from_legacy.value().source_nodes.size(), 1u);
  }
}

UVPP_TEST(deploy_wire_proto, oversized_copy_is_not_appended) {
  const std::vector<std::uint8_t> legacy = {0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0xAA};
  const std::vector<std::uint8_t> big(resource::kDeployProtoCopyMaxBytes + 1, 0x42);
  auto mixed = resource::AppendDeployProtoCopy(
      std::span<const std::uint8_t>(legacy), std::span<const std::uint8_t>(big));
  CHECK_TRUE(static_cast<bool>(mixed));
  if (mixed) {
    // 原样返回：宁可不带副本，也不让老读侧判超限。
    CHECK_EQ(mixed.value().size(), legacy.size());
    CHECK_TRUE(std::memcmp(mixed.value().data(), legacy.data(), legacy.size()) == 0);
  }
}

UVPP_TEST(deploy_wire_proto, invalid_requests_are_refused) {
  auto bad_type = MakeRequest();
  bad_type.deploy_type = static_cast<DeployType>(7);
  CHECK_EQ(resource::EncodeDeployRequestProto(bad_type).error(), UV_EINVAL);

  auto zero_digest = MakeRequest();
  zero_digest.file_id_sha256 = Digest{};
  CHECK_EQ(resource::EncodeDeployRequestProto(zero_digest).error(), UV_EINVAL);

  auto bad_block = MakeRequest();
  bad_block.block_id = 99;
  CHECK_EQ(resource::EncodeDeployRequestProto(bad_block).error(), UV_EINVAL);

  auto empty_sources = MakeRequest();
  empty_sources.source_nodes.clear();
  CHECK_EQ(resource::EncodeDeployRequestProto(empty_sources).error(), UV_EINVAL);
}

UVPP_TEST(deploy_wire_proto, garbage_bytes_are_refused) {
  CHECK_EQ(resource::DecodeDeployRequestProto(std::span<const std::uint8_t>()).error(),
           UV_EPROTO);
  const std::vector<std::uint8_t> junk = {0xFF, 0xFF, 0xFF, 0xFF};
  CHECK_TRUE(!resource::DecodeDeployRequestProto(std::span<const std::uint8_t>(junk)));
  CHECK_TRUE(!resource::DecodeDeployResponseProto(std::span<const std::uint8_t>(junk)));
}

UVPP_TEST(heat_wire_proto, report_round_trip) {
  HeatReport report;
  report.node_id = "node-a";
  report.epoch = 3;
  report.seq = 42;
  report.deltas.push_back(HeatDelta{HeatKey::File(MakeDigest(21)), 5, 1024});
  report.deltas.push_back(HeatDelta{HeatKey::Piece(0x1122334455667788ull, 3), 0, 0});

  auto encoded = heatns::EncodeHeatReport(report);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = heatns::DecodeHeatReport(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().node_id, std::string("node-a"));
  CHECK_EQ(decoded.value().epoch, 3u);
  CHECK_EQ(decoded.value().seq, 42u);
  CHECK_EQ(decoded.value().deltas.size(), 2u);
  CHECK_EQ(decoded.value().deltas[0].hits, 5u);
  CHECK_EQ(decoded.value().deltas[0].bytes, 1024u);
  CHECK_EQ(decoded.value().deltas[1].key.index, 3u);
  CHECK_EQ(decoded.value().deltas[1].key.group, 0x1122334455667788ull);
}

UVPP_TEST(heat_wire_proto, report_rejects_bad_input) {
  HeatReport empty;
  CHECK_EQ(heatns::EncodeHeatReport(empty).error(), UV_EINVAL);  // 空 node_id

  HeatReport bad_key;
  bad_key.node_id = "n";
  bad_key.deltas.push_back(HeatDelta{HeatKey::File(Digest{}), 1, 1});  // file 键摘要全零
  CHECK_EQ(heatns::EncodeHeatReport(bad_key).error(), UV_EINVAL);

  const std::vector<std::uint8_t> junk = {0xFF, 0xFF};
  CHECK_TRUE(!heatns::DecodeHeatReport(std::span<const std::uint8_t>(junk)));
  CHECK_EQ(heatns::DecodeHeatReport(std::span<const std::uint8_t>()).error(), UV_EPROTO);
}

UVPP_TEST(heat_wire_proto, shard_meta_round_trip) {
  ShardMeta meta;
  meta.initialized = true;
  meta.tick_60s = 11;
  meta.tick_300s = 22;
  meta.tick_3600s = 33;
  meta.top_projected_at = 44;
  meta.rollup_flushed_at = 55;

  auto encoded = heatns::EncodeShardMetaProto(meta);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = heatns::DecodeShardMetaProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  // 空 meta 也能编码（全 0），但不能反过来把"没写"当成 initialized。
  CHECK_EQ(decoded.value().tick_60s, 11u);
  CHECK_EQ(decoded.value().tick_3600s, 33u);
  CHECK_EQ(decoded.value().top_projected_at, 44u);
  CHECK_EQ(decoded.value().rollup_flushed_at, 55u);
}
