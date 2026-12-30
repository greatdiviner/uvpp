// v5.57.0: 控制面注册发现（`uvpp::registry`，PLAN-PCDN-SERVICES §3.1 / S1）。
//
// 覆盖三块，边界清楚：
//   1. 纯函数层：角色/状态文本、`ValidateNodeInfo`、`RegistryOptions::Validate`、
//      行式编解码、命令计划（argv 形状）——这部分不需要 loop、不需要 Redis；
//   2. 语义层（`MemoryStore` + `Core`）：epoch 单调、读时过期、角色索引、
//      事件分发、维护清扫、`LeaseManager` 心跳与排空；
//   3. Redis 介质层（仅 `UVPP_REDIS=ON`）：用一个记录命令的假执行端口跑
//      `CreateRedisRegistryWithExecutor()`，验证 HGETALL 拼回、SADD 集合名、
//      EXPIRE 秒数——这条用例不需要真 Redis，但只在开启 Redis 的构建里存在。
//
// 为什么事件要测"锁外分发"：回调里回查 `Get()` 是标准用法，持锁分发必然自锁。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/registry.h>

#include "test_framework.h"

using namespace std::chrono_literals;

namespace {

namespace registry = uvpp::registry;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;

/// 在测试线程上驱动一个无网络协程：任务不挂起时一次 `RunNoWait()` 就跑完，
/// 挂起（`SleepFor`）时靠 `RunNoWait()` + 让出 CPU 推进。这里不能用 `RunOnce()`
/// ——它在没有待处理事件时会阻塞等 I/O，用例就挂死了。超时返回 `UV_ETIMEDOUT`，
/// 这样"卡住"会表现为失败用例而不是挂死的测试进程。
template <class T>
struct Slot {
  void Set(Result<T> value) {
    std::lock_guard<std::mutex> lock(mutex);
    value_.emplace(std::move(value));
  }
  std::optional<Result<T>> Get() {
    std::lock_guard<std::mutex> lock(mutex);
    return value_;
  }

 private:
  std::mutex mutex;
  std::optional<Result<T>> value_;
};

template <class T>
Result<T> Drive(Loop* loop, Task<Result<T>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<T>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<T>> out, Task<Result<T>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(std::move(value));
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return std::move(*value);
    std::this_thread::sleep_for(1ms);
  }
  return Result<T>{uvpp::Error(UV_ETIMEDOUT)};
}

bool DriveOk(Loop* loop, Task<Result<void>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<int>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<int>> out, Task<Result<void>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(value ? Result<int>{0} : Result<int>{uvpp::Error(value.error())});
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return static_cast<bool>(*value);
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

registry::NodeInfo MakeNode(std::string id, registry::NodeRole roles = registry::NodeRole::kSignaling) {
  registry::NodeInfo info;
  info.node_id = std::move(id);
  info.roles = roles;
  info.public_endpoint = uvpp::Endpoint::FromString("203.0.113.7:8443", 0);
  info.internal_endpoint = uvpp::Endpoint::FromString("10.0.0.7:8443", 0);
  info.region = "cn-north";
  info.zone = "z1";
  info.version = "5.63.0";
  info.instance_id = "inst-1";
  info.load.max_connections = 1000;
  info.status = registry::NodeStatus::kReady;
  return info;
}

}  // namespace

// ---------------------------------------------------------------------------
// 纯函数层
// ---------------------------------------------------------------------------

UVPP_TEST(registry, roles_text_roundtrip) {
  using registry::NodeRole;
  const auto roles = NodeRole::kSignaling | NodeRole::kResource | NodeRole::kStun;
  const auto text = registry::RolesToString(roles);
  CHECK_EQ(text, std::string("signaling,resource,stun"));

  auto parsed = registry::ParseRoles(text);
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_EQ(static_cast<std::uint32_t>(parsed.value()), static_cast<std::uint32_t>(roles));

  CHECK_EQ(std::string(registry::RolesToString(NodeRole::kNone)), std::string());
  auto none = registry::ParseRoles("");
  CHECK_TRUE(static_cast<bool>(none));
  CHECK_EQ(static_cast<std::uint32_t>(none.value()), 0u);

  // 未知短名必须拒：静默忽略会让"角色拼错"变成"节点永远查不到"。
  CHECK_EQ(registry::ParseRoles("signaling,bogus").error(), UV_EINVAL);
  CHECK_EQ(registry::ParseRoles("signaling,,resource").error(), UV_EINVAL);
}

UVPP_TEST(registry, status_text_roundtrip) {
  bool ok = false;
  CHECK_EQ(registry::ParseStatus("draining", &ok), registry::NodeStatus::kDraining);
  CHECK_TRUE(ok);
  CHECK_EQ(registry::ParseStatus("nope", &ok), registry::NodeStatus::kUnknown);
  CHECK_TRUE(!ok);
  CHECK_EQ(std::string(registry::StatusName(registry::NodeStatus::kReady)), std::string("ready"));
}

UVPP_TEST(registry, options_reject_short_lease) {
  registry::RegistryOptions options;
  CHECK_TRUE(static_cast<bool>(options.Validate()));

  registry::RegistryOptions bad;
  bad.lease_ttl = 4000ms;          // < 2 * heartbeat
  bad.heartbeat_interval = 3000ms;
  CHECK_EQ(bad.Validate().error(), UV_EINVAL);

  registry::RegistryOptions empty_prefix;
  empty_prefix.key_prefix.clear();
  CHECK_EQ(empty_prefix.Validate().error(), UV_EINVAL);

  registry::RegistryOptions trailing_colon;
  trailing_colon.key_prefix = "uvpp:";
  CHECK_EQ(trailing_colon.Validate().error(), UV_EINVAL);
}

UVPP_TEST(registry, validate_node_info_rejects_bad_shapes) {
  auto good = MakeNode("node-a");
  CHECK_TRUE(static_cast<bool>(registry::ValidateNodeInfo(good)));

  auto no_roles = good;
  no_roles.roles = registry::NodeRole::kNone;
  CHECK_EQ(registry::ValidateNodeInfo(no_roles).error(), UV_EINVAL);

  auto bad_endpoint = good;
  bad_endpoint.public_endpoint = uvpp::Endpoint{};
  CHECK_EQ(registry::ValidateNodeInfo(bad_endpoint).error(), UV_EINVAL);

  auto long_id = good;
  long_id.node_id.assign(registry::kMaxNodeIdLength + 1, 'x');
  CHECK_EQ(registry::ValidateNodeInfo(long_id).error(), UV_ENAMETOOLONG);

  // 分隔符与控制字符会破坏行式编码，必须在入口拦住。
  auto with_equals = good;
  with_equals.zone = "z=1";
  CHECK_EQ(registry::ValidateNodeInfo(with_equals).error(), UV_EINVAL);

  auto offline = good;
  offline.status = registry::NodeStatus::kOffline;
  CHECK_EQ(registry::ValidateNodeInfo(offline).error(), UV_EINVAL);

  auto over_capacity = good;
  over_capacity.load.current_connections = 1001;
  over_capacity.load.max_connections = 1000;
  CHECK_EQ(registry::ValidateNodeInfo(over_capacity).error(), UV_EINVAL);
}

UVPP_TEST(registry, record_codec_roundtrip) {
  registry::NodeRecord record;
  record.info = MakeNode("node-codec", registry::NodeRole::kSignaling | registry::NodeRole::kHeat);
  record.info.load.current_connections = 42;
  record.info.started_at_unix_ms = 1000;
  record.info.updated_at_unix_ms = 2000;
  record.lease_epoch = 7;
  record.lease_expire_unix_ms = 3000;

  const auto text = registry::EncodeRecord(record);
  auto decoded = registry::DecodeRecord(text);
  CHECK_TRUE(static_cast<bool>(decoded));
  if (decoded) {
    CHECK_EQ(decoded.value().info.node_id, record.info.node_id);
    CHECK_EQ(static_cast<std::uint32_t>(decoded.value().info.roles),
             static_cast<std::uint32_t>(record.info.roles));
    CHECK_EQ(decoded.value().info.public_endpoint.ToString(), record.info.public_endpoint.ToString());
    CHECK_EQ(decoded.value().info.load.current_connections, 42u);
    CHECK_EQ(decoded.value().lease_epoch, 7u);
    CHECK_EQ(decoded.value().lease_expire_unix_ms, 3000u);
  }

  // 缺必填字段、未知字段、坏数字都要整条拒。
  CHECK_EQ(registry::DecodeRecord("v=1\nid=x\n").error(), UV_EINVAL);
  CHECK_EQ(registry::DecodeRecord(text + "future=1\n").error(), UV_EINVAL);
  auto bad_number = text;
  bad_number.replace(bad_number.find("epoch=7"), 7, "epoch=x");
  CHECK_EQ(registry::DecodeRecord(bad_number).error(), UV_EINVAL);
}

UVPP_TEST(registry, plan_put_and_erase_shapes) {
  registry::RegistryOptions options;
  registry::NodeRecord record;
  record.info = MakeNode("node-plan", registry::NodeRole::kSignaling | registry::NodeRole::kResource);
  record.lease_epoch = 3;
  record.lease_expire_unix_ms = 9000;

  const auto put = registry::PlanPut(record, 6000ms, options);
  CHECK_EQ(put.size(), std::size_t{5});  // HSET + EXPIRE + SADD nodes + 2 × SADD role
  CHECK_EQ(put[0].argv[0], std::string("HSET"));
  CHECK_EQ(put[0].argv[1], std::string("uvpp:registry:node:node-plan"));
  // 值的形状按构型分流：统一 protobuf 开时单写 `v2`（P6），否则按 `k=v` 成对全量写。
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  CHECK_EQ(put[0].argv.size(), std::size_t{4});  // HSET key v2 <bytes>
  CHECK_EQ(put[0].argv[2], std::string("v2"));
  CHECK_TRUE(!put[0].argv[3].empty());
#else
  // HSET 必须全量写：field/value 成对，且带 epoch/exp。
  CHECK_EQ((put[0].argv.size() - 2) % 2, std::size_t{0});
  bool saw_epoch = false;
  bool saw_exp = false;
  for (std::size_t i = 2; i + 1 < put[0].argv.size(); i += 2) {
    if (put[0].argv[i] == "epoch") saw_epoch = put[0].argv[i + 1] == "3";
    if (put[0].argv[i] == "exp") saw_exp = put[0].argv[i + 1] == "9000";
  }
  CHECK_TRUE(saw_epoch);
  CHECK_TRUE(saw_exp);
#endif
  CHECK_EQ(put[1].argv[0], std::string("EXPIRE"));
  CHECK_EQ(put[1].argv[2], std::string("7"));  // 6 s 向上取整 + 1 s 余量
  CHECK_EQ(put[2].argv[0], std::string("SADD"));
  CHECK_EQ(put[2].argv[1], std::string("uvpp:registry:nodes"));

  const auto erase = registry::PlanErase(record, options);
  CHECK_EQ(erase[0].argv[0], std::string("DEL"));
  CHECK_EQ(erase[1].argv[0], std::string("SREM"));
  CHECK_EQ(erase[1].argv[1], std::string("uvpp:registry:nodes"));
}

// ---------------------------------------------------------------------------
// 语义层
// ---------------------------------------------------------------------------

