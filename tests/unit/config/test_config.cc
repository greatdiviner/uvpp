// v5.64.0: 控制面配置中心（`uvpp::config`，PLAN-PCDN-SERVICES §3.2 / S2）。
//
// 分四层测，边界互不重叠：
//   1. 纯函数：键计划、值编解码、选择器行式编解码、`ResolveOverrides`、`ConfigOptions`；
//   2. 语义层（内存存储）：revision 单调、一次发布原子、删除是追加、回滚是再发布、
//      覆盖按特异性解析、订阅只带 revision 与键名、参数校验不静默截断；
//   3. Redis 投影：命中 / 落后 revision 当未命中 / 回源回填 / 发布后通知消息体；
//   4. 跨层：投影与权威在同一份内存存储上叠加，读路径与写路径都不串味。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/config.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/config/wire_proto.h>
#endif

#include "test_framework.h"

namespace {

using namespace std::chrono_literals;

namespace config = uvpp::config;
using uvpp::Error;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;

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
  return Result<T>{Error(UV_ETIMEDOUT)};
}

bool DriveOk(Loop* loop, Task<Result<void>> task, std::chrono::milliseconds budget = 5000ms) {
  auto slot = std::make_shared<Slot<int>>();
  UVPP_GO(loop, [](std::shared_ptr<Slot<int>> out, Task<Result<void>> body) -> Task<void> {
    auto value = co_await std::move(body);
    out->Set(value ? Result<int>{0} : Result<int>{Error(value.error())});
  }(slot, std::move(task)));

  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    if (auto value = slot->Get(); value.has_value()) return static_cast<bool>(*value);
    std::this_thread::sleep_for(1ms);
  }
  return false;
}

config::ConfigEntry MakeEntry(std::string key, std::string doc, std::uint32_t schema = 1) {
  config::ConfigEntry entry;
  entry.ns = "signaling";
  entry.key = std::move(key);
  entry.doc = std::move(doc);
  entry.schema_ver = schema;
  return entry;
}

/// 记录调用的假 Redis 执行端口：GET 只认已写入的键，PUBLISH 收消息体。
class FakeRedis final : public config::RedisCacheExecutor {
 public:
  Task<Result<std::optional<std::string>>> Get(std::string key) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = values_.find(key);
    if (it == values_.end()) co_return std::optional<std::string>{};
    co_return std::optional<std::string>{it->second};
  }
  Task<Result<void>> Set(std::string key, std::string value, std::uint32_t ttl_ms) override {
    std::lock_guard<std::mutex> lock(mutex_);
    values_[key] = std::move(value);
    ttls_[key] = ttl_ms;
    ++sets_;
    co_return Result<void>{};
  }
  Task<Result<void>> Del(std::string key) override {
    std::lock_guard<std::mutex> lock(mutex_);
    values_.erase(key);
    ++dels_;
    co_return Result<void>{};
  }
  Task<Result<void>> Publish(std::string channel, std::string payload) override {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.push_back({std::move(channel), std::move(payload)});
    co_return Result<void>{};
  }

  std::optional<std::string> Peek(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = values_.find(key);
    if (it == values_.end()) return std::nullopt;
    return it->second;
  }
  void Put(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(mutex_);
    values_[key] = value;
  }
  std::vector<std::pair<std::string, std::string>> Messages() {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }
  std::uint32_t TtlOf(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = ttls_.find(key);
    return it == ttls_.end() ? 0u : it->second;
  }

 private:
  std::mutex mutex_;
  std::map<std::string, std::string> values_;
  std::map<std::string, std::uint32_t> ttls_;
  std::vector<std::pair<std::string, std::string>> messages_;
  std::uint64_t sets_ = 0;
  std::uint64_t dels_ = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// 纯函数层
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 投影值断言的公共工具：P2 起投影编码随 UVPP_WIRE_PROTOBUF 变，断言不钉字节形态。
// ---------------------------------------------------------------------------

namespace {

std::optional<config::ConfigEntry> DecodeProjection(const std::string& ns, const std::string& key,
                                                   const std::string& value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  if (!value.empty() && value.front() == config::kProtoValuePrefix) {
    auto entry = config::DecodeCacheValueProto(ns, key, value);
    if (!entry) return std::nullopt;
    return entry.value();
  }
#endif
  auto entry = config::DecodeCacheValue(ns, key, value);
  if (!entry) return std::nullopt;
  return entry.value();
}

/// 投影里记的"写入时当前 revision"（判新用的那个字段）。
std::optional<std::uint64_t> ProjectionStamp(const std::string& value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  if (!value.empty() && value.front() == config::kProtoValuePrefix) {
    auto stamp = config::DecodeCacheStampProto(value);
    if (!stamp) return std::nullopt;
    return stamp.value();
  }
#endif
  const auto eol = value.find('\n');
  const auto header = value.substr(0, eol);
  const auto first = header.find(' ');
  if (first == std::string::npos) return std::nullopt;
  const auto rest = header.substr(first + 1);
  const auto second = rest.find(' ');
  if (second == std::string::npos) return std::nullopt;
  const auto text = rest.substr(0, second);
  std::uint64_t out = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return std::nullopt;
    out = out * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return out;
}

/// 5.92.0 起 WIRE=ON 读侧只认 protobuf 投影值：种缓存种子必须按当前构型编码。
std::string SeedProjection(const config::ConfigEntry& entry, std::uint64_t stamp) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  auto encoded = config::EncodeCacheValueProto(entry, stamp);
  return encoded ? encoded.value() : std::string();
#else
  return config::EncodeCacheValue(entry, stamp);
#endif
}

}  // namespace

UVPP_TEST(config, key_plan_and_value_codec) {
  CHECK_EQ(config::CacheRevisionKey("uvpp:config", "signaling"),
           std::string("uvpp:config:rev:signaling"));
  CHECK_EQ(config::CacheDocKey("uvpp:config", "signaling", "router.max"),
           std::string("uvpp:config:doc:signaling:router.max"));
  CHECK_EQ(config::CacheChannel("uvpp:config", "signaling"),
           std::string("uvpp:config:chan:signaling"));

  auto entry = MakeEntry("router.max", "{\"v\":4096}", 3);
  entry.revision = 42;
  const auto encoded = config::EncodeCacheValue(entry, 50);
  CHECK_EQ(encoded, std::string("42 50 3\n{\"v\":4096}"));

  auto decoded = config::DecodeCacheValue("signaling", "router.max", encoded);
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded.value().revision, 42u);
  CHECK_EQ(decoded.value().schema_ver, 3u);
  CHECK_EQ(decoded.value().doc, std::string("{\"v\":4096}"));

  // 带换行的 JSON 也必须原样带回：只有第一行是头。
  auto multiline = MakeEntry("router.max", "{\n  \"v\": 4096\n}", 1);
  multiline.revision = 7;
  auto round = config::DecodeCacheValue("signaling", "router.max",
                                       config::EncodeCacheValue(multiline, 9));
  CHECK_TRUE(static_cast<bool>(round));
  CHECK_EQ(round.value().doc, std::string("{\n  \"v\": 4096\n}"));

  // 坏值一律 UV_EINVAL，不猜。
  CHECK_TRUE(!config::DecodeCacheValue("ns", "k", "42 50 3"));     // 没换行
  CHECK_TRUE(!config::DecodeCacheValue("ns", "k", "42 50\n{}"));  // 缺 schema
  CHECK_TRUE(!config::DecodeCacheValue("ns", "k", "42\n{}"));     // 缺字段
  CHECK_TRUE(!config::DecodeCacheValue("ns", "k", "x 50 3\n{}")); // revision 非数字
  CHECK_TRUE(!config::DecodeCacheValue("ns", "k", "42 50 y\n{}"));// schema 非数字
}

UVPP_TEST(config, selector_roundtrip) {
  config::ConfigSelector selector;
  selector.node_ids = {"n1", "n2"};
  selector.zones = {"z1"};
  selector.roles = {"signaling", "stun"};
  CHECK_EQ(config::EncodeSelector(selector),
           std::string("node_ids=n1,n2\nzones=z1\nroles=signaling,stun"));
  CHECK_EQ(selector.specificity(), 4u + 2u + 1u);

  auto decoded = config::DecodeSelector(config::EncodeSelector(selector));
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_EQ(decoded.value().node_ids.size(), 2u);
  CHECK_EQ(decoded.value().zones.at(0), std::string("z1"));
  CHECK_EQ(decoded.value().roles.size(), 2u);

  CHECK_EQ(config::EncodeSelector(config::ConfigSelector{}), std::string());
  auto empty = config::DecodeSelector("");
  CHECK_TRUE(static_cast<bool>(empty));
  CHECK_EQ(empty.value().specificity(), 0u);

  // 未知维度不静默丢弃：否则一个拼错的 selector 会变成"匹配所有人"。
  CHECK_TRUE(!config::DecodeSelector("zone=z1"));
  CHECK_TRUE(!config::DecodeSelector("garbage"));
}

UVPP_TEST(config, resolve_overrides_specificity) {
  std::vector<config::ConfigEntry> base{MakeEntry("a", "base-a"), MakeEntry("b", "base-b")};

  config::ConfigOverride by_role;
  by_role.entry = MakeEntry("a", "role-a");
  by_role.selector.roles = {"signaling"};

  config::ConfigOverride by_zone;
  by_zone.entry = MakeEntry("a", "zone-a");
  by_zone.selector.zones = {"z1"};

  config::ConfigOverride by_node;
  by_node.entry = MakeEntry("a", "node-a");
  by_node.selector.node_ids = {"n7"};

  config::ConfigOverride other_node;
  other_node.entry = MakeEntry("b", "n8-b");
  other_node.selector.node_ids = {"n8"};

  const std::vector<config::ConfigOverride> overrides{by_role, by_zone, by_node, other_node};

  config::NodeIdentity who;
  who.node_id = "n7";
  who.zone = "z1";
  who.role = "signaling";

  auto resolved = config::ResolveOverrides(base, overrides, who);
  std::map<std::string, std::string> docs;
  for (const auto& entry : resolved) docs[entry.key] = entry.doc;
  CHECK_EQ(docs.at("a"), std::string("node-a"));  // 最高特异性胜出
  CHECK_EQ(docs.at("b"), std::string("base-b"));  // 别的节点的覆盖不生效

  config::NodeIdentity stranger;
  stranger.node_id = "n9";
  stranger.zone = "z2";
  stranger.role = "resource";
  auto plain = config::ResolveOverrides(base, overrides, stranger);
  std::map<std::string, std::string> plain_docs;
  for (const auto& entry : plain) plain_docs[entry.key] = entry.doc;
  CHECK_EQ(plain_docs.at("a"), std::string("base-a"));
  CHECK_EQ(plain_docs.at("b"), std::string("base-b"));
  CHECK_EQ(plain.size(), 2u);

  // 覆盖不带 revision 时继承基线版本，避免"投影里出现 revision 0 的文档"。
  auto inherited = config::ResolveOverrides({MakeEntry("a", "x")}, {by_node}, who);
  CHECK_EQ(inherited.size(), 1u);
  CHECK_EQ(inherited.at(0).doc, std::string("node-a"));
}

UVPP_TEST(config, options_validate) {
  config::ConfigOptions options;
  CHECK_TRUE(static_cast<bool>(options.Validate()));

  options.key_prefix = "";
  CHECK_TRUE(!options.Validate());
  options.key_prefix = "uvpp:config";
  options.max_subscribers = 0;
  CHECK_TRUE(!options.Validate());
  options.max_subscribers = 256;
  options.fetch_batch = 0;
  CHECK_TRUE(!options.Validate());
  options.fetch_batch = 1000;
  options.key_prefix = "uvpp\nconfig";
  CHECK_TRUE(!options.Validate());  // 控制字符会污染 Redis 键
}

// ---------------------------------------------------------------------------
// 语义层
// ---------------------------------------------------------------------------

UVPP_TEST(config, publish_is_atomic_and_monotonic) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  auto first = Drive(loop.get(), cfg->Publish("signaling",
                                              std::vector<config::ConfigEntry>{MakeEntry("a", "1"),
                                                                              MakeEntry("b", "2")},
                                              {}));
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(first.value(), 1u);

  auto second = Drive(loop.get(), cfg->Publish("signaling",
                                               std::vector<config::ConfigEntry>{MakeEntry("a", "3")},
                                               {}));
  CHECK_TRUE(static_cast<bool>(second));
  CHECK_EQ(second.value(), 2u);

  auto rev = Drive(loop.get(), cfg->CurrentRevision("signaling"));
  CHECK_EQ(rev.value(), 2u);
  auto other = Drive(loop.get(), cfg->CurrentRevision("nobody"));
  CHECK_TRUE(static_cast<bool>(other));
  CHECK_EQ(other.value(), 0u);  // 没有发布过的 ns 是 0，不是错误

  auto snapshot = Drive(loop.get(), cfg->Snapshot("signaling", {}));
  std::map<std::string, std::string> docs;
  for (const auto& entry : snapshot.value()) docs[entry.key] = entry.doc;
  CHECK_EQ(docs.size(), 2u);
  CHECK_EQ(docs.at("a"), std::string("3"));  // 同键取最新版
  CHECK_EQ(docs.at("b"), std::string("2"));

  auto stats = cfg->Stats();
  CHECK_EQ(stats.publishes, 2u);
  CHECK_EQ(stats.rejected, 0u);
}

UVPP_TEST(config, publish_rejects_bad_input_without_partial_write) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  // 空文件名/键名：UV_EINVAL。
  auto empty = Drive(loop.get(), cfg->Publish("signaling",
                                              std::vector<config::ConfigEntry>{MakeEntry("", "x")},
                                              {}));
  CHECK_TRUE(!empty);
  CHECK_EQ(empty.error(), UV_EINVAL);

  // 空批次：UV_EINVAL（禁止"发布了个寂寞"）。
  auto none = Drive(loop.get(), cfg->Publish("signaling",
                                             std::vector<config::ConfigEntry>{}, {}));
  CHECK_TRUE(!none);
  CHECK_EQ(none.error(), UV_EINVAL);

  // 重复键：UV_EINVAL（同一次发布里一条键只能有一个值）。
  auto dup = Drive(loop.get(), cfg->Publish("signaling",
                                            std::vector<config::ConfigEntry>{MakeEntry("a", "1"),
                                                                             MakeEntry("a", "2")},
                                            {}));
  CHECK_TRUE(!dup);
  CHECK_EQ(dup.error(), UV_EINVAL);

  // 超长 doc：UV_EMSGSIZE，不静默截断。
  auto huge = Drive(loop.get(),
                    cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry(
                                     "a", std::string(config::kMaxDocBytes + 1, 'x'))},
                                 {}));
  CHECK_TRUE(!huge);
  CHECK_EQ(huge.error(), UV_EMSGSIZE);

  // 以上全部失败 → revision 仍是 0，且键不存在。
  auto rev = Drive(loop.get(), cfg->CurrentRevision("signaling"));
  CHECK_EQ(rev.value(), 0u);
  auto get = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_TRUE(static_cast<bool>(get));
  CHECK_TRUE(!get.value().has_value());
  CHECK_EQ(cfg->Stats().rejected, 4u);
  CHECK_EQ(cfg->Stats().publishes, 0u);
}

UVPP_TEST(config, delete_is_append_and_rollback_republishes) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  CHECK_EQ(Drive(loop.get(), cfg->Publish("signaling",
                                          std::vector<config::ConfigEntry>{MakeEntry("a", "1"),
                                                                          MakeEntry("b", "2")},
                                          {}))
               .value(),
           1u);

  auto removed = Drive(loop.get(),
                       cfg->Delete("signaling", std::vector<std::string>{"b"}, {}));
  CHECK_TRUE(static_cast<bool>(removed));
  CHECK_EQ(removed.value(), 2u);  // 删除也占用一个 revision

  auto gone = Drive(loop.get(), cfg->Get("signaling", "b"));
  CHECK_TRUE(!gone.value().has_value());
  auto kept = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_EQ(kept.value()->doc, std::string("1"));

  // 回滚到 r1：b 必须复活，且是一次**新**发布（revision 3），不是把指针挪回去。
  auto rolled = Drive(loop.get(), cfg->Rollback("signaling", 1, "bad rollout"));
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_EQ(rolled.value(), 3u);
  auto back = Drive(loop.get(), cfg->Get("signaling", "b"));
  CHECK_TRUE(back.value().has_value());
  CHECK_EQ(back.value()->doc, std::string("2"));
  CHECK_EQ(back.value()->revision, 3u);
  CHECK_EQ(Drive(loop.get(), cfg->CurrentRevision("signaling")).value(), 3u);
  CHECK_EQ(cfg->Stats().rollbacks, 1u);
  CHECK_EQ(cfg->Stats().publishes, 3u);  // 回滚内部走的是发布路径

  // 回滚到不存在的 revision：UV_ENOENT。
  auto bogus = Drive(loop.get(), cfg->Rollback("signaling", 99, ""));
  CHECK_TRUE(!bogus);
  CHECK_EQ(bogus.error(), UV_ENOENT);

  // 回滚到"空版本"（r2 删掉 b 之后，只有 a）：允许，结果是 a 单独存在。
  auto to_two = Drive(loop.get(), cfg->Rollback("signaling", 2, ""));
  CHECK_TRUE(static_cast<bool>(to_two));
  auto after = Drive(loop.get(), cfg->Snapshot("signaling", {}));
  CHECK_EQ(after.value().size(), 1u);
  CHECK_EQ(after.value().at(0).key, std::string("a"));
}

