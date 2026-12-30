// uvpp - store::redis Connection: one exclusive, loop-affine RESP2 connection.
//
// SPDX-License-Identifier: MIT
//
// A Connection is the smallest unit that owns a byte stream: exactly one batch
// of commands may be in flight at a time (a second caller gets `UV_EBUSY`;
// concurrency is the pool's job), and create/use/close all happen on the
// stream's loop thread. There is no background read loop: every operation is
// "write, then read until the reply is complete" inside the calling coroutine,
// so nothing can steal a reply from under the caller.
//
// Error model (two layers, never mixed):
//  * transport / protocol failure  -> `Result::error() < 0` and the connection
//    is poisoned + closed (`UV_ETIMEDOUT`, `UV_ECANCELED`, `UV_EPROTO`,
//    `UV_EMSGSIZE`, `UV_EOF`, `UV_ECONNRESET`, ...). Once that happens the
//    connection is never reusable: a half-read reply may still be in the
//    decoder, and reusing it would silently shift every later reply.
//  * Redis error reply (`-ERR ...`) -> a *value*: `Result` holds a `Reply` with
//    `type() == kError`; the frame boundary is intact, the connection stays
//    healthy. `Classify()` turns the text into an `ErrorKind`.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uv.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_resp.h>
#include <uvpp/core/endpoint.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {

class Loop;
class TlsContext;

namespace store {
namespace redis {

/// TLS knobs for `Connection::Dial`.
///
/// |context| is created once by the caller (Client / Pool) and reused across
/// connections - building an SSL_CTX re-parses the trust store and is not
/// per-connection work. When null and `enabled` is true, Dial builds a default
/// client context (role kClient, peer verification on) for that one call.
///
/// There is deliberately no "allow plaintext" fallback: when uvpp was built
/// with `UVPP_TLS=OFF`, `Dial` with `enabled == true` returns `UV_ENOTSUP`
/// before touching the network instead of silently speaking cleartext.
struct TlsOptions {
  bool enabled = false;
  /// SNI / certificate name to check. Dial does not guess it from the IP
  /// endpoint; the caller (which knows the host name) fills it in.
  std::string server_name;
  std::shared_ptr<TlsContext> context;
};

using TlsConfig [[deprecated("use TlsOptions")]] = TlsOptions;

class Timeout;
class RedirectDialer;

// ---------------------------------------------------------------------------
// Pipeline result model + slot cache (任务书 §10)
// ---------------------------------------------------------------------------

/// 一条命令在 pipeline 里的最终结局。
///
/// 两层错误不混：
///  * `error != 0`：这条没拿到最终回复（重放阶段拨号失败、重放传输错、ASKING 被拒等），
///    `reply` 为空（`kNil`）。
///  * `error == 0`：`reply` 是服务器最后一次回复，可能仍是 `-MOVED`/`-ASK`（重定向额度
///    用尽、没有拨号器、端点不可解析）、`-CROSSSLOT`、`-TRYAGAIN` 或其它 `-ERR`。
struct UVPP_API CommandOutcome {
  Reply reply;                 ///< 最终结果
  int error = 0;               ///< 0 表示这条拿到了完整 reply
  std::uint8_t redirects = 0;  ///< 实际执行的重定向重放次数（0..max_redirects）
  bool redelivered = false;    ///< 是否重放过（== redirects > 0）
};

/// 整批的结局。`outcomes.size() == commands.size()` 且顺序严格对应输入。
struct UVPP_API BatchResult {
  std::vector<CommandOutcome> outcomes;
  std::uint32_t moved = 0;       ///< 本批收到的 `-MOVED` 回复条数（每次观察都计）
  std::uint32_t ask = 0;         ///< 本批收到的 `-ASK` 回复条数
  std::uint32_t cross_slot = 0;  ///< 本批收到的 `-CROSSSLOT` 回复条数
};

/// Pipeline 的行为旋钮。前两项来自任务书 §10.2；后两项是本模块的接线口
/// （任务书 §10.4：slot 缓存由 Client 持有，Pool 与 Connection 共享；重定向目标
/// 需要"新建或从池取连接"）。
struct UVPP_API PipelineOptions {
  /// 单条命令最多被重定向重放的次数（0 = 不重放，`-MOVED`/`-ASK` 作为最终回复返回）。
  std::uint8_t max_redirects = 2;
  /// 单批写出的字节上限；超过就切下一批。0 = 不按大小切批。
  /// 单条命令本身超过上限时仍单独成批 —— 命令永远不拆。
  std::size_t max_batch_bytes = 1u << 20;
  /// 共享的 slot 表；为空表示不学习。收到 `-MOVED` 且端点可解析时 `Set(slot, target)`；
  /// `-ASK` 是临时目标，不写表。
  std::shared_ptr<class SlotCache> slots;
  /// 重定向时用来取得目标端点连接（新建或从池取）。为空表示不重放：`-MOVED`/`-ASK`
  /// 作为该条的最终回复返回（`error == 0`、`reply.IsError()`），绝不猜测目标明文重拨。
  RedirectDialer* dialer = nullptr;
};

/// slot -> 端点缓存（任务书 §10.4）。不预取 `CLUSTER SLOTS`，只做被动学习；
/// 槽位数是常数（16384），所以不用 LRU。单 loop 使用，不加锁。
class UVPP_API SlotCache {
 public:
  static constexpr std::size_t kSlotCount = 16384;
  static constexpr std::size_t kDefaultCapacity = kSlotCount;

