// v5.68.0: Redis 投影（`pcdn::resource::RedisIndexCache`）与"语义层 + Redis 投影"端到端。
//
// 用一个进程内假 `IndexRedisExecutor`（按真实键形执行 SADD/SREM/SMEMBERS/HSET/PEXPIRE/
// ZADD/ZREM/ZSCORE/ZRANGEBYSCORE/SET PX/EXISTS/HGETALL），不需要真 Redis：
//   1. 键计划与 TTL：键名、成员格式、TTL 透传（PX / PEXPIRE）；
//   2. 投影读写：BlockGroups / GroupNodes / LeaseExpire / 负缓存 / 清扫；
//   3. 端到端：IndexService(内存权威 + Redis 投影) 的 announce→lookup→withdraw→repair；
//   4. 降级：Redis 全挂时 announce 照常成功、lookup 回源权威，只计 cache_failures。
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
namespace resource = uvpp::pcdn::resource;
using resource::Digest;
using resource::IndexOptions;
using resource::RedisIndexCache;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::store::redis::Command;
using uvpp::store::redis::CommandOutcome;
using uvpp::store::redis::Reply;
using uvpp_test::Cell;

constexpr std::uint64_t kNow = 1'800'000'000'000ull;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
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

/// 进程内 Redis 子集（只覆盖索引投影用到的命令），支持逻辑时间模拟 TTL。
class FakeRedisExecutor final : public resource::IndexRedisExecutor {
 public:
  std::map<std::string, std::set<std::string>> sets;
  std::map<std::string, std::map<std::string, std::string>> hashes;
  std::map<std::string, std::map<std::string, std::uint64_t>> zsets;
  std::map<std::string, std::string> strings;
  std::map<std::string, std::uint64_t> expire_at;
  std::uint64_t now_ms = 0;
  bool fail = false;
  std::vector<std::string> seen_commands;

  bool Expired(const std::string& key) const {
    const auto it = expire_at.find(key);
    return it != expire_at.end() && it->second <= now_ms;
  }

  Reply Exec(const Command& cmd) {
    const std::string name(cmd.Arg(0));
    seen_commands.push_back(name);
    const std::string key(cmd.Arg(1));
    if (name == "SADD") {
      for (std::size_t i = 2; i < cmd.argc(); ++i) sets[key].insert(std::string(cmd.Arg(i)));
      return Reply::Integer(1);
    }
    if (name == "SREM") {
      for (std::size_t i = 2; i < cmd.argc(); ++i) {
        auto it = sets.find(key);
        if (it != sets.end()) it->second.erase(std::string(cmd.Arg(i)));
      }
      return Reply::Integer(1);
    }
    if (name == "SMEMBERS") {
      std::vector<Reply> items;
      if (const auto it = sets.find(key); it != sets.end()) {
        for (const auto& member : it->second) items.push_back(Reply::Bulk(member));
      }
      return Reply::Array(std::move(items));
    }
    if (name == "HSET") {
      for (std::size_t i = 2; i + 1 < cmd.argc(); i += 2) {
        hashes[key][std::string(cmd.Arg(i))] = std::string(cmd.Arg(i + 1));
      }
      return Reply::Integer(1);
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
    if (name == "ZADD") {
      for (std::size_t i = 2; i + 1 < cmd.argc(); i += 2) {
        zsets[key][std::string(cmd.Arg(i + 1))] = ParseU64(cmd.Arg(i));
      }
      return Reply::Integer(1);
    }
    if (name == "ZREM") {
      auto it = zsets.find(key);
      if (it != zsets.end()) it->second.erase(std::string(cmd.Arg(2)));
      return Reply::Integer(1);
    }
    if (name == "ZSCORE") {
      auto it = zsets.find(key);
      if (it == zsets.end()) return Reply::Nil();
      auto found = it->second.find(std::string(cmd.Arg(2)));
      if (found == it->second.end()) return Reply::Nil();
      return Reply::Bulk(std::to_string(found->second));
    }
    if (name == "ZRANGEBYSCORE") {
      const std::uint64_t max_score = ParseU64(cmd.Arg(3));
      const std::size_t offset = static_cast<std::size_t>(ParseU64(cmd.Arg(5)));
      const std::size_t count = static_cast<std::size_t>(ParseU64(cmd.Arg(6)));
      std::vector<std::pair<std::uint64_t, std::string>> hits;
      if (const auto it = zsets.find(key); it != zsets.end()) {
        for (const auto& kv : it->second) {
          if (kv.second <= max_score) hits.emplace_back(kv.second, kv.first);
        }
      }
      std::sort(hits.begin(), hits.end());
      std::vector<Reply> items;
      for (std::size_t i = offset; i < hits.size() && items.size() < count; ++i) {
        items.push_back(Reply::Bulk(hits[i].second));
      }
      return Reply::Array(std::move(items));
    }
    if (name == "SET") {
      strings[key] = std::string(cmd.Arg(2));
      if (cmd.argc() >= 5 && std::string_view(cmd.Arg(3)) == "PX") {
        expire_at[key] = now_ms + ParseU64(cmd.Arg(4));
      }
      return Reply::Status("OK");
    }
    if (name == "EXISTS") {
      const bool present = strings.count(key) != 0 && !Expired(key);
      return Reply::Integer(present ? 1 : 0);
    }
    return Reply::Error("ERR unknown command");
  }

  Task<Result<Reply>> Execute(const Command& command) override {
    if (fail) co_return Error(UV_EIO);
    co_return Result<Reply>(Exec(command));
  }

  Task<Result<std::vector<CommandOutcome>>> Pipeline(
      std::span<const Command> commands) override {
    if (fail) co_return Error(UV_EIO);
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

UVPP_TEST(index_redis, project_keys_and_ttl) {
  auto fake = std::make_shared<FakeRedisExecutor>();
  fake->now_ms = kNow;
  auto created = RedisIndexCache::Create(fake);
  CHECK_TRUE(static_cast<bool>(created));
  auto cache = created.value();

  const Digest file = MakeDigest(4);
  const std::string group0 = resource::BlockGroupHex(file, 0);
  const std::string group1 = resource::BlockGroupHex(file, 1);
  const std::uint64_t expire = kNow + 60'000;

  LoopThread thread("uvpp.index.redis.project");
  CHECK_EQ(thread.Start(), 0);
  Result<void> r = Error(UV_EIO);
  const std::vector<resource::ProjectItem> items = {{0, group0}, {1, group1}};
  CHECK_TRUE(RunSync(thread, cache->Project("node-a", file, items, expire, 5000, kNow), &r));
  CHECK_TRUE(static_cast<bool>(r));

  const std::string file_hex = resource::FormatDigestHex(file);
  // 键形：b:{group} SET / bf:{file} HASH + PEXPIRE / lease:{node} ZSET
  CHECK_EQ(fake->sets["uvpp:index:b:" + group0].count("node-a"), 1u);
  CHECK_EQ(fake->sets["uvpp:index:b:" + group1].count("node-a"), 1u);
  const std::string index_key = "uvpp:index:bf:" + file_hex;
  CHECK_EQ(fake->hashes[index_key].at("0"), group0);
  CHECK_EQ(fake->hashes[index_key].at("1"), group1);
  CHECK_EQ(fake->expire_at[index_key], kNow + 5000);
  CHECK_EQ(fake->zsets["uvpp:index:lease:node-a"].at(resource::LeaseMember(file, 0)), expire);
  CHECK_EQ(fake->zsets["uvpp:index:lease:node-a"].at(resource::LeaseMember(file, 1)), expire);

  // 读回
  Result<std::vector<std::pair<std::uint32_t, std::string>>> groups = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->BlockGroups(file, kNow), &groups));
  CHECK_TRUE(static_cast<bool>(groups));
  CHECK_EQ(groups.value().size(), 2u);
  CHECK_EQ(groups.value()[0].first, 0u);
  CHECK_EQ(groups.value()[0].second, group0);

  Result<std::vector<std::string>> nodes = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->GroupNodes(group0), &nodes));
  CHECK_TRUE(static_cast<bool>(nodes));
  CHECK_EQ(nodes.value().size(), 1u);
  CHECK_EQ(nodes.value()[0], std::string("node-a"));

  Result<std::optional<std::uint64_t>> lease = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->LeaseExpire("node-a", file, 1), &lease));
  CHECK_TRUE(static_cast<bool>(lease));
  CHECK_TRUE(lease.value().has_value());
  CHECK_EQ(*lease.value(), expire);

  Result<std::optional<std::uint64_t>> missing =
      Result<std::optional<std::uint64_t>>(std::nullopt);
  CHECK_TRUE(RunSync(thread, cache->LeaseExpire("node-zzz", file, 1), &missing));
  CHECK_TRUE(static_cast<bool>(missing));
  CHECK_TRUE(!missing.value().has_value());

  // 负缓存：SET PX → EXISTS；逻辑时间推进后过期
  Result<void> marked = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->MarkMiss(file, 1000, kNow), &marked));
  CHECK_TRUE(static_cast<bool>(marked));
  CHECK_EQ(fake->strings["uvpp:index:miss:" + file_hex], std::string("1"));
  CHECK_EQ(fake->expire_at["uvpp:index:miss:" + file_hex], kNow + 1000);
  Result<bool> miss = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->IsMiss(file, kNow + 500), &miss));
  CHECK_TRUE(static_cast<bool>(miss));
  CHECK_TRUE(miss.value());
  fake->now_ms = kNow + 1000;
  CHECK_TRUE(RunSync(thread, cache->IsMiss(file, kNow + 1000), &miss));
  CHECK_TRUE(static_cast<bool>(miss));
  CHECK_TRUE(!miss.value());

  // 清扫：ZRANGEBYSCORE ... LIMIT → SREM + ZREM
  Result<std::size_t> swept = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->SweepExpired("node-a", expire - 1, 200), &swept));
  CHECK_TRUE(static_cast<bool>(swept));
  CHECK_EQ(swept.value(), 0u);
  CHECK_TRUE(RunSync(thread, cache->SweepExpired("node-a", expire, 200), &swept));
  CHECK_TRUE(static_cast<bool>(swept));
  CHECK_EQ(swept.value(), 2u);
  CHECK_EQ(fake->sets["uvpp:index:b:" + group0].count("node-a"), 0u);
  CHECK_EQ(fake->zsets["uvpp:index:lease:node-a"].size(), 0u);

  // Remove（撤回）：SREM + ZREM，幂等
  Result<void> removed = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, cache->Remove("node-a", file, std::vector<std::uint32_t>{0}), &removed));
  CHECK_TRUE(static_cast<bool>(removed));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(index_redis, service_end_to_end_over_fake_redis) {
  auto fake = std::make_shared<FakeRedisExecutor>();
  fake->now_ms = kNow;
  auto cache = RedisIndexCache::Create(fake).value();
  auto store = std::make_shared<resource::MemoryIndexStore>();

  resource::IndexServiceDeps deps;
  deps.store = store;
  deps.cache = cache;
  auto service = resource::CreateIndexService(std::move(deps)).value();

  const Digest file = MakeDigest(11);
  resource::AnnounceRequest announce;
  announce.node_id = "node-a";
  announce.file_id_sha256 = file;
  announce.total_size = 2 * resource::kBlockSize;
  for (std::uint32_t i = 0; i < 2; ++i) {
    resource::BlockAnnounce block;
    block.block_id = i;
    block.block_sha256 = MakeDigest(static_cast<std::uint8_t>(30 + i));
    block.block_length = resource::kBlockSize;
    announce.blocks.push_back(block);
  }
  announce.now_unix_ms = kNow;

  LoopThread thread("uvpp.index.redis.service");
  CHECK_EQ(thread.Start(), 0);

  Result<resource::AnnounceResult> announced = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Announce(announce), &announced));
  CHECK_TRUE(static_cast<bool>(announced));
  CHECK_TRUE(announced.value().projected);

  resource::LookupRequest lookup;
  lookup.file_id_sha256 = file;
  lookup.need = 2;
  lookup.now_unix_ms = kNow + 1;
  Result<resource::LookupResult> first = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Lookup(lookup), &first));
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_TRUE(first.value().cache_hit);  // 投影里已写（Project 在 announce 里同步做）
  CHECK_EQ(first.value().blocks.size(), 2u);
  CHECK_EQ(first.value().blocks[0].nodes[0], std::string("node-a"));

  // 投影被清空（模拟 Redis 重启）→ 回源权威并回填
  fake->sets.clear();
  fake->hashes.clear();
  fake->zsets.clear();
  fake->strings.clear();
  fake->expire_at.clear();
  Result<resource::LookupResult> rebuilt = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Lookup(lookup), &rebuilt));
  CHECK_TRUE(static_cast<bool>(rebuilt));
  CHECK_TRUE(!rebuilt.value().cache_hit);
  CHECK_EQ(rebuilt.value().blocks[0].nodes[0], std::string("node-a"));
  CHECK_EQ(service->Stats().backfills, 1u);

  // repair：投影与权威一致
  Result<resource::RepairReport> report = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Repair(10, kNow + 2), &report));
  CHECK_TRUE(static_cast<bool>(report));
  CHECK_EQ(report.value().sampled, 1u);
  CHECK_EQ(report.value().divergent, 0u);

  // Redis 全挂：announce 仍然成功（只标 projected=false），lookup 回源权威
  fake->fail = true;
  announce.now_unix_ms = kNow + 3;
  Result<resource::AnnounceResult> degraded = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Announce(announce), &degraded));
  CHECK_TRUE(static_cast<bool>(degraded));
  CHECK_TRUE(!degraded.value().projected);
  CHECK_TRUE(service->Stats().cache_failures > 0u);
  lookup.now_unix_ms = kNow + 4;
  Result<resource::LookupResult> fallback = Error(UV_EIO);
  CHECK_TRUE(RunSync(thread, service->Lookup(lookup), &fallback));
  CHECK_TRUE(static_cast<bool>(fallback));
  CHECK_TRUE(!fallback.value().cache_hit);
  CHECK_EQ(fallback.value().blocks[0].nodes[0], std::string("node-a"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(index_redis, create_rejects_missing_executor_and_bad_options) {
  CHECK_EQ(RedisIndexCache::Create(nullptr).error(), UV_EINVAL);
  IndexOptions bad;
  bad.candidate_factor = resource::kCandidateFactor + 1;
  CHECK_EQ(RedisIndexCache::Create(std::make_shared<FakeRedisExecutor>(), bad).error(), UV_EINVAL);
}

}  // namespace

#endif  // UVPP_HAS_REDIS