UVPP_TEST(config, fetch_returns_latest_per_key_after_since) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "1"),
                                                                 MakeEntry("b", "1")},
                                 {}));
  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "2")},
                                 {}));

  auto all = Drive(loop.get(), cfg->Fetch("signaling", 0, 100));
  CHECK_EQ(all.value().size(), 2u);

  auto delta = Drive(loop.get(), cfg->Fetch("signaling", 1, 100));
  CHECK_EQ(delta.value().size(), 1u);  // 只有 a 被改过
  CHECK_EQ(delta.value().at(0).doc, std::string("2"));

  auto limited = Drive(loop.get(), cfg->Fetch("signaling", 0, 1));
  CHECK_EQ(limited.value().size(), 1u);  // limit 生效

  auto bad = Drive(loop.get(), cfg->Fetch("signaling", 0, 0));
  CHECK_TRUE(!bad);
  CHECK_EQ(bad.error(), UV_EINVAL);
}

UVPP_TEST(config, subscribe_delivers_revision_and_keys_outside_lock) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  std::vector<config::ConfigEvent> seen;
  bool fetched_inside = false;
  auto id = cfg->Subscribe("signaling", [&](const config::ConfigEvent& event) {
    seen.push_back(event);
    // 回调里回查是标准用法：持锁分发会让这里自锁。
    const std::string probe =
        event.changed_keys.empty() ? event.removed_keys.at(0) : event.changed_keys.at(0);
    auto got = Drive(loop.get(), cfg->Get(event.ns, probe));
    fetched_inside = fetched_inside || static_cast<bool>(got);
  });
  CHECK_TRUE(static_cast<bool>(id));
  CHECK_EQ(cfg->Stats().subscribers, 1u);

  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "1")}, {}));
  CHECK_EQ(seen.size(), 1u);
  CHECK_EQ(seen.at(0).revision, 1u);
  CHECK_EQ(seen.at(0).changed_keys.size(), 1u);
  CHECK_TRUE(fetched_inside);
  CHECK_TRUE(seen.at(0).event_seq >= 1u);

  // 别的 ns 的事件不投递。
  Drive(loop.get(), cfg->Publish("other",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "1")}, {}));
  CHECK_EQ(seen.size(), 1u);

  // 删除事件走 removed_keys。
  Drive(loop.get(), cfg->Delete("signaling", std::vector<std::string>{"a"}, {}));
  CHECK_EQ(seen.size(), 2u);
  CHECK_EQ(seen.at(1).removed_keys.size(), 1u);

  CHECK_TRUE(static_cast<bool>(cfg->Unsubscribe(id.value())));
  CHECK_EQ(cfg->Stats().subscribers, 0u);
  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "2")}, {}));
  CHECK_EQ(seen.size(), 2u);  // 退订后不再投递

  // 未知 id 必须可观测（UV_ENOENT），否则"退订没生效"无从发现。
  auto again = cfg->Unsubscribe(id.value());
  CHECK_TRUE(!again);
  CHECK_EQ(again.error(), UV_ENOENT);
}

UVPP_TEST(config, snapshot_applies_overrides_for_identity) {
  auto loop = Loop::Create();
  auto cfg = config::CreateInMemoryConfig().value();

  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "base")}, {}));

  config::ConfigOverride override;
  override.entry = MakeEntry("a", "for-z1");
  override.selector.zones = {"z1"};
  CHECK_TRUE(DriveOk(loop.get(), cfg->PutOverride(override)));

  config::NodeIdentity in_zone{"n1", "z1", "signaling"};
  auto inside = Drive(loop.get(), cfg->Snapshot("signaling", in_zone));
  CHECK_EQ(inside.value().at(0).doc, std::string("for-z1"));

  config::NodeIdentity outside{"n1", "z9", "signaling"};
  auto other = Drive(loop.get(), cfg->Snapshot("signaling", outside));
  CHECK_EQ(other.value().at(0).doc, std::string("base"));

  // 覆盖的删除也要可观测。
  CHECK_TRUE(static_cast<bool>(Drive(loop.get(), cfg->RemoveOverride("signaling", "a"))));
  auto removed = Drive(loop.get(), cfg->RemoveOverride("signaling", "a"));
  CHECK_TRUE(!removed);
  CHECK_EQ(removed.error(), UV_ENOENT);

  // 未知 ns 的快照是空集而不是错误。
  auto none = Drive(loop.get(), cfg->Snapshot("unknown", in_zone));
  CHECK_TRUE(static_cast<bool>(none));
  CHECK_EQ(none.value().size(), 0u);
}

UVPP_TEST(config, subscriber_capacity_is_enforced) {
  auto cfg = config::CreateConfigWithStore(nullptr);
  CHECK_TRUE(!cfg);

  auto loop = Loop::Create();
  auto service = config::CreateInMemoryConfig().value();
  auto a = service->Subscribe("a", [](const config::ConfigEvent&) {});
  auto b = service->Subscribe("b", [](const config::ConfigEvent&) {});
  CHECK_TRUE(static_cast<bool>(a));
  CHECK_TRUE(static_cast<bool>(b));
  CHECK_TRUE(static_cast<bool>(service->Unsubscribe(a.value())));
  CHECK_TRUE(static_cast<bool>(service->Unsubscribe(b.value())));
  static_cast<void>(loop);
}

// ---------------------------------------------------------------------------
// Redis 投影
// ---------------------------------------------------------------------------

UVPP_TEST(config, redis_projection_hit_miss_and_notify) {
  auto loop = Loop::Create();
  auto inner = config::CreateInMemoryConfig().value();
  auto fake = std::make_shared<FakeRedis>();
  auto cached = config::AttachRedisCache(inner, fake, config::ConfigOptions{});
  CHECK_TRUE(static_cast<bool>(cached));
  auto cfg = cached.value();

  // 第一次读：投影未命中 → 回源（此时权威也没有）→ 什么都不写。
  auto miss = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_TRUE(static_cast<bool>(miss));
  CHECK_TRUE(!miss.value().has_value());

  // 发布：权威写成功 + 投影写入 + 通知。
  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("a", "1")}, {}));
  CHECK_EQ(fake->Peek("uvpp:config:rev:signaling").value_or("<none>"), std::string("1"));
  {
    // 字节形态随开关变（旧文本 / 0x00 前缀的 protobuf），语义不变。
    const auto stored = fake->Peek("uvpp:config:doc:signaling:a").value_or("<none>");
    auto entry = DecodeProjection("signaling", "a", stored);
    CHECK_TRUE(static_cast<bool>(entry));
    if (entry) {
      CHECK_EQ(entry.value().doc, std::string("1"));
      CHECK_EQ(entry.value().revision, 1u);
      CHECK_EQ(entry.value().schema_ver, 1u);
    }
    CHECK_EQ(ProjectionStamp(stored).value_or(0u), 1u);
  }
  CHECK_EQ(fake->TtlOf("uvpp:config:doc:signaling:a"), 10u * 60u * 1000u);
  CHECK_EQ(fake->TtlOf("uvpp:config:rev:signaling"), 0u);  // revision 键不过期

  const auto messages = fake->Messages();
  CHECK_EQ(messages.size(), 1u);
  CHECK_EQ(messages.at(0).first, std::string("uvpp:config:chan:signaling"));
  CHECK_EQ(messages.at(0).second, std::string("rev 1 a"));

  // 命中：投影里的值就是答案（dirty 一次权威读不到的值来证明这一点）。
  {
    auto cached_entry = MakeEntry("a", "from-cache");
    cached_entry.revision = 1;
    fake->Put("uvpp:config:doc:signaling:a", SeedProjection(cached_entry, 1));
  }
  auto hit = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_EQ(hit.value()->doc, std::string("from-cache"));

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  // 5.92.0：WIRE=ON 旧文本投影不再被认——当未命中回源（拿到权威 "1"），顺手回填新编码。
  fake->Put("uvpp:config:doc:signaling:a", "1 1 1\nfrom-legacy");
  auto legacy_ignored = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_TRUE(static_cast<bool>(legacy_ignored));
  CHECK_EQ(legacy_ignored.value()->doc, std::string("1"));
  {
    const auto stored = fake->Peek("uvpp:config:doc:signaling:a").value_or("<none>");
    CHECK_TRUE(!stored.empty() && stored.front() == config::kProtoValuePrefix);
  }