  explicit SlotCache(std::size_t capacity = kDefaultCapacity) : capacity_(capacity) {}

  /// slot 超出 0..16383 或不在表里 -> nullopt。
  std::optional<Endpoint> Lookup(std::uint16_t slot) const {
    if (slot >= kSlotCount) return std::nullopt;
    const auto it = entries_.find(slot);
    if (it == entries_.end()) return std::nullopt;
    return it->second;
  }

  /// 新条目且表已满（capacity 小于 16384 时才可能）时忽略：已有的学习结果不丢。
  void Set(std::uint16_t slot, Endpoint endpoint) {
    if (slot >= kSlotCount) return;
    const auto it = entries_.find(slot);
    if (it != entries_.end()) {
      it->second = endpoint;
      return;
    }
    if (entries_.size() >= capacity_) return;
    entries_.emplace(slot, endpoint);
  }

  void Invalidate(std::uint16_t slot) {
    if (slot >= kSlotCount) return;
    entries_.erase(slot);
  }

  /// 整个拓扑作废（连接失败 / slot 表失效时由 Client 调用；v1 用「全清」代替按端点反向索引）。
  void Clear() { entries_.clear(); }
  std::size_t size() const noexcept { return entries_.size(); }
  std::size_t capacity() const noexcept { return capacity_; }

