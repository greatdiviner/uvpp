// v5.80.0: registry 值的 Protobuf 编码（P2，docs/PLAN-PROTOBUF.md §5）。
//
// 只在 `UVPP_WIRE_PROTOBUF=1` 的构建树里编译（CMake 侧按开关编入）。测四件事：
//   1. 往返：位掩码角色、IPv4/IPv6 端点、空 internal 端点、状态、租约字段都不丢；
//   2. 双写：`PlanPut()` 的 `HSET` 里既有老 `k=v` 字段，也有 `v2` protobuf 值；
//   3. 拒绝：缺必填、坏字节、截断、未知枚举一律报错，不猜；
//   4. 互读：老 `k=v` 文本仍能被 `DecodeRecord()` 解（旧写新读不崩）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry.h>
#include <uvpp/registry/wire_proto.h>
#include <uvpp/v1/registry.pb.h>

#include "test_framework.h"

namespace registry = uvpp::registry;
namespace v1 = uvpp::v1;
using uvpp::Endpoint;

#include <uv.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace {

registry::NodeInfo MakeNode(std::string_view id, registry::NodeRole roles) {
  registry::NodeInfo info;
  info.node_id.assign(id);
  info.roles = roles;
  info.public_endpoint = Endpoint::FromString("203.0.113.7:7000");
  info.internal_endpoint = Endpoint::FromString("10.0.0.7:7001");
  info.region = "cn-north";
  info.zone = "z1";
  info.version = "5.80.0";
  info.instance_id = "i-42";
  info.load.current_connections = 128;
  info.load.max_connections = 4096;
  info.status = registry::NodeStatus::kReady;
  info.started_at_unix_ms = 1000;
  info.updated_at_unix_ms = 2000;
  return info;
}

}  // namespace

UVPP_TEST(registry_wire_proto, record_roundtrip_keeps_every_field) {
  registry::NodeRecord record;
  record.info = MakeNode("node-a", registry::NodeRole::kSignaling | registry::NodeRole::kHeat |
                                      registry::NodeRole::kStun);
  record.lease_epoch = 17;
  record.lease_expire_unix_ms = 123456789;

  auto encoded = registry::EncodeRecordProto(record);
  CHECK_TRUE(static_cast<bool>(encoded));
  auto decoded = registry::DecodeRecordProto(encoded.value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;

  const auto& out = decoded.value();
  CHECK_EQ(out.info.node_id, std::string("node-a"));
  CHECK_EQ(static_cast<std::uint32_t>(out.info.roles),
           static_cast<std::uint32_t>(record.info.roles));
  CHECK_EQ(out.info.public_endpoint.ToString(), std::string("203.0.113.7:7000"));
  CHECK_EQ(out.info.internal_endpoint.ToString(), std::string("10.0.0.7:7001"));
  CHECK_EQ(out.info.region, std::string("cn-north"));
  CHECK_EQ(out.info.zone, std::string("z1"));
  CHECK_EQ(out.info.version, std::string("5.80.0"));
  CHECK_EQ(out.info.instance_id, std::string("i-42"));
  CHECK_EQ(out.info.load.current_connections, 128u);
  CHECK_EQ(out.info.load.max_connections, 4096u);
  CHECK_EQ(static_cast<int>(out.info.status), static_cast<int>(registry::NodeStatus::kReady));
  CHECK_EQ(out.info.started_at_unix_ms, 1000u);
  CHECK_EQ(out.info.updated_at_unix_ms, 2000u);
  CHECK_EQ(out.lease_epoch, 17u);
  CHECK_EQ(out.lease_expire_unix_ms, 123456789u);
  // 两种编码描述同一件事：文本形态也要能写出同样的 node_id/roles。
  CHECK_EQ(registry::EncodeRecord(decoded.value()), registry::EncodeRecord(record));
}

UVPP_TEST(registry_wire_proto, ipv6_endpoint_and_empty_internal) {
  registry::NodeRecord record;
  record.info = MakeNode("node-v6", registry::NodeRole::kResource);
  record.info.public_endpoint = Endpoint::FromString("[2001:db8::1]:9000");
  record.info.internal_endpoint = Endpoint{};
  record.lease_epoch = 1;
  record.lease_expire_unix_ms = 10;

  auto decoded = registry::DecodeRecordProto(registry::EncodeRecordProto(record).value());
  CHECK_TRUE(static_cast<bool>(decoded));
  if (!decoded) return;
  CHECK_EQ(decoded.value().info.public_endpoint.ToString(), std::string("[2001:db8::1]:9000"));
  // 空 internal 端点回读为 public（老文本编码就是这么兜的，保持一致）。
  CHECK_EQ(decoded.value().info.internal_endpoint.ToString(), std::string("[2001:db8::1]:9000"));
  CHECK_EQ(decoded.value().info.roles, registry::NodeRole::kResource);
}

UVPP_TEST(registry_wire_proto, plan_put_dual_writes_v2_next_to_legacy_fields) {
  registry::NodeRecord record;
  record.info = MakeNode("node-plan", registry::NodeRole::kConfig);
  record.lease_epoch = 5;
  record.lease_expire_unix_ms = 9999;

  const auto plan = registry::PlanPut(record, std::chrono::milliseconds{6000}, registry::RegistryOptions{});
  CHECK_TRUE(!plan.empty());
  const auto& argv = plan.front().argv;
  CHECK_EQ(argv[0], std::string("HSET"));

  bool saw_v2 = false;
  bool saw_epoch = false;
  std::string proto_bytes;
  for (std::size_t i = 2; i + 1 < argv.size(); i += 2) {
    if (argv[i] == registry::kRecordProtoField) {
      saw_v2 = true;
      proto_bytes = argv[i + 1];
    }
    if (argv[i] == "epoch") saw_epoch = argv[i + 1] == "5";
  }
  CHECK_TRUE(saw_v2);    // 新编码
  CHECK_TRUE(saw_epoch);  // 老字段还在（滚动升级期间老副本要能读）

  auto decoded = registry::DecodeRecordProto(proto_bytes);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) CHECK_EQ(decoded.value().info.node_id, std::string("node-plan"));

  // 老文本路径仍然自洽：同一个记录的 `k=v` 也能解回来（旧写新读）。
  const auto text = registry::EncodeRecord(record);
  auto legacy = registry::DecodeRecord(text);
  CHECK_TRUE(static_cast<bool>(legacy));
  if (legacy) CHECK_EQ(legacy.value().lease_epoch, 5u);
}