UVPP_TEST(registry, register_get_and_list_by_role) {
  int error = 0;
  auto loop = Loop::Create(&error);
  CHECK_EQ(error, 0);
  auto created = registry::CreateInMemoryRegistry();
  CHECK_TRUE(static_cast<bool>(created));
  auto reg = created.value();

  auto epoch = Drive(loop.get(), reg->Register(MakeNode("n1", registry::NodeRole::kSignaling)));
  CHECK_TRUE(static_cast<bool>(epoch));
  CHECK_EQ(epoch.value(), 1u);

  auto got = Drive(loop.get(), reg->Get("n1"));
  CHECK_TRUE(static_cast<bool>(got));
  CHECK_TRUE(got.value().has_value());
  if (got.value().has_value()) {
    CHECK_EQ(got.value()->node_id, std::string("n1"));
    CHECK_EQ(got.value()->status, registry::NodeStatus::kReady);
    CHECK_TRUE(got.value()->started_at_unix_ms > 0);
  }

  auto by_role = Drive(loop.get(), reg->ListByRole(registry::NodeRole::kSignaling));
  CHECK_TRUE(static_cast<bool>(by_role));
  CHECK_EQ(by_role.value().size(), std::size_t{1});
  auto other_role = Drive(loop.get(), reg->ListByRole(registry::NodeRole::kHeat));
  CHECK_TRUE(static_cast<bool>(other_role));
  CHECK_TRUE(other_role.value().empty());

  auto all = Drive(loop.get(), reg->List());
  CHECK_TRUE(static_cast<bool>(all));
  CHECK_EQ(all.value().size(), std::size_t{1});

  auto missing = Drive(loop.get(), reg->Get("nope"));
  CHECK_TRUE(static_cast<bool>(missing));
  CHECK_TRUE(!missing.value().has_value());
}

UVPP_TEST(registry, reregister_bumps_epoch_and_prunes_roles) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  auto first = Drive(loop.get(),
                     reg->Register(MakeNode("n1", registry::NodeRole::kSignaling | registry::NodeRole::kHeat)));
  CHECK_EQ(first.value(), 1u);

  // 角色变少：heat 集合必须被清掉，否则 ListByRole(kHeat) 会返回一个不干这活的节点。
  auto second = Drive(loop.get(), reg->Register(MakeNode("n1", registry::NodeRole::kSignaling)));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_EQ(second.value(), 2u);

  auto heat = Drive(loop.get(), reg->ListByRole(registry::NodeRole::kHeat));
  CHECK_TRUE(heat.value().empty());

  // 旧 epoch 立刻失效。
  CHECK_EQ(Drive(loop.get(), reg->Heartbeat("n1", first.value(), registry::NodeLoad{})).error(),
           UV_EPERM);
}

UVPP_TEST(registry, heartbeat_requires_matching_epoch) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  auto epoch = Drive(loop.get(), reg->Register(MakeNode("n1")));
  registry::NodeLoad load;
  load.current_connections = 12;
  load.max_connections = 1000;
  CHECK_TRUE(DriveOk(loop.get(), reg->Heartbeat("n1", epoch.value(), load)));

  auto got = Drive(loop.get(), reg->Get("n1"));
  CHECK_TRUE(got.value().has_value());
  CHECK_EQ(got.value()->load.current_connections, 12u);

  CHECK_EQ(Drive(loop.get(), reg->Heartbeat("n1", epoch.value() + 1, load)).error(), UV_EPERM);
  CHECK_EQ(Drive(loop.get(), reg->Heartbeat("ghost", epoch.value(), load)).error(), UV_ENOENT);
  CHECK_EQ(reg->Stats().heartbeat_failures, 2u);
}

UVPP_TEST(registry, deregister_clears_indexes_and_checks_epoch) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  auto epoch = Drive(loop.get(),
                     reg->Register(MakeNode("n1", registry::NodeRole::kSignaling | registry::NodeRole::kConfig)));
  CHECK_EQ(Drive(loop.get(), reg->Deregister("n1", epoch.value() + 1)).error(), UV_EPERM);
  CHECK_TRUE(DriveOk(loop.get(), reg->Deregister("n1", epoch.value())));

  CHECK_TRUE(!Drive(loop.get(), reg->Get("n1")).value().has_value());
  CHECK_TRUE(Drive(loop.get(), reg->ListByRole(registry::NodeRole::kSignaling)).value().empty());
  CHECK_TRUE(Drive(loop.get(), reg->ListByRole(registry::NodeRole::kConfig)).value().empty());
  CHECK_TRUE(Drive(loop.get(), reg->List()).value().empty());
  CHECK_EQ(reg->Stats().deregistered_total, 1u);

  // 已经不存在：幂等语义交给调用方，这里如实报 ENOENT。
  CHECK_EQ(Drive(loop.get(), reg->Deregister("n1", epoch.value())).error(), UV_ENOENT);
}

