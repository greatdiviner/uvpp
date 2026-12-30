// v5.102.0: 接入点调度 EndpointList（PLAN-SIGNALING §14 L4）。
//
// 覆盖退出条件：
//   1. 版本单调（内容变化才 +1，相同内容不递增）；
//   2. HMAC 签名校验（正确 key 通过，错 key/篡改失败）；
//   3. DRAINING 不进新列表（且触发新版本 + ConfigPush）；
//   4. 按 region/isp 分组、加权选择分布与传输掩码过滤；
//   5. ConfigPush 仅在版本变化时产生，租户配置/心跳参数透传。

#include <uvpp/signaling/endpoint_list.h>

#include "test_framework.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

using uvpp::signaling::EndpointList;
using uvpp::signaling::EndpointListEntry;
using uvpp::signaling::EndpointListKeys;
using uvpp::signaling::EndpointListPublisher;
using uvpp::signaling::EndpointListPublisherOptions;
using uvpp::signaling::EndpointListState;
using uvpp::signaling::SignEndpointList;
using uvpp::signaling::VerifyEndpointListSignature;
using uvpp::signaling::wire::ConfigPush;
using uvpp::signaling::wire::TransportType;

EndpointListEntry MakeEntry(std::string node_id, std::string region,
                            std::string isp, std::uint32_t weight,
                            std::uint32_t mask = uvpp::kTransportFlagTlsTcp,
                            EndpointListState state = EndpointListState::kReady) {
  EndpointListEntry e;
  e.node_id = std::move(node_id);
  e.region = std::move(region);
  e.isp = std::move(isp);
  e.zone = "z1";
  e.host = "203.0.113.10";
  e.port = 7000;
  e.transport_mask = mask;
  e.weight = weight;
  e.list_version = 7;
  e.state = state;
  return e;
}

}  // namespace

UVPP_TEST(endpoint_list, keys_and_empty_list) {
  EndpointListKeys keys;
  CHECK_EQ(keys.Endpoints("cn-north"), std::string("sig:endpoints:cn-north"));
  EndpointListKeys custom;
  custom.prefix = "uvpp";
  CHECK_EQ(custom.Endpoints("cn-east"), std::string("uvpp:endpoints:cn-east"));

  auto created = EndpointListPublisher::Create("");
  CHECK_TRUE(!created);
  CHECK_EQ(created.error(), UV_EINVAL);

  auto pub = EndpointListPublisher::Create("k1");
  CHECK_TRUE(static_cast<bool>(pub));
  if (!pub) return;
  CHECK_EQ(pub.value()->current()->version, 0u);
  CHECK_TRUE(pub.value()->current()->empty());
  CHECK_TRUE(VerifyEndpointListSignature(*pub.value()->current(), "k1"));
  CHECK_TRUE(!pub.value()->ConfigPushFor(0).has_value());
}

UVPP_TEST(endpoint_list, publish_group_drain_version_and_signature) {
  EndpointListPublisherOptions options;
  options.heartbeat_interval_sec = 20;
  options.tenant_config = {{"mode", "test"}};
  auto created = EndpointListPublisher::Create("secret", options);
  CHECK_TRUE(static_cast<bool>(created));
  if (!created) return;
  auto pub = created.value();

  int callback_count = 0;
  std::uint64_t callback_version = 0;
  auto registered = pub->OnChange([&](const EndpointList& list, const ConfigPush& push) {
    ++callback_count;
    callback_version = list.version;
    CHECK_EQ(push.endpoint_list_version, list.version);
  });
  CHECK_TRUE(static_cast<bool>(registered));

  std::vector<EndpointListEntry> entries;
  entries.push_back(MakeEntry("node-b", "cn-north", "unicom", 100));
  entries.push_back(MakeEntry("node-a", "cn-north", "unicom", 300));
  entries.push_back(MakeEntry("node-c", "cn-east", "", 200));
  entries.push_back(MakeEntry("node-drain", "cn-north", "unicom", 500,
                              uvpp::kTransportFlagTlsTcp,
                              EndpointListState::kDraining));
  entries.push_back(MakeEntry("node-off", "cn-east", "", 500,
                              uvpp::kTransportFlagTlsTcp,
                              EndpointListState::kOffline));

  auto first = pub->Publish(entries);
  CHECK_TRUE(static_cast<bool>(first));
  if (!first) return;
  CHECK_TRUE(first.value().changed);
  CHECK_EQ(first.value().list->version, 1u);
  CHECK_EQ(callback_count, 1);
  CHECK_EQ(callback_version, 1u);
  CHECK_TRUE(static_cast<bool>(first.value().config_push));
  if (first.value().config_push) {
    CHECK_EQ(first.value().config_push->endpoint_list_version, 1u);
    CHECK_EQ(first.value().config_push->heartbeat_interval_sec, 20u);
    CHECK_EQ(first.value().config_push->tenant_config.at("mode"), std::string("test"));
    CHECK_EQ(first.value().config_push->endpoints.size(), std::size_t{3});
  }

  const auto& list = *pub->current();
  CHECK_EQ(list.groups.size(), std::size_t{2});
  const auto* north = list.FindGroup("cn-north", "unicom");
  CHECK_TRUE(north != nullptr);
  if (north) {
    CHECK_EQ(north->endpoints.size(), std::size_t{2});
    CHECK_EQ(north->endpoints[0].node_id, std::string("node-a"));
    CHECK_EQ(north->endpoints[1].node_id, std::string("node-b"));
  }
  const auto* east = list.FindGroup("cn-east", "");
  CHECK_TRUE(east != nullptr);
  if (east) {
    CHECK_EQ(east->endpoints.size(), std::size_t{1});
    CHECK_EQ(east->endpoints[0].node_id, std::string("node-c"));
  }
  CHECK_TRUE(list.FindGroup("cn-north", "unicom")->endpoints[0].list_version == 7);

  CHECK_TRUE(VerifyEndpointListSignature(list, "secret"));
  CHECK_TRUE(!VerifyEndpointListSignature(list, "wrong"));
  CHECK_TRUE(!VerifyEndpointListSignature(list, ""));
  auto empty_key = SignEndpointList(list, "");
  CHECK_TRUE(!empty_key);
  CHECK_EQ(empty_key.error(), UV_EINVAL);

  EndpointList tampered = list;
  tampered.groups[0].endpoints[0].weight += 1;
  CHECK_TRUE(!VerifyEndpointListSignature(tampered, "secret"));
  EndpointList tampered_version = list;
  tampered_version.version += 1;
  CHECK_TRUE(!VerifyEndpointListSignature(tampered_version, "secret"));

  // 相同内容（即使输入顺序变了、DRAINING 仍在）不递增版本，不产生 ConfigPush。
  std::vector<EndpointListEntry> same = entries;
  std::swap(same[0], same[1]);
  auto second = pub->Publish(same);
  CHECK_TRUE(static_cast<bool>(second));
  if (!second) return;
  CHECK_TRUE(!second.value().changed);
  CHECK_EQ(second.value().list->version, 1u);
  CHECK_TRUE(!second.value().config_push.has_value());
  CHECK_EQ(callback_count, 1);

  // 把 node-a 标成 DRAINING：版本 +1，新列表与 ConfigPush 都不含它。
  std::vector<EndpointListEntry> draining = entries;
  draining[1].state = EndpointListState::kDraining;
  auto third = pub->Publish(draining);
  CHECK_TRUE(static_cast<bool>(third));
  if (!third) return;
  CHECK_TRUE(third.value().changed);
  CHECK_EQ(third.value().list->version, 2u);
  CHECK_EQ(callback_count, 2);
  CHECK_TRUE(third.value().config_push.has_value());
  if (third.value().config_push) {
    CHECK_EQ(third.value().config_push->endpoint_list_version, 2u);
    for (const auto& ep : third.value().config_push->endpoints) {
      CHECK_TRUE(ep.endpoint_id.find("node-a") == std::string::npos);
    }
    CHECK_EQ(third.value().config_push->endpoints.size(), std::size_t{2});
  }
  const auto* north_after = third.value().list->FindGroup("cn-north", "unicom");
  CHECK_TRUE(north_after != nullptr);
  if (north_after) {
    CHECK_EQ(north_after->endpoints.size(), std::size_t{1});
    CHECK_EQ(north_after->endpoints[0].node_id, std::string("node-b"));
  }
  CHECK_TRUE(VerifyEndpointListSignature(*third.value().list, "secret"));

  auto stale = pub->ConfigPushFor(1);
  CHECK_TRUE(stale.has_value());
  if (stale) CHECK_EQ(stale->endpoint_list_version, 2u);
  CHECK_TRUE(!pub->ConfigPushFor(2).has_value());
  CHECK_TRUE(!pub->ConfigPushFor(3).has_value());
}

UVPP_TEST(endpoint_list, publish_rejects_invalid_without_mutation) {
  auto pub = EndpointListPublisher::Create("k");
  CHECK_TRUE(static_cast<bool>(pub));
  if (!pub) return;

  auto entries = std::vector<EndpointListEntry>{
      MakeEntry("a", "r", "i", 100),
      MakeEntry("b", "r", "i", 100),
  };
  CHECK_TRUE(static_cast<bool>(pub.value()->Publish(entries)));
  CHECK_EQ(pub.value()->current()->version, 1u);

  auto bad_weight = entries;
  bad_weight[0].weight = 0;
  auto r1 = pub.value()->Publish(bad_weight);
  CHECK_TRUE(!r1);
  CHECK_EQ(r1.error(), UV_EINVAL);

  auto bad_port = entries;
  bad_port[0].port = 0;
  auto r2 = pub.value()->Publish(bad_port);
  CHECK_TRUE(!r2);
  CHECK_EQ(r2.error(), UV_EINVAL);

  auto bad_mask = entries;
  bad_mask[0].transport_mask = 1u << 9;
  auto r3 = pub.value()->Publish(bad_mask);
  CHECK_TRUE(!r3);
  CHECK_EQ(r3.error(), UV_EINVAL);

  auto dup = entries;
  dup[1].node_id = "a";
  auto r4 = pub.value()->Publish(dup);
  CHECK_TRUE(!r4);
  CHECK_EQ(r4.error(), UV_EINVAL);

  CHECK_EQ(pub.value()->current()->version, 1u);
  auto empty_cb = pub.value()->OnChange(nullptr);
  CHECK_TRUE(!empty_cb);
  CHECK_EQ(empty_cb.error(), UV_EINVAL);
}

UVPP_TEST(endpoint_list, weighted_selection_and_transport_filter) {
  auto pub = EndpointListPublisher::Create("k");
  CHECK_TRUE(static_cast<bool>(pub));
  if (!pub) return;

  std::vector<EndpointListEntry> entries;
  entries.push_back(MakeEntry("node-a", "r", "i", 300,
                              uvpp::kTransportFlagTlsTcp | uvpp::kTransportFlagQuic));
  entries.push_back(MakeEntry("node-b", "r", "i", 100, uvpp::kTransportFlagWss));
  auto published = pub.value()->Publish(entries);
  CHECK_TRUE(static_cast<bool>(published));
  if (!published) return;
  const auto& list = *published.value().list;

  // random 取 0..3999：node-a 占 3000 个槽，node-b 占 1000 个槽。
  std::uint64_t count_a = 0;
  std::uint64_t count_b = 0;
  for (std::uint64_t r = 0; r < 4000; ++r) {
    auto picked = list.Select("r", "i", r);
    CHECK_TRUE(picked.has_value());
    if (!picked) continue;
    if (picked->node_id == "node-a") {
      ++count_a;
    } else if (picked->node_id == "node-b") {
      ++count_b;
    }
  }
  CHECK_EQ(count_a, 3000u);
  CHECK_EQ(count_b, 1000u);

  // 只找支持 QUIC 的节点 -> 只能选到 node-a。
  for (std::uint64_t r = 0; r < 20; ++r) {
    auto picked = list.Select("r", "i", r, uvpp::kTransportFlagQuic);
    CHECK_TRUE(picked.has_value());
    if (picked) CHECK_EQ(picked->node_id, std::string("node-a"));
  }
  // 没有 QUIC 的分组返回空。
  CHECK_TRUE(!list.Select("missing", "i", 0).has_value());

  // 传输展开：a 有 tls/quic 两条，b 有 wss 一条。
  auto all = list.Endpoints("r", "i");
  CHECK_EQ(all.size(), std::size_t{3});
  CHECK_EQ(all[0].endpoint_id, std::string("node-a:tls_tcp"));
  CHECK_EQ(static_cast<std::uint32_t>(all[0].transport),
           static_cast<std::uint32_t>(TransportType::kTlsTcp));
  CHECK_EQ(all[0].host, std::string("203.0.113.10"));
  CHECK_EQ(all[0].port, 7000u);
  CHECK_EQ(all[0].weight, 300u);
  CHECK_EQ(all[1].endpoint_id, std::string("node-a:quic"));
  CHECK_EQ(static_cast<std::uint32_t>(all[1].transport),
           static_cast<std::uint32_t>(TransportType::kQuic));
  CHECK_EQ(all[2].endpoint_id, std::string("node-b:wss"));
  CHECK_EQ(static_cast<std::uint32_t>(all[2].transport),
           static_cast<std::uint32_t>(TransportType::kWss));

  auto filtered = list.Endpoints("r", "i",
                                 uvpp::kTransportFlagQuic | uvpp::kTransportFlagWss);
  CHECK_EQ(filtered.size(), std::size_t{2});
  CHECK_EQ(filtered[0].endpoint_id, std::string("node-a:quic"));
  CHECK_EQ(filtered[1].endpoint_id, std::string("node-b:wss"));
}

UVPP_TEST(endpoint_list, last_node_draining_leaves_empty_list) {
  auto pub = EndpointListPublisher::Create("k");
  CHECK_TRUE(static_cast<bool>(pub));
  if (!pub) return;
  auto first = pub.value()->Publish({MakeEntry("only", "r", "i", 100)});
  CHECK_TRUE(static_cast<bool>(first));
  auto drained = pub.value()->Publish(
      {MakeEntry("only", "r", "i", 100, uvpp::kTransportFlagTlsTcp,
                 EndpointListState::kDraining)});
  CHECK_TRUE(static_cast<bool>(drained));
  if (!drained) return;
  CHECK_TRUE(drained.value().changed);
  CHECK_EQ(drained.value().list->version, 2u);
  CHECK_TRUE(drained.value().list->empty());
  CHECK_TRUE(drained.value().config_push.has_value());
  if (drained.value().config_push) {
    CHECK_TRUE(drained.value().config_push->endpoints.empty());
  }
}
