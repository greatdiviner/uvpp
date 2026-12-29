// uvpp - pcdn::deploy::RedisTaskQueue 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/task_redis_queue.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uv.h>

#include <utility>

namespace uvpp {
namespace pcdn {
namespace deploy {
namespace {

using store::redis::Command;
using store::redis::CommandOutcome;
using store::redis::Reply;

bool ReplyFailed(const Reply& reply) { return reply.IsError(); }

}  // namespace

std::string TaskPullKey(std::string_view prefix, std::string_view node_id) {
  std::string out;
  out.reserve(prefix.size() + 12 + node_id.size());
  out.append(prefix);
  out.append(":pull:");
  out.append(node_id);
  return out;
}

std::string TaskLeaseKey(std::string_view prefix, std::string_view task_id) {
  std::string out;
  out.reserve(prefix.size() + 14 + task_id.size());
  out.append(prefix);
  out.append(":lease:");
  out.append(task_id);
  return out;
}

Task<Result<Reply>> ClientTaskRedisExecutor::Execute(const Command& command) {
  co_return co_await client_->Execute(command);
}

Task<Result<std::vector<CommandOutcome>>> ClientTaskRedisExecutor::Pipeline(
    std::span<const Command> commands) {
  auto batch = co_await client_->Pipeline(commands);
  if (!batch) co_return Error(batch.error());
  co_return Result<std::vector<CommandOutcome>>(std::move(batch->outcomes));
}

RedisTaskQueue::RedisTaskQueue(std::shared_ptr<TaskRedisExecutor> executor,
                               std::string key_prefix)
    : executor_(std::move(executor)), key_prefix_(std::move(key_prefix)) {}

Result<std::shared_ptr<RedisTaskQueue>> RedisTaskQueue::Create(
    std::shared_ptr<TaskRedisExecutor> executor, std::string key_prefix) {
  if (executor == nullptr) return Error(UV_EINVAL);
  if (key_prefix.empty()) return Error(UV_EINVAL);
  return std::shared_ptr<RedisTaskQueue>(
      new RedisTaskQueue(std::move(executor), std::move(key_prefix)));
}

Task<Result<void>> RedisTaskQueue::PushPull(std::string_view node_id,
                                            std::string_view task_id,
                                            std::uint32_t ttl_ms) {
  if (node_id.empty() || task_id.empty() || ttl_ms == 0) co_return Error(UV_EINVAL);
  const std::string key = TaskPullKey(key_prefix_, node_id);
  std::vector<Command> commands;
  commands.reserve(3);
  Command push = Command::Of({"LPUSH"});
  push.Arg(key).Arg(task_id);
  commands.push_back(std::move(push));
  Command expire = Command::Of({"PEXPIRE"});
  expire.Arg(key).ArgInt(static_cast<std::int64_t>(ttl_ms));
  commands.push_back(std::move(expire));
  Command trim = Command::Of({"LTRIM"});
  trim.Arg(key).ArgInt(0).ArgInt(static_cast<std::int64_t>(kTaskPullMaxLen - 1));
  commands.push_back(std::move(trim));
  auto outcomes = co_await executor_->Pipeline(commands);
  if (!outcomes) co_return Error(outcomes.error());
  if (outcomes->size() != commands.size()) co_return Error(UV_EPROTO);
  for (const CommandOutcome& outcome : *outcomes) {
    if (outcome.error != 0 || ReplyFailed(outcome.reply)) co_return Error(UV_EIO);
  }
  co_return Result<void>{};
}

Task<Result<std::optional<std::string>>> RedisTaskQueue::PopPull(std::string_view node_id) {
  if (node_id.empty()) co_return Error(UV_EINVAL);
  const std::string key = TaskPullKey(key_prefix_, node_id);
  Command rpop = Command::Of({"RPOP"});
  rpop.Arg(key);
  auto reply = co_await executor_->Execute(rpop);
  if (!reply) co_return Error(reply.error());
  if (ReplyFailed(*reply)) co_return Error(UV_EIO);
  if (reply->type() == Reply::Type::kNil || reply->type() == Reply::Type::kNilArray) {
    co_return std::optional<std::string>{};
  }
  if (reply->type() != Reply::Type::kBulk && reply->type() != Reply::Type::kStatus) {
    co_return Error(UV_EPROTO);
  }
  co_return std::optional<std::string>{std::string(reply->View())};
}

Task<Result<bool>> RedisTaskQueue::TryLease(std::string_view task_id, std::uint32_t ttl_ms,
                                            std::uint64_t /*now_ms*/) {
  if (task_id.empty() || ttl_ms == 0) co_return Error(UV_EINVAL);
  const std::string key = TaskLeaseKey(key_prefix_, task_id);
  Command set = Command::Of({"SET"});
  set.Arg(key).Arg("1").Arg("NX").Arg("PX").ArgInt(static_cast<std::int64_t>(ttl_ms));
  auto reply = co_await executor_->Execute(set);
  if (!reply) co_return Error(reply.error());
  if (ReplyFailed(*reply)) co_return Error(UV_EIO);
  if (reply->type() == Reply::Type::kNil) co_return false;  // 已有租约（NX 未生效）
  co_return reply->Is("OK");
}

Task<Result<bool>> RedisTaskQueue::RenewLease(std::string_view task_id, std::uint32_t ttl_ms,
                                              std::uint64_t /*now_ms*/) {
  if (task_id.empty() || ttl_ms == 0) co_return Error(UV_EINVAL);
  const std::string key = TaskLeaseKey(key_prefix_, task_id);
  Command set = Command::Of({"SET"});
  set.Arg(key).Arg("1").Arg("XX").Arg("PX").ArgInt(static_cast<std::int64_t>(ttl_ms));
  auto reply = co_await executor_->Execute(set);
  if (!reply) co_return Error(reply.error());
  if (ReplyFailed(*reply)) co_return Error(UV_EIO);
  if (reply->type() == Reply::Type::kNil) co_return false;  // 键不存在/已过期（XX 未生效）
  co_return reply->Is("OK");
}

Task<Result<bool>> RedisTaskQueue::LeaseAlive(std::string_view task_id,
                                              std::uint64_t /*now_ms*/) {
  if (task_id.empty()) co_return Error(UV_EINVAL);
  const std::string key = TaskLeaseKey(key_prefix_, task_id);
  Command exists = Command::Of({"EXISTS"});
  exists.Arg(key);
  auto reply = co_await executor_->Execute(exists);
  if (!reply) co_return Error(reply.error());
  if (ReplyFailed(*reply)) co_return Error(UV_EIO);
  if (reply->type() != Reply::Type::kInteger) co_return Error(UV_EPROTO);
  co_return reply->AsInt() > 0;
}

Task<Result<void>> RedisTaskQueue::ReleaseLease(std::string_view task_id) {
  if (task_id.empty()) co_return Error(UV_EINVAL);
  const std::string key = TaskLeaseKey(key_prefix_, task_id);
  Command del = Command::Of({"DEL"});
  del.Arg(key);
  auto reply = co_await executor_->Execute(del);
  if (!reply) co_return Error(reply.error());
  if (ReplyFailed(*reply)) co_return Error(UV_EIO);
  co_return Result<void>{};
}

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS