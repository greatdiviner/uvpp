// uvpp - signaling::NegotiationService（P2P 协商：把两个人拉到一个房间里）。
//
// 设计取舍见 docs/DESIGN.md §17.41。这个服务只做四件事，而且顺序不能换：
//
//   1. **预校验**：票据（谁查过这块、票只能用一次）、在线、策略/阻断、配额、限速。
//      失败当场回一条 `negotiate_answer`（带 `kResponse`），不让请求方等。
//   2. **转发**：把协商原封不动交给对端，只填三样东西——相关性 id、`from`、清掉票据。
//      票据是发起方与服务端之间的事，转发出去等于让对端（或任何抓包的人）拿着一张
//      能重放的串。
//   3. **配对**：对端的回答按 `neg_id` 找回到发起方那条**已发出的请求**上
//      （`Server::DeliverReply`）。协商的结论可能十秒后才到，所以它不能靠
//      `Service::Handle` 的返回值——那条路只在"同一 tick 内就有答案"时成立。
//   4. **兜底**：超时或对端失败时给一个能用的地址（中继优先，其次回源）。打洞本来
//      就会失败，失败之后没有下一步才是问题。
//
// 协商层**不解释载荷**：`Negotiate::body` 是 `ice::` 的候选、SDP 片段还是私有握手，
// 库不管。这条边界让 ICE 的线格式可以独立演进，也让这个服务能被非 ICE 的传输复用。

#ifndef UVPP_SIGNALING_NEGOTIATE_H_
#define UVPP_SIGNALING_NEGOTIATE_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/resilience/rate_limit.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_router.h>
#include <uvpp/signaling/signaling_policy.h>
#include <uvpp/signaling/signaling_query.h>  // TicketRegistry（票据台账，兑现点在这一层）
#include <uvpp/core/task.h>

namespace uvpp {

class Loop;
class Server;
class Session;

namespace signaling {

struct UVPP_API NegotiationOptions {
  /// 从"转发给对端"到"收到回答"的上限。到点回 `kTimeout`。
  ///
  /// 它比 ICE 自己的超时短：协商层的超时只是"别让发起方挂死"，真正的候选收集与
  /// 连通性检查在 `body` 里自己算时间。
  std::chrono::milliseconds answer_timeout{10'000};
  /// 全局挂起项上限（每个挂起项占一次转发与一个定时器）。
  std::size_t max_pending = 4096;
  /// 单个发起方的挂起项上限。一个人同时跟八个对端谈，已经足够多了。
  std::size_t max_pending_per_client = 8;
  /// 每个客户端每分钟最多发起几次（`PolicyDocument::max_p2p_per_minute` 优先）。
  std::uint32_t max_per_minute = 30;
  /// 必须带票据。关掉它只适合单机联调：**没有票据就没有"谁查过这块"的证据**，
  /// 关掉等于让任何人凭一个 `file_id` 去骚扰任意节点。
  bool require_ticket = true;
  /// 失败/超时时附上兜底地址。
  bool fallback_on_failure = true;
};

struct UVPP_API NegotiationStats {
  std::uint64_t requested = 0;
  std::uint64_t relayed = 0;
  std::uint64_t answered = 0;      ///< 对端给了 `kOk`
  std::uint64_t failed = 0;        ///< 对端拒绝 / 打洞失败 / 服务端代答失败
  std::uint64_t timed_out = 0;
  std::uint64_t cancelled = 0;
  std::uint64_t denied = 0;        ///< 票据、策略、阻断
  std::uint64_t ticket_rejected = 0;
  std::uint64_t peer_offline = 0;
  std::uint64_t quota = 0;
  std::uint64_t stale_answers = 0; ///< 找不到挂起项的回答（已超时/已取消）
  std::uint64_t fallback_offered = 0;
  /// 跨节点转发的帧数（发起方向 + 应答方向各算一次）。
  std::uint64_t forwarded = 0;
  std::size_t pending = 0;
};

/// P2P 协商业务线。
class UVPP_API NegotiationService final : public Service,
                                          public NodeFrameHandler,
                                          public std::enable_shared_from_this<NegotiationService> {
 public:
  struct Deps {
    /// 在线检查。空 = 一律视为在线（只适合测试）。
    std::shared_ptr<RoutingStore> routing;
    /// 票据验签。`require_ticket` 时必须给，否则协商一律 `kUnsupported`
    /// （部署错误要在第一跳暴露，而不是让每个客户端都拿到一张假票）。
    std::shared_ptr<TicketSigner> tickets;
    /// 一次性台账（`QueryService` 签的票在这里兑现）。空 = 不查重放。
    std::shared_ptr<TicketRegistry> registry;
    /// ACL / 配额 / 阻断。空 = 全放行。
    std::shared_ptr<PolicyStore> policy;
    /// 回源兜底：给一个 `file_id` 换一个能直接取数据的地址。空 = 只中继。
    std::function<Result<Endpoint>(std::string_view file_id)> origin;
    /// 跨节点投递（3.35）。空 = 只投本节点（单机行为，与 v3.34 完全一致）。
    ///
    /// 给了它，`neg_id` 会带上归属节点：对端节点认不出挂起项时，按归属把应答送回
    /// 本节点（`HandleNodeFrame`），否则一条跨节点协商只能等到超时。
    std::shared_ptr<Router> router;
  };

  static Result<std::shared_ptr<NegotiationService>> Create(Deps deps,
                                                            NegotiationOptions options = {});

  /// 转发与代答都要 `Server`。**持有 weak_ptr**：Server 持有 Service，强引用就是环。
  void AttachServer(std::shared_ptr<Server> server);

  /// 挂上跨节点路由器（晚于构造时用这个）。**持有 weak_ptr**，理由同上。
  /// 路由器必须同时注册成节点级帧处理器：`router->AddNodeHandler(negotiation)`。
  void AttachRouter(std::shared_ptr<Router> router);

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  /// 节点级帧：兄弟节点把一条"回不到自己挂起项的"应答/撤回送回来。
  ///
  /// 认领判据只有一条：`neg_id` 的归属前缀是本节点（`NegIdOwnedBy`）。**不校验**
  /// 发送方是谁——节点间链路是受信边界（与共享台账同一信任域），把校验做在这里
  /// 得到的是"多一层不像鉴权的鉴权"。
  Task<Result<bool>> HandleNodeFrame(std::string_view from_node, const Envelope& frame) override;

  /// 清掉一个到期的挂起项并代答。公开只是因为超时协程需要一个可命名的入口；
  /// 业务不需要直接调用。
  Task<void> ExpirePending(std::string neg_id);

  const NegotiationOptions& options() const noexcept { return options_; }
  NegotiationStats stats() const;

  ~NegotiationService() override;

 private:
  struct Pending {
    std::string neg_id;
    ClientId initiator;
    ClientId peer;
    std::uint32_t request_id = 0;
    std::string p2p_session_id;
    std::string file_id;
    std::uint32_t block_id = 0;
    std::uint32_t flags = 0;
    std::chrono::steady_clock::time_point deadline;
  };

  NegotiationService(Deps deps, NegotiationOptions options);

  Task<Result<ServiceReply>> OnNegotiate(std::shared_ptr<Session> session,
                                         const Envelope& request);
  Task<Result<ServiceReply>> OnAnswer(std::shared_ptr<Session> session,
                                      const Envelope& request);
  Task<Result<ServiceReply>> OnCancel(std::shared_ptr<Session> session,
                                      const Envelope& request);

  /// `OnAnswer` 与 `HandleNodeFrame` 的公共尾巴：按 `neg_id` 找挂起项、收尾、回发起方。
  ///
  /// |responder| 为空 = 这条结论来自节点链路（没有"谁答的"这回事）；
  /// |from_node| 为真时既不校验答方身份、也不再往别的节点转（防环）。
  Task<Result<ServiceReply>> Conclude(const NegotiateAnswer& answer, const Envelope& request,
                                      const ClientId& responder, bool from_node);

  /// 撤回的公共尾巴：找出挂起项、清配额、给两端各自一个结论。
  Task<Result<NegotiateAnswer>> ConcludeCancel(const NegotiateCancel& cancel, const ClientId& who,
                                               bool from_node);

  /// 本节点名（`router` 优先，其次 `server`）。空 = 两个都没挂上。
  std::string NodeName() const;

  /// 预校验（票据 + 在线 + 策略 + 配额 + 限速）。失败返回该回给发起方的 `Status`。
  Task<Result<Status>> Precheck(const ClientId& initiator, const Negotiate& request);

  /// 组装失败应答：能兜底就给兜底。
  Task<NegotiateAnswer> Failure(const ClientId& initiator, const Negotiate& request,
                                Status status, std::string detail);

  /// 找兜底地址：中继优先，其次回源。`kNone` = 没有。
  Task<Result<std::pair<FallbackKind, Endpoint>>> FallbackFor(const ClientId& initiator,
                                                             std::string_view file_id);

  std::size_t PendingOf(const ClientId& client) const;

  Deps deps_;
  NegotiationOptions options_;
  std::weak_ptr<Server> server_;
  std::weak_ptr<Router> router_;
  std::map<std::string, Pending> pending_;
  std::map<ClientId, std::size_t> per_client_;
  std::map<ClientId, TokenBucket> buckets_;
  NegotiationStats stats_;
};

/// 客户端侧的协商门面。
///
/// 它**不**抢 `Client::Receive()`：对端推来的 `negotiate` 是业务要处理的事件，不是你
/// 一次调用的返回值。所以这里只有"发起、回答、撤回"三个动作，收事件仍然是
/// `Receive()`（`NegotiateAnswer` 那种迟到代答由 `Request()` 内部配对，不会跑到收件箱）。
class UVPP_API NegotiationClient final : public std::enable_shared_from_this<NegotiationClient> {
 public:
  static Result<std::shared_ptr<NegotiationClient>> Create(std::shared_ptr<signaling::Client> client);

  /// 发起协商并等结论。`UV_ETIMEDOUT` = 服务端没回；业务失败（对端拒绝/打洞失败/
  /// 无票据）在 `NegotiateAnswer::status` 里，不是 `Result` 的错误。
  /// 注意参数类型必须写全 `signaling::Negotiate`：成员函数名 `Negotiate` 会隐藏同名类型。
  Task<Result<NegotiateAnswer>> Negotiate(signaling::Negotiate request, CancelToken token = {});

  /// 回答对端（用 `Send`，不是 `Request`：一条回答没有"再被回答"这回事）。
  Result<void> Respond(const NegotiateAnswer& answer);

  /// 撤回一条挂起中的协商。服务端会把结论统一成 `kCancelled` 回给你，所以这也是
  /// 一次请求——"我撤了"必须能确认，否则调用方不知道该不该继续等。
  Task<Result<NegotiateAnswer>> Cancel(std::string p2p_session_id, std::string neg_id,
                                       Status reason = Status::kCancelled);

 private:
  explicit NegotiationClient(std::shared_ptr<signaling::Client> client);

  std::shared_ptr<signaling::Client> client_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_NEGOTIATE_H_
