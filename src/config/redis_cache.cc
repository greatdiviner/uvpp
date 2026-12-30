// uvpp - config::RedisConfigCache 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/config/redis_cache.h>

#include <uvpp/config/options.h>
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
#include <uvpp/config/wire_proto.h>
#endif

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>
#endif

#include <utility>
#include <vector>

namespace uvpp {
namespace config {
namespace {

constexpr std::uint32_t kRevisionTtlMs = 0;             // revision 键不设 TTL：它是投影的判据
constexpr std::uint32_t kDocTtlMs = 10 * 60 * 1000;     // 文档 10 分钟自然过期，防冷键堆积

// ---------------------------------------------------------------------------
// 投影值的编解码分派（P2）：UVPP_WIRE_PROTOBUF=ON 时写新编码、读两种编码都收。
// 公开的 EncodeCacheValue/DecodeCacheValue 保持旧文本契约不变（有测试直接钉它）。
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
constexpr bool kWireProto = true;
#else
constexpr bool kWireProto = false;
#endif

/// 写投影用：WIRE=ON 时只有 protobuf 新编码（带 0x00 前缀），失败返回错误、调用方跳过这次投影写；
/// WIRE=OFF 时写旧文本。5.92.0 起不再"失败退回旧文本"——旧文本已没人认，写进去等于脏缓存。
Result<std::string> EncodeProjectionValue(const ConfigEntry& entry, std::uint64_t current) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  if (auto encoded = EncodeCacheValueProto(entry, current)) {
    return Result<std::string>{std::move(encoded.value())};
  } else {
    return Result<std::string>{Error(encoded.error())};
  }
#else
  static_cast<void>(kWireProto);
  return Result<std::string>{EncodeCacheValue(entry, current)};
#endif
}

/// 读投影用：5.92.0 起 WIRE=ON 只认带 `0x00` 前缀的 protobuf 值；旧文本值返回 `UV_EPROTO`
/// （`RedisConfigCache::Get` 当未命中处理：删键、回源、回填）。WIRE=OFF 仍读旧文本。
Result<ConfigEntry> DecodeProjectionValue(std::string_view ns, std::string_view key,
                                          std::string_view value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  if (value.empty() || value.front() != kProtoValuePrefix) return Result<ConfigEntry>{Error(UV_EPROTO)};
  return DecodeCacheValueProto(ns, key, value);
#else
  static_cast<void>(kWireProto);
  return DecodeCacheValue(ns, key, value);
#endif
}

std::optional<std::uint64_t> ParseU64(std::string_view text) {
  if (text.empty()) return std::nullopt;
  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return std::nullopt;
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

/// 只解出头部中间那个字段（写入投影时的当前 revision），用于判新。
std::optional<std::uint64_t> DecodeCacheStamp(std::string_view value) {
  const auto eol = value.find('\n');
  const auto header = value.substr(0, eol);
  const auto first = header.find(' ');
  if (first == std::string_view::npos) return std::nullopt;
  const auto rest = header.substr(first + 1);
  const auto second = rest.find(' ');
  if (second == std::string_view::npos) return std::nullopt;
  return ParseU64(rest.substr(0, second));
}

/// 判新用：WIRE=ON 只认 protobuf 值（旧文本值 → nullopt → 当未命中回源）。
std::optional<std::uint64_t> DecodeProjectionStamp(std::string_view value) {
#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF
  if (value.empty() || value.front() != kProtoValuePrefix) return std::nullopt;
  auto stamp = DecodeCacheStampProto(value);
  if (!stamp) return std::nullopt;
  return stamp.value();
#else
  return DecodeCacheStamp(value);
#endif
}

}  // namespace

std::string CacheRevisionKey(std::string_view prefix, std::string_view ns) {
  std::string out(prefix);
  out.append(":rev:");
  out.append(ns);
  return out;
}

std::string CacheDocKey(std::string_view prefix, std::string_view ns, std::string_view key) {
  std::string out(prefix);
  out.append(":doc:");
  out.append(ns);
  out.push_back(':');
  out.append(key);
  return out;
}

std::string CacheChannel(std::string_view prefix, std::string_view ns) {
  std::string out(prefix);
  out.append(":chan:");
  out.append(ns);
  return out;
}

std::string EncodeCacheValue(const ConfigEntry& entry, std::uint64_t current_revision) {
  std::string out;
  out.append(std::to_string(entry.revision));
  out.push_back(' ');
  out.append(std::to_string(current_revision));
  out.push_back(' ');
  out.append(std::to_string(entry.schema_ver));
  out.push_back('\n');
  out.append(entry.doc);
  return out;
}

Result<ConfigEntry> DecodeCacheValue(std::string_view ns, std::string_view key,
                                     std::string_view value) {
  const auto eol = value.find('\n');
  if (eol == std::string_view::npos) return Result<ConfigEntry>{Error(UV_EINVAL)};
  const auto header = value.substr(0, eol);
  const auto first = header.find(' ');
  if (first == std::string_view::npos) return Result<ConfigEntry>{Error(UV_EINVAL)};
  const auto rest = header.substr(first + 1);
  const auto second = rest.find(' ');
  if (second == std::string_view::npos) return Result<ConfigEntry>{Error(UV_EINVAL)};
  const auto revision = ParseU64(header.substr(0, first));
  const auto schema = ParseU64(rest.substr(second + 1));
  if (!revision || !schema) return Result<ConfigEntry>{Error(UV_EINVAL)};

  ConfigEntry entry;
  entry.ns.assign(ns);
  entry.key.assign(key);
  entry.revision = *revision;
  entry.schema_ver = static_cast<std::uint32_t>(*schema);
  entry.doc.assign(value.substr(eol + 1));
  return Result<ConfigEntry>{std::move(entry)};
}

RedisConfigCache::RedisConfigCache(std::shared_ptr<ConfigService> inner,
                                   std::shared_ptr<RedisCacheExecutor> executor,
                                   ConfigOptions options)
    : inner_(std::move(inner)), executor_(std::move(executor)), options_(std::move(options)) {
  if (!options_.key_prefix.empty() && options_.key_prefix.back() == ':') {
    options_.key_prefix.pop_back();  // 允许用户写成 "uvpp:config:"，拼出来不会双冒号
  }
}

Task<void> RedisConfigCache::Sync(std::string_view ns, std::uint64_t revision,
                                  std::span<const std::string> changed) {
  if (!executor_) co_return;
  const auto prefix = options_.key_prefix;
  auto set = co_await executor_->Set(CacheRevisionKey(prefix, ns), std::to_string(revision),
                                     kRevisionTtlMs);
  static_cast<void>(set);  // 投影失败只影响下一次命不命中

  std::string payload = "rev ";
  payload.append(std::to_string(revision));
  payload.push_back(' ');
  if (changed.empty()) {
    payload.push_back('-');
  } else {
    for (std::size_t i = 0; i < changed.size(); ++i) {
      if (i != 0) payload.push_back(',');
      payload.append(changed[i]);
    }
  }
  auto published = co_await executor_->Publish(CacheChannel(prefix, ns), payload);
  static_cast<void>(published);
  co_return;
}

Task<Result<std::uint64_t>> RedisConfigCache::Publish(std::string_view ns,
                                                      std::span<const ConfigEntry> entries,
                                                      PublishOptions options) {
  auto revision = co_await inner_->Publish(ns, entries, std::move(options));
  if (!revision) co_return Error(revision.error());

  const auto prefix = options_.key_prefix;
  std::vector<std::string> changed;
  changed.reserve(entries.size());
  for (const auto& entry : entries) {
    ConfigEntry written = entry;
    written.revision = revision.value();
    if (auto encoded = EncodeProjectionValue(written, revision.value())) {
      auto set = co_await executor_->Set(CacheDocKey(prefix, ns, entry.key), encoded.value(), kDocTtlMs);
      static_cast<void>(set);
    }
    changed.push_back(entry.key);
  }
  co_await Sync(ns, revision.value(), changed);
  co_return revision.value();
}

Task<Result<std::uint64_t>> RedisConfigCache::Delete(std::string_view ns,
                                                     std::span<const std::string> keys,
                                                     PublishOptions options) {
  auto revision = co_await inner_->Delete(ns, keys, std::move(options));
  if (!revision) co_return Error(revision.error());

  const auto prefix = options_.key_prefix;
  std::vector<std::string> removed;
  for (const auto& key : keys) {
    auto del = co_await executor_->Del(CacheDocKey(prefix, ns, key));
    static_cast<void>(del);
    removed.push_back(key);
  }
  co_await Sync(ns, revision.value(), removed);
  co_return revision.value();
}

Task<Result<std::uint64_t>> RedisConfigCache::Rollback(std::string_view ns,
                                                       std::uint64_t to_revision,
                                                       std::string note) {
  auto revision = co_await inner_->Rollback(ns, to_revision, std::move(note));
  if (!revision) co_return Error(revision.error());
  // 回滚会改一批键，逐键失效交给下一次 `Get` 回源（这里不发 changed 列表，
  // 正是为了让订阅者退回"只认 revision、自己回查"的语义）。
  co_await Sync(ns, revision.value(), std::span<const std::string>());
  co_return revision.value();
}

Task<Result<std::uint64_t>> RedisConfigCache::CurrentRevision(std::string_view ns) {
  if (auto cached = co_await executor_->Get(CacheRevisionKey(options_.key_prefix, ns))) {
    if (cached.value()) {
      if (const auto parsed = ParseU64(*cached.value())) co_return *parsed;
    }
  }
  co_return co_await inner_->CurrentRevision(ns);
}

Task<Result<std::vector<ConfigEntry>>> RedisConfigCache::Fetch(std::string_view ns,
                                                               std::uint64_t since_revision,
                                                               std::size_t limit) {
  co_return co_await inner_->Fetch(ns, since_revision, limit);
}

Task<Result<std::optional<ConfigEntry>>> RedisConfigCache::Get(std::string_view ns,
                                                              std::string_view key) {
  const auto prefix = options_.key_prefix;
  auto cached = co_await executor_->Get(CacheDocKey(prefix, ns, key));
  if (cached && cached.value()) {
    auto decoded = DecodeProjectionValue(ns, key, *cached.value());
    if (decoded) {
      // 与 cfg:rev 比对（比的是"写入投影时的当前版本"，不是文档自己的版本）：
      // 投影落后于权威时不能当真，否则"写权威成功、写投影失败"会留下永远新鲜的旧文档。
      auto current = co_await executor_->Get(CacheRevisionKey(prefix, ns));
      auto stamp = DecodeProjectionStamp(*cached.value());
      bool fresh = false;
      if (current && current.value() && stamp) {
        const auto rev = ParseU64(*current.value());
        fresh = rev && *rev == *stamp;
      }
      if (fresh) co_return std::optional<ConfigEntry>{std::move(decoded.value())};
    }
    auto del = co_await executor_->Del(CacheDocKey(prefix, ns, key));
    static_cast<void>(del);
  }

  auto authoritative = co_await inner_->Get(ns, key);
  if (!authoritative) co_return Error(authoritative.error());
  if (authoritative.value()) {
    std::uint64_t current = authoritative.value()->revision;
    auto cached_rev = co_await executor_->Get(CacheRevisionKey(prefix, ns));
    if (cached_rev && cached_rev.value()) {
      if (auto parsed = ParseU64(*cached_rev.value())) current = *parsed;
    } else {
      auto now = co_await inner_->CurrentRevision(ns);
      if (now) current = now.value();
    }
    if (auto encoded = EncodeProjectionValue(*authoritative.value(), current)) {
      auto set = co_await executor_->Set(CacheDocKey(prefix, ns, key), encoded.value(), kDocTtlMs);
      static_cast<void>(set);
    }
  }
  co_return authoritative;
}

Task<Result<std::vector<ConfigEntry>>> RedisConfigCache::Snapshot(std::string_view ns,
                                                                  const NodeIdentity& who) {
  co_return co_await inner_->Snapshot(ns, who);
}

Task<Result<void>> RedisConfigCache::PutOverride(const ConfigOverride& override) {
  co_return co_await inner_->PutOverride(override);
}

Task<Result<void>> RedisConfigCache::RemoveOverride(std::string_view ns, std::string_view key) {
  co_return co_await inner_->RemoveOverride(ns, key);
}

Result<SubscriptionId> RedisConfigCache::Subscribe(std::string_view ns, ConfigEventHandler handler) {
  return inner_->Subscribe(ns, std::move(handler));
}

Result<void> RedisConfigCache::Unsubscribe(SubscriptionId id) { return inner_->Unsubscribe(id); }

Result<std::shared_ptr<ConfigService>> AttachRedisCache(
    std::shared_ptr<ConfigService> inner, std::shared_ptr<RedisCacheExecutor> executor,
    ConfigOptions options) {
  if (!inner) return Result<std::shared_ptr<ConfigService>>{Error(UV_EINVAL)};
  if (!executor) return Result<std::shared_ptr<ConfigService>>{std::move(inner)};
  if (auto rc = options.Validate(); !rc) {
    return Result<std::shared_ptr<ConfigService>>{Error(rc.error())};
  }
  return Result<std::shared_ptr<ConfigService>>{std::shared_ptr<ConfigService>(
      new RedisConfigCache(std::move(inner), std::move(executor), std::move(options)))};
}

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

namespace {

class ClientCacheExecutor final : public RedisCacheExecutor {
 public:
  explicit ClientCacheExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}

  Task<Result<std::optional<std::string>>> Get(std::string key) override {
    auto reply = co_await client_->Execute(store::redis::Command::Of({"GET"}).Arg(key));
    if (!reply) co_return Error(reply.error());
    if (reply.value().type() != store::redis::Reply::Type::kBulk) {
      co_return std::optional<std::string>{};
    }
    co_return std::optional<std::string>{std::string(reply.value().View())};
  }

  Task<Result<void>> Set(std::string key, std::string value, std::uint32_t ttl_ms) override {
    auto command = store::redis::Command::Of({"SET"});
    command.Arg(key).Arg(value);
    if (ttl_ms != 0) command.Arg("PX").ArgInt(static_cast<std::int64_t>(ttl_ms));
    auto reply = co_await client_->Execute(command);
    if (!reply) co_return Error(reply.error());
    if (reply.value().IsError()) co_return Error(UV_EIO);
    co_return Result<void>{};
  }

  Task<Result<void>> Del(std::string key) override {
    auto reply = co_await client_->Execute(store::redis::Command::Of({"DEL"}).Arg(key));
    if (!reply) co_return Error(reply.error());
    if (reply.value().IsError()) co_return Error(UV_EIO);
    co_return Result<void>{};
  }

  Task<Result<void>> Publish(std::string channel, std::string payload) override {
    auto command = store::redis::Command::Of({"PUBLISH"});
    command.Arg(channel).Arg(payload);
    auto reply = co_await client_->Execute(command);
    if (!reply) co_return Error(reply.error());
    if (reply.value().IsError()) co_return Error(UV_EIO);
    co_return Result<void>{};
  }

 private:
  std::shared_ptr<store::redis::Client> client_;
};

}  // namespace

std::shared_ptr<RedisCacheExecutor> MakeRedisCacheExecutor(
    std::shared_ptr<store::redis::Client> client) {
  if (!client) return nullptr;
  return std::make_shared<ClientCacheExecutor>(std::move(client));
}

#endif  // UVPP_HAS_REDIS

}  // namespace config
}  // namespace uvpp
