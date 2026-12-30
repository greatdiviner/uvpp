// v5.102.0: registry::NodeInfo L4 调度字段（transport_mask / weight / list_version / isp）。
//
// 覆盖：
//   1. 默认值与 ValidateNodeInfo：合法新字段通过，非法掩码/权重/isp 报错；
//   2. 行式编码往返保留新字段；
//   3. 旧行式记录缺新字段时补默认值（向后兼容），坏值整条拒绝。

#include <uvpp/registry.h>

#include "test_framework.h"

#include <cstdint>
#include <string>

namespace {

namespace registry = uvpp::registry;
using uvpp::Endpoint;

registry::NodeInfo GoodNode() {
  registry::NodeInfo info;
  info.node_id = "node-l4";
  info.roles = registry::NodeRole::kSignaling;
  info.public_endpoint = Endpoint::FromString("203.0.113.7:7000");
  info.internal_endpoint = Endpoint::FromString("10.0.0.7:7001");
  info.region = "cn-north";
  info.zone = "z1";
  info.isp = "unicom";
  info.version = "5.102.0";
  info.instance_id = "i-1";
  info.status = registry::NodeStatus::kReady;
  info.transport_mask = uvpp::kTransportFlagTlsTcp | uvpp::kTransportFlagQuic;
  info.weight = 250;
  info.list_version = 42;
  return info;
}

}  // namespace

UVPP_TEST(registry_node_info, defaults_and_validation) {
  registry::NodeInfo info;
  CHECK_EQ(info.transport_mask, uvpp::kTransportFlagTlsTcp);
  CHECK_EQ(info.weight, registry::kDefaultNodeWeight);
  CHECK_EQ(info.list_version, 0u);
  CHECK_TRUE(info.isp.empty());

  auto good = GoodNode();
  auto ok = registry::ValidateNodeInfo(good);
  CHECK_TRUE(static_cast<bool>(ok));

  auto no_mask = good;
  no_mask.transport_mask = 0;
  CHECK_EQ(registry::ValidateNodeInfo(no_mask).error(), UV_EINVAL);

  auto bad_mask = good;
  bad_mask.transport_mask = uvpp::kTransportFlagsAll | (1u << 7);
  CHECK_EQ(registry::ValidateNodeInfo(bad_mask).error(), UV_EINVAL);

  auto all_mask = good;
  all_mask.transport_mask = uvpp::kTransportFlagsAll;
  CHECK_TRUE(static_cast<bool>(registry::ValidateNodeInfo(all_mask)));

  auto zero_weight = good;
  zero_weight.weight = 0;
  CHECK_EQ(registry::ValidateNodeInfo(zero_weight).error(), UV_EINVAL);

  auto heavy = good;
  heavy.weight = registry::kMaxNodeWeight + 1;
  CHECK_EQ(registry::ValidateNodeInfo(heavy).error(), UV_EINVAL);

  auto max_weight = good;
  max_weight.weight = registry::kMaxNodeWeight;
  CHECK_TRUE(static_cast<bool>(registry::ValidateNodeInfo(max_weight)));

  auto bad_isp = good;
  bad_isp.isp = "a=b";
  CHECK_EQ(registry::ValidateNodeInfo(bad_isp).error(), UV_EINVAL);

  auto long_isp = good;
  long_isp.isp.assign(registry::kMaxIspLength + 1, 'x');
  CHECK_EQ(registry::ValidateNodeInfo(long_isp).error(), UV_ENAMETOOLONG);

  auto empty_isp = good;
  empty_isp.isp.clear();
  CHECK_TRUE(static_cast<bool>(registry::ValidateNodeInfo(empty_isp)));
}

UVPP_TEST(registry_node_info, text_codec_roundtrip_and_legacy_defaults) {
  registry::NodeRecord record;
  record.info = GoodNode();
  record.lease_epoch = 9;
  record.lease_expire_unix_ms = 12345;

  const auto text = registry::EncodeRecord(record);
  auto decoded = registry::DecodeRecord(text);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) {
    const auto& out = decoded.value().info;
    CHECK_EQ(out.isp, std::string("unicom"));
    CHECK_EQ(out.transport_mask,
             uvpp::kTransportFlagTlsTcp | uvpp::kTransportFlagQuic);
    CHECK_EQ(out.weight, 250u);
    CHECK_EQ(out.list_version, 42u);
  }

  // 旧记录（没有 isp/tm/wt/lv）补默认值。
  const std::string legacy =
      "v=1\n"
      "id=old-node\n"
      "roles=signaling\n"
      "pub=203.0.113.8:7000\n"
      "int=10.0.0.8:7001\n"
      "region=cn-north\n"
      "zone=z2\n"
      "ver=5.80.0\n"
      "inst=i-old\n"
      "cc=0\n"
      "mc=100\n"
      "status=ready\n"
      "started=1\n"
      "updated=2\n"
      "epoch=3\n"
      "exp=4\n";
  auto old = registry::DecodeRecord(legacy);
  CHECK_TRUE(static_cast<bool>(old));
  if (old) {
    CHECK_TRUE(old.value().info.isp.empty());
    CHECK_EQ(old.value().info.transport_mask, uvpp::kTransportFlagTlsTcp);
    CHECK_EQ(old.value().info.weight, registry::kDefaultNodeWeight);
    CHECK_EQ(old.value().info.list_version, 0u);
  }

  // 新字段坏值整条拒绝。
  std::string bad_tm = text;
  const auto tm_pos = bad_tm.find("tm=");
  CHECK_TRUE(tm_pos != std::string::npos);
  bad_tm.replace(tm_pos, 4, "tm=9");
  CHECK_EQ(registry::DecodeRecord(bad_tm).error(), UV_EINVAL);

  std::string bad_wt = text;
  const auto wt_pos = bad_wt.find("wt=");
  CHECK_TRUE(wt_pos != std::string::npos);
  bad_wt.replace(wt_pos, 6, "wt=0");
  CHECK_EQ(registry::DecodeRecord(bad_wt).error(), UV_EINVAL);

  std::string bad_lv = text;
  const auto lv_pos = bad_lv.find("lv=");
  CHECK_TRUE(lv_pos != std::string::npos);
  bad_lv.replace(lv_pos, 5, "lv=x");
  CHECK_EQ(registry::DecodeRecord(bad_lv).error(), UV_EINVAL);
}
