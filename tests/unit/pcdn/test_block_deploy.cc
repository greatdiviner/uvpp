// Tests for pcdn::resource's deploy path (T5): DeployBlock codec + validation, majority
// voting, streaming SHA-256 verification and HTTP Range/encoding judgement.
// Case numbering follows 任务书 §6.4 / §17.5.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/core/hash.h>
#include <uvpp/pcdn/resource/deploy.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/pcdn/resource/deploy_wire_proto.h>
#endif
#include <uvpp/pcdn/resource/layout.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using uvpp::Result;
using uvpp::pcdn::resource::BlockStreamVerifier;
using uvpp::pcdn::resource::DeployBlockRequest;
using uvpp::pcdn::resource::DeployBlockResponse;
using uvpp::pcdn::resource::DeployErrorCode;
using uvpp::pcdn::resource::DeployPlan;
using uvpp::pcdn::resource::DeployType;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::JudgeRangeResponse;
using uvpp::pcdn::resource::NeedsContentDecoding;
using uvpp::pcdn::resource::RangeVerdict;
using uvpp::pcdn::resource::ResponseMeta;
using uvpp::pcdn::resource::SourceNode;
using uvpp::pcdn::resource::TallyOptions;
using uvpp::pcdn::resource::TallyOutcome;
using uvpp::pcdn::resource::TallyResult;
using uvpp::pcdn::resource::TallyVotes;
using uvpp::pcdn::resource::ValidateDeployRequest;
using uvpp::pcdn::resource::ValidateDeployResponse;
using uvpp::pcdn::resource::Vote;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 13);
  }
  return digest;
}

constexpr std::uint64_t kMiB = 1024ull * 1024ull;

DeployBlockRequest MakeHttpRequest() {
  DeployBlockRequest request;
  request.source_url = "https://origin.example.com/a.bin";
  request.file_id_sha256 = MakeDigest(0x10);
  request.block_id = 1;
  request.total_size = 100 * kMiB;
  request.block_size = uvpp::pcdn::resource::kBlockSize;
  request.piece_size = uvpp::pcdn::resource::kPieceSize;
  request.deploy_task_id = "task-1";
  request.deploy_type = DeployType::kHttp;
  return request;
}

// ---------------------------------------------------------------------------
// 请求判定（§6.2、§17.5 命令字段专项）
// ---------------------------------------------------------------------------

UVPP_TEST(block_deploy, deploy_type_only_accepts_zero_and_one) {
  CHECK_TRUE(uvpp::pcdn::resource::IsValidDeployType(0));
  CHECK_TRUE(uvpp::pcdn::resource::IsValidDeployType(1));
  CHECK_FALSE(uvpp::pcdn::resource::IsValidDeployType(2));
  CHECK_FALSE(uvpp::pcdn::resource::IsValidDeployType(255));

  // 编码侧：2 直接拒绝
  auto request = MakeHttpRequest();
  request.deploy_type = static_cast<DeployType>(2);
  CHECK_EQ(uvpp::pcdn::resource::EncodeDeployBlockRequest(request).error(), UV_EINVAL);

#if defined(UVPP_HAS_PROTOBUF) && UVPP_HAS_PROTOBUF
  // protobuf 构型：手工构造 `deploy_type = 2`（字段 10，varint），解码必须拒，
  // 且按"未知枚举 == UV_ENOTSUP"的口径（与 registry/index 同一条规则），不降级成默认值。
  // 先拿一条合法 protobuf 请求，再在尾部追加 `deploy_type = 2`（字段 10，varint）。
  // protobuf 对同一标量字段后者覆盖前者，所以解出来就是一个未定义的 DeployType。
  auto proto = uvpp::pcdn::resource::EncodeDeployRequestProto(MakeHttpRequest());
  CHECK_TRUE(proto.has_value());
  std::vector<std::uint8_t> payload = *proto;
  payload.push_back(0x50);
  payload.push_back(0x02);
  // 未知 DeployType -> UV_ENOTSUP（与 registry/index 同一条规则），不降级成默认值。
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployRequestProto(payload).error(), UV_ENOTSUP);
  // 喂给公开解码器时更早失败：这些字节没有 0x00FF 副本 -> 走旧 TLV 解析 -> UV_EPROTO。
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployBlockRequest(payload).error(), UV_EPROTO);
#else
  // 旧定长 TLV 构型：手工把 DeployType=255 塞进载荷，必须 UV_EINVAL 而不是降级为默认值。
  auto encoded = uvpp::pcdn::resource::EncodeDeployBlockRequest(MakeHttpRequest());
  CHECK_TRUE(encoded.has_value());
  std::vector<std::uint8_t> payload = *encoded;
  // 最后一个字段就是 0x000A + len 1 + value；把 value 改成 255。
  payload.back() = 0xFF;
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployBlockRequest(payload).error(), UV_EINVAL);
#endif
}

