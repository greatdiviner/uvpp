// uvpp - signaling::CatalogService / CatalogClient: 资源目录同步.
//
// 需求（《netuv 分布式信令 & PCDN-P2P 信令服务》§4）要的是三件事：
//
//   1. 客户端把自己"有哪些块"告诉服务端，服务端维护全局副本表供调度查询；
//   2. 断线重连后不要重发整个世界——只发"上次确认之后的变更"，对不上再来全量；
//   3. 副本有租期：客户端崩了、盘坏了、人走了，过期后这块就不该再被调度。
//
// 这三件事的形状是固定的（位点、重放窗口、全量重置、租期、限流），所以协议与状态机
// 进库（本文件 + `signaling.h` 里的 `catalog_delta`/`catalog_snapshot`/`catalog_status`）；
// "副本表存在哪、租期给多少、多少算风暴"是部署决定，所以它们是选项与接口。
//
// 两个角色：
//
//   ・`CatalogService`：服务端一条业务线，实现 `signaling::Service`，挂进
//     `ServerDependencies::service`。它管位点、重放窗口、去重、限流、租期，把"谁的哪一块"
//     落到 `CatalogStore`（默认内存实现，生产用 Redis/MySQL）。
//   ・`CatalogClient`：客户端的本地镜像 + 位点。`Set`/`Erase`/`Touch` 只改本地并记一条待发
//     变更，`Flush`/`FlushAll` 把它们打成 `catalog_delta` 发出去并推进位点；服务端说
//     "位点对不上"时它自动改发 `catalog_snapshot` 再继续。
//
// 一条重要的分工：**库不算块哈希、不知道块大小、不解释 `quality` 位**。`file_id` 是
// 规范化过的 URL 字符串、`block_id` 是块索引，这两件事在 `signaling.h` 里已经定死；
// 这里只负责把"我有什么"可靠地同步过去。

#ifndef UVPP_SIGNALING_CATALOG_H
#define UVPP_SIGNALING_CATALOG_H

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/resilience/rate_limit.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 服务端副本表
// ---------------------------------------------------------------------------

/// 表里的一行：谁的、哪一块、什么时候到期。
///
/// `expires_ms` 用**单调毫秒**（`uvpp::MonotonicNanos()/1e6`），不是墙上时钟：
/// 系统时间被 NTP 拨一下不应该让整个集群的副本同时过期或永不过期。
struct UVPP_API ReplicaRecord {
  ClientId owner;
  Replica replica;
  /// 0 = 不过期（客户端声明 `lease_s == 0`）。不推荐，但允许。
  std::uint64_t expires_ms = 0;

  bool expired(std::uint64_t now_ms) const noexcept {
    return expires_ms != 0 && expires_ms <= now_ms;
  }
};

/// 全局副本表。契约很小：写一条、删一条、按 owner 清空、按块查、清过期。
///
/// 为什么 `Lookup` 收 `(file_id, block_id)` 而不是 `ClientId`：查询的方向是
/// "谁有这一块"（3.30 的 `query`），不是"这个人有什么"。反向列举（某人全部副本）由
/// `EraseOwner` 就够了——那是下线清理，不需要读回来。
///
/// 实现约定：
///  ・`Lookup` **必须自己过滤过期项**（惰性过期）：`EraseExpired` 是回收内存用的，
///    不能成为"过期副本不再被调度"的前提，否则清扫一停就把死副本派给客户端。
///  ・`Upsert` 按 `(owner, file_id, block_id)` 覆盖。
class UVPP_API CatalogStore {
 public:
  virtual ~CatalogStore() = default;

  virtual Task<Result<void>> Upsert(const ReplicaRecord& record) = 0;
  virtual Task<Result<void>> Erase(const ClientId& owner, std::string_view file_id,
                                   std::uint32_t block_id) = 0;
  /// 清空某个 owner 的全部行，返回**被删掉的行**（下线清理与全量替换都走它）。
  ///
  /// 返回记录而不是条数，是因为"删了什么"必须能被观察到：订阅者要知道某一块下线了，
  /// 而只有存储知道刚才删的是哪几行。返回一个 `size_t` 会让上层的 `notify` 只能靠猜
  /// （或者再查一次库、拿到一个已经空了的答案）。
  virtual Task<Result<std::vector<ReplicaRecord>>> EraseOwner(const ClientId& owner) = 0;
  /// 物理删除已过期行，返回被删掉的行（理由同上：租期到期也要能推给订阅者）。
  virtual Task<Result<std::vector<ReplicaRecord>>> EraseExpired(std::uint64_t now_ms) = 0;
  virtual Task<Result<std::vector<ReplicaRecord>>> Lookup(std::string_view file_id,
                                                          std::uint32_t block_id) = 0;
  virtual Task<Result<std::size_t>> CountOwner(const ClientId& owner) = 0;
  virtual Task<Result<std::size_t>> Count() = 0;
};

