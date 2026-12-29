// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/deploy.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <map>
#include <utility>

#include <uvpp/pcdn/resource/resource_codec.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/pcdn/resource/deploy_wire_proto.h>
#include <uvpp/pcdn/resource/wire_proto.h>
#endif


namespace uvpp {
namespace pcdn {
namespace resource {
// 旧 TLV 编解码器（本文件后半实现）：先声明，供上面的统一出口调用。
Result<std::vector<std::uint8_t>> EncodeDeployBlockRequestLegacy(const DeployBlockRequest& request);
Result<DeployBlockRequest> DecodeDeployBlockRequestLegacy(std::span<const std::uint8_t> payload);
Result<std::vector<std::uint8_t>> EncodeDeployBlockResponseLegacy(const DeployBlockResponse& response);
Result<DeployBlockResponse> DecodeDeployBlockResponseLegacy(std::span<const std::uint8_t> payload);

namespace {

bool IsZeroDigest(const Digest& digest) noexcept {
  for (std::uint8_t byte : digest) {
    if (byte != 0) return false;
  }
  return true;
}

// `SourceNodeList` 是这批消息里最容易变大的字段：64 个源节点 × ~120 字节 ≈ 8 KB，
// 单字段上限给 64 KB 够用且能挡住"发 10 MB 节点列表"的滥用。
TlvLimits DeployLimits() {
  TlvLimits limits;
  limits.max_field_bytes = 64u << 10;
  limits.max_bytes = 1u << 20;
  return limits;
}

namespace {

// P4 的值层统一出口：旧 TLV 契约不变（对外仍可被老节点解析），在尾部追加一份 protobuf 副本。
// 读侧有副本解副本、没副本回落旧 TLV；`FindProtoCopy` 返回 `UV_EPROTO` 时说明值已被破坏，
// 宁可当损坏也不当成"旧值"猜（与 P3a 同口径）。
Result<std::vector<std::uint8_t>> BuildRequestValue(const DeployBlockRequest& request) {
  auto legacy = EncodeDeployBlockRequestLegacy(request);
  if (!legacy) return legacy;
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto proto = EncodeDeployRequestProto(request);
  if (!proto) {
    // 副本都编不出来时退回旧值：请求本身是合法的（legacy 已校验），没必要让写侧失败。
    return legacy;
  }
  return AppendDeployProtoCopy(std::span<const std::uint8_t>(legacy.value()), proto.value());
#else
  return legacy;
#endif
}

Result<std::vector<std::uint8_t>> BuildResponseValue(const DeployBlockResponse& response) {
  auto legacy = EncodeDeployBlockResponseLegacy(response);
  if (!legacy) return legacy;
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto proto = EncodeDeployResponseProto(response);
  if (!proto) return legacy;
  return AppendDeployProtoCopy(std::span<const std::uint8_t>(legacy.value()), proto.value());
#else
  return legacy;
#endif
}

Result<DeployBlockRequest> DecodeRequestValue(std::span<const std::uint8_t> payload) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto copy = FindProtoCopy(payload);
  if (copy) return DecodeDeployRequestProto(copy.value());
  if (copy.error() != UV_ENOENT) return Error(copy.error());
#endif
  return DecodeDeployBlockRequestLegacy(payload);
}

Result<DeployBlockResponse> DecodeResponseValue(std::span<const std::uint8_t> payload) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto copy = FindProtoCopy(payload);
  if (copy) return DecodeDeployResponseProto(copy.value());
  if (copy.error() != UV_ENOENT) return Error(copy.error());
#endif
  return DecodeDeployBlockResponseLegacy(payload);
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeSourceNode(const SourceNode& node) {
  TlvWriter writer;
  if (node.node_id.empty()) return Error(UV_EINVAL);
  writer.str(0x0001, node.node_id);
  if (!node.endpoint.empty()) writer.str(0x0002, node.endpoint);
  writer.digest(0x0003, node.block_sha256);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<SourceNode> DecodeSourceNode(std::span<const std::uint8_t> body) {
  TlvReader reader(body);
  SourceNode node;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        node.node_id.assign(value->data(), value->size());
        break;
      }
      case 0x0002: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        node.endpoint.assign(value->data(), value->size());
        break;
      }
      case 0x0003: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), node.block_sha256.begin());
        break;
      }
      default:
        break;
    }
  }
  if (node.node_id.empty()) return Error(UV_EPROTO);
  return node;
}

}  // namespace

