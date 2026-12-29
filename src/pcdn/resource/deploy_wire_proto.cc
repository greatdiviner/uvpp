// uvpp - deploy 消息 <-> uvpp.v1 protobuf（protobuf-lite，P4）。
//
// 设计边界见 include/uvpp/pcdn/resource/deploy_wire_proto.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/deploy_wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/error.h>
#include <uvpp/pcdn/resource/layout.h>
#include <uvpp/pcdn/resource/wire_proto.h>
#include <uvpp/proto.h>
#include <uvpp/v1/deploy.pb.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <cstring>
#include <string>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

constexpr std::size_t kMaxStringBytes = 64u << 10;

bool ReadDigest(const v1::Digest& in, Digest* out) {
  const auto& bytes = in.sha256();
  if (bytes.size() != kDigestBytes) return false;
  std::memcpy(out->data(), bytes.data(), kDigestBytes);
  return true;
}

void SetDigest(const Digest& in, v1::Digest* out) {
  out->set_sha256(reinterpret_cast<const char*>(in.data()), in.size());
}

bool TooLong(const std::string& text) { return text.size() > kMaxStringBytes; }

Result<v1::DeployBlockRequest> ParseRequest(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) return Result<v1::DeployBlockRequest>{Error(UV_EPROTO)};
  v1::DeployBlockRequest parsed;
  google::protobuf::io::CodedInputStream input(bytes.data(), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kIndexValueMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<v1::DeployBlockRequest>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<v1::DeployBlockRequest>{Error(UV_EPROTO)};
  return parsed;
}

Result<v1::DeployBlockResponse> ParseResponse(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) return Result<v1::DeployBlockResponse>{Error(UV_EPROTO)};
  v1::DeployBlockResponse parsed;
  google::protobuf::io::CodedInputStream input(bytes.data(), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kIndexValueMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<v1::DeployBlockResponse>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<v1::DeployBlockResponse>{Error(UV_EPROTO)};
  return parsed;
}

Result<DeployType> FromProto(v1::DeployType type) {
  switch (type) {
    case v1::DEPLOY_TYPE_HTTP:
      return DeployType::kHttp;
    case v1::DEPLOY_TYPE_P2P:
      return DeployType::kP2p;
    default:
      return Result<DeployType>{Error(UV_ENOTSUP)};
  }
}

v1::DeployType ToProto(DeployType type) {
  return type == DeployType::kP2p ? v1::DEPLOY_TYPE_P2P : v1::DEPLOY_TYPE_HTTP;
}

}  // namespace

Result<std::vector<std::uint8_t>> EncodeDeployRequestProto(const DeployBlockRequest& request) {
  // 与旧编码同口径的写侧校验：错误是调用方的，不能写上线让对端猜。
  auto plan = ValidateDeployRequest(request);
  if (!plan) return Error(plan.error());
  if (TooLong(request.source_url) || TooLong(request.deploy_task_id) ||
      TooLong(request.auth_context)) {
    return Error(UV_EMSGSIZE);
  }
  for (const SourceNode& node : request.source_nodes) {
    if (node.node_id.empty()) return Error(UV_EINVAL);
    if (TooLong(node.node_id) || TooLong(node.endpoint)) return Error(UV_EMSGSIZE);
  }

  v1::DeployBlockRequest out;
  if (!request.source_url.empty()) out.set_source_url(request.source_url);
  SetDigest(request.file_id_sha256, out.mutable_file_id_sha256());
  out.set_block_id(request.block_id);
  out.set_total_size(request.total_size);
  out.set_block_size(request.block_size);
  out.set_piece_size(request.piece_size);
  if (!request.deploy_task_id.empty()) out.set_deploy_task_id(request.deploy_task_id);
  if (!request.auth_context.empty()) out.set_auth_context(request.auth_context);
  if (request.requested_at) out.mutable_requested_at()->set_value(*request.requested_at);
  out.set_deploy_type(ToProto(request.deploy_type));
  for (const SourceNode& node : request.source_nodes) {
    auto* item = out.add_source_nodes();
    item->set_node_id(node.node_id);
    if (!node.endpoint.empty()) item->set_endpoint(node.endpoint);
    SetDigest(node.block_sha256, item->mutable_block_sha256());
  }

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kDeployProtoCopyMaxBytes) return Error(UV_EMSGSIZE);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<DeployBlockRequest> DecodeDeployRequestProto(std::span<const std::uint8_t> bytes) {
  auto parsed = ParseRequest(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  DeployBlockRequest request;
  request.source_url = in.source_url();
  if (!ReadDigest(in.file_id_sha256(), &request.file_id_sha256)) return Error(UV_EINVAL);
  request.block_id = in.block_id();
  request.total_size = in.total_size();
  request.block_size = in.block_size();
  request.piece_size = in.piece_size();
  request.deploy_task_id = in.deploy_task_id();
  request.auth_context = in.auth_context();
  if (in.has_requested_at()) request.requested_at = in.requested_at().value();
  auto type = FromProto(in.deploy_type());
  if (!type) return Error(type.error());
  request.deploy_type = type.value();
  for (const auto& item : in.source_nodes()) {
    SourceNode node;
    node.node_id = item.node_id();
    node.endpoint = item.endpoint();
    if (!ReadDigest(item.block_sha256(), &node.block_sha256)) return Error(UV_EINVAL);
    request.source_nodes.push_back(std::move(node));
  }
  // 与旧解码器同口径：缺必填/布局常量不符/块号越界一律拒，不按默认值替对端猜。
  auto plan = ValidateDeployRequest(request);
  if (!plan) return Error(plan.error());
  return request;
}

Result<std::vector<std::uint8_t>> EncodeDeployResponseProto(const DeployBlockResponse& response) {
  if (TooLong(response.node_id) || TooLong(response.deploy_task_id) ||
      TooLong(response.node_local_state) || TooLong(response.error_message) ||
      TooLong(response.source_etag)) {
    return Error(UV_EMSGSIZE);
  }

  v1::DeployBlockResponse out;
  SetDigest(response.file_id_sha256, out.mutable_file_id_sha256());
  out.set_block_id(response.block_id);
  out.set_total_size(response.total_size);
  SetDigest(response.block_sha256, out.mutable_block_sha256());
  out.set_actual_block_length(response.actual_block_length);
  if (!response.node_id.empty()) out.set_node_id(response.node_id);
  if (!response.deploy_task_id.empty()) out.set_deploy_task_id(response.deploy_task_id);
  if (!response.node_local_state.empty()) out.set_node_local_state(response.node_local_state);
  if (response.finished_at) out.mutable_finished_at()->set_value(*response.finished_at);
  if (!response.error_message.empty()) out.set_error_message(response.error_message);
  if (!response.source_etag.empty()) out.set_source_etag(response.source_etag);
  out.mutable_succeeded()->set_value(response.succeeded);
  out.mutable_deploy_error_code()->set_value(response.deploy_error_code);

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Error(UV_EIO);
  if (bytes.size() > kDeployProtoCopyMaxBytes) return Error(UV_EMSGSIZE);
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

Result<DeployBlockResponse> DecodeDeployResponseProto(std::span<const std::uint8_t> bytes) {
  auto parsed = ParseResponse(bytes);
  if (!parsed) return Error(parsed.error());
  const auto& in = parsed.value();

  DeployBlockResponse response;
  if (!ReadDigest(in.file_id_sha256(), &response.file_id_sha256)) return Error(UV_EINVAL);
  response.block_id = in.block_id();
  response.total_size = in.total_size();
  if (!ReadDigest(in.block_sha256(), &response.block_sha256)) return Error(UV_EINVAL);
  response.actual_block_length = in.actual_block_length();
  response.node_id = in.node_id();
  response.deploy_task_id = in.deploy_task_id();
  response.node_local_state = in.node_local_state();
  if (in.has_finished_at()) response.finished_at = in.finished_at().value();
  response.error_message = in.error_message();
  response.source_etag = in.source_etag();
  if (in.has_succeeded()) {
    if (in.succeeded().value() > 1) return Error(UV_EPROTO);
    response.succeeded = static_cast<std::uint8_t>(in.succeeded().value());
  }
  if (in.has_deploy_error_code()) {
    if (in.deploy_error_code().value() > 0xFFFF) return Error(UV_EPROTO);
    response.deploy_error_code = static_cast<std::uint16_t>(in.deploy_error_code().value());
  }
  if (!IsValidDeployErrorCode(response.deploy_error_code)) return Error(UV_EPROTO);
  if (response.succeeded > 1) return Error(UV_EPROTO);
  return response;
}

Result<std::vector<std::uint8_t>> AppendDeployProtoCopy(std::span<const std::uint8_t> legacy,
                                                       std::span<const std::uint8_t> proto_body) {
  // 超过旧层单字段上限就不追加：老读侧会把它判成超限，等于在升级窗口里断服务。
  if (proto_body.size() > kDeployProtoCopyMaxBytes) {
    return std::vector<std::uint8_t>(legacy.begin(), legacy.end());
  }
  if (legacy.size() + 6 + proto_body.size() > (1u << 20)) {
    return std::vector<std::uint8_t>(legacy.begin(), legacy.end());
  }
  return AppendProtoCopy(legacy, proto_body);
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
