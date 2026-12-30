// v5.80.0: registry 值的 Protobuf 编码（P2，docs/PLAN-PROTOBUF.md §5）。
//
// 只在 `UVPP_WIRE_PROTOBUF=1` 的构建树里编译（CMake 侧按开关编入）。测五件事：
//   1. 往返：位掩码角色、IPv4/IPv6 端点、空 internal 端点、状态、租约字段都不丢；
//   2. 单写：`PlanPut()` 的 `HSET` 只有 `v2` protobuf 值（P6 起，不再写 `k=v` 字段）；
//   3. 拒绝：缺必填、坏字节、截断、未知枚举一律报错，不猜；
//   4. 读侧唯一入口 `DecodeStoredRecordFields()`（5.92.0 起旧 `k=v` 读路径已删）：
//      有 `v2` 才解得出，没有 `v2` 的旧行一律 `UV_EPROTO`，空序列才是"不存在"；
//   5. 兼容：旧文本 `EncodeRecord()/DecodeRecord()` 工具仍在（OFF 构型与单测自用）。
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
  info.isp = "unicom";
  info.transport_mask = uvpp::kTransportFlagTlsTcp | uvpp::kTransportFlagQuic;
  info.weight = 250;
  info.list_version = 42;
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
  CHECK_EQ(out.info.isp, std::string("unicom"));
  CHECK_EQ(out.info.transport_mask,
           uvpp::kTransportFlagTlsTcp | uvpp::kTransportFlagQuic);
  CHECK_EQ(out.info.weight, 250u);
  CHECK_EQ(out.info.list_version, 42u);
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

UVPP_TEST(registry_wire_proto, plan_put_writes_only_v2_from_p6_on) {
  registry::NodeRecord record;
  record.info = MakeNode("node-plan", registry::NodeRole::kConfig);
  record.lease_epoch = 5;
  record.lease_expire_unix_ms = 9999;

  const auto plan = registry::PlanPut(record, std::chrono::milliseconds{6000}, registry::RegistryOptions{});
  CHECK_TRUE(!plan.empty());
  const auto& argv = plan.front().argv;
  CHECK_EQ(argv[0], std::string("HSET"));
  // P6 单写：HSET 只有 key + 一个 `v2` 字段，旧 `k=v` 字段一个都不再写。
  CHECK_EQ(argv.size(), std::size_t{4});
  CHECK_EQ(argv[2], std::string(registry::kRecordProtoField));
  CHECK_EQ((argv.size() - 2) % 2, std::size_t{0});

  auto decoded = registry::DecodeRecordProto(argv[3]);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) CHECK_EQ(decoded.value().info.node_id, std::string("node-plan"));

  // 读侧唯一入口：`v2` 在就解得出；旧 `k=v` 行（没有 `v2`）5.92.0 起不再可读。
  const std::vector<std::string_view> stored = {registry::kRecordProtoField, argv[3]};
  auto via_store = registry::DecodeStoredRecordFields(stored);
  CHECK_TRUE(static_cast<bool>(via_store));
  CHECK_TRUE(via_store.value().has_value());
  if (via_store && via_store.value()) CHECK_EQ(via_store.value()->lease_epoch, 5u);

  // 旧文本编码工具还在（OFF 构型仍用它），但 Redis 读路径不再走这里。
  const auto text = registry::EncodeRecord(record);
  auto legacy = registry::DecodeRecord(text);
  CHECK_TRUE(static_cast<bool>(legacy));
  if (legacy) CHECK_EQ(legacy.value().lease_epoch, 5u);
}

UVPP_TEST(registry_wire_proto, stored_record_fields_only_accept_v2_from_5_92) {
  registry::NodeRecord record;
  record.info = MakeNode("node-stored", registry::NodeRole::kResource);
  record.lease_epoch = 9;
  record.lease_expire_unix_ms = 1234;
  auto bytes = registry::EncodeRecordProto(record).value();

  // 键不存在（空字段序列）→ nullopt，不是错误。
  auto empty = registry::DecodeStoredRecordFields({});
  CHECK_TRUE(static_cast<bool>(empty));
  CHECK_TRUE(!empty.value().has_value());

  // `v2` 与旧字段并存的老行：认 `v2`，不拼文本。
  const std::vector<std::string_view> mixed = {"node_id", "node-stored", "v2", bytes, "epoch", "9"};
  auto from_mixed = registry::DecodeStoredRecordFields(mixed);
  CHECK_TRUE(static_cast<bool>(from_mixed));
  CHECK_TRUE(from_mixed.value().has_value());
  if (from_mixed && from_mixed.value())
    CHECK_EQ(from_mixed.value()->info.node_id, std::string("node-stored"));

  // 只有 `k=v` 字段、没有 `v2` 的未迁移旧行：5.92.0 起旧读路径已删 → UV_EPROTO。
  const std::vector<std::string_view> legacy_only = {"node_id", "node-stored", "roles", "4", "epoch", "9"};
  auto from_legacy = registry::DecodeStoredRecordFields(legacy_only);
  CHECK_TRUE(!from_legacy);
  CHECK_EQ(from_legacy.error(), UV_EPROTO);

  // 畸形应答（field/value 不成对）→ UV_EPROTO。
  const std::vector<std::string_view> odd = {"v2"};
  CHECK_EQ(registry::DecodeStoredRecordFields(odd).error(), UV_EPROTO);

  // 空 `v2`（PlanPut 编码失败时的占位）：读出来是 UV_EINVAL，指向真正的坏记录。
  const std::vector<std::string_view> blank = {registry::kRecordProtoField, ""};
  CHECK_EQ(registry::DecodeStoredRecordFields(blank).error(), UV_EINVAL);

  // PlanPut 遇到编不出来的记录（超限）也只写 `v2`（空值），不退回去写旧字段。
  registry::NodeRecord huge;
  huge.info = MakeNode("node-huge", registry::NodeRole::kHeat);
  huge.info.region = std::string(registry::kRecordProtoMaxBytes + 1, 'a');
  const auto plan = registry::PlanPut(huge, std::chrono::milliseconds{6000}, registry::RegistryOptions{});
  CHECK_EQ(plan.front().argv.size(), std::size_t{4});
  CHECK_EQ(plan.front().argv[2], std::string(registry::kRecordProtoField));
  CHECK_TRUE(plan.front().argv[3].empty());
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
