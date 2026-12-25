// uvpp - signaling::QueryService / QueryClient: 资源查询、一次性票据、订阅推送.
//
// 需求（《netuv 分布式信令 & PCDN-P2P 信令服务》§5）要的是五件事：
//
//   1. 按 `(file_id, block_id)` 问"我能从谁那儿拉"，带调度偏好；
//   2. 每条候选带**一次性票据**，让对方能校验"你确实被允许拉我这一块"；
//   3. 结果码区分"资源不存在 / 没有副本 / 都在忙 / 正常"；
//   4. 订阅这一块，副本新增/下线/损坏时服务端**推**，客户端不轮询；
//   5. 资源热度统计与查询限流。
//
// 这些事里，只有第 2 和第 4 件需要设计上的取舍：
//
//   **票据一次性不是靠"记得发过什么"，而是靠"记住用过什么"。** 签发是无状态的
//   （HMAC），所以"签发过哪些"根本无法枚举——能枚举的只有"哪些被兑换过"。
//   于是 `TicketRegistry` 记录**已兑换**的票据字符串，`Consume` 第二次返回 false。
//   这也意味着票据的有效期必须由签名自己带（`TicketClaims::expires_unix`），
//   注册表只按同一个时间轴回收内存。
//
//   **推送必须由目录触发，不能由查询触发。** 查询是"我现在要"的主动行为，副本下线
//   却往往发生在两个查询之间（租期到期、节点崩掉）。所以 `QueryService` 实现了
//   `CatalogObserver`，挂在 `CatalogService` 上——目录是唯一知道"谁有哪一块"的地方，
//   它变一次就推一次，查询路径不参与。
//
// 分工：**库决定协议与状态机，部署决定策略**。打分的权重、票据的 TTL、订阅的上限、
// 限流的速率都是选项；"偏好位怎么解释"与"票据怎么签"是接口（`Ranker` / `TicketSigner`）。

#ifndef UVPP_SIGNALING_QUERY_H
#define UVPP_SIGNALING_QUERY_H

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/resilience/rate_limit.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_catalog.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 打分
// ---------------------------------------------------------------------------

/// 打分器看到的全部输入。**故意不含时间**：同一组候选在同一份输入下必须得出同一个
/// 顺序，否则"为什么这次给我派了远端的节点"这件事永远说不清。
struct UVPP_API RankInput {
  /// 候选副本（`quality` 是业务标签位，`quality_bits::` 是参考约定）。
  Replica replica;
  /// 这个 owner 当前是否在线（`RoutingStore` 说的；没配路由表时一律 true）。
  bool online = true;
  /// 到它的预估 RTT（微秒）。`0` = 没观测过。
  std::uint32_t rtt_us = 0;
  /// 请求方自称的运营商 id（0 = 未知）。
  std::uint32_t requester_operator = 0;
  /// 请求方的偏好位（`query_preference::`）。
  std::uint32_t preference = 0;
};

/// 候选打分。纯函数：不许 I/O、不许读时钟、不许有内部可变状态。
///
/// 为什么做成接口而不是"库里写死一套权重"：权重是**成本模型**，它随部署变
/// （自建机房 vs 多运营商、流量贵不贵、内网带宽多大）。库给一个能跑的默认实现，
/// 业务用同样的输入换自己的权重，不需要改协议、不需要 fork。
class UVPP_API Ranker {
 public:
  virtual ~Ranker() = default;
  /// `0..1'000'000`，越大越优先。返回值只用于排序，不参与任何校验。
  virtual std::uint32_t Score(const RankInput& input) const = 0;
};

