// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file security.h
/// @brief 节点 / 索引服务侧安全加固（T8）：ticket nonce 防重放台账、按 key 令牌桶限流、
///        删除命令签名与幂等执行台账。
///
/// 全部是**进程内判定对象**（不含 I/O、不内置密钥），调用方把持久端（Redis / PG）
/// 或本进程内存交给它；签名走 `TicketSignerPort`，与 ticket 签发/验签同一端口。

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>

#include <uvpp/pcdn/resource/data_plane.h>
#include <uvpp/pcdn/resource/query.h>

namespace uvpp {
namespace pcdn {
namespace resource {

// ---------------------------------------------------------------------------
// §12.3 ticket nonce 防重放
// ---------------------------------------------------------------------------

struct UVPP_API NonceCacheOptions {
  /// 台账容量上限；满了淘汰 `expires_at` 最早的一条（不会无限涨内存）。
  std::size_t max_entries = 4096;
  /// 单条 nonce 最大字节数；超长按非法丢弃，防止用超长串把内存撑爆。
  std::size_t max_nonce_bytes = 128;
};

enum class NonceVerdict : std::uint8_t {
  kFresh = 0,   ///< 窗口内首次出现，已记入台账
  kReplay = 1,  ///< 窗口内重复出现
  kExpired = 2, ///< `expires_at <= now_unix`
  kInvalid = 3, ///< 空串 / 超长
};

/// 近期 nonce 台账。同一 nonce 在 `expires_at` 之前第二次出现判重放。
class UVPP_API NonceCache {
 public:
  explicit NonceCache(NonceCacheOptions options = {});

  /// 检查并（当 `kFresh` 时）登记。`expires_at` 使用与 `now_unix` 相同的秒级时钟。
  NonceVerdict Check(std::string_view nonce, std::int64_t now_unix, std::int64_t expires_at);
  /// 主动移出一条（例如签发端回滚）。
  void Forget(std::string_view nonce);
  /// 清掉所有已过期的条目，返回清除条数。
  std::size_t Prune(std::int64_t now_unix);
  std::size_t Size() const noexcept;
  void Clear();

 private:
  struct Entry {
    std::int64_t expires_at = 0;
  };
  NonceCacheOptions options_;
  std::unordered_map<std::string, Entry> entries_;
};

// ---------------------------------------------------------------------------
// §12.2 按客户端 / 节点 / ticket 限流：每 key 一个令牌桶
// ---------------------------------------------------------------------------

struct UVPP_API RateLimitOptions {
  double burst = 100.0;      ///< 桶容量（允许的突发量）
  double per_second = 50.0;  ///< 每秒补充 token 数
  std::size_t max_keys = 4096;  ///< key 上限；超出淘汰最久未用的 key
};

/// 非线程安全（与判定层其它对象一致，由所属 loop 线程串行访问）。
class UVPP_API RateLimiter {
 public:
  explicit RateLimiter(RateLimitOptions options);

  /// `now_ms` 单调毫秒时钟（同一 limiter 用同一时钟源）。`cost <= 0` 恒允许。
  /// 参数非法（`burst <= 0` / `per_second <= 0` / `max_keys == 0`）时恒拒绝（fail-closed）。
  bool Allow(std::string_view key, std::int64_t now_ms, double cost = 1.0);
  void Reset(std::string_view key);
  std::size_t KeyCount() const noexcept;
  void Clear();

