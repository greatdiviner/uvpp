// uvpp - signaling: server side (listen, handshake, routing, offline replay).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/auth.h>
#include <uvpp/signaling/protocol.h>
#include <uvpp/signaling/service.h>
#include <uvpp/signaling/store.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/transport/service.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#if defined(UVPP_HAS_KCP)
#include <uvpp/transport/kcp.h>
#include <uvpp/p2p/p2p.h>
#endif

#include <uvpp/transport/tls.h>

namespace uvpp {

class Loop;

namespace signaling {

namespace detail {
struct ServerImpl;
struct SessionImpl;
struct SessionFactory;
}  // namespace detail

struct UVPP_API ServerStats {
  std::uint64_t accepted = 0;
  std::uint64_t handshakes = 0;
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t rejected = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t malformed = 0;
  std::uint64_t offline_queued = 0;
  std::uint64_t offline_replayed = 0;
  std::uint64_t offline_dropped = 0;
  std::uint64_t delivered = 0;
  std::uint64_t not_online = 0;
  std::uint64_t sessions_closed = 0;
  /// 收到过多少次可达性上报（重复上报也计：它是一次成功的心跳级交互）。
  std::uint64_t reachability_reports = 0;
};
/// 一条会话结束时的摘要（`on_session_closed` 的参数）。
///
/// `ready == false` 的会话没有身份（`client`/`user` 为空）：它在握手完成前就断了。
struct UVPP_API ClosedSession {
  ClientId client;
  SessionId session;
  UserId user;
  bool ready = false;
};

struct UVPP_API ServerOptions {
  Endpoint bind = Endpoint::AnyIpv4(0);
#if defined(UVPP_HAS_KCP)
  /// `kKcp` = 用 KCP 收信令（同一个 UDP 端口上多会话，按 conv 分流）。
  Transport transport = Transport::kTcp;
  /// `transport == kKcp` 时的 ARQ 参数（信令用小包低延迟档：`nodelay` + 快速重传）。
  KcpOptions kcp;
  /// `transport == kKcp` 时的 socket 选项（`reuse_port` 在多进程收包时有意义）。
  SocketOptions socket;
#endif
  /// 节点名，进 `hello_ok.node` 和路由记录。空 = 用 `bind.ToString()`。
  std::string node;
  /// 空 = 明文（测试、内网私有链路上有意义）。
#if defined(UVPP_HAS_TLS)
  std::shared_ptr<TlsContext> tls;
#endif
  std::size_t max_message_bytes = kDefaultMaxMessageBytes;
  /// 32 字节应用层帧加密密钥（空 = 明文）。与客户端相同；支持 `Rekey()` 轮转。
  std::string cipher_key;
  /// 下发给客户端的建议心跳间隔。
  std::chrono::milliseconds heartbeat{15'000};
  /// 这么久没收到任何帧就断（默认 3 个心跳）。`0` = 不断。
  std::chrono::milliseconds idle_timeout{45'000};
  /// 离线队列容量（条）。满了丢**最旧的可靠非 control 消息**并计数，不静默。
  std::size_t offline_queue = 1024;
  /// 离线队列 TTL：超过这个时间的旧消息不再补发。
  std::chrono::seconds offline_ttl{600};
  /// 每个客户端的 `request_id` 去重窗口。
  std::size_t dedupe_window = 256;
  /// `hello_ok` 里下发的 STUN / TURN 列表。
  std::vector<Endpoint> stun_servers;
  std::vector<Endpoint> turn_servers;
  /// 不透明策略字节（业务自己解释）。
  std::string policy;
  Caps caps;
  std::chrono::milliseconds shutdown_grace{5'000};
  /// 连接上限，透传给 `StreamServer`。
  std::size_t max_connections = 1024;
  /// 会话结束（连接已关、`bye` 已尽力刷出）时回调，在 loop 线程上**同步**执行。
  ///
  /// 业务用它做"人走了就摘掉他的副本 / 订阅 / 在线状态"这类清理：`CatalogService`
  /// 就是挂在这里做 `DropOwner` 的，否则只能等租期到期。回调里不要长时间阻塞
  /// （要 I/O 就 `UVPP_GO` 出去），也不要再调 `Server` 的阻塞式接口。
  std::function<void(const ClosedSession&)> on_session_closed;
};

/// 服务端一条连接的会话对象。
///
/// 它只暴露业务需要的东西（我是谁、对面是谁、怎么回话），其余都在 `Server` 里。
/// 生命周期：连接建立时创建，handler 返回时销毁；`Service` 拿到的 `shared_ptr`
/// 可以安全地跨一次挂起持有（断线后 `Send` 返回 `UV_EPIPE`，不会崩）。
class UVPP_API Session final : public std::enable_shared_from_this<Session> {
 public:
  ClientId client_id() const noexcept;
  SessionId session_id() const noexcept;
  const UserId& user_id() const noexcept;
  /// 对端地址（日志用）。
  std::string peer_name() const;
  /// 对端地址的**结构化**形式：KCP 下就是这条连接观察到的出口 `IP:port`，
  /// 而这正是 `kNatted` 客户端自述不了、只有服务端知道的那一半信息。
  Endpoint peer_endpoint() const;
  /// 这个客户端上报的可达性（没报过 = `nullopt`；`observed` 字段由服务端填）。
  std::optional<Reachability> reachability() const;
  /// 协商后的能力：客户端 hello.caps 与服务端 options.caps 的交集。
  const Caps& capabilities() const noexcept;
  /// 当前生效的应用层帧密钥编号（0 = 未启用加密）。
  std::uint32_t key_id() const noexcept;
  bool ready() const noexcept;
  /// 客户端最后一条已确认收到的服务端 seq（用于观测落后多少）。
  std::uint32_t last_ack() const noexcept;
  std::uint32_t next_seq() const noexcept;
  /// 已经补发过的离线消息条数（本会话）。
  std::size_t replayed() const noexcept;

  /// 回一条消息。`UV_EPIPE` = 连接已断；`UV_EAGAIN` = 发送队列满（对端不读）。
  Result<void> Send(const Message& message);
  Result<void> Send(const Message& message, std::uint8_t flags);
  /// 直接发一帧（转发场景：业务不想解码再编码）。
  Result<void> SendFrame(Envelope envelope);

  /// 回一条**异步到达**的应答：`request_id` 是请求方那条请求的 `Envelope::request_id`。
  ///
  /// `Service::Handle` 返回 `nullopt` 之后，结论可能是几秒后才有的（协商要等对端回答、
  /// 定时器要到期）。那时必须走这里：`Request()` 是按 `request_id` + `kResponse` 配对的，
  /// 少一位，调用方就只会看到"超时"——而真正的原因（对端拒绝/打洞失败）丢在了半路上。
  Result<void> Reply(std::uint32_t request_id, const Message& message,
                     std::uint8_t flags = flags::kReliable);

  /// 发 `bye`（如果是协议原因还要带 `error`）然后关连接。幂等。
  void Close(ByeReason reason, std::string detail = {});

  ~Session();

 private:
  friend struct detail::SessionFactory;
  friend struct detail::ServerImpl;
  friend class Server;
  Session();
  std::shared_ptr<detail::SessionImpl> impl_;
};

class UVPP_API Server final : public std::enable_shared_from_this<Server> {
 public:
  /// 建监听并准备好一切，但还不 accept——`Serve()` 才 accept。
  /// `UV_ENOTSUP`：没有 `auth`；`UV_EINVAL`：`bind` 不合法 / `max_message_bytes` 太小。
  static Result<std::shared_ptr<Server>> Create(Loop* loop, ServerOptions options,
                                                ServerDependencies dependencies);

  /// accept 循环，直到 `Shutdown()` 或 |token| 被取消。
  Task<Result<void>> Serve(CancelToken token = {});

  /// 优雅关停：停止 accept → 广播 `bye{kShutdown}` → 等 handler 退出（|grace| 后强关）。
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace = std::chrono::milliseconds{-1});

  /// 立即关掉监听和所有会话：不发 `bye`、不等 handler。进程退出或测试收尾用；
  /// 想要「客户端知道我要走了」请用 `Shutdown()`。
  void Close();

  /// 接管一条**已经完成传输**的字节流，按普通信令会话跑完它的整个生命周期
  /// （握手、去重、离线队列、`on_session_closed` 等全部照旧），会话结束时返回。
  ///
  /// 用于把非原生客户端接进同一个 `Server`：浏览器经 `http::Server` 升级的
  /// WebSocket 由 `signaling::WssGateway` 包成 `WsStreamAdapter` 后交给这里。
  /// 这条流不会再套 `ServerOptions::tls`（TLS 由调用方终结）；它计入
  /// `stats().accepted`，`Shutdown()` 时随其他会话一起发 `bye`，宽限期到后被强关。
  /// 必须在 `Server` 自己的 loop 线程上调用。
  Task<Result<void>> ServeStream(std::shared_ptr<Stream> stream);

  /// 投递一条消息给某个客户端。
  ///
  /// `kSent`   有活会话，已经进发送队列；
  /// `kQueued` 不在线但消息带 `kReliable`，进离线队列（等它重连补发）；
  /// `kNotOnline` 不在线且不可靠 —— 实时消息不等人。
  enum class Delivery { kSent, kQueued, kNotOnline };
  Task<Result<Delivery>> Deliver(const ClientId& client, const Message& message,
                                 std::uint8_t flags = flags::kReliable);

  /// 投递一条**已经成帧**的消息（转发场景：帧从另一个节点来，重新编码等于丢掉头字段）。
  ///
  /// 可靠性由 `envelope.flags` 里的 `kReliable` 决定，与其他投递入口一致。
  Task<Result<Delivery>> DeliverFrame(const ClientId& client, Envelope envelope);

  /// 给某个客户端的**已发出请求**回一条应答（异步代答）。语义同 `Deliver`，
  /// 只是信封带上 `request_id` 与 `kResponse`，请求方的 `Request()` 才能配对。
  Task<Result<Delivery>> DeliverReply(const ClientId& client, std::uint32_t request_id,
                                      const Message& message,
                                      std::uint8_t flags = flags::kReliable);

  /// 让某个客户端迁移到另一台节点：发 `policy{reconnect_to}` + `bye{kMigrate}`。
  Task<Result<void>> Migrate(const ClientId& client, std::string reconnect_to);

  Endpoint local_endpoint() const;
  /// 本节点名（`ServerOptions::node`；为空时构造期就填成 `bind.ToString()`）。
  const std::string& node() const noexcept;
  std::size_t session_count() const;
  /// 当前在线且已完成握手的客户端（排空/运维枚举用；顺序不保证）。
  std::vector<ClientId> Clients() const;
  /// 为所有在线会话下发新的应用层帧密钥（需双方配置相同初始 cipher_key）。
  /// 返回成功排入队列的会话数。
  Task<Result<std::size_t>> Rekey();
  bool serving() const noexcept;
  const ServerOptions& options() const noexcept;
  ServerStats stats() const;
  Loop* loop() const noexcept;

  ~Server();

 private:
  Server();
  std::shared_ptr<detail::ServerImpl> impl_;
};

}  // namespace signaling
}  // namespace uvpp