/// 参考打分器：把偏好位翻译成加分/减分，全部是整数运算，结果可复现。
///
///     score = 300'000                                   // 基线
///           + (内网 ? 偏好要内网 ? 400'000 : 150'000 : 0)
///           + (同运营商 ? 偏好要同运营商 ? 250'000 : 60'000 : 0)
///           + clamp(0, span, span - rtt_ms * slope)      // 默认 span=300k、slope=1k
///             （偏好 `kPreferLowRtt` 时换成 span=450k、slope=1.5k 的**另一条曲线**，
///               不是"乘系数再封顶"——封顶会把 5ms 与 20ms 压成同一个分，偏好等于没开）
///           - (计费出口 ? 偏好要避开 ? 250'000 : 50'000 : 0)
///           - (ReplicaState::kBusy 或 quality 自报忙 ? 80'000 : 0)
///           ，最后钳到 [0, 1'000'000]
///
/// 未知 RTT（`rtt_us == 0`）按 `QueryOptions::unknown_rtt_us` 处理，**不当作 0 延迟**：
/// 把"没测过"当成"最快"是这类调度器最常见的一种自欺。
class UVPP_API DefaultRanker final : public Ranker {
 public:
  std::uint32_t Score(const RankInput& input) const override;

  static constexpr std::uint32_t kMaxScore = 1'000'000;
};

// ---------------------------------------------------------------------------
// 一次性票据
// ---------------------------------------------------------------------------

/// 已兑换票据的记账口。"一次性"这件事只能在这里成立。
///
/// 契约：`Consume` 第一次见这张票返回 `true`，之后（在票据自己的有效期内）永远 `false`。
/// 过期之后允许返回 `true` 也行——票据本身已经失效，签名校验会先拦住它。
class UVPP_API TicketRegistry {
 public:
  virtual ~TicketRegistry() = default;
  virtual Task<Result<bool>> Consume(std::string_view ticket, std::int64_t now_unix) = 0;
};

/// 内存实现：单机与测试用，不是线程安全的（一个 loop 一个实例）。
///
/// 生产实现应当是 Redis 的 `SETNX ticket EX ttl`——它天然就是"第一次返回 1"。
class UVPP_API MemoryTicketRegistry final : public TicketRegistry {
 public:
  Task<Result<bool>> Consume(std::string_view ticket, std::int64_t now_unix) override;

  std::size_t size() const noexcept { return used_.size(); }
  /// 回收"很久没用过"的记录（只是省内存：同一条票据串不会第二次签发，因为签名里
  /// 带了过期时间）。返回清掉的条数。
  std::size_t Sweep(std::int64_t now_unix, std::int64_t max_age_s = 3600);

 private:
  /// ticket -> 第一次兑换的时间（UNIX 秒）。只存**用过**的，不存发出去的。
  std::map<std::string, std::int64_t> used_;
};

// ---------------------------------------------------------------------------
// 服务端：QueryService
// ---------------------------------------------------------------------------

struct UVPP_API QueryOptions {
  /// 客户端没指定 `max_offers` 时给几条。
  std::uint32_t max_offers = 8;
  /// 上限。客户端要 10 万条也不会给：报价是**带宽**（每条含一张票据），
  /// 一次查询就能把一帧撑爆。
  std::uint32_t max_offers_cap = 32;
  /// 票据有效期（秒）。短是特性：票据是"现在就能连"的授权，不该能囤。
  std::uint32_t ticket_ttl_s = 120;
  /// 订阅的默认/最大租期（秒）。订阅到期后服务端不再推送——客户端不续就等于退订，
  /// 这也顺便解决了"客户端崩了订阅永远在"的问题。
  std::uint32_t default_subscription_lease_s = 300;
  std::uint32_t max_subscription_lease_s = 3600;
  /// 每个客户端的订阅条数上限（防"订阅整个目录"）。
  std::size_t max_subscriptions = 256;
  /// 一条 `subscribe` 里的操作上限。
  std::size_t max_ops = 64;
  std::uint32_t max_file_id_bytes = 512;
  /// 每客户端查询速率（令牌桶）：高频查询会被 `kQuotaExceeded` 挡住。
  double rate_per_second = 20.0;
  double rate_burst = 40.0;
  /// 没有 RTT 观测时给打分器的保守值（微秒）。
  std::uint32_t unknown_rtt_us = 150'000;
};

struct UVPP_API QueryStats {
  std::uint64_t queries = 0;
  std::uint64_t offers_returned = 0;
  std::uint64_t resource_not_found = 0;
  std::uint64_t no_replica = 0;
  std::uint64_t syncing = 0;
  std::uint64_t bad_request = 0;
  std::uint64_t rate_limited = 0;
  std::uint64_t subscribes = 0;
  std::uint64_t subscribe_ops = 0;
  std::uint64_t notifies = 0;
  /// 推送没能投递（连接已断且离线队列也满了）。
  std::uint64_t notify_dropped = 0;
  std::uint64_t tickets_issued = 0;
  std::uint64_t ticket_errors = 0;
};

