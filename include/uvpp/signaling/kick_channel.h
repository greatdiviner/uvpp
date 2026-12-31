// uvpp - 跨节点踢线通道（PLAN-SIGNALING §14 L9 第十片）。
//
// SPDX-License-Identifier: MIT
//
// `sig:conn` 的接管只会告诉新节点"前主是谁"，踢不动另一个节点上的旧连接。本模块补那条
// 通道：接管方 `PUBLISH sig:kick <notice>`，持有旧连接的节点订阅该频道，收到自己的通知后
// 走本地 `KickConnection` 路径（先 `KickNotify` 再 `CloseAfterFlush`）。
//
// 载荷自己编码（不做 JSON/protobuf）：字段按「十进制长度:原始字节」串起来，二进制安全，
// 且 `reason` 里带 `|`、换行、NUL 都不会串位——这类通道最怕的正是"分隔符出现在值里"。

#pragma once

#if UVPP_HAS_REDIS

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/store/redis/redis_subscriber.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

/// 一条跨节点踢线通知。
struct UVPP_API KickNotice {
  /// 目标节点；空 = 广播给所有节点（由订阅方自行决定是否处理）。
  std::string node_id;
  /// 目标连接在目标节点上的 `connection_id`（`sig:conn` 里存的 `c<digits>` 形态）。
  std::string connection_id;
  std::string peer_id;
  std::string session_id;
  std::string reason;

  bool empty() const noexcept { return connection_id.empty(); }
};

/// 频道名：`<prefix>kick`（默认前缀 `sig:` → `sig:kick`）。
UVPP_API std::string KickChannelName(const SignalingMediaKeys& keys = {});

/// 二进制安全编码：每字段 `"<len>:<bytes>"`；`reason` 里的 `|`/换行/NUL 不影响解析。
UVPP_API std::string EncodeKickNotice(const KickNotice& notice);

/// 反解；字段缺失/长度前缀非法/有多余尾字节一律 `UV_EPROTO`。
UVPP_API Result<KickNotice> DecodeKickNotice(std::string_view bytes);

/// `PUBLISH` 的命令计划（单测断言 argv 用；也供 `KickPublisher` 复用）。
struct UVPP_API KickPublishPlan {
  std::string channel;
  std::string payload;
  PlannedRedisCommand command;
};

UVPP_API KickPublishPlan PlanKickPublish(const KickNotice& notice,
                                          const SignalingMediaKeys& keys = {});

/// 发布端：接管发生时通知目标节点。
class UVPP_API KickPublisher {
 public:
  static std::shared_ptr<KickPublisher> CreateWithExecutor(
      std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys = {});
  static std::shared_ptr<KickPublisher> Create(std::shared_ptr<store::redis::Client> client,
                                               SignalingMediaKeys keys = {});

  /// `PUBLISH`；返回值是收到消息的订阅者数（0 表示没人订阅，属正常）。
  Task<Result<std::int64_t>> Publish(const KickNotice& notice);

 private:
  KickPublisher(std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys)
      : executor_(std::move(executor)), keys_(std::move(keys)) {}

  std::shared_ptr<SignalingRedisExecutor> executor_;
  SignalingMediaKeys keys_;
};

/// 订阅端：把频道消息解成 `KickNotice` 逐条回调。
///
/// `Run()` 一直读到连接断（`UV_EOF`）或取消；`kind != kMessage` 的帧（订阅确认、PONG）
/// 静默跳过。解码失败不终止循环——一条脏消息不该让整个节点的踢线通道停摆。
class UVPP_API KickSubscriber {
 public:
  using Handler = std::function<void(const KickNotice&)>;

  static Result<std::shared_ptr<KickSubscriber>> Create(
      std::shared_ptr<store::redis::Subscriber> subscriber, Handler handler,
      SignalingMediaKeys keys = {});

  /// 订阅并循环消费；返回 `UV_EOF` 表示对端断开。
  Task<Result<void>> Run(CancelToken token = {});

  std::size_t received() const noexcept { return received_; }
  std::size_t dropped() const noexcept { return dropped_; }

 private:
  KickSubscriber(std::shared_ptr<store::redis::Subscriber> subscriber, Handler handler,
                 SignalingMediaKeys keys)
      : subscriber_(std::move(subscriber)), handler_(std::move(handler)), keys_(std::move(keys)) {}

  std::shared_ptr<store::redis::Subscriber> subscriber_;
  Handler handler_;
  SignalingMediaKeys keys_;
  std::size_t received_ = 0;
  std::size_t dropped_ = 0;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