UVPP_TEST(registry_wire_proto, rejects_missing_required_fields) {
  registry::NodeRecord no_id;
  no_id.info = MakeNode("x", registry::NodeRole::kHeat);
  no_id.info.node_id.clear();
  CHECK_EQ(registry::EncodeRecordProto(no_id).error(), UV_EINVAL);

  registry::NodeRecord no_endpoint;
  no_endpoint.info = MakeNode("x", registry::NodeRole::kHeat);
  no_endpoint.info.public_endpoint = Endpoint{};
  CHECK_EQ(registry::EncodeRecordProto(no_endpoint).error(), UV_EINVAL);

  // 解一个缺 node_id 的报文也要拒。
  v1::NodeRecord empty;
  empty.mutable_info()->mutable_public_endpoint()->set_host("1.2.3.4");
  empty.mutable_info()->mutable_public_endpoint()->set_port(80);
  std::string bytes;
  empty.SerializeToString(&bytes);
  CHECK_EQ(registry::DecodeRecordProto(bytes).error(), UV_EINVAL);
}

UVPP_TEST(registry_wire_proto, rejects_bad_bytes_and_unknown_enums) {
  CHECK_EQ(registry::DecodeRecordProto("\xff\xff\xff").error(), UV_EPROTO);

  registry::NodeRecord record;
  record.info = MakeNode("node-bad", registry::NodeRole::kHeat);
  record.lease_epoch = 1;
  record.lease_expire_unix_ms = 2;
  auto bytes = registry::EncodeRecordProto(record).value();
  auto truncated = bytes.substr(0, bytes.size() / 2);
  CHECK_TRUE(!registry::DecodeRecordProto(truncated));  // 半条报文不能当整条

  // 未知状态枚举：认不出就拒（与信封同口径），不猜成 kUnknown。
  v1::NodeRecord unknown;
  auto* info = unknown.mutable_info();
  info->set_node_id("node-enum");
  info->mutable_public_endpoint()->set_host("1.2.3.4");
  info->mutable_public_endpoint()->set_port(80);
  info->set_status(static_cast<v1::NodeStatus>(42));
  std::string unknown_bytes;
  unknown.SerializeToString(&unknown_bytes);
  CHECK_EQ(registry::DecodeRecordProto(unknown_bytes).error(), UV_ENOTSUP);

  // 未知角色枚举同样拒；零值当"没写"放过。
  v1::NodeRecord role;
  auto* role_info = role.mutable_info();
  role_info->set_node_id("node-role");
  role_info->mutable_public_endpoint()->set_host("1.2.3.4");
  role_info->mutable_public_endpoint()->set_port(80);
  role_info->add_roles(static_cast<v1::NodeRole>(99));
  std::string role_bytes;
  role.SerializeToString(&role_bytes);
  CHECK_EQ(registry::DecodeRecordProto(role_bytes).error(), UV_ENOTSUP);

  role_info->clear_roles();
  role_info->add_roles(v1::NODE_ROLE_UNSPECIFIED);
  std::string zero_bytes;
  role.SerializeToString(&zero_bytes);
  auto zero = registry::DecodeRecordProto(zero_bytes);
  CHECK_TRUE(static_cast<bool>(zero));
  if (zero) CHECK_EQ(static_cast<std::uint32_t>(zero.value().info.roles), 0u);
}

UVPP_TEST(registry_wire_proto, oversized_record_is_refused) {
  registry::NodeRecord record;
  record.info = MakeNode("node-big", registry::NodeRole::kHeat);
  record.info.region = std::string(registry::kRecordProtoMaxBytes + 1, 'a');
  CHECK_EQ(registry::EncodeRecordProto(record).error(), UV_EMSGSIZE);

  const std::string blob(registry::kRecordProtoMaxBytes + 1, '\0');
  CHECK_EQ(registry::DecodeRecordProto(blob).error(), UV_EMSGSIZE);
}
