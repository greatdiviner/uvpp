// v5.76.0: signaling 集群化的 Redis 介质（S6）—— 仅 UVPP_REDIS=ON 时编译。
//
// 用一个进程内假执行器（按真实键形实现 SET/GET/PEXPIRE/DEL、RPUSH/LTRIM/LRANGE、
// PUBLISH，支持逻辑时间 TTL）验证：
//   1. `RedisRoutingStore`：`sig:route:{client}` = node_id（PX 60 s）与 `sig:sess` 清理索引；
//   2. `RedisOfflineStore`：`sig:offline:{client}` RPUSH + LTRIM 保最后 N 条 + PEXPIRE，
//      LRANGE 有界重放（坏条目跳过）与 DEL 清空；
//   3. `RedisBusLink`：`PUBLISH sig:bus:{node}` 的载荷就是 Envelope 字节；
//   4. 执行器 error 应答统一翻成 UV_EIO，不伪装成参数错误。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if UVPP_HAS_REDIS

namespace {

using namespace std::chrono_literals;

using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClusterKeys;
using uvpp::signaling::Envelope;
using uvpp::signaling::MemoryBusLink;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::Notify;
using uvpp::signaling::NotifyEvent;
using uvpp::signaling::RedisBusLink;
using uvpp::signaling::RedisClusterBus;
using uvpp::signaling::RedisClusterBusOptions;
using uvpp::signaling::RedisCommandExecutor;
using uvpp::signaling::RedisOfflineStore;
using uvpp::signaling::RedisRoutingStore;
using uvpp::signaling::RunBusSubscriber;
using uvpp::signaling::SessionId;
using uvpp::signaling::SessionRecord;
using uvpp::store::redis::Command;
using uvpp::store::redis::Reply;
using uvpp_test::Cell;

std::uint64_t ParseU64(std::string_view text) {
  std::uint64_t value = 0;
  for (const char ch : text) {
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

class FakeRedisExecutor final : public RedisCommandExecutor {
 public:
  std::map<std::string, std::string> strings;
  std::map<std::string, std::deque<std::string>> lists;
  std::map<std::string, std::uint64_t> expire_at;
  std::uint64_t now_ms = 1'800'000'000'000ull;
  int fail_next = 0;  ///< >0 时下一条命令返回错误应答（模拟 Redis 侧错误）

  bool Expired(const std::string& key) const {
    const auto it = expire_at.find(key);
    return it != expire_at.end() && it->second <= now_ms;
  }

  void Purge(const std::string& key) {
    if (Expired(key)) {
      strings.erase(key);
      lists.erase(key);
      expire_at.erase(key);
    }
  }

  Reply Exec(const Command& cmd) {
    if (fail_next > 0) {
      --fail_next;
      return Reply::Error("ERR injected");
    }
    const std::string name(cmd.Arg(0));
    const std::string key(cmd.Arg(1));
    Purge(key);
    if (name == "SET") {
      // SET key value PX ms
      strings[key] = std::string(cmd.Arg(2));
      if (cmd.argc() >= 5 && cmd.Arg(3) == "PX") {
        expire_at[key] = now_ms + ParseU64(cmd.Arg(4));
      }
      return Reply::Status("OK");
    }
    if (name == "GET") {
      auto it = strings.find(key);
      if (it == strings.end()) {
        return Reply::Nil();
      }
      return Reply::Bulk(it->second);
    }
    if (name == "PEXPIRE") {
      const bool exists = strings.count(key) != 0 || lists.count(key) != 0;
      if (!exists) {
        return Reply::Integer(0);
      }
      expire_at[key] = now_ms + ParseU64(cmd.Arg(2));
      return Reply::Integer(1);
    }
    if (name == "DEL") {
      int erased = 0;
      for (std::size_t i = 1; i < cmd.argc(); ++i) {
        const std::string k(cmd.Arg(i));
        Purge(k);
        erased += static_cast<int>(strings.erase(k) + lists.erase(k));
        expire_at.erase(k);
      }
      return Reply::Integer(erased);
    }
    if (name == "RPUSH") {
      lists[key].push_back(std::string(cmd.Arg(2)));
      return Reply::Integer(static_cast<std::int64_t>(lists[key].size()));
    }
    if (name == "LTRIM") {
      auto it = lists.find(key);
      if (it == lists.end()) {
        return Reply::Status("OK");
      }
      auto& list = it->second;
      const auto size = static_cast<std::int64_t>(list.size());
      std::int64_t start = std::stoll(std::string(cmd.Arg(2)));
      std::int64_t stop = std::stoll(std::string(cmd.Arg(3)));
      if (start < 0) start = size + start;
      if (stop < 0) stop = size + stop;
      start = start < 0 ? 0 : start;
      stop = stop >= size ? size - 1 : stop;
      std::deque<std::string> kept;
      if (start <= stop) {
        for (std::int64_t i = start; i <= stop; ++i) {
          kept.push_back(std::move(list[static_cast<std::size_t>(i)]));
        }
      }
      list = std::move(kept);
      return Reply::Status("OK");
    }
    if (name == "LRANGE") {
      auto it = lists.find(key);
      if (it == lists.end()) {
        return Reply::Array({});
      }
      const auto size = static_cast<std::int64_t>(it->second.size());
      std::int64_t start = std::stoll(std::string(cmd.Arg(2)));
      std::int64_t stop = std::stoll(std::string(cmd.Arg(3)));
      if (start < 0) start = size + start;
      if (stop < 0) stop = size + stop;
      start = start < 0 ? 0 : start;
      stop = stop >= size ? size - 1 : stop;
      std::vector<Reply> items;
      if (start <= stop) {
        for (std::int64_t i = start; i <= stop; ++i) {
          items.push_back(Reply::Bulk(it->second[static_cast<std::size_t>(i)]));
        }
      }
      return Reply::Array(std::move(items));
    }
    if (name == "PUBLISH") {
      last_publish_channel = key;
      last_publish_payload = std::string(cmd.Arg(2));
      ++publish_count;
      return Reply::Integer(1);
    }
    return Reply::Error("ERR unknown command");
  }

  Task<Result<Reply>> Execute(const Command& command) override {
    co_return Exec(command);
  }

  std::string last_publish_channel;
  std::string last_publish_payload;
  int publish_count = 0;
};

Envelope ProbeFrame(std::uint32_t seq) {
  Notify notify;
  notify.file_id = "https://cdn.example.com/a.mp4";
  notify.block_id = 7;
  notify.event = NotifyEvent::kAdded;
  notify.owner = ClientId::FromUint64(0x77);
  notify.seq = seq;
  Envelope envelope = uvpp::signaling::MakeEnvelope(Message{notify});
  envelope.flags = uvpp::signaling::flags::kReliable;
  return envelope;
}

template <class T>
bool RunSync(LoopThread& thread, Task<Result<T>> task, Result<T>* out) {
  Cell<bool> done{false};
  auto slot = std::make_shared<std::optional<Result<T>>>();
  UVPP_GO(thread.loop(), [](std::shared_ptr<std::optional<Result<T>>> slot,
                            Task<Result<T>> body, Cell<bool>* flag) -> Task<void> {
    slot->emplace(co_await std::move(body));
    *flag = true;
    co_return;
  }(slot, std::move(task), &done));
  if (!uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms)) {
    return false;
  }
  *out = std::move(**slot);
  return true;
}

/// `Task<void>` 版本：泵/分派这类不返回 `Result` 的协程用它同步等。
bool RunVoid(LoopThread& thread, Task<void> task) {
  Cell<bool> done{false};
  UVPP_GO(thread.loop(), [](Task<void> body, Cell<bool>* flag) -> Task<void> {
    co_await std::move(body);
    *flag = true;
    co_return;
  }(std::move(task), &done));
  return uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms);
}

}  // namespace

UVPP_TEST(signaling_cluster_redis, routing_commands_and_semantics) {
  LoopThread thread("uvpp.cluster.redis.routing");
  CHECK_EQ(thread.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();

  CHECK_TRUE(RedisRoutingStore::Create(std::shared_ptr<RedisCommandExecutor>()) == nullptr);
  auto store = RedisRoutingStore::Create(fake);
  CHECK_TRUE(store != nullptr);

  const ClientId client = ClientId::FromUint64(0x42);
  SessionId session;
  session.bytes[0] = 0xAB;
  session.bytes[15] = 0xCD;
  const ClusterKeys keys;

  SessionRecord record;
  record.client = client;
  record.session = session;
  record.node = "node-a";
  record.ttl = 60000ms;

  Result<void> upserted = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Upsert(record), &upserted));
  CHECK_TRUE(static_cast<bool>(upserted));
  CHECK_EQ(fake->strings[keys.Route(client)], std::string("node-a"));
  CHECK_EQ(fake->expire_at[keys.Route(client)], fake->now_ms + 60000ull);
  CHECK_EQ(fake->strings[keys.Session(session)], client.ToString());
  CHECK_EQ(fake->expire_at[keys.Session(session)], fake->now_ms + 60000ull);

  Result<SessionRecord> lookup = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Lookup(client), &lookup));
  CHECK_TRUE(static_cast<bool>(lookup));
  CHECK_EQ(lookup.value().node, std::string("node-a"));
  CHECK_TRUE(lookup.value().client == client);

  // Touch 续期；不存在的 key 返回 UV_ENOENT（与 MemoryRoutingStore 一致）。
  Result<void> touched = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Touch(client, 20000ms), &touched));
  CHECK_TRUE(static_cast<bool>(touched));
  CHECK_EQ(fake->expire_at[keys.Route(client)], fake->now_ms + 20000ull);
  CHECK_TRUE(RunSync(thread, store->Touch(ClientId::FromUint64(0x99), 1000ms), &touched));
  CHECK_TRUE(!touched);
  CHECK_EQ(touched.error(), UV_ENOENT);

  // TTL 过期后 Lookup 返回 ENOENT。
  fake->now_ms += 20001;
  CHECK_TRUE(RunSync(thread, store->Lookup(client), &lookup));
  CHECK_TRUE(!lookup);
  CHECK_EQ(lookup.error(), UV_ENOENT);

  // 重新写一遍再 Remove(session)：route 与 sess 两个 key 一起清掉。
  fake->now_ms += 1;
  CHECK_TRUE(RunSync(thread, store->Upsert(record), &upserted));
  CHECK_TRUE(static_cast<bool>(upserted));
  Result<void> removed = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Remove(session), &removed));
  CHECK_TRUE(static_cast<bool>(removed));
  CHECK_TRUE(fake->strings.count(keys.Route(client)) == 0);
  CHECK_TRUE(fake->strings.count(keys.Session(session)) == 0);
  // 再删一次（已不存在）仍然成功。
  CHECK_TRUE(RunSync(thread, store->Remove(session), &removed));
  CHECK_TRUE(static_cast<bool>(removed));

  // 参数校验与错误翻转：空节点是调用方参数错误（不进 Redis）。
  SessionRecord bad = record;
  bad.node.clear();
  CHECK_TRUE(RunSync(thread, store->Upsert(bad), &upserted));
  CHECK_EQ(upserted.error(), UV_EINVAL);

  // Redis error 应答 → UV_EIO。
  fake->fail_next = 1;
  CHECK_TRUE(RunSync(thread, store->Lookup(client), &lookup));
  CHECK_TRUE(!lookup);
  CHECK_EQ(lookup.error(), UV_EIO);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_cluster_redis, offline_list_push_trim_replay_clear) {
  LoopThread thread("uvpp.cluster.redis.offline");
  CHECK_EQ(thread.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();

  ClusterKeys keys;
  keys.prefix = "uvpp-t";
  CHECK_TRUE(RedisOfflineStore::Create(std::shared_ptr<RedisCommandExecutor>()) == nullptr);
  auto store = RedisOfflineStore::Create(fake, keys, /*limit=*/3, /*ttl=*/900000ms);
  CHECK_TRUE(store != nullptr);

  const ClientId client = ClientId::FromUint64(0x55);
  const std::string key = keys.Offline(client);

  Result<void> pushed = Error(UV_EIO);
  for (std::uint32_t i = 0; i < 5; ++i) {
    CHECK_TRUE(RunSync(thread, store->Push(client, ProbeFrame(i)), &pushed));
    CHECK_TRUE(static_cast<bool>(pushed));
  }
  // RPUSH 尾插 + LTRIM 保最后 3 条（seq 2/3/4）+ PEXPIRE 15 min。
  CHECK_EQ(fake->lists[key].size(), 3u);
  CHECK_EQ(fake->expire_at[key], fake->now_ms + 900000ull);
  {
    Envelope first;
    auto decoded = uvpp::signaling::DecodeFrame(fake->lists[key].front(), &first);
    CHECK_TRUE(decoded);
    auto parsed = uvpp::signaling::ParseMessage(first);
    CHECK_TRUE(parsed);
    auto* notify = std::get_if<Notify>(&*parsed);
    CHECK_TRUE(notify != nullptr);
    if (notify != nullptr) {
      CHECK_EQ(notify->seq, 2u);
    }
  }

  // LRANGE 有界重放：按入队顺序返回 seq 2/3/4。
  Result<std::vector<Envelope>> replay = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Replay(client, 200), &replay));
  CHECK_TRUE(static_cast<bool>(replay));
  CHECK_EQ(replay.value().size(), 3u);
  if (replay.value().size() == 3u) {
    for (std::size_t i = 0; i < 3; ++i) {
      auto parsed = uvpp::signaling::ParseMessage(replay.value()[i]);
      CHECK_TRUE(parsed);
      auto* notify = std::get_if<Notify>(&*parsed);
      CHECK_TRUE(notify != nullptr);
      if (notify != nullptr) {
        CHECK_EQ(notify->seq, static_cast<std::uint32_t>(i + 2));
      }
    }
  }

  // 坏条目跳过，不堵死整个客户端的重放。
  const ClientId bad_client = ClientId::FromUint64(0x77);
  const std::string bad_key = keys.Offline(bad_client);
  fake->lists[bad_key].push_back("not-a-frame");
  Result<void> bad_push = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Push(bad_client, ProbeFrame(9)), &bad_push));
  CHECK_TRUE(static_cast<bool>(bad_push));
  Result<std::vector<Envelope>> bad_replay = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Replay(bad_client, 200), &bad_replay));
  CHECK_TRUE(static_cast<bool>(bad_replay));
  CHECK_EQ(bad_replay.value().size(), 1u);
  if (bad_replay.value().size() == 1u) {
    auto parsed = uvpp::signaling::ParseMessage(bad_replay.value()[0]);
    CHECK_TRUE(parsed);
    auto* notify = std::get_if<Notify>(&*parsed);
    CHECK_TRUE(notify != nullptr);
    if (notify != nullptr) {
      CHECK_EQ(notify->seq, 9u);
    }
  }

  // limit 参数同样受构造上限约束（不会越过 LTRIM 的窗口）。
  Result<std::vector<Envelope>> limited = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Replay(client, 1), &limited));
  CHECK_TRUE(static_cast<bool>(limited));
  CHECK_EQ(limited.value().size(), 1u);

  // 空 key 重放返回空数组（不报错）。
  Result<std::vector<Envelope>> missing = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Replay(ClientId::FromUint64(0x99), 10), &missing));
  CHECK_TRUE(static_cast<bool>(missing));
  CHECK_TRUE(missing.value().empty());

  Result<void> cleared = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, store->Clear(client), &cleared));
  CHECK_TRUE(static_cast<bool>(cleared));
  CHECK_TRUE(fake->lists.count(key) == 0);

  fake->fail_next = 1;
  CHECK_TRUE(RunSync(thread, store->Push(client, ProbeFrame(0)), &pushed));
  CHECK_TRUE(!pushed);
  CHECK_EQ(pushed.error(), UV_EIO);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_cluster_redis, bus_link_publish_and_subscriber_args) {
  LoopThread thread("uvpp.cluster.redis.bus");
  CHECK_EQ(thread.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();

  ClusterKeys keys;
  CHECK_TRUE(!RedisBusLink::Create(std::shared_ptr<RedisCommandExecutor>(), "node-b"));
  CHECK_TRUE(!RedisBusLink::Create(fake, ""));
  auto link = RedisBusLink::Create(fake, "node-b", keys);
  CHECK_TRUE(static_cast<bool>(link));
  CHECK_TRUE((*link)->node() == "node-b");
  CHECK_TRUE((*link)->connected());

  Result<void> sent = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, (*link)->Send(ProbeFrame(3)), &sent));
  CHECK_TRUE(static_cast<bool>(sent));
  CHECK_EQ(fake->publish_count, 1);
  CHECK_EQ(fake->last_publish_channel, std::string("sig:bus:node-b"));
  Envelope decoded;
  auto consumed = uvpp::signaling::DecodeFrame(fake->last_publish_payload, &decoded);
  CHECK_TRUE(consumed);
  CHECK_EQ(*consumed, fake->last_publish_payload.size());
  CHECK_TRUE(decoded.type == MessageType::kNotify);

  fake->fail_next = 1;
  CHECK_TRUE(RunSync(thread, (*link)->Send(ProbeFrame(4)), &sent));
  CHECK_TRUE(!sent);
  CHECK_EQ(sent.error(), UV_EIO);

  // 订阅泵参数校验（真实泵由 store::redis::Subscriber 覆盖在 store 用例里）。
  Result<void> pumped = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, RunBusSubscriber(nullptr, "sig:bus:node-b", nullptr), &pumped));
  CHECK_TRUE(!pumped);
  CHECK_EQ(pumped.error(), UV_EINVAL);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// RedisClusterBus（L9 第十八片）：发 + 收都在的总线
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster_redis, cluster_bus_channel_naming_and_validation) {
  auto fake = std::make_shared<FakeRedisExecutor>();
  RedisClusterBusOptions push_options;
  push_options.channel_prefix = "sig:push:";

  // 没有执行器 = 没有发布能力：直接拒绝，别让"发不出去"变成静默丢帧。
  auto none = RedisClusterBus::Create(nullptr, std::shared_ptr<RedisCommandExecutor>(), nullptr);
  CHECK_TRUE(!none);
  CHECK_EQ(none.error(), static_cast<int>(UV_EINVAL));

  auto bus = RedisClusterBus::Create(nullptr, fake, nullptr, push_options);
  CHECK_TRUE(static_cast<bool>(bus));
  CHECK_EQ((*bus)->Channel("node-a"), std::string("sig:push:node-a"));
  // 不给 subscriber = 发布端 only：`subscribed()` 为假，泵不可用。
  CHECK_FALSE((*bus)->subscribed());
  CHECK_EQ((*bus)->handler_count(), 0u);
}