UVPP_TEST(block_deploy, request_requires_source_by_type) {
  auto http_missing_url = MakeHttpRequest();
  http_missing_url.source_url.clear();
  CHECK_EQ(ValidateDeployRequest(http_missing_url).error(), UV_EINVAL);

  auto p2p_missing_nodes = MakeHttpRequest();
  p2p_missing_nodes.deploy_type = DeployType::kP2p;
  CHECK_EQ(ValidateDeployRequest(p2p_missing_nodes).error(), UV_EINVAL);

  SourceNode node;
  node.node_id = "node-a";
  node.endpoint = "1.2.3.4:9000";
  node.block_sha256 = MakeDigest(0x21);
  p2p_missing_nodes.source_nodes.push_back(node);
  CHECK_TRUE(ValidateDeployRequest(p2p_missing_nodes).has_value());
}

UVPP_TEST(block_deploy, request_rejects_layout_constants_and_bad_blocks) {
  auto request = MakeHttpRequest();
  request.block_size = 32 * kMiB;
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_EINVAL);

  request = MakeHttpRequest();
  request.piece_size = 4096;
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_EINVAL);

  request = MakeHttpRequest();
  request.total_size = 0;
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_EINVAL);

  request = MakeHttpRequest();
  request.file_id_sha256 = Digest{};
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_EINVAL);

  // 100 MiB = 2 块（0、1），block_id = 2 越界
  request = MakeHttpRequest();
  request.block_id = 2;
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_EINVAL);

  // 源节点列表超上限
  request = MakeHttpRequest();
  for (std::size_t i = 0; i <= uvpp::pcdn::resource::kMaxSourceNodes; ++i) {
    SourceNode node;
    node.node_id = "n" + std::to_string(i);
    request.source_nodes.push_back(node);
  }
  CHECK_EQ(ValidateDeployRequest(request).error(), UV_E2BIG);
}

UVPP_TEST(block_deploy, request_plan_uses_last_block_short_length) {
  auto plan = ValidateDeployRequest(MakeHttpRequest());
  CHECK_TRUE(plan.has_value());
  CHECK_EQ(plan->block_offset, std::uint64_t{64 * kMiB});
  CHECK_EQ(plan->block_length, std::uint64_t{36 * kMiB});
  CHECK_EQ(static_cast<int>(plan->deploy_type), static_cast<int>(DeployType::kHttp));

  auto first = MakeHttpRequest();
  first.block_id = 0;
  auto first_plan = ValidateDeployRequest(first);
  CHECK_TRUE(first_plan.has_value());
  CHECK_EQ(first_plan->block_offset, std::uint64_t{0});
  CHECK_EQ(first_plan->block_length, std::uint64_t{64 * kMiB});
}

UVPP_TEST(block_deploy, request_roundtrip_including_source_list) {
  auto request = MakeHttpRequest();
  request.deploy_type = DeployType::kP2p;
  request.source_url.clear();
  request.auth_context = "ctx";
  request.requested_at = 1'700'000'000;
  for (int i = 0; i < 3; ++i) {
    SourceNode node;
    node.node_id = "node-" + std::to_string(i);
    node.endpoint = "10.0.0." + std::to_string(i) + ":9000";
    node.block_sha256 = MakeDigest(static_cast<std::uint8_t>(0x30 + i));
    request.source_nodes.push_back(node);
  }

  auto encoded = uvpp::pcdn::resource::EncodeDeployBlockRequest(request);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeDeployBlockRequest(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(static_cast<int>(decoded->deploy_type), static_cast<int>(DeployType::kP2p));
  CHECK_EQ(decoded->source_nodes.size(), std::size_t{3});
  CHECK_EQ(decoded->source_nodes[1].node_id, std::string("node-1"));
  CHECK_EQ(decoded->source_nodes[2].endpoint, std::string("10.0.0.2:9000"));
  CHECK_EQ(decoded->auth_context, std::string("ctx"));
  CHECK_EQ(*decoded->requested_at, std::uint64_t{1'700'000'000});
  CHECK_TRUE(*decoded->file_id_sha256.data() == *request.file_id_sha256.data());
}

UVPP_TEST(block_deploy, request_decode_rejects_missing_type_and_wrong_constants) {
  auto encoded = uvpp::pcdn::resource::EncodeDeployBlockRequest(MakeHttpRequest());
  CHECK_TRUE(encoded.has_value());

  // 砍掉最后 7 个字节 = 去掉 DeployType 字段（Tag 2 + Len 4 + Value 1）
  std::vector<std::uint8_t> no_type(encoded->begin(), encoded->end() - 7);
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployBlockRequest(no_type).error(), UV_EPROTO);

  // 截断一半
  std::vector<std::uint8_t> truncated(encoded->begin(),
                                      encoded->begin() + static_cast<long>(encoded->size() / 2));
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployBlockRequest(truncated).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// 响应判定（§6.3、§17.5）
// ---------------------------------------------------------------------------

DeployPlan MakePlan() {
  DeployPlan plan;
  plan.block_offset = 64 * kMiB;
  plan.block_length = 36 * kMiB;
  plan.deploy_type = DeployType::kHttp;
  return plan;
}

DeployBlockResponse MakeResponse() {
  DeployBlockResponse response;
  response.file_id_sha256 = MakeDigest(0x10);
  response.block_id = 1;
  response.total_size = 100 * kMiB;
  response.block_sha256 = MakeDigest(0x40);
  response.actual_block_length = 36 * kMiB;
  response.node_id = "node-a";
  response.deploy_task_id = "task-1";
  response.finished_at = 1'700'000'500;
  response.succeeded = 1;
  response.deploy_error_code = 0;
  return response;
}

UVPP_TEST(block_deploy, response_success_and_failure_are_consistent) {
  CHECK_TRUE(ValidateDeployResponse(MakeResponse(), MakePlan()).has_value());

  // 成功但错误码非 0：自相矛盾
  auto conflicted = MakeResponse();
  conflicted.deploy_error_code = static_cast<std::uint16_t>(DeployErrorCode::kHashMismatch);
  CHECK_EQ(ValidateDeployResponse(conflicted, MakePlan()).error(), UV_EPROTO);

  // 失败但错误码为 0：不能当成功
  auto failed = MakeResponse();
  failed.succeeded = 0;
  failed.deploy_error_code = 0;
  CHECK_EQ(ValidateDeployResponse(failed, MakePlan()).error(), UV_EPROTO);

  // 正常的失败响应
  failed.deploy_error_code = static_cast<std::uint16_t>(DeployErrorCode::kSourceUnreachable);
  failed.block_sha256 = Digest{};
  CHECK_TRUE(ValidateDeployResponse(failed, MakePlan()).has_value());

  // 成功但长度不符：交给表决会把"截断的块"算成一票
  auto short_body = MakeResponse();
  short_body.actual_block_length = 35 * kMiB;
  CHECK_EQ(ValidateDeployResponse(short_body, MakePlan()).error(), UV_EPROTO);

  // 成功但 hash 全 0：没算完就上报
  auto no_hash = MakeResponse();
  no_hash.block_sha256 = Digest{};
  CHECK_EQ(ValidateDeployResponse(no_hash, MakePlan()).error(), UV_EPROTO);

  // succeeded 只能是 0/1
  auto weird = MakeResponse();
  weird.succeeded = 2;
  CHECK_EQ(ValidateDeployResponse(weird, MakePlan()).error(), UV_EPROTO);

  // 未知错误码
  auto unknown = MakeResponse();
  unknown.deploy_error_code = 99;
  CHECK_EQ(ValidateDeployResponse(unknown, MakePlan()).error(), UV_EPROTO);
}

UVPP_TEST(block_deploy, response_roundtrip) {
  auto response = MakeResponse();
  response.node_local_state = "sealed";
  response.error_message.clear();
  response.source_etag = "etag-1";

  auto encoded = uvpp::pcdn::resource::EncodeDeployBlockResponse(response);
  CHECK_TRUE(encoded.has_value());
  auto decoded = uvpp::pcdn::resource::DecodeDeployBlockResponse(*encoded);
  CHECK_TRUE(decoded.has_value());
  CHECK_EQ(decoded->block_id, std::uint32_t{1});
  CHECK_EQ(decoded->actual_block_length, std::uint64_t{36 * kMiB});
  CHECK_EQ(decoded->node_id, std::string("node-a"));
  CHECK_EQ(decoded->node_local_state, std::string("sealed"));
  CHECK_EQ(decoded->source_etag, std::string("etag-1"));
  CHECK_EQ(static_cast<int>(decoded->succeeded), 1);
  CHECK_EQ(decoded->deploy_error_code, std::uint16_t{0});
  CHECK_TRUE(ValidateDeployResponse(*decoded, MakePlan()).has_value());

  // 缺 Succeeded 字段
  std::vector<std::uint8_t> no_flag(encoded->begin(), encoded->end() - 7);
  CHECK_EQ(uvpp::pcdn::resource::DecodeDeployBlockResponse(no_flag).error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// 多数表决（§6.4、§17.5 1..6）
// ---------------------------------------------------------------------------

Vote MakeVote(std::string node, std::uint8_t seed) {
  Vote vote;
  vote.node_id = std::move(node);
  vote.block_sha256 = MakeDigest(seed);
  return vote;
}

UVPP_TEST(block_deploy, tally_single_node_is_never_enough) {
  const std::vector<Vote> votes{MakeVote("a", 0x50)};
  auto result = TallyVotes(votes);
  CHECK_EQ(static_cast<int>(result.outcome), static_cast<int>(TallyOutcome::kInsufficient));
  CHECK_EQ(result.distinct_nodes, std::uint32_t{1});
}

UVPP_TEST(block_deploy, tally_three_agreeing_nodes_confirm) {
  const std::vector<Vote> votes{MakeVote("a", 0x50), MakeVote("b", 0x50), MakeVote("c", 0x50)};
  auto result = TallyVotes(votes);
  CHECK_EQ(static_cast<int>(result.outcome), static_cast<int>(TallyOutcome::kConfirmed));
  CHECK_EQ(result.winner_votes, std::uint32_t{3});
  CHECK_TRUE(result.winner == MakeDigest(0x50));
}

UVPP_TEST(block_deploy, tally_two_against_one_confirms_but_tie_does_not) {
  const std::vector<Vote> majority{MakeVote("a", 0x50), MakeVote("b", 0x50), MakeVote("c", 0x60)};
  auto confirmed = TallyVotes(majority);
  CHECK_EQ(static_cast<int>(confirmed.outcome), static_cast<int>(TallyOutcome::kConfirmed));
  CHECK_EQ(confirmed.winner_votes, std::uint32_t{2});
  CHECK_EQ(confirmed.total_votes, std::uint32_t{3});

  // 1:1:1 —— 三票但没有过半
  const std::vector<Vote> split{MakeVote("a", 0x50), MakeVote("b", 0x60), MakeVote("c", 0x70)};
  auto disputed = TallyVotes(split);
  CHECK_EQ(static_cast<int>(disputed.outcome), static_cast<int>(TallyOutcome::kDisputed));

  // 2:2 —— 也是平票（半数不算多数）
  const std::vector<Vote> even{MakeVote("a", 0x50), MakeVote("b", 0x50), MakeVote("c", 0x60),
                               MakeVote("d", 0x60)};
  auto even_result = TallyVotes(even);
  CHECK_EQ(static_cast<int>(even_result.outcome), static_cast<int>(TallyOutcome::kDisputed));
}

UVPP_TEST(block_deploy, tally_dedupes_per_node_and_drops_unusable_votes) {
  // 同一节点重复 3 次只算 1 票；空 node_id 和全 0 hash 直接丢。
  Vote zero_hash;
  zero_hash.node_id = "c";  // hash 全 0：没算完就上报
  std::vector<Vote> votes{MakeVote("a", 0x50), MakeVote("a", 0x50), MakeVote("a", 0x50),
                          MakeVote("b", 0x60), MakeVote("", 0x50), zero_hash};
  auto result = TallyVotes(votes);
  CHECK_EQ(result.distinct_nodes, std::uint32_t{2});
  CHECK_EQ(static_cast<int>(result.outcome), static_cast<int>(TallyOutcome::kInsufficient));
}

UVPP_TEST(block_deploy, tally_conflict_with_confirmed_hash_never_overwrites) {
  const Digest confirmed = MakeDigest(0x50);
  const std::vector<Vote> votes{MakeVote("a", 0x60), MakeVote("b", 0x60), MakeVote("c", 0x60)};
  auto result = TallyVotes(votes, &confirmed);
  CHECK_EQ(static_cast<int>(result.outcome), static_cast<int>(TallyOutcome::kConflict));
  CHECK_TRUE(result.winner == MakeDigest(0x60));

  // 与已确认值一致的多数：正常确认
  const std::vector<Vote> same{MakeVote("a", 0x50), MakeVote("b", 0x50), MakeVote("c", 0x60)};
  auto ok = TallyVotes(same, &confirmed);
  CHECK_EQ(static_cast<int>(ok.outcome), static_cast<int>(TallyOutcome::kConfirmed));
}

UVPP_TEST(block_deploy, tally_min_nodes_is_configurable_but_zero_falls_back_to_three) {
  const std::vector<Vote> two{MakeVote("a", 0x50), MakeVote("b", 0x50)};
  TallyOptions relaxed;
  relaxed.min_nodes = 2;
  CHECK_EQ(static_cast<int>(TallyVotes(two, nullptr, relaxed).outcome),
           static_cast<int>(TallyOutcome::kConfirmed));

  TallyOptions zero;
  zero.min_nodes = 0;
  CHECK_EQ(static_cast<int>(TallyVotes(two, nullptr, zero).outcome),
           static_cast<int>(TallyOutcome::kInsufficient));
}

// ---------------------------------------------------------------------------
// 流式校验（§17.5 8/9、§17.7 9）
// ---------------------------------------------------------------------------

UVPP_TEST(block_deploy, verifier_matches_one_shot_sha256_across_chunk_boundaries) {
  std::vector<std::uint8_t> data(1000);
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 31);

  auto expected = uvpp::hash::Digest(
      uvpp::hash::Algorithm::kSha256,
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(data.data()), data.size()));
  CHECK_TRUE(expected.has_value());

  auto verifier = BlockStreamVerifier::Create(data.size());
  CHECK_TRUE(verifier.has_value());
  // 刻意用不整除的块大小，跨 8192 的块边界也被覆盖
  std::size_t offset = 0;
  const std::size_t chunks[] = {1, 7, 4096, 3, 500};
  for (std::size_t size : chunks) {
    const std::size_t take = std::min(size, data.size() - offset);
    auto updated = (*verifier)->Update(
        std::span<const std::uint8_t>(data.data() + offset, take));
    CHECK_TRUE(updated.has_value());
    offset += take;
    if (offset == data.size()) break;
  }
  CHECK_EQ(offset, data.size());
  CHECK_EQ((*verifier)->bytes(), static_cast<std::uint64_t>(data.size()));

  auto digest = (*verifier)->Finish();
  CHECK_TRUE(digest.has_value());
  CHECK_EQ(std::memcmp(digest->data(), expected->data(), 32), 0);
}

UVPP_TEST(block_deploy, verifier_rejects_short_and_overlong_bodies) {
  auto short_verifier = BlockStreamVerifier::Create(100);
  CHECK_TRUE(short_verifier.has_value());
  const std::vector<std::uint8_t> small(99, 0x11);
  CHECK_TRUE((*short_verifier)->Update(small).has_value());
  CHECK_EQ((*short_verifier)->Finish().error(), UV_EPROTO);

  auto long_verifier = BlockStreamVerifier::Create(100);
  CHECK_TRUE(long_verifier.has_value());
  const std::vector<std::uint8_t> big(101, 0x11);
  // 超长在 Update 当场失败，不等收完
  CHECK_EQ((*long_verifier)->Update(big).error(), UV_EFBIG);
  CHECK_EQ((*long_verifier)->bytes(), std::uint64_t{0});

  CHECK_EQ(BlockStreamVerifier::Create(0).error(), UV_EINVAL);
}

UVPP_TEST(block_deploy, verifier_finish_is_one_shot) {
  auto verifier = BlockStreamVerifier::Create(4);
  CHECK_TRUE(verifier.has_value());
  const std::vector<std::uint8_t> data{1, 2, 3, 4};
  CHECK_TRUE((*verifier)->Update(data).has_value());
  CHECK_TRUE((*verifier)->Finish().has_value());
  CHECK_EQ((*verifier)->Finish().error(), UV_EINVAL);
  CHECK_EQ((*verifier)->Update(data).error(), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// HTTP Range / Content-Encoding 判定（§6.5、§17.5 7/8）
// ---------------------------------------------------------------------------

UVPP_TEST(block_deploy, range_verdict_accepts_exact_partial_content) {
  ResponseMeta meta;
  meta.status = 206;
  meta.accepts_ranges = true;
  meta.content_range = "bytes 67108864-104857599/104857600";
  auto verdict = JudgeRangeResponse(meta, MakePlan());
  CHECK_TRUE(verdict.has_value());
  CHECK_EQ(static_cast<int>(*verdict), static_cast<int>(RangeVerdict::kPartial));

  // 总长 `*`（未知）也接受
  meta.content_range = "bytes 67108864-104857599/*";
  CHECK_TRUE(JudgeRangeResponse(meta, MakePlan()).has_value());
}

UVPP_TEST(block_deploy, range_verdict_rejects_mismatched_partial_content) {
  ResponseMeta meta;
  meta.status = 206;
  meta.accepts_ranges = true;

  meta.content_range = "";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  // 起点不对：源站给的是别的块
  meta.content_range = "bytes 0-67108863/104857600";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  // 区间短了：拿到的是截断数据
  meta.content_range = "bytes 67108864-100663295/104857600";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  // 区间长了：会把下一块的字节算进来
  meta.content_range = "bytes 67108864-104857600/104857601";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  // 源文件比索引时短：块 hash 一定对不上
  meta.content_range = "bytes 67108864-104857599/104857599";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  // 语法坏
  meta.content_range = "bytes 67108864/104857600";
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);
}

UVPP_TEST(block_deploy, range_verdict_recognises_ignored_range) {
  ResponseMeta meta;
  meta.status = 200;
  meta.content_length = 100 * kMiB;

  // 支持 Range 但这次回了全量：kFullBody，调用方自截
  meta.accepts_ranges = true;
  auto full = JudgeRangeResponse(meta, MakePlan());
  CHECK_TRUE(full.has_value());
  CHECK_EQ(static_cast<int>(*full), static_cast<int>(RangeVerdict::kFullBody));

  // 明确不支持：记能力位，调度层据此决定是否退化成全量拉取
  meta.accepts_ranges = false;
  auto unsupported = JudgeRangeResponse(meta, MakePlan());
  CHECK_TRUE(unsupported.has_value());
  CHECK_EQ(static_cast<int>(*unsupported), static_cast<int>(RangeVerdict::kUnsupported));

  // 回了 200 但体比目标区间短：截断，直接失败
  meta.content_length = 65 * kMiB;
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);
}

UVPP_TEST(block_deploy, range_verdict_rejects_errors_and_redirect_loops) {
  ResponseMeta meta;
  meta.status = 404;
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  meta.status = 403;
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan()).error(), UV_EPROTO);

  meta.status = 200;
  meta.redirects = 6;
  CHECK_EQ(JudgeRangeResponse(meta, MakePlan(), 5).error(), UV_ELOOP);

  meta.redirects = 5;
  meta.content_length = 100 * kMiB;
  CHECK_TRUE(JudgeRangeResponse(meta, MakePlan(), 5).has_value());
}

UVPP_TEST(block_deploy, content_encoding_classification) {
  CHECK_FALSE(*NeedsContentDecoding(""));
  CHECK_FALSE(*NeedsContentDecoding("identity"));
  CHECK_FALSE(*NeedsContentDecoding("IDENTITY"));
  CHECK_TRUE(*NeedsContentDecoding("gzip"));
  CHECK_TRUE(*NeedsContentDecoding("br"));
  CHECK_TRUE(*NeedsContentDecoding("deflate"));
  CHECK_TRUE(*NeedsContentDecoding("zstd"));
  CHECK_TRUE(*NeedsContentDecoding("gzip, br"));
  // 未知编码：宁可失败，也不把压缩数据当明文算 hash
  CHECK_EQ(NeedsContentDecoding("x-snappy").error(), UV_ENOTSUP);
}

}  // namespace
