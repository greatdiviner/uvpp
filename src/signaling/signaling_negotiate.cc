// uvpp - signaling::NegotiationService / NegotiationClient（实现）。
//
// 三条贯穿本文件的规则：
//
//   1. **预校验全部在转发之前**。一张用过一次的票据、一个被阻断的对端、一个超额的
//      客户端，都要在"惊动对端"之前被拦住——否则被骚扰的是无辜的节点。
//   2. **结论可能十秒后才到**，所以代答只能走 `Server::DeliverReply`（带 `request_id`）。
//      `Service::Handle` 的返回值只在"同一个 tick 内就有答案"时成立。
//   3. **超时是一条真实存在的路径**，不是一个 try/catch 的兜底。`ExpirePending` 与正常
//      回答走同一段代答代码，所以"超时之后对端又答了"只会被计成 `stale_answers`。

#include <algorithm>
#include <chrono>
#include <utility>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/platform/random.h>
#include <uvpp/signaling/signaling_negotiate.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace signaling {

namespace {

std::string NewNegId() {
  std::string id;
  if (RandomHex(&id, 8) != 0) {
    id.clear();
  }
  return id;
}

ServiceReply Replied(Message message) { return ServiceReply::Of(std::move(message)); }

/// 超时协程：等 `timeout` 之后请服务清掉挂起项。它拿着 `shared_ptr`，所以服务比它先
/// 析构也不会 UAF；而"醒来发现挂起项已经没了"是正常路径（对端及时答了）。
Task<void> ExpireLater(std::shared_ptr<NegotiationService> service, std::string neg_id,
                       std::chrono::milliseconds timeout) {
  co_await SleepFor(timeout);
  co_await service->ExpirePending(std::move(neg_id));
}

}  // namespace

// ---------------------------------------------------------------------------
// NegotiationService
// ---------------------------------------------------------------------------

NegotiationService::NegotiationService(Deps deps, NegotiationOptions options)
    : deps_(std::move(deps)), options_(options) {
  if (deps_.router) {
    router_ = deps_.router;
  }
}

NegotiationService::~NegotiationService() = default;

Result<std::shared_ptr<NegotiationService>> NegotiationService::Create(Deps deps,
                                                                      NegotiationOptions options) {
  if (options.require_ticket && !deps.tickets) {
    // 没有验签器就不能要求票据：这不是"少一个依赖"，是"这条业务线不成立"。
    // 在第一跳失败，比让每个客户端拿到一张没人验的票好得多。
    return Error(UV_ENOTSUP);
  }
  if (options.max_pending_per_client > options.max_pending) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<NegotiationService>(new NegotiationService(std::move(deps), options));
}

void NegotiationService::AttachServer(std::shared_ptr<Server> server) {
  server_ = std::move(server);
}

NegotiationStats NegotiationService::stats() const {
  NegotiationStats copy = stats_;
  copy.pending = pending_.size();
  return copy;
}

std::size_t NegotiationService::PendingOf(const ClientId& client) const {
  auto it = per_client_.find(client);
  return it == per_client_.end() ? 0 : it->second;
}