// ---------------------------------------------------------------------------
// 枚举校验
// ---------------------------------------------------------------------------

bool IsValidDeployType(std::uint8_t raw) noexcept {
  return raw == static_cast<std::uint8_t>(DeployType::kHttp) ||
         raw == static_cast<std::uint8_t>(DeployType::kP2p);
}

bool IsValidDeployErrorCode(std::uint16_t raw) noexcept {
  return raw <= static_cast<std::uint16_t>(DeployErrorCode::kInternal);
}

// ---------------------------------------------------------------------------
// 请求
// ---------------------------------------------------------------------------

Result<DeployPlan> ValidateDeployRequest(const DeployBlockRequest& request) {
  if (!IsValidDeployType(static_cast<std::uint8_t>(request.deploy_type))) return Error(UV_EINVAL);
  if (IsZeroDigest(request.file_id_sha256)) return Error(UV_EINVAL);
  if (request.total_size == 0) return Error(UV_EINVAL);
  // 布局常量在 v1 是永久固定的：请求里带别的值只有一种解释——对端实现版本不对，
  // 必须拒绝而不是"按我们的常量算"。算出来的 hash 对不上会浪费三台机器的带宽。
  if (request.block_size != kBlockSize) return Error(UV_EINVAL);
  if (request.piece_size != kPieceSize) return Error(UV_EINVAL);

  auto count = BlockLayout::Count(request.total_size);
  if (!count) return Error(count.error());
  if (request.block_id >= *count) return Error(UV_EINVAL);

  auto span = BlockLayout::At(request.total_size, request.block_id);
  if (!span) return Error(span.error());

  if (request.source_nodes.size() > kMaxSourceNodes) return Error(UV_E2BIG);
  switch (request.deploy_type) {
    case DeployType::kHttp:
      if (request.source_url.empty()) return Error(UV_EINVAL);
      break;
    case DeployType::kP2p:
      if (request.source_nodes.empty()) return Error(UV_EINVAL);
      break;
  }

  DeployPlan plan;
  plan.block_offset = span->offset;
  plan.block_length = span->length;
  plan.deploy_type = request.deploy_type;
  return plan;
}

Result<std::vector<std::uint8_t>> EncodeDeployBlockRequestLegacy(const DeployBlockRequest& request) {
  auto plan = ValidateDeployRequest(request);
  if (!plan) return Error(plan.error());
  TlvWriter writer(nullptr, DeployLimits());
  if (!request.source_url.empty()) writer.str(0x0001, request.source_url);
  writer.digest(0x0002, request.file_id_sha256)
      .u32(0x0003, request.block_id)
      .u64(0x0004, request.total_size)
      .u64(0x0005, request.block_size)
      .u64(0x0006, request.piece_size);
  if (!request.deploy_task_id.empty()) writer.str(0x0007, request.deploy_task_id);
  if (!request.auth_context.empty()) writer.str(0x0008, request.auth_context);
  if (request.requested_at.has_value()) writer.u64(0x0009, *request.requested_at);
  writer.u8(0x000A, static_cast<std::uint8_t>(request.deploy_type));
  for (const SourceNode& node : request.source_nodes) {
    auto child = EncodeSourceNode(node);
    if (!child) return Error(child.error());
    writer.record(0x000B, *child);
  }
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<DeployBlockRequest> DecodeDeployBlockRequestLegacy(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, DeployLimits());
  DeployBlockRequest request;
  request.block_size = 0;
  request.piece_size = 0;
  bool has_type = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.source_url.assign(value->data(), value->size());
        break;
      }
      case 0x0002: {
        auto dup = reader.RequireFirst(0x0002);
        if (!dup) return Error(dup.error());
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), request.file_id_sha256.begin());
        break;
      }
      case 0x0003: {
        auto dup = reader.RequireFirst(0x0003);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        request.block_id = *value;
        break;
      }
      case 0x0004: {
        auto dup = reader.RequireFirst(0x0004);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.total_size = *value;
        break;
      }
      case 0x0005: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.block_size = *value;
        break;
      }
      case 0x0006: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.piece_size = *value;
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.deploy_task_id.assign(value->data(), value->size());
        break;
      }
      case 0x0008: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        request.auth_context.assign(value->data(), value->size());
        break;
      }
      case 0x0009: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        request.requested_at = *value;
        break;
      }
      case 0x000A: {
        auto dup = reader.RequireFirst(0x000A);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        // 2/255 之类**不降级为默认值**：直接协议错误（§17.5 命令字段专项）。
        if (!IsValidDeployType(*value)) return Error(UV_EINVAL);
        request.deploy_type = static_cast<DeployType>(*value);
        has_type = true;
        break;
      }
      case 0x000B: {
        auto node = DecodeSourceNode(reader.value());
        if (!node) return Error(node.error());
        request.source_nodes.push_back(std::move(*node));
        break;
      }
      default:
        break;
    }
  }
  // `DeployType` 与 `BlockSize`/`PieceSize` 缺失时保持"缺省即错误"的语义：
  // 缺字段等于对端版本不对，不能按我们的默认值替它猜。
  if (!has_type) return Error(UV_EPROTO);
  if (request.block_size != kBlockSize || request.piece_size != kPieceSize) return Error(UV_EPROTO);
  auto plan = ValidateDeployRequest(request);
  if (!plan) return Error(plan.error());
  return request;
}

// ---------------------------------------------------------------------------
// 响应
// ---------------------------------------------------------------------------

Result<void> ValidateDeployResponse(const DeployBlockResponse& response, const DeployPlan& plan) {
  if (response.succeeded > 1) return Error(UV_EPROTO);
  if (!IsValidDeployErrorCode(response.deploy_error_code)) return Error(UV_EPROTO);
  if (response.succeeded == 1) {
    if (response.deploy_error_code != 0) return Error(UV_EPROTO);
    if (IsZeroDigest(response.block_sha256)) return Error(UV_EPROTO);
    if (response.actual_block_length != plan.block_length) return Error(UV_EPROTO);
  } else {
    if (response.deploy_error_code == 0) return Error(UV_EPROTO);
  }
  return {};
}

Result<std::vector<std::uint8_t>> EncodeDeployBlockResponseLegacy(const DeployBlockResponse& response) {
  TlvWriter writer(nullptr, DeployLimits());
  writer.digest(0x0001, response.file_id_sha256)
      .u32(0x0002, response.block_id)
      .u64(0x0003, response.total_size)
      .digest(0x0004, response.block_sha256)
      .u64(0x0005, response.actual_block_length);
  if (!response.node_id.empty()) writer.str(0x0006, response.node_id);
  if (!response.deploy_task_id.empty()) writer.str(0x0007, response.deploy_task_id);
  if (!response.node_local_state.empty()) writer.str(0x0008, response.node_local_state);
  if (response.finished_at.has_value()) writer.u64(0x0009, *response.finished_at);
  if (!response.error_message.empty()) writer.str(0x000A, response.error_message);
  if (!response.source_etag.empty()) writer.str(0x000B, response.source_etag);
  writer.u8(0x000C, response.succeeded).u16(0x000D, response.deploy_error_code);
  if (!writer.ok()) return Error(writer.error());
  return writer.take();
}