UVPP_TEST(signaling_cluster_redis, cluster_bus_publish_records_subscribers_and_errors) {
  LoopThread thread("uvpp.cluster.bus.publish");
  CHECK_EQ(thread.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();
  RedisClusterBusOptions options;
  auto created = RedisClusterBus::Create(thread.loop(), fake, nullptr, options);
  CHECK_TRUE(static_cast<bool>(created));
  auto bus = *created;

  Result<void> published = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, bus->Publish("node-b", "frame-bytes"), &published));
  CHECK_TRUE(static_cast<bool>(published));
  CHECK_EQ(fake->publish_count, 1);
  CHECK_EQ(fake->last_publish_channel, std::string("sig:bus:node-b"));
  CHECK_EQ(fake->last_publish_payload, std::string("frame-bytes"));
  CHECK_EQ(bus->stats().published, 1ull);
  // `FakeRedisExecutor` 对 PUBLISH 一律回 1（一个订阅者）。
  CHECK_EQ(bus->stats().publish_subscribers, 1ull);

  // Redis 侧 error 应答统一翻成 UV_EIO，不伪装成参数错误。
  fake->fail_next = 1;
  CHECK_TRUE(RunSync(thread, bus->Publish("node-b", "frame-bytes"), &published));
  CHECK_TRUE(!published);
  CHECK_EQ(published.error(), static_cast<int>(UV_EIO));
  CHECK_EQ(bus->stats().publish_failures, 1ull);

  // 空节点名与超上限：本地就拒绝，不白跑一次 Redis。
  CHECK_TRUE(RunSync(thread, bus->Publish("", "x"), &published));
  CHECK_TRUE(!published);
  CHECK_EQ(published.error(), static_cast<int>(UV_EINVAL));
  RedisClusterBusOptions tiny;
  tiny.max_payload_bytes = 4;
  auto small = RedisClusterBus::Create(thread.loop(), fake, nullptr, tiny);
  CHECK_TRUE(RunSync(thread, (*small)->Publish("node-b", "12345"), &published));
  CHECK_TRUE(!published);
  CHECK_EQ(published.error(), static_cast<int>(UV_EMSGSIZE));

  // 没有 subscriber 时泵不可用（发布端 only）。
  Result<void> ran = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, bus->Run(), &ran));
  CHECK_TRUE(!ran);
  CHECK_EQ(ran.error(), static_cast<int>(UV_EINVAL));
  CHECK_TRUE(RunSync(thread, bus->RunForever({}), &ran));
  CHECK_TRUE(!ran);
  CHECK_EQ(ran.error(), static_cast<int>(UV_EINVAL));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_cluster_redis, cluster_bus_dispatch_routes_by_channel) {
  LoopThread thread("uvpp.cluster.bus.dispatch");
  CHECK_EQ(thread.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();
  RedisClusterBusOptions options;
  options.channel_prefix = "sig:push:";
  // `loop` 不给：只登记 handler，不写 SUBSCRIBE（泵的语义在 inbox/端到端里覆盖）。
  auto created = RedisClusterBus::Create(nullptr, fake, nullptr, options);
  CHECK_TRUE(static_cast<bool>(created));
  auto bus = *created;

  std::string got_a;
  std::string got_b;
  int calls_a = 0;
  int calls_b = 0;
  bus->Subscribe("node-a", [&](std::string_view payload) -> Task<void> {
    got_a = std::string(payload);
    ++calls_a;
    co_return;
  });
  bus->Subscribe("node-b", [&](std::string_view payload) -> Task<void> {
    got_b = std::string(payload);
    ++calls_b;
    co_return;
  });
  CHECK_EQ(bus->handler_count(), 2u);

  CHECK_TRUE(RunVoid(thread, bus->DispatchFrame("sig:push:node-a", "x")));
  CHECK_EQ(calls_a, 1);
  CHECK_EQ(got_a, std::string("x"));
  CHECK_EQ(calls_b, 0);
  CHECK_EQ(got_b, std::string());

  // 同一节点重复 Subscribe：覆盖旧回调（`ClusterBus` 的语义是"每 node 一个回调"），
  // handler 数量不增——inbox 重建时不能越攒越多。
  int replaced = 0;
  bus->Subscribe("node-a", [&](std::string_view) -> Task<void> {
    ++replaced;
    co_return;
  });
  CHECK_EQ(bus->handler_count(), 2u);
  CHECK_TRUE(RunVoid(thread, bus->DispatchFrame("sig:push:node-a", "y")));
  CHECK_EQ(replaced, 1);
  CHECK_EQ(calls_a, 1);  // 旧回调没再被调

  // 没注册的频道：丢弃 + 计数，不影响已有 handler（pub/sub 上别人的频道很常见）。
  CHECK_TRUE(RunVoid(thread, bus->DispatchFrame("sig:push:node-z", "z")));
  CHECK_EQ(bus->stats().unrouted, 1ull);

  // 退订后同一频道变成 unrouted，也不再进任何回调。
  bus->Unsubscribe("node-a");
  CHECK_EQ(bus->handler_count(), 1u);
  CHECK_TRUE(RunVoid(thread, bus->DispatchFrame("sig:push:node-a", "w")));
  CHECK_EQ(replaced, 1);
  CHECK_EQ(bus->stats().unrouted, 2ull);

  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_REDIS