/// 内存实现：单机与测试用，不是线程安全的（一个 loop 一个实例）。
class UVPP_API MemoryCatalogStore final : public CatalogStore {
 public:
  Task<Result<void>> Upsert(const ReplicaRecord& record) override;
  Task<Result<void>> Erase(const ClientId& owner, std::string_view file_id,
                           std::uint32_t block_id) override;
  Task<Result<std::vector<ReplicaRecord>>> EraseOwner(const ClientId& owner) override;
  Task<Result<std::vector<ReplicaRecord>>> EraseExpired(std::uint64_t now_ms) override;
  Task<Result<std::vector<ReplicaRecord>>> Lookup(std::string_view file_id,
                                                  std::uint32_t block_id) override;
  Task<Result<std::size_t>> CountOwner(const ClientId& owner) override;
  Task<Result<std::size_t>> Count() override;

  /// 不做过期过滤的原始行数（测试与观测用）。
  std::size_t raw_size() const noexcept { return rows_.size(); }

  /// 换时间源。`Lookup` 的惰性过期要跟服务端用同一个时钟，否则测试里注入的假时钟
  /// 和存储里的真时钟会把"过期"这件事解释成两种结果。`CatalogService::Create`
  /// 会自动把 `CatalogOptions::now_ms` 灌进内存实现。
  void SetClock(std::function<std::uint64_t()> now_ms) { now_ms_ = std::move(now_ms); }
  std::uint64_t NowMs() const;

 private:
  using Key = std::tuple<ClientId, std::string, std::uint32_t>;
  std::map<Key, ReplicaRecord> rows_;
  std::function<std::uint64_t()> now_ms_;
};

// ---------------------------------------------------------------------------
// 变更观察者：目录变了，谁想被通知
// ---------------------------------------------------------------------------
//
// 目录是"谁有哪一块"的唯一事实来源，所以"副本新增/下线/损坏"这件事也只有它知道。
// 订阅推送（3.32 的 `notify`）如果自己去查库比较前后两次查询的差集，就永远慢一拍
// （或者干脆靠轮询），所以这里给一个同步观察口。
//
// 三条契约：
//  * **在 loop 线程、在写入成功之后同步调用。** 观察者不许阻塞、不许长循环；
//    要发消息就 `UVPP_GO` 出去（`QueryService` 就是这么做的）。
//  * **一次真实变更加一次调用。** `kMod` 即使字段完全相同也会被调用一次——库不做
//    "值比较去重"，因为"同值不算变更"是业务判断（续租就是同值但必须算活跃）。
//  * **过期/下线清理也会触发**（`change == kDel` 且 `expired == true`）：那是"副本
//    下线"最主要的形式，比客户端主动 `kDel` 常见得多。
struct UVPP_API ReplicaEvent {
  CatalogChange change = CatalogChange::kAdd;
  ClientId owner;
  Replica replica;
  /// 由租期到期或 owner 下线产生（不是客户端发来的 `kDel`）。
  bool expired = false;
};

class UVPP_API CatalogObserver {
 public:
  virtual ~CatalogObserver() = default;
  virtual void OnReplicaChanged(const ReplicaEvent& event) = 0;
};

// ---------------------------------------------------------------------------
// 服务端：CatalogService
// ---------------------------------------------------------------------------

struct UVPP_API CatalogOptions {
  /// 目录纪元。块大小一变就换这个值：老客户端带着旧纪元发增量会被要求重新全量，
  /// 否则它的 `block_id` 与新的块大小对不上，目录里就会出现"第 3 块是 8 MiB 还是 4 MiB"
  /// 这种无法解释的行。`0` = 不校验（只建议在纯测试里用）。
  std::uint32_t epoch = 1;
  /// 重放窗口：记住最近多少个已应用的 seq。窗口越宽，"断线重发被当成重复"的容忍越久。
  std::size_t replay_window = 64;
  /// 一条 `catalog_delta` 里的变更上限。超过即整条拒绝（不部分应用）。
  std::size_t max_ops = 512;
  /// 一条 `catalog_snapshot` 里的条目上限。
  std::size_t max_entries = 4096;
  std::size_t max_file_id_bytes = 512;
  /// 块大小（字节），`0` = 不校验。非 0 时 `size > block_bytes` 的条目会被拒。
  std::uint64_t block_bytes = 0;
  /// 客户端没写租期时给的默认租期（秒）。
  std::uint32_t default_lease_s = 300;
  /// 租期上限（秒）。客户端不能靠一个巨大的租期把自己钉在目录里。
  std::uint32_t max_lease_s = 3600;
  /// 每个 ClientId 的目录消息速率（令牌桶）：防"本地扫描一遍目录"把服务端打满。
  double rate_per_second = 32.0;
  double rate_burst = 64.0;
  /// 时间源（单调毫秒）。空 = `uvpp::MonotonicNanos()/1e6`；测试注入假时钟。
  std::function<std::uint64_t()> now_ms;
};

struct UVPP_API CatalogStats {
  std::uint64_t deltas = 0;
  std::uint64_t ops = 0;
  std::uint64_t snapshots = 0;
  std::uint64_t statuses = 0;
  /// 回 `kResyncRequired` 的次数（位点滑出窗口 / 纪元不符）。
  std::uint64_t resyncs = 0;
  /// 被当成重复批次吞掉的次数（断线重发，不重复应用副作用）。
  std::uint64_t duplicate_batches = 0;
  /// 整条被拒的批次（超限、字段非法、纪元不符以外的错误）。
  std::uint64_t rejected = 0;
  std::uint64_t rate_limited = 0;
  /// `catalog_status` 里指向"我没有这一行"的次数（客户端与服务端短暂不一致）。
  std::uint64_t status_unknown = 0;
};

/// 目录同步业务线。挂到 `ServerDependencies::service` 即可。
///
/// 它同时是"业务 handler"和"业务状态机"：位点、窗口、限流都在它里面，因为这些东西
/// 必须和协议消息一起演进；副本表在外面，因为那是部署决定。
class UVPP_API CatalogService final : public Service, public std::enable_shared_from_this<CatalogService> {
 public:
  /// `store` 为空 = 装一个 `MemoryCatalogStore`。
  static Result<std::shared_ptr<CatalogService>> Create(std::shared_ptr<CatalogStore> store,
                                                        CatalogOptions options = {});

  Task<Result<ServiceReply>> Handle(std::shared_ptr<Session> session,
                                    const Envelope& request) override;

  /// 某个客户端下线：把他的副本摘掉（挂到 `ServerOptions::on_session_closed` 上）。
  /// 不做这件事也能靠租期兜住，但"人走了副本还挂在目录里"会让调度把请求派给一个
  /// 已经不在的节点，白白拖一个超时。
  Task<Result<std::size_t>> DropOwner(const ClientId& owner);

  /// 清掉过期行（可以按自己的节奏调；`Lookup` 本身也会过滤）。返回清掉的条数。
  Task<Result<std::size_t>> Sweep(std::uint64_t now_ms = 0);

  /// 一个无限循环：每隔 |interval| 调一次 `Sweep()`。用 `UVPP_GO` 起、取消即停。
  Task<Result<void>> SweepLoop(CancelToken token = {},
                               std::chrono::milliseconds interval = std::chrono::seconds{30});

  /// 挂一个变更观察者（订阅推送、热点缓存都用它）。重复挂同一个指针是无效操作。
  void AddObserver(std::shared_ptr<CatalogObserver> observer);
  /// 摘掉。观察者自毁（例如 `QueryService` 析构）时**必须**摘，否则下一次变更
  /// 会调用一个已经析构的对象——这是同步回调天然的危险。
  void RemoveObserver(const CatalogObserver* observer);

  std::shared_ptr<CatalogStore> store() const { return store_; }
  const CatalogOptions& options() const noexcept { return options_; }
  CatalogStats stats() const { return stats_; }
  std::uint32_t epoch() const noexcept { return options_.epoch; }
  /// 某个客户端当前的服务端位点（0 = 还没同步过；全量之后归零）。
  std::uint32_t last_seq(const ClientId& owner);
  std::size_t client_count() const noexcept { return clients_.size(); }

 private:
  CatalogService(std::shared_ptr<CatalogStore> store, CatalogOptions options);

  struct ClientState {
    std::uint32_t last_seq = 0;
    std::uint32_t epoch = 0;
    /// 最近应用过的 (seq, 批次指纹)（去重窗口，按应用顺序）。
    /// 指纹是整条 body 的 CRC32：断线重发要能认出来，而"另一个实例恰好也用同一个
    /// seq"必须认不出来（否则它会被误判成"已经同步过"，本地一堆块静默丢失）。
    std::deque<std::pair<std::uint32_t, std::uint32_t>> applied;
    std::unique_ptr<TokenBucket> bucket;
  };

  ClientState& StateFor(const ClientId& owner);
  std::uint64_t NowMs() const;

  Task<Result<std::optional<Message>>> OnDelta(const std::shared_ptr<Session>& session,
                                               const CatalogDelta& delta, std::string_view body);
  Task<Result<std::optional<Message>>> OnSnapshot(const std::shared_ptr<Session>& session,
                                                  const CatalogSnapshot& snapshot);
  Task<Result<std::optional<Message>>> OnStatus(const std::shared_ptr<Session>& session,
                                                const CatalogStatus& status);

  /// 校验一条副本（不改任何状态）。`UV_EINVAL` = 可以整条拒的字段错误。
  Result<void> Validate(const Replica& replica) const;

  /// 把所有观察者叫一遍（拷贝一份再调：观察者可能在回调里摘自己）。
  void Notify(CatalogChange change, const ClientId& owner, const Replica& replica, bool expired);

  std::shared_ptr<CatalogStore> store_;
  CatalogOptions options_;
  std::map<ClientId, ClientState> clients_;
  std::vector<std::shared_ptr<CatalogObserver>> observers_;
  CatalogStats stats_;
};

// ---------------------------------------------------------------------------
// 客户端：CatalogClient
// ---------------------------------------------------------------------------

struct UVPP_API CatalogClientOptions {
  /// 与服务端 `CatalogOptions::epoch` 一致；不一致时服务端的答复会要求重新全量。
  std::uint32_t epoch = 1;
  /// `Set()` 里没写租期的条目用这个值。
  std::uint32_t lease_s = 300;
  /// 一条增量里最多几条变更（超了就切多条，`FlushAll` 自动分批）。
  std::size_t max_ops = 256;
  /// 一条全量里最多几条（内存与服务端 `max_entries` 要能接住）。
  std::size_t max_entries = 4096;
  /// 待发变更上限：本地抖动（反复 add/del 同一块）不该无限占内存。
  std::size_t max_pending = 8192;
  std::chrono::milliseconds request_timeout{15'000};
};

/// 服务端的答复：`status` 是业务码，`body` 是 `catalog_status` 的正文。
struct UVPP_API CatalogReply {
  Status status = Status::kOk;
  CatalogStatus body;

  bool ok() const noexcept { return status == Status::kOk; }
  bool resync_required() const noexcept { return status == Status::kResyncRequired; }
  bool rate_limited() const noexcept { return status == Status::kQuotaExceeded; }
  std::uint32_t applied_seq() const noexcept { return body.applied_seq; }
};

struct UVPP_API CatalogClientStats {
  std::uint64_t deltas_sent = 0;
  /// 发出去的 `catalog_status`（续租/改状态）条数。
  std::uint64_t statuses_sent = 0;
  std::uint64_t snapshots_sent = 0;
  std::uint64_t ops_sent = 0;
  std::uint64_t resyncs = 0;
  std::uint64_t rejected = 0;
};

/// 客户端的本地镜像 + 同步位点。
///
/// 用法（顺序就是"目录同步"这件事本身的顺序）：
///
///     auto index = signaling::CatalogClient::Create(client);
///     index->Set({.file_id = "/movie/a.mp4", .block_id = 0, .hash = h, .size = n, .lease_s = 600});
///     auto reply = co_await (*index)->FlushAll();        // 一条 catalog_delta
///     ...
///     index->Erase("/movie/a.mp4", 0);                    // 本地立刻生效
///     co_await (*index)->FlushAll();                       // 只发这一条删除
///
/// 位点语义：`sync_seq()` 是服务端**已确认**的位置。`Flush` 每次发
/// `base_seq = sync_seq()`, `seq = sync_seq() + 1`；服务端答复 `applied_seq` 后位点前移。
/// 断线重发同一批是安全的：服务端把它识别成已应用的批次，只回位点、不重复执行。
///
/// `FlushAll` 在服务端要求重新全量时**自动改发全量**（这正是位点机制存在的理由），
/// 调用方不需要自己处理这个分支；`resyncs` 统计里能看到发生过几次。
class UVPP_API CatalogClient final : public std::enable_shared_from_this<CatalogClient> {
 public:
  /// `client` 必须已经 `Connect()` 过（本类用 `Request()` 发消息）。
  static Result<std::shared_ptr<CatalogClient>> Create(std::shared_ptr<signaling::Client> client,
                                                       CatalogClientOptions options = {});

  /// 声明"我有这一块"。已经在本地的话是修改（`kMod`），否则是新增（`kAdd`）。
  Result<void> Set(Replica replica);
  /// 声明"我没有这一块了"。
  Result<void> Erase(std::string_view file_id, std::uint32_t block_id);
  /// 只改可用性/续租/标损坏：资源本身没变，服务端只更新状态与到期时间。
  /// 本地没有这一块时返回 `UV_ENOENT`（先 `Set` 再 `Touch`）。
  Result<void> Touch(std::string_view file_id, std::uint32_t block_id, std::uint32_t lease_s,
                     ReplicaState state = ReplicaState::kAvailable);

  const Replica* Find(std::string_view file_id, std::uint32_t block_id) const;
  std::size_t size() const noexcept { return local_.size(); }
  /// 还有多少件事没被服务端确认（增量变更 + 待续租/改状态）。
  std::size_t pending() const noexcept { return pending_.size() + touches_.size(); }
  std::uint32_t sync_seq() const noexcept { return sync_seq_; }
  std::uint32_t epoch() const noexcept { return options_.epoch; }

  /// 丢掉本地镜像（不发删除）。用于"这个节点的盘被清空了"这类整体重置。
  void Clear();

  /// 发一批待发变更（最多 `options.max_ops` 条），随后把积压的续租/改状态
  /// 合成一条 `catalog_status` 发出去。没有待发就只回当前位点。
  ///
  /// 为什么续租走 `catalog_status` 而不是 `catalog_delta`：续租**不产生新的目录内容**，
  /// 不该占用位点。占位点意味着一次位点错位（换节点、断线太久）就让一串续租全部
  /// 回 `kResyncRequired`，把"轻量续租"变成"动辄全量重传"。`catalog_status` 幂等、
  /// 不推位点，失败重发没有副作用。
  Task<Result<CatalogReply>> Flush(CancelToken token = {});
  /// 一直发到没有待发为止（最多 |max_batches| 批，防止对端限流时死循环）。
  Task<Result<CatalogReply>> FlushAll(CancelToken token = {}, std::size_t max_batches = 32);
  /// 发全量快照（位点归零）。服务端要求重新同步时 `FlushAll` 会自动调它。
  Task<Result<CatalogReply>> FullSync(CancelToken token = {});

  /// 续租循环：每 |interval| 把带租期的条目 `Touch` 一遍并 `FlushAll`。
  /// 用 `UVPP_GO` 起，取消即停。
  Task<Result<void>> RenewLoop(CancelToken token = {},
                               std::chrono::milliseconds interval = std::chrono::seconds{60});

  CatalogClientStats stats() const { return stats_; }

 private:
  CatalogClient(std::shared_ptr<signaling::Client> client, CatalogClientOptions options);

  using Key = std::pair<std::string, std::uint32_t>;
  static Key MakeKey(std::string_view file_id, std::uint32_t block_id) {
    return Key{std::string(file_id), block_id};
  }

  void Queue(CatalogChange change, const Replica& replica);
  /// 把 `touches_` 里最多 `options_.max_ops` 条状态合成一条 `catalog_status` 发出去。
  Task<Result<CatalogReply>> FlushTouches(CancelToken token);
  /// 发一批增量（`pending_` 的前 `max_ops` 条），确认后按 `SameOp` 精确删待发。
  Task<Result<CatalogReply>> FlushDelta(CancelToken token);
  Task<Result<CatalogReply>> Send(const Message& message, CancelToken token);

  std::shared_ptr<signaling::Client> client_;
  CatalogClientOptions options_;
  std::map<Key, Replica> local_;
  std::map<Key, CatalogOp> pending_;
  /// 待发的状态更新（`catalog_status` 的 entries），与 `pending_` 分开：它不推位点。
  std::map<Key, Replica> touches_;
  std::uint32_t sync_seq_ = 0;
  CatalogClientStats stats_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_SIGNALING_CATALOG_H