Task<Result<Status>> NegotiationService::Precheck(const ClientId& initiator,
                                                  const Negotiate& request) {
  if (!initiator.valid() || !request.peer.valid()) {
    co_return Status::kBadRequest;
  }
  if (initiator == request.peer) {
    // 自己跟自己协商：业务上无意义，且会让"配对"逻辑出现自环。
    co_return Status::kBadRequest;
  }
  if (request.p2p_session_id.empty() || request.file_id.empty()) {
    co_return Status::kBadRequest;
  }

  // 限速：`PolicyDocument` 里的配额优先于选项（业务能在不重启服务的情况下收紧）。
  std::uint32_t per_minute = options_.max_per_minute;
  if (deps_.policy) {
    auto policy = co_await deps_.policy->Get(initiator);
    if (!policy) {
      co_return Status::kUnsupported;
    }
    if (!policy->allow_p2p) {
      co_return Status::kP2pDenied;
    }
    if (policy->max_p2p_per_minute != 0) {
      per_minute = policy->max_p2p_per_minute;
    }
  }
  if (per_minute != 0) {
    auto it = buckets_.find(initiator);
    if (it == buckets_.end()) {
      // 桶满启动：第一分钟允许 `per_minute` 次，之后按分钟补充。
      it = buckets_
               .emplace(initiator, TokenBucket(static_cast<double>(per_minute) / 60.0,
                                               static_cast<double>(per_minute)))
               .first;
    }
    if (!it->second.TryTake(1.0)) {
      co_return Status::kQuotaExceeded;
    }
  }

  // 阻断：对端被封 = 别去连他；自己被封 = 什么都别发起。
  if (deps_.policy) {
    const std::int64_t now = UnixSeconds();
    auto peer_blocked = co_await deps_.policy->IsBlocked(request.peer, now);
    if (!peer_blocked) {
      co_return Status::kUnsupported;
    }
    if (*peer_blocked) {
      co_return Status::kP2pDenied;
    }
    auto self_blocked = co_await deps_.policy->IsBlocked(initiator, now);
    if (!self_blocked) {
      co_return Status::kUnsupported;
    }
    if (*self_blocked) {
      co_return Status::kP2pDenied;
    }
  }

  // 票据：验签 → 逐字段比对 → 一次性兑现。
  if (options_.require_ticket || deps_.tickets) {
    if (!deps_.tickets) {
      co_return Status::kUnsupported;
    }
    if (request.ticket.empty()) {
      co_return Status::kP2pDenied;
    }
    auto claims = deps_.tickets->Verify(request.ticket, UnixSeconds());
    if (!claims) {
      co_return Status::kP2pDenied;
    }
    // 票据把"谁、对谁、哪一块"写死在里面：任何一项对不上，都说明它要么是别人的票，
    // 要么是别的事由的票。这两种都必须拒，且**不能**给出具体哪一项不对（会变成探测）。
    if (claims->issuer != initiator || claims->peer != request.peer ||
        claims->file_id != request.file_id || claims->block_id != request.block_id) {
      co_return Status::kP2pDenied;
    }
    if (deps_.registry) {
      auto fresh = co_await deps_.registry->Consume(request.ticket, UnixSeconds());
      if (!fresh) {
        co_return Status::kUnsupported;
      }
      if (!*fresh) {
        co_return Status::kP2pDenied;
      }
    }
  }

  // 在线：路由表说不在线就是不在线（TTL 由心跳续，节点崩了自然过期）。
  if (deps_.routing) {
    auto record = co_await deps_.routing->Lookup(request.peer);
    if (!record) {
      co_return Status::kPeerOffline;
    }
  }

  // 配额：全局与单客户端两道。必须放在票据兑现**之后**吗？不——放在之前更好，
  // 但票据是一次性的，先扣配额再验票会让"配额满了"烧掉一张票。所以顺序是：
  // 限速 → 策略 → 票据 → 在线 → 配额。
  if (pending_.size() >= options_.max_pending ||
      PendingOf(initiator) >= options_.max_pending_per_client) {
    co_return Status::kQuotaExceeded;
  }
  co_return Status::kOk;
}

Task<Result<std::pair<FallbackKind, Endpoint>>> NegotiationService::FallbackFor(
    const ClientId& initiator, std::string_view file_id) {
  if (!options_.fallback_on_failure) {
    co_return std::make_pair(FallbackKind::kNone, Endpoint{});
  }
  if (deps_.policy) {
    auto policy = co_await deps_.policy->Get(initiator);
    if (policy) {
      for (const Endpoint& relay : policy->relay) {
        if (relay.valid()) {
          co_return std::make_pair(FallbackKind::kRelay, relay);
        }
      }
    }
  }
  if (deps_.origin) {
    auto origin = deps_.origin(file_id);
    if (origin && origin->valid()) {
      co_return std::make_pair(FallbackKind::kOrigin, *origin);
    }
  }
  co_return std::make_pair(FallbackKind::kNone, Endpoint{});
}

Task<NegotiateAnswer> NegotiationService::Failure(const ClientId& initiator,
                                                  const Negotiate& request, Status status,
                                                  std::string detail) {
  NegotiateAnswer answer;
  answer.p2p_session_id = request.p2p_session_id;
  answer.status = status;
  answer.detail = std::move(detail);
  auto fallback = co_await FallbackFor(initiator, request.file_id);
  if (fallback && fallback->first != FallbackKind::kNone) {
    answer.fallback_kind = fallback->first;
    answer.fallback = fallback->second;
    ++stats_.fallback_offered;
  }
  co_return answer;
}

Task<Result<ServiceReply>> NegotiationService::Handle(
    std::shared_ptr<Session> session, const Envelope& request) {
  switch (request.type) {
    case MessageType::kNegotiate:
      co_return co_await OnNegotiate(std::move(session), request);
    case MessageType::kNegotiateAnswer:
      co_return co_await OnAnswer(std::move(session), request);
    case MessageType::kNegotiateCancel:
      co_return co_await OnCancel(std::move(session), request);
    default:
      co_return ServiceReply::Ignored();
  }
}

Task<Result<ServiceReply>> NegotiationService::OnNegotiate(
    std::shared_ptr<Session> session, const Envelope& request) {
  ++stats_.requested;
  auto parsed = ParseMessage(request);
  if (!parsed) {
    NegotiateAnswer bad;
    bad.status = Status::kBadRequest;
    bad.detail = "negotiate: 体不合法";
    co_return Replied(Message{std::move(bad)});
  }
  auto* negotiate = std::get_if<Negotiate>(&*parsed);
  if (negotiate == nullptr) {
    NegotiateAnswer bad;
    bad.status = Status::kBadRequest;
    bad.detail = "negotiate: 体不合法";
    co_return Replied(Message{std::move(bad)});
  }
  const ClientId initiator = session ? session->client_id() : ClientId{};
  Negotiate& request_body = *negotiate;

  // 幂等：同一轮尝试、同一个对端重复发来，就是"我还在等"，不是新的一次。
  // 直接回 `kDuplicate`，让客户端继续等原来那条——重开一次会烧掉另一张票。
  for (const auto& entry : pending_) {
    const Pending& pending = entry.second;
    if (pending.initiator == initiator && pending.p2p_session_id == request_body.p2p_session_id &&
        pending.peer == request_body.peer) {
      NegotiateAnswer duplicate;
      duplicate.p2p_session_id = request_body.p2p_session_id;
      duplicate.neg_id = pending.neg_id;
      duplicate.status = Status::kDuplicate;
      duplicate.detail = "negotiate: 同一个会话正在协商中";
      co_return Replied(Message{std::move(duplicate)});
    }
  }

  auto status = co_await Precheck(initiator, request_body);
  if (!status) {
    co_return Error(status.error());
  }
  if (*status != Status::kOk) {
    switch (*status) {
      case Status::kPeerOffline:
        ++stats_.peer_offline;
        break;
      case Status::kQuotaExceeded:
        ++stats_.quota;
        break;
      case Status::kP2pDenied:
        ++stats_.ticket_rejected;
        ++stats_.denied;
        break;
      default:
        ++stats_.denied;
        break;
    }
    co_return Replied(Message{co_await Failure(initiator, request_body, *status,
                                                  "negotiate: 预校验未通过")});
  }

  auto server = server_.lock();
  if (!server) {
    co_return Replied(Message{co_await Failure(initiator, request_body, Status::kUnsupported,
                                              "negotiate: 服务端未就绪")});
  }

  // `neg_id` 带上归属节点：跨节点时对端凭它把应答送回持有挂起项的节点。
  // 没有归属（NodeName 为空）就没法做跨节点认领，此时退回老格式（只有随机串）——
  // 单机部署里那正是正确行为，而集群部署里 NodeName 必然非空。
  const std::string node = NodeName();
  Pending pending;
  if (!node.empty()) {
    pending.neg_id = MakeNegId(node, NewNegId());
  } else {
    pending.neg_id = NewNegId();
  }
  if (pending.neg_id.empty()) {
    co_return Error(UV_ENOMEM);
  }
  pending.initiator = initiator;
  pending.peer = request_body.peer;
  pending.request_id = request.request_id;
  pending.p2p_session_id = request_body.p2p_session_id;
  pending.file_id = request_body.file_id;
  pending.block_id = request_body.block_id;
  pending.flags = request_body.flags;
  pending.deadline = std::chrono::steady_clock::now() + options_.answer_timeout;

  // 转发给对端：填 `neg_id`、把 `peer` 改成发起方、**清掉票据**。
  Negotiate forward;
  forward.p2p_session_id = pending.p2p_session_id;
  forward.neg_id = pending.neg_id;
  forward.peer = initiator;
  forward.file_id = pending.file_id;
  forward.block_id = pending.block_id;
  forward.body = request_body.body;
  forward.flags = pending.flags;

  // **先登记，再转发**。`Deliver` 会挂起（等对端的发送队列），而对端完全可能在
  // 本协程恢复之前就把回答送回来。反过来写（先发后登记）会在快链路上稳定触发一个
  // 只在生产环境偶尔出现的错：回答找不到挂起项 → 当成迟到回答丢掉 → 发起方白等
  // 一整个 `answer_timeout`，然后拿到一个假的"超时"。
  const std::string neg_id = pending.neg_id;
  pending_.emplace(neg_id, pending);
  ++per_client_[initiator];

  // 协商是**实时**消息：对端此刻不在线，排队十分钟后送到毫无意义（那时发起方早走了）。
  //
  // 有路由器就走路由器（对端可能在另一个节点上），否则退回本节点直投。两条路返回的
  // `kSent` 语义一致：本节点会话队列 / 已交给对端链路。
  Result<Server::Delivery> placed = Server::Delivery::kNotOnline;
  if (auto router = router_.lock()) {
    Envelope frame = MakeEnvelope(Message{forward});
    frame.flags = 0;
    placed = co_await router->Route(pending.peer, std::move(frame));
  } else {
    placed = co_await server->Deliver(pending.peer, Message{forward}, 0);
  }
  if (!placed || *placed != Server::Delivery::kSent) {
    // 转发不出去就把登记撤掉，否则这一条会占着配额直到超时。
    pending_.erase(neg_id);
    if (auto counter = per_client_.find(initiator); counter != per_client_.end()) {
      if (counter->second <= 1) {
        per_client_.erase(counter);
      } else {
        --counter->second;
      }
    }
    ++stats_.peer_offline;
    co_return Replied(Message{co_await Failure(initiator, request_body, Status::kPeerOffline,
                                              "negotiate: 对端不在线")});
  }
  ++stats_.relayed;

  // 超时是**唯一**必须主动推进的路径：调用方在等一条应答，不会再来问。
  auto self = shared_from_this();
  UVPP_GO(server->loop(), ExpireLater(self, neg_id, options_.answer_timeout));
  // 转发成功 = **已接手**：答复（或超时兜底）稍后由本服务自己送。这里必须用
  // `Deferred()` 而不是 `Ignored()`，否则核心会给这条请求补一个 `kUnsupported`，
  // 发起方的 `Request()` 立刻配对到那个假失败。
  co_return ServiceReply::Deferred();
}

Task<Result<ServiceReply>> NegotiationService::OnAnswer(
    std::shared_ptr<Session> session, const Envelope& request) {
  auto parsed = ParseMessage(request);
  if (!parsed) {
    co_return Error(parsed.error());
  }
  auto* answer = std::get_if<NegotiateAnswer>(&*parsed);
  if (answer == nullptr) {
    co_return Error(UV_EPROTO);
  }
  const ClientId responder = session ? session->client_id() : ClientId{};
  co_return co_await Conclude(*answer, request, responder, /*from_node=*/false);
}

Task<Result<ServiceReply>> NegotiationService::Conclude(const NegotiateAnswer& answer,
                                                        const Envelope& request,
                                                        const ClientId& responder, bool from_node) {
  auto it = pending_.find(answer.neg_id);
  if (it == pending_.end() || (!from_node && it->second.peer != responder)) {
    // 三种可能：已超时/已取消、根本不是这条协商的对端、或者这条协商的挂起项**不在
    // 本节点**（跨节点：发起方在别的节点上）。最后一种是 3.35 才有的，而且必须在这里
    // 处理：`neg_id` 带归属前缀，认得出就送回归属节点，否则一条跨节点协商永远只能等到超时。
    const std::string_view owner = NegIdOwner(answer.neg_id);
    if (!from_node && !owner.empty()) {
      auto router = router_.lock();
      if (router && owner != router->node()) {
        // 原帧送回去：归属节点自己知道那条请求的 `request_id`，也知道该回给谁。
        auto sent = co_await router->RouteToNode(owner, request);
        if (sent) {
          ++stats_.forwarded;
        } else {
          ++stats_.stale_answers;
        }
        co_return ServiceReply::Deferred();
      }
    }
    // **不回报错**：回答是一条单向消息，回一条错误只会在对端制造一个它无法处理的
    // 收件箱事件。
    ++stats_.stale_answers;
    // 已经处理（这条消息归我管），只是没有可回的东西：`Deferred` 而不是 `Ignored`，
    // 免得核心给应答方补一个 `kUnsupported`。
    co_return ServiceReply::Deferred();
  }
  Pending pending = it->second;
  pending_.erase(it);
  if (!per_client_.empty()) {
    auto counter = per_client_.find(pending.initiator);
    if (counter != per_client_.end()) {
      if (counter->second <= 1) {
        per_client_.erase(counter);
      } else {
        --counter->second;
      }
    }
  }

  NegotiateAnswer delivered = answer;
  delivered.neg_id = pending.neg_id;
  delivered.p2p_session_id = pending.p2p_session_id;
  if (delivered.status != Status::kOk) {
    ++stats_.failed;
    auto fallback = co_await FallbackFor(pending.initiator, pending.file_id);
    if (answer.fallback_kind == FallbackKind::kNone && fallback &&
        fallback->first != FallbackKind::kNone) {
      delivered.fallback_kind = fallback->first;
      delivered.fallback = fallback->second;
      ++stats_.fallback_offered;
    }
  } else {
    ++stats_.answered;
  }

  auto server = server_.lock();
  if (server) {
    (void)co_await server->DeliverReply(pending.initiator, pending.request_id,
                                        Message{delivered}, flags::kReliable);
  }
  co_return ServiceReply::Deferred();
}

Task<Result<ServiceReply>> NegotiationService::OnCancel(
    std::shared_ptr<Session> session, const Envelope& request) {
  auto parsed = ParseMessage(request);
  if (!parsed) {
    // 撤回失败也要给结论，否则调用方只能等超时。
    NegotiateAnswer bad;
    bad.status = Status::kBadRequest;
    bad.detail = "negotiate_cancel: 体不合法";
    co_return Replied(Message{std::move(bad)});
  }
  auto* cancel = std::get_if<NegotiateCancel>(&*parsed);
  if (cancel == nullptr) {
    NegotiateAnswer bad;
    bad.status = Status::kBadRequest;
    bad.detail = "negotiate_cancel: 体不合法";
    co_return Replied(Message{std::move(bad)});
  }
  const ClientId who = session ? session->client_id() : ClientId{};
  auto ack = co_await ConcludeCancel(*cancel, who, /*from_node=*/false);
  if (!ack) {
    co_return Error(ack.error());
  }
  co_return Replied(Message{std::move(*ack)});
}

Task<Result<NegotiateAnswer>> NegotiationService::ConcludeCancel(const NegotiateCancel& cancel,
                                                                 const ClientId& who,
                                                                 bool from_node) {
  auto it = pending_.find(cancel.neg_id);
  if (it == pending_.end()) {
    if (!cancel.p2p_session_id.empty()) {
      for (const auto& entry : pending_) {
        if (entry.second.p2p_session_id == cancel.p2p_session_id &&
            (from_node || entry.second.initiator == who || entry.second.peer == who)) {
          it = pending_.find(entry.first);
          break;
        }
      }
    }
  }
  if (it == pending_.end()) {
    // 跨节点：撤回来自对端节点，而挂起项在归属节点上 → 送回归属节点，由它给发起方结论。
    const std::string_view owner = NegIdOwner(cancel.neg_id);
    if (!from_node && !owner.empty()) {
      auto router = router_.lock();
      if (router && owner != router->node()) {
        Envelope frame = MakeEnvelope(Message{cancel});
        auto sent = co_await router->RouteToNode(owner, std::move(frame));
        if (sent) {
          ++stats_.forwarded;
        }
        // 给撤回方一个结论：它只关心"撤了没有"，而路已经走对了。
        NegotiateAnswer forwarded;
        forwarded.p2p_session_id = cancel.p2p_session_id;
        forwarded.neg_id = cancel.neg_id;
        forwarded.status = Status::kCancelled;
        forwarded.detail = "negotiate_cancel: 已送到归属节点";
        co_return forwarded;
      }
    }
    NegotiateAnswer gone;
    gone.p2p_session_id = cancel.p2p_session_id;
    gone.neg_id = cancel.neg_id;
    gone.status = Status::kCancelled;
    gone.detail = "negotiate_cancel: 没有挂起项";
    co_return gone;
  }
  if (!from_node && it->second.initiator != who && it->second.peer != who) {
    NegotiateAnswer denied;
    denied.p2p_session_id = cancel.p2p_session_id;
    denied.neg_id = cancel.neg_id;
    denied.status = Status::kP2pDenied;
    denied.detail = "negotiate_cancel: 不是这条协商的参与方";
    co_return denied;
  }

  Pending pending = it->second;
  pending_.erase(it);
  if (auto counter = per_client_.find(pending.initiator); counter != per_client_.end()) {
    if (counter->second <= 1) {
      per_client_.erase(counter);
    } else {
      --counter->second;
    }
  }
  ++stats_.cancelled;

  auto server = server_.lock();
  auto router = router_.lock();
  NegotiateCancel notice;
  notice.p2p_session_id = pending.p2p_session_id;
  notice.neg_id = pending.neg_id;
  notice.reason = cancel.reason != Status::kCancelled ? cancel.reason : Status::kCancelled;

  const bool initiator_cancelled = from_node || who == pending.initiator;
  if (server) {
    if (initiator_cancelled) {
      // 撤回方是发起方 → 告诉对端别谈了（单向：对端不需要再回答），
      // 同时**必须**给自己那条还挂着的 `Negotiate()` 一个结论。少了这一步，
      // `Cancel()` 拿到 `kCancelled` 而 `Negotiate()` 一路挂到超时——同一个客户端
      // 对同一次尝试得到两个互相矛盾的结论，最难查的那种不一致。
      if (router) {
        Envelope frame = MakeEnvelope(Message{notice});
        (void)co_await router->Route(pending.peer, std::move(frame));
      } else {
        (void)co_await server->Deliver(pending.peer, Message{notice}, 0);
      }
      NegotiateAnswer withdrawn;
      withdrawn.p2p_session_id = pending.p2p_session_id;
      withdrawn.neg_id = pending.neg_id;
      withdrawn.status = Status::kCancelled;
      withdrawn.detail = "negotiate: 发起方撤回";
      (void)co_await server->DeliverReply(pending.initiator, pending.request_id,
                                          Message{withdrawn}, flags::kReliable);
    } else {
      // 撤回方是对端 → 发起方那条请求必须有一个结论，否则它只能等超时。
      NegotiateAnswer ended;
      ended.p2p_session_id = pending.p2p_session_id;
      ended.neg_id = pending.neg_id;
      ended.status = Status::kCancelled;
      ended.detail = "negotiate: 对端撤回";
      (void)co_await server->DeliverReply(pending.initiator, pending.request_id, Message{ended},
                                          flags::kReliable);
    }
  }

  NegotiateAnswer ack;
  ack.p2p_session_id = pending.p2p_session_id;
  ack.neg_id = pending.neg_id;
  ack.status = Status::kCancelled;
  co_return ack;
}

Task<Result<bool>> NegotiationService::HandleNodeFrame(std::string_view from_node,
                                                       const Envelope& frame) {
  (void)from_node;  // 节点间链路是受信边界：认领只看 neg_id 的归属，不看是谁送来的。
  if (frame.type != MessageType::kNegotiateAnswer &&
      frame.type != MessageType::kNegotiateCancel) {
    co_return false;
  }
  auto parsed = ParseMessage(frame);
  if (!parsed) {
    co_return Error(parsed.error());
  }
  const std::string node = NodeName();
  if (node.empty()) {
    co_return false;
  }
  if (auto* answer = std::get_if<NegotiateAnswer>(&*parsed)) {
    if (!NegIdOwnedBy(answer->neg_id, node)) {
      co_return false;
    }
    (void)co_await Conclude(*answer, frame, ClientId{}, /*from_node=*/true);
    co_return true;
  }
  if (auto* cancel = std::get_if<NegotiateCancel>(&*parsed)) {
    if (!NegIdOwnedBy(cancel->neg_id, node)) {
      co_return false;
    }
    (void)co_await ConcludeCancel(*cancel, ClientId{}, /*from_node=*/true);
    co_return true;
  }
  co_return false;
}

std::string NegotiationService::NodeName() const {
  if (auto router = router_.lock()) {
    return std::string(router->node());
  }
  if (auto server = server_.lock()) {
    return server->node();
  }
  return {};
}

void NegotiationService::AttachRouter(std::shared_ptr<Router> router) {
  router_ = std::move(router);
}

Task<void> NegotiationService::ExpirePending(std::string neg_id) {
  auto it = pending_.find(neg_id);
  if (it == pending_.end()) {
    // 已经答过/撤过：超时协程醒来什么都不该做。
    co_return;
  }
  Pending pending = it->second;
  pending_.erase(it);
  if (auto counter = per_client_.find(pending.initiator); counter != per_client_.end()) {
    if (counter->second <= 1) {
      per_client_.erase(counter);
    } else {
      --counter->second;
    }
  }
  ++stats_.timed_out;

  Negotiate failed;
  failed.p2p_session_id = pending.p2p_session_id;
  failed.peer = pending.peer;
  failed.file_id = pending.file_id;
  failed.block_id = pending.block_id;
  NegotiateAnswer answer = co_await Failure(pending.initiator, failed, Status::kTimeout,
                                            "negotiate: 对端未在期限内回答");
  answer.neg_id = pending.neg_id;

  auto server = server_.lock();
  if (!server) {
    co_return;
  }
  (void)co_await server->DeliverReply(pending.initiator, pending.request_id, Message{answer},
                                      flags::kReliable);
  NegotiateCancel notice;
  notice.p2p_session_id = pending.p2p_session_id;
  notice.neg_id = pending.neg_id;
  notice.reason = Status::kTimeout;
  if (auto router = router_.lock()) {
    Envelope frame = MakeEnvelope(Message{notice});
    (void)co_await router->Route(pending.peer, std::move(frame));
  } else {
    (void)co_await server->Deliver(pending.peer, Message{notice}, 0);
  }
}

// ---------------------------------------------------------------------------
// NegotiationClient
// ---------------------------------------------------------------------------

NegotiationClient::NegotiationClient(std::shared_ptr<signaling::Client> client)
    : client_(std::move(client)) {}

Result<std::shared_ptr<NegotiationClient>> NegotiationClient::Create(
    std::shared_ptr<signaling::Client> client) {
  if (!client) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<NegotiationClient>(new NegotiationClient(std::move(client)));
}

Task<Result<NegotiateAnswer>> NegotiationClient::Negotiate(signaling::Negotiate request,
                                                           CancelToken token) {
  // 票据由调用方从 `Offer::ticket` 填进来；这里不替它猜。
  auto reply = co_await client_->Request(Message{std::move(request)}, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  auto* answer = std::get_if<NegotiateAnswer>(&*reply);
  if (answer == nullptr) {
    // 服务端在失败路径上也可能回 `error{...}`（例如 Deployment 没配验签器）。
    if (auto* error = std::get_if<ErrorReply>(&*reply)) {
      NegotiateAnswer converted;
      converted.status = error->status;
      converted.detail = error->detail;
      co_return converted;
    }
    co_return Error(UV_EPROTO);
  }
  co_return *answer;
}

Result<void> NegotiationClient::Respond(const NegotiateAnswer& answer) {
  return client_->Send(Message{answer});
}

Task<Result<NegotiateAnswer>> NegotiationClient::Cancel(std::string p2p_session_id,
                                                        std::string neg_id, Status reason) {
  NegotiateCancel cancel;
  cancel.p2p_session_id = std::move(p2p_session_id);
  cancel.neg_id = std::move(neg_id);
  cancel.reason = reason;
  auto reply = co_await client_->Request(Message{std::move(cancel)});
  if (!reply) {
    co_return Error(reply.error());
  }
  if (auto* answer = std::get_if<NegotiateAnswer>(&*reply)) {
    co_return *answer;
  }
  if (auto* error = std::get_if<ErrorReply>(&*reply)) {
    NegotiateAnswer converted;
    converted.status = error->status;
    converted.detail = error->detail;
    co_return converted;
  }
  co_return Error(UV_EPROTO);
}

}  // namespace signaling
}  // namespace uvpp
