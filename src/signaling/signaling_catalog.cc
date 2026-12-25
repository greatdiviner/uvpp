// uvpp - signaling::CatalogService / CatalogClient（实现）。
//
// 设计取舍见 signaling_catalog.h 的顶部注释与 docs/DESIGN.md §17.37。这里只强调
// 三条贯穿全文件的规则，因为它们是这份代码"为什么长这样"的全部原因：
//
//   1. **整条批次要么全应用、要么全不应用**。目录是调度器的输入，半批应用等于让人凭
//      一半真相决策。所以先全量校验、再落库；任何一条不合法就整条拒（`kUnsupported`）。
//   2. **位点只有服务端说了算**。客户端记 `sync_seq()`，服务端记 `last_seq`；两边都可能
//      因为断线/重复而不一致，所以确认动作永远是一个 `catalog_status`（`applied_seq`），
//      而不是客户端自己加一。
//   3. **过期是读时行为，不是清扫时行为**。`Lookup` 自己过滤过期行，`Sweep` 只负责回收
//      内存——否则"清扫循环一停，死副本就重新可调度"。

#include <algorithm>
#include <chrono>
#include <map>
#include <utility>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/signaling/signaling_catalog.h>
#include <uvpp/core/util.h>

#include "detail/signaling_internal.h"

namespace uvpp {
namespace signaling {

namespace {

std::uint64_t NowMsDefault() { return MonotonicNanos() / 1'000'000ull; }

std::int64_t LeaseToMillis(std::uint32_t lease_s) {
  return static_cast<std::int64_t>(lease_s) * 1000;
}

/// `Service::Handle` 返回的是 `Result<std::optional<Message>>`，而 `Message` → `optional`
/// → `Result` 是两次用户自定义转换，不能隐式串起来，所以显式走一下。
std::optional<Message> AsReply(Message message) { return std::optional<Message>{std::move(message)}; }

std::optional<Message> ErrorReplyTo(Status status, const char* detail) {
  ErrorReply reply;
  reply.status = status;
  reply.detail = detail;
  return AsReply(Message{std::move(reply)});
}

}  // namespace

// ---------------------------------------------------------------------------
// MemoryCatalogStore
// ---------------------------------------------------------------------------

Task<Result<void>> MemoryCatalogStore::Upsert(const ReplicaRecord& record) {
  rows_[Key{record.owner, record.replica.file_id, record.replica.block_id}] = record;
  co_return Result<void>{};
}

Task<Result<void>> MemoryCatalogStore::Erase(const ClientId& owner, std::string_view file_id,
                                             std::uint32_t block_id) {
  rows_.erase(Key{owner, std::string(file_id), block_id});
  co_return Result<void>{};
}

std::uint64_t MemoryCatalogStore::NowMs() const {
  return now_ms_ ? now_ms_() : NowMsDefault();
}

Task<Result<std::vector<ReplicaRecord>>> MemoryCatalogStore::EraseOwner(const ClientId& owner) {
  std::vector<ReplicaRecord> removed;
  for (auto it = rows_.begin(); it != rows_.end();) {
    if (std::get<0>(it->first) == owner) {
      removed.push_back(it->second);
      it = rows_.erase(it);
    } else {
      ++it;
    }
  }
  co_return removed;
}

Task<Result<std::vector<ReplicaRecord>>> MemoryCatalogStore::EraseExpired(std::uint64_t now_ms) {
  std::vector<ReplicaRecord> removed;
  for (auto it = rows_.begin(); it != rows_.end();) {
    if (it->second.expired(now_ms)) {
      removed.push_back(it->second);
      it = rows_.erase(it);
    } else {
      ++it;
    }
  }
  co_return removed;
}

Task<Result<std::vector<ReplicaRecord>>> MemoryCatalogStore::Lookup(std::string_view file_id,
                                                                   std::uint32_t block_id) {
  std::vector<ReplicaRecord> found;
  if (file_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  const std::uint64_t now = NowMs();
  for (const auto& entry : rows_) {
    if (std::get<1>(entry.first) == file_id && std::get<2>(entry.first) == block_id &&
        !entry.second.expired(now)) {
      found.push_back(entry.second);
    }
  }
  co_return found;
}

Task<Result<std::size_t>> MemoryCatalogStore::CountOwner(const ClientId& owner) {
  std::size_t count = 0;
  for (const auto& entry : rows_) {
    if (std::get<0>(entry.first) == owner) {
      ++count;
    }
  }
  co_return count;
}

Task<Result<std::size_t>> MemoryCatalogStore::Count() { co_return rows_.size(); }

// ---------------------------------------------------------------------------
// CatalogService
// ---------------------------------------------------------------------------

CatalogService::CatalogService(std::shared_ptr<CatalogStore> store, CatalogOptions options)
    : store_(std::move(store)), options_(std::move(options)) {}

Result<std::shared_ptr<CatalogService>> CatalogService::Create(std::shared_ptr<CatalogStore> store,
                                                              CatalogOptions options) {
  if (!store) {
    store = std::make_shared<MemoryCatalogStore>();
  }
  if (options.max_ops == 0 || options.max_entries == 0) {
    return Error(UV_EINVAL);
  }
  if (options.rate_per_second < 0.0 || options.rate_burst <= 0.0) {
    return Error(UV_EINVAL);
  }
  auto service = std::shared_ptr<CatalogService>(new CatalogService(std::move(store), std::move(options)));
  // 内存实现和服务端必须用同一个时钟，否则"过期"会有两种解释（见 SetClock 的注释）。
  if (service->options_.now_ms) {
    if (auto memory = std::dynamic_pointer_cast<MemoryCatalogStore>(service->store_)) {
      memory->SetClock(service->options_.now_ms);
    }
  }
  return service;
}

std::uint64_t CatalogService::NowMs() const {
  if (options_.now_ms) {
    return options_.now_ms();
  }
  return NowMsDefault();
}

CatalogService::ClientState& CatalogService::StateFor(const ClientId& owner) {
  auto it = clients_.find(owner);
  if (it != clients_.end()) {
    return it->second;
  }
  ClientState fresh;
  fresh.bucket = std::make_unique<TokenBucket>(options_.rate_per_second, options_.rate_burst);
  return clients_.emplace(owner, std::move(fresh)).first->second;
}

std::uint32_t CatalogService::last_seq(const ClientId& owner) {
  auto it = clients_.find(owner);
  return it == clients_.end() ? 0 : it->second.last_seq;
}

Result<void> CatalogService::Validate(const Replica& replica) const {
  if (replica.file_id.empty()) {
    return Error(UV_EINVAL);
  }
  if (replica.file_id.size() > options_.max_file_id_bytes) {
    return Error(UV_EMSGSIZE);
  }
  if (replica.hash.size() > 64) {
    return Error(UV_EMSGSIZE);
  }
  if (options_.block_bytes != 0 && replica.size > options_.block_bytes) {
    // 一块不可能比块大小还大：这是"客户端和我在不同的块大小上"的硬信号，别记进目录。
    return Error(UV_EINVAL);
  }
  return Result<void>{};
}

Task<Result<ServiceReply>> CatalogService::Handle(std::shared_ptr<Session> session,
                                                 const Envelope& request) {
  if (!session || !session->ready()) {
    co_return Error(UV_EINVAL);
  }
  auto parsed = ParseMessage(request);
  if (!parsed) {
    co_return Error(parsed.error());
  }
  if (auto* delta = std::get_if<CatalogDelta>(&*parsed)) {
    co_return internal::AsServiceReply(co_await OnDelta(session, *delta, request.body));
  }
  if (auto* snapshot = std::get_if<CatalogSnapshot>(&*parsed)) {
    co_return internal::AsServiceReply(co_await OnSnapshot(session, *snapshot));
  }
  if (auto* status = std::get_if<CatalogStatus>(&*parsed)) {
    co_return internal::AsServiceReply(co_await OnStatus(session, *status));
  }
  co_return ServiceReply::Ignored();
}

Task<Result<std::size_t>> CatalogService::DropOwner(const ClientId& owner) {
  clients_.erase(owner);
  auto erased = co_await store_->EraseOwner(owner);
  if (!erased) {
    co_return Error(erased.error());
  }
  // 下线清理同样是"副本下线"，订阅者必须收到推送——否则一个节点退出后，
  // 订阅方只能等到下一次主动查询才发现候选没了。
  for (const ReplicaRecord& record : *erased) {
    Notify(CatalogChange::kDel, record.owner, record.replica, /*expired=*/true);
  }
  co_return erased->size();
}

Task<Result<std::size_t>> CatalogService::Sweep(std::uint64_t now_ms) {
  if (now_ms == 0) {
    now_ms = NowMs();
  }
  auto removed = co_await store_->EraseExpired(now_ms);
  if (!removed) {
    co_return Error(removed.error());
  }
  for (const ReplicaRecord& record : *removed) {
    Notify(CatalogChange::kDel, record.owner, record.replica, /*expired=*/true);
  }
  co_return removed->size();
}

void CatalogService::AddObserver(std::shared_ptr<CatalogObserver> observer) {
  if (!observer) {
    return;
  }
  for (const std::shared_ptr<CatalogObserver>& existing : observers_) {
    if (existing.get() == observer.get()) {
      return;
    }
  }
  observers_.push_back(std::move(observer));
}

void CatalogService::RemoveObserver(const CatalogObserver* observer) {
  for (auto it = observers_.begin(); it != observers_.end(); ++it) {
    if (it->get() == observer) {
      observers_.erase(it);
      return;
    }
  }
}

void CatalogService::Notify(CatalogChange change, const ClientId& owner, const Replica& replica,
                            bool expired) {
  if (observers_.empty()) {
    return;
  }
  // 先拷一份再遍历：观察者在回调里摘掉自己是完全合法的（对象正在析构），
  // 直接遍历成员容器会在那一刻迭代已释放的内存。
  const std::vector<std::shared_ptr<CatalogObserver>> observers = observers_;
  ReplicaEvent event;
  event.change = change;
  event.owner = owner;
  event.replica = replica;
  event.expired = expired;
  for (const std::shared_ptr<CatalogObserver>& observer : observers) {
    observer->OnReplicaChanged(event);
  }
}

Task<Result<void>> CatalogService::SweepLoop(CancelToken token,
                                              std::chrono::milliseconds interval) {
  if (interval.count() <= 0) {
    co_return Error(UV_EINVAL);
  }
  for (;;) {
    co_await SleepFor(interval, token);
    if (token.cancelled()) {
      co_return Result<void>{};
    }
    auto swept = co_await Sweep();
    if (!swept) {
      co_return Error(swept.error());
    }
  }
}

Task<Result<std::optional<Message>>> CatalogService::OnDelta(const std::shared_ptr<Session>& session,
                                                             const CatalogDelta& delta,
                                                             std::string_view body) {
  const ClientId owner = session->client_id();
  ClientState& state = StateFor(owner);

  if (!state.bucket->TryTake(1.0)) {
    ++stats_.rate_limited;
    co_return ErrorReplyTo(Status::kQuotaExceeded,
                               "catalog: 超过目录同步速率（rate_per_second/rate_burst）");
  }

  // 整条批次的静态校验（不合法就一条都不写）。
  if (delta.ops.size() > options_.max_ops) {
    ++stats_.rejected;
    co_return ErrorReplyTo(Status::kUnsupported, "catalog: ops 超过 max_ops");
  }
  if (options_.epoch != 0 && delta.epoch != 0 && delta.epoch != options_.epoch) {
    // 纪元不符：客户端的块大小/目录版本是旧的，增量对它没有意义，必须重新全量。
    ++stats_.resyncs;
    co_return ErrorReplyTo(Status::kResyncRequired, "catalog: epoch 不符");
  }
  for (const CatalogOp& op : delta.ops) {
    if (op.change != CatalogChange::kDel) {
      auto valid = Validate(op.replica);
      if (!valid) {
        ++stats_.rejected;
        co_return ErrorReplyTo(Status::kUnsupported, "catalog: 条目字段非法");
      }
    } else if (op.replica.file_id.empty()) {
      ++stats_.rejected;
      co_return ErrorReplyTo(Status::kUnsupported, "catalog: kDel 缺 file_id");
    }
  }

  // 位点判定。三种情况：重复批次（吞掉）、正好接上（应用）、对不上（要求全量）。
  if (delta.seq == 0) {
    ++stats_.rejected;
    co_return ErrorReplyTo(Status::kUnsupported, "catalog: seq 不能为 0");
  }
  // 去重的身份是 **(seq, 批次指纹)**，不是 seq 一个数。
  //
  // 只用 seq 会把两种完全不同的情况混成一种：①同一条批次断线重发（同 seq、同内容，
  // 该吞掉）；②另一个客户端实例/进程从位点 0 重新开始，恰好也用 seq 1（同 seq、内容
  // 不同，**必须**要求它全量）。指纹取整条 body 的 CRC32——它已经把 ops 的内容算进去了。
  const std::uint32_t fingerprint =
      Crc32(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));
  const bool already_applied = std::any_of(
      state.applied.begin(), state.applied.end(), [&](const std::pair<std::uint32_t, std::uint32_t>& seen) {
        return seen.first == delta.seq && seen.second == fingerprint;
      });
  if (already_applied) {
    ++stats_.duplicate_batches;
    CatalogStatus ack;
    ack.applied_seq = state.last_seq;
    ack.epoch = state.epoch != 0 ? state.epoch : options_.epoch;
    co_return AsReply(Message{ack});
  }
  if (delta.base_seq != state.last_seq) {
    ++stats_.resyncs;
    co_return ErrorReplyTo(Status::kResyncRequired, "catalog: 位点不连续");
  }

  // 落库。`lease_s == 0` 表示"不过期"，否则按服务端时间算到期（不用客户端的时间：
  // 一个时钟快一小时的设备可以让自己的租期永远合法）。
  const std::uint64_t now = NowMs();
  std::size_t applied_ops = 0;
  for (const CatalogOp& op : delta.ops) {
    if (op.change == CatalogChange::kDel) {
      co_await store_->Erase(owner, op.replica.file_id, op.replica.block_id);
      ++applied_ops;
      // 通知用**客户端给的**那一份（`kDel` 只带 file_id/block_id，其余字段是空的，
      // 但它已经足够让订阅者定位"哪一块没了"）。
      Notify(CatalogChange::kDel, owner, op.replica, /*expired=*/false);
      continue;
    }
    ReplicaRecord record;
    record.owner = owner;
    record.replica = op.replica;
    if (record.replica.lease_s == 0) {
      record.replica.lease_s = options_.default_lease_s;
    }
    record.replica.lease_s = std::min(record.replica.lease_s, options_.max_lease_s);
    record.expires_ms =
        record.replica.lease_s == 0 ? 0 : now + static_cast<std::uint64_t>(LeaseToMillis(record.replica.lease_s));
    co_await store_->Upsert(record);
    ++applied_ops;
    // 通知带**存进去的**那一份（租期已被服务端钳过），订阅者看到的到期时间才是真的。
    Notify(op.change, owner, record.replica, /*expired=*/false);
  }

  state.last_seq = delta.seq;
  state.epoch = options_.epoch;
  state.applied.emplace_back(delta.seq, fingerprint);
  while (state.applied.size() > options_.replay_window) {
    state.applied.pop_front();
  }
  ++stats_.deltas;
  stats_.ops += applied_ops;

  CatalogStatus ack;
  ack.applied_seq = state.last_seq;
  ack.epoch = state.epoch;
  co_return AsReply(Message{ack});
}

Task<Result<std::optional<Message>>> CatalogService::OnSnapshot(
    const std::shared_ptr<Session>& session, const CatalogSnapshot& snapshot) {
  const ClientId owner = session->client_id();
  ClientState& state = StateFor(owner);

  if (!state.bucket->TryTake(1.0 + static_cast<double>(snapshot.entries.size()) / 256.0)) {
    ++stats_.rate_limited;
    co_return ErrorReplyTo(Status::kQuotaExceeded,
                               "catalog: 超过目录同步速率（rate_per_second/rate_burst）");
  }
  if (snapshot.entries.size() > options_.max_entries) {
    ++stats_.rejected;
    co_return ErrorReplyTo(Status::kUnsupported, "catalog: 条目超过 max_entries");
  }
  if (snapshot.epoch != 0 && options_.epoch != 0 && snapshot.epoch != options_.epoch) {
    ++stats_.resyncs;
    co_return ErrorReplyTo(Status::kVersionUnsupported, "catalog: epoch 不受支持");
  }
  for (const Replica& entry : snapshot.entries) {
    auto valid = Validate(entry);
    if (!valid) {
      ++stats_.rejected;
      co_return ErrorReplyTo(Status::kUnsupported, "catalog: 条目字段非法");
    }
  }

  // 全量是"替换"，不是"合并"：先清空这个人的旧行，再整体写入。否则客户端删掉的块
  // 会永远留在目录里——全量同步存在的意义正是修掉这种漂移。
  auto before = co_await store_->EraseOwner(owner);
  if (!before) {
    co_return Error(before.error());
  }
  // 通知走**差分**，不是"先全删再全加"：全量通常发生在重连时，那一刻订阅者的列表
  // 与目录几乎完全重合，把重合部分翻成 del+add 会让每个订阅者收到两倍噪声推送。
  std::map<std::pair<std::string, std::uint32_t>, Replica> previous;
  for (const ReplicaRecord& record : *before) {
    previous.emplace(std::make_pair(record.replica.file_id, record.replica.block_id), record.replica);
  }
  const std::uint64_t now = NowMs();
  for (const Replica& entry : snapshot.entries) {
    ReplicaRecord record;
    record.owner = owner;
    record.replica = entry;
    if (record.replica.lease_s == 0) {
      record.replica.lease_s = options_.default_lease_s;
    }
    record.replica.lease_s = std::min(record.replica.lease_s, options_.max_lease_s);
    record.expires_ms =
        record.replica.lease_s == 0 ? 0 : now + static_cast<std::uint64_t>(LeaseToMillis(record.replica.lease_s));
    co_await store_->Upsert(record);
    auto seen = previous.find(std::make_pair(record.replica.file_id, record.replica.block_id));
    if (seen != previous.end()) {
      const Replica prior = seen->second;
      previous.erase(seen);
      if (prior.state != record.replica.state) {
        Notify(CatalogChange::kMod, owner, record.replica, /*expired=*/false);
      }
      continue;
    }
    Notify(CatalogChange::kAdd, owner, record.replica, /*expired=*/false);
  }
  for (const auto& gone : previous) {
    Notify(CatalogChange::kDel, owner, gone.second, /*expired=*/false);
  }
  state.last_seq = 0;  // 全量之后增量从 0 重新起算
  state.applied.clear();
  state.epoch = options_.epoch;
  ++stats_.snapshots;
  stats_.ops += snapshot.entries.size();

  CatalogStatus ack;
  ack.applied_seq = 0;
  ack.epoch = state.epoch;
  co_return AsReply(Message{ack});
}

Task<Result<std::optional<Message>>> CatalogService::OnStatus(const std::shared_ptr<Session>& session,
                                                              const CatalogStatus& status) {
  const ClientId owner = session->client_id();
  ClientState& state = StateFor(owner);

  if (!state.bucket->TryTake(1.0 + static_cast<double>(status.entries.size()) / 256.0)) {
    ++stats_.rate_limited;
    co_return ErrorReplyTo(Status::kQuotaExceeded,
                               "catalog: 超过目录同步速率（rate_per_second/rate_burst）");
  }
  if (options_.epoch != 0 && status.epoch != 0 && status.epoch != options_.epoch) {
    // 纪元不符时续租也是错的：`(file_id, block_id)` 在旧块大小下的语义和新纪元不同，
    // 给它续租等于把一条含义已经变了的行为钉在目录里。
    ++stats_.resyncs;
    co_return ErrorReplyTo(Status::kResyncRequired, "catalog: epoch 不符");
  }
  if (status.entries.size() > options_.max_entries) {
    ++stats_.rejected;
    co_return ErrorReplyTo(Status::kUnsupported, "catalog: 条目超过 max_entries");
  }

  const std::uint64_t now = NowMs();
  for (const Replica& entry : status.entries) {
    auto existing = co_await store_->Lookup(entry.file_id, entry.block_id);
    if (!existing) {
      co_return Error(existing.error());
    }
    auto mine = std::find_if(existing->begin(), existing->end(),
                             [&owner](const ReplicaRecord& record) { return record.owner == owner; });
    if (mine == existing->end()) {
      // 这一行不存在（可能刚被清掉，也可能客户端和服务端短暂不一致）：跳过，不报错。
      // 报错会让客户端的续租循环因为一条过期条目整轮失败。
      ++stats_.status_unknown;
      continue;
    }
    ReplicaRecord record = *mine;
    record.replica.state = entry.state;
    record.replica.quality = entry.quality;
    if (entry.lease_s != 0) {
      record.replica.lease_s = std::min(entry.lease_s, options_.max_lease_s);
    }
    record.expires_ms =
        record.replica.lease_s == 0 ? 0 : now + static_cast<std::uint64_t>(LeaseToMillis(record.replica.lease_s));
    co_await store_->Upsert(record);
    // 续租也算一次变更：`kCorrupt → kAvailable` 的修复必须能被订阅者看见，
    // 而"续租"本身不代表内容变了，所以对外发 `kMod`（订阅层再映射成 `kUpdated`）。
    Notify(CatalogChange::kMod, owner, record.replica, /*expired=*/false);
  }
  ++stats_.statuses;

  CatalogStatus ack;
  ack.applied_seq = state.last_seq;
  ack.epoch = state.epoch != 0 ? state.epoch : options_.epoch;
  co_return AsReply(Message{ack});
}

// ---------------------------------------------------------------------------
// CatalogClient
// ---------------------------------------------------------------------------

namespace {

/// 两个副本声明是不是同一份（续租确认后按它精确删待发）。
bool SameReplica(const Replica& lhs, const Replica& rhs) {
  return lhs.file_id == rhs.file_id && lhs.block_id == rhs.block_id && lhs.hash == rhs.hash &&
         lhs.size == rhs.size && lhs.lease_s == rhs.lease_s && lhs.state == rhs.state &&
         lhs.quality == rhs.quality;
}

bool SameOp(const CatalogOp& lhs, const CatalogOp& rhs) {
  return lhs.change == rhs.change && lhs.replica.file_id == rhs.replica.file_id &&
         lhs.replica.block_id == rhs.replica.block_id && lhs.replica.hash == rhs.replica.hash &&
         lhs.replica.size == rhs.replica.size && lhs.replica.lease_s == rhs.replica.lease_s &&
         lhs.replica.state == rhs.replica.state && lhs.replica.quality == rhs.replica.quality;
}

}  // namespace

CatalogClient::CatalogClient(std::shared_ptr<signaling::Client> client, CatalogClientOptions options)
    : client_(std::move(client)), options_(std::move(options)) {}

Result<std::shared_ptr<CatalogClient>> CatalogClient::Create(
    std::shared_ptr<signaling::Client> client, CatalogClientOptions options) {
  if (!client) {
    return Error(UV_EINVAL);
  }
  if (options.max_ops == 0 || options.max_entries == 0 || options.max_pending == 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<CatalogClient>(new CatalogClient(std::move(client), std::move(options)));
}

void CatalogClient::Queue(CatalogChange change, const Replica& replica) {
  Key key = MakeKey(replica.file_id, replica.block_id);
  CatalogOp op;
  op.change = change;
  op.replica = replica;

  auto it = pending_.find(key);
  if (it != pending_.end()) {
    if (change == CatalogChange::kDel) {
      if (it->second.change == CatalogChange::kAdd) {
        // 这批里先 add 后 del：服务端根本还没见过这一块，什么都不用发。
        pending_.erase(it);
        return;
      }
      it->second = std::move(op);
      return;
    }
    // 已经待发的 add 不要被降级成 mod（服务端还没有这一行；对它来说两者都是 upsert，
    // 但 add 多带了 hash/size 这些"第一次出现"的信息）。
    if (it->second.change == CatalogChange::kAdd && change == CatalogChange::kMod) {
      it->second.replica.lease_s = op.replica.lease_s;
      it->second.replica.state = op.replica.state;
      return;
    }
    it->second = std::move(op);
    return;
  }
  pending_.emplace(std::move(key), std::move(op));
}

Result<void> CatalogClient::Set(Replica replica) {
  if (replica.file_id.empty()) {
    return Error(UV_EINVAL);
  }
  if (replica.lease_s == 0) {
    replica.lease_s = options_.lease_s;
  }
  Key key = MakeKey(replica.file_id, replica.block_id);
  const bool existed = local_.find(key) != local_.end();
  if (!existed && pending_.size() >= options_.max_pending) {
    // 宁可让调用方知道"发不出去"，也不要本地显示有、服务端永远收不到。
    return Error(UV_ENOSPC);
  }
  const CatalogChange change = existed ? CatalogChange::kMod : CatalogChange::kAdd;
  local_[key] = replica;
  Queue(change, replica);
  return Result<void>{};
}

Result<void> CatalogClient::Erase(std::string_view file_id, std::uint32_t block_id) {
  Key key = MakeKey(file_id, block_id);
  auto it = local_.find(key);
  if (it == local_.end()) {
    return Error(UV_ENOENT);
  }
  Replica replica;
  replica.file_id = it->first.first;
  replica.block_id = it->first.second;
  local_.erase(it);
  // 删掉之后那条续租声明就不该再发出去：服务端会把"续租一行不存在"记成
  // status_unknown，纯噪音。
  touches_.erase(key);
  Queue(CatalogChange::kDel, replica);
  return Result<void>{};
}

Result<void> CatalogClient::Touch(std::string_view file_id, std::uint32_t block_id,
                                 std::uint32_t lease_s, ReplicaState state) {
  Key key = MakeKey(file_id, block_id);
  auto it = local_.find(key);
  if (it == local_.end()) {
    return Error(UV_ENOENT);
  }
  it->second.lease_s = lease_s == 0 ? options_.lease_s : lease_s;
  it->second.state = state;
  // 续租/改状态走 `catalog_status`（幂等、不推位点），不进增量队列。
  touches_[key] = it->second;
  return Result<void>{};
}

const Replica* CatalogClient::Find(std::string_view file_id, std::uint32_t block_id) const {
  auto it = local_.find(MakeKey(file_id, block_id));
  return it == local_.end() ? nullptr : &it->second;
}

void CatalogClient::Clear() {
  local_.clear();
  pending_.clear();
  touches_.clear();
  sync_seq_ = 0;
}

Task<Result<CatalogReply>> CatalogClient::Send(const Message& message, CancelToken token) {
  auto reply = co_await client_->Request(message, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  CatalogReply out;
  if (auto* status = std::get_if<CatalogStatus>(&*reply)) {
    out.status = Status::kOk;
    out.body = *status;
    co_return out;
  }
  if (auto* error = std::get_if<ErrorReply>(&*reply)) {
    out.status = error->status;
    co_return out;
  }
  co_return Error(UV_EPROTO);  // 服务端回了这个类型不该回的东西
}

Task<Result<CatalogReply>> CatalogClient::FlushTouches(CancelToken token) {
  CatalogStatus status;
  status.applied_seq = sync_seq_;
  status.epoch = options_.epoch;
  std::vector<Key> batch_keys;
  std::vector<Replica> batch;
  for (auto it = touches_.begin(); it != touches_.end() && batch.size() < options_.max_ops; ++it) {
    batch_keys.push_back(it->first);
    batch.push_back(it->second);
    status.entries.push_back(it->second);
  }

  auto reply = co_await Send(Message{status}, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (!reply->ok()) {
    ++stats_.rejected;
    co_return *reply;
  }
  for (std::size_t i = 0; i < batch_keys.size(); ++i) {
    auto it = touches_.find(batch_keys[i]);
    if (it != touches_.end() && SameReplica(it->second, batch[i])) {
      touches_.erase(it);
    }
  }
  ++stats_.statuses_sent;
  co_return *reply;
}

Task<Result<CatalogReply>> CatalogClient::Flush(CancelToken token) {
  CatalogReply last;
  last.body.applied_seq = sync_seq_;
  last.body.epoch = options_.epoch;
  if (pending_.empty() && touches_.empty()) {
    co_return last;
  }
  if (!pending_.empty()) {
    auto delta_reply = co_await FlushDelta(token);
    if (!delta_reply) {
      co_return Error(delta_reply.error());
    }
    last = *delta_reply;
    if (!last.ok()) {
      // 增量没被接受（限流/位点错位/条目非法）：续租也别发——服务端连内容都没认，
      // 续租一条它没有的行只会白跑一趟（服务端会记 status_unknown）。
      co_return last;
    }
  }
  if (!touches_.empty()) {
    auto status_reply = co_await FlushTouches(token);
    if (!status_reply) {
      co_return Error(status_reply.error());
    }
    last = *status_reply;
  }
  co_return last;
}

Task<Result<CatalogReply>> CatalogClient::FlushDelta(CancelToken token) {

  CatalogDelta delta;
  delta.base_seq = sync_seq_;
  delta.seq = sync_seq_ + 1;
  delta.epoch = options_.epoch;

  // 记下这一批**具体**发了哪些 op：await 期间调用方可能又改了同一个 key，
  // 那时不能把新版本一起从待发里删掉（它还没被确认过）。
  std::vector<Key> batch_keys;
  std::vector<CatalogOp> batch_ops;
  for (auto it = pending_.begin(); it != pending_.end() && batch_ops.size() < options_.max_ops; ++it) {
    batch_keys.push_back(it->first);
    batch_ops.push_back(it->second);
    delta.ops.push_back(it->second);
  }

  auto reply = co_await Send(Message{delta}, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (!reply->ok()) {
    // 位点没前移：待发事项原样保留，重发是安全的（服务端按 seq 去重）。
    ++stats_.rejected;
    co_return *reply;
  }

  for (std::size_t i = 0; i < batch_keys.size(); ++i) {
    auto it = pending_.find(batch_keys[i]);
    if (it != pending_.end() && SameOp(it->second, batch_ops[i])) {
      pending_.erase(it);
    }
  }
  sync_seq_ = reply->applied_seq();
  ++stats_.deltas_sent;
  stats_.ops_sent += batch_ops.size();
  co_return *reply;
}

Task<Result<CatalogReply>> CatalogClient::FlushAll(CancelToken token, std::size_t max_batches) {
  CatalogReply last;
  last.body.applied_seq = sync_seq_;
  last.body.epoch = options_.epoch;
  for (std::size_t i = 0; i < max_batches; ++i) {
    if (pending_.empty()) {
      while (!touches_.empty()) {
        auto reply = co_await FlushTouches(token);
        if (!reply) {
          co_return Error(reply.error());
        }
        last = *reply;
        if (!last.ok()) {
          co_return last;
        }
      }
      co_return last;
    }
    auto reply = co_await Flush(token);
    if (!reply) {
      co_return Error(reply.error());
    }
    last = *reply;
    if (reply->resync_required()) {
      // 位点滑出服务端的重放窗口（断线太久 / 换了节点）：改发全量，这正是位点机制
      // 存在的理由，调用方不用自己处理这个分支。
      ++stats_.resyncs;
      auto full = co_await FullSync(token);
      if (!full) {
        co_return Error(full.error());
      }
      co_return *full;
    }
    if (!reply->ok()) {
      co_return *reply;
    }
  }
  // 增量发完了，把积压的续租/改状态一次发完（每批最多 max_ops 条）。
  while (!touches_.empty()) {
    auto reply = co_await FlushTouches(token);
    if (!reply) {
      co_return Error(reply.error());
    }
    last = *reply;
    if (!last.ok()) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<CatalogReply>> CatalogClient::FullSync(CancelToken token) {
  if (local_.size() > options_.max_entries) {
    co_return Error(UV_EMSGSIZE);
  }
  CatalogSnapshot snapshot;
  snapshot.epoch = options_.epoch;
  snapshot.entries.reserve(local_.size());
  for (const auto& entry : local_) {
    snapshot.entries.push_back(entry.second);
  }
  auto reply = co_await Send(Message{snapshot}, token);
  if (!reply) {
    co_return Error(reply.error());
  }
  if (!reply->ok()) {
    ++stats_.rejected;
    co_return *reply;
  }
  ++stats_.snapshots_sent;
  stats_.ops_sent += snapshot.entries.size();
  pending_.clear();  // 全量已经覆盖了本地的一切
  touches_.clear();  // 续租也是"本地一切"的一部分：全量已经把最新租期带过去了
  sync_seq_ = 0;     // 服务端在全量之后把增量位点归零，两边一起从 0 起算
  co_return *reply;
}

Task<Result<void>> CatalogClient::RenewLoop(CancelToken token, std::chrono::milliseconds interval) {
  if (interval.count() <= 0) {
    co_return Error(UV_EINVAL);
  }
  for (;;) {
    co_await SleepFor(interval, token);
    if (token.cancelled()) {
      co_return Result<void>{};
    }
    for (const auto& entry : local_) {
      if (entry.second.lease_s == 0) {
        continue;  // 不过期的条目不参与续租
      }
      Queue(CatalogChange::kMod, entry.second);
    }
    auto flushed = co_await FlushAll(token);
    if (!flushed) {
      co_return Error(flushed.error());
    }
  }
}

}  // namespace signaling
}  // namespace uvpp