Result<DeployBlockResponse> DecodeDeployBlockResponseLegacy(std::span<const std::uint8_t> payload) {
  TlvReader reader(payload, DeployLimits());
  DeployBlockResponse response;
  bool has_succeeded = false;
  while (true) {
    auto more = reader.Next();
    if (!more) return Error(more.error());
    if (!*more) break;
    switch (reader.tag()) {
      case 0x0001: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), response.file_id_sha256.begin());
        break;
      }
      case 0x0002: {
        auto value = reader.AsU32();
        if (!value) return Error(value.error());
        response.block_id = *value;
        break;
      }
      case 0x0003: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.total_size = *value;
        break;
      }
      case 0x0004: {
        auto value = reader.AsDigest();
        if (!value) return Error(value.error());
        std::copy(value->begin(), value->end(), response.block_sha256.begin());
        break;
      }
      case 0x0005: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.actual_block_length = *value;
        break;
      }
      case 0x0006: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.node_id.assign(value->data(), value->size());
        break;
      }
      case 0x0007: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.deploy_task_id.assign(value->data(), value->size());
        break;
      }
      case 0x0008: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.node_local_state.assign(value->data(), value->size());
        break;
      }
      case 0x0009: {
        auto value = reader.AsU64();
        if (!value) return Error(value.error());
        response.finished_at = *value;
        break;
      }
      case 0x000A: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.error_message.assign(value->data(), value->size());
        break;
      }
      case 0x000B: {
        auto value = reader.AsString();
        if (!value) return Error(value.error());
        response.source_etag.assign(value->data(), value->size());
        break;
      }
      case 0x000C: {
        auto dup = reader.RequireFirst(0x000C);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU8();
        if (!value) return Error(value.error());
        if (*value > 1) return Error(UV_EPROTO);
        response.succeeded = *value;
        has_succeeded = true;
        break;
      }
      case 0x000D: {
        auto dup = reader.RequireFirst(0x000D);
        if (!dup) return Error(dup.error());
        auto value = reader.AsU16();
        if (!value) return Error(value.error());
        if (!IsValidDeployErrorCode(*value)) return Error(UV_EPROTO);
        response.deploy_error_code = *value;
        break;
      }
      default:
        break;
    }
  }
  if (!has_succeeded) return Error(UV_EPROTO);
  return response;
}

// ---------------------------------------------------------------------------
// 表决
// ---------------------------------------------------------------------------

TallyResult TallyVotes(std::span<const Vote> votes, const Digest* confirmed, TallyOptions options) {
  TallyResult result;
  if (options.min_nodes == 0) options.min_nodes = 3;

  // 一个 node_id 只认第一票：重传、重连、恶意重复上报都不会把票数抬上去。
  std::vector<std::string_view> seen;
  std::map<std::array<std::uint8_t, kDigestBytes>, std::uint32_t> counts;
  seen.reserve(votes.size());
  for (const Vote& vote : votes) {
    if (vote.node_id.empty()) continue;
    if (IsZeroDigest(vote.block_sha256)) continue;
    if (std::find(seen.begin(), seen.end(), vote.node_id) != seen.end()) continue;
    seen.emplace_back(vote.node_id);
    ++counts[vote.block_sha256];
  }
  result.distinct_nodes = static_cast<std::uint32_t>(seen.size());
  result.total_votes = static_cast<std::uint32_t>(seen.size());
  if (result.distinct_nodes < options.min_nodes) {
    result.outcome = TallyOutcome::kInsufficient;
    return result;
  }

  std::array<std::uint8_t, kDigestBytes> best{};
  std::uint32_t best_count = 0;
  std::uint32_t second = 0;
  for (const auto& [hash, count] : counts) {
    if (count > best_count) {
      second = best_count;
      best = hash;
      best_count = count;
    } else if (count > second) {
      second = count;
    }
  }
  result.winner = best;
  result.winner_votes = best_count;

  // 严格多数：`> 半数`。5 票里 2 票对 2 票对 1 票不算"多数"。
  const bool strict_majority = best_count * 2 > result.total_votes;
  if (!strict_majority) {
    result.outcome = TallyOutcome::kDisputed;
    return result;
  }
  if (confirmed != nullptr && !IsZeroDigest(*confirmed) && *confirmed != best) {
    // 多数结论与权威记录冲突：不覆盖，交给人。这是"多数节点一起错"的唯一闸门。
    result.outcome = TallyOutcome::kConflict;
    return result;
  }
  result.outcome = TallyOutcome::kConfirmed;
  return result;
}

// ---------------------------------------------------------------------------
// 流式校验
// ---------------------------------------------------------------------------

struct BlockStreamVerifier::Impl {
  std::uint64_t expected_length = 0;
  std::uint64_t bytes = 0;
  std::unique_ptr<hash::Hasher> hasher;
  bool finished = false;
};

Result<std::unique_ptr<BlockStreamVerifier>> BlockStreamVerifier::Create(
    std::uint64_t expected_length) {
  if (expected_length == 0) return Error(UV_EINVAL);
  auto hasher = hash::Create(hash::Algorithm::kSha256);
  if (!hasher) return Error(hasher.error());
  auto impl = std::make_unique<Impl>();
  impl->expected_length = expected_length;
  impl->hasher = std::move(*hasher);
  return std::unique_ptr<BlockStreamVerifier>(new BlockStreamVerifier(std::move(impl)));
}

BlockStreamVerifier::BlockStreamVerifier(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

BlockStreamVerifier::~BlockStreamVerifier() = default;

Result<void> BlockStreamVerifier::Update(std::span<const std::uint8_t> chunk) {
  if (impl_ == nullptr || impl_->finished) return Error(UV_EINVAL);
  if (chunk.empty()) return {};
  // 超长当场失败：一个会吐 10 GB 的源站不该先把节点的内存和磁盘吃掉再发现。
  if (impl_->bytes + chunk.size() > impl_->expected_length) return Error(UV_EFBIG);
  auto updated = impl_->hasher->Update(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(chunk.data()), chunk.size()));
  if (!updated) return Error(updated.error());
  impl_->bytes += chunk.size();
  return {};
}

Result<Digest> BlockStreamVerifier::Finish() {
  if (impl_ == nullptr) return Error(UV_EINVAL);
  if (impl_->finished) return Error(UV_EINVAL);
  if (impl_->bytes != impl_->expected_length) return Error(UV_EPROTO);
  auto digest = impl_->hasher->Finish();
  if (!digest) return Error(digest.error());
  if (digest->size() != kDigestBytes) return Error(UV_EPROTO);
  impl_->finished = true;
  Digest out{};
  std::copy(digest->begin(), digest->end(), out.begin());
  return out;
}

std::uint64_t BlockStreamVerifier::bytes() const noexcept {
  return impl_ != nullptr ? impl_->bytes : 0;
}

std::uint64_t BlockStreamVerifier::expected_length() const noexcept {
  return impl_ != nullptr ? impl_->expected_length : 0;
}

// ---------------------------------------------------------------------------
// HTTP 元信息判定
// ---------------------------------------------------------------------------