 private:
  struct Bucket {
    double tokens = 0.0;
    std::int64_t updated_ms = 0;
    std::list<std::string>::iterator lru;
  };
  RateLimitOptions options_;
  bool valid_ = false;
  std::unordered_map<std::string, Bucket> buckets_;
  std::list<std::string> order_;  // front = 最近使用
};

// ---------------------------------------------------------------------------
// ticket 准入（限流 + 验签/过期/权限 + nonce 去重）
// ---------------------------------------------------------------------------

enum class TicketReject : std::uint8_t {
  kNone = 0,
  kRateLimited = 1,     ///< 触发限流
  kInvalid = 2,         ///< 结构坏 / 签名不符 / nonce 缺失
  kExpired = 3,         ///< 过期（或 `issued_at` 在未来）
  kReplayed = 4,        ///< nonce 在窗口内重复
  kPermissionDenied = 5,  ///< 资源 / block 范围 / 客户端 / 节点 / 权限位不符
};

struct UVPP_API TicketAdmission {
  bool allowed = false;
  Status status = Status::kOk;  ///< 映射到 §3.5 的业务状态码（kOk / 9 / 10 / 11 / 17）
  TicketReject reject = TicketReject::kNone;
  TicketGrant grant;  ///< `allowed == true` 时有效
};

/// 顺序：限流（便宜）→ `VerifyTicket`（验签/过期/权限）→ nonce 去重。
/// 伪造票据在验签就失败，不会污染 nonce 台账。
/// `rate_key` 为空时用 `"ticket"` 作为默认桶名（调用方通常传 client_id / node_id / 来源地址）。
UVPP_API TicketAdmission AdmitTicket(std::string_view ticket, TicketSignerPort& signer,
                                     std::int64_t now_unix, const TicketCheck& check,
                                     NonceCache& nonces, RateLimiter* limiter = nullptr,
                                     std::string_view rate_key = {});

// ---------------------------------------------------------------------------
// §10 / §12.3 删除命令签名与幂等台账
// ---------------------------------------------------------------------------

/// 对删除命令的规范字节（`auth_context` 清空后的 `EncodeDeleteBlockCommandRequest`）签名。
/// 返回值由调用方写入 `request.auth_context` 后随命令下发。
UVPP_API Result<std::string> SignDeleteCommand(const DeleteBlockCommandRequest& request,
                                               TicketSignerPort& signer);

/// 校验 `request.auth_context` 是否是对当前字段的合法签名。
/// 空 `auth_context` 返回 `false`（未签名视作验签失败）；编码/签名器错误原样返回。
UVPP_API Result<bool> VerifyDeleteCommand(const DeleteBlockCommandRequest& request,
                                          TicketSignerPort& signer);

/// `DeleteResult` 的稳定文本名（指标标签 / 日志 / 响应 message 用）。
UVPP_API const char* DeleteResultName(DeleteResult result) noexcept;

/// 幂等台账里一条已执行命令。
struct UVPP_API DeleteCommandRecord {
  std::string fingerprint;  ///< 规范请求字节的 SHA-256 hex（`auth_context` 不计）
  DeleteBlockCommandResponse response;
};

/// 已执行删除命令台账：`command_id` 唯一；同 ID 同内容只执行一次副作用。
class UVPP_API DeleteCommandLedger {
 public:
  explicit DeleteCommandLedger(std::size_t max_entries = 1024);

  /// 未命中返回 `nullptr`。
  const DeleteCommandRecord* Find(std::string_view command_id) const;
  /// 写入一条结果；`command_id` 为空、已存在或 `response.command_id` 不一致返回 `false`。
  bool Record(const DeleteBlockCommandRequest& request,
              const DeleteBlockCommandResponse& response);
  std::size_t Size() const noexcept;
  std::size_t Capacity() const noexcept;
  void Clear();

 private:
  struct Entry {
    DeleteCommandRecord record;
    std::uint64_t seq = 0;
  };
  std::size_t max_entries_;
  std::uint64_t next_seq_ = 0;
  std::unordered_map<std::string, Entry> entries_;
};

struct UVPP_API DeleteCommandOutcome {
  DeleteBlockCommandResponse response;
  bool replayed = false;            ///< 命中台账（同一 `command_id` 已执行过），未再动数据
  bool side_effect_applied = false; ///< 本次确实调用了 `side_effect`
};

/// 幂等执行一条删除/隔离命令。
///
/// 1. `command_id` 为空 → `UV_EINVAL`。
/// 2. 台账命中同 `command_id`：规范指纹一致 → 直接回放上次响应（`replayed = true`，
///    **不调用** `side_effect`）；指纹不一致 → `UV_EEXIST`（同一 ID 被复用成另一条命令）。
/// 3. 未命中：`DecideDelete` → `BuildDeleteResponse`；仅当结果要求动数据
///    （`kQuarantined` / `kDeleted`）时调用 `side_effect`，失败则改报 `kInternalError`
///    且**不写台账**（允许同 ID 重试）。
/// 4. `DeleteSucceeded(result)` 为真的结果写入台账（含 `kNotFound` / `kAlreadyCorrect`，
///    这样重放也不会产生额外副作用）。
UVPP_API Result<DeleteCommandOutcome> ExecuteDeleteCommand(
    const DeleteBlockCommandRequest& request, const DeleteLocalView& local, bool auth_ok,
    std::int64_t now_unix, DeleteCommandLedger& ledger,
    const std::function<Result<void>()>& side_effect = {});

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp