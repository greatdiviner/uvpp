// uvpp - registry::RedisStore 实现。
//
// 这一层没有任何租约语义（那些在 `Core` 里），只有三件事：
//   1. 把 `PlanPut()/PlanErase()` 产出的 argv 变成 `Command`；
//   2. 把 `HGETALL` 的应答交给 `DecodeStoredRecordFields()`（WIRE=ON：只认 `v2`，5.92.0 起）；
//      WIRE=OFF 时仍拼成 `k=v` 文本交给 `DecodeRecord()`；
//   3. 把错误翻成 libuv 负码：应答是 error 一律 `UV_EIO`（Redis 侧的问题不是
//      调用方参数问题，不能伪装成 `UV_EINVAL`）。
//
// 只在 `UVPP_HAS_REDIS=1` 时编译。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry/redis_store.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uvpp/core/error.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/registry/wire_proto.h>
#endif

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {
namespace registry {

namespace {

store::redis::Command ToCommand(const PlannedCommand& planned) {
  store::redis::Command command = store::redis::Command::Of({std::string_view(planned.argv.front())});
  for (std::size_t i = 1; i < planned.argv.size(); ++i) command.Arg(planned.argv[i]);
  return command;
}

}  // namespace

Task<Result<store::redis::Reply>> ClientExecutor::Execute(const store::redis::Command& command) {
  if (!client_) co_return Error(UV_EINVAL);
  co_return co_await client_->Execute(command);
}

std::shared_ptr<RedisStore> RedisStore::CreateWithExecutor(
    std::shared_ptr<RedisCommandExecutor> executor, RegistryOptions options) {
  if (!executor) return nullptr;
  return std::shared_ptr<RedisStore>(new RedisStore(std::move(executor), std::move(options)));
}

std::shared_ptr<RedisStore> RedisStore::Create(std::shared_ptr<store::redis::Client> client,
                                              RegistryOptions options) {
  if (!client) return nullptr;
  return CreateWithExecutor(std::make_shared<ClientExecutor>(std::move(client)), std::move(options));
}

Task<Result<store::redis::Reply>> RedisStore::Exec(const store::redis::Command& command) {
  auto reply = co_await executor_->Execute(command);
  if (!reply) co_return Error(reply.error());
  if (reply.value().IsError()) co_return Error(UV_EIO);
  co_return reply.value();
}

Task<Result<void>> RedisStore::Run(const std::vector<PlannedCommand>& plan) {
  for (const auto& planned : plan) {
    if (planned.argv.empty()) co_return Error(UV_EINVAL);
    auto reply = co_await Exec(ToCommand(planned));
    if (!reply) co_return Error(reply.error());
  }
  co_return Result<void>{};
}

Task<Result<void>> RedisStore::Put(const NodeRecord& record, std::chrono::milliseconds ttl) {
  co_return co_await Run(PlanPut(record, ttl, options_));
}

Task<Result<std::optional<NodeRecord>>> RedisStore::Get(std::string_view node_id) {
  auto reply = co_await Exec(
      store::redis::Command::Of({"HGETALL"}).Arg(registry::NodeKey(options_, node_id)));
  if (!reply) co_return Error(reply.error());
  const auto& value = reply.value();
  if (value.type() != store::redis::Reply::Type::kArray) co_return Error(UV_EIO);
  const auto items = value.Items();
  if (items.empty()) co_return std::optional<NodeRecord>{};
  if (items.size() % 2 != 0) co_return Error(UV_EIO);

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  // 5.92.0 起读侧只有 `v2` 一条路（旧 `k=v` 读路径已删）：策略在
  // `DecodeStoredRecordFields()` 一处，未迁移的旧行回 `UV_EPROTO`。
  std::vector<std::string_view> fields;
  fields.reserve(items.size());
  for (const auto& item : items) fields.push_back(std::string_view(item.View()));
  auto decoded = DecodeStoredRecordFields(fields);
  if (!decoded) co_return Error(decoded.error());
  co_return decoded.value();
#else
  // OFF 构型：HGETALL 是 field/value 交替，拼回行式文本，交给与内存实现同一个解码器。
  std::string text;
  text.reserve(items.size() * 12);
  for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
    text.append(items[i].View());
    text.push_back('=');
    text.append(items[i + 1].View());
    text.push_back('\n');
  }
  auto decoded = DecodeRecord(text);
  if (!decoded) co_return Error(decoded.error());
  co_return std::optional<NodeRecord>{std::move(decoded.value())};
#endif
}

Task<Result<void>> RedisStore::Erase(const NodeRecord& record) {
  co_return co_await Run(PlanErase(record, options_));
}

Task<Result<void>> RedisStore::AddMember(std::string_view key, std::string_view member) {
  auto reply = co_await Exec(
      store::redis::Command::Of({"SADD"}).Arg(registry::SetKey(options_, key)).Arg(member));
  if (!reply) co_return Error(reply.error());
  co_return Result<void>{};
}

Task<Result<void>> RedisStore::RemoveMember(std::string_view key, std::string_view member) {
  auto reply = co_await Exec(
      store::redis::Command::Of({"SREM"}).Arg(registry::SetKey(options_, key)).Arg(member));
  if (!reply) co_return Error(reply.error());
  co_return Result<void>{};
}

Task<Result<std::vector<std::string>>> RedisStore::Members(std::string_view key) {
  auto reply =
      co_await Exec(store::redis::Command::Of({"SMEMBERS"}).Arg(registry::SetKey(options_, key)));
  if (!reply) co_return Error(reply.error());
  const auto& value = reply.value();
  if (value.type() != store::redis::Reply::Type::kArray) co_return Error(UV_EIO);

  std::vector<std::string> out;
  out.reserve(value.Items().size());
  for (const auto& item : value.Items()) out.emplace_back(item.View());
  co_return out;
}

Task<Result<void>> RedisStore::Publish(std::string_view channel, std::string_view payload) {
  auto reply =
      co_await Exec(store::redis::Command::Of({"PUBLISH"}).Arg(channel).Arg(payload));
  if (!reply) co_return Error(reply.error());
  co_return Result<void>{};
}

Result<std::shared_ptr<Registry>> CreateRedisRegistry(std::shared_ptr<store::redis::Client> client,
                                                      RegistryOptions options) {
  if (!client) return Result<std::shared_ptr<Registry>>{Error(UV_EINVAL)};
  return CreateRedisRegistryWithExecutor(std::make_shared<ClientExecutor>(std::move(client)),
                                        std::move(options));
}

Result<std::shared_ptr<Registry>> CreateRedisRegistryWithExecutor(
    std::shared_ptr<RedisCommandExecutor> executor, RegistryOptions options) {
  if (!executor) return Result<std::shared_ptr<Registry>>{Error(UV_EINVAL)};
  if (auto rc = options.Validate(); !rc) return Result<std::shared_ptr<Registry>>{Error(rc.error())};
  auto store = RedisStore::CreateWithExecutor(std::move(executor), options);
  return CreateRegistryWithStore(std::move(store), std::move(options));
}

}  // namespace registry
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