namespace {

std::string ToLower(std::string_view text) {
  std::string out(text);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

/// 解析 `bytes start-end/total`；失败返回 false（不是错误码：调用方决定怎么处置）。
bool ParseContentRange(std::string_view text, std::uint64_t* start, std::uint64_t* end,
                       std::optional<std::uint64_t>* total) {
  const std::string lowered = ToLower(text);
  if (lowered.rfind("bytes ", 0) != 0) return false;
  std::string_view rest(lowered);
  rest.remove_prefix(6);
  const std::size_t dash = rest.find('-');
  if (dash == std::string_view::npos) return false;
  const std::size_t slash = rest.find('/');
  if (slash == std::string_view::npos || slash < dash) return false;

  const std::string start_text(rest.substr(0, dash));
  const std::string end_text(rest.substr(dash + 1, slash - dash - 1));
  if (start_text.empty() || end_text.empty()) return false;
  char* stop = nullptr;
  const unsigned long long start_value = std::strtoull(start_text.c_str(), &stop, 10);
  if (stop == nullptr || *stop != '\0') return false;
  const unsigned long long end_value = std::strtoull(end_text.c_str(), &stop, 10);
  if (stop == nullptr || *stop != '\0') return false;
  const std::string_view total_text = rest.substr(slash + 1);
  if (total_text != "*") {
    const std::string total_string(total_text);
    const unsigned long long total_value = std::strtoull(total_string.c_str(), &stop, 10);
    if (stop == nullptr || *stop != '\0') return false;
    *total = total_value;
  } else {
    *total = std::nullopt;
  }
  *start = start_value;
  *end = end_value;
  return true;
}

}  // namespace

Result<RangeVerdict> JudgeRangeResponse(const ResponseMeta& meta, const DeployPlan& plan,
                                        std::uint64_t max_redirects) {
  if (meta.redirects > max_redirects) return Error(UV_ELOOP);
  if (meta.status < 200 || meta.status >= 300) {
    // 4xx/5xx 一律判失败：这里不做"再试一次 HEAD"的猜测，重试策略属于调度层。
    return Error(UV_EPROTO);
  }
  // `Accept-Ranges: none`：源站明确说不支持。回 200 全量也可以自截，但那是"能工作"
  // 而不是"支持 Range"——部署侧要记下这个能力位，后续大文件的按块拉取会退化成全量。
  const bool explicitly_none = meta.status == 200 && !meta.accepts_ranges;

  if (meta.status == 206) {
    std::uint64_t start = 0;
    std::uint64_t end = 0;
    std::optional<std::uint64_t> total;
    if (!ParseContentRange(meta.content_range, &start, &end, &total)) return Error(UV_EPROTO);
    if (start != plan.block_offset) return Error(UV_EPROTO);
    if (end + 1 < start + plan.block_length) return Error(UV_EPROTO);  // 短于请求区间
    if (end - start + 1 > plan.block_length) return Error(UV_EPROTO);   // 长于请求区间
    if (total.has_value()) {
      // 源文件比我们索引时短，说明源站内容变了；块 hash 一定对不上。
      const std::uint64_t need = plan.block_offset + plan.block_length;
      if (*total < need) return Error(UV_EPROTO);
    }
    return RangeVerdict::kPartial;
  }

  // 200：要么源站忽略 Range 回了整个文件，要么本来就不支持。
  // 长度先用目标区间下界卡一遍，而且必须排在"不支持 Range"之前：一个声明
  // `Accept-Ranges: none`、体又只有 65 MiB 的源站，问题不是"能力缺失"而是
  // "内容比索引时短"，后者必须判失败（否则会拿截断数据去算 hash）。
  const std::uint64_t need = plan.block_offset + plan.block_length;
  if (meta.content_length.has_value() && *meta.content_length < need) {
    return Error(UV_EPROTO);
  }
  if (explicitly_none) return RangeVerdict::kUnsupported;
  return RangeVerdict::kFullBody;
}

Result<bool> NeedsContentDecoding(std::string_view content_encoding) {
  if (content_encoding.empty()) return false;
  const std::string lowered = ToLower(content_encoding);
  if (lowered == "identity") return false;
  // 多段编码（`gzip, br`）只做识别，具体分层解码由调用方按序处理。
  if (lowered.find("gzip") != std::string::npos) return true;
  if (lowered.find("br") != std::string::npos) return true;
  if (lowered.find("deflate") != std::string::npos) return true;
  if (lowered.find("zstd") != std::string::npos) return true;
  // 未知编码宁可失败：把压缩数据当明文算 hash，会得到一个"永远对不上"的块，
  // 然后被表决系统当成坏节点。
  return Error(UV_ENOTSUP);
}

// ---------------------------------------------------------------------------
// 公开入口（P4）：写侧"旧 TLV + protobuf 副本"，读侧"有副本解副本、否则解旧 TLV"。
// 契约不变：调用方仍然拿到/交出同一份字节，不需要知道当前构型。
// ---------------------------------------------------------------------------

Result<std::vector<std::uint8_t>> EncodeDeployBlockRequest(const DeployBlockRequest& request) {
  return BuildRequestValue(request);
}

Result<DeployBlockRequest> DecodeDeployBlockRequest(std::span<const std::uint8_t> payload) {
  return DecodeRequestValue(payload);
}

Result<std::vector<std::uint8_t>> EncodeDeployBlockResponse(const DeployBlockResponse& response) {
  return BuildResponseValue(response);
}

Result<DeployBlockResponse> DecodeDeployBlockResponse(std::span<const std::uint8_t> payload) {
  return DecodeResponseValue(payload);
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
