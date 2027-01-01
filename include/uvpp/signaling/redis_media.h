// uvpp - signaling Redis 介质（`sig:session:*` / `sig:conn:*`）。
//
// SPDX-License-Identifier: MIT
//
// 只在 `UVPP_HAS_REDIS=1`（`UVPP_REDIS=ON`）时编译。
//
// 分三层，和 `registry::RedisStore` 同一口径：
//   1. 键与命令形状（`SessionKeys` / `ConnKeys` / 纯函数 `PlanSessionSave()`）；
//   2. `RedisAccessSessionStore` / `RedisConnRegistry` —— argv → `Command` → 执行 → 解析；
//   3. `SignalingRedisExecutor` —— 最窄执行端口，生产实现是 `ClientSignalingRedisExecutor`
//      （一条命令借一次池连接），测试实现是一个记录命令的小假件。
//
// 为什么要有第 3 层：`store::redis::Client` 需要真 Redis 才能跑，而这一层最容易犯的错
// 恰恰是「命令拼错」（TTL 单位、HGETALL 交替、Lua 脚本里 KEYS/ARGV 下标）。有了端口，
// 这些用例在 `UVPP_REDIS=ON` 的构建里不需要任何外部服务就能跑。
//
// 为什么 `sig:conn` 用 Lua：接管判定（读前主 + 写自己）、按 owner 释放（旧连接断开不能删
// 新路由）、只续自己，这三件事都是「读-判-写」，拆成多条命令就有竞态窗口。三段脚本都很短，
// 用 `EVAL` 直接发（不预载 SHA）：命令体量小，省掉 `SCRIPT LOAD`/`NOSCRIPT` 重试路径。

#pragma once

#include <uvpp/core/export.h>

#if UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/access_session.h>
#include <uvpp/signaling/protocol.h>
#include <uvpp/signaling/reliability.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace signaling {

// ---------------------------------------------------------------------------
// 执行端口
// ---------------------------------------------------------------------------

/// 一条命令的执行端口。语义：返回 `Result<Reply>`；Redis 应答是 error 时本层翻成
/// `UV_EIO`，端口本身不解释业务语义。
class UVPP_API SignalingRedisExecutor {
 public:
  virtual ~SignalingRedisExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
};

/// 生产实现：每条命令借一次池连接（`Client::Execute` 自带借还）。
class UVPP_API ClientSignalingRedisExecutor final : public SignalingRedisExecutor {
 public:
  explicit ClientSignalingRedisExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

// ---------------------------------------------------------------------------
// 键
// ---------------------------------------------------------------------------

/// `sig:session:{16 hex}` / `sig:conn:{16 hex}`（PLAN-SIGNALING §14.4）。
///
/// `sig:conn` 与 `sig:route` 必须同 slot（Redis Cluster 下），因此两者都用
/// `{client_hex}` 的 hex 形态做键名——哈希标签本身就是那 16 位 hex，天然同槽。
struct UVPP_API SignalingMediaKeys {
  std::string prefix = "sig";
  /// 会话键（与 `AccessSessionKeys::Session()` 同形，便于两条实现互换）。
  std::string Session(std::uint64_t session_id) const;
  /// 连接身份键。
  std::string Conn(const ClientId& client) const;
  /// `peer_id` → 派生 `ClientId`（SHA-256 前 8 字节）。
  ///
  /// 为什么需要派生：L3 的鉴权只产出 `peer_id`（应用层字符串），access 层没有
  /// `ClientId` 这个概念；而 §14.4 的键形状是 16 位 hex。用稳定哈希派生既保住键形状，
  /// 也保住「同一 peer 的 `sig:conn` 与未来 `sig:route` 同 slot」这条 Cluster 约束
  /// （两者都用同一个派生键）。等 peer→ClientId 台账落地后可整体换成真 id。
  ClientId ClientIdForPeer(std::string_view peer_id) const;
  /// `peer_id` 的连接键（`Conn(ClientIdForPeer(peer_id))`）。
  std::string ConnForPeer(std::string_view peer_id) const;
};

/// `sig:conn` 的 TTL：45 s，心跳续期（PLAN-SIGNALING §14.4）。
inline constexpr std::chrono::milliseconds kConnTtl{45'000};

// ---------------------------------------------------------------------------
// sig:session：Redis 版 `AccessSessionStore`
// ---------------------------------------------------------------------------

/// 一条已经算好 argv 的命令。
///
/// 为什么不直接返回 `store::redis::Command`：它只持有 `string_view`，指向生命周期更长的
/// 字符串；返回值里带着临时量必然悬垂（本轮就踩过：TTL 参数变成空串）。所以计划层先拥有
/// 一份 argv，执行前再用 `ToCommand()` 转成 `Command`——转换发生在 argv 仍活着的栈帧里。
struct UVPP_API PlannedRedisCommand {
  std::vector<std::string> argv;
};

/// 把计划转成可执行命令。`planned` 必须比返回的 `Command` 活得更久。
UVPP_API store::redis::Command ToCommand(const PlannedRedisCommand& planned);

/// 把一条会话记录编成 `EVAL`（HSET 字段 + PEXPIRE）。字段顺序固定，便于抓包对照。
///
/// 值一律是十进制文本 / 原字符串；`token_hash` 已经是 SHA-256 hex，永远不会是明文 token。
UVPP_API PlannedRedisCommand PlanSessionSave(std::string_view key,
                                            const AccessSessionRecord& record,
                                            std::chrono::milliseconds ttl);

/// 解码 `HGETALL` 应答。空数组 = 键不存在 → `UV_ENOENT`（与内存实现的约定一致，L3 靠它
/// 区分「token 过期」与「存储坏了」）；键存在但缺 `session_id` / 字段类型不对 → `UV_EIO`。
UVPP_API Result<AccessSessionRecord> DecodeSessionRecord(const store::redis::Reply& reply);

class UVPP_API RedisAccessSessionStore final : public AccessSessionStore {
 public:
  static std::shared_ptr<RedisAccessSessionStore> CreateWithExecutor(
      std::shared_ptr<SignalingRedisExecutor> executor,
      std::chrono::milliseconds ttl = kAccessSessionTokenTtl);
  /// 便捷形态：内部包一层 `ClientSignalingRedisExecutor`。
  static std::shared_ptr<RedisAccessSessionStore> Create(
      std::shared_ptr<store::redis::Client> client,
      std::chrono::milliseconds ttl = kAccessSessionTokenTtl);

  Task<Result<void>> Save(std::string_view key, const AccessSessionRecord& record) override;
  Task<Result<AccessSessionRecord>> Load(std::string_view key) override;
  Task<Result<void>> Remove(std::string_view key) override;

  const std::chrono::milliseconds& ttl() const noexcept { return ttl_; }

 private:
  RedisAccessSessionStore(std::shared_ptr<SignalingRedisExecutor> executor,
                          std::chrono::milliseconds ttl)
      : executor_(std::move(executor)), ttl_(ttl) {}

  std::shared_ptr<SignalingRedisExecutor> executor_;
  std::chrono::milliseconds ttl_;
};

// ---------------------------------------------------------------------------
// sig:conn：连接身份与 CAS 接管
// ---------------------------------------------------------------------------

/// 一台客户端当前挂在哪条连接上（`sig:conn:{client_hex}` 的字段）。
struct UVPP_API ConnIdentity {
  /// 连接标识（节点内唯一；跨节点由 `node + connection_id` 共同区分）。
  std::string connection_id;
  std::uint64_t session_id = 0;
  /// 所属信令节点 id（`--node-id`）。
  std::string node;
  /// `tls` / `wss` / `quic`，用于排障时分辨接入面。
  std::string transport;
  std::string endpoint_id;
  std::string region;
  /// 写入时刻（毫秒，调用方给，便于统一时钟与测试）。
  std::int64_t updated_ms = 0;
};

/// `Claim()` 的结果：本连接现在是主人，`taken_over` 表示挤掉了一个别人。
struct UVPP_API ConnClaim {
  bool taken_over = false;
  std::string previous_connection_id;
  std::string previous_node;
  std::string previous_session_id;
};

/// 三条 `sig:conn` 脚本的命令计划（对外暴露，便于单测直接断言 KEYS/ARGV 形状）。
UVPP_API PlannedRedisCommand PlanConnClaim(std::string_view key, const ConnIdentity& identity,
                                           std::chrono::milliseconds ttl);
/// 「认领 `sig:conn`」与「写 `sig:route`」合成一条 `EVAL`：`KEYS[1]` 是连接键、
/// `KEYS[2]` 是路由键，两个写要么一起生效要么都不生效（脚本报错时 Redis 不回滚已经执行
/// 的写，但调用方拿到错误就当整段没成功，不会出现"我们以为写进去了"）。
///
/// 为什么必须合成：两条独立命令之间存在"路由生效但租约没生效"的窗口——别的节点按路由把
/// 帧扇到本节点，本节点 `sig:conn` 上却还没有主，于是扇出被判 offline；反过来"租约生效但
/// 路由没写"会让对端一直以为我们不在。窗口只有一次 RTT 宽，但在重连风暴里它天天被撞到。
UVPP_API PlannedRedisCommand PlanConnClaimWithRoute(std::string_view key,
                                                    const ConnIdentity& identity,
                                                    std::chrono::milliseconds ttl,
                                                    std::string_view route_key,
                                                    std::chrono::milliseconds route_ttl);

/// 一次心跳的结果：连接租约续没续上、路由续没续上。
///
/// 两个位必须分开：`connection=false` 说明本连接已被接管（不该再续路由，路由归新主）；
/// `route=false` 说明路由键不在了或被别人占了（我们连接还活着，必须抢回来）。
/// 合成一条命令后，这两个判断来自同一次 Redis 往返，不会出现"租约续上了但路由判定用的是
/// 上一次的结论"这种撕裂。
struct UVPP_API ConnTouch {
  bool connection = false;
  bool route = false;
  bool route_merged = false;  ///< 走的是合并脚本（路由键在 `KEYS[2]`）
  bool ok() const noexcept { return connection && (!route_merged || route); }
};

/// 心跳：续 `sig:conn` 与续 `sig:route` 合成一条 `EVAL`（`KEYS[1]`=连接键、`KEYS[2]`=路由键）。
/// 任一条件不满足就返回 0，不动那条键——两个 CAS 都不做"无条件覆盖"。
UVPP_API PlannedRedisCommand PlanConnTouchWithRoute(std::string_view key,
                                                   std::string_view connection_id,
                                                   std::int64_t now_ms,
                                                   std::chrono::milliseconds ttl,
                                                   std::string_view route_key,
                                                   std::string_view route_node,
                                                   std::chrono::milliseconds route_ttl);
UVPP_API PlannedRedisCommand PlanConnTouch(std::string_view key, std::string_view connection_id,
                                           std::int64_t now_ms, std::chrono::milliseconds ttl);
UVPP_API PlannedRedisCommand PlanConnRelease(std::string_view key, std::string_view connection_id);

/// 连接身份注册表。三件事都必须是原子的（Lua），否则「同 peer 新连接接管」
/// （PLAN-SIGNALING §14.5 验收点 7）在并发重连下必然出竞态。
class UVPP_API RedisConnRegistry {
 public:
  static std::shared_ptr<RedisConnRegistry> CreateWithExecutor(
      std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys = {},
      std::chrono::milliseconds ttl = kConnTtl);
  static std::shared_ptr<RedisConnRegistry> Create(
      std::shared_ptr<store::redis::Client> client, SignalingMediaKeys keys = {},
      std::chrono::milliseconds ttl = kConnTtl);

  /// 认领：写入自己的身份并返回前主（同 slot、单脚本、原子）。
  Task<Result<ConnClaim>> Claim(const ClientId& client, const ConnIdentity& identity);
  /// 认领 + 写路由：一条 `EVAL` 里做完，返回前主（语义同 `Claim`）。
  Task<Result<ConnClaim>> ClaimWithRoute(const ClientId& client, const ConnIdentity& identity,
                                         std::string_view route_key,
                                         std::chrono::milliseconds route_ttl);
  /// 续期：连接租约与路由租约合成一条 `EVAL`。
  Task<Result<ConnTouch>> TouchWithRoute(const ClientId& client, std::string_view connection_id,
                                         std::int64_t now_ms, std::string_view route_key,
                                         std::string_view route_node,
                                         std::chrono::milliseconds route_ttl);
  /// 续期：只有仍是自己时刷新 TTL，返回 `true` 表示续到了（否则已被接管）。
  Task<Result<bool>> Touch(const ClientId& client, std::string_view connection_id,
                           std::int64_t now_ms);
  /// 按 owner 释放：旧连接断开时调用，只有 owner 仍是自己才删键。
  /// 返回 `true` 表示删掉了路由；`false` 表示已被新连接接管（旧断开事件不得删新路由）。
  Task<Result<bool>> ReleaseIfOwner(const ClientId& client, std::string_view connection_id);
  /// 读一眼当前主人（排障与断言用）。
  Task<Result<ConnIdentity>> Lookup(const ClientId& client);

  const SignalingMediaKeys& keys() const noexcept { return keys_; }
  const std::chrono::milliseconds& ttl() const noexcept { return ttl_; }

 private:
  RedisConnRegistry(std::shared_ptr<SignalingRedisExecutor> executor, SignalingMediaKeys keys,
                    std::chrono::milliseconds ttl)
      : executor_(std::move(executor)), keys_(std::move(keys)), ttl_(ttl) {}

  std::shared_ptr<SignalingRedisExecutor> executor_;
  SignalingMediaKeys keys_;
  std::chrono::milliseconds ttl_;
};

// ---------------------------------------------------------------------------
// 连接租约：把「注册/心跳/断开」翻译成 sig:conn 的三段脚本
// ---------------------------------------------------------------------------

struct UVPP_API ConnLeaseOptions {
  std::string node;
  std::string region;
  std::string endpoint_id;
  /// 发生接管时回调（`previous_node` 是前主所在节点）。同一节点内可直接给旧连接发
  /// `KickNotify` 并关掉；跨节点需要别的手段（本节只负责把信息交出去）。
  std::function<void(std::string_view previous_node, std::string_view previous_connection_id)> kick;
  /// 非空且 `route_ttl > 0` 时，`OnRegistered` 走「认领 + 写路由」合并脚本：路由键等于
  /// `route_key_prefix + peer_id`（前缀由上层给，必须与写侧的 `PushDeliveryKeys` 同源）。
  /// 留空 = 只认领（内存写侧、单机部署、以及"不要跨节点路由"的测试）。
  std::string route_key_prefix;
  std::chrono::milliseconds route_ttl{0};

  bool route_merged() const noexcept {
    return !route_key_prefix.empty() && route_ttl.count() > 0;
  }
};

/// 一台客户端在 `sig:conn` 上的租约状态机。薄，但值得单独存在：
/// 它把「什么时候 claim / touch / release」写死在一处，daemon 只负责调它。
class UVPP_API ConnLease {
 public:
  struct Stats {
    std::uint64_t claims = 0;
    std::uint64_t takeovers = 0;
    std::uint64_t touches = 0;
    std::uint64_t touch_misses = 0;   ///< 续期时发现已被接管
    std::uint64_t releases = 0;
    std::uint64_t release_skipped = 0;  ///< 断开时发现已被接管（不得删新路由）
    std::uint64_t route_writes = 0;     ///< 走合并脚本、顺手把 sig:route 写掉的次数
  };

  static std::shared_ptr<ConnLease> Create(std::shared_ptr<RedisConnRegistry> registry,
                                           ConnLeaseOptions options);

  /// 注册成功后调用。接管时（`claim.taken_over`）会触发 `options.kick`。
  Task<Result<ConnClaim>> OnRegistered(std::string_view peer_id, std::string_view connection_id,
                                       std::uint64_t session_id, std::string_view transport,
                                       std::int64_t now_ms);
  /// 心跳成功后调用：只有仍是 owner 才续到 TTL。合并模式下**顺手续路由**，
  /// 返回值里的 `route` 位决定上层是记账（续上了）还是抢回（丢了/被占）。
  Task<Result<ConnTouch>> OnHeartbeat(std::string_view peer_id, std::string_view connection_id,
                                      std::int64_t now_ms);
  /// 连接关闭后调用：只有仍是 owner 才删键。
  Task<Result<bool>> OnClosed(std::string_view peer_id, std::string_view connection_id);

  const Stats& stats() const noexcept { return stats_; }
  const ConnLeaseOptions& options() const noexcept { return options_; }
  /// 认领是否顺手写了路由：真的时候上层**不要**再走写侧那条 `Put`（会白跑一次 SET，
  /// 而且两次写的 TTL 起点不同，续期节奏会打架）。
  bool route_merged() const noexcept { return options_.route_merged(); }
  std::shared_ptr<RedisConnRegistry> registry() const noexcept { return registry_; }

 private:
  ConnLease(std::shared_ptr<RedisConnRegistry> registry, ConnLeaseOptions options)
      : registry_(std::move(registry)), options_(std::move(options)) {}

  std::shared_ptr<RedisConnRegistry> registry_;
  ConnLeaseOptions options_;
  Stats stats_{};
};

// ---------------------------------------------------------------------------
// sig:processed / sig:nonce：异步幂等与防重放
// ---------------------------------------------------------------------------
//
// 为什么另开一个端口而不是实现 `IdempotencyStore`：那个接口是同步的，`Begin()` 会阻塞
// 调用线程等 Redis 往返——在 loop 线程上就是整机卡住。这里改成协程接口，语义与
// `IdempotencyStore` 对齐（`kNew` / `kInFlight` / `kDuplicate`），只是返回值是 `Task`。

struct UVPP_API RedisReliabilityOptions {
  /// 已提交结果保留多久（`sig:processed`），默认 24 h。
  std::chrono::milliseconds processed_ttl{24 * 60 * 60 * 1000};
  /// 占位最长保活（另一次同名请求在这段时间内看到 `kInFlight`）。
  std::chrono::milliseconds in_flight_ttl{30 * 1000};
  /// nonce 记忆窗口（`sig:nonce`），默认 5 min。
  std::chrono::milliseconds nonce_ttl{5 * 60 * 1000};
};

/// 计划层：把「占位/提交/放弃/记 nonce」编成可执行命令（argv 归计划层所有）。
UVPP_API PlannedRedisCommand PlanIdempotencyBegin(std::string_view key,
                                                  std::chrono::milliseconds in_flight_ttl,
                                                  std::chrono::milliseconds processed_ttl);
UVPP_API PlannedRedisCommand PlanIdempotencyCommit(std::string_view key, std::string_view result,
                                                   std::chrono::milliseconds processed_ttl);
UVPP_API PlannedRedisCommand PlanIdempotencyAbort(std::string_view key);
UVPP_API PlannedRedisCommand PlanNonceRemember(std::string_view key, std::chrono::milliseconds ttl);

/// 异步幂等端口。一次 `Begin()` 一条 `EVAL`：读状态、占位、回放三件事原子完成，
/// 并发两个同名请求只会有一个拿到 `kNew`。
class UVPP_API AsyncIdempotencyStore {
 public:
  virtual ~AsyncIdempotencyStore() = default;

  virtual Task<Result<IdempotencyDecision>> Begin(std::string_view client_msg_id,
                                                  std::uint64_t now_ms) = 0;
  virtual Task<Result<void>> Commit(std::string_view client_msg_id, std::string result,
                                    std::uint64_t now_ms) = 0;
  virtual Task<Result<void>> Abort(std::string_view client_msg_id) = 0;
  /// `true` = 首次出现（接受），`false` = 窗口内重复（重放，应拒绝）。
  virtual Task<Result<bool>> RememberNonce(std::string_view nonce_hex, std::uint64_t now_ms) = 0;
};

struct UVPP_API RedisIdempotencyStats {
  std::uint64_t begun = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t in_flight = 0;
  std::uint64_t committed = 0;
  std::uint64_t aborted = 0;
  std::uint64_t nonce_accepted = 0;
  std::uint64_t nonce_replays = 0;
};

class UVPP_API RedisIdempotencyStore final : public AsyncIdempotencyStore {
 public:
  static std::shared_ptr<RedisIdempotencyStore> CreateWithExecutor(
      std::shared_ptr<SignalingRedisExecutor> executor, ReliabilityKeys keys = {},
      RedisReliabilityOptions options = {});
  static std::shared_ptr<RedisIdempotencyStore> Create(std::shared_ptr<store::redis::Client> client,
                                                       ReliabilityKeys keys = {},
                                                       RedisReliabilityOptions options = {});

  Task<Result<IdempotencyDecision>> Begin(std::string_view client_msg_id,
                                          std::uint64_t now_ms) override;
  Task<Result<void>> Commit(std::string_view client_msg_id, std::string result,
                            std::uint64_t now_ms) override;
  Task<Result<void>> Abort(std::string_view client_msg_id) override;
  Task<Result<bool>> RememberNonce(std::string_view nonce_hex, std::uint64_t now_ms) override;

  const ReliabilityKeys& keys() const noexcept { return keys_; }
  const RedisReliabilityOptions& options() const noexcept { return options_; }
  const RedisIdempotencyStats& stats() const noexcept { return stats_; }

 private:
  RedisIdempotencyStore(std::shared_ptr<SignalingRedisExecutor> executor, ReliabilityKeys keys,
                        RedisReliabilityOptions options)
      : executor_(std::move(executor)), keys_(std::move(keys)), options_(options) {}

  std::shared_ptr<SignalingRedisExecutor> executor_;
  ReliabilityKeys keys_;
  RedisReliabilityOptions options_;
  RedisIdempotencyStats stats_{};
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
