// uvpp - pcdn::resource::RedisIndexCache 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/index_redis_cache.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

using store::redis::Command;
using store::redis::CommandOutcome;
using store::redis::Reply;

std::optional<std::uint64_t> ParseU64(std::string_view text) {
  if (text.empty()) return std::nullopt;
  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return std::nullopt;
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

bool ReplyFailed(const Reply& reply) { return reply.IsError(); }

}  // namespace

Task<Result<Reply>> ClientIndexRedisExecutor::Execute(const Command& command) {
  co_return co_await client_->Execute(command);
}

Task<Result<std::vector<CommandOutcome>>> ClientIndexRedisExecutor::Pipeline(
    std::span<const Command> commands) {
  auto batch = co_await client_->Pipeline(commands);
  if (!batch) co_return Error(batch.error());
  co_return Result<std::vector<CommandOutcome>>(std::move(batch->outcomes));
}

RedisIndexCache::RedisIndexCache(std::shared_ptr<IndexRedisExecutor> executor,
                                 IndexOptions options)
    : executor_(std::move(executor)), options_(std::move(options)), prefix_(options_.key_prefix) {
  while (!prefix_.empty() && prefix_.back() == ':') prefix_.pop_back();
}

Result<std::shared_ptr<RedisIndexCache>> RedisIndexCache::Create(
    std::shared_ptr<IndexRedisExecutor> executor, IndexOptions options) {
  if (!executor) return Error(UV_EINVAL);
  if (auto rc = options.Validate(); !rc) return Error(rc.error());
  return Result<std::shared_ptr<RedisIndexCache>>(
      std::shared_ptr<RedisIndexCache>(new RedisIndexCache(std::move(executor), std::move(options))));
}

Task<Result<void>> RedisIndexCache::RunChecked(std::span<const Command> commands) {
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

Task<Result<void>> RedisIndexCache::Project(std::string_view node_id, const Digest& file,
                                            std::span<const ProjectItem> items,
                                            std::uint64_t lease_expire_unix_ms,
                                            std::uint32_t file_index_ttl_ms,
                                            std::uint64_t now_unix_ms) {
  (void)now_unix_ms;  // Redis 侧 TTL 由服务器计，不需要逻辑时间
  if (items.empty()) co_return Result<void>{};
  const std::string file_hex = FormatDigestHex(file);
  const std::string lease_key = LeaseKey(prefix_, node_id);
  const std::string index_key = FileIndexKey(prefix_, file_hex);

  // `Command::Arg` 只存视图：所有拼出来的键 / 成员必须活到 `RunChecked` 返回之后。
  std::vector<std::string> block_keys;
  std::vector<std::string> members;
  std::vector<std::string> block_ids_text;
  block_keys.reserve(items.size());
  members.reserve(items.size());
  block_ids_text.reserve(items.size());
  for (const auto& item : items) {
    block_keys.push_back(BlockSetKey(prefix_, item.group_hex));
    members.push_back(LeaseMember(file, item.block_id));
    block_ids_text.push_back(std::to_string(item.block_id));
  }

  std::vector<Command> commands;
  commands.reserve(items.size() + 3);

  for (const auto& block_key : block_keys) {
    Command sadd = Command::Of({"SADD"});
    sadd.Arg(block_key).Arg(node_id);
    commands.push_back(std::move(sadd));
  }

  Command hset = Command::Of({"HSET"});
  hset.Arg(index_key);
  for (std::size_t i = 0; i < items.size(); ++i) {
    hset.Arg(block_ids_text[i]).Arg(items[i].group_hex);
  }
  commands.push_back(std::move(hset));

  {
    Command expire = Command::Of({"PEXPIRE"});
    expire.Arg(index_key).ArgInt(static_cast<std::int64_t>(file_index_ttl_ms));
    commands.push_back(std::move(expire));
  }

  Command zadd = Command::Of({"ZADD"});
  zadd.Arg(lease_key);
  for (std::size_t i = 0; i < items.size(); ++i) {
    zadd.ArgInt(static_cast<std::int64_t>(lease_expire_unix_ms));
    zadd.Arg(members[i]);
  }
  commands.push_back(std::move(zadd));

  co_return co_await RunChecked(commands);
}

Task<Result<void>> RedisIndexCache::Remove(std::string_view node_id, const Digest& file,
                                           std::span<const std::uint32_t> block_ids) {
  if (block_ids.empty()) co_return Result<void>{};
  const std::string lease_key = LeaseKey(prefix_, node_id);
  std::vector<std::string> block_keys;
  std::vector<std::string> members;
  block_keys.reserve(block_ids.size());
  members.reserve(block_ids.size());
  for (const std::uint32_t block_id : block_ids) {
    block_keys.push_back(BlockSetKey(prefix_, BlockGroupHex(file, block_id)));
    members.push_back(LeaseMember(file, block_id));
  }
  std::vector<Command> commands;
  commands.reserve(block_ids.size() * 2);
  for (std::size_t i = 0; i < block_ids.size(); ++i) {
    Command srem = Command::Of({"SREM"});
    srem.Arg(block_keys[i]).Arg(node_id);
    commands.push_back(std::move(srem));

    Command zrem = Command::Of({"ZREM"});
    zrem.Arg(lease_key).Arg(members[i]);
    commands.push_back(std::move(zrem));
  }
  co_return co_await RunChecked(commands);
}

Task<Result<std::vector<std::pair<std::uint32_t, std::string>>>> RedisIndexCache::BlockGroups(
    const Digest& file, std::uint64_t now_unix_ms) {
  (void)now_unix_ms;  // 过期由 Redis PEXPIRE 决定
  const std::string index_key = FileIndexKey(prefix_, FormatDigestHex(file));
  Command hgetall = Command::Of({"HGETALL"});
  hgetall.Arg(index_key);
  auto reply = co_await executor_->Execute(hgetall);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);

  std::vector<std::pair<std::uint32_t, std::string>> out;
  const auto items = reply->Items();
  if (items.size() % 2 != 0) co_return Error(UV_EPROTO);
  out.reserve(items.size() / 2);
  for (std::size_t i = 0; i < items.size(); i += 2) {
    const auto parsed = ParseU64(items[i].View());
    if (!parsed || *parsed > 0xFFFFFFFFull) co_return Error(UV_EPROTO);
    out.emplace_back(static_cast<std::uint32_t>(*parsed), std::string(items[i + 1].View()));
  }
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  co_return Result<std::vector<std::pair<std::uint32_t, std::string>>>(std::move(out));
}

Task<Result<std::vector<std::string>>> RedisIndexCache::GroupNodes(std::string_view group_hex) {
  const std::string block_key = BlockSetKey(prefix_, group_hex);
  Command smembers = Command::Of({"SMEMBERS"});
  smembers.Arg(block_key);
  auto reply = co_await executor_->Execute(smembers);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  std::vector<std::string> out;
  for (const auto& item : reply->Items()) out.emplace_back(item.View());
  std::sort(out.begin(), out.end());
  co_return Result<std::vector<std::string>>(std::move(out));
}

Task<Result<std::optional<std::uint64_t>>> RedisIndexCache::LeaseExpire(
    std::string_view node_id, const Digest& file, std::uint32_t block_id) {
  const std::string lease_key = LeaseKey(prefix_, node_id);
  const std::string member = LeaseMember(file, block_id);
  Command zscore = Command::Of({"ZSCORE"});
  zscore.Arg(lease_key).Arg(member);
  auto reply = co_await executor_->Execute(zscore);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  if (reply->type() != Reply::Type::kBulk) {
    co_return Result<std::optional<std::uint64_t>>(std::nullopt);
  }
  auto parsed = ParseU64(reply->View());
  if (!parsed) co_return Error(UV_EPROTO);
  co_return Result<std::optional<std::uint64_t>>(*parsed);
}

Task<Result<void>> RedisIndexCache::MarkMiss(const Digest& file, std::uint32_t ttl_ms,
                                             std::uint64_t now_unix_ms) {
  (void)now_unix_ms;
  const std::string miss_key = MissKey(prefix_, FormatDigestHex(file));
  Command set = Command::Of({"SET"});
  set.Arg(miss_key).Arg("1").Arg("PX").ArgInt(static_cast<std::int64_t>(ttl_ms));
  auto reply = co_await executor_->Execute(set);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<void>{};
}

Task<Result<bool>> RedisIndexCache::IsMiss(const Digest& file, std::uint64_t now_unix_ms) {
  (void)now_unix_ms;
  const std::string miss_key = MissKey(prefix_, FormatDigestHex(file));
  Command exists = Command::Of({"EXISTS"});
  exists.Arg(miss_key);
  auto reply = co_await executor_->Execute(exists);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return Result<bool>(reply->AsInt() != 0);
}

Task<Result<std::size_t>> RedisIndexCache::SweepExpired(std::string_view node_id,
                                                        std::uint64_t now_unix_ms,
                                                        std::size_t batch) {
  const std::string lease_key = LeaseKey(prefix_, node_id);
  const std::string max_score = std::to_string(now_unix_ms);
  Command range = Command::Of({"ZRANGEBYSCORE"});
  range.Arg(lease_key)
      .Arg("-inf")
      .Arg(max_score)
      .Arg("LIMIT")
      .ArgInt(0)
      .ArgInt(static_cast<std::int64_t>(batch));
  auto reply = co_await executor_->Execute(range);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  const auto members = reply->Items();
  if (members.empty()) co_return Result<std::size_t>(0);

  std::vector<std::string> member_text;
  std::vector<std::string> block_keys;  // 与 member_text 同下标；解析失败的行为空
  member_text.reserve(members.size());
  block_keys.reserve(members.size());
  for (const auto& member_reply : members) {
    member_text.emplace_back(member_reply.View());
    auto parsed = ParseLeaseMember(member_text.back());
    block_keys.push_back(parsed ? BlockSetKey(prefix_, BlockGroupHex(parsed->first, parsed->second))
                                : std::string());
  }
  std::vector<Command> commands;
  commands.reserve(members.size() * 2);
  for (std::size_t i = 0; i < member_text.size(); ++i) {
    if (!block_keys[i].empty()) {
      Command srem = Command::Of({"SREM"});
      srem.Arg(block_keys[i]).Arg(node_id);
      commands.push_back(std::move(srem));
    }
    Command zrem = Command::Of({"ZREM"});
    zrem.Arg(lease_key).Arg(member_text[i]);
    commands.push_back(std::move(zrem));
  }
  auto ran = co_await RunChecked(commands);
  if (!ran) co_return Error(ran.error());
  co_return Result<std::size_t>(members.size());
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS