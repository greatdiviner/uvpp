// uvpp - signaling: service dispatch contracts.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/signaling/auth.h>
#include <uvpp/signaling/protocol.h>
#include <uvpp/signaling/store.h>

#include <memory>
#include <optional>
#include <vector>

namespace uvpp {
namespace signaling {

class Server;
class Session;

struct UVPP_API ServiceReply {
  /// 有值 = 现在就回这条。
  std::optional<Message> message;
  /// `true` = 已接手，答复稍后到；`message` 必须为空。
  bool deferred = false;

  static ServiceReply Ignored() { return ServiceReply{}; }
  static ServiceReply Of(Message reply) {
    ServiceReply out;
    out.message.emplace(std::move(reply));
    return out;
  }
  static ServiceReply Deferred() {
    ServiceReply out;
    out.deferred = true;
    return out;
  }

  bool ignored() const noexcept { return !message.has_value() && !deferred; }
};

/// 业务侧的分派器：核心处理完握手/心跳/续传/关停之后，剩下的类型（catalog、
/// query、negotiate...）交到这里。
///
///     class MyService : public signaling::Service {
///       Task<Result<signaling::ServiceReply>> Handle(
///           std::shared_ptr<signaling::Session> session,
///           const signaling::Envelope& request) override;
///     };
///
/// `ServiceReply::Ignored()` = 「这个类型我不认识」：核心回 `error{kUnsupported}`
/// 并置 `kResponse`，客户端据此**当场**降级（老节点 + 新消息），不会误当成断线
/// 去重连，也不必等满一个 `request_timeout`。
/// 返回 `Result` 的错误 = handler 自己失败了：核心同样回 `kUnsupported` 并把
/// 错误计入 `malformed`——对客户端来说「这条消息处理不了」是一样的意思，
/// 而内部细节不应该泄漏到线上。
class UVPP_API Service {
 public:
  virtual ~Service() = default;
  virtual Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                            const Envelope& request) = 0;
};

/// 把多条业务线挂到同一个 `Server` 上（catalog + query + negotiate…）。
///
/// 为什么需要它而不是"一个大 Service 里 switch"：每条业务线有自己的存储、自己的限流、
/// 自己的测试；`ServerDependencies::service` 只有一个槽位，是**部署形状**的限制，不该
/// 反过来决定代码形状。按注册顺序问，第一个返回非 `nullopt` 的赢——顺序即优先级，
/// 且完全确定（不依赖 map 遍历顺序）。
class UVPP_API ServiceChain final : public Service, public std::enable_shared_from_this<ServiceChain> {
 public:
  static Result<std::shared_ptr<ServiceChain>> Create(std::vector<std::shared_ptr<Service>> services = {});

  /// 追加一条业务线。空指针忽略（`UVPP_TRY` 风格的部署代码里"这项没开"很常见）。
  void Add(std::shared_ptr<Service> service);

  std::size_t size() const noexcept { return services_.size(); }

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

 private:
  ServiceChain() = default;
  std::vector<std::shared_ptr<Service>> services_;
};

struct UVPP_API ServerDependencies {
  std::shared_ptr<ClientStore> clients;
  std::shared_ptr<RoutingStore> routing;
  /// 空 = 只用节点内离线队列（旧行为）。非空 = 无活会话时可靠帧也落共享队列，
  /// 握手成功后按 seq 有界重放并清空。
  std::shared_ptr<OfflineStore> offline;
  std::shared_ptr<IdGenerator> ids;
  /// 空 = 拒绝一切握手（`UV_ENOTSUP` 在建 Server 时就报，不等到线上）。
  std::shared_ptr<AuthVerifier> auth;
  /// 空 = 服务端不签 P2P 票据（协商类服务返回 `UV_ENOTSUP`）。
  std::shared_ptr<TicketSigner> tickets;
  std::shared_ptr<Service> service;
};

}  // namespace signaling
}  // namespace uvpp
