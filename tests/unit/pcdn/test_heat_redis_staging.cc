// v5.70.0: Redis 暂存 / 窗口投影（`pcdn::heat::RedisHeatStaging`）与"语义层 + Redis 暂存"端到端。
//
// 用进程内假 `HeatRedisExecutor`（按真实键形执行 SADD/SREM/PEXPIRE/HINCRBY/HGETALL/HSET/
// DEL/SMEMBERS/ZADD/ZINCRBY/ZREM/ZRANGE WITHSCORES/SET NX PX）：
//   1. 键计划字符串；MarkReport / UnmarkReport 去重集合 + TTL；Stage / Drain 的暂存键与键索引；
//   2. 三窗口 ZSET 读写、WindowSet 的删/改、Top 投影、5 分钟桶字节累计、SET NX PX 分片锁；
//   3. 端到端：Aggregator(RedisHeatStaging) 的 report→roll→tick→top→rollup 与 MemoryHeatStaging 同值。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

namespace {

using namespace std::chrono_literals;
namespace heat = uvpp::pcdn::heat;
using heat::AggregatorOptions;
using heat::HeatDelta;
using heat::HeatReport;
using heat::HeatWindow;
using heat::RedisHeatStaging;
using heat::StagedDelta;
using heat::WindowDelta;
using heat::WindowItem;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::store::redis::Command;
using uvpp::store::redis::CommandOutcome;
using uvpp::store::redis::Reply;
using uvpp_test::Cell;

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

uvpp::pcdn::resource::Digest MakeDigest(std::uint8_t seed) {
  uvpp::pcdn::resource::Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7 + 1);
  }
  return digest;
}

std::uint64_t ParseU64(std::string_view text) {
  std::uint64_t value = 0;
  for (const char ch : text) value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  return value;
}

/// 进程内 Redis 子集（热度汇聚用到的命令），支持逻辑时间模拟 TTL。
class FakeHeatRedisExecutor final : public heat::HeatRedisExecutor {
 public:
  std::map<std::string, std::set<std::string>> sets;
  std::map<std::string, std::map<std::string, std::string>> hashes;
  std::map<std::string, std::map<std::string, std::uint64_t>> zsets;
  std::map<std::string, std::string> strings;
  std::map<std::string, std::uint64_t> expire_at;
  std::uint64_t now_ms = 0;

  bool Expired(const std::string& key) const {
    const auto it = expire_at.find(key);
    return it != expire_at.end() && it->second <= now_ms;
  }

  Reply Exec(const Command& cmd) {
    const std::string name(cmd.Arg(0));
    const std::string key(cmd.Arg(1));
    if (name == "SADD") {
      bool added = false;
      for (std::size_t i = 2; i < cmd.argc(); ++i) {
        added = sets[key].insert(std::string(cmd.Arg(i))).second || added;
      }
      return Reply::Integer(added ? 1 : 0);
    }
    if (name == "SREM") {
      int removed = 0;
      for (std::size_t i = 2; i < cmd.argc(); ++i) {
        auto it = sets.find(key);
        if (it != sets.end()) removed += static_cast<int>(it->second.erase(std::string(cmd.Arg(i))));
      }
      return Reply::Integer(removed);
    }
    if (name == "SMEMBERS") {
      std::vector<Reply> items;
      if (!Expired(key)) {
        if (const auto it = sets.find(key); it != sets.end()) {
          for (const auto& member : it->second) items.push_back(Reply::Bulk(member));
        }
      }
      return Reply::Array(std::move(items));
    }
    if (name == "HSET") {
      if (!Expired(key)) {
        for (std::size_t i = 2; i + 1 < cmd.argc(); i += 2) {
          hashes[key][std::string(cmd.Arg(i))] = std::string(cmd.Arg(i + 1));
        }
      }
      return Reply::Integer(1);
    }
    if (name == "HINCRBY") {
      if (Expired(key)) hashes.erase(key);
      auto& fields = hashes[key];
      const std::string field(cmd.Arg(2));
      const std::int64_t by = static_cast<std::int64_t>(ParseU64(cmd.Arg(3)));
      std::int64_t value = fields.count(field) ? static_cast<std::int64_t>(ParseU64(fields[field])) : 0;
      value += by;
      fields[field] = std::to_string(value);
      return Reply::Integer(value);
    }
    if (name == "HGETALL") {
      std::vector<Reply> items;
      if (!Expired(key)) {
        if (const auto it = hashes.find(key); it != hashes.end()) {
          for (const auto& kv : it->second) {
            items.push_back(Reply::Bulk(kv.first));
            items.push_back(Reply::Bulk(kv.second));
          }
        }
      }
      return Reply::Array(std::move(items));
    }
    if (name == "PEXPIRE") {
      expire_at[key] = now_ms + ParseU64(cmd.Arg(2));
      return Reply::Integer(1);
    }
    if (name == "DEL") {
      sets.erase(key);
      hashes.erase(key);
      zsets.erase(key);
      strings.erase(key);
      expire_at.erase(key);
      return Reply::Integer(1);
    }
    if (name == "ZADD") {
      if (Expired(key)) zsets.erase(key);
      for (std::size_t i = 2; i + 1 < cmd.argc(); i += 2) {
        zsets[key][std::string(cmd.Arg(i + 1))] = ParseU64(cmd.Arg(i));
      }
      return Reply::Integer(1);
    }
    if (name == "ZINCRBY") {
      if (Expired(key)) zsets.erase(key);
      auto& z = zsets[key];
      const std::string member(cmd.Arg(3));
      z[member] = z[member] + ParseU64(cmd.Arg(2));
      return Reply::Bulk(std::to_string(z[member]));
    }
    if (name == "ZREM") {
      auto it = zsets.find(key);
      if (it != zsets.end()) it->second.erase(std::string(cmd.Arg(2)));
      return Reply::Integer(1);
    }
    if (name == "ZRANGE") {
      // ZRANGE key 0 -1 WITHSCORES
      std::vector<std::pair<std::uint64_t, std::string>> hits;
      if (!Expired(key)) {
        if (const auto it = zsets.find(key); it != zsets.end()) {
          for (const auto& kv : it->second) hits.emplace_back(kv.second, kv.first);
        }
      }
      std::sort(hits.begin(), hits.end());
      std::vector<Reply> items;
      for (const auto& [score, member] : hits) {
        items.push_back(Reply::Bulk(member));
        items.push_back(Reply::Bulk(std::to_string(score)));
      }
      return Reply::Array(std::move(items));
    }
    if (name == "SET") {
      // SET key 1 [NX] [PX ttl]
      bool nx = false;
      for (std::size_t i = 3; i < cmd.argc(); ++i) {
        if (std::string_view(cmd.Arg(i)) == "NX") nx = true;
      }
      if (nx && strings.count(key) != 0 && !Expired(key)) return Reply::Nil();
      strings[key] = std::string(cmd.Arg(2));
      expire_at.erase(key);
      for (std::size_t i = 3; i + 1 < cmd.argc(); ++i) {
        if (std::string_view(cmd.Arg(i)) == "PX") {
          expire_at[key] = now_ms + ParseU64(cmd.Arg(i + 1));
        }
      }
      return Reply::Status("OK");
    }
    return Reply::Error("ERR unknown command");
  }

  Task<Result<Reply>> Execute(const Command& command) override {
    co_return Result<Reply>(Exec(command));
  }

  Task<Result<std::vector<CommandOutcome>>> Pipeline(
      std::span<const Command> commands) override {
    std::vector<CommandOutcome> out;
    out.reserve(commands.size());
    for (const auto& command : commands) {
      CommandOutcome outcome;
      outcome.error = 0;
      outcome.reply = Exec(command);
      out.push_back(std::move(outcome));
    }
    co_return Result<std::vector<CommandOutcome>>(std::move(out));
  }
};

template <class T>
bool RunSync(LoopThread& thread, Task<Result<T>> task, Result<T>* out) {
  Cell<bool> done{false};
  auto result = std::make_shared<std::optional<Result<T>>>();
  UVPP_GO(thread.loop(), [](std::shared_ptr<std::optional<Result<T>>> slot, Task<Result<T>> body,
                            Cell<bool>* flag) -> Task<void> {
    slot->emplace(co_await std::move(body));
    *flag = true;
    co_return;
  }(result, std::move(task), &done));
  if (!uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms)) return false;
  *out = std::move(**result);
  return true;
}

UVPP_TEST(heat_redis, key_plan_and_stage_drain) {
  // 键形纯函数
  const HeatWindow w60 = HeatWindow::k60s;
  const HeatWindow w300 = HeatWindow::k300s;
  const HeatWindow w3600 = HeatWindow::k3600s;
  CHECK_EQ(heat::HeatDedupKey("uvpp:heat", "node-a", 7), std::string("uvpp:heat:dedup:node-a:7"));
  CHECK_EQ(heat::HeatStageKey("uvpp:heat", 3, "f:abc"), std::string("uvpp:heat:in:3:f:abc"));
  CHECK_EQ(heat::HeatStageIndexKey("uvpp:heat", 3), std::string("uvpp:heat:ink:3"));
  CHECK_EQ(heat::HeatWindowKey("uvpp:heat", w60, 0), std::string("uvpp:heat:z:60s:0"));
  CHECK_EQ(heat::HeatWindowKey("uvpp:heat", w300, 1), std::string("uvpp:heat:z:300s:1"));
  CHECK_EQ(heat::HeatWindowKey("uvpp:heat", w3600, 2), std::string("uvpp:heat:z:3600s:2"));
  CHECK_EQ(heat::HeatMetaKey("uvpp:heat", 4), std::string("uvpp:heat:meta:4"));
  CHECK_EQ(heat::HeatTopKey("uvpp:heat", 4), std::string("uvpp:heat:top:4"));
  CHECK_EQ(heat::HeatBucketBytesKey("uvpp:heat", 4), std::string("uvpp:heat:bkt:4"));
  CHECK_EQ(heat::HeatLockKey("lock:heat", 4), std::string("lock:heat:4"));

  auto fake = std::make_shared<FakeHeatRedisExecutor>();
  fake->now_ms = kNow;
  AggregatorOptions options;
  options.shard_count = 2;
  // 尾部冒号在构造时会被剥掉，键不与前缀重复分隔。
  options.key_prefix = "uvpp:heat:";
  options.lock_prefix = "lock:heat:";

  // 参数校验
  CHECK_EQ(RedisHeatStaging::Create(nullptr, options).error(), UV_EINVAL);
  AggregatorOptions bad;
  bad.shard_count = 0;
  CHECK_EQ(RedisHeatStaging::Create(fake, bad).error(), UV_EINVAL);

  auto staging = RedisHeatStaging::Create(fake, options).value();
  CHECK_EQ(staging->key_prefix(), std::string("uvpp:heat"));
  CHECK_EQ(staging->lock_prefix(), std::string("lock:heat"));

  LoopThread thread("uvpp.heat.redis.stage");
  CHECK_EQ(thread.Start(), 0);

  // MarkReport：SADD seq + PEXPIRE dedup_ttl_ms；重复返回 false。
  Result<bool> marked = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, staging->MarkReport("node-a", 7, 1, 300000, kNow), &marked));
  CHECK_TRUE(static_cast<bool>(marked));
  CHECK_TRUE(marked.value());
  const std::string dedup_key = "uvpp:heat:dedup:node-a:7";
  CHECK_EQ(fake->sets[dedup_key].count("1"), 1u);
  CHECK_EQ(fake->expire_at[dedup_key], kNow + 300000u);
  CHECK_TRUE(RunSync(thread, staging->MarkReport("node-a", 7, 1, 300000, kNow), &marked));
  CHECK_TRUE(static_cast<bool>(marked));
  CHECK_TRUE(!marked.value());

  // UnmarkReport：SREM
  Result<void> unmarked = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, staging->UnmarkReport("node-a", 7, 1), &unmarked));
  CHECK_TRUE(static_cast<bool>(unmarked));
  CHECK_EQ(fake->sets[dedup_key].count("1"), 0u);

  // Stage：每个 delta 写 HINCRBY hits/bytes + PEXPIRE + SADD 索引
  const std::string key_a = heat::EncodeHeatKey(heat::HeatKey::File(MakeDigest(2)));
  const std::string key_b = heat::EncodeHeatKey(heat::HeatKey::Piece(0xab, 5));
  const std::vector<StagedDelta> deltas = {{key_a, 100, 4096}, {key_b, 5, 128}};
  Result<void> staged = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, staging->Stage(1, deltas, 600000, kNow), &staged));
  CHECK_TRUE(static_cast<bool>(staged));

  const std::string hash_a = heat::HeatStageKey("uvpp:heat", 1, key_a);
  const std::string hash_b = heat::HeatStageKey("uvpp:heat", 1, key_b);
  CHECK_EQ(fake->hashes[hash_a].at("hits"), std::string("100"));
  CHECK_EQ(fake->hashes[hash_a].at("bytes"), std::string("4096"));
  CHECK_EQ(fake->hashes[hash_b].at("hits"), std::string("5"));
  CHECK_EQ(fake->hashes[hash_b].at("bytes"), std::string("128"));
  CHECK_EQ(fake->expire_at[hash_a], kNow + 600000u);
  CHECK_EQ(fake->expire_at[hash_b], kNow + 600000u);
  CHECK_EQ(fake->sets["uvpp:heat:ink:1"].size(), 2u);

  // 再 Stage 一次同键会累加而不是覆盖。
  const std::vector<StagedDelta> again = {{key_a, 7, 0}};
  CHECK_TRUE(RunSync(thread, staging->Stage(1, again, 600000, kNow), &staged));
  CHECK_TRUE(static_cast<bool>(staged));
  CHECK_EQ(fake->hashes[hash_a].at("hits"), std::string("107"));
  CHECK_EQ(fake->hashes[hash_a].at("bytes"), std::string("4096"));

  // Drain：按 key 升序回读并清掉 HASH 与索引。
  Result<std::vector<StagedDelta>> drained = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, staging->Drain(1), &drained));
  CHECK_TRUE(static_cast<bool>(drained));
  CHECK_EQ(drained.value().size(), 2u);
  if (drained.value().size() == 2) {
    const std::string first = std::min(key_a, key_b);
    const std::string second = std::max(key_a, key_b);
    CHECK_EQ(drained.value()[0].key_text, first);
    CHECK_EQ(drained.value()[1].key_text, second);
    const auto& a = drained.value()[0].key_text == key_a ? drained.value()[0] : drained.value()[1];
    const auto& b = drained.value()[0].key_text == key_b ? drained.value()[0] : drained.value()[1];
    CHECK_EQ(a.hits, 107ull);
    CHECK_EQ(a.bytes, 4096ull);
    CHECK_EQ(b.hits, 5ull);
    CHECK_EQ(b.bytes, 128ull);
  }
  CHECK_EQ(fake->hashes.count(hash_a), 0u);
  CHECK_EQ(fake->hashes.count(hash_b), 0u);
  CHECK_EQ(fake->sets.count("uvpp:heat:ink:1"), 0u);

  // 已清空：第二次是空列表，且空 Stage 不发命令也不改任何东西。
  CHECK_TRUE(RunSync(thread, staging->Drain(1), &drained));
  CHECK_TRUE(static_cast<bool>(drained));
  CHECK_EQ(drained.value().size(), 0u);
  const std::vector<StagedDelta> none;
  CHECK_TRUE(RunSync(thread, staging->Stage(1, none, 600000, kNow), &staged));
  CHECK_TRUE(static_cast<bool>(staged));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(heat_redis, windows_top_bucket_and_lock) {
  auto fake = std::make_shared<FakeHeatRedisExecutor>();
  fake->now_ms = kNow;
  AggregatorOptions options;
  options.shard_count = 1;
  options.dedup_ttl_ms = 1000;
  options.lock_ttl_ms = 5000;
  auto staging = RedisHeatStaging::Create(fake, options).value();

  LoopThread thread("uvpp.heat.redis.windows");
  CHECK_EQ(thread.Start(), 0);

  const std::string key_a = heat::EncodeHeatKey(heat::HeatKey::File(MakeDigest(3)));
  const std::string key_b = heat::EncodeHeatKey(heat::HeatKey::Piece(0x1, 0));

  // WindowAdd：ZINCRBY（非正增量跳过）。
  {
    const std::vector<WindowDelta> adds = {{key_b, 100000}, {key_a, 50000}, {key_a, 0},
                                           {key_b, -5}};
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->WindowAdd(HeatWindow::k60s, 0, adds), &r));
    CHECK_TRUE(static_cast<bool>(r));
  }
  // WindowAll：按 key 文本升序，分数是整数。
  {
    Result<std::vector<WindowItem>> items = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->WindowAll(HeatWindow::k60s, 0), &items));
    CHECK_TRUE(static_cast<bool>(items));
    CHECK_EQ(items.value().size(), 2u);
    if (items.value().size() == 2) {
      CHECK_EQ(items.value()[0].key_text, std::min(key_a, key_b));
      CHECK_EQ(items.value()[0].score, items.value()[0].key_text == key_a ? 50000ull : 100000ull);
      CHECK_EQ(items.value()[1].score, items.value()[1].key_text == key_a ? 50000ull : 100000ull);
    }
  }
  // WindowSet：>0 覆盖写，<=0 删除成员。
  {
    const std::vector<WindowDelta> updates = {{key_a, 25000}, {key_b, 0}};
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->WindowSet(HeatWindow::k60s, 0, updates), &r));
    CHECK_TRUE(static_cast<bool>(r));
    const auto& z = fake->zsets["uvpp:heat:z:60s:0"];
    CHECK_EQ(z.size(), 1u);
    CHECK_EQ(z.at(key_a), 25000ull);
  }
  // 另一窗口独立（z300 / z3600 键不同）。
  {
    const std::vector<WindowDelta> adds = {{key_a, 7}};
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->WindowAdd(HeatWindow::k3600s, 0, adds), &r));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(fake->zsets["uvpp:heat:z:3600s:0"].at(key_a), 7ull);
    CHECK_EQ(fake->zsets["uvpp:heat:z:60s:0"].at(key_a), 25000ull);
  }

  // SetTop：先 DEL 再 ZADD；GetTop 按 score 降序、同分 key 升序。
  {
    const std::vector<WindowItem> entries = {{key_a, 100}, {key_b, 300}};
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->SetTop(0, entries), &r));
    CHECK_TRUE(static_cast<bool>(r));
    Result<std::vector<WindowItem>> top = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->GetTop(0), &top));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 2u);
    if (top.value().size() == 2) {
      CHECK_EQ(top.value()[0].key_text, key_b);
      CHECK_EQ(top.value()[0].score, 300ull);
      CHECK_EQ(top.value()[1].key_text, key_a);
      CHECK_EQ(top.value()[1].score, 100ull);
    }
    // 再 SetTop 容量更小：旧成员被清掉，不残留。
    const std::vector<WindowItem> smaller = {{key_a, 900}};
    CHECK_TRUE(RunSync(thread, staging->SetTop(0, smaller), &r));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(fake->zsets["uvpp:heat:top:0"].size(), 1u);
    CHECK_TRUE(RunSync(thread, staging->GetTop(0), &top));
    CHECK_TRUE(static_cast<bool>(top));
    CHECK_EQ(top.value().size(), 1u);
  }

  // 5 分钟桶：AddBucketBytes 按 key 累 bytes，TakeBucketBytes 回读并清空。
  {
    const std::vector<StagedDelta> deltas = {{key_a, 100, 4096}, {key_b, 1, 512}};
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->AddBucketBytes(0, deltas), &r));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_TRUE(RunSync(thread, staging->AddBucketBytes(0, deltas), &r));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(fake->hashes["uvpp:heat:bkt:0"].at(key_a), std::string("8192"));
    CHECK_EQ(fake->hashes["uvpp:heat:bkt:0"].at(key_b), std::string("1024"));
    Result<std::vector<WindowItem>> bytes = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->TakeBucketBytes(0), &bytes));
    CHECK_TRUE(static_cast<bool>(bytes));
    CHECK_EQ(bytes.value().size(), 2u);
    if (bytes.value().size() == 2) {
      CHECK_EQ(bytes.value()[0].key_text, std::min(key_a, key_b));
      CHECK_EQ(bytes.value()[1].key_text, std::max(key_a, key_b));
      const auto& a = bytes.value()[0].key_text == key_a ? bytes.value()[0] : bytes.value()[1];
      const auto& b = bytes.value()[0].key_text == key_b ? bytes.value()[0] : bytes.value()[1];
      CHECK_EQ(a.score, 8192ull);
      CHECK_EQ(b.score, 1024ull);
    }
    CHECK_EQ(fake->hashes.count("uvpp:heat:bkt:0"), 0u);
    CHECK_TRUE(RunSync(thread, staging->TakeBucketBytes(0), &bytes));
    CHECK_TRUE(static_cast<bool>(bytes));
    CHECK_EQ(bytes.value().size(), 0u);
  }

  // 分片锁：SET 1 NX PX lock_ttl_ms；占住期间第二个写者拿到 false，租约过期后可接管。
  {
    Result<bool> locked = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->TryLock(0, 5000, kNow), &locked));
    CHECK_TRUE(static_cast<bool>(locked));
    CHECK_TRUE(locked.value());
    CHECK_EQ(fake->strings["lock:heat:0"], std::string("1"));
    CHECK_EQ(fake->expire_at["lock:heat:0"], kNow + 5000u);

    fake->now_ms = kNow + 1000;
    CHECK_TRUE(RunSync(thread, staging->TryLock(0, 5000, kNow + 1000), &locked));
    CHECK_TRUE(static_cast<bool>(locked));
    CHECK_TRUE(!locked.value());

    // 时间推进过租约：新写者成功（并刷新租约），再显式 Unlock 释放。
    fake->now_ms = kNow + 6000;
    CHECK_TRUE(RunSync(thread, staging->TryLock(0, 5000, kNow + 6000), &locked));
    CHECK_TRUE(static_cast<bool>(locked));
    CHECK_TRUE(locked.value());
    CHECK_EQ(fake->expire_at["lock:heat:0"], kNow + 11000u);

    Result<void> unlocked = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->Unlock(0), &unlocked));
    CHECK_TRUE(static_cast<bool>(unlocked));
    CHECK_EQ(fake->strings.count("lock:heat:0"), 0u);
  }

  // Meta 键：空 → initialized=false；写后回读一致。
  {
    Result<heat::ShardMeta> meta = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->Meta(0), &meta));
    CHECK_TRUE(static_cast<bool>(meta));
    CHECK_TRUE(!meta.value().initialized);
    heat::ShardMeta in;
    in.initialized = true;
    in.tick_60s = 60000;
    in.tick_300s = 300000;
    in.tick_3600s = 3600000;
    in.top_projected_at = 120000;
    in.rollup_flushed_at = 300000;
    Result<void> r = Error(UV_EIO);
    CHECK_TRUE(RunSync(thread, staging->SetMeta(0, in), &r));
    CHECK_TRUE(static_cast<bool>(r));
    CHECK_EQ(fake->hashes["uvpp:heat:meta:0"].size(), 5u);
    CHECK_TRUE(RunSync(thread, staging->Meta(0), &meta));
    CHECK_TRUE(static_cast<bool>(meta));
    CHECK_TRUE(meta.value().initialized);
    CHECK_EQ(meta.value().tick_60s, 60000ull);
    CHECK_EQ(meta.value().tick_300s, 300000ull);
    CHECK_EQ(meta.value().tick_3600s, 3600000ull);
    CHECK_EQ(meta.value().top_projected_at, 120000ull);
    CHECK_EQ(meta.value().rollup_flushed_at, 300000ull);
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(heat_redis, aggregator_end_to_end_over_fake_redis) {
  auto fake = std::make_shared<FakeHeatRedisExecutor>();
  fake->now_ms = kNow;
  AggregatorOptions options;
  options.shard_count = 2;
  auto staging = RedisHeatStaging::Create(fake, options).value();
  auto rollup = std::make_shared<heat::MemoryHeatRollup>();

  heat::AggregatorDeps deps;
  deps.staging = staging;
  deps.rollup = rollup;
  deps.options = options;
  auto agg = heat::CreateHeatAggregator(std::move(deps)).value();

  LoopThread thread("uvpp.heat.redis.e2e");
  CHECK_EQ(thread.Start(), 0);

  const heat::HeatKey file_key = heat::HeatKey::File(MakeDigest(8));
  const std::string file_text = heat::EncodeHeatKey(file_key);
  const heat::HeatKey piece_key = heat::HeatKey::Piece(0x99, 1);

  HeatReport report;
  report.node_id = "node-r";
  report.epoch = 1;
  report.seq = 1;
  report.now_unix_ms = kNow;
  report.deltas.push_back({file_key, 100, 4096});
  report.deltas.push_back({piece_key, 5, 64});

  Result<heat::ReportResult> reported = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, agg->Report(report), &reported));
  CHECK_TRUE(static_cast<bool>(reported));
  CHECK_TRUE(!reported.value().duplicate);
  CHECK_EQ(reported.value().accepted, 2u);

  // 重复上报被 Redis dedup 集合挡住。
  CHECK_TRUE(RunSync(thread, agg->Report(report), &reported));
  CHECK_TRUE(static_cast<bool>(reported));
  CHECK_TRUE(reported.value().duplicate);
  CHECK_EQ(reported.value().accepted, 0u);

  // 第一拍：排空暂存 → z60（分数 = hits * 1000）。
  Result<heat::RollResult> rolled = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, agg->Roll(kNow), &rolled));
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_EQ(rolled.value().shards_rolled, 2u);
  CHECK_EQ(rolled.value().drained_deltas, 2u);
  CHECK_EQ(fake->zsets[heat::HeatWindowKey("uvpp:heat", HeatWindow::k60s, 0)].count(file_text) +
               fake->zsets[heat::HeatWindowKey("uvpp:heat", HeatWindow::k60s, 0)].count(
                   heat::EncodeHeatKey(piece_key)) +
               fake->zsets[heat::HeatWindowKey("uvpp:heat", HeatWindow::k60s, 1)].count(file_text) +
               fake->zsets[heat::HeatWindowKey("uvpp:heat", HeatWindow::k60s, 1)].count(
                   heat::EncodeHeatKey(piece_key)),
           2u);

  // 60 s tick：z60 减半，一半流进 z300；投影间隔 60 s 刚好触发。
  CHECK_TRUE(RunSync(thread, agg->Roll(kNow + 60'000), &rolled));
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_EQ(rolled.value().ticks_60s, 2u);  // 2 个分片各 1 拍
  CHECK_TRUE(rolled.value().top_projected);

  // Top：z300 里 file 100 hits → 50000，piece 5 hits → 2500。
  Result<std::vector<heat::TopEntry>> top = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, agg->Top(10), &top));
  CHECK_TRUE(static_cast<bool>(top));
  CHECK_EQ(top.value().size(), 2u);
  if (top.value().size() == 2) {
    CHECK_TRUE(top.value()[0].key == file_key);
    CHECK_EQ(top.value()[0].score, 50000ull);
    CHECK_TRUE(top.value()[1].key == piece_key);
    CHECK_EQ(top.value()[1].score, 2500ull);
  }

  // 到 300 s：z300 减半（25000 / 1250 留下，其余进 z3600），z60 减半后再半转 z300；
  // 同时 5 分钟桶落库：score 取 z300 快照，bytes 取桶内字节累计。
  CHECK_TRUE(RunSync(thread, agg->Roll(kNow + 300'000), &rolled));
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_EQ(rolled.value().ticks_300s, 2u);  // 2 个分片各 1 拍
  CHECK_TRUE(rolled.value().rollup_written);
  CHECK_EQ(rolled.value().rollup_rows, 2u);

  CHECK_EQ(rollup->rows().size(), 2u);
  std::uint64_t file_score = 0;
  std::uint64_t piece_score = 0;
  for (const auto& row : rollup->rows()) {
    CHECK_EQ(row.bucket_ts_ms, kNow + 300'000);
    if (row.key_text == file_text) {
      file_score = row.score;
      CHECK_EQ(row.bytes, 4096ull);
      CHECK_TRUE(row.kind == heat::HeatKind::kFile);
    } else if (row.key_text == heat::EncodeHeatKey(piece_key)) {
      piece_score = row.score;
      CHECK_EQ(row.bytes, 64ull);
      CHECK_TRUE(row.kind == heat::HeatKind::kPiece);
    } else {
      CHECK_TRUE(false);
    }
  }
  // t+60：z60 50000/2500（原 100000/5000 减半），z300 50000/2500；
  // t+120..300 共 4 个 60 s tick：z60 50000 >> 4 = 3125、2500 >> 4 = 156；
  // 且 t+300 这一拍先 z300 减半：50000→25000 (+ moved) 与 2500→1250；
  // 然后 z60 流出 50000-3125 = 46875 进 z300 → 25000+46875 = 71875；
  // piece：1250 + (2500-156=2344) = 3594。
  CHECK_EQ(file_score, 71875ull);
  CHECK_EQ(piece_score, 3594ull);

  // 桶取走后 bytes 清零；再次滚动到下一个 5 分钟桶，bytes 为 0。
  CHECK_TRUE(RunSync(thread, agg->Roll(kNow + 600'000), &rolled));
  CHECK_TRUE(static_cast<bool>(rolled));
  CHECK_TRUE(rolled.value().rollup_written);
  CHECK_EQ(rollup->rows().size(), 4u);
  for (const auto& row : rollup->rows()) {
    if (row.bucket_ts_ms == kNow + 600'000) CHECK_EQ(row.bytes, 0ull);
  }

  thread.Stop();
  thread.Join();
}

}  // namespace

#endif  // UVPP_HAS_REDIS