/// 查询/订阅业务线。挂到 `ServerDependencies::service`（和 `CatalogService` 一起
/// 用 `ServiceChain` 串起来）即可。
class UVPP_API QueryService final : public Service,
                                    public CatalogObserver,
                                    public std::enable_shared_from_this<QueryService> {
 public:
  struct Deps {
    /// 必填：目录是"谁有这一块"的唯一来源。
    std::shared_ptr<CatalogStore> store;
    /// 空 = `DefaultRanker`。
    std::shared_ptr<Ranker> ranker;
    /// 空 = 报价不带票据（协商层会因此拒绝，只适合内部测试）。
    std::shared_ptr<TicketSigner> tickets;
    /// 空 = 一律视为在线。
    std::shared_ptr<RoutingStore> routing;
    /// 到某个客户端的 RTT 估计（微秒）。空 = `unknown_rtt_us`。
    /// 生产里通常是"最近一次心跳算出的 RTT"或探测结果。
    std::function<std::uint32_t(const ClientId&)> rtt_to;
  };

  static Result<std::shared_ptr<QueryService>> Create(Deps deps, QueryOptions options = {});

  /// 推送要用 `Server::Deliver`，所以要知道 Server。**持有 weak_ptr**：
  /// Server 持有 Service（通过 `ServerDependencies`），Service 再强引用 Server 就是环。
  /// 没调过它也能工作——只是没有推送（`stats().notify_dropped` 不会涨，因为压根没发）。
  void AttachServer(std::shared_ptr<Server> server);

  /// 挂到目录上（等价于 `catalog->AddObserver(query)`，但**能自动摘**）。
  ///
  /// 直接 `catalog->AddObserver(q)` 也可以，只是 `q` 析构时必须自己 `RemoveObserver`：
  /// 目录的回调是同步的，漏摘一次就是下次变更加载到一个已析构的对象。
  /// 走这里就没有这个隐患——析构时自己摘。
  void AttachCatalog(std::shared_ptr<CatalogService> catalog);

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  /// 目录变更 → 推给订阅者。同步回调，内部只做"查表 + `UVPP_GO` 投递"。
  void OnReplicaChanged(const ReplicaEvent& event) override;

  /// `PostNotify` 在 loop 上 `UVPP_GO` 的就是它。公开只是因为协程入口需要一个
  /// 可命名的成员；业务不需要直接调用。
  Task<void> DeliverNotify(ClientId client, Notify notify);

  /// 资源热度（被查询次数）。
  std::uint64_t Hotness(std::string_view file_id) const;
  struct HotEntry {
    std::string file_id;
    std::uint64_t hits = 0;
  };
  std::vector<HotEntry> TopHot(std::size_t n) const;

  std::size_t subscription_count(const ClientId& client) const;
  std::size_t subscriber_count() const noexcept { return subscriptions_.size(); }
  /// 清掉过期的订阅（惰性：查询与推送时也会清）。
  std::size_t SweepSubscriptions(std::uint64_t now_ms);

  const QueryOptions& options() const noexcept { return options_; }
  QueryStats stats() const { return stats_; }

  ~QueryService() override;

 private:
  using Key = std::pair<std::string, std::uint32_t>;
  struct SubState {
    std::uint64_t expires_ms = 0;
    std::uint32_t seq = 0;
  };
  struct ClientSubs {
    std::map<Key, SubState> keys;
    std::unique_ptr<TokenBucket> bucket;
  };

  QueryService(Deps deps, QueryOptions options);

  static Key MakeKey(std::string_view file_id, std::uint32_t block_id) {
    return Key{std::string(file_id), block_id};
  }

  ClientSubs& StateFor(const ClientId& client);
  std::uint64_t NowMs() const;
  std::int64_t NowUnix() const;

  bool AddSubscription(const ClientId& client, const std::string& file_id, std::uint32_t block_id,
                       std::uint32_t lease_s);
  bool RemoveSubscription(const ClientId& client, const std::string& file_id, std::uint32_t block_id);

  Task<Result<std::optional<Message>>> OnQuery(const std::shared_ptr<Session>& session,
                                               const Query& query);
  Task<Result<std::optional<Message>>> OnSubscribe(const std::shared_ptr<Session>& session,
                                                   const Subscribe& subscribe);

  /// 投递一条 `notify`（`UVPP_GO` 出去，绝不阻塞目录写入）。
  void PostNotify(const ClientId& client, const Notify& notify);

  Deps deps_;
  QueryOptions options_;
  /// 客户端 → 订阅集合。`seq` 每个块独立递增（客户端按 `(块, seq)` 去重）。
  std::map<ClientId, ClientSubs> subscriptions_;
  /// 资源热度：`file_id` → 被查询次数。只统计查询，不统计推送。
  std::map<std::string, std::uint64_t> hits_;
  /// 本进程见过的 `file_id`（"资源不存在"与"副本全没了"的区别只在这张表里）。
  std::set<std::string> known_files_;
  std::weak_ptr<Server> server_;
  std::weak_ptr<CatalogService> catalog_;
  QueryStats stats_;
};

// ---------------------------------------------------------------------------
// 客户端：QueryClient
// ---------------------------------------------------------------------------

struct UVPP_API QueryClientOptions {
  std::uint32_t max_offers = 0;
  std::uint32_t preference = 0;
  std::uint32_t operator_id = 0;
  std::chrono::milliseconds timeout{10'000};
};

/// 查询/订阅的客户端封装：只做"发请求、解应答"，不做推送分发。
///
/// 推送走 `Client::Receive()`（和 `policy`/重连补发共用一条收件箱），用
/// `NotifyFilter` 去重。**刻意不让 `QueryClient` 自己去抢 `Receive()`**：一个
/// `Client` 只有一个收件箱，谁先读走就归谁，库不能替业务决定"这条 push 该给谁"。
class UVPP_API QueryClient final : public std::enable_shared_from_this<QueryClient> {
 public:
  static Result<std::shared_ptr<QueryClient>> Create(std::shared_ptr<signaling::Client> client,
                                                     QueryClientOptions options = {});

  /// 查一块。`UV_ETIMEDOUT` = 服务端没答；业务错误在 `Offers::status` 里，不是 `Result` 的错误。
  Task<Result<Offers>> Query(std::string_view file_id, std::uint32_t block_id,
                             CancelToken token = {});
  Task<Result<Offers>> Query(signaling::Query request, CancelToken token = {});

  /// 订阅（幂等：重复订阅不涨条数）。
  Task<Result<SubscribeOk>> Subscribe(std::string_view file_id, std::uint32_t block_id,
                                      std::uint32_t lease_s = 0, CancelToken token = {});
  Task<Result<SubscribeOk>> Unsubscribe(std::string_view file_id, std::uint32_t block_id,
                                        CancelToken token = {});

  const QueryClientOptions& options() const noexcept { return options_; }
  void SetPreference(std::uint32_t preference) noexcept { options_.preference = preference; }

 private:
  QueryClient(std::shared_ptr<signaling::Client> client, QueryClientOptions options);
  Task<Result<Message>> Request(const Message& message, CancelToken token);

  std::shared_ptr<signaling::Client> client_;
  QueryClientOptions options_;
};

/// 推送去重：同一个块只看 `seq` 更大的那条。
///
/// 断线重连后重复推送是**必然**的（离线队列补发 + 服务端不知道你收到了哪一条），
/// 所以去重必须在客户端做，且必须按"块 + 序号"而不是"整条消息去重"——两块内容
/// 完全可能一模一样（同一份文件的不同块副本变化）。
class UVPP_API NotifyFilter {
 public:
  /// `true` = 这条是新的，应该处理；`false` = 旧的/重复的，丢掉。
  bool Accept(const Notify& notify);
  std::uint32_t LastSeq(std::string_view file_id, std::uint32_t block_id) const;
  std::size_t size() const noexcept { return last_.size(); }
  void Clear() { last_.clear(); }

 private:
  std::map<std::pair<std::string, std::uint32_t>, std::uint32_t> last_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_QUERY_H
