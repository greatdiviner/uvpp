// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file pcdn_server.h
/// @brief 被请求侧：**只从已封块取数**，按票据兑现，按对端在途配额限流；三路限速各自独立。
///
/// 这一层补的是"下载侧之外的另一半"：别人来请求我手上的片时，谁有资格拿、能同时拿几片、
/// 我愿不愿意给。三条边界：
///
/// 1. **只服务已发布块。** `.tmp` 部署中形态对新 `Store` 不可见，按 `not_found` 返回。
///    旧的半截块 `not_ready` 语义保留计数但当前不会触发——一个是"还没好、等会儿来"，一个是"没有"，重试语义不同。
/// 2. **票据兑现是一次性的。** 验证器给出 `Ticket{id, peer, group, expires}`；带 `id` 的票据
///    兑现一次后进台账，再来就是 `replays`（`UV_EACCES`）。台账有界，超了先扔最老的。
/// 3. **对端配额在"开始服务"时扣、结束服务时还。** `Begin()` 返回一个 `Lease`（RAII）：析构
///    即归还配额与资源名额；`Read()` 才真的读盘。这样"一一片同时只服务一次"和"一个对端不能
///    把并发吃满"两个约束都落在同一个对象上，不会出现"读了但没放配额"的路径。
///
/// 三路限速（§3.3）：`pcdn::Limits` 是**三个独立的 `throttle::Limiter`**——P2P 上行 /
/// P2P 下行 / 回源。每一路内部再用 `throttle::Priority` 的三档区分实时分片、普通流、预取。
/// 两个维度不能合并成一个"九档"对象：回源把 P2P 挤死、或者 P2P 把回源饿死，都是这类错误
/// 的典型症状。`Serve` 只碰 `Route::kUpload`（它往外发字节）；下行与回源由客户端侧消耗。
///
/// @code
/// #include <uvpp/pcdn/pcdn_server.h>
///
/// uvpp::pcdn::ServerOptions options;
/// options.max_inflight_per_peer = 4;
/// uvpp::pcdn::Server server(store, &validator, options, &registry);
///
/// uvpp::pcdn::Request request;
/// request.peer = peer_id; request.ticket = ticket;
/// request.group = group; request.index = index;
/// auto reply = server.Serve(request);
/// if (!reply) { /* UV_EACCES / UV_EBUSY / UV_EAGAIN / UV_ENOENT / UV_EMFILE */ }
/// @endcode

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/pcdn/block.h>
#include <uvpp/pcdn/piece.h>
#include <uvpp/pcdn/resource.h>
#include <uvpp/core/result.h>
#include <uvpp/resilience/throttle.h>

namespace uvpp {
namespace pcdn {

using Group = piece::Group;
using Index = piece::Index;

// ---------------------------------------------------------------------------
// 三路限速：三个独立预算，互不挤压
// ---------------------------------------------------------------------------

/// 三个方向。**不是三档优先级**——优先级是同一路预算内部的抢占关系（见 `throttle::Priority`）。
enum class Route : std::uint8_t {
  kUpload = 0,    ///< P2P 上行（我发给对端的片）
  kDownload = 1,  ///< P2P 下行（我从对端收的片）
  kOrigin = 2,    ///< 回源（HTTP Range）
};

inline constexpr std::size_t kRouteCount = 3;

inline constexpr std::size_t RouteIndex(Route route) noexcept {
  return static_cast<std::size_t>(route);
}

const char* Name(Route route) noexcept;

/// 三路独立的限速器。构造失败（任一路参数非法）整体失败，不留下"两路好的、一路坏的"。
class Limits {
 public:
  /// 三路的速率（字节/秒）。`burst` 三路共用同一个突发深度（0 = 各自取 100ms 额度）。
  static Result<Limits> Create(double upload_bps, double download_bps, double origin_bps,
                               double burst = 0.0);

  Limits(Limits&&) noexcept = default;
  Limits& operator=(Limits&&) noexcept = default;
  Limits(const Limits&) = delete;
  Limits& operator=(const Limits&) = delete;

  throttle::Limiter& limiter(Route route) noexcept { return limiters_[RouteIndex(route)]; }
  const throttle::Limiter& limiter(Route route) const noexcept { return limiters_[RouteIndex(route)]; }

  /// 在某一路上扣 `bytes` 字节的实时档额度；返回实际放行的字节（可能少于 `bytes`）。
  std::size_t TryTake(Route route, std::size_t bytes, std::uint64_t now_nanos);
  /// 某一路上凑够 `bytes` 还要等多久；0 = 现在就能走。
  std::uint64_t NanosUntil(Route route, std::size_t bytes, std::uint64_t now_nanos) const;
  /// 取消路径还款。
  void Refund(Route route, std::size_t bytes, std::uint64_t now_nanos);

 private:
  Limits(throttle::Limiter upload, throttle::Limiter download, throttle::Limiter origin) noexcept;

  throttle::Limiter limiters_[kRouteCount];
};

// ---------------------------------------------------------------------------
// 票据
// ---------------------------------------------------------------------------

/// 验证器给出的票据声明。哪些字段"必须对得上"由验证器自己决定；服务器只做三件它必须做的：
/// 过期检查、`peer` 绑定（非空时）、`id` 的一次性兑现（非空时）。
struct Ticket {
  /// 票据唯一标识（一次性兑现的键）。空 = 不检查重放（例如短 TTL 的会话票据）。
  std::string id;
  /// 票据归属的请求方；空 = 不限定。
  std::string peer;
  /// 绑定的块（`bind_group` 为真时要求请求的 group 与之一致）。
  Group group = 0;
  bool bind_group = false;
  /// 过期时间（Unix 秒）；0 = 不检查（由验证器负责）。
  std::int64_t expires_unix = 0;
};

/// 票据验证器接口。用户可用 `signaling::TicketSigner`（HMAC-SHA256）适配一层：
/// `Verify()` 解出 `TicketClaims`，映射成这里的 `Ticket`（`id` 可取票据原文的哈希）。
class TicketValidator {
 public:
  virtual ~TicketValidator() = default;
  /// 有效返回 `Ticket`；无效返回 `UV_EACCES`（签名/过期）或 `UV_EPROTO`（结构坏）。
  virtual Result<Ticket> Validate(std::string_view ticket, std::int64_t now_unix) = 0;
};

// ---------------------------------------------------------------------------
// 服务端
// ---------------------------------------------------------------------------

struct ServerOptions {
  /// 每个对端同时在服务的请求数上限（`EnsurePeerCapacity` 用它挡并发的快对端）。
  std::uint32_t max_inflight_per_peer = 4;
  /// 全部对端合计在途上限；0 = 不限。
  std::uint32_t max_inflight_total = 0;
  /// 单片字节上限；超了返回 `UV_EFBIG`（不是 `UV_ENOMEM`：调用方该改请求，不是该等内存）。
  std::uint64_t max_piece_bytes = 8ull << 20;
  /// 是否要求票据。关掉它只在"内网、由别处鉴权"的部署里合理。
  bool require_ticket = true;
  /// 一次性票据台账的上限（条）；超了先扔最老的。
  std::size_t max_ledger = 65536;
};

struct ServerStats {
  std::uint64_t requests = 0;         ///< `Begin` 次数
  std::uint64_t served = 0;           ///< 成功返回的片数
  std::uint64_t bytes_served = 0;
  std::uint64_t denied_ticket = 0;    ///< 无票据 / 验证失败 / peer 或 group 不符
  std::uint64_t denied_expired = 0;   ///< 票据过期
  std::uint64_t replays = 0;          ///< 一次性票据被重复兑现
  std::uint64_t denied_quota = 0;     ///< 对端配额或全局在途上限
  std::uint64_t denied_resource = 0;  ///< `::uvpp::resource::Registry` 拒绝
  std::uint64_t not_ready = 0;        ///< 块还在 `kPartial`（`UV_EAGAIN`）
  std::uint64_t not_found = 0;        ///< 块或片不存在（`UV_ENOENT`）
  std::uint64_t too_large = 0;        ///< 单片超过 `max_piece_bytes`
  std::uint64_t throttled = 0;        ///< 上行限速说"现在不行"
};

struct Request {
  std::string peer;
  std::string ticket;
  Group group = 0;
  /// `hex(sha256(file_id))`，64 位小写 hex；与 `group` 组成 `BlockKey`。
  std::string file_id_sha256_hex;
  Index index = 0;
  std::uint64_t now_nanos = 0;
  std::int64_t now_unix = 0;
};

class Server;

/// 一个在途服务名额。析构即归还：对端配额、全局计数、`::uvpp::resource::Slot`。
class Lease {
 public:
  Lease() = default;
  Lease(Lease&& other) noexcept;
  Lease& operator=(Lease&& other) noexcept;
  Lease(const Lease&) = delete;
  Lease& operator=(const Lease&) = delete;
  ~Lease();

  /// 真的去读这一片（仍然只读 `kSealed`），并走上行限速。
  Result<std::vector<std::byte>> Read();
  /// 主动归还（幂等）。
  void Release() noexcept;
  bool held() const noexcept { return server_ != nullptr; }
  const std::string& peer() const noexcept { return peer_; }

 private:
  friend class Server;
  Server* server_ = nullptr;
  std::string peer_;
  block::BlockKey key_{};
  Index index_ = 0;
  std::uint64_t now_nanos_ = 0;
  ::uvpp::resource::Slot slot_;
};

class Server {
 public:
  /// `validator` 在 `require_ticket` 为真时不能为空；`registry` 与 `limits` 可为空（不启用）。
  Server(block::Store& store, TicketValidator* validator = nullptr, ServerOptions options = {},
         ::uvpp::resource::Registry* registry = nullptr, Limits* limits = nullptr);

  const ServerOptions& options() const noexcept { return options_; }
  const ServerStats& stats() const noexcept { return stats_; }
  void ResetStats() noexcept { stats_ = ServerStats{}; }

  /// 开始服务一片：票据 → 配额 → 资源名额。失败分别对应 `UV_EACCES` / `UV_EBUSY` / `UV_EMFILE`。
  Result<Lease> Begin(const Request& request);

  /// 一步到位：`Begin` + `Read`。等价于"取一片就走"。
  Result<std::vector<std::byte>> Serve(const Request& request);

  /// 某对端当前在途数；全部在途数。
  std::uint32_t PeerInflight(std::string_view peer) const;
  std::uint32_t TotalInflight() const noexcept { return total_inflight_; }
  /// 台账里已兑现的票据数（观测）。
  std::size_t LedgerSize() const noexcept { return ledger_.size(); }

 private:
  friend class Lease;
  void ReleaseLease(const std::string& peer, ::uvpp::resource::Slot slot) noexcept;
  /// 一次性票据登记；返回 false = 重放。
  bool RecordTicket(const std::string& id, std::int64_t now_unix);

  block::Store* store_;
  TicketValidator* validator_;
  ServerOptions options_;
  ::uvpp::resource::Registry* registry_;
  Limits* limits_;
  ServerStats stats_;

  std::unordered_map<std::string, std::uint32_t> peer_inflight_;
  std::uint32_t total_inflight_ = 0;

  std::unordered_set<std::string> ledger_;
  std::deque<std::string> ledger_order_;
};

// ---------------------------------------------------------------------------
// 实现（header-only：只有状态机与判断，没有平台代码）
// ---------------------------------------------------------------------------

inline const char* Name(Route route) noexcept {
  switch (route) {
    case Route::kUpload:
      return "upload";
    case Route::kDownload:
      return "download";
    case Route::kOrigin:
      return "origin";
  }
  return "unknown";
}

inline Result<Limits> Limits::Create(double upload_bps, double download_bps, double origin_bps,
                                     double burst) {
  const double rates[kRouteCount] = {upload_bps, download_bps, origin_bps};
  const auto make = [&](std::size_t i) -> Result<throttle::Limiter> {
    throttle::Options options;
    options.rate_per_second = rates[i];
    options.burst = burst;
    options.share = {0.70, 0.25, 0.05};
    options.background_borrows = false;
    return throttle::Limiter::Create(options, 0);
  };
  Result<throttle::Limiter> up = make(0);
  if (!up) return Error(up.error());
  Result<throttle::Limiter> down = make(1);
  if (!down) return Error(down.error());
  Result<throttle::Limiter> origin = make(2);
  if (!origin) return Error(origin.error());
  return Limits(std::move(up.value()), std::move(down.value()), std::move(origin.value()));
}

inline Limits::Limits(throttle::Limiter upload, throttle::Limiter download,
                      throttle::Limiter origin) noexcept
    : limiters_{std::move(upload), std::move(download), std::move(origin)} {}

inline std::size_t Limits::TryTake(Route route, std::size_t bytes, std::uint64_t now_nanos) {
  return limiters_[RouteIndex(route)].TryTake(throttle::Priority::kHigh, bytes, now_nanos);
}

inline std::uint64_t Limits::NanosUntil(Route route, std::size_t bytes,
                                        std::uint64_t now_nanos) const {
  return limiters_[RouteIndex(route)].NanosUntil(throttle::Priority::kHigh, bytes, now_nanos);
}

inline void Limits::Refund(Route route, std::size_t bytes, std::uint64_t now_nanos) {
  limiters_[RouteIndex(route)].Refund(throttle::Priority::kHigh, bytes, now_nanos);
}

inline Server::Server(block::Store& store, TicketValidator* validator, ServerOptions options,
                      ::uvpp::resource::Registry* registry, Limits* limits)
    : store_(&store),
      validator_(validator),
      options_(options),
      registry_(registry),
      limits_(limits) {
  // 一次性票据台账的上限为 0 时取默认：0 在这里不是"不限"，是"没设"。
  if (options_.max_ledger == 0) {
    options_.max_ledger = 65536;
  }
}

inline bool Server::RecordTicket(const std::string& id, std::int64_t /*now_unix*/) {
  if (!ledger_.insert(id).second) {
    return false;
  }
  ledger_order_.push_back(id);
  while (ledger_order_.size() > options_.max_ledger) {
    ledger_.erase(ledger_order_.front());
    ledger_order_.pop_front();
  }
  return true;
}

inline Result<Lease> Server::Begin(const Request& request) {
  ++stats_.requests;

  block::BlockKey key;
  if (request.file_id_sha256_hex.size() != block::kBidHexChars) {
    ++stats_.not_found;
    return Error(UV_ENOENT);
  }
  std::copy(request.file_id_sha256_hex.begin(), request.file_id_sha256_hex.end(),
            key.file_id_sha256_hex.begin());
  key.block_id = request.group;

  if (options_.require_ticket) {
    if (validator_ == nullptr || request.ticket.empty()) {
      ++stats_.denied_ticket;
      return Error(UV_EACCES);
    }
    Result<Ticket> verified = validator_->Validate(request.ticket, request.now_unix);
    if (!verified) {
      ++stats_.denied_ticket;
      return Error(verified.error());
    }
    const Ticket& ticket = verified.value();
    if (!ticket.peer.empty() && ticket.peer != request.peer) {
      ++stats_.denied_ticket;
      return Error(UV_EACCES);
    }
    if (ticket.bind_group && ticket.group != request.group) {
      ++stats_.denied_ticket;
      return Error(UV_EACCES);
    }
    if (ticket.expires_unix != 0 && request.now_unix > ticket.expires_unix) {
      ++stats_.denied_expired;
      return Error(UV_EACCES);
    }
    if (!ticket.id.empty() && !RecordTicket(ticket.id, request.now_unix)) {
      ++stats_.replays;
      return Error(UV_EACCES);
    }
  }

  // 对端配额：先用便宜的内存判断挡掉绝大多数，再动资源登记表。
  const auto found = peer_inflight_.find(request.peer);
  const std::uint32_t peer_now = found == peer_inflight_.end() ? 0 : found->second;
  if (options_.max_inflight_per_peer != 0 && peer_now >= options_.max_inflight_per_peer) {
    ++stats_.denied_quota;
    return Error(UV_EBUSY);
  }
  if (options_.max_inflight_total != 0 && total_inflight_ >= options_.max_inflight_total) {
    ++stats_.denied_quota;
    return Error(UV_EBUSY);
  }

  ::uvpp::resource::Slot slot;
  if (registry_ != nullptr) {
    // 一个在途请求 = 一个正在服务它的协程帧。四类桶是清单定的，不为它单开第五类。
    Result<::uvpp::resource::Slot> reserved = registry_->Reserve(::uvpp::resource::Kind::kCoroutine, request.peer);
    if (!reserved) {
      ++stats_.denied_resource;
      return Error(reserved.error());
    }
    slot = std::move(reserved.value());
  }

  peer_inflight_[request.peer] = peer_now + 1;
  ++total_inflight_;

  Lease lease;
  lease.server_ = this;
  lease.peer_ = request.peer;
  lease.key_ = key;
  lease.index_ = request.index;
  lease.now_nanos_ = request.now_nanos;
  lease.slot_ = std::move(slot);
  return lease;
}

inline void Server::ReleaseLease(const std::string& peer, ::uvpp::resource::Slot /*slot*/) noexcept {
  // slot 的析构（形参在函数返回时）自己会向 Registry 归还，这里只管计数器。
  const auto it = peer_inflight_.find(peer);
  if (it != peer_inflight_.end()) {
    if (it->second > 1) {
      --it->second;
    } else {
      peer_inflight_.erase(it);  // 归零就删，否则一个对端一个键会把表撑成对端数量的函数
    }
  }
  if (total_inflight_ > 0) {
    --total_inflight_;
  }
}

inline std::uint32_t Server::PeerInflight(std::string_view peer) const {
  const auto it = peer_inflight_.find(std::string(peer));
  return it == peer_inflight_.end() ? 0 : it->second;
}

inline Result<std::vector<std::byte>> Server::Serve(const Request& request) {
  Result<Lease> lease = Begin(request);
  if (!lease) {
    return Error(lease.error());
  }
  return lease.value().Read();
}

inline Lease::Lease(Lease&& other) noexcept
    : server_(other.server_),
      peer_(std::move(other.peer_)),
      key_(other.key_),
      index_(other.index_),
      now_nanos_(other.now_nanos_),
      slot_(std::move(other.slot_)) {
  other.server_ = nullptr;
}

inline Lease& Lease::operator=(Lease&& other) noexcept {
  if (this != &other) {
    Release();
    server_ = other.server_;
    peer_ = std::move(other.peer_);
    key_ = other.key_;
    index_ = other.index_;
    now_nanos_ = other.now_nanos_;
    slot_ = std::move(other.slot_);
    other.server_ = nullptr;
  }
  return *this;
}

inline Lease::~Lease() { Release(); }

inline void Lease::Release() noexcept {
  if (server_ == nullptr) {
    return;
  }
  Server* server = server_;
  server_ = nullptr;
  ::uvpp::resource::Slot slot = std::move(slot_);
  server->ReleaseLease(peer_, std::move(slot));
}

inline Result<std::vector<std::byte>> Lease::Read() {
  if (server_ == nullptr) {
    return Error(UV_EINVAL);
  }
  Server& server = *server_;
  // 1) 只服务已封块。判状态用 store 的公开快照，错误分类才准（not_ready vs not_found）。
  Result<block::Info> info = server.store_->Get(key_.ToBid());
  if (!info) {
    ++server.stats_.not_found;
    return Error(UV_ENOENT);
  }
  // 2) 读片。非已封/不存在的片在这里也会再被 store 挡一次（双保险）。
  Result<std::vector<std::byte>> data = server.store_->Read(key_, index_);
  if (!data) {
    if (data.error() == UV_EAGAIN) {
      ++server.stats_.not_ready;
    } else if (data.error() == UV_ENOENT) {
      ++server.stats_.not_found;
    }
    return Error(data.error());
  }
  // 3) 单片上限。
  if (server.options_.max_piece_bytes != 0 && data.value().size() > server.options_.max_piece_bytes) {
    ++server.stats_.too_large;
    return Error(UV_EFBIG);
  }
  // 4) 上行限速：先问"现在能不能整片放行"，能才扣。整片放行避免"读了一半卡住"。
  if (server.limits_ != nullptr) {
    const std::size_t bytes = data.value().size();
    if (server.limits_->NanosUntil(Route::kUpload, bytes, now_nanos_) > 0) {
      ++server.stats_.throttled;
      return Error(UV_EAGAIN);
    }
    (void)server.limits_->TryTake(Route::kUpload, bytes, now_nanos_);
  }
  ++server.stats_.served;
  server.stats_.bytes_served += data.value().size();
  return data;
}

}  // namespace pcdn
}  // namespace uvpp