UVPP_TEST(registry, expiry_is_read_time_behaviour) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  registry::LeaseOptions short_lease;
  short_lease.ttl = 400ms;
  short_lease.heartbeat_interval = 100ms;
  auto epoch = Drive(loop.get(), reg->Register(MakeNode("short"), short_lease));
  CHECK_TRUE(static_cast<bool>(epoch));

  std::this_thread::sleep_for(600ms);

  // 清扫没跑，但读已经看不到它——否则"清扫循环一停，死节点就重新变活"。
  CHECK_TRUE(!Drive(loop.get(), reg->Get("short")).value().has_value());
  CHECK_TRUE(Drive(loop.get(), reg->List()).value().empty());
  CHECK_EQ(Drive(loop.get(), reg->Heartbeat("short", epoch.value(), registry::NodeLoad{})).error(),
           UV_ENOENT);
}

UVPP_TEST(registry, maintenance_emits_expired_once) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  std::vector<registry::RegistryEventType> seen;
  auto sub = reg->Subscribe([&seen](const registry::RegistryEvent& event) { seen.push_back(event.type); });
  CHECK_TRUE(static_cast<bool>(sub));
  seen.clear();

  registry::LeaseOptions short_lease;
  short_lease.ttl = 300ms;
  short_lease.heartbeat_interval = 100ms;
  CHECK_TRUE(static_cast<bool>(Drive(loop.get(), reg->Register(MakeNode("dying"), short_lease))));
  seen.clear();

  std::this_thread::sleep_for(450ms);
  auto cleaned = Drive(loop.get(), reg->RunMaintenance());
  CHECK_TRUE(static_cast<bool>(cleaned));
  CHECK_EQ(cleaned.value(), std::size_t{1});
  CHECK_EQ(seen.size(), std::size_t{1});
  CHECK_EQ(static_cast<int>(seen.front()), static_cast<int>(registry::RegistryEventType::kExpired));

  // 第二次维护无事可做（集合里的残留已被清掉）。
  auto again = Drive(loop.get(), reg->RunMaintenance());
  CHECK_TRUE(static_cast<bool>(again));
  CHECK_EQ(again.value(), std::size_t{0});
  CHECK_EQ(reg->Stats().expired_total, 1u);
}

UVPP_TEST(registry, unsubscribe_from_callback_does_not_self_deadlock) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  std::vector<std::string> events;
  auto sub_id = std::make_shared<registry::SubscriptionId>(0);
  auto sub = reg->Subscribe([&events, reg, sub_id](const registry::RegistryEvent& event) {
    events.push_back(std::string(registry::EventTypeName(event.type)));
    // 回调里 `Unsubscribe` 会去拿同一把互斥量：如果分发是在持锁状态下做的，
    // 这一句就是自锁，用例会以超时失败。这是"锁外分发"的可执行证明。
    if (*sub_id != 0) reg->Unsubscribe(*sub_id);
    *sub_id = 0;
  });
  CHECK_TRUE(static_cast<bool>(sub));
  *sub_id = sub.value();

  auto epoch = Drive(loop.get(), reg->Register(MakeNode("ev")));
  CHECK_TRUE(static_cast<bool>(epoch));
  CHECK_EQ(events.size(), std::size_t{1});
  CHECK_EQ(events[0], std::string("registered"));

  // 订阅已在回调里被自己取消：后续事件一条都不该再来。
  CHECK_EQ(events.size(), std::size_t{1});
  CHECK_TRUE(!reg->Unsubscribe(sub.value()));
  CHECK_TRUE(static_cast<bool>(Drive(loop.get(), reg->Register(MakeNode("ev2")))));
  CHECK_EQ(events.size(), std::size_t{1});  // 取消订阅后不再增长
}

UVPP_TEST(registry, event_sequence_registered_draining_deregistered) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  std::vector<registry::RegistryEventType> kinds;
  auto sub = reg->Subscribe(
      [&kinds](const registry::RegistryEvent& event) { kinds.push_back(event.type); });
  CHECK_TRUE(static_cast<bool>(sub));

  auto epoch = Drive(loop.get(), reg->Register(MakeNode("seq")));
  CHECK_TRUE(static_cast<bool>(epoch));
  CHECK_TRUE(
      DriveOk(loop.get(), reg->UpdateStatus("seq", epoch.value(), registry::NodeStatus::kDraining)));
  CHECK_TRUE(DriveOk(loop.get(), reg->Deregister("seq", epoch.value())));

  CHECK_EQ(kinds.size(), std::size_t{3});
  CHECK_EQ(static_cast<int>(kinds[0]), static_cast<int>(registry::RegistryEventType::kRegistered));
  CHECK_EQ(static_cast<int>(kinds[1]), static_cast<int>(registry::RegistryEventType::kDraining));
  CHECK_EQ(static_cast<int>(kinds[2]), static_cast<int>(registry::RegistryEventType::kDeregistered));

  // 事件序号在单进程内单调——跨进程顺序由回查与全量对账提供，不靠它。
  CHECK_EQ(reg->Stats().events_total, 3u);
}

UVPP_TEST(registry, node_provider_filters_by_role) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();
  auto provider = registry::RegistryNodeProvider::Create(reg);
  CHECK_TRUE(provider != nullptr);

  std::vector<std::string> watched;
  auto sub = provider->Watch([&watched](const registry::RegistryEvent& event) {
    watched.push_back(event.node.node_id);
  }, registry::NodeRole::kSignaling);
  CHECK_TRUE(static_cast<bool>(sub));

  // kHeat 的节点不该进信令的观察窗口。
  CHECK_TRUE(static_cast<bool>(Drive(loop.get(), reg->Register(MakeNode("heat-1", registry::NodeRole::kHeat)))));
  CHECK_TRUE(static_cast<bool>(Drive(loop.get(), reg->Register(MakeNode("sig-1", registry::NodeRole::kSignaling)))));
  CHECK_EQ(watched.size(), std::size_t{1});
  CHECK_EQ(watched.front(), std::string("sig-1"));

  auto sigs = Drive(loop.get(), provider->FindByRole(registry::NodeRole::kSignaling));
  CHECK_TRUE(static_cast<bool>(sigs));
  CHECK_EQ(sigs.value().size(), std::size_t{1});

  CHECK_TRUE(static_cast<bool>(provider->Unwatch(sub.value())));
  CHECK_TRUE(!provider->Unwatch(sub.value()));
}

UVPP_TEST(registry, lease_manager_registers_drains_and_deregisters) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  registry::LeaseOptions lease;
  lease.ttl = 600ms;
  lease.heartbeat_interval = 100ms;
  std::uint32_t connections = 0;
  auto created = registry::LeaseManager::Create(
      reg, MakeNode("lm"), lease, [&connections]() {
        registry::NodeLoad load;
        load.current_connections = ++connections;
        load.max_connections = 100;
        return load;
      });
  CHECK_TRUE(static_cast<bool>(created));
  auto manager = created.value();

  CHECK_TRUE(DriveOk(loop.get(), manager->RegisterOnce()));
  CHECK_EQ(manager->epoch(), 1u);
  CHECK_TRUE(DriveOk(loop.get(), manager->RegisterOnce()));  // 已注册 → 退化为心跳

  auto got = Drive(loop.get(), reg->Get("lm"));
  CHECK_TRUE(got.value().has_value());
  CHECK_EQ(got.value()->load.current_connections, 1u);  // 心跳没换 epoch，负载来自 provider
  CHECK_EQ(got.value()->load.max_connections, 100u);

  CHECK_TRUE(DriveOk(loop.get(), manager->BeginDraining()));
  auto draining = Drive(loop.get(), reg->Get("lm"));
  CHECK_TRUE(draining.value().has_value());
  CHECK_EQ(draining.value()->status, registry::NodeStatus::kDraining);

  CHECK_TRUE(DriveOk(loop.get(), manager->Deregister()));
  CHECK_EQ(manager->epoch(), 0u);
  CHECK_TRUE(!Drive(loop.get(), reg->Get("lm")).value().has_value());
}

UVPP_TEST(registry, lease_manager_run_heartbeats_until_cancelled) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto reg = registry::CreateInMemoryRegistry().value();

  registry::LeaseOptions lease;
  lease.ttl = 400ms;
  lease.heartbeat_interval = 50ms;
  auto manager = registry::LeaseManager::Create(reg, MakeNode("beating"), lease).value();

  uvpp::CancelSource cancel(loop.get());
  auto running = Drive(loop.get(), manager->Run(cancel.Token()), 2000ms);
  // Run 是直到取消才返回的循环：`Drive` 的预算到了就返回 ETIMEDOUT，说明循环在跑。
  CHECK_EQ(running.error(), UV_ETIMEDOUT);
  CHECK_TRUE(manager->stats().heartbeats >= 2);
  cancel.Cancel();
  CHECK_TRUE(reg->Stats().registered_total >= 1u);
}

// ---------------------------------------------------------------------------
// Redis 介质层（仅 UVPP_REDIS=ON）
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

namespace {

/// 最小 Redis 假件：只实现注册中心用到的 8 条命令，并把命令原样记下来。
/// 目的不是"模拟 Redis"，而是锁住"我们发出去的到底是什么"。
class FakeRedis final : public registry::RedisCommandExecutor {
 public:
  uvpp::Task<Result<uvpp::store::redis::Reply>> Execute(
      const uvpp::store::redis::Command& command) override {
    std::vector<std::string> argv;
    for (std::size_t i = 0; i < command.argc(); ++i) argv.emplace_back(command.Arg(i));
    commands.push_back(argv);

        if (argv.empty()) co_return uvpp::Error(UV_EINVAL);
    const auto& name = argv[0];

    if (name == "HSET" && argv.size() >= 4) {
      auto& hash = hashes[argv[1]];
      for (std::size_t i = 2; i + 1 < argv.size(); i += 2) hash[argv[i]] = argv[i + 1];
      co_return uvpp::store::redis::Reply::Integer(1);
    }
    if (name == "HGETALL" && argv.size() == 2) {
      const auto it = hashes.find(argv[1]);
      if (it == hashes.end()) co_return uvpp::store::redis::Reply::Array(std::vector<uvpp::store::redis::Reply>{});
      std::vector<uvpp::store::redis::Reply> items;
      for (const auto& [field, value] : it->second) {
        items.push_back(uvpp::store::redis::Reply::Bulk(field));
        items.push_back(uvpp::store::redis::Reply::Bulk(value));
      }
      co_return uvpp::store::redis::Reply::Array(std::move(items));
    }
    if (name == "DEL" && argv.size() == 2) {
      co_return uvpp::store::redis::Reply::Integer(static_cast<std::int64_t>(hashes.erase(argv[1])));
    }
    if (name == "EXPIRE" && argv.size() == 3) {
      expires[argv[1]] = std::stoll(argv[2]);
      co_return uvpp::store::redis::Reply::Integer(1);
    }
    if (name == "SADD" && argv.size() == 3) {
      auto& set = sets[argv[1]];
      set.insert(argv[2]);
      co_return uvpp::store::redis::Reply::Integer(1);
    }
    if (name == "SREM" && argv.size() == 3) {
      auto& set = sets[argv[1]];
      co_return uvpp::store::redis::Reply::Integer(static_cast<std::int64_t>(set.erase(argv[2])));
    }
    if (name == "SMEMBERS" && argv.size() == 2) {
      std::vector<uvpp::store::redis::Reply> items;
      const auto it = sets.find(argv[1]);
      if (it != sets.end()) {
        for (const auto& member : it->second) items.push_back(uvpp::store::redis::Reply::Bulk(member));
      }
      co_return uvpp::store::redis::Reply::Array(std::move(items));
    }
    if (name == "PUBLISH") {
      published.push_back({argv[1], argv.size() > 2 ? argv[2] : std::string()});
      co_return uvpp::store::redis::Reply::Integer(1);
    }
    co_return uvpp::store::redis::Reply::Error("unsupported");
  }

  std::vector<std::vector<std::string>> commands;
  std::map<std::string, std::map<std::string, std::string>> hashes;
  std::map<std::string, std::set<std::string>> sets;
  std::map<std::string, std::int64_t> expires;
  std::vector<std::pair<std::string, std::string>> published;
};

}  // namespace

UVPP_TEST(registry, redis_store_commands_and_roundtrip) {
  int error = 0;
  auto loop = Loop::Create(&error);
  auto fake = std::make_shared<FakeRedis>();
  auto created = registry::CreateRedisRegistryWithExecutor(fake);
  CHECK_TRUE(static_cast<bool>(created));
  auto reg = created.value();

  auto epoch = Drive(loop.get(), reg->Register(MakeNode("redis-1", registry::NodeRole::kSignaling)));
  CHECK_TRUE(static_cast<bool>(epoch));

  // 键形状：节点 hash、nodes 集合、角色集合、事件通道。
  bool saw_hash = false;
  bool saw_nodes = false;
  bool saw_role = false;
  bool saw_publish = false;
  std::int64_t ttl_seconds = 0;
  for (const auto& argv : fake->commands) {
    if (argv[0] == "HSET" && argv[1] == "uvpp:registry:node:redis-1") saw_hash = true;
    if (argv[0] == "SADD" && argv[1] == "uvpp:registry:nodes") saw_nodes = true;
    if (argv[0] == "SADD" && argv[1] == "uvpp:registry:role:signaling") saw_role = true;
    if (argv[0] == "EXPIRE" && argv[1] == "uvpp:registry:node:redis-1") {
      ttl_seconds = std::stoll(argv[2]);
    }
    if (argv[0] == "PUBLISH" && argv[1] == "uvpp:registry:events") saw_publish = true;
  }
  CHECK_TRUE(saw_hash);
  CHECK_TRUE(saw_nodes);
  CHECK_TRUE(saw_role);
  CHECK_TRUE(saw_publish);
  CHECK_TRUE(ttl_seconds >= 15);  // 默认 15 s TTL + 1 s 余量

  // 读路径：HGETALL 应答必须能被同一个解码器拼回来。
  auto got = Drive(loop.get(), reg->Get("redis-1"));
  CHECK_TRUE(static_cast<bool>(got));
  CHECK_TRUE(got.value().has_value());
  if (got.value().has_value()) CHECK_EQ(got.value()->node_id, std::string("redis-1"));

  auto by_role = Drive(loop.get(), reg->ListByRole(registry::NodeRole::kSignaling));
  CHECK_TRUE(static_cast<bool>(by_role));
  CHECK_EQ(by_role.value().size(), std::size_t{1});

  CHECK_TRUE(DriveOk(loop.get(), reg->Deregister("redis-1", epoch.value())));
  CHECK_TRUE(fake->hashes.empty());
  CHECK_TRUE(fake->sets["uvpp:registry:nodes"].empty());
  CHECK_TRUE(fake->sets["uvpp:registry:role:signaling"].empty());

  // 事件摘要必须是紧凑 JSON，带 id 与序号——跨进程排障全靠它。
  CHECK_TRUE(!fake->published.empty());
  if (!fake->published.empty()) {
    const auto& payload = fake->published.front().second;
    CHECK_TRUE(payload.find("\"node\":\"redis-1\"") != std::string::npos);
    CHECK_TRUE(payload.find("\"seq\":") != std::string::npos);
  }
}

#endif  // UVPP_HAS_REDIS
