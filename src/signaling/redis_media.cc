// uvpp - signaling Redis 介质实现（`sig:session:*` / `sig:conn:*`）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/redis_media.h>

#if UVPP_HAS_REDIS

#include <uvpp/core/hash.h>
#include <uvpp/core/util.h>

#include <cstddef>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

namespace redis = store::redis;

// ---------------------------------------------------------------------------
// sig:session：一个脚本完成 HSET + PEXPIRE，省一次 RTT，也避免「写进去了但没 TTL」
// ---------------------------------------------------------------------------
//
// 字段顺序与 `PlanSessionSave()` 的 argv 顺序严格一致；改这里必须同时改两个解码处。
constexpr char kSessionSaveScript[] =
    "redis.call('HSET', KEYS[1], "
    "'peer_id', ARGV[1], 'session_id', ARGV[2], 'token_hash', ARGV[3], "
    "'issued_at_ms', ARGV[4], 'expires_at_ms', ARGV[5], 'revoked', ARGV[6], "
    "'tenant_id', ARGV[7], 'app_id', ARGV[8], 'device_id', ARGV[9], "
    "'platform', ARGV[10], 'region', ARGV[11], 'isp', ARGV[12], "
    "'endpoint_id', ARGV[13], 'endpoint_host', ARGV[14], 'endpoint_port', ARGV[15], "
    "'endpoint_transport', ARGV[16], 'endpoint_name', ARGV[17]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[18]) "
    "return 1";

// ---------------------------------------------------------------------------
// sig:conn：接管 / 续期 / 按 owner 释放，一律单脚本
// ---------------------------------------------------------------------------
constexpr char kConnClaimScript[] =
    "local prev = redis.call('HMGET', KEYS[1], 'connection_id', 'node', 'session_id') "
    "redis.call('HSET', KEYS[1], "
    "'connection_id', ARGV[1], 'session_id', ARGV[2], 'node', ARGV[3], "
    "'transport', ARGV[4], 'endpoint_id', ARGV[5], 'region', ARGV[6], "
    "'updated_ms', ARGV[7]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[8]) "
    "if prev[1] == false then prev[1] = '' end "
    "if prev[2] == false then prev[2] = '' end "
    "if prev[3] == false then prev[3] = '' end "
    "return {prev[1], prev[2], prev[3]}";

/// 认领 + 写路由。`KEYS[1]`=连接键、`KEYS[2]`=路由键；ARGV[1..8] 与认领脚本完全一致，
/// ARGV[9] 是路由的值（本节点 id）、ARGV[10] 是它的 TTL（毫秒）。
constexpr char kConnClaimWithRouteScript[] =
    "local prev = redis.call('HMGET', KEYS[1], 'connection_id', 'node', 'session_id') "
    "redis.call('HSET', KEYS[1], "
    "'connection_id', ARGV[1], 'session_id', ARGV[2], 'node', ARGV[3], "
    "'transport', ARGV[4], 'endpoint_id', ARGV[5], 'region', ARGV[6], "
    "'updated_ms', ARGV[7]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[8]) "
    "redis.call('SET', KEYS[2], ARGV[9], 'PX', ARGV[10]) "
    "if prev[1] == false then prev[1] = '' end "
    "if prev[2] == false then prev[2] = '' end "
    "if prev[3] == false then prev[3] = '' end "
    "return {prev[1], prev[2], prev[3]}";

/// 心跳续期：连接租约与路由租约各一段 CAS，一次往返做完。
/// ARGV[1]=connection_id、ARGV[2]=updated_ms、ARGV[3]=conn ttl、
/// ARGV[4]=路由值（本节点 id）、ARGV[5]=route ttl。返回 {conn 续没续上, 路由续没续上}。
constexpr char kConnTouchWithRouteScript[] =
    "local ok = 0 "
    "if redis.call('HGET', KEYS[1], 'connection_id') == ARGV[1] then "
    "redis.call('HSET', KEYS[1], 'updated_ms', ARGV[2]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[3]) ok = 1 end "
    "local route = 0 "
    "if redis.call('GET', KEYS[2]) == ARGV[4] then "
    "redis.call('PEXPIRE', KEYS[2], ARGV[5]) route = 1 end "
    "return {ok, route}";

constexpr char kConnTouchScript[] =
    "if redis.call('HGET', KEYS[1], 'connection_id') == ARGV[1] then "
    "redis.call('HSET', KEYS[1], 'updated_ms', ARGV[2]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[3]) "
    "return 1 end "
    "return 0";

constexpr char kConnReleaseScript[] =
    "if redis.call('HGET', KEYS[1], 'connection_id') == ARGV[1] then "
    "return redis.call('DEL', KEYS[1]) end "
    "return 0";

// ---------------------------------------------------------------------------
// sig:processed / sig:nonce：幂等与防重放
// ---------------------------------------------------------------------------
//
// 一次 Begin = 一次 EVAL：读状态 → 占位/回放。两个并发同名请求只可能有一个拿到 'new'，
// 靠的就是脚本内不再分片。nonce 用 `SET NX PX`：原子、单命令、无需脚本。
constexpr char kIdempotencyBeginScript[] =
    "local state = redis.call('HGET', KEYS[1], 'state') "
    "if state == false then "
    "redis.call('HSET', KEYS[1], 'state', 'inflight', 'result', '') "
    "redis.call('PEXPIRE', KEYS[1], ARGV[1]) "
    "return {'new', ''} end "
    "if state == 'inflight' then return {'inflight', ''} end "
    "local result = redis.call('HGET', KEYS[1], 'result') "
    "redis.call('PEXPIRE', KEYS[1], ARGV[2]) "
    "if result == false then result = '' end "
    "return {'duplicate', result}";

constexpr char kIdempotencyCommitScript[] =
    "redis.call('HSET', KEYS[1], 'state', 'done', 'result', ARGV[1]) "
    "redis.call('PEXPIRE', KEYS[1], ARGV[2]) "
    "return 1";

constexpr char kIdempotencyAbortScript[] =
    "return redis.call('DEL', KEYS[1])";

std::string FormatInt(std::int64_t value) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
  return std::string(buf);
}

std::string FormatMs(std::chrono::milliseconds value) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value.count()));
  return std::string(buf);
}

Result<void> RaiseIfError(const redis::Reply& reply) {
  if (reply.IsError()) {
    return Error(UV_EIO);
  }
  return Result<void>{};
}

/// `HGETALL` 的平铺数组 → map。类型不对直接视为坏值。
std::optional<std::map<std::string, std::string>> FlattenHash(const redis::Reply& reply) {
  if (reply.type() != redis::Reply::Type::kArray) {
    return std::nullopt;
  }
  const auto items = reply.Items();
  if (items.size() % 2 != 0) {
    return std::nullopt;
  }
  std::map<std::string, std::string> fields;
  for (std::size_t i = 0; i + 1 < items.size(); i += 2) {
    if (items[i].type() != redis::Reply::Type::kBulk ||
        items[i + 1].type() != redis::Reply::Type::kBulk) {
      return std::nullopt;
    }
    fields.emplace(std::string(items[i].View()), std::string(items[i + 1].View()));
  }
  return fields;
}

bool ParseI64(std::string_view text, std::int64_t* out) {
  if (text.empty() || out == nullptr) {
    return false;
  }
  std::int64_t value = 0;
  const char* begin = text.data();
  char* end = nullptr;
  value = std::strtoll(begin, &end, 10);
  if (end != begin + text.size()) {
    return false;
  }
  *out = value;
  return true;
}

std::string Field(const std::map<std::string, std::string>& fields, std::string_view name) {
  const auto it = fields.find(std::string(name));
  return it == fields.end() ? std::string() : it->second;
}

}  // namespace

// ---------------------------------------------------------------------------
// SignalingMediaKeys
// ---------------------------------------------------------------------------

std::string SignalingMediaKeys::Session(std::uint64_t session_id) const {
  char hex[32];
  std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(session_id));
  std::string key;
  key.reserve(prefix.size() + 9 + 16);
  key.append(prefix);
  key.append(":session:");
  key.append(hex);
  return key;
}

ClientId SignalingMediaKeys::ClientIdForPeer(std::string_view peer_id) const {
  const auto* data = reinterpret_cast<const std::byte*>(peer_id.data());
  auto digest =
      hash::Digest(hash::Algorithm::kSha256, std::span<const std::byte>(data, peer_id.size()));
  if (!digest || digest->size() < 8) {
    // 哈希端口失败（内存不足等）：退化成空 id，调用方会当成「不合法」跳过。
    return ClientId{};
  }
  // `hash::Digest` 返回的是原始字节（不是 hex 文本），直接抄前 8 字节。
  ClientId id;
  std::memcpy(id.bytes.data(), digest->data(), 8);
  return id;
}

std::string SignalingMediaKeys::ConnForPeer(std::string_view peer_id) const {
  return Conn(ClientIdForPeer(peer_id));
}

std::string SignalingMediaKeys::Conn(const ClientId& client) const {
  std::string key;
  key.reserve(prefix.size() + 6 + 16);
  key.append(prefix);
  key.append(":conn:");
  key.append(client.ToString());
  return key;
}

// ---------------------------------------------------------------------------
// sig:session
// ---------------------------------------------------------------------------

Task<Result<redis::Reply>> ClientSignalingRedisExecutor::Execute(const redis::Command& command) {
  co_return co_await client_->Execute(command);
}

redis::Command ToCommand(const PlannedRedisCommand& planned) {
  if (planned.argv.empty()) {
    return redis::Command{};
  }
  auto command = redis::Command::Of({std::string_view(planned.argv.front())});
  for (std::size_t i = 1; i < planned.argv.size(); ++i) {
    command.Arg(planned.argv[i]);
  }
  return command;
}

PlannedRedisCommand PlanSessionSave(std::string_view key, const AccessSessionRecord& record,
                                    std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(4 + 18);
  argv.emplace_back("EVAL");
  argv.emplace_back(kSessionSaveScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  // ARGV[1..17]：与会话脚本里的字段顺序一一对应。
  argv.push_back(record.peer_id);
  argv.push_back(FormatInt(static_cast<std::int64_t>(record.session_id)));
  argv.push_back(record.token_hash);
  argv.push_back(FormatInt(record.issued_at_ms));
  argv.push_back(FormatInt(record.expires_at_ms));
  argv.emplace_back(record.revoked ? "1" : "0");
  argv.push_back(record.tenant_id);
  argv.push_back(record.app_id);
  argv.push_back(record.device_id);
  argv.push_back(record.platform);
  argv.push_back(record.region);
  argv.push_back(record.isp);
  argv.push_back(record.observed_endpoint.endpoint_id);
  argv.push_back(record.observed_endpoint.host);
  argv.push_back(FormatInt(static_cast<std::int64_t>(record.observed_endpoint.port)));
  argv.push_back(FormatInt(static_cast<std::int64_t>(record.observed_endpoint.transport)));
  argv.push_back(record.observed_name);
  argv.push_back(FormatMs(ttl));
  return planned;
}

Result<AccessSessionRecord> DecodeSessionRecord(const redis::Reply& reply) {
  auto fields = FlattenHash(reply);
  if (!fields.has_value()) {
    return Error(UV_EIO);
  }
  if (fields->empty()) {
    // 键不存在（HGETALL 对空键返回空数组）——与内存实现的 `UV_ENOENT` 同义。
    return Error(UV_ENOENT);
  }
  const auto session_it = fields->find("session_id");
  if (session_it == fields->end()) {
    return Error(UV_EIO);
  }
  AccessSessionRecord record;
  std::int64_t session_id = 0;
  if (!ParseI64(session_it->second, &session_id)) {
    return Error(UV_EIO);
  }
  record.session_id = static_cast<std::uint64_t>(session_id);
  record.peer_id = Field(*fields, "peer_id");
  record.token_hash = Field(*fields, "token_hash");

  std::int64_t issued = 0;
  std::int64_t expires = 0;
  std::int64_t revoked = 0;
  if (ParseI64(Field(*fields, "issued_at_ms"), &issued)) {
    record.issued_at_ms = issued;
  }
  if (ParseI64(Field(*fields, "expires_at_ms"), &expires)) {
    record.expires_at_ms = expires;
  }
  if (ParseI64(Field(*fields, "revoked"), &revoked)) {
    record.revoked = revoked != 0;
  }
  record.tenant_id = Field(*fields, "tenant_id");
  record.app_id = Field(*fields, "app_id");
  record.device_id = Field(*fields, "device_id");
  record.platform = Field(*fields, "platform");
  record.region = Field(*fields, "region");
  record.isp = Field(*fields, "isp");
  record.observed_endpoint.endpoint_id = Field(*fields, "endpoint_id");
  record.observed_endpoint.host = Field(*fields, "endpoint_host");
  std::int64_t port = 0;
  if (ParseI64(Field(*fields, "endpoint_port"), &port)) {
    record.observed_endpoint.port = static_cast<std::uint32_t>(port);
  }
  std::int64_t transport = 0;
  if (ParseI64(Field(*fields, "endpoint_transport"), &transport)) {
    record.observed_endpoint.transport = static_cast<wire::TransportType>(transport);
  }
  record.observed_name = Field(*fields, "endpoint_name");
  return record;
}

std::shared_ptr<RedisAccessSessionStore> RedisAccessSessionStore::CreateWithExecutor(
    std::shared_ptr<SignalingRedisExecutor> executor, std::chrono::milliseconds ttl) {
  if (executor == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<RedisAccessSessionStore>(
      new RedisAccessSessionStore(std::move(executor), ttl));
}

std::shared_ptr<RedisAccessSessionStore> RedisAccessSessionStore::Create(
    std::shared_ptr<store::redis::Client> client, std::chrono::milliseconds ttl) {
  if (client == nullptr) {
    return nullptr;
  }
  return CreateWithExecutor(std::make_shared<ClientSignalingRedisExecutor>(std::move(client)), ttl);
}

Task<Result<void>> RedisAccessSessionStore::Save(std::string_view key,
                                                 const AccessSessionRecord& record) {
  const PlannedRedisCommand planned = PlanSessionSave(key, record, ttl_);
  const redis::Command command = ToCommand(planned);
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  co_return RaiseIfError(*reply);
}

Task<Result<AccessSessionRecord>> RedisAccessSessionStore::Load(std::string_view key) {
  auto reply = co_await executor_->Execute(redis::Command::Of({"HGETALL"}).Arg(key));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  co_return DecodeSessionRecord(*reply);
}

Task<Result<void>> RedisAccessSessionStore::Remove(std::string_view key) {
  auto reply = co_await executor_->Execute(redis::Command::Of({"DEL"}).Arg(key));
  if (!reply) {
    co_return Error(reply.error());
  }
  co_return RaiseIfError(*reply);
}

// ---------------------------------------------------------------------------
// sig:conn
// ---------------------------------------------------------------------------

std::shared_ptr<RedisConnRegistry> RedisConnRegistry::CreateWithExecutor(
    std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys,
    std::chrono::milliseconds ttl) {
  if (executor == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<RedisConnRegistry>(
      new RedisConnRegistry(std::move(executor), std::move(keys), ttl));
}

std::shared_ptr<RedisConnRegistry> RedisConnRegistry::Create(
    std::shared_ptr<store::redis::Client> client, SignalingMediaKeys keys,
    std::chrono::milliseconds ttl) {
  if (client == nullptr) {
    return nullptr;
  }
  return CreateWithExecutor(std::make_shared<ClientSignalingRedisExecutor>(std::move(client)),
                            std::move(keys), ttl);
}

PlannedRedisCommand PlanConnClaim(std::string_view key, const ConnIdentity& identity,
                                   std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(4 + 8);
  argv.emplace_back("EVAL");
  argv.emplace_back(kConnClaimScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  argv.push_back(identity.connection_id);
  argv.push_back(FormatInt(static_cast<std::int64_t>(identity.session_id)));
  argv.push_back(identity.node);
  argv.push_back(identity.transport);
  argv.push_back(identity.endpoint_id);
  argv.push_back(identity.region);
  argv.push_back(FormatInt(identity.updated_ms));
  argv.push_back(FormatMs(ttl));
  return planned;
}

PlannedRedisCommand PlanConnClaimWithRoute(std::string_view key, const ConnIdentity& identity,
                                               std::chrono::milliseconds ttl,
                                               std::string_view route_key,
                                               std::chrono::milliseconds route_ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(5 + 10);
  argv.emplace_back("EVAL");
  argv.emplace_back(kConnClaimWithRouteScript);
  argv.emplace_back("2");
  argv.emplace_back(key);
  argv.emplace_back(route_key);
  argv.push_back(identity.connection_id);
  argv.push_back(FormatInt(static_cast<std::int64_t>(identity.session_id)));
  argv.push_back(identity.node);
  argv.push_back(identity.transport);
  argv.push_back(identity.endpoint_id);
  argv.push_back(identity.region);
  argv.push_back(FormatInt(identity.updated_ms));
  argv.push_back(FormatMs(ttl));
  argv.push_back(identity.node);  // 路由的值就是本节点 id
  argv.push_back(FormatMs(route_ttl));
  return planned;
}

PlannedRedisCommand PlanConnTouch(std::string_view key, std::string_view connection_id,
                                  std::int64_t now_ms, std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(4 + 3);
  argv.emplace_back("EVAL");
  argv.emplace_back(kConnTouchScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  argv.emplace_back(connection_id);
  argv.push_back(FormatInt(now_ms));
  argv.push_back(FormatMs(ttl));
  return planned;
}

PlannedRedisCommand PlanConnTouchWithRoute(std::string_view key, std::string_view connection_id,
                                               std::int64_t now_ms,
                                               std::chrono::milliseconds ttl,
                                               std::string_view route_key,
                                               std::string_view route_node,
                                               std::chrono::milliseconds route_ttl) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(5 + 5);
  argv.emplace_back("EVAL");
  argv.emplace_back(kConnTouchWithRouteScript);
  argv.emplace_back("2");
  argv.emplace_back(key);
  argv.emplace_back(route_key);
  argv.emplace_back(connection_id);
  argv.push_back(FormatInt(now_ms));
  argv.push_back(FormatMs(ttl));
  argv.emplace_back(route_node);
  argv.push_back(FormatMs(route_ttl));
  return planned;
}

PlannedRedisCommand PlanConnRelease(std::string_view key, std::string_view connection_id) {
  PlannedRedisCommand planned;
  auto& argv = planned.argv;
  argv.reserve(4 + 1);
  argv.emplace_back("EVAL");
  argv.emplace_back(kConnReleaseScript);
  argv.emplace_back("1");
  argv.emplace_back(key);
  argv.emplace_back(connection_id);
  return planned;
}

Task<Result<ConnClaim>> RedisConnRegistry::Claim(const ClientId& client,
                                                 const ConnIdentity& identity) {
  const std::string key = keys_.Conn(client);
  const PlannedRedisCommand planned = PlanConnClaim(key, identity, ttl_);
  const redis::Command command = ToCommand(planned);

  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  const auto items = reply->Items();
  ConnClaim claim;
  if (items.size() == 3) {
    claim.previous_connection_id = std::string(items[0].View());
    claim.previous_node = std::string(items[1].View());
    claim.previous_session_id = std::string(items[2].View());
  }
  // 前主就是自己（同一连接重复认领）不算接管，否则每次重连都会误发 KickNotify。
  claim.taken_over = !claim.previous_connection_id.empty() &&
                     claim.previous_connection_id != identity.connection_id;
  co_return claim;
}

Task<Result<ConnClaim>> RedisConnRegistry::ClaimWithRoute(const ClientId& client,
                                                          const ConnIdentity& identity,
                                                          std::string_view route_key,
                                                          std::chrono::milliseconds route_ttl) {
  const std::string key = keys_.Conn(client);
  const PlannedRedisCommand planned = PlanConnClaimWithRoute(key, identity, ttl_, route_key, route_ttl);
  const redis::Command command = ToCommand(planned);

  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  const auto items = reply->Items();
  ConnClaim claim;
  if (items.size() == 3) {
    claim.previous_connection_id = std::string(items[0].View());
    claim.previous_node = std::string(items[1].View());
    claim.previous_session_id = std::string(items[2].View());
  }
  claim.taken_over = !claim.previous_connection_id.empty() &&
                     claim.previous_connection_id != identity.connection_id;
  co_return claim;
}

Task<Result<ConnTouch>> RedisConnRegistry::TouchWithRoute(const ClientId& client,
                                                          std::string_view connection_id,
                                                          std::int64_t now_ms,
                                                          std::string_view route_key,
                                                          std::string_view route_node,
                                                          std::chrono::milliseconds route_ttl) {
  const std::string key = keys_.Conn(client);
  const PlannedRedisCommand planned =
      PlanConnTouchWithRoute(key, connection_id, now_ms, ttl_, route_key, route_node, route_ttl);
  const redis::Command command = ToCommand(planned);

  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  const auto items = reply->Items();
  ConnTouch touch;
  touch.route_merged = true;
  if (items.size() >= 2) {
    touch.connection = items[0].AsInt() != 0;
    touch.route = items[1].AsInt() != 0;
  }
  co_return touch;
}

Task<Result<bool>> RedisConnRegistry::Touch(const ClientId& client, std::string_view connection_id,
                                            std::int64_t now_ms) {
  const std::string key = keys_.Conn(client);
  const PlannedRedisCommand planned = PlanConnTouch(key, connection_id, now_ms, ttl_);
  const redis::Command command = ToCommand(planned);

  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply->type() == redis::Reply::Type::kInteger && reply->AsInt() != 0;
}

Task<Result<bool>> RedisConnRegistry::ReleaseIfOwner(const ClientId& client,
                                                     std::string_view connection_id) {
  const std::string key = keys_.Conn(client);
  const PlannedRedisCommand planned = PlanConnRelease(key, connection_id);
  const redis::Command command = ToCommand(planned);

  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply->type() == redis::Reply::Type::kInteger && reply->AsInt() != 0;
}

Task<Result<ConnIdentity>> RedisConnRegistry::Lookup(const ClientId& client) {
  auto reply = co_await executor_->Execute(redis::Command::Of({"HGETALL"}).Arg(keys_.Conn(client)));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    co_return Error(UV_EIO);
  }
  auto fields = FlattenHash(*reply);
  if (!fields.has_value()) {
    co_return Error(UV_EIO);
  }
  if (fields->empty()) {
    co_return Error(UV_ENOENT);
  }
  ConnIdentity identity;
  identity.connection_id = Field(*fields, "connection_id");
  identity.node = Field(*fields, "node");
  identity.transport = Field(*fields, "transport");
  identity.endpoint_id = Field(*fields, "endpoint_id");
  identity.region = Field(*fields, "region");
  std::int64_t session_id = 0;
  if (ParseI64(Field(*fields, "session_id"), &session_id)) {
    identity.session_id = static_cast<std::uint64_t>(session_id);
  }
  std::int64_t updated_ms = 0;
  if (ParseI64(Field(*fields, "updated_ms"), &updated_ms)) {
    identity.updated_ms = updated_ms;
  }
  co_return identity;
}

// ---------------------------------------------------------------------------
// ConnLease
// ---------------------------------------------------------------------------

std::shared_ptr<ConnLease> ConnLease::Create(std::shared_ptr<RedisConnRegistry> registry,
                                             ConnLeaseOptions options) {
  if (registry == nullptr) {
    return nullptr;
  }
  return std::shared_ptr<ConnLease>(new ConnLease(std::move(registry), std::move(options)));
}

Task<Result<ConnClaim>> ConnLease::OnRegistered(std::string_view peer_id,
                                                std::string_view connection_id,
                                                std::uint64_t session_id, std::string_view transport,
                                                std::int64_t now_ms) {
  ConnIdentity identity;
  identity.connection_id = std::string(connection_id);
  identity.session_id = session_id;
  identity.node = options_.node;
  identity.transport = std::string(transport);
  identity.endpoint_id = options_.endpoint_id;
  identity.region = options_.region;
  identity.updated_ms = now_ms;

  const ClientId client = registry_->keys().ClientIdForPeer(peer_id);
  if (!client.valid()) {
    co_return Error(UV_EINVAL);
  }
  // 合并路径：认领与写路由是同一条 `EVAL`，不存在"路由生效但租约没生效"的窗口。
  // 这里刻意写成 if/else 而不是 `?: + co_await`：GCC 11 对协程里的条件表达式里的
  // co_await 会报 internal compiler error（第十九片已经踩过一次，见通道同款注释）。
  Result<ConnClaim> claim = Error(UV_EIO);
  if (options_.route_merged()) {
    const std::string route_key = options_.route_key_prefix + std::string(peer_id);
    claim = co_await registry_->ClaimWithRoute(client, identity, route_key, options_.route_ttl);
  } else {
    claim = co_await registry_->Claim(client, identity);
  }
  if (!claim) {
    co_return Error(claim.error());
  }
  stats_.claims += 1;
  if (options_.route_merged()) {
    stats_.route_writes += 1;
  }
  if (claim->taken_over) {
    stats_.takeovers += 1;
    if (options_.kick) {
      options_.kick(claim->previous_node, claim->previous_connection_id);
    }
  }
  co_return *claim;
}

Task<Result<ConnTouch>> ConnLease::OnHeartbeat(std::string_view peer_id,
                                                std::string_view connection_id,
                                                std::int64_t now_ms) {
  const ClientId client = registry_->keys().ClientIdForPeer(peer_id);
  if (!client.valid()) {
    co_return Error(UV_EINVAL);
  }
  // 合并模式：连接租约与路由租约在同一条脚本里各做一次 CAS。分开两条时会出现
  // "租约按这次的结论续了、路由按上一次的结论判断"的撕裂，重连风暴里很难复现但一定存在。
  if (options_.route_merged()) {
    const std::string route_key = options_.route_key_prefix + std::string(peer_id);
    auto touch = co_await registry_->TouchWithRoute(client, connection_id, now_ms, route_key,
                                                    options_.node, options_.route_ttl);
    if (!touch) {
      co_return Error(touch.error());
    }
    if (touch->connection) {
      stats_.touches += 1;
    } else {
      stats_.touch_misses += 1;
    }
    if (touch->route) {
      stats_.route_writes += 1;
    }
    co_return *touch;
  }
  auto touched = co_await registry_->Touch(client, connection_id, now_ms);
  if (!touched) {
    co_return Error(touched.error());
  }
  ConnTouch touch;
  if (*touched) {
    stats_.touches += 1;
  } else {
    // 已被接管：本连接的心跳不再续期，路由仍指向新连接。
    stats_.touch_misses += 1;
  }
  touch.connection = *touched;
  co_return touch;
}

Task<Result<bool>> ConnLease::OnClosed(std::string_view peer_id, std::string_view connection_id) {
  const ClientId client = registry_->keys().ClientIdForPeer(peer_id);
  if (!client.valid()) {
    co_return Error(UV_EINVAL);
  }
  auto removed = co_await registry_->ReleaseIfOwner(client, connection_id);
  if (!removed) {
    co_return Error(removed.error());
  }
  if (*removed) {
    stats_.releases += 1;
  } else {
    // 旧断开事件不得删新路由（PLAN-SIGNALING §14.5 验收点 7）。
    stats_.release_skipped += 1;
  }
  co_return *removed;
}

// ---------------------------------------------------------------------------
// sig:processed / sig:nonce
// ---------------------------------------------------------------------------

PlannedRedisCommand PlanIdempotencyBegin(std::string_view key,
                                         std::chrono::milliseconds in_flight_ttl,
                                         std::chrono::milliseconds processed_ttl) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("EVAL");
  planned.argv.emplace_back(kIdempotencyBeginScript);
  planned.argv.emplace_back("1");
  planned.argv.emplace_back(key);
  planned.argv.emplace_back(FormatMs(in_flight_ttl));
  planned.argv.emplace_back(FormatMs(processed_ttl));
  return planned;
}

PlannedRedisCommand PlanIdempotencyCommit(std::string_view key, std::string_view result,
                                          std::chrono::milliseconds processed_ttl) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("EVAL");
  planned.argv.emplace_back(kIdempotencyCommitScript);
  planned.argv.emplace_back("1");
  planned.argv.emplace_back(key);
  planned.argv.emplace_back(result);
  planned.argv.emplace_back(FormatMs(processed_ttl));
  return planned;
}

PlannedRedisCommand PlanIdempotencyAbort(std::string_view key) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("EVAL");
  planned.argv.emplace_back(kIdempotencyAbortScript);
  planned.argv.emplace_back("1");
  planned.argv.emplace_back(key);
  return planned;
}

PlannedRedisCommand PlanNonceRemember(std::string_view key, std::chrono::milliseconds ttl) {
  PlannedRedisCommand planned;
  planned.argv.emplace_back("SET");
  planned.argv.emplace_back(key);
  planned.argv.emplace_back("1");
  planned.argv.emplace_back("NX");
  planned.argv.emplace_back("PX");
  planned.argv.emplace_back(FormatMs(ttl));
  return planned;
}

std::shared_ptr<RedisIdempotencyStore> RedisIdempotencyStore::CreateWithExecutor(
    std::shared_ptr<SignalingRedisExecutor> executor, ReliabilityKeys keys,
    RedisReliabilityOptions options) {
  if (executor == nullptr) return nullptr;
  return std::shared_ptr<RedisIdempotencyStore>(
      new RedisIdempotencyStore(std::move(executor), std::move(keys), options));
}

std::shared_ptr<RedisIdempotencyStore> RedisIdempotencyStore::Create(
    std::shared_ptr<store::redis::Client> client, ReliabilityKeys keys,
    RedisReliabilityOptions options) {
  if (client == nullptr) return nullptr;
  return CreateWithExecutor(std::make_shared<ClientSignalingRedisExecutor>(std::move(client)),
                            std::move(keys), options);
}

Task<Result<IdempotencyDecision>> RedisIdempotencyStore::Begin(std::string_view client_msg_id,
                                                         std::uint64_t now_ms) {
  const std::string key = keys_.Processed(client_msg_id);
  PlannedRedisCommand planned =
      PlanIdempotencyBegin(key, options_.in_flight_ttl, options_.processed_ttl);
  auto reply = co_await executor_->Execute(ToCommand(planned));
  if (!reply) co_return Error(reply.error());
  if (reply->type() == redis::Reply::Type::kError) co_return Error(UV_EIO);
  const auto items = reply->Items();
  if (items.size() != 2) co_return Error(UV_EIO);

  IdempotencyDecision decision;
  const std::string_view state = items[0].View();
  if (state == "new") {
    decision.state = IdempotencyState::kNew;
    decision.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.in_flight_ttl.count());
    ++stats_.begun;
  } else if (state == "inflight") {
    decision.state = IdempotencyState::kInFlight;
    decision.retry_after_ms = static_cast<std::uint32_t>(
        std::max<std::int64_t>(1, options_.in_flight_ttl.count() / 2));
    ++stats_.in_flight;
  } else if (state == "duplicate") {
    decision.state = IdempotencyState::kDuplicate;
    decision.result = std::string(items[1].View());
    decision.expires_at_ms = now_ms + static_cast<std::uint64_t>(options_.processed_ttl.count());
    ++stats_.duplicates;
  } else {
    co_return Error(UV_EIO);
  }
  co_return decision;
}

Task<Result<void>> RedisIdempotencyStore::Commit(std::string_view client_msg_id,
                                                 std::string result, std::uint64_t /*now_ms*/) {
  const std::string key = keys_.Processed(client_msg_id);
  PlannedRedisCommand planned =
      PlanIdempotencyCommit(key, result, options_.processed_ttl);
  auto reply = co_await executor_->Execute(ToCommand(planned));
  if (!reply) co_return Error(reply.error());
  if (reply->type() == redis::Reply::Type::kError) co_return Error(UV_EIO);
  ++stats_.committed;
  co_return Result<void>{};
}

Task<Result<void>> RedisIdempotencyStore::Abort(std::string_view client_msg_id) {
  const std::string key = keys_.Processed(client_msg_id);
  PlannedRedisCommand planned = PlanIdempotencyAbort(key);
  auto reply = co_await executor_->Execute(ToCommand(planned));
  if (!reply) co_return Error(reply.error());
  if (reply->type() == redis::Reply::Type::kError) co_return Error(UV_EIO);
  ++stats_.aborted;
  co_return Result<void>{};
}

Task<Result<bool>> RedisIdempotencyStore::RememberNonce(std::string_view nonce_hex,
                                                        std::uint64_t /*now_ms*/) {
  const std::string key = keys_.Nonce(nonce_hex);
  PlannedRedisCommand planned = PlanNonceRemember(key, options_.nonce_ttl);
  auto reply = co_await executor_->Execute(ToCommand(planned));
  if (!reply) co_return Error(reply.error());
  if (reply->type() == redis::Reply::Type::kError) co_return Error(UV_EIO);
  const bool fresh = reply->type() == redis::Reply::Type::kStatus;
  if (fresh) {
    ++stats_.nonce_accepted;
  } else {
    ++stats_.nonce_replays;
  }
  co_return fresh;
}

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
