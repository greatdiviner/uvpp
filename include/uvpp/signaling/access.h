// uvpp - Access 连接面（任务书 v1.1 §4.1；PLAN-SIGNALING §14 L2）。
//
// SPDX-License-Identifier: MIT
//
// Access 是无状态连接面：负责传输监听/接管、分帧、本地连接表、单连接发送队列
// 与背压、心跳超时、连接级限流和统计；不解析 TenantPacket 业务内容，也不做
// 鉴权/路由/推送目标计算（这些在 Signaling / L3 以上）。
//
// 传输：
//   * TLS/TCP ：`AccessOptions::tls_tcp_bind` + `tls`（需要 UVPP_TLS=ON）；
//   * WSS     ：`AccessOptions::wss_bind`（http::Server + WebSocket，需要
//               UVPP_HTTP=ON 且 UVPP_TRANSPORT_ADAPTERS=ON）；
//   * QUIC    ：服务端后端选型仍是 PLAN-SIGNALING §14.8 的开工决策点；确认后由
//               QUIC 监听把每条连接/accepted stream 交给 `AcceptStream(kQuic, …)`
//               即可，本层不需要知道 picoquic/ngtcp2 的报文细节。
//
// 分帧由 L1 `signaling_wire.h` 统一处理：TLS/TCP 4 字节大端长度前缀，WSS 一帧
// 一包，QUIC 一条 stream 一包；Access 不解析 TenantPacket，只把解出的
// `Packet` 交给 `AccessPacketHandler`（L3 映射 Handshake/Register）。
//
// 线程模型：与 uvpp 其他连接对象一致，create/serve/accept/close 都在创建时传入
// 的 `Loop` 线程上调用；`AccessStats` 可在任意线程读取（原子快照）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/transport/service.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {

class Loop;
class TlsContext;

namespace signaling {

namespace detail {
struct AccessServerImpl;
}

// ---------------------------------------------------------------------------
// 发送队列（高水位 1000 条 / 2 MiB）
// ---------------------------------------------------------------------------

/// 单连接发送队列阈值。高水位是背压/丢弃策略的触发线；硬水位是「关键消息保留」
/// 的最终上限（超过后拒绝新入队，避免慢消费者把内存拖到无界）。
struct UVPP_API SendQueueLimits {
  std::size_t high_water_count = 1000;
  std::size_t high_water_bytes = 2u * 1024u * 1024u;
  std::size_t hard_water_count = 2000;
  std::size_t hard_water_bytes = 4u * 1024u * 1024u;
};

struct UVPP_API SendQueueStats {
  std::uint64_t accepted = 0;
  std::uint64_t dropped_oldest = 0;
  std::uint64_t dropped_new = 0;
  std::uint64_t rejected = 0;
  std::size_t count = 0;
  std::size_t bytes = 0;
  bool over_high_water = false;
  bool slow_consumer = false;
};

enum class SendQueueDisposition : std::uint8_t {
  /// 入队成功，未触发丢弃。
  kAccepted = 0,
  /// 入队成功，为腾出空间丢弃了 1..n 条最旧的可丢弃帧。
  kAcceptedWithDrop = 1,
  /// 新帧可丢弃、但队列已满且没有可丢弃的旧帧：丢弃新帧。
  kDroppedNew = 2,
  /// 新帧关键（不可丢弃）或单帧超过硬上限：拒绝。
  kRejected = 3,
};

struct UVPP_API SendQueuePushResult {
  SendQueueDisposition disposition = SendQueueDisposition::kRejected;
  std::size_t dropped_oldest = 0;
  bool slow_consumer = false;
  /// 本次入队使队列从「正常」进入「慢消费」状态（用于事件计数，不重复计）。
  bool entered_slow_consumer = false;

  bool accepted() const noexcept {
    return disposition == SendQueueDisposition::kAccepted ||
           disposition == SendQueueDisposition::kAcceptedWithDrop;
  }
};

/// 单连接 FIFO 发送队列。
///
/// 背压策略（任务书 §8 高水位与背压）：
///   * 估算入队后会超过高水位时，先丢最旧的**可丢弃**帧（`droppable=true`），
///     丢弃数累加到 `dropped_oldest`；
///   * 仍超限时：可丢弃的新帧直接丢（`dropped_new`）；关键帧允许在硬水位内
///     继续入队并置 `slow_consumer=true`；超过硬水位拒绝（`rejected`）；
///   * `slow_consumer` 带迟滞：超过高水位即置位，回落到高水位一半以下才清除。
class UVPP_API SendQueue {
 public:
  explicit SendQueue(SendQueueLimits limits = {});
  ~SendQueue();

  SendQueue(const SendQueue&) = delete;
  SendQueue& operator=(const SendQueue&) = delete;

  /// 入队一帧**已分帧**的字节（TLS/TCP 含 4 字节前缀；WSS/QUIC 为裸包）。
  /// `droppable=true` 表示可过期/实时类消息，超限时可被丢弃。
  SendQueuePushResult Push(std::string frame, bool droppable);

  /// 取队首帧（FIFO）。空队列返回 false。
  bool Pop(std::string* out);

  void Clear();

  bool empty() const noexcept { return entries_.empty(); }
  std::size_t size() const noexcept { return entries_.size(); }
  std::size_t bytes() const noexcept { return bytes_; }
  const SendQueueLimits& limits() const noexcept { return limits_; }
  SendQueueStats stats() const;
  bool over_high_water() const noexcept;
  bool slow_consumer() const noexcept { return slow_consumer_; }

 private:
  struct Entry {
    std::string bytes;
    bool droppable = false;
  };

  bool WouldOverHighWater(std::size_t count, std::size_t bytes) const noexcept;
  bool WouldOverHardWater(std::size_t count, std::size_t bytes) const noexcept;
  void RefreshSlowConsumer();

  SendQueueLimits limits_;
  std::deque<Entry> entries_;
  std::size_t bytes_ = 0;
  std::uint64_t accepted_ = 0;
  std::uint64_t dropped_oldest_ = 0;
  std::uint64_t dropped_new_ = 0;
  std::uint64_t rejected_ = 0;
  bool slow_consumer_ = false;
};

// ---------------------------------------------------------------------------
// 连接 / 本地连接表
// ---------------------------------------------------------------------------

class UVPP_API AccessServer;

/// 一条被 Access 接管的连接。
///
/// 生命周期：`AccessServer::AcceptStream()` 创建并加入 `LocalConnectionTable`；
/// 读循环结束（对端关闭/协议错误/心跳超时/主动 Close）后从表中移除。业务在
/// `AccessPacketHandler` 里拿到的 `shared_ptr` 可跨挂起持有；关闭后 `SendPacket`
/// 返回 `UV_EPIPE`。
class UVPP_API AccessConnection final : public std::enable_shared_from_this<AccessConnection> {
 public:
  ~AccessConnection();

  AccessConnection(const AccessConnection&) = delete;
  AccessConnection& operator=(const AccessConnection&) = delete;

  /// 节点内唯一连接号（从 1 开始，进程内单调递增不复用）。
  std::uint64_t id() const noexcept;
  wire::TransportType transport() const noexcept;
  Endpoint peer_endpoint() const;
  std::string peer_name() const;
  /// L3 注册成功后绑定；未绑定时为空 / 0。
  const std::string& peer_id() const noexcept;
  std::uint64_t session_id() const noexcept;
  void BindIdentity(std::string peer_id, std::uint64_t session_id);

  /// 最近一次收到完整帧的单调时钟（毫秒）；心跳超时按它判定。
  std::uint64_t last_activity_ms() const noexcept;
  bool open() const noexcept;

  std::size_t send_queue_depth() const noexcept;
  std::size_t send_queue_bytes() const noexcept;
  SendQueueStats send_queue_stats() const;

  /// 编码一帧并写入发送队列（`droppable=true` 表示超限时可丢弃）。
  /// 队列拒绝可丢弃新帧 → `UV_EAGAIN`；超过硬水位 → `UV_ENOSPC`；
  /// 连接已关闭 → `UV_EPIPE`；编码失败原样返回（`UV_EMSGSIZE` 等）。
  Result<void> SendPacket(const wire::Packet& packet, bool droppable = false);

  /// 编码并发送一个 Error 包（关键帧，不入丢弃候选）。
  Result<void> SendError(wire::ErrorCode code, std::string_view message,
                         std::string_view request_id = {}, bool retryable = false,
                         std::uint32_t retry_after_ms = 0);

  /// 立即关闭连接（丢弃未发送队列、关闭底层 stream、唤醒写循环）。幂等；
  /// loop 线程调用。
  void Close();

  /// 排空发送队列后关闭连接（事务性错误回包后使用，保证 Error 帧先写出）。
  void CloseAfterFlush();

 private:
  friend class AccessServer;
  friend struct detail::AccessServerImpl;

  struct Impl;
  explicit AccessConnection(std::unique_ptr<Impl> impl);

  Task<void> RunReader();
  Task<void> RunWriter();
  void StartWriter();
  void RequestFlushClose();
  Task<void> WaitWriterDone(CancelToken token = {});
  std::uint64_t LastActivityNanos() const noexcept;

  std::unique_ptr<Impl> impl_;
};

/// 本节点连接表（`connection_id -> AccessConnection`）。loop 线程内使用；
/// `FindByPeer` 供 L7/L8 按 peer 查找当前连接。
class UVPP_API LocalConnectionTable {
 public:
  LocalConnectionTable();
  ~LocalConnectionTable();

  LocalConnectionTable(const LocalConnectionTable&) = delete;
  LocalConnectionTable& operator=(const LocalConnectionTable&) = delete;

  /// 加入连接；id 为 0 或已存在返回 false。
  bool Add(std::shared_ptr<AccessConnection> connection);
  bool Remove(std::uint64_t connection_id);

  std::shared_ptr<AccessConnection> Find(std::uint64_t connection_id) const;
  std::shared_ptr<AccessConnection> FindByPeer(std::string_view peer_id) const;

  std::size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }
  std::size_t count(wire::TransportType transport) const noexcept;
  std::vector<std::shared_ptr<AccessConnection>> Snapshot() const;
  void Clear();

 private:
  std::unordered_map<std::uint64_t, std::shared_ptr<AccessConnection>> entries_;
};

// ---------------------------------------------------------------------------
// Access 配置 / 统计 / 服务器
// ---------------------------------------------------------------------------

/// 连接级入站帧限流（令牌桶）。`rate_per_second == 0` 关闭限流。
struct UVPP_API AccessRateLimitOptions {
  double rate_per_second = 200.0;
  double burst = 400.0;
};

struct UVPP_API AccessOptions {
  /// TLS/TCP 监听地址；`nullopt` 不监听。要求 `tls` 非空且 UVPP_TLS=ON。
  std::optional<Endpoint> tls_tcp_bind;
  std::shared_ptr<TlsContext> tls;

  /// WSS 监听地址；`nullopt` 不监听。要求 HTTP/WebSocket + Stream adapter。
  std::optional<Endpoint> wss_bind;
  std::string wss_path = "/ws";
  std::string wss_subprotocol = "uvpp-signal";
  std::vector<std::string> wss_allowed_origins;
  /// 空 = 明文 ws://（仅测试/内网私有链路）；生产必须提供 TLS 证书上下文。
  std::shared_ptr<TlsContext> wss_tls;

  /// 单帧上限（≤ wire::kMaxFrameBytes，默认 1 MiB）。
  std::size_t max_frame_bytes = wire::kMaxFrameBytes;
  /// 下发给客户端的建议心跳间隔（HeartbeatResponse.heartbeat_interval_sec）。
  std::chrono::milliseconds heartbeat_interval{15'000};
  /// 这么久没收到任何完整帧就关连接；0 = 关闭超时检查。
  std::chrono::milliseconds heartbeat_timeout{45'000};
  /// 心跳扫描周期；0 = 自动（timeout/4，夹在 10 ms..1 s）。
  std::chrono::milliseconds heartbeat_check_interval{0};

  SendQueueLimits send_queue_limits{};
  AccessRateLimitOptions rate_limit{};
  /// 本节点总连接上限（跨所有监听合计）。
  std::size_t max_connections = 1024;
  /// `Shutdown()` 等待连接退出的默认宽限期。
  std::chrono::milliseconds shutdown_grace{5000};
  /// true（默认）= HeartbeatRequest 在 Access 内直接回复，不交给 handler；
  /// false = 心跳请求交给 `AccessPacketHandler`（由 L3 AccessSession 接管
  /// 会话级 HeartbeatResponse / server_seq）。
  bool local_heartbeat = true;
  /// 连接关闭后回调（loop 线程，连接已从表里摘掉；`connection_id` 仍可用来查自己的账）。
  ///
  /// 用途是「连接身份/路由的下线收尾」：`sig:conn` 的按-owner 释放必须发生在关闭之后，
  /// 而且必须带上 connection_id，否则分不清「自己断开」和「已被新连接接管」。
  /// 回调里不得阻塞（要发 Redis 命令就 `Spawn` 一个协程），也不得再碰该 `AccessConnection`。
  std::function<void(std::uint64_t connection_id)> on_closed;
};

/// Access 连接面统计快照（原子读取，任意线程安全）。
struct UVPP_API AccessStats {
  std::uint64_t accepted = 0;
  std::uint64_t active = 0;
  std::uint64_t closed = 0;
  std::uint64_t tls_tcp_accepted = 0;
  std::uint64_t quic_accepted = 0;
  std::uint64_t wss_accepted = 0;

  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;

  std::uint64_t heartbeats_in = 0;
  std::uint64_t heartbeats_out = 0;
  std::uint64_t heartbeat_timeouts = 0;

  std::uint64_t protocol_errors = 0;
  std::uint64_t version_errors = 0;
  std::uint64_t rate_limited = 0;
  std::uint64_t unhandled_packets = 0;

  std::uint64_t queue_dropped_oldest = 0;
  std::uint64_t queue_dropped_new = 0;
  std::uint64_t queue_rejected = 0;
  std::uint64_t slow_consumer_events = 0;
  std::uint64_t max_send_queue_depth = 0;
  std::uint64_t max_send_queue_bytes = 0;

  std::uint64_t over_capacity_rejected = 0;
  std::uint64_t tls_handshake_failed = 0;
  std::uint64_t wss_upgrade_failed = 0;
};

/// L3 及以上的上行包入口：Access 解出 Packet 后（心跳已在 Access 内处理）
/// 原样交给它；handler 返回后读循环继续。handler 可通过连接发送应答。
using AccessPacketHandler =
    std::function<Task<void>(std::shared_ptr<AccessConnection>, wire::Packet)>;

/// Access 接入服务器：同一 `Loop` 上聚合 TLS/TCP、WSS 监听，并接受外部
/// （例如 QUIC 服务端后端）移交的连接流。
class UVPP_API AccessServer final : public std::enable_shared_from_this<AccessServer> {
 public:
  /// 创建监听并启动心跳扫描定时器，但尚未 accept；`Serve()` 才开始监听循环。
  /// `UV_ENOTSUP`：请求的监听在当前离线/无 TLS/无 WSS 构型不可用；
  /// `UV_EINVAL`：绑定地址/参数非法；`UV_EIO`：底层监听创建失败。
  static Result<std::shared_ptr<AccessServer>> Create(Loop* loop, AccessOptions options,
                                                      AccessPacketHandler handler = {});

  /// 启动已配置的 TLS/TCP 与 WSS 监听循环，并等待 `Shutdown()`/`Close()` 或
  /// `token` 取消。没有监听时仅等待停止。
  Task<Result<void>> Serve(CancelToken token = {});

  /// 停止监听与关闭连接，最多等 `grace` 让连接自行收尾（L7 的 DRAINING 之前，
  /// 这里不做 MigrateNotify）；`grace < 0` 用 `AccessOptions::shutdown_grace`。
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace = std::chrono::milliseconds{-1});

  /// 立即关闭所有监听与连接。
  void Close();

  /// 接管一条已完成传输建连/加密的字节流，跑完它的整个 Access 连接生命周期
  /// （分帧、心跳、发送队列、连接表）；连接结束时返回。
  /// TLS/WSS 监听内部与将来的 QUIC 服务端后端都走这个入口；必须在 loop 线程调用。
  Task<Result<void>> AcceptStream(wire::TransportType transport, std::shared_ptr<Stream> stream);

  Endpoint tls_tcp_endpoint() const;
  Endpoint wss_endpoint() const;
  bool serving() const noexcept;
  std::size_t connection_count() const noexcept;

  /// 连接表（loop 线程内使用；跨线程请先读取 `stats()` 或做线程同步）。
  const LocalConnectionTable& connections() const noexcept;

  AccessStats stats() const;
  const AccessOptions& options() const noexcept;
  Loop* loop() const noexcept;

  ~AccessServer();

 private:
  AccessServer();
  std::shared_ptr<detail::AccessServerImpl> impl_;
};

}  // namespace signaling
}  // namespace uvpp