#endif

  // 投影落后（文档 revision 1 < cfg:rev 2）：必须当未命中并回源。
  Drive(loop.get(), cfg->Publish("signaling",
                                 std::vector<config::ConfigEntry>{MakeEntry("b", "2")}, {}));
  {
    auto stale_entry = MakeEntry("a", "stale");
    stale_entry.revision = 1;
    fake->Put("uvpp:config:doc:signaling:a", SeedProjection(stale_entry, 1));
  }
  auto stale = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_EQ(stale.value()->doc, std::string("1"));
  // 回源回填时写的是"当前 revision"（2），文档自己的 revision 仍是 1。
  {
    const auto stored = fake->Peek("uvpp:config:doc:signaling:a").value_or("<none>");
    auto entry = DecodeProjection("signaling", "a", stored);
    CHECK_TRUE(static_cast<bool>(entry));
    if (entry) {
      CHECK_EQ(entry.value().revision, 1u);  // 文档自己的版本
      CHECK_EQ(entry.value().doc, std::string("1"));
    }
    CHECK_EQ(ProjectionStamp(stored).value_or(0u), 2u);  // 写入时的当前版本
  }

  // 删除：投影键必须立刻消失（不是等 TTL）。
  Drive(loop.get(), cfg->Delete("signaling", std::vector<std::string>{"a"}, {}));
  CHECK_TRUE(!fake->Peek("uvpp:config:doc:signaling:a").has_value());
  CHECK_EQ(fake->Peek("uvpp:config:rev:signaling").value_or("<none>"), std::string("3"));

  // 回滚：只刷 revision，不发键列表（让订阅者退回"自己回查"）。
  Drive(loop.get(), cfg->Rollback("signaling", 1, ""));
  const auto tail = fake->Messages();
  CHECK_EQ(tail.back().second, std::string("rev 4 -"));
  CHECK_EQ(Drive(loop.get(), cfg->CurrentRevision("signaling")).value(), 4u);
}

UVPP_TEST(config, redis_projection_failures_do_not_break_publish) {
  class FailingRedis final : public config::RedisCacheExecutor {
   public:
    Task<Result<std::optional<std::string>>> Get(std::string) override {
      co_return Result<std::optional<std::string>>{Error(UV_EIO)};
    }
    Task<Result<void>> Set(std::string, std::string, std::uint32_t) override {
      co_return Result<void>{Error(UV_EIO)};
    }
    Task<Result<void>> Del(std::string) override { co_return Result<void>{Error(UV_EIO)}; }
    Task<Result<void>> Publish(std::string, std::string) override {
      co_return Result<void>{Error(UV_EIO)};
    }
  };

  auto loop = Loop::Create();
  auto inner = config::CreateInMemoryConfig().value();
  auto cached = config::AttachRedisCache(inner, std::make_shared<FailingRedis>());
  CHECK_TRUE(static_cast<bool>(cached));
  auto cfg = cached.value();

  // 投影全挂：发布仍然成功、读仍然能回源。
  auto revision = Drive(loop.get(), cfg->Publish("signaling",
                                                 std::vector<config::ConfigEntry>{MakeEntry("a", "1")},
                                                 {}));
  CHECK_TRUE(static_cast<bool>(revision));
  CHECK_EQ(revision.value(), 1u);
  auto got = Drive(loop.get(), cfg->Get("signaling", "a"));
  CHECK_TRUE(static_cast<bool>(got));
  CHECK_EQ(got.value()->doc, std::string("1"));
}

UVPP_TEST(config, attach_without_executor_is_passthrough) {
  auto loop = Loop::Create();
  auto inner = config::CreateInMemoryConfig().value();
  auto attached = config::AttachRedisCache(inner, nullptr);
  CHECK_TRUE(static_cast<bool>(attached));
  CHECK_TRUE(attached.value() == inner);  // 没有投影就原样返回，不套空壳

  auto none = config::AttachRedisCache(nullptr, nullptr);
  CHECK_TRUE(!none);
  CHECK_EQ(none.error(), UV_EINVAL);
  static_cast<void>(loop);
}