 private:
  std::unordered_map<std::uint16_t, Endpoint> entries_;
  std::size_t capacity_;
};

/// 解析 `-MOVED`/`-ASK` 错误行里的 `<host:port>` 为目标端点。
///
///  * `":7001"`（空 host）：沿用 |source|（收到回复的连接对端）的地址，只换端口；
///  * `"127.0.0.1:7001"` / `"[::1]:7001"`：IP 字面量直接解析；
///  * hostname（`redis-1.cluster:6379`）、无方括号的 `"::1:7001"`、缺端口、端口为 0
///    或 > 65535、带前导零的端口：一律 false —— 本模块不在这里做 DNS，调用方按
///    「不可重放的重定向」处理（回复原样返回）。
/// 失败时 |out| 不变。
inline bool ParseRedirectEndpoint(std::string_view text, const Endpoint& source, Endpoint* out) {
  if (out == nullptr || text.empty()) return false;
  const std::size_t colon = text.rfind(':');
  if (colon == std::string_view::npos) return false;
  const std::string_view host = text.substr(0, colon);
  const std::string_view port_text = text.substr(colon + 1);
  if (port_text.empty() || port_text.size() > 5 || port_text.front() == '0') return false;
  std::uint32_t port = 0;
  for (const char c : port_text) {
    if (c < '0' || c > '9') return false;
    port = port * 10 + static_cast<std::uint32_t>(c - '0');
  }
  if (port == 0 || port > 65535) return false;

  std::string candidate;
  if (host.empty()) {
    if (!source.valid()) return false;
    candidate = source.ToString();  // "1.2.3.4:port" 或 "[::1]:port"
    const std::size_t base_colon = candidate.rfind(':');
    if (base_colon == std::string::npos) return false;
    candidate.resize(base_colon + 1);
    candidate.append(port_text.data(), port_text.size());
  } else {
    const bool bracketed = host.front() == '[';
    if (!bracketed && host.find(':') != std::string_view::npos) return false;
    candidate.assign(text.data(), text.size());
  }
  Endpoint parsed;
  if (Endpoint::Parse(candidate.c_str(), 0, &parsed) != 0 || !parsed.valid()) return false;
  *out = parsed;
  return true;
}

/// An owned RESP2 connection. Not copyable, not movable (it is held through
/// `std::shared_ptr`; `enable_shared_from_this` is kept for future keepalive /
/// pipeline helpers).
class UVPP_API Connection final : public std::enable_shared_from_this<Connection> {
 public:
  struct Options {
    /// ACL user name. Empty means "no user": AUTH sends only the password.
    std::string user;
    /// Empty means "no AUTH step at all".
    std::string password;
    /// Database index; only sent when != 0. A negative value is `UV_EINVAL`.
    int db = 0;
    /// CLIENT SETNAME value; empty skips the step. A server rejection is not
    /// fatal (old servers lack the subcommand): it bumps `setname_failures()`
    /// and the handshake continues.
    std::string client_name;
    /// Per-Execute deadline (AUTH is not covered by it: handshake time belongs
    /// to the caller's connect budget). `<= 0` disables the internal timer and
    /// the call is bounded only by the caller's CancelToken.
    std::chrono::milliseconds command_timeout{3000};
    Limits limits{};
    /// Pipeline() 的默认旋钮（重定向额度、切批大小、共享 slot 表、重定向拨号器）。
    PipelineOptions pipeline{};
  };

  struct DialOptions {
    /// Covers TCP connect + TLS handshake (not the Redis Handshake(): the
    /// caller arms its own connect budget around Dial + Handshake, so the two
    /// share one deadline). `<= 0` disables the internal timer.
    std::chrono::milliseconds connect_timeout{3000};
    TlsOptions tls{};
  };

  /// |stream| must already be connected (plain TCP, or a TLS stream whose
  /// handshake already completed). Connection never dials: use Dial() for that.
  /// Returns `UV_EINVAL` for a null stream, a stream without a loop (the
  /// timeout machinery needs one), a negative db or a negative timeout.
  static Result<std::shared_ptr<Connection>> Create(std::shared_ptr<Stream> stream, Options options);

  /// TCP connect (+ optional TLS handshake) + Create(). Does NOT run the Redis
  /// handshake: call Handshake() next. `UV_ENOTSUP` when TLS is requested but
  /// uvpp was built without `UVPP_TLS`.
  /// (No default for |dial|: GCC 11 rejects a defaulted nested aggregate whose
  /// members have NSDMIs before the enclosing class is complete.)
  static Task<Result<std::shared_ptr<Connection>>> Dial(Loop* loop, Endpoint endpoint, Options options,
                                                        DialOptions dial, CancelToken token = {});

  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  /// AUTH [user] password -> SELECT db -> CLIENT SETNAME name, strictly in
  /// that order, each waiting for its reply. RESP2 only: HELLO is never sent
  /// (HELLO 2 is unknown on Redis 5, HELLO 3 switches to RESP3 which this
  /// decoder does not speak).
  ///
  /// No internal timer: the token is the only deadline (the Client arms
  /// connect_timeout around Dial + Handshake). Calling it twice is an
  /// idempotent success; calling it while another operation is in flight is
  /// `UV_EBUSY`.
  ///
  /// Failures close and poison the connection:
  ///  * AUTH rejected with an auth-kind error (WRONGPASS / NOAUTH / NOPERM) ->
  ///    `UV_EACCES`; any other error reply to AUTH / CLIENT SETNAME ->
  ///    `UV_EPROTO`;
  ///  * SELECT rejected -> `UV_EINVAL` (a configured db that the server
  ///    refuses is a configuration error, never silently ignored);
  ///  * transport / protocol / timeout / cancel -> that error.
  Task<Result<void>> Handshake(CancelToken token = {});

