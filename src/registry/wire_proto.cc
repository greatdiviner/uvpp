// uvpp - registry::NodeRecord <-> v1::NodeRecord（protobuf-lite）。
//
// 只在 UVPP_HAS_WIRE_PROTOBUF=1 时编译。设计边界见 include/uvpp/registry/wire_proto.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry/wire_proto.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/error.h>
#include <uvpp/proto.h>
#include <uvpp/v1/registry.pb.h>

#include <uv.h>

#include <google/protobuf/io/coded_stream.h>

#include <string>
#include <utility>

namespace uvpp {
namespace registry {
namespace {

// 位掩码 <-> 枚举：位序固定，不按枚举数值猜。
constexpr std::uint32_t kMaxRoleBit = static_cast<std::uint32_t>(NodeRole::kStun);

std::uint32_t RoleToEnumBit(int role) {
  switch (role) {
    case static_cast<int>(v1::NODE_ROLE_SIGNALING):
      return static_cast<std::uint32_t>(NodeRole::kSignaling);
    case static_cast<int>(v1::NODE_ROLE_RESOURCE):
      return static_cast<std::uint32_t>(NodeRole::kResource);
    case static_cast<int>(v1::NODE_ROLE_HEAT):
      return static_cast<std::uint32_t>(NodeRole::kHeat);
    case static_cast<int>(v1::NODE_ROLE_DEPLOY):
      return static_cast<std::uint32_t>(NodeRole::kDeploy);
    case static_cast<int>(v1::NODE_ROLE_CONFIG):
      return static_cast<std::uint32_t>(NodeRole::kConfig);
    case static_cast<int>(v1::NODE_ROLE_STUN):
      return static_cast<std::uint32_t>(NodeRole::kStun);
    default:
      return 0;
  }
}

v1::NodeRole RoleToProto(std::uint32_t bit) {
  switch (bit) {
    case 1u << 0:
      return v1::NODE_ROLE_SIGNALING;
    case 1u << 1:
      return v1::NODE_ROLE_RESOURCE;
    case 1u << 2:
      return v1::NODE_ROLE_HEAT;
    case 1u << 3:
      return v1::NODE_ROLE_DEPLOY;
    case 1u << 4:
      return v1::NODE_ROLE_CONFIG;
    default:
      return v1::NODE_ROLE_STUN;
  }
}

v1::NodeStatus StatusToProto(NodeStatus status) {
  switch (status) {
    case NodeStatus::kStarting:
      return v1::NODE_STATUS_STARTING;
    case NodeStatus::kReady:
      return v1::NODE_STATUS_READY;
    case NodeStatus::kDegraded:
      return v1::NODE_STATUS_DEGRADED;
    case NodeStatus::kDraining:
      return v1::NODE_STATUS_DRAINING;
    case NodeStatus::kStopping:
      return v1::NODE_STATUS_STOPPING;
    case NodeStatus::kOffline:
      return v1::NODE_STATUS_OFFLINE;
    default:
      return v1::NODE_STATUS_UNKNOWN;
  }
}

Result<NodeStatus> StatusFromProto(v1::NodeStatus status) {
  switch (status) {
    case v1::NODE_STATUS_UNKNOWN:
      return NodeStatus::kUnknown;
    case v1::NODE_STATUS_STARTING:
      return NodeStatus::kStarting;
    case v1::NODE_STATUS_READY:
      return NodeStatus::kReady;
    case v1::NODE_STATUS_DEGRADED:
      return NodeStatus::kDegraded;
    case v1::NODE_STATUS_DRAINING:
      return NodeStatus::kDraining;
    case v1::NODE_STATUS_STOPPING:
      return NodeStatus::kStopping;
    case v1::NODE_STATUS_OFFLINE:
      return NodeStatus::kOffline;
    default:
      return Result<NodeStatus>{Error(UV_ENOTSUP)};
  }
}

/// `Endpoint::ToString()` 只有 "1.2.3.4:80" / "[::1]:80" 两种形状，拆回 host + port。
void SplitEndpoint(const Endpoint& endpoint, std::string* host, std::uint32_t* port) {
  host->clear();
  *port = 0;
  if (!endpoint.valid()) return;
  const auto text = endpoint.ToString();
  *port = endpoint.port();
  if (!text.empty() && text.front() == '[') {
    const auto close = text.find(']');
    if (close != std::string::npos) host->assign(text, 1, close - 1);
  } else {
    const auto colon = text.rfind(':');
    host->assign(text, 0, colon == std::string::npos ? text.size() : colon);
  }
}

Endpoint JoinEndpoint(std::string_view host, std::uint32_t port) {
  if (host.empty()) return Endpoint{};
  if (port > 65535) return Endpoint{};
  std::string text;
  if (host.find(':') != std::string_view::npos) {
    text.push_back('[');
    text.append(host);
    text.push_back(']');
  } else {
    text.append(host);
  }
  text.push_back(':');
  text.append(std::to_string(port));
  return Endpoint::FromString(text.c_str(), 0);
}

void FillEndpoint(const Endpoint& endpoint, v1::Endpoint* out) {
  std::string host;
  std::uint32_t port = 0;
  SplitEndpoint(endpoint, &host, &port);
  out->set_host(std::move(host));
  out->set_port(port);
}

}  // namespace

Result<std::string> EncodeRecordProto(const NodeRecord& record) {
  const auto& info = record.info;
  if (info.node_id.empty() || info.node_id.size() > kMaxNodeIdLength)
    return Result<std::string>{Error(UV_EINVAL)};
  if (!info.public_endpoint.valid()) return Result<std::string>{Error(UV_EINVAL)};

  v1::NodeRecord out;
  auto* node = out.mutable_info();
  node->set_node_id(info.node_id);
  for (std::uint32_t bit = 1; bit <= kMaxRoleBit; bit <<= 1) {
    if ((static_cast<std::uint32_t>(info.roles) & bit) == 0) continue;
    node->add_roles(RoleToProto(bit));
  }
  FillEndpoint(info.public_endpoint, node->mutable_public_endpoint());
  FillEndpoint(info.internal_endpoint, node->mutable_internal_endpoint());
  node->set_region(info.region);
  node->set_zone(info.zone);
  node->set_version(info.version);
  node->set_instance_id(info.instance_id);
  node->mutable_load()->set_current_connections(info.load.current_connections);
  node->mutable_load()->set_max_connections(info.load.max_connections);
  node->set_status(StatusToProto(info.status));
  node->set_started_at_unix_ms(info.started_at_unix_ms);
  node->set_updated_at_unix_ms(info.updated_at_unix_ms);
  node->set_isp(info.isp);
  node->set_transport_mask(info.transport_mask);
  node->set_weight(info.weight);
  node->set_list_version(info.list_version);
  out.set_lease_epoch(record.lease_epoch);
  out.set_lease_expire_unix_ms(record.lease_expire_unix_ms);

  std::string bytes;
  if (!out.SerializeToString(&bytes)) return Result<std::string>{Error(UV_EIO)};
  if (bytes.size() > kRecordProtoMaxBytes) return Result<std::string>{Error(UV_EMSGSIZE)};
  return bytes;
}

Result<NodeRecord> DecodeRecordProto(std::string_view bytes) {
  if (bytes.size() > kRecordProtoMaxBytes) return Result<NodeRecord>{Error(UV_EMSGSIZE)};
  v1::NodeRecord parsed;
  google::protobuf::io::CodedInputStream input(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), static_cast<int>(bytes.size()));
  input.SetTotalBytesLimit(static_cast<int>(kRecordProtoMaxBytes));
  input.SetRecursionLimit(proto::kMaxNestingDepth);
  if (!parsed.ParseFromCodedStream(&input)) return Result<NodeRecord>{Error(UV_EPROTO)};
  if (!input.ConsumedEntireMessage()) return Result<NodeRecord>{Error(UV_EPROTO)};

  const auto& node = parsed.info();
  if (node.node_id().empty() || node.node_id().size() > kMaxNodeIdLength)
    return Result<NodeRecord>{Error(UV_EINVAL)};

  NodeRecord record;
  record.info.node_id = node.node_id();
  std::uint32_t roles = 0;
  for (const auto role : node.roles()) {
    const auto bit = RoleToEnumBit(role);
    if (bit == 0) {
      if (role == static_cast<int>(v1::NODE_ROLE_UNSPECIFIED)) continue;  // 零值当"没写"，不当地址损坏
      return Result<NodeRecord>{Error(UV_ENOTSUP)};
    }
    roles |= bit;
  }
  record.info.roles = static_cast<NodeRole>(roles);
  const auto public_ep = JoinEndpoint(node.public_endpoint().host(),
                                     node.public_endpoint().port());
  if (!public_ep.valid()) return Result<NodeRecord>{Error(UV_EINVAL)};
  record.info.public_endpoint = public_ep;
  const auto internal_ep = JoinEndpoint(node.internal_endpoint().host(),
                                        node.internal_endpoint().port());
  record.info.internal_endpoint = internal_ep.valid() ? internal_ep : public_ep;
  record.info.region = node.region();
  record.info.zone = node.zone();
  if (node.isp().size() > kMaxIspLength) return Result<NodeRecord>{Error(UV_EINVAL)};
  record.info.isp = node.isp();
  // 旧记录没有新字段：proto3 读出来是 0，补默认值保持兼容。
  record.info.transport_mask = node.transport_mask() == 0
                                   ? kTransportFlagTlsTcp
                                   : node.transport_mask();
  if ((record.info.transport_mask & ~kTransportFlagsAll) != 0)
    return Result<NodeRecord>{Error(UV_EINVAL)};
  record.info.weight = node.weight() == 0 ? kDefaultNodeWeight : node.weight();
  if (record.info.weight > kMaxNodeWeight) return Result<NodeRecord>{Error(UV_EINVAL)};
  record.info.list_version = node.list_version();
  record.info.version = node.version();
  record.info.instance_id = node.instance_id();
  record.info.load.current_connections = node.load().current_connections();
  record.info.load.max_connections = node.load().max_connections();
  auto status = StatusFromProto(node.status());
  if (!status) return Result<NodeRecord>{Error(status.error())};
  record.info.status = status.value();
  record.info.started_at_unix_ms = node.started_at_unix_ms();
  record.info.updated_at_unix_ms = node.updated_at_unix_ms();
  record.lease_epoch = parsed.lease_epoch();
  record.lease_expire_unix_ms = parsed.lease_expire_unix_ms();
  return record;
}

Result<std::optional<NodeRecord>> DecodeStoredRecordFields(
    std::span<const std::string_view> fields) {
  if (fields.empty()) return Result<std::optional<NodeRecord>>{std::optional<NodeRecord>{}};
  if (fields.size() % 2 != 0) return Result<std::optional<NodeRecord>>{Error(UV_EPROTO)};
  for (std::size_t i = 0; i + 1 < fields.size(); i += 2) {
    if (fields[i] != kRecordProtoField) continue;
    auto decoded = DecodeRecordProto(fields[i + 1]);
    if (!decoded) return Result<std::optional<NodeRecord>>{Error(decoded.error())};
    return Result<std::optional<NodeRecord>>{std::optional<NodeRecord>{std::move(decoded.value())}};
  }
  // 有字段没 `v2`：旧 `k=v` 行。5.92.0 起旧读路径已删——明确报错，不猜。
  return Result<std::optional<NodeRecord>>{Error(UV_EPROTO)};
}

}  // namespace registry
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF