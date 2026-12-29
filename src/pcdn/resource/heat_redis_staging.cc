// uvpp - pcdn::heat::RedisHeatStaging 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/heat_redis_staging.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/pcdn/resource/heat_wire_proto.h>
#endif

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace heat {
namespace {

using store::redis::Command;
using store::redis::CommandOutcome;
using store::redis::Reply;

std::optional<std::uint64_t> ParseU64(std::string_view text) {
  if (text.empty()) return std::nullopt;
  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return std::nullopt;
    if (value > (0xFFFFFFFFFFFFFFFFull - static_cast<std::uint64_t>(ch - '0')) / 10) {
      return std::nullopt;
    }
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

bool ReplyFailed(const Reply& reply) { return reply.IsError(); }

/// 把回复里的 `[member, score, member, score, ...]` 解成条目（分数非法跳过）。
std::vector<WindowItem> ParseZrangeWithScores(const Reply& reply) {
  std::vector<WindowItem> out;
  const auto items = reply.Items();
  out.reserve(items.size() / 2);
  for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
    const auto score = ParseU64(items[i + 1].View());
    if (!score) continue;
    WindowItem item;
    item.key_text.assign(items[i].View());
    item.score = *score;
    out.push_back(std::move(item));
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// 键计划
// ---------------------------------------------------------------------------

std::string HeatDedupKey(std::string_view prefix, std::string_view node_id,
                         std::uint64_t epoch) {
  std::string out(prefix);
  out.append(":dedup:");
  out.append(node_id);
  out.push_back(':');
  out.append(std::to_string(epoch));
  return out;
}

std::string HeatStageKey(std::string_view prefix, std::uint32_t shard,
                         std::string_view key_text) {
  std::string out(prefix);
  out.append(":in:");
  out.append(std::to_string(shard));
  out.push_back(':');
  out.append(key_text);
  return out;
}

std::string HeatStageIndexKey(std::string_view prefix, std::uint32_t shard) {
  std::string out(prefix);
  out.append(":ink:");
  out.append(std::to_string(shard));
  return out;
}

std::string HeatWindowKey(std::string_view prefix, HeatWindow window, std::uint32_t shard) {
  std::string out(prefix);
  out.append(":z:");
  out.append(WindowName(window));
  out.push_back(':');
  out.append(std::to_string(shard));
  return out;
}

std::string HeatMetaKey(std::string_view prefix, std::uint32_t shard) {
  std::string out(prefix);
  out.append(":meta:");
  out.append(std::to_string(shard));
  return out;
}

std::string HeatTopKey(std::string_view prefix, std::uint32_t shard) {
  std::string out(prefix);
  out.append(":top:");
  out.append(std::to_string(shard));
  return out;
}

std::string HeatBucketBytesKey(std::string_view prefix, std::uint32_t shard) {
  std::string out(prefix);
  out.append(":bkt:");
  out.append(std::to_string(shard));
  return out;
}

std::string HeatLockKey(std::string_view lock_prefix, std::uint32_t shard) {
  std::string out(lock_prefix);
  out.push_back(':');
  out.append(std::to_string(shard));
  return out;
}

// ---------------------------------------------------------------------------
// ClientHeatRedisExecutor
// ---------------------------------------------------------------------------

Task<Result<Reply>> ClientHeatRedisExecutor::Execute(const Command& command) {
  co_return co_await client_->Execute(command);
}

Task<Result<std::vector<CommandOutcome>>> ClientHeatRedisExecutor::Pipeline(
    std::span<const Command> commands) {
  auto batch = co_await client_->Pipeline(commands);
  if (!batch) co_return Error(batch.error());
  co_return Result<std::vector<CommandOutcome>>(std::move(batch->outcomes));
}

// ---------------------------------------------------------------------------
// RedisHeatStaging
// ---------------------------------------------------------------------------

RedisHeatStaging::RedisHeatStaging(std::shared_ptr<HeatRedisExecutor> executor,
                                   AggregatorOptions options)
    : executor_(std::move(executor)),
      options_(std::move(options)),
      prefix_(options_.key_prefix),
      lock_prefix_(options_.lock_prefix) {
  while (!prefix_.empty() && prefix_.back() == ':') prefix_.pop_back();
  while (!lock_prefix_.empty() && lock_prefix_.back() == ':') lock_prefix_.pop_back();
}

Result<std::shared_ptr<RedisHeatStaging>> RedisHeatStaging::Create(
    std::shared_ptr<HeatRedisExecutor> executor, AggregatorOptions options) {
  if (!executor) return Error(UV_EINVAL);
  if (auto rc = options.Validate(); !rc) return Error(rc.error());
  return Result<std::shared_ptr<RedisHeatStaging>>(std::shared_ptr<RedisHeatStaging>(
      new RedisHeatStaging(std::move(executor), std::move(options))));
}

Task<Result<void>> RedisHeatStaging::RunChecked(std::span<const Command> commands) {
  if (commands.empty()) co_return Result<void>{};
  auto outcomes = co_await executor_->Pipeline(commands);
  if (!outcomes) co_return Error(outcomes.error());
  if (outcomes->size() != commands.size()) co_return Error(UV_EPROTO);
  for (const auto& outcome : *outcomes) {
    if (outcome.error != 0) co_return Error(outcome.error);
    if (ReplyFailed(outcome.reply)) co_return Error(UV_EIO);
  }
  co_return Result<void>{};
}

Task<Result<bool>> RedisHeatStaging::MarkReport(std::string_view node_id, std::uint64_t epoch,
                                                std::uint64_t seq, std::uint32_t ttl_ms,
                                                std::uint64_t now_unix_ms) {
  (void)now_unix_ms;  // TTL 由 Redis 服务器计
  std::deque<std::string> owned;
  owned.push_back(HeatDedupKey(prefix_, node_id, epoch));
  const std::string_view key = owned.back();

  std::vector<Command> commands;
  commands.reserve(2);
  {
    Command sadd = Command::Of({"SADD"});
    sadd.Arg(key).ArgInt(static_cast<std::int64_t>(seq));
    commands.push_back(std::move(sadd));
  }
  {
    Command expire = Command::Of({"PEXPIRE"});
    expire.Arg(key).ArgInt(static_cast<std::int64_t>(ttl_ms));
    commands.push_back(std::move(expire));
  }
  auto outcomes = co_await executor_->Pipeline(commands);
  if (!outcomes) co_return Error(outcomes.error());
  if (outcomes->size() != commands.size()) co_return Error(UV_EPROTO);
  const auto& first = (*outcomes)[0];
  if (first.error != 0) co_return Error(first.error);
  if (ReplyFailed(first.reply)) co_return Error(UV_EIO);
  const bool inserted =
      first.reply.type() == Reply::Type::kInteger && first.reply.AsInt() == 1;
  co_return Result<bool>(inserted);
}

Task<Result<void>> RedisHeatStaging::UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                                  std::uint64_t seq) {
  const std::string key = HeatDedupKey(prefix_, node_id, epoch);
  Command srem = Command::Of({"SREM"});
  srem.Arg(key).ArgInt(static_cast<std::int64_t>(seq));
  auto reply = co_await executor_->Execute(srem);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<void>{};
}

Task<Result<void>> RedisHeatStaging::Stage(std::uint32_t shard,
                                           std::span<const StagedDelta> deltas,
                                           std::uint32_t ttl_ms, std::uint64_t now_unix_ms) {
  (void)now_unix_ms;
  if (deltas.empty()) co_return Result<void>{};
  const std::string ink_key = HeatStageIndexKey(prefix_, shard);
  std::vector<std::string> hkeys;
  hkeys.reserve(deltas.size());
  for (const StagedDelta& delta : deltas) {
    hkeys.push_back(HeatStageKey(prefix_, shard, delta.key_text));
  }
  std::vector<Command> commands;
  commands.reserve(deltas.size() * 4);
  for (std::size_t i = 0; i < deltas.size(); ++i) {
    const std::string_view hk = hkeys[i];
    {
      Command h = Command::Of({"HINCRBY"});
      h.Arg(hk).Arg("hits").ArgInt(static_cast<std::int64_t>(deltas[i].hits));
      commands.push_back(std::move(h));
    }
    {
      Command h = Command::Of({"HINCRBY"});
      h.Arg(hk).Arg("bytes").ArgInt(static_cast<std::int64_t>(deltas[i].bytes));
      commands.push_back(std::move(h));
    }
    {
      Command expire = Command::Of({"PEXPIRE"});
      expire.Arg(hk).ArgInt(static_cast<std::int64_t>(ttl_ms));
      commands.push_back(std::move(expire));
    }
    {
      Command sadd = Command::Of({"SADD"});
      sadd.Arg(ink_key).Arg(deltas[i].key_text);
      commands.push_back(std::move(sadd));
    }
  }
  co_return co_await RunChecked(commands);
}

Task<Result<std::vector<StagedDelta>>> RedisHeatStaging::Drain(std::uint32_t shard) {
  const std::string ink_key = HeatStageIndexKey(prefix_, shard);
  std::vector<std::string> keys;
  {
    Command smembers = Command::Of({"SMEMBERS"});
    smembers.Arg(ink_key);
    auto reply = co_await executor_->Execute(smembers);
    if (!reply) co_return Error(reply.error());
    if (reply->IsError()) co_return Error(UV_EIO);
    for (const Reply& item : reply->Items()) keys.emplace_back(item.View());
  }
  if (keys.empty()) co_return Result<std::vector<StagedDelta>>(std::vector<StagedDelta>{});
  std::sort(keys.begin(), keys.end());

  std::vector<std::string> hkeys;
  hkeys.reserve(keys.size());
  for (const std::string& key : keys) hkeys.push_back(HeatStageKey(prefix_, shard, key));

  std::vector<Command> commands;
  commands.reserve(hkeys.size() * 2 + 1);
  for (const std::string& hk : hkeys) {
    {
      Command hgetall = Command::Of({"HGETALL"});
      hgetall.Arg(hk);
      commands.push_back(std::move(hgetall));
    }
    {
      Command del = Command::Of({"DEL"});
      del.Arg(hk);
      commands.push_back(std::move(del));
    }
  }
  {
    Command del = Command::Of({"DEL"});
    del.Arg(ink_key);
    commands.push_back(std::move(del));
  }
  auto outcomes = co_await executor_->Pipeline(commands);
  if (!outcomes) co_return Error(outcomes.error());
  if (outcomes->size() != commands.size()) co_return Error(UV_EPROTO);
  for (const auto& outcome : *outcomes) {
    if (outcome.error != 0) co_return Error(outcome.error);
    if (ReplyFailed(outcome.reply)) co_return Error(UV_EIO);
  }

  std::vector<StagedDelta> out;
  out.reserve(keys.size());
  for (std::size_t i = 0; i < keys.size(); ++i) {
    StagedDelta delta;
    delta.key_text = keys[i];
    const auto items = (*outcomes)[i * 2].reply.Items();
    for (std::size_t j = 0; j + 1 < items.size(); j += 2) {
      const std::string_view field = items[j].View();
      const auto value = ParseU64(items[j + 1].View());
      if (!value) continue;
      if (field == "hits") delta.hits = *value;
      if (field == "bytes") delta.bytes = *value;
    }
    out.push_back(std::move(delta));
  }
  co_return Result<std::vector<StagedDelta>>(std::move(out));
}

Task<Result<std::vector<WindowItem>>> RedisHeatStaging::WindowAll(HeatWindow window,
                                                                  std::uint32_t shard) {
  const std::string key = HeatWindowKey(prefix_, window, shard);
  Command zrange = Command::Of({"ZRANGE"});
  zrange.Arg(key).Arg("0").Arg("-1").Arg("WITHSCORES");
  auto reply = co_await executor_->Execute(zrange);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  std::vector<WindowItem> out = ParseZrangeWithScores(*reply);
  std::sort(out.begin(), out.end(), [](const WindowItem& a, const WindowItem& b) {
    return a.key_text < b.key_text;
  });
  co_return Result<std::vector<WindowItem>>(std::move(out));
}

Task<Result<void>> RedisHeatStaging::WindowAdd(HeatWindow window, std::uint32_t shard,
                                               std::span<const WindowDelta> deltas) {
  if (deltas.empty()) co_return Result<void>{};
  const std::string key = HeatWindowKey(prefix_, window, shard);
  std::vector<Command> commands;
  commands.reserve(deltas.size());
  for (const WindowDelta& delta : deltas) {
    if (delta.delta <= 0) continue;
    Command zincrby = Command::Of({"ZINCRBY"});
    zincrby.Arg(key).ArgInt(delta.delta).Arg(delta.key_text);
    commands.push_back(std::move(zincrby));
  }
  co_return co_await RunChecked(commands);
}

Task<Result<void>> RedisHeatStaging::WindowSet(HeatWindow window, std::uint32_t shard,
                                               std::span<const WindowDelta> updates) {
  if (updates.empty()) co_return Result<void>{};
  const std::string key = HeatWindowKey(prefix_, window, shard);
  std::vector<Command> commands;
  commands.reserve(updates.size());
  for (const WindowDelta& update : updates) {
    if (update.delta <= 0) {
      Command zrem = Command::Of({"ZREM"});
      zrem.Arg(key).Arg(update.key_text);
      commands.push_back(std::move(zrem));
    } else {
      Command zadd = Command::Of({"ZADD"});
      zadd.Arg(key).ArgInt(update.delta).Arg(update.key_text);
      commands.push_back(std::move(zadd));
    }
  }
  co_return co_await RunChecked(commands);
}

Task<Result<ShardMeta>> RedisHeatStaging::Meta(std::uint32_t shard) {
  Command hgetall = Command::Of({"HGETALL"});
  const std::string key = HeatMetaKey(prefix_, shard);
  hgetall.Arg(key);
  auto reply = co_await executor_->Execute(hgetall);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  ShardMeta meta;
  const auto items = reply->Items();
  if (!items.empty()) meta.initialized = true;
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  // 新值优先：`v2` 在就按 protobuf 解，没有才回落文本字段（旧写新读）。
  for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
    if (items[i].View() != resource::kShardMetaProtoField) continue;
    const std::string_view raw = items[i + 1].View();
    auto decoded = resource::DecodeShardMetaProto(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size()));
    if (!decoded) co_return Error(decoded.error());
    decoded->initialized = meta.initialized;
    co_return Result<ShardMeta>(std::move(*decoded));
  }
#endif
  for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
    const std::string_view field = items[i].View();
    if (field == resource::kShardMetaProtoField) continue;  // 副本字段不是 U64 文本，跳过
    const auto value = ParseU64(items[i + 1].View());
    if (!value) continue;
    if (field == "t60") meta.tick_60s = *value;
    if (field == "t300") meta.tick_300s = *value;
    if (field == "t3600") meta.tick_3600s = *value;
    if (field == "top") meta.top_projected_at = *value;
    if (field == "rollup") meta.rollup_flushed_at = *value;
  }
  co_return Result<ShardMeta>(meta);
}

Task<Result<void>> RedisHeatStaging::SetMeta(std::uint32_t shard, const ShardMeta& meta) {
  const std::string key = HeatMetaKey(prefix_, shard);
  Command hset = Command::Of({"HSET"});
  hset.Arg(key);
  hset.Arg("t60").ArgInt(static_cast<std::int64_t>(meta.tick_60s));
  hset.Arg("t300").ArgInt(static_cast<std::int64_t>(meta.tick_300s));
  hset.Arg("t3600").ArgInt(static_cast<std::int64_t>(meta.tick_3600s));
  hset.Arg("top").ArgInt(static_cast<std::int64_t>(meta.top_projected_at));
  hset.Arg("rollup").ArgInt(static_cast<std::int64_t>(meta.rollup_flushed_at));
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  // 双写：同一个 HSET 里再挂一份 protobuf 副本。老副本读文本字段，新副本读 `v2`，
  // 一次 RTT、原子，滚动升级期间不会出现"tick 时钟丢了"这种不可恢复的错。
  if (auto encoded = resource::EncodeShardMetaProto(meta); encoded) {
    hset.Arg(std::string(resource::kShardMetaProtoField));
    hset.Arg(std::string(reinterpret_cast<const char*>(encoded->data()), encoded->size()));
  }
#endif
  auto reply = co_await executor_->Execute(hset);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<void>{};
}

