// uvpp - 跨节点踢线通道实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/kick_channel.h>

#if UVPP_HAS_REDIS

#include <uv.h>

#include <chrono>
#include <cstdint>
#include <utility>

namespace uvpp {
namespace signaling {
namespace {

void AppendField(std::string* out, std::string_view value) {
  out->append(std::to_string(value.size()));
  out->push_back(':');
  out->append(value);
}

/// 读 `"<digits>:<bytes>"`；成功时把 |cursor| 推到字段末尾。
bool ReadField(std::string_view bytes, std::size_t* cursor, std::string* value) {
  const std::size_t begin = *cursor;
  std::size_t digits_end = begin;
  std::size_t length = 0;
  while (digits_end < bytes.size() && bytes[digits_end] >= '0' && bytes[digits_end] <= '9') {
    // 长度前缀最多 9 位十进制：再大就不是我们写出来的东西，直接判脏。
    if (digits_end - begin >= 9) return false;
    length = length * 10 + static_cast<std::size_t>(bytes[digits_end] - '0');
    ++digits_end;
  }
  if (digits_end == begin) return false;
  if (digits_end >= bytes.size() || bytes[digits_end] != ':') return false;
  const std::size_t body_begin = digits_end + 1;
  if (length > bytes.size() - body_begin) return false;
  value->assign(bytes.substr(body_begin, length));
  *cursor = body_begin + length;
  return true;
}

}  // namespace

std::string KickChannelName(const SignalingMediaKeys& keys) {
  std::string channel = keys.prefix.empty() ? std::string("sig") : keys.prefix;
  channel.append(":kick");
  return channel;
}

std::string EncodeKickNotice(const KickNotice& notice) {
  std::string out;
  out.reserve(notice.connection_id.size() + notice.peer_id.size() + notice.session_id.size() +
              notice.reason.size() + notice.node_id.size() + 32);
  AppendField(&out, notice.node_id);
  AppendField(&out, notice.connection_id);
  AppendField(&out, notice.peer_id);
  AppendField(&out, notice.session_id);
  AppendField(&out, notice.reason);
  return out;
}

Result<KickNotice> DecodeKickNotice(std::string_view bytes) {
  KickNotice notice;
  std::size_t cursor = 0;
  if (!ReadField(bytes, &cursor, &notice.node_id)) return Error(UV_EPROTO);
  if (!ReadField(bytes, &cursor, &notice.connection_id)) return Error(UV_EPROTO);
  if (!ReadField(bytes, &cursor, &notice.peer_id)) return Error(UV_EPROTO);
  if (!ReadField(bytes, &cursor, &notice.session_id)) return Error(UV_EPROTO);
  if (!ReadField(bytes, &cursor, &notice.reason)) return Error(UV_EPROTO);
  // 尾字节必须正好读完：多出来的要么是版本不一致，要么是拼接错误，宁可丢弃也不猜。
  if (cursor != bytes.size()) return Error(UV_EPROTO);
  return notice;
}

KickPublishPlan PlanKickPublish(const KickNotice& notice, const SignalingMediaKeys& keys) {
  KickPublishPlan plan;
  plan.channel = KickChannelName(keys);
  plan.payload = EncodeKickNotice(notice);
  plan.command.argv = {"PUBLISH", plan.channel, plan.payload};
  return plan;
}

std::shared_ptr<KickPublisher> KickPublisher::CreateWithExecutor(
    std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys) {
  if (executor == nullptr) return nullptr;
  return std::shared_ptr<KickPublisher>(
      new KickPublisher(std::move(executor), std::move(keys)));
}

std::shared_ptr<KickPublisher> KickPublisher::Create(std::shared_ptr<store::redis::Client> client,
                                                     SignalingMediaKeys keys) {
  if (client == nullptr) return nullptr;
  return CreateWithExecutor(std::make_shared<ClientSignalingRedisExecutor>(std::move(client)),
                            std::move(keys));
}

Task<Result<std::int64_t>> KickPublisher::Publish(const KickNotice& notice) {
  if (notice.empty()) co_return Error(UV_EINVAL);
  const KickPublishPlan plan = PlanKickPublish(notice, keys_);
  const auto command = ToCommand(plan.command);
  auto reply = co_await executor_->Execute(command);
  if (!reply) co_return Error(reply.error());
  if (reply->IsError()) co_return Error(UV_EIO);
  co_return static_cast<std::int64_t>(reply->AsInt());
}

Result<std::shared_ptr<KickSubscriber>> KickSubscriber::Create(
    std::shared_ptr<store::redis::Subscriber> subscriber, Handler handler,
    SignalingMediaKeys keys) {
  if (subscriber == nullptr) return Error(UV_EINVAL);
  if (!handler) return Error(UV_EINVAL);
  return std::shared_ptr<KickSubscriber>(
      new KickSubscriber(std::move(subscriber), std::move(handler), std::move(keys)));
}

std::chrono::milliseconds KickReconnectDelay(std::uint32_t attempt,
                                             const KickReconnectOptions& policy) {
  const std::int64_t base = policy.base_delay.count() > 0 ? policy.base_delay.count() : 1;
  std::int64_t ceiling = policy.max_delay.count();
  if (ceiling < base) ceiling = base;
  std::int64_t delay = base;
  for (std::uint32_t step = 0; step < attempt; ++step) {
    if (delay >= ceiling) return std::chrono::milliseconds(ceiling);
    // 先比再乘：`delay * 2` 在 ceiling 很小的时候可能溢出，溢出前就被封顶了。
    if (delay > ceiling / 2) return std::chrono::milliseconds(ceiling);
    delay *= 2;
  }
  return std::chrono::milliseconds(delay > ceiling ? ceiling : delay);
}

Task<Result<void>> KickSubscriber::RunForever(Dialer dialer, KickReconnectOptions policy,
                                              CancelToken token) {
  if (!dialer) co_return co_await Run(std::move(token));
  for (std::uint32_t attempt = 0;; ++attempt) {
    auto ran = co_await Run(token);
    if (ran) co_return Result<void>{};
    if (ran.error() == UV_ECANCELED) co_return Error(UV_ECANCELED);
    // 只有"这一轮到底还能不能再试"的问题：次数用尽就把底层错误原样交回上层，
    // 让 `apps/uvppd` 的指标能看出是 Redis 真没了还是策略主动放弃。
    if (policy.max_attempts != 0 && attempt + 1 >= policy.max_attempts) co_return ran;
    co_await SleepFor(KickReconnectDelay(attempt, policy), token);
    auto connection = co_await dialer();
    if (!connection) {
      ++dial_failures_;
      continue;
    }
    auto attached = co_await subscriber_->Reattach(*connection, token);
    if (!attached) {
      ++dial_failures_;
      continue;
    }
    ++reconnects_;
  }
}

Task<Result<void>> KickSubscriber::Run(CancelToken token) {
  const std::string channel = KickChannelName(keys_);
  auto subscribed = co_await subscriber_->Subscribe(channel, token);
  if (!subscribed) co_return Error(subscribed.error());

  for (;;) {
    auto next = co_await subscriber_->Next(token);
    if (!next) co_return Error(next.error());
    if (next->kind != store::redis::Message::Kind::kMessage) continue;
    if (next->channel != channel) continue;
    auto notice = DecodeKickNotice(next->payload);
    if (!notice) {
      // 一条脏消息不该让整条通道停摆：记账后继续读。
      ++dropped_;
      continue;
    }
    ++received_;
    handler_(*notice);
  }
}

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
