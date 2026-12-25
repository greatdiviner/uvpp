// uvpp - signaling::Router（跨节点投递）：多信令节点如何把一个客户端当成"一个人的一个地址"。
//
// 设计取舍见 docs/DESIGN.md §17.43。这一层只回答一个问题：
//
//   **"我要把这一帧交给客户端 X，谁负责把它送进 X 的会话？"**
//
// 单机时答案永远是"本节点"（`LocalRouter`）。多节点时答案来自共享台账
// （`RoutingStore::Lookup`：X 现在挂在哪个 node 上），送不到本节点的帧被包进一条
// `forward` 交给对端节点的链路，对端再落到它自己的会话表上。所以：
//
//   * `Router` 是接口，`LocalRouter` 是单机实现，`ClusterRouter` = 台账 + 对端链路；
//   * 业务线（`NegotiationService`/`PolicyService`）只认 `Router`，不认识集群拓扑——
//     单机测试注入 `LocalRouter`，生产注入 `ClusterRouter`，代码一行不改；
//   * **两种收件人**必须分开：`Route(client, frame)` 是"给人"，`RouteToNode(node,
//     frame)` 是"给节点"。后者存在的唯一理由是协商应答：挂起项（pending）只在发起方
//     节点上，而一条应答要配上那条已发出的请求需要发起方的 `request_id`——只有持有
//     pending 的那个节点知道它。于是 `neg_id` 里编码归属节点（`MakeNegId`），应答在
//     对端节点上认不出挂起项时按归属送回，落到 `NodeFrameHandler` 上。
//
// 三条必须写下来的边界：
//
//   1. **节点间链路是受信边界。** 一条 `forward` 进来就等同"兄弟节点说的"，不再校验
//      身份（部署上它和 Redis 是同一个信任域：能改台账的人本来就能投毒）。不要把这个
//      接口暴露给公网客户端，它们是 `signaling::Client`，但必须来自你的节点集合。
//   2. **转发只有一跳，不做多跳与环路检测。** 台账是权威的：X 挂在哪个节点，就直投
//      那个节点。多跳会把"投递失败"变成"延迟十秒后仍然失败"。
//   3. **转发本身不可靠，可靠性在内层。** 跨节点的 `forward` 帧不置 `kReliable`：
//      链路断了就是断了，`Route` 已经返回过 `kSent`（它保证的是"交给链路"，不是
//      "对方收下了"）。真正的可靠性在端到端——发起方有自己的 `request_timeout`。
//      把可靠性做在转发层只会得到"链路恢复后补发一堆过期的协商应答"。
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_SIGNALING_ROUTER_H_
#define UVPP_SIGNALING_ROUTER_H_

#include <uvpp/core/export.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/core/task.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

namespace signaling {

// ---------------------------------------------------------------------------
// neg_id 的归属编码
// ---------------------------------------------------------------------------
//
// `neg_id` 是服务端注入的相关性 id，线格式是 **string**（`tags::kNegId`），对端只原样
// 回带、不解释。所以把归属节点编进去不改变任何线格式，只改变我们自己怎么读它：
//
//     "node-a/9f2c1e4a5b6d7c80"
//
// 三条约束：
//   * 节点名不能含 `/`（`Server::Create` 会拒绝），否则归属解析有歧义；
//   * 老节点（v3.34 及以前）生成的 `neg_id` 没有 `/`，`NegIdOwner` 返回空——
//     调用方据此退化成"只可能是本节点的挂起项"，与升级前行为一致；
//   * `NegIdOwner` 取**第一个** `/` 之前的部分，所有权判断要求整串前缀相等
//     （`NegIdOwnedBy`），不做"包含"匹配：`node-a` 与 `node-ab` 必须分得开。

/// 拼一个带归属的 `neg_id`。|owner| 含 `/` 或为空、|token| 为空时返回空串（失败）。
UVPP_API std::string MakeNegId(std::string_view owner, std::string_view token);

/// 取归属节点名。没有编码归属（老格式 / 空串）时返回空。
UVPP_API std::string_view NegIdOwner(std::string_view neg_id) noexcept;

/// |neg_id| 是否归 |owner| 所有（前缀精确匹配 + 紧跟 `/`）。
UVPP_API bool NegIdOwnedBy(std::string_view neg_id, std::string_view owner) noexcept;

// ---------------------------------------------------------------------------
// 链路质量（按 node + peer 两个标签）
// ---------------------------------------------------------------------------
//
// v3.34 把这条留到集群一起做，原因就是**没有对端标识的链路质量没有意义**：一条
// 聚合的 `rtt` 在多节点部署里既不能定位是哪条链路，也不能决定该不该摘掉它。
// `loss_ppm` 是**应用层**失败率（发出去了但对端没接住/链路不在），不是 TCP 的丢包率
// ——后者对业务不可见，而前者正是"该换节点了"的信号。
struct UVPP_API LinkQuality {
  /// 本节点名（Prometheus 的 `node` 标签）。
  std::string node;
  /// 对端节点名（`peer` 标签）。
  std::string peer;
  std::uint32_t rtt_us = 0;
  std::uint32_t jitter_us = 0;
  /// 应用层失败率（百万分比）。
  std::uint32_t loss_ppm = 0;
  /// 交出去的帧数 / 失败数（`loss_ppm` 的分子分母）。
  std::uint64_t frames = 0;
  std::uint64_t failures = 0;
};

// ---------------------------------------------------------------------------
// 节点级帧
// ---------------------------------------------------------------------------

/// 收件人**不是某个客户端**的跨节点帧（协商应答、撤回这类"回到挂起项"的消息）。
///
/// 用接口而不是回调函数，是因为这类帧的认领是**状态机的事**：`NegotiationService`
/// 的 pending 表就是它的判据，认领之后还要按 `request_id` 回给发起方。
class UVPP_API NodeFrameHandler {
 public:
  virtual ~NodeFrameHandler() = default;
  /// 处理一条来自 |from_node| 的节点级帧。返回 `true` = 我认领了（哪怕是"认领但没有
  /// 可回的东西"，例如迟到的应答）；`false` = 不是我管的，交给下一条业务线。
  virtual Task<Result<bool>> HandleNodeFrame(std::string_view from_node,
                                            const Envelope& frame) = 0;
};

// ---------------------------------------------------------------------------
// Router
// ---------------------------------------------------------------------------

/// 投递结果的语义与 `Server::Delivery` 完全一致，只是把"本节点会话"换成"集群范围"：
///   `kSent`     已进本节点某条会话的发送队列，或已经交给对端节点链路；
///   `kQueued`    不在线但这条可靠，进了**本节点**的离线队列（只对本节点客户端成立）；
///   `kNotOnline` 哪儿都投不出去（台账没有 + 本节点也没有 + 没有对端链路）。
class UVPP_API Router {
 public:
  virtual ~Router() = default;

  /// 本节点名（`ServerOptions::node`）。
  virtual std::string_view node() const = 0;

  /// 把一帧交给客户端 |target|。
  ///
  /// `frame` 的 `request_id` / `flags` 由调用方决定：转发一条应答时它们必须已经盖好
  /// （`kResponse` + 发起方的 `request_id`），路由器不再改写任何头字段。
  virtual Task<Result<Server::Delivery>> Route(const ClientId& target, Envelope frame) = 0;

  /// 把一帧交给**某个节点**（节点级帧，没有客户端收件人）。|node| 等于本节点名时
  /// 直接派给本地 `NodeFrameHandler`；否则包成 `forward{target 为空}` 交给对端。
  virtual Task<Result<Server::Delivery>> RouteToNode(std::string_view node, Envelope frame) = 0;
};

// ---------------------------------------------------------------------------
// LocalRouter：单机（"集群"只有一个节点）
// ---------------------------------------------------------------------------

/// 单节点路由器：`Route` 就是 `Server::DeliverFrame`，`Handle` 处理误投进来的 `forward`。
///
/// 它在单机部署里不是可有可无的薄壳：业务线只认 `Router`，单机与集群的差别被压到
/// 构造那一个参数上，测试与生产走同一条代码路径。
class UVPP_API LocalRouter final : public Router,
                                   public Service,
                                   public std::enable_shared_from_this<LocalRouter> {
 public:
  static Result<std::shared_ptr<LocalRouter>> Create(std::shared_ptr<Server> server);

  std::string_view node() const override;
  Task<Result<Server::Delivery>> Route(const ClientId& target, Envelope frame) override;
  Task<Result<Server::Delivery>> RouteToNode(std::string_view node, Envelope frame) override;

  /// 处理 `forward`（集群链路误投到单机节点、或集群里 target 就在本节点）。
  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  /// 注册节点级帧的处理器。顺序即优先级（与 `ServiceChain` 同一套约定）。
  void AddNodeHandler(std::shared_ptr<NodeFrameHandler> handler);

  /// 把一条节点级帧派给本地处理器。没有处理器认领 = `false`。
  Task<Result<bool>> DispatchNodeFrame(std::string_view from_node, const Envelope& frame);

  std::size_t handlers() const noexcept { return handlers_.size(); }

  /// 绑定的 `Server`（可能已销毁：路由器由 Server 的链持有，见下）。
  std::shared_ptr<Server> server() const { return server_.lock(); }

  ~LocalRouter() override;

 private:
  explicit LocalRouter(std::shared_ptr<Server> server);

  /// **弱引用是必须的，不是优化。** 典型装配是 `Server → ServiceChain →
  /// LocalRouter → Server`：这里存 `shared_ptr` 就是一个环，`Server`（连同它的会话表、
  /// 离线队列、统计）永远不会析构。ASan 的 LeakSan 会直接抓到它。
  std::weak_ptr<Server> server_;
  /// 节点名在构造期拷一份：`node()` 返回 `string_view`，若指向 Server 内部的字符串，
  /// Server 一销毁这个 view 就是悬垂的。
  std::string node_;
  std::vector<std::shared_ptr<NodeFrameHandler>> handlers_;
};

// ---------------------------------------------------------------------------
// PeerLink：一条到另一个信令节点的链路
// ---------------------------------------------------------------------------

/// 节点间链路。抽象出来是因为"节点之间怎么连"和"节点之间传什么"是两件事：
/// 现在用 `signaling::Client`（一条长连接 + 握手），将来换成 KCP 或 TLS 双向认证
/// 不需要动 `ClusterRouter`。
class UVPP_API PeerLink {
 public:
  virtual ~PeerLink() = default;

  virtual std::string_view node() const = 0;
  virtual bool connected() const = 0;
  /// 送一帧。`kSent` 的语义是"交给链路"，不是"对端处理了"。
  virtual Task<Result<void>> Send(const Envelope& frame) = 0;
  /// 链路的单帧上限（含外层头）。路由器用它提前拒绝"包进去就超限"的转发——
  /// 那种失败在发送方看起来像网络故障，其实是一条永远送不出去的帧。
  virtual std::size_t max_frame_bytes() const = 0;
  /// 链路质量（`rtt`/`jitter` 来自握手心跳；失败率由路由器自己记）。
  virtual LinkQuality quality() const;
};

/// 用 `signaling::Client` 实现的链路：节点的对端节点就是"另一个信令服务端"。
///
/// 它**不**在这个 `Client` 上注册任何业务路由（握手用 `device_hint = "node:<name>"`，
/// 是否放行由对端的 `AuthVerifier` 决定）：节点间链路的鉴权和普通客户端走同一个口子，
/// 少一个只在生产环境才被打开的后门。
class UVPP_API ClientPeerLink final : public PeerLink {
 public:
  static Result<std::shared_ptr<ClientPeerLink>> Create(std::shared_ptr<Client> client,
                                                        std::string node);
  std::string_view node() const override;
  bool connected() const override;
  Task<Result<void>> Send(const Envelope& frame) override;
  std::size_t max_frame_bytes() const override;
  LinkQuality quality() const override;

  const std::shared_ptr<Client>& client() const noexcept { return client_; }

 private:
  ClientPeerLink(std::shared_ptr<Client> client, std::string node);

  std::shared_ptr<Client> client_;
  std::string node_;
};

// ---------------------------------------------------------------------------
// ClusterRouter：多节点
// ---------------------------------------------------------------------------

struct UVPP_API ClusterOptions {
  /// 本节点名。必须与 `ServerOptions::node` 一致（不一致等于把归属判断做反）。
  std::string node;
  /// 共享台账（Redis/etcd 的实现，或测试里的内存版）。空 = 退化成单机路由。
  std::shared_ptr<RoutingStore> routing;
};

struct UVPP_API RouterStats {
  std::uint64_t local = 0;        ///< 直接落到本节点会话
  std::uint64_t remote = 0;       ///< 交给对端链路
  std::uint64_t inbound = 0;      ///< 从对端收到的 `forward`
  std::uint64_t node_frames = 0;  ///< 节点级帧（无 target）认领次数
  std::uint64_t unroutable = 0;   ///< 台账说在对端、但没有那条链路
  std::uint64_t oversize = 0;     ///< 包成 `forward` 之后超过链路单帧上限
  std::uint64_t malformed = 0;    ///< `forward` 体不合法
};

class UVPP_API ClusterRouter final : public Router,
                                     public Service,
                                     public std::enable_shared_from_this<ClusterRouter> {
 public:
  static Result<std::shared_ptr<ClusterRouter>> Create(ClusterOptions options,
                                                       std::shared_ptr<Server> local);

  /// 登记一条出方向链路（key = `link->node()`）。重复登记以新链路为准：
  /// 重连时新 `Client` 换掉旧的，不能出现"两条链路都以为自己在用"。
  void AttachPeer(std::shared_ptr<PeerLink> link);
  void DetachPeer(std::string_view node);
  std::size_t peer_count() const;

  std::string_view node() const override;
  Task<Result<Server::Delivery>> Route(const ClientId& target, Envelope frame) override;
  Task<Result<Server::Delivery>> RouteToNode(std::string_view node, Envelope frame) override;

  /// 处理 `forward`：target 有效 = 落本节点会话；为空 = 派给节点级处理器。
  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  void AddNodeHandler(std::shared_ptr<NodeFrameHandler> handler);

  /// 每条已登记链路一条（`node` = 本节点，`peer` = 对端）。
  std::vector<LinkQuality> links() const;

  RouterStats stats() const noexcept { return stats_; }
  const ClusterOptions& options() const noexcept { return options_; }

  ~ClusterRouter() override;

 private:
  ClusterRouter(ClusterOptions options, std::shared_ptr<LocalRouter> local);

  Task<Result<Server::Delivery>> SendToPeer(std::string_view node, Envelope frame,
                                            std::optional<ClientId> target);
  std::shared_ptr<PeerLink> Peer(std::string_view node) const;

  struct PeerState {
    std::shared_ptr<PeerLink> link;
    std::uint64_t sent = 0;
    std::uint64_t failed = 0;
  };

  ClusterOptions options_;
  std::shared_ptr<LocalRouter> local_;
  std::map<std::string, PeerState, std::less<>> peers_;
  RouterStats stats_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_ROUTER_H_