Task<Result<void>> RedisHeatStaging::SetTop(std::uint32_t shard,
                                            std::span<const WindowItem> entries) {
  const std::string key = HeatTopKey(prefix_, shard);
  std::vector<Command> commands;
  commands.reserve(2);
  {
    Command del = Command::Of({"DEL"});
    del.Arg(key);
    commands.push_back(std::move(del));
  }
  if (!entries.empty()) {
    Command zadd = Command::Of({"ZADD"});
    zadd.Arg(key);
    for (const WindowItem& entry : entries) {
      zadd.ArgInt(static_cast<std::int64_t>(entry.score)).Arg(entry.key_text);
    }
    commands.push_back(std::move(zadd));
  }
  co_return co_await RunChecked(commands);
}

Task<Result<std::vector<WindowItem>>> RedisHeatStaging::GetTop(std::uint32_t shard) {
  const std::string key = HeatTopKey(prefix_, shard);
  Command zrange = Command::Of({"ZRANGE"});
  zrange.Arg(key).Arg("0").Arg("-1").Arg("WITHSCORES");
  auto reply = co_await executor_->Execute(zrange);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  std::vector<WindowItem> out = ParseZrangeWithScores(*reply);
  std::sort(out.begin(), out.end(), [](const WindowItem& a, const WindowItem& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.key_text < b.key_text;
  });
  co_return Result<std::vector<WindowItem>>(std::move(out));
}

Task<Result<void>> RedisHeatStaging::AddBucketBytes(std::uint32_t shard,
                                                    std::span<const StagedDelta> deltas) {
  if (deltas.empty()) co_return Result<void>{};
  const std::string key = HeatBucketBytesKey(prefix_, shard);
  std::vector<Command> commands;
  commands.reserve(deltas.size());
  for (const StagedDelta& delta : deltas) {
    if (delta.bytes == 0) continue;
    Command hincrby = Command::Of({"HINCRBY"});
    hincrby.Arg(key).Arg(delta.key_text).ArgInt(static_cast<std::int64_t>(delta.bytes));
    commands.push_back(std::move(hincrby));
  }
  co_return co_await RunChecked(commands);
}

Task<Result<std::vector<WindowItem>>> RedisHeatStaging::TakeBucketBytes(std::uint32_t shard) {
  const std::string key = HeatBucketBytesKey(prefix_, shard);
  std::vector<WindowItem> out;
  {
    Command hgetall = Command::Of({"HGETALL"});
    hgetall.Arg(key);
    auto reply = co_await executor_->Execute(hgetall);
    if (!reply) co_return Error(reply.error());
    if (reply->IsError()) co_return Error(UV_EIO);
    const auto items = reply->Items();
    out.reserve(items.size() / 2);
    for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
      const auto bytes = ParseU64(items[i + 1].View());
      if (!bytes) continue;
      WindowItem item;
      item.key_text.assign(items[i].View());
      item.score = *bytes;
      out.push_back(std::move(item));
    }
  }
  {
    Command del = Command::Of({"DEL"});
    del.Arg(key);
    auto reply = co_await executor_->Execute(del);
    if (!reply) co_return Error(reply.error());
    if (reply->IsError()) co_return Error(UV_EIO);
  }
  std::sort(out.begin(), out.end(), [](const WindowItem& a, const WindowItem& b) {
    return a.key_text < b.key_text;
  });
  co_return Result<std::vector<WindowItem>>(std::move(out));
}

Task<Result<bool>> RedisHeatStaging::TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                                             std::uint64_t now_unix_ms) {
  (void)now_unix_ms;  // 锁租约由 Redis PX 计
  const std::string key = HeatLockKey(lock_prefix_, shard);
  Command set = Command::Of({"SET"});
  set.Arg(key).Arg("1").Arg("NX").Arg("PX").ArgInt(static_cast<std::int64_t>(ttl_ms));
  auto reply = co_await executor_->Execute(set);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<bool>(reply->Is("OK"));
}

Task<Result<void>> RedisHeatStaging::Unlock(std::uint32_t shard) {
  const std::string key = HeatLockKey(lock_prefix_, shard);
  Command del = Command::Of({"DEL"});
  del.Arg(key);
  auto reply = co_await executor_->Execute(del);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<void>{};
}

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS