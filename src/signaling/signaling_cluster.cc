// uvpp - signaling 集群化（S6）实现。
//
// 设计边界见 include/uvpp/signaling/signaling_cluster.h。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signaling_cluster.h>

#include <uvpp/core/error.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 键名
// ---------------------------------------------------------------------------

std::string ClusterKeys::Route(const ClientId& client) const {
  std::string key;
  key.reserve(prefix.size() + 12 + 16);
  key.append(prefix);
  key.append(":route:");
  key.append(client.ToString());
  return key;
}

std::string ClusterKeys::Bus(std::string_view node) const {
  std::string key;
  key.reserve(prefix.size() + 5 + node.size());
  key.append(prefix);
  key.append(":bus:");
  key.append(node);
  return key;
}

std::string ClusterKeys::Offline(const ClientId& client) const {
  std::string key;
  key.reserve(prefix.size() + 14 + 16);
  key.append(prefix);
  key.append(":offline:");
  key.append(client.ToString());
  return key;
}

std::string ClusterKeys::Session(const SessionId& session) const {
  std::string key;
  key.reserve(prefix.size() + 11 + 32);
  key.append(prefix);
  key.append(":sess:");
  key.append(session.ToString());
  return key;
}

// ---------------------------------------------------------------------------
// MemoryBus / MemoryBusLink / ClusterBusInbox
// ---------------------------------------------------------------------------

Task<Result<void>> MemoryBus::Publish(std::string_view node, std::string_view payload) {
  auto it = subscribers_.find(node);
  if (it == subscribers_.end() || !it->second) {
    co_return Result<void>{};
  }
  // 先拷一份回调：投递过程中可能有人 Unsubscribe/覆盖同一个 node 的订阅。
  auto deliver = it->second;
  co_await deliver(payload);
  co_return Result<void>{};
}

void MemoryBus::Subscribe(std::string_view node, Deliver on_payload) {
  if (node.empty()) {
    return;
  }
  if (!on_payload) {
    subscribers_.erase(std::string(node));
    return;
  }
  subscribers_[std::string(node)] = std::move(on_payload);
}

void MemoryBus::Unsubscribe(std::string_view node) { subscribers_.erase(std::string(node)); }

bool MemoryBus::subscribed(std::string_view node) const {
  return subscribers_.find(node) != subscribers_.end();
}

MemoryBusLink::MemoryBusLink(std::shared_ptr<ClusterBus> bus, std::string node)
    : bus_(std::move(bus)), node_(std::move(node)) {}

Result<std::shared_ptr<MemoryBusLink>> MemoryBusLink::Create(std::shared_ptr<ClusterBus> bus,
                                                             std::string node) {
  if (!bus || node.empty()) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<MemoryBusLink>(new MemoryBusLink(std::move(bus), std::move(node)));
}

std::string_view MemoryBusLink::node() const { return node_; }

bool MemoryBusLink::connected() const { return bus_ != nullptr; }

Task<Result<void>> MemoryBusLink::Send(const Envelope& frame) {
  if (!bus_) {
    co_return Error(UV_EINVAL);
  }
  std::string payload;
  EncodeFrame(frame, &payload);
  if (payload.size() > max_frame_bytes()) {
    co_return Error(UV_EMSGSIZE);
  }
  co_return co_await bus_->Publish(node_, payload);
}

std::size_t MemoryBusLink::max_frame_bytes() const { return kDefaultMaxMessageBytes; }

ClusterBusInbox::ClusterBusInbox(std::shared_ptr<ClusterBus> bus, std::string node,
                                 std::shared_ptr<ClusterRouter> router)
    : bus_(std::move(bus)), node_(std::move(node)) {
  (void)router;
}

Task<void> ClusterBusInbox::OnPayload(std::shared_ptr<State> state, std::string payload) {
  auto inbox = state->inbox.lock();
  if (!inbox) {
    co_return;
  }
  Envelope frame;
  auto decoded = DecodeFrame(payload, &frame);
  if (!decoded || *decoded != payload.size()) {
    ++inbox->malformed_;
    co_return;
  }
  ++inbox->received_;
  auto router = state->router.lock();
  if (!router) {
    co_return;
  }
  // payload 是发送方 `ClusterRouter::SendToPeer` 包好的 `forward` 帧；直接交给
  // `Handle` 走与普通入站转发同一条路（target 有效落本地会话，为空派给节点处理器）。
  auto handled = co_await router->Handle(nullptr, frame);
  if (handled) {
    ++inbox->injected_;
  } else {
    ++inbox->malformed_;
  }
  co_return;
}

Result<std::shared_ptr<ClusterBusInbox>> ClusterBusInbox::Create(
    std::shared_ptr<ClusterBus> bus, std::string node, std::shared_ptr<ClusterRouter> router) {
  if (!bus || node.empty() || !router) {
    return Error(UV_EINVAL);
  }
  auto inbox = std::shared_ptr<ClusterBusInbox>(
      new ClusterBusInbox(bus, node, router));
  auto state = std::make_shared<State>();
  state->router = router;
  state->inbox = inbox;
  // 总线只持有 state（state 里是 weak：不会把 inbox/router 永远留住）。
  // 非协程 lambda：协程 lambda 的帧只保存闭包 this，闭包随 lambda 销毁后会悬垂。
  bus->Subscribe(node, [state](std::string_view payload) {
    return OnPayload(state, std::string(payload));
  });
  inbox->attached_ = true;
  return inbox;
}

// ---------------------------------------------------------------------------
// MemoryOfflineStore
// ---------------------------------------------------------------------------

MemoryOfflineStore::MemoryOfflineStore(std::size_t limit, std::chrono::milliseconds ttl)
    : limit_(limit == 0 ? 1 : limit), ttl_(ttl.count() < 0 ? std::chrono::milliseconds(0) : ttl) {}

void MemoryOfflineStore::Expire(const ClientId& client,
                                std::chrono::steady_clock::time_point now) {
  auto it = entries_.find(client);
  if (it == entries_.end()) {
    return;
  }
  const auto cutoff = now - ttl_;
  auto& queue = it->second;
  while (!queue.empty() && queue.front().at < cutoff) {
    queue.pop_front();
  }
  if (queue.empty()) {
    entries_.erase(it);
  }
}

Task<Result<void>> MemoryOfflineStore::Push(const ClientId& client, const Envelope& frame) {
  const auto now = std::chrono::steady_clock::now();
  Expire(client, now);
  auto& queue = entries_[client];
  while (queue.size() >= limit_) {
    queue.pop_front();  // 满了丢最旧，与 Server 节点内队列的取舍一致
  }
  queue.push_back(Entry{frame, now});
  co_return Result<void>{};
}

Task<Result<std::vector<Envelope>>> MemoryOfflineStore::Replay(const ClientId& client,
                                                                std::size_t limit) {
  const auto now = std::chrono::steady_clock::now();
  Expire(client, now);
  std::vector<Envelope> out;
  auto it = entries_.find(client);
  if (it == entries_.end()) {
    co_return out;
  }
  const std::size_t effective = limit == 0 ? limit_ : std::min(limit, limit_);
  out.reserve(std::min(effective, it->second.size()));
  for (const auto& entry : it->second) {
    if (out.size() >= effective) {
      break;
    }
    out.push_back(entry.frame);
  }
  co_return out;
}

Task<Result<void>> MemoryOfflineStore::Clear(const ClientId& client) {
  entries_.erase(client);
  co_return Result<void>{};
}

std::size_t MemoryOfflineStore::Size(const ClientId& client) {
  Expire(client, std::chrono::steady_clock::now());
  auto it = entries_.find(client);
  return it == entries_.end() ? 0 : it->second.size();
}

// ---------------------------------------------------------------------------
// Redis 介质
// ---------------------------------------------------------------------------

#if UVPP_HAS_REDIS

Task<Result<store::redis::Reply>> ClientRedisExecutor::Execute(
    const store::redis::Command& command) {
  if (!client_) {
    co_return Error(UV_EINVAL);
  }
  co_return co_await client_->Execute(command);
}

namespace {

std::int64_t TtlMillis(std::chrono::milliseconds ttl, std::chrono::milliseconds fallback) {
  return ttl.count() > 0 ? static_cast<std::int64_t>(ttl.count())
                         : static_cast<std::int64_t>(fallback.count());
}

}  // namespace

RedisRoutingStore::RedisRoutingStore(std::shared_ptr<RedisCommandExecutor> executor,
                                     ClusterKeys keys)
    : executor_(std::move(executor)), keys_(std::move(keys)) {}

std::shared_ptr<RedisRoutingStore> RedisRoutingStore::Create(
    std::shared_ptr<RedisCommandExecutor> executor, ClusterKeys keys) {
  if (!executor) {
    return nullptr;
  }
  return std::shared_ptr<RedisRoutingStore>(
      new RedisRoutingStore(std::move(executor), std::move(keys)));
}

std::shared_ptr<RedisRoutingStore> RedisRoutingStore::Create(
    std::shared_ptr<store::redis::Client> client, ClusterKeys keys) {
  if (!client) {
    return nullptr;
  }
  return Create(std::make_shared<ClientRedisExecutor>(std::move(client)), std::move(keys));
}

Task<Result<store::redis::Reply>> RedisRoutingStore::Exec(
    const store::redis::Command& command) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply.value();
}

Task<Result<void>> RedisRoutingStore::Upsert(const SessionRecord& record) {
  if (record.node.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::string route_key = keys_.Route(record.client);
  const std::int64_t ttl_ms = TtlMillis(record.ttl, kClusterRouteTtl);
  {
    auto reply = co_await Exec(store::redis::Command::Of({"SET"})
                                   .Arg(route_key)
                                   .Arg(record.node)
                                   .Arg("PX")
                                   .ArgInt(ttl_ms));
    if (!reply) {
      co_return Error(reply.error());
    }
  }
  if (record.session.valid()) {
    const std::string session_key = keys_.Session(record.session);
    const std::string client_hex = record.client.ToString();
    auto reply = co_await Exec(store::redis::Command::Of({"SET"})
                                   .Arg(session_key)
                                   .Arg(client_hex)
                                   .Arg("PX")
                                   .ArgInt(ttl_ms));
    if (!reply) {
      co_return Error(reply.error());
    }
  }
  co_return Result<void>{};
}

Task<Result<SessionRecord>> RedisRoutingStore::Lookup(const ClientId& id) {
  const std::string route_key = keys_.Route(id);
  auto reply = co_await Exec(store::redis::Command::Of({"GET"}).Arg(route_key));
  if (!reply) {
    co_return Error(reply.error());
  }
  const auto& value = reply.value();
  if (value.type() == store::redis::Reply::Type::kNil ||
      value.type() == store::redis::Reply::Type::kNilArray) {
    co_return Error(UV_ENOENT);
  }
  if (value.type() != store::redis::Reply::Type::kBulk &&
      value.type() != store::redis::Reply::Type::kStatus) {
    co_return Error(UV_EIO);
  }
  SessionRecord record;
  record.client = id;
  record.node = std::string(value.View());
  record.ttl = kClusterRouteTtl;
  co_return record;
}

Task<Result<void>> RedisRoutingStore::Touch(const ClientId& id, std::chrono::milliseconds ttl) {
  const std::string route_key = keys_.Route(id);
  auto reply = co_await Exec(store::redis::Command::Of({"PEXPIRE"})
                                 .Arg(route_key)
                                 .ArgInt(TtlMillis(ttl, kClusterRouteTtl)));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().AsInt() == 0) {
    co_return Error(UV_ENOENT);
  }
  co_return Result<void>{};
}

Task<Result<void>> RedisRoutingStore::Remove(const SessionId& session) {
  if (!session.valid()) {
    co_return Result<void>{};
  }
  const std::string session_key = keys_.Session(session);
  auto found = co_await Exec(store::redis::Command::Of({"GET"}).Arg(session_key));
  if (!found) {
    co_return Error(found.error());
  }
  const auto& value = found.value();
  if (value.type() != store::redis::Reply::Type::kBulk &&
      value.type() != store::redis::Reply::Type::kStatus) {
    // 没有会话索引（已过期/已清）→ 没有可删的，与内存实现"删不到也成功"一致。
    co_return Result<void>{};
  }
  auto client = ClientId::FromString(value.View());
  if (!client) {
    co_return Error(UV_EPROTO);
  }
  const std::string route_key = keys_.Route(*client);
  auto erased = co_await Exec(
      store::redis::Command::Of({"DEL"}).Arg(route_key).Arg(session_key));
  if (!erased) {
    co_return Error(erased.error());
  }
  co_return Result<void>{};
}

RedisOfflineStore::RedisOfflineStore(std::shared_ptr<RedisCommandExecutor> executor,
                                     ClusterKeys keys, std::size_t limit,
                                     std::chrono::milliseconds ttl)
    : executor_(std::move(executor)),
      keys_(std::move(keys)),
      limit_(limit == 0 ? 1 : limit),
      ttl_(ttl.count() <= 0 ? kClusterOfflineTtl : ttl) {}

std::shared_ptr<RedisOfflineStore> RedisOfflineStore::Create(
    std::shared_ptr<RedisCommandExecutor> executor, ClusterKeys keys, std::size_t limit,
    std::chrono::milliseconds ttl) {
  if (!executor) {
    return nullptr;
  }
  return std::shared_ptr<RedisOfflineStore>(
      new RedisOfflineStore(std::move(executor), std::move(keys), limit, ttl));
}

std::shared_ptr<RedisOfflineStore> RedisOfflineStore::Create(
    std::shared_ptr<store::redis::Client> client, ClusterKeys keys, std::size_t limit,
    std::chrono::milliseconds ttl) {
  if (!client) {
    return nullptr;
  }
  return Create(std::make_shared<ClientRedisExecutor>(std::move(client)), std::move(keys), limit,
                ttl);
}

Task<Result<store::redis::Reply>> RedisOfflineStore::Exec(
    const store::redis::Command& command) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  auto reply = co_await executor_->Execute(command);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().IsError()) {
    co_return Error(UV_EIO);
  }
  co_return reply.value();
}

Task<Result<void>> RedisOfflineStore::Push(const ClientId& client, const Envelope& frame) {
  std::string payload;
  EncodeFrame(frame, &payload);
  const std::string key = keys_.Offline(client);

  auto pushed = co_await Exec(store::redis::Command::Of({"RPUSH"}).Arg(key).Arg(payload));
  if (!pushed) {
    co_return Error(pushed.error());
  }
  auto trimmed = co_await Exec(store::redis::Command::Of({"LTRIM"})
                                   .Arg(key)
                                   .ArgInt(-static_cast<std::int64_t>(limit_))
                                   .ArgInt(-1));
  if (!trimmed) {
    co_return Error(trimmed.error());
  }
  auto touched = co_await Exec(store::redis::Command::Of({"PEXPIRE"})
                                   .Arg(key)
                                   .ArgInt(static_cast<std::int64_t>(ttl_.count())));
  if (!touched) {
    co_return Error(touched.error());
  }
  co_return Result<void>{};
}

Task<Result<std::vector<Envelope>>> RedisOfflineStore::Replay(const ClientId& client,
                                                               std::size_t limit) {
  std::vector<Envelope> out;
  const std::size_t effective = limit == 0 ? limit_ : std::min(limit, limit_);
  if (effective == 0) {
    co_return out;
  }
  const std::string key = keys_.Offline(client);
  auto reply = co_await Exec(store::redis::Command::Of({"LRANGE"})
                                 .Arg(key)
                                 .ArgInt(0)
                                 .ArgInt(static_cast<std::int64_t>(effective - 1)));
  if (!reply) {
    co_return Error(reply.error());
  }
  const auto& value = reply.value();
  if (value.type() != store::redis::Reply::Type::kArray) {
    co_return out;
  }
  for (const auto& item : value.Items()) {
    if (item.type() != store::redis::Reply::Type::kBulk) {
      continue;
    }
    const auto bytes = item.View();
    Envelope frame;
    auto decoded = DecodeFrame(bytes, &frame);
    if (!decoded || *decoded != bytes.size()) {
      continue;  // 坏条目跳过，不让一条脏数据堵死整个客户端的重放
    }
    out.push_back(std::move(frame));
  }
  co_return out;
}

Task<Result<void>> RedisOfflineStore::Clear(const ClientId& client) {
  const std::string key = keys_.Offline(client);
  auto erased = co_await Exec(store::redis::Command::Of({"DEL"}).Arg(key));
  if (!erased) {
    co_return Error(erased.error());
  }
  co_return Result<void>{};
}

RedisBusLink::RedisBusLink(std::shared_ptr<RedisCommandExecutor> executor,
                           std::string target_node, ClusterKeys keys)
    : executor_(std::move(executor)), node_(std::move(target_node)), keys_(std::move(keys)) {}

Result<std::shared_ptr<RedisBusLink>> RedisBusLink::Create(
    std::shared_ptr<RedisCommandExecutor> executor, std::string target_node, ClusterKeys keys) {
  if (!executor || target_node.empty()) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<RedisBusLink>(
      new RedisBusLink(std::move(executor), std::move(target_node), std::move(keys)));
}

Task<Result<void>> RedisBusLink::Send(const Envelope& frame) {
  if (!executor_) {
    co_return Error(UV_EINVAL);
  }
  std::string payload;
  EncodeFrame(frame, &payload);
  if (payload.size() > max_frame_bytes()) {
    co_return Error(UV_EMSGSIZE);
  }
  const std::string channel = keys_.Bus(node_);
  auto reply = co_await executor_->Execute(
      store::redis::Command::Of({"PUBLISH"}).Arg(channel).Arg(payload));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (reply.value().IsError()) {
    co_return Error(UV_EIO);
  }
  co_return Result<void>{};
}

std::size_t RedisBusLink::max_frame_bytes() const { return kDefaultMaxMessageBytes; }

Task<Result<void>> RunBusSubscriber(std::shared_ptr<store::redis::Subscriber> subscriber,
                                    std::string channel, ClusterBus::Deliver deliver,
                                    CancelToken token) {
  if (!subscriber || channel.empty() || !deliver) {
    co_return Error(UV_EINVAL);
  }
  while (true) {
    auto next = co_await subscriber->Next(token);
    if (!next) {
      co_return Error(next.error());
    }
    if (next->kind != store::redis::Message::Kind::kMessage) {
      continue;
    }
    if (!next->channel.empty() && next->channel != channel) {
      continue;
    }
    co_await deliver(next->payload);
  }
}

// ---------------------------------------------------------------------------
// RedisClusterBus（L9 第十八片）
// ---------------------------------------------------------------------------

RedisClusterBus::RedisClusterBus(Loop* loop, std::shared_ptr<RedisCommandExecutor> executor,
                                 std::shared_ptr<store::redis::Subscriber> subscriber,
                                 RedisClusterBusOptions options)
    : loop_(loop),
      executor_(std::move(executor)),
      subscriber_(std::move(subscriber)),
      options_(std::move(options)) {}

Result<std::shared_ptr<RedisClusterBus>> RedisClusterBus::Create(
    Loop* loop, std::shared_ptr<RedisCommandExecutor> executor,
    std::shared_ptr<store::redis::Subscriber> subscriber, RedisClusterBusOptions options) {
  if (!executor) {
    return Error(UV_EINVAL);
  }
  // `subscriber` 允许为空：那是"只发不收"的发布端（等价 `KickPublisher`）。
  return std::shared_ptr<RedisClusterBus>(new RedisClusterBus(
      loop, std::move(executor), std::move(subscriber), std::move(options)));
}

std::string RedisClusterBus::Channel(std::string_view node) const {
  std::string channel = options_.channel_prefix;
  channel.append(node);
  return channel;
}

Task<Result<void>> RedisClusterBus::Publish(std::string_view node, std::string_view payload) {
  if (!executor_ || node.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (payload.size() > options_.max_payload_bytes) {
    co_return Error(UV_EMSGSIZE);
  }
  auto reply = co_await executor_->Execute(
      store::redis::Command::Of({"PUBLISH"}).Arg(Channel(node)).Arg(std::string(payload)));
  if (!reply) {
    stats_.publish_failures += 1;
    co_return Error(reply.error());
  }
  if (reply->IsError()) {
    stats_.publish_failures += 1;
    co_return Error(UV_EIO);
  }
  if (reply->type() != store::redis::Reply::Type::kInteger) {
    stats_.publish_failures += 1;
    co_return Error(UV_EIO);
  }
  stats_.published += 1;
  stats_.publish_subscribers = static_cast<std::uint64_t>(reply->AsInt());
  co_return Result<void>{};
}

void RedisClusterBus::Subscribe(std::string_view node, Deliver on_payload) {
  if (node.empty() || !on_payload) {
    return;
  }
  std::string channel = Channel(node);
  const bool fresh = handlers_.find(channel) == handlers_.end();
  handlers_[channel] = std::move(on_payload);
  // 只有真正新加的频道才写 SUBSCRIBE：重复 Subscribe 同一节点（例如 inbox 重建）不该
  // 让 Redis 上多一条确认帧，也不该把一个正在服务的频道打断。
  if (!fresh || subscriber_ == nullptr || loop_ == nullptr) {
    return;
  }
  if (subscriber_->IsSubscribed(channel)) {
    return;
  }
  (void)Spawn(loop_, WriteSubscribe(shared_from_this(), std::move(channel)));
}

void RedisClusterBus::Unsubscribe(std::string_view node) {
  if (node.empty()) {
    return;
  }
  std::string channel = Channel(node);
  handlers_.erase(channel);
  if (subscriber_ == nullptr || loop_ == nullptr || !subscriber_->IsSubscribed(channel)) {
    return;
  }
  (void)Spawn(loop_, WriteUnsubscribe(shared_from_this(), std::move(channel)));
}

Task<void> RedisClusterBus::WriteSubscribe(std::shared_ptr<RedisClusterBus> self,
                                           std::string channel) {
  auto subscribed = co_await self->subscriber_->Subscribe(channel);
  if (!subscribed) {
    self->stats_.subscribe_failures += 1;
  }
  co_return;
}

Task<void> RedisClusterBus::WriteUnsubscribe(std::shared_ptr<RedisClusterBus> self,
                                             std::string channel) {
  auto unsubscribed = co_await self->subscriber_->Unsubscribe(channel);
  if (!unsubscribed) {
    self->stats_.unsubscribe_failures += 1;
  }
  co_return;
}

Task<void> RedisClusterBus::EnsureSubscriptions() {
  if (subscriber_ == nullptr) co_return;
  for (const auto& [channel, handler] : handlers_) {
    (void)handler;
    if (subscriber_->IsSubscribed(channel)) continue;
    auto subscribed = co_await subscriber_->Subscribe(channel);
    if (!subscribed) stats_.subscribe_failures += 1;
  }
  co_return;
}

void RedisClusterBus::Stop() { cancel_.Cancel(); }

Task<Result<void>> RedisClusterBus::AttachSubscriber(
    std::shared_ptr<store::redis::Subscriber> subscriber) {
  if (!subscriber) co_return Error(UV_EINVAL);
  if (subscriber_ != nullptr) co_return Error(UV_EALREADY);
  subscriber_ = std::move(subscriber);
  // `Subscribe()` 在还没有订阅连接时只登记了 handler，这里把它们真的订阅出去。
  co_await EnsureSubscriptions();
  co_return Result<void>{};
}

Task<Result<void>> RedisClusterBus::Run(CancelToken token) {
  if (!subscriber_ || !loop_) {
    co_return Error(UV_EINVAL);
  }
  const CancelToken effective = token.valid() ? token : cancel_.Token();
  while (true) {
    auto next = co_await subscriber_->Next(effective);
    if (!next) {
      co_return Error(next.error());
    }
    if (next->kind != store::redis::Message::Kind::kMessage) {
      continue;  // 订阅确认 / 退订确认 / PONG：都不是消息帧
    }
    stats_.frames += 1;
    co_await DispatchFrame(next->channel, next->payload);
  }
}

Task<void> RedisClusterBus::DispatchFrame(std::string_view channel, std::string_view payload) {
  const auto it = handlers_.find(channel);
  if (it == handlers_.end()) {
    stats_.unrouted += 1;
    co_return;
  }
  // handler 可能 `co_await` 里换掉自己的订阅：先拷一份再调，别让 map 迭代器跨挂起。
  Deliver deliver = it->second;
  co_await deliver(payload);
  co_return;
}

Task<Result<void>> RedisClusterBus::RunForever(Dialer dialer, KickReconnectOptions policy,
                                              CancelToken token) {
  if (!subscriber_ || !loop_) {
    co_return Error(UV_EINVAL);
  }
  std::uint32_t attempt = 0;
  while (true) {
    auto ran = co_await Run(token);
    if (ran) co_return Result<void>{};
    if (ran.error() == UV_ECANCELED) co_return Result<void>{};
    if (!dialer) co_return Error(ran.error());
    if (policy.max_attempts != 0 && attempt >= policy.max_attempts) {
      co_return Error(ran.error());
    }
    co_await SleepFor(KickReconnectDelay(attempt, policy));
    ++attempt;
    auto connection = co_await dialer();
    if (!connection) {
      stats_.dial_failures += 1;
      continue;
    }
    auto reattached = co_await subscriber_->Reattach(*connection, token);
    if (!reattached) {
      stats_.dial_failures += 1;
      continue;
    }
    stats_.reconnects += 1;
    co_await EnsureSubscriptions();
  }
}

#endif  // UVPP_HAS_REDIS

// ---------------------------------------------------------------------------
// 容量准入
// ---------------------------------------------------------------------------

std::string SelectAdmissionTarget(const NodeCapacity& local,
                                  const std::vector<NodeCapacity>& candidates) {
  // 容量 0 = 不限容量；未满一律留在本节点，不做无谓迁移。
  if (local.capacity == 0 || local.connections < local.capacity) {
    return {};
  }
  const NodeCapacity* best = nullptr;
  double best_util = 0.0;
  for (const auto& candidate : candidates) {
    if (candidate.node.empty() || candidate.capacity == 0) {
      continue;
    }
    if (candidate.connections >= candidate.capacity) {
      continue;
    }
    const double util = static_cast<double>(candidate.connections) /
                        static_cast<double>(candidate.capacity);
    if (best == nullptr || util < best_util ||
        (util == best_util && candidate.node < best->node)) {
      best = &candidate;
      best_util = util;
    }
  }
  return best == nullptr ? std::string{} : best->node;
}

// ---------------------------------------------------------------------------
// 优雅排空
// ---------------------------------------------------------------------------

Task<Result<DrainReport>> ClusterDrainer::Drain(Server& server, DrainOptions options) {
  DrainReport report;
  if (options.on_deregister) {
    options.on_deregister();
    report.deregistered = true;
  }
  const auto clients = server.Clients();
  for (const auto& client : clients) {
    std::string target = options.redirect_to;
    if (target.empty() && options.pick_target) {
      target = options.pick_target(client);
    }
    if (target.empty()) {
      ++report.failed;
      continue;
    }
    auto migrated = co_await server.Migrate(client, target);
    if (migrated) {
      ++report.redirected;
    } else if (!IsError(migrated, UV_ENOENT)) {
      // ENOENT = 排空过程中客户端自己走掉了，不算重定向失败。
      ++report.failed;
    }
  }

  const auto poll = options.poll.count() <= 0 ? std::chrono::milliseconds(50) : options.poll;
  const auto deadline = std::chrono::steady_clock::now() + options.timeout;
  while (server.session_count() > 0 && std::chrono::steady_clock::now() < deadline) {
    co_await SleepFor(poll);
  }
  report.remaining = server.session_count();
  report.timed_out = report.remaining > 0;
  co_return report;
}

}  // namespace signaling
}  // namespace uvpp