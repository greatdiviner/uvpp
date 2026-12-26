// uvpp - store::redis Subscriber implementation (任务书 §12).
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/redis/redis_subscriber.h>

#include <uvpp/store/redis/redis_resp.h>

#include <utility>

namespace uvpp {
namespace store {
namespace redis {

namespace {

/// 把一帧数组回复解成 Message（任务书 §12.1）。只认 `subscribe` / `unsubscribe` /
/// `message` / `pong` 四种首项；形状不对返回 UV_EPROTO（帧边界完整，连接仍可继续读）。
Result<Message> DecodeMessage(const Reply& reply) {
  if (reply.type() != Reply::Type::kArray) return Error(UV_EPROTO);
  const auto items = reply.Items();
  if (items.size() < 2 || items[0].type() != Reply::Type::kBulk) return Error(UV_EPROTO);
  const std::string_view kind = items[0].View();

  Message message;
  if (kind == "message") {
    if (items.size() != 3 || items[1].type() != Reply::Type::kBulk || items[2].type() != Reply::Type::kBulk) {
      return Error(UV_EPROTO);
    }
    message.kind = Message::Kind::kMessage;
    message.channel.assign(items[1].View());
    message.payload.assign(items[2].View());
    return Result<Message>(std::move(message));
  }
  if (kind == "subscribe" || kind == "unsubscribe") {
    if (items.size() != 3 || items[1].type() != Reply::Type::kBulk ||
        items[2].type() != Reply::Type::kInteger) {
      return Error(UV_EPROTO);
    }
    message.kind = kind == "subscribe" ? Message::Kind::kSubscribe : Message::Kind::kUnsubscribe;
    message.channel.assign(items[1].View());
    message.count = items[2].AsInt();
    return Result<Message>(std::move(message));
  }
  if (kind == "pong") {
    // 订阅态 PING 的回复：["pong", "<payload>"]（payload 可为空 bulk）。
    if (items.size() != 2) return Error(UV_EPROTO);
    if (items[1].type() != Reply::Type::kBulk && items[1].type() != Reply::Type::kNil) {
      return Error(UV_EPROTO);
    }
    message.kind = Message::Kind::kPong;
    if (items[1].type() == Reply::Type::kBulk) message.payload.assign(items[1].View());
    return Result<Message>(std::move(message));
  }
  return Error(UV_EPROTO);
}

}  // namespace

Task<Result<std::shared_ptr<Subscriber>>> Subscriber::Create(std::shared_ptr<Connection> connection) {
  if (!connection) co_return Error(UV_EINVAL);
  auto handshake = co_await connection->Handshake();
  if (!handshake) co_return Error(handshake.error());
  const Result<void> entered = connection->EnterSubscriberMode();
  if (!entered) co_return Error(entered.error());
  co_return Result<std::shared_ptr<Subscriber>>(std::shared_ptr<Subscriber>(new Subscriber(std::move(connection))));
}

Task<Result<void>> Subscriber::Subscribe(std::string_view channel, CancelToken token) {
  if (!conn_) co_return Error(UV_EBUSY);
  if (channel.empty()) co_return Error(UV_EINVAL);
  Command command = Command::Of({"SUBSCRIBE"});
  command.Arg(channel);
  auto written = co_await conn_->SubscriberWrite(command, token);
  if (!written) co_return Error(written.error());
  channels_.emplace(channel);
  co_return Result<void>{};
}

Task<Result<void>> Subscriber::Unsubscribe(std::string_view channel, CancelToken token) {
  if (!conn_) co_return Error(UV_EBUSY);
  if (channel.empty()) co_return Error(UV_EINVAL);
  Command command = Command::Of({"UNSUBSCRIBE"});
  command.Arg(channel);
  auto written = co_await conn_->SubscriberWrite(command, token);
  if (!written) co_return Error(written.error());
  channels_.erase(std::string(channel));
  co_return Result<void>{};
}

Task<Result<void>> Subscriber::Ping(CancelToken token) {
  if (!conn_) co_return Error(UV_EBUSY);
  const Command command = Command::Of({"PING"});
  auto written = co_await conn_->SubscriberWrite(command, token);
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

Task<Result<Message>> Subscriber::Next(CancelToken token) {
  if (!conn_) co_return Error(UV_EBUSY);
  auto reply = co_await conn_->SubscriberRead(token);
  if (!reply) co_return Error(reply.error());
  co_return DecodeMessage(*reply);
}

Task<Result<void>> Subscriber::Reattach(std::shared_ptr<Connection> connection, CancelToken token) {
  if (!connection) co_return Error(UV_EINVAL);
  auto handshake = co_await connection->Handshake(token);
  if (!handshake) co_return Error(handshake.error());
  const Result<void> entered = connection->EnterSubscriberMode();
  if (!entered) co_return Error(entered.error());

  // 先在新连接上把订阅表全部重发成功，再切换 conn_；中途失败不丢旧连接。
  for (const std::string& channel : channels_) {
    Command command = Command::Of({"SUBSCRIBE"});
    command.Arg(channel);
    auto written = co_await connection->SubscriberWrite(command, token);
    if (!written) co_return Error(written.error());
  }
  conn_ = std::move(connection);
  co_return Result<void>{};
}

bool Subscriber::is_subscribed(std::string_view channel) const { return channels_.find(channel) != channels_.end(); }

}  // namespace redis
}  // namespace store
}  // namespace uvpp