  /// One command -> one reply, bounded by `Options::command_timeout` and
  /// |token|. Returns `UV_EBUSY` when an operation is already in flight or the
  /// connection is poisoned/closed, `UV_EPROTO` before Handshake() succeeded,
  /// `UV_EINVAL` for an empty command.
  ///
  /// A Redis `-ERR ...` comes back as a value (`reply.IsError()`), not as an
  /// error. Any transport/protocol/deadline/cancel failure returns an error
  /// and leaves the connection poisoned + closed. Extra bytes arriving after
  /// the reply frame are a protocol violation (the stream is out of sync):
  /// `UV_EPROTO` + poison + close.
  Task<Result<Reply>> Execute(const Command& command, CancelToken token = {});

  /// 一批命令一次写出（按 `PipelineOptions::max_batch_bytes` 切批后逐批单写），按到达
  /// 顺序收集回复：RESP2 pipeline 没有关联 id，第 N 条回复帧就是第 N 条命令的回复。
  ///
  /// 重定向按条处理（任务书 §10.3，绝不存在整批重发路径）：
  ///  * `-MOVED`：更新 slot 缓存，把**该条**重放到目标端点；
  ///  * `-ASK`：把**该条**重放到目标端点，重放前先发 `ASKING`，且二者拼进同一次写
  ///    （逐字节相邻，中间不可能插别的命令）；
  ///  * `-CROSSSLOT` / `-TRYAGAIN` / `-CLUSTERDOWN` / 其它 `-ERR`：不重试，作为该条最终回复；
  ///  * 重放次数超过 `max_redirects`：该条以最后一次重定向回复告终（`reply.IsError()`）；
  ///  * 重放阶段失败（拨号失败 / ASKING 非 +OK / 目标连接传输错）：只该条 `error != 0`，
  ///    其它条目不受影响；本连接的整批期限到点或被父 token 取消则整批返回错误。
  ///
  /// 返回 `UV_EBUSY`（已有操作在途或已 Poison）、`UV_EPROTO`（未握手）、`UV_EINVAL`
  /// （任一命令 `argc == 0`）。空命令列表返回空 `BatchResult`（不写任何字节）。
  /// 传输失败 / 协议错 / 期限到点 / 取消：`Result` 返回错误，`outcomes` 不返回半成品，
  /// 本连接 Poison + Close。
  Task<Result<BatchResult>> Pipeline(std::span<const Command> commands, CancelToken token = {});
  /// 同上，但使用显式 |options| 而不是 `Options::pipeline`。
  Task<Result<BatchResult>> Pipeline(std::span<const Command> commands, const PipelineOptions& options,
                                     CancelToken token = {});

  // -------------------------------------------------------------------------
  // 订阅态钩子（任务书 §12；只由 store::redis::Subscriber 使用）
  // -------------------------------------------------------------------------
  //
  // 一条订阅连接同时承载命令确认与服务器推送，不能再走 request/reply 的
  // Execute/Pipeline。进入订阅态后这两者一律 `UV_EBUSY`；Subscriber 改用下面
  // 三个受控入口：写一条命令不读回复、读一帧不写、以及状态查询。

  /// 进入订阅态（幂等）。要求已握手、空闲、未 Poison；否则 `UV_EBUSY`/`UV_EPROTO`。
  Result<void> EnterSubscriberMode();

  /// 是否已进入订阅态。
  bool subscriber_mode() const noexcept { return subscriber_mode_; }

  /// 订阅态写一条命令（不读回复）。只能在本连接已进入订阅态时调用（否则 `UV_EPROTO`）；
  /// 空闲性、编码、`command_timeout` 与 token 规则同 Execute；任何失败 Poison + Close。
  Task<Result<void>> SubscriberWrite(const Command& command, CancelToken token = {});

  /// 订阅态读一帧（不写）。超时/取消不改连接状态（Reader 保留已收半帧，下一次可继续读完），
  /// 其它传输/协议错误 Poison + Close。仅订阅态可用（否则 `UV_EPROTO`）。
  Task<Result<Reply>> SubscriberRead(CancelToken token = {});

  /// Handshake completed, not poisoned, and the underlying stream still open.
  bool healthy() const noexcept;

  /// Marks the connection unusable without closing it (pool drops it instead
  /// of returning it to the idle list).
  void Poison() noexcept;

  /// Idempotent; fails pending stream operations.
  void Close() noexcept;

  /// The peer address for slot tables and logs (empty when the transport has
  /// none, e.g. MockStream).
  Endpoint endpoint() const noexcept;
  Loop* loop() const noexcept;

  /// How many times the server rejected CLIENT SETNAME during Handshake.
  std::uint32_t setname_failures() const noexcept { return setname_failures_; }

 private:
  Connection(std::shared_ptr<Stream> stream, Options options);

  /// Write |request| once, then read chunks until exactly one reply frame is
  /// complete. Never touches poisoned_/busy_/stream close: the caller owns the
  /// policy (Execute/Handshake must poison + close on any error).
  Task<Result<Reply>> Exchange(std::string_view request, const Timeout& timeout);

  /// Write |request| once, then read until |reply_count| replies are complete, in
  /// arrival order, and nothing else is left in the decoder (`UV_EPROTO` if there
  /// is). Does not touch busy_/poisoned_/stream close: the caller owns the policy.
  Task<Result<std::vector<Reply>>> ExchangeFrames(std::string_view request, std::size_t reply_count,
                                                  const Timeout& timeout);

  /// Replay |command| on |target| (a healthy, handshaken connection whose busy_
  /// the caller has claimed). `with_asking` prepends ASKING to the same write so
  /// the two frames are byte-adjacent. Reads 1 or 2 replies and returns the
  /// command's reply. Any failure poisons + closes |target|.
  Task<Result<Reply>> ReplayOn(Connection* target, const Command& command, bool with_asking,
                               const Timeout& timeout);

  std::shared_ptr<Stream> stream_;
  Options options_;
  Reader reader_;
  bool handshaken_ = false;
  bool busy_ = false;
  bool poisoned_ = false;
  bool subscriber_mode_ = false;
  std::uint32_t setname_failures_ = 0;
};

/// 重定向目标端点 → 可用连接 的接线口（任务书 §10.3「新建或从池取连接」）。
///
/// 契约：`Open()` 返回一个**已连接、已完成 Redis 握手、健康且空闲**的 `Connection`，
/// 其 loop 必须与发起 Pipeline 的连接相同；失败返回负错误码。`Pipeline` 在本批内按端点
/// 复用 `Open()` 的结果，调用结束时释放（引用计数归零即关闭 —— 池在 R5 用自己的实现
/// 把连接收回池里）。
class UVPP_API RedirectDialer {
 public:
  virtual ~RedirectDialer() = default;
  virtual Task<Result<std::shared_ptr<Connection>>> Open(const Endpoint& endpoint, CancelToken token) = 0;
};

/// 默认实现：直接 `Connection::Dial` + `Handshake`（同一条 CancelToken，即 Pipeline 的
/// 剩余期限）。没有池，所以每次 `Open()` 都是新连接。
class UVPP_API DirectDialer final : public RedirectDialer {
 public:
  DirectDialer(Loop* loop, Connection::Options options, Connection::DialOptions dial);
  Task<Result<std::shared_ptr<Connection>>> Open(const Endpoint& endpoint, CancelToken token) override;

 private:
  Loop* loop_;
  Connection::Options options_;
  Connection::DialOptions dial_;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp