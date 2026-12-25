// uvpp - signaling::QueryService / QueryClient（实现）。
//
// 设计取舍见 signaling_query.h 的顶部注释与 docs/DESIGN.md §17.40。三条贯穿本文件的规则：
//
//   1. **查询路径不写状态，只读**。除了热度计数与订阅表，"查询"对服务端没有任何副作用。
//      调度一旦开始写状态，"为什么给我这个候选"就再也解释不清了。
//   2. **通知由目录触发**。`OnReplicaChanged` 是唯一产生 `notify` 的地方；查询永远不推。
//   3. **推送不阻塞目录写入**。回调里只做"查订阅表 + `UVPP_GO` 投递"，绝不在目录的
//      写事务里等一次网络写——否则一个慢客户端就能拖住整个目录同步。

#include <algorithm>
#include <chrono>
#include <set>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/platform/random.h>
#include <uvpp/signaling/signaling_query.h>

#include "detail/signaling_internal.h"
#include <uvpp/core/util.h>

namespace uvpp {
namespace signaling {

namespace {

std::optional<Message> AsReply(Message message) { return std::optional<Message>{std::move(message)}; }

std::optional<Message> ErrorReplyTo(Status status, const char* detail) {
  ErrorReply reply;
  reply.status = status;
  reply.detail = detail;
  return AsReply(Message{std::move(reply)});
}

std::uint32_t Clamp(std::uint32_t value, std::uint32_t low, std::uint32_t high) {
  return std::max(low, std::min(value, high));
}

NotifyEvent EventOf(CatalogChange change, const Replica& replica) {
  switch (change) {
    case CatalogChange::kAdd:
      return NotifyEvent::kAdded;
    case CatalogChange::kDel:
      return NotifyEvent::kRemoved;
    case CatalogChange::kMod:
      break;
  }
  return replica.state == ReplicaState::kCorrupt ? NotifyEvent::kCorrupt : NotifyEvent::kUpdated;
}

}  // namespace

// ---------------------------------------------------------------------------
// DefaultRanker
// ---------------------------------------------------------------------------

std::uint32_t DefaultRanker::Score(const RankInput& input) const {
  const Replica& replica = input.replica;
  const std::uint32_t preference = input.preference;
  std::int64_t score = 300'000;

  // 内网：偏好要内网时给足，不要也给一点（同机房总是更便宜）。
  if (quality_bits::Lan(replica.quality)) {
    score += (preference & query_preference::kPreferLan) != 0 ? 400'000 : 150'000;
  }

  // 同运营商：两边都报了运营商才有可比性。缺一方就是"不知道"，不是"不同"。
  const std::uint32_t mine = input.requester_operator;
  const std::uint32_t theirs = quality_bits::Operator(replica.quality);
  if (mine != 0 && theirs != 0 && mine == theirs) {
    score += (preference & query_preference::kPreferSameOperator) != 0 ? 250'000 : 60'000;
  }

  // RTT 项：默认 300ms 清零、每毫秒罚 1k；偏好低延迟时换成"更陡、更高"的一条曲线
  // （450ms 清零、每毫秒 1.5k）。不用"乘 2 再封顶"是因为封顶会把快的那一端压平——
  // 两条都撞到 300'000 时，5ms 与 20ms 就再也分不出高下，偏好等于没开。
  //
  // `rtt_us == 0` 是"没测过"，按保守值处理（调用方通常已替换成 `unknown_rtt_us`，
  // 这里再兜一次底）：把"没测过"当成"0ms 满分"是这类调度器最常见的一种自欺。
  const std::uint32_t rtt_us = input.rtt_us != 0 ? input.rtt_us : 150'000;
  const std::int64_t rtt_ms = static_cast<std::int64_t>(rtt_us / 1000);
  const bool want_low_rtt = (preference & query_preference::kPreferLowRtt) != 0;
  const std::int64_t rtt_span = want_low_rtt ? 450'000 : 300'000;
  const std::int64_t rtt_slope = want_low_rtt ? 1'500 : 1'000;
  std::int64_t rtt_term = rtt_span - rtt_ms * rtt_slope;
  if (rtt_term < 0) {
    rtt_term = 0;
  }
  score += rtt_term;

  // 计费出口：偏好里明确要避开时罚得比"随便"重得多。
  if (quality_bits::Metered(replica.quality)) {
    score -= (preference & query_preference::kAvoidMetered) != 0 ? 250'000 : 50'000;
  }

  // 忙：`state == kBusy` 是"这一块正在写"，`quality & kBusy` 是"这个节点整体吃紧"。
  // 两者各罚一次，因为它们可以同时成立。
  if (replica.state == ReplicaState::kBusy) {
    score -= 80'000;
  }
  if (quality_bits::Busy(replica.quality)) {
    score -= 80'000;
  }

  if (score < 0) {
    score = 0;
  }
  if (score > static_cast<std::int64_t>(kMaxScore)) {
    score = kMaxScore;
  }
  return static_cast<std::uint32_t>(score);
}

// ---------------------------------------------------------------------------
// MemoryTicketRegistry
// ---------------------------------------------------------------------------

Task<Result<bool>> MemoryTicketRegistry::Consume(std::string_view ticket, std::int64_t now_unix) {
  if (ticket.empty()) {
    co_return Error(UV_EINVAL);
  }
  // 语义就是"insert if absent"（`SETNX`）：第一次 `true`，之后永远 `false`。
  // 过期清理**不改变**这个判断——一条已经过期的票据本来就兑换不了（签名里带
  // `expires_unix`），把它从表里删掉再让它"复活"是没有意义的，反而多一种状态。
  auto inserted = used_.emplace(std::string(ticket), now_unix);
  co_return inserted.second;
}

std::size_t MemoryTicketRegistry::Sweep(std::int64_t now_unix, std::int64_t max_age_s) {
  std::size_t removed = 0;
  for (auto it = used_.begin(); it != used_.end();) {
    if (now_unix - it->second >= max_age_s) {
      it = used_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

// ---------------------------------------------------------------------------
// QueryService
// ---------------------------------------------------------------------------

namespace {

/// 投递一条推送。独立成自由协程，只带值（`shared_ptr` 保活），不捕获任何引用。
Task<void> DeliverNotifyTask(std::shared_ptr<QueryService> self, ClientId client, Notify notify) {
  co_await self->DeliverNotify(client, std::move(notify));
}

}  // namespace

Task<void> QueryService::DeliverNotify(ClientId client, Notify notify) {
  auto server = server_.lock();
  if (!server) {
    co_return;
  }
  auto delivered = co_await server->Deliver(client, Message{std::move(notify)}, flags::kReliable);
  if (!delivered) {
    ++stats_.notify_dropped;
    co_return;
  }
  if (*delivered == Server::Delivery::kNotOnline) {
    ++stats_.notify_dropped;
  }
}

Result<std::shared_ptr<QueryService>> QueryService::Create(Deps deps, QueryOptions options) {
  if (!deps.store) {
    return Error(UV_EINVAL);
  }
  if (options.max_offers == 0 || options.max_offers_cap == 0) {
    return Error(UV_EINVAL);
  }
  if (options.max_offers > options.max_offers_cap) {
    options.max_offers = options.max_offers_cap;
  }
  if (!deps.ranker) {
    deps.ranker = std::make_shared<DefaultRanker>();
  }
  return std::shared_ptr<QueryService>(new QueryService(std::move(deps), options));
}

QueryService::QueryService(Deps deps, QueryOptions options)
    : deps_(std::move(deps)), options_(options) {}

QueryService::~QueryService() {
  if (auto catalog = catalog_.lock()) {
    catalog->RemoveObserver(this);
  }
}

void QueryService::AttachServer(std::shared_ptr<Server> server) { server_ = std::move(server); }

void QueryService::AttachCatalog(std::shared_ptr<CatalogService> catalog) {
  catalog_ = catalog;
  if (catalog) {
    catalog->AddObserver(shared_from_this());
  }
}

std::uint64_t QueryService::NowMs() const { return MonotonicNanos() / 1'000'000ull; }

std::int64_t QueryService::NowUnix() const {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

QueryService::ClientSubs& QueryService::StateFor(const ClientId& client) {
  auto& state = subscriptions_[client];
  if (!state.bucket) {
    state.bucket = std::make_unique<TokenBucket>(options_.rate_per_second, options_.rate_burst);
  }
  return state;
}

std::size_t QueryService::SweepSubscriptions(std::uint64_t now_ms) {
  if (now_ms == 0) {
    now_ms = NowMs();
  }
  std::size_t removed = 0;
  for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
    for (auto key = it->second.keys.begin(); key != it->second.keys.end();) {
      if (key->second.expires_ms != 0 && key->second.expires_ms <= now_ms) {
        key = it->second.keys.erase(key);
        ++removed;
      } else {
        ++key;
      }
    }
    if (it->second.keys.empty()) {
      it = subscriptions_.erase(it);
    } else {
      ++it;
    }
  }
  return removed;
}

bool QueryService::AddSubscription(const ClientId& client, const std::string& file_id,
                            std::uint32_t block_id, std::uint32_t lease_s) {
  auto& state = StateFor(client);
  const Key key = MakeKey(file_id, block_id);
  auto existing = state.keys.find(key);
  if (existing == state.keys.end() && state.keys.size() >= options_.max_subscriptions) {
    return false;
  }
  const std::uint32_t lease =
      lease_s == 0 ? options_.default_subscription_lease_s
                   : std::min(lease_s, options_.max_subscription_lease_s);
  // 新订阅的 `seq` 从 0 开始：第一条推送是 1。客户端"没见过任何 seq"也是 0，
  // 所以"订阅前就收到过推送"这种错觉不可能发生。
  SubState& slot = state.keys[key];
  slot.expires_ms = lease == 0 ? 0 : NowMs() + static_cast<std::uint64_t>(lease) * 1000ull;
  return true;
}

bool QueryService::RemoveSubscription(const ClientId& client, const std::string& file_id,
                               std::uint32_t block_id) {
  auto state = subscriptions_.find(client);
  if (state == subscriptions_.end()) {
    return false;
  }
  const std::size_t erased = state->second.keys.erase(MakeKey(file_id, block_id));
  if (state->second.keys.empty()) {
    subscriptions_.erase(state);
  }
  return erased != 0;
}

std::uint64_t QueryService::Hotness(std::string_view file_id) const {
  auto found = hits_.find(std::string(file_id));
  return found == hits_.end() ? 0 : found->second;
}

std::vector<QueryService::HotEntry> QueryService::TopHot(std::size_t n) const {
  std::vector<HotEntry> all;
  all.reserve(hits_.size());
  for (const auto& entry : hits_) {
    all.push_back(HotEntry{entry.first, entry.second});
  }
  // 次数降序，同次数按 file_id 升序（结果必须可复现，否则测试和线上排障都没法对齐）。
  std::sort(all.begin(), all.end(), [](const HotEntry& lhs, const HotEntry& rhs) {
    if (lhs.hits != rhs.hits) {
      return lhs.hits > rhs.hits;
    }
    return lhs.file_id < rhs.file_id;
  });
  if (all.size() > n) {
    all.resize(n);
  }
  return all;
}

std::size_t QueryService::subscription_count(const ClientId& client) const {
  auto found = subscriptions_.find(client);
  return found == subscriptions_.end() ? 0 : found->second.keys.size();
}

Task<Result<ServiceReply>> QueryService::Handle(std::shared_ptr<Session> session,
                                               const Envelope& request) {
  if (!session || !session->ready()) {
    co_return Error(UV_EINVAL);
  }
  auto parsed = ParseMessage(request);
  if (!parsed) {
    co_return Error(parsed.error());
  }
  if (auto* query = std::get_if<Query>(&*parsed)) {
    co_return internal::AsServiceReply(co_await OnQuery(session, *query));
  }
  if (auto* subscribe = std::get_if<Subscribe>(&*parsed)) {
    co_return internal::AsServiceReply(co_await OnSubscribe(session, *subscribe));
  }
  co_return ServiceReply::Ignored();
}

Task<Result<std::optional<Message>>> QueryService::OnQuery(const std::shared_ptr<Session>& session,
                                                           const Query& query) {
  const ClientId requester = session->client_id();
  ClientSubs& state = StateFor(requester);

  if (!state.bucket->TryTake(1.0)) {
    ++stats_.rate_limited;
    co_return ErrorReplyTo(Status::kQuotaExceeded, "query: 超过查询速率（rate_per_second/rate_burst）");
  }
  if (query.file_id.empty() || query.file_id.size() > options_.max_file_id_bytes) {
    ++stats_.bad_request;
    co_return ErrorReplyTo(Status::kBadRequest, "query: file_id 为空或过长");
  }
  if ((query.preference & ~query_preference::kKnownMask) != 0) {
    // 悄悄忽略一个不认识的偏好位，调用方会以为自己"避开计费"了。
    ++stats_.bad_request;
    co_return ErrorReplyTo(Status::kBadRequest, "query: preference 含未知位");
  }
  ++stats_.queries;
  ++hits_[query.file_id];

  if (query.subscribe) {
    if (!AddSubscription(requester, query.file_id, query.block_id, query.lease_s)) {
      ++stats_.bad_request;
      co_return ErrorReplyTo(Status::kBadRequest, "query: 订阅数已达上限");
    }
  }

  auto rows = co_await deps_.store->Lookup(query.file_id, query.block_id);
  if (!rows) {
    co_return Error(rows.error());
  }

  Offers reply;
  reply.file_id = query.file_id;
  reply.block_id = query.block_id;
  reply.status = Status::kOk;

  if (!rows->empty()) {
    known_files_.insert(query.file_id);
  }

  // 候选过滤：自己不给自己报价（拉自己这一块没有意义），坏块不报价（它一定失败，
  // 报价等于把失败推迟到下一跳）。
  std::vector<const ReplicaRecord*> candidates;
  bool any_busy = false;
  bool any_healthy = false;
  for (const ReplicaRecord& record : *rows) {
    if (record.owner == requester) {
      continue;
    }
    if (record.replica.state == ReplicaState::kCorrupt) {
      continue;
    }
    candidates.push_back(&record);
    if (record.replica.state == ReplicaState::kBusy) {
      any_busy = true;
    } else {
      any_healthy = true;
    }
  }

  if (candidates.empty()) {
    if (rows->empty() && known_files_.count(query.file_id) == 0) {
      reply.status = Status::kResourceNotFound;
      ++stats_.resource_not_found;
    } else {
      // 有行但没有可用候选：要么全坏了、要么唯一的副本就是请求方自己。
      // 对客户端来说两者的动作一样（回源），但统计上必须分开记。
      reply.status = Status::kNoReplica;
      ++stats_.no_replica;
    }
    co_return AsReply(Message{std::move(reply)});
  }
  if (!any_healthy && any_busy) {
    // 全在忙：仍然把列表给出去（调用方可以等、也可以试），但状态码说清"再等等更划算"。
    reply.status = Status::kSyncing;
    ++stats_.syncing;
  }

  // 打分。RTT 与在线状态按候选各查一次；`RoutingStore` 的实现是内存/Redis，
  // 一次查询最多 `max_offers_cap` 次查表，可以接受（真要更快就批量接口）。
  struct Scored {
    const ReplicaRecord* record = nullptr;
    bool online = true;
    std::uint32_t rtt_us = 0;
    std::uint32_t score = 0;
  };
  std::vector<Scored> scored;
  scored.reserve(candidates.size());
  for (const ReplicaRecord* record : candidates) {
    Scored item;
    item.record = record;
    item.rtt_us = deps_.rtt_to ? deps_.rtt_to(record->owner) : 0;
    if (deps_.routing) {
      auto route = co_await deps_.routing->Lookup(record->owner);
      item.online = static_cast<bool>(route);
    }
    RankInput input;
    input.replica = record->replica;
    input.online = item.online;
    input.rtt_us = item.rtt_us;
    input.requester_operator = query.operator_id;
    input.preference = query.preference;
    item.score = deps_.ranker ? deps_.ranker->Score(input) : 0;
    if (item.rtt_us == 0) {
      item.rtt_us = options_.unknown_rtt_us;
    }
    scored.push_back(item);
  }

  // 排序：分数降序，同分按 `ClientId` 升序。同分时的顺序必须确定，否则同一份目录
  // 在不同进程里会给出不同顺序，压测与灰度对不上账。
  std::sort(scored.begin(), scored.end(), [](const Scored& lhs, const Scored& rhs) {
    if (lhs.score != rhs.score) {
      return lhs.score > rhs.score;
    }
    return lhs.record->owner < rhs.record->owner;
  });

  reply.total = static_cast<std::uint32_t>(scored.size());
  const std::uint32_t want =
      Clamp(query.max_offers == 0 ? options_.max_offers : query.max_offers, 1, options_.max_offers_cap);
  if (scored.size() > want) {
    scored.resize(want);
  }

  // 票据：整条查询共用一个 `p2p_session_id`（客户端没给就生成），这样对方收到的
  // 多张票据属于同一次拉取任务，协商层可以按任务而不是按块去管状态。
  std::string session_id = query.p2p_session_id;
  if (session_id.empty()) {
    if (RandomHex(&session_id, 8) != 0) {
      co_return Error(UV_EIO);
    }
  }
  reply.p2p_session_id = session_id;

  for (const Scored& item : scored) {
    Offer offer;
    offer.peer = item.record->owner;
    offer.score = item.score;
    offer.rtt_us = item.rtt_us;
    offer.lan = quality_bits::Lan(item.record->replica.quality);
    offer.online = item.online;
    offer.quality = item.record->replica.quality;
    offer.state = static_cast<std::uint32_t>(item.record->replica.state);
    offer.p2p_session_id = session_id;
    if (deps_.tickets) {
      TicketClaims claims;
      claims.p2p_session_id = session_id;
      claims.issuer = requester;
      claims.peer = item.record->owner;
      claims.file_id = query.file_id;
      claims.block_id = query.block_id;
      claims.expires_unix = NowUnix() + static_cast<std::int64_t>(options_.ticket_ttl_s);
      auto signed_ticket = deps_.tickets->Sign(claims, NowUnix());
      if (!signed_ticket) {
        // 有签名器却签不出来，是部署错误：给一批没有票据的报价，客户端会在下一跳
        // 全部失败，而且失败原因显示在别人那一侧。宁可在这里明确失败。
        ++stats_.ticket_errors;
        co_return ErrorReplyTo(Status::kUnsupported, "query: 票据签名失败");
      }
      offer.ticket = *signed_ticket;
      ++stats_.tickets_issued;
    }
    reply.offers.push_back(std::move(offer));
  }
  stats_.offers_returned += reply.offers.size();
  co_return AsReply(Message{std::move(reply)});
}

Task<Result<std::optional<Message>>> QueryService::OnSubscribe(const std::shared_ptr<Session>& session,
                                                               const Subscribe& subscribe) {
  const ClientId requester = session->client_id();
  ClientSubs& state = StateFor(requester);

  // 订阅也吃查询配额：一次订阅风暴和一次查询风暴对服务端的代价是一样的。
  if (!state.bucket->TryTake(1.0 + static_cast<double>(subscribe.ops.size()) / 8.0)) {
    ++stats_.rate_limited;
    co_return ErrorReplyTo(Status::kQuotaExceeded, "subscribe: 超过速率（rate_per_second/rate_burst）");
  }
  if (subscribe.ops.empty()) {
    ++stats_.bad_request;
    co_return ErrorReplyTo(Status::kBadRequest, "subscribe: ops 为空");
  }
  if (subscribe.ops.size() > options_.max_ops) {
    ++stats_.bad_request;
    co_return ErrorReplyTo(Status::kBadRequest, "subscribe: ops 超过 max_ops");
  }
  for (const SubscribeOp& op : subscribe.ops) {
    if (op.file_id.empty() || op.file_id.size() > options_.max_file_id_bytes) {
      ++stats_.bad_request;
      co_return ErrorReplyTo(Status::kBadRequest, "subscribe: file_id 为空或过长");
    }
    if (op.action != SubscribeAction::kAdd && op.action != SubscribeAction::kRemove) {
      ++stats_.bad_request;
      co_return ErrorReplyTo(Status::kBadRequest, "subscribe: 未知 action");
    }
  }

  // 全部校验通过之后才动状态：一条 `subscribe` 里混着一好一坏时不能"好的那条先生效"。
  const std::uint32_t lease =
      subscribe.lease_s == 0 ? options_.default_subscription_lease_s
                             : std::min(subscribe.lease_s, options_.max_subscription_lease_s);
  std::uint32_t cap_hit = 0;
  for (const SubscribeOp& op : subscribe.ops) {
    if (op.action == SubscribeAction::kAdd) {
      if (!AddSubscription(requester, op.file_id, op.block_id, lease)) {
        ++cap_hit;
      }
    } else {
      RemoveSubscription(requester, op.file_id, op.block_id);
    }
  }
  ++stats_.subscribes;
  stats_.subscribe_ops += subscribe.ops.size();

  if (cap_hit != 0) {
    ++stats_.bad_request;
    co_return ErrorReplyTo(Status::kQuotaExceeded, "subscribe: 订阅数已达上限（max_subscriptions）");
  }

  SubscribeOk ok;
  ok.active = static_cast<std::uint32_t>(state.keys.size());
  ok.lease_s = lease;
  co_return AsReply(Message{std::move(ok)});
}

void QueryService::OnReplicaChanged(const ReplicaEvent& event) {
  if (subscriptions_.empty()) {
    return;
  }
  const Key key = MakeKey(event.replica.file_id, event.replica.block_id);
  const NotifyEvent notify_event = EventOf(event.change, event.replica);
  const bool gone = notify_event == NotifyEvent::kRemoved;
  const std::string& file_id = event.replica.file_id;
  const std::uint32_t block_id = event.replica.block_id;
  const std::uint64_t now = NowMs();

  for (auto it = subscriptions_.begin(); it != subscriptions_.end(); ++it) {
    auto slot = it->second.keys.find(key);
    if (slot == it->second.keys.end()) {
      continue;
    }
    if (slot->second.expires_ms != 0 && slot->second.expires_ms <= now) {
      // 过期订阅不再推送（客户端不续 = 不要了），顺手清掉。
      it->second.keys.erase(slot);
      continue;
    }
    Notify notify;
    notify.file_id = file_id;
    notify.block_id = block_id;
    notify.event = notify_event;
    notify.owner = event.owner;
    notify.state = static_cast<std::uint32_t>(event.replica.state);
    notify.seq = ++slot->second.seq;
    ++stats_.notifies;
    PostNotify(it->first, notify);
  }
  // 顺带清掉已经空了的条目（上面的 erase 可能留下空表）。
  for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
    if (it->second.keys.empty()) {
      it = subscriptions_.erase(it);
    } else {
      ++it;
    }
  }
  (void)gone;
}

void QueryService::PostNotify(const ClientId& client, const Notify& notify) {
  auto server = server_.lock();
  if (!server || !server->loop()) {
    ++stats_.notify_dropped;
    return;
  }
  UVPP_GO(server->loop(), DeliverNotifyTask(shared_from_this(), client, notify));
}

// ---------------------------------------------------------------------------
// QueryClient
// ---------------------------------------------------------------------------

Result<std::shared_ptr<QueryClient>> QueryClient::Create(std::shared_ptr<signaling::Client> client,
                                                         QueryClientOptions options) {
  if (!client) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<QueryClient>(new QueryClient(std::move(client), options));
}

QueryClient::QueryClient(std::shared_ptr<signaling::Client> client, QueryClientOptions options)
    : client_(std::move(client)), options_(options) {}

Task<Result<Message>> QueryClient::Request(const Message& message, CancelToken token) {
  co_return co_await client_->Request(message, std::move(token));
}

Task<Result<Offers>> QueryClient::Query(std::string_view file_id, std::uint32_t block_id,
                                        CancelToken token) {
  signaling::Query query;
  query.file_id = std::string(file_id);
  query.block_id = block_id;
  co_return co_await Query(std::move(query), std::move(token));
}

Task<Result<Offers>> QueryClient::Query(signaling::Query query, CancelToken token) {
  if (query.file_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (query.preference == 0) {
    query.preference = options_.preference;
  }
  if (query.max_offers == 0) {
    query.max_offers = options_.max_offers;
  }
  if (query.operator_id == 0) {
    query.operator_id = options_.operator_id;
  }
  auto reply = co_await client_->Request(Message{std::move(query)}, std::move(token));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (auto* offers = std::get_if<Offers>(&*reply)) {
    co_return *offers;
  }
  if (auto* error = std::get_if<ErrorReply>(&*reply)) {
    // 业务错误（限流、参数不对）是**成功的交互**：包成 `Offers` 返回，让调用方
    // 按 `status` 分支，而不是把两种情况都当成"链路出了问题"。
    Offers offers;
    offers.status = error->status;
    co_return offers;
  }
  co_return Error(UV_EPROTO);
}

Task<Result<SubscribeOk>> QueryClient::Subscribe(std::string_view file_id, std::uint32_t block_id,
                                                 std::uint32_t lease_s, CancelToken token) {
  signaling::Subscribe subscribe;
  subscribe.lease_s = lease_s;
  subscribe.ops.push_back(SubscribeOp{std::string(file_id), block_id, SubscribeAction::kAdd});
  auto reply = co_await client_->Request(Message{std::move(subscribe)}, std::move(token));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (auto* ok = std::get_if<SubscribeOk>(&*reply)) {
    co_return *ok;
  }
  if (auto* error = std::get_if<ErrorReply>(&*reply)) {
    co_return Error(error->status == Status::kQuotaExceeded ? UV_ENOSPC : UV_EINVAL);
  }
  co_return Error(UV_EPROTO);
}

Task<Result<SubscribeOk>> QueryClient::Unsubscribe(std::string_view file_id, std::uint32_t block_id,
                                                   CancelToken token) {
  signaling::Subscribe subscribe;
  subscribe.ops.push_back(SubscribeOp{std::string(file_id), block_id, SubscribeAction::kRemove});
  auto reply = co_await client_->Request(Message{std::move(subscribe)}, std::move(token));
  if (!reply) {
    co_return Error(reply.error());
  }
  if (auto* ok = std::get_if<SubscribeOk>(&*reply)) {
    co_return *ok;
  }
  if (std::get_if<ErrorReply>(&*reply) != nullptr) {
    co_return Error(UV_EINVAL);
  }
  co_return Error(UV_EPROTO);
}

// ---------------------------------------------------------------------------
// NotifyFilter
// ---------------------------------------------------------------------------

bool NotifyFilter::Accept(const Notify& notify) {
  const std::pair<std::string, std::uint32_t> key{notify.file_id, notify.block_id};
  auto found = last_.find(key);
  if (found != last_.end() && static_cast<std::int32_t>(notify.seq - found->second) <= 0) {
    return false;
  }
  last_[key] = notify.seq;
  return true;
}

std::uint32_t NotifyFilter::LastSeq(std::string_view file_id, std::uint32_t block_id) const {
  auto found = last_.find(std::pair<std::string, std::uint32_t>{std::string(file_id), block_id});
  return found == last_.end() ? 0 : found->second;
}

}  // namespace signaling
}  // namespace uvpp
