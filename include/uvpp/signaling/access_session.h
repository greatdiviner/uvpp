// uvpp - Access 会话层（Handshake / Register / Heartbeat；PLAN-SIGNALING §14 L3）。
//
// L2 `AccessServer` 负责连接（传输、分帧、队列、心跳超时、限流）；L3
// `AccessSessionService` 作为它的 `AccessPacketHandler`，把 L1 `SignalingPacket`
// 里的三阶段消息落到会话语义：
//   * HandshakeRequest/Response → 探活、版本/时间/心跳参数协商、服务端 nonce；
//   * RegisterRequest/Response  → 身份鉴权（长期 credential 或短期 session_token）、
//     分配 peer_id / session_id、签发并轮换 session_token（`sig:session:{hex}` 只存
//     SHA-256）、`client_register_id` 幂等；
//   * HeartbeatRequest/Response → 会话活跃、`last_seq` 观测与 `server_seq`。
//
// `session_token` 格式为 `<16 hex session_id>.<64 hex random secret>`；服务端只把
// 整串 token 的 SHA-256 hex 写进会话记录，校验时重算摘要做常量时间比较。
//
// 线程模型：与 Access 一致，Handle/Handler 在 Access 的 loop 线程执行。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

namespace signaling {

// ---------------------------------------------------------------------------
// 会话键与记录
// ---------------------------------------------------------------------------

/// 会话键名（与 PLAN-SIGNALING §14.4 一致）。`prefix` 默认 `sig`。
struct UVPP_API AccessSessionKeys {
  std::string prefix = "sig";
  /// `sig:session:{session_hex}`（16 位小写 hex session_id）。
  std::string Session(std::uint64_t session_id) const;
};

inline constexpr std::chrono::milliseconds kAccessSessionTokenTtl{7 * 24 * 60 * 60 * 1000LL};
inline constexpr std::chrono::milliseconds kAccessSessionRenewBefore{24 * 60 * 60 * 1000LL};
inline constexpr std::chrono::milliseconds kAccessRegisterIdempotencyTtl{24 * 60 * 60 * 1000LL};

/// 一条会话记录（`sig:session:*` 的值）。`token_hash` 是 SHA-256 hex，永不含明文 token。
struct UVPP_API AccessSessionRecord {
  std::string peer_id;
  std::uint64_t session_id = 0;
  std::string token_hash;
  std::int64_t issued_at_ms = 0;
  std::int64_t expires_at_ms = 0;
  bool revoked = false;

  std::string tenant_id;
  std::string app_id;
  std::string device_id;
  std::string platform;
  std::string region;
  std::string isp;
  /// 服务端从连接观察到的对端地址（L2 AccessConnection::peer_endpoint）。
  wire::Endpoint observed_endpoint;
  std::string observed_name;
};

/// 会话存储端口。生产实现可接 Redis（键 `sig:session:*`，带 TTL）；默认内存实现
/// 供单机与测试使用。方法返回 Task 以对齐 Redis 的异步边界。
class UVPP_API AccessSessionStore {
 public:
  virtual ~AccessSessionStore() = default;
  virtual Task<Result<void>> Save(std::string_view key, const AccessSessionRecord& record) = 0;
  virtual Task<Result<AccessSessionRecord>> Load(std::string_view key) = 0;
  virtual Task<Result<void>> Remove(std::string_view key) = 0;
};

class UVPP_API MemoryAccessSessionStore final : public AccessSessionStore {
 public:
  Task<Result<void>> Save(std::string_view key, const AccessSessionRecord& record) override;
  Task<Result<AccessSessionRecord>> Load(std::string_view key) override;
  Task<Result<void>> Remove(std::string_view key) override;

  std::size_t size() const noexcept { return records_.size(); }
  bool Contains(std::string_view key) const;
  std::optional<AccessSessionRecord> Get(std::string_view key) const;
  /// 同步写入（测试/种子数据；协议路径仍走异步 Save）。
  void Put(std::string_view key, const AccessSessionRecord& record);

 private:
  std::map<std::string, AccessSessionRecord, std::less<>> records_;
};

// ---------------------------------------------------------------------------
// 鉴权端口
// ---------------------------------------------------------------------------

/// 长期凭证鉴权/发号结果。`ok == false` 时 `error` 是返回给客户端的 ErrorCode
/// （2001/2002/2003/2004/4001 等），`retry_after_ms` 随 Error 包下发。
struct UVPP_API AccessAuthDecision {
  bool ok = false;
  std::string peer_id;
  bool newly_allocated = false;
  wire::ErrorCode error = wire::ErrorCode::kUnspecified;
  std::string message;
  bool retryable = false;
  std::uint32_t retry_after_ms = 0;
};

/// 长期凭证（peer_id + credential）鉴定器。Register 不带 session_token 时调用；
/// 空 peer_id 允许实现分配一个新 peer_id（对应旧协议的 AllocateClientId）。
class UVPP_API AccessPeerAuthenticator {
 public:
  virtual ~AccessPeerAuthenticator() = default;
  virtual Task<AccessAuthDecision> Authenticate(const wire::RegisterRequest& request,
                                                 const wire::SignalingHeader& header) = 0;
};

/// 进程内参考实现：peer_id → credential SHA-256；支持 retired/banned/rate-limited。
class UVPP_API MemoryAccessPeerAuthenticator final : public AccessPeerAuthenticator {
 public:
  /// 显式登记 peer 与长期凭证，返回 peer_id。
  std::string AddPeer(std::string peer_id, std::string credential);
  /// 自动分配 `peer-<16 hex>` 并登记凭证。
  std::string AddPeer(std::string credential);

  void RetirePeer(std::string_view peer_id);
  void BanPeer(std::string_view peer_id);
  void RateLimitPeer(std::string_view peer_id, std::uint32_t retry_after_ms = 1000);
  void ClearRateLimit(std::string_view peer_id);
  bool HasPeer(std::string_view peer_id) const;

  Task<AccessAuthDecision> Authenticate(const wire::RegisterRequest& request,
                                        const wire::SignalingHeader& header) override;

 private:
  struct Peer {
    std::string credential_hash;
    bool retired = false;
    bool banned = false;
    bool rate_limited = false;
    std::uint32_t retry_after_ms = 0;
  };
  std::map<std::string, Peer, std::less<>> peers_;
  std::uint64_t sequence_ = 0;
};

// ---------------------------------------------------------------------------
// 配置 / 统计 / 服务
// ---------------------------------------------------------------------------

struct UVPP_API AccessSessionOptions {
  /// HandshakeResponse.server_version 默认取 uvpp 版本号整数形式。
  std::uint32_t server_version = 0;
  std::chrono::milliseconds heartbeat_interval{15'000};
  std::chrono::milliseconds heartbeat_timeout{45'000};
  std::size_t max_frame_bytes = wire::kMaxFrameBytes;
  std::vector<std::string> supported_compressions{"gzip"};

  std::chrono::milliseconds session_token_ttl{kAccessSessionTokenTtl};
  /// 剩余有效期 ≤ 该值时，用有效 token 重新 Register 会轮换 token。
  std::chrono::milliseconds session_token_renew_before{kAccessSessionRenewBefore};

  std::chrono::milliseconds register_idempotency_ttl{kAccessRegisterIdempotencyTtl};
  std::size_t max_register_idempotency_entries = 4096;

  /// RegisterResponse 下发的接入点列表（L4 会改为动态 EndpointList）。
  std::uint64_t endpoint_list_version = 1;
  std::vector<wire::Endpoint> endpoints;
  std::map<std::string, std::string> tenant_config;

  AccessSessionKeys keys{};
  /// 可注入的墙上时钟（毫秒）；空 = UnixMillis()。
  std::function<std::int64_t()> now_ms;
};

/// Access 会话层统计快照（原子读取，任意线程安全）。
struct UVPP_API AccessSessionStats {
  std::uint64_t handshakes = 0;
  std::uint64_t handshake_failures = 0;
  std::uint64_t registers = 0;
  std::uint64_t register_failures = 0;
  std::uint64_t idempotent_registers = 0;
  std::uint64_t token_renewals = 0;
  std::uint64_t sessions_issued = 0;
  std::uint64_t heartbeats = 0;
  std::uint64_t malformed = 0;

  std::uint64_t error_protocol_version = 0;
  std::uint64_t error_handshake_failed = 0;
  std::uint64_t error_peer_auth_failed = 0;
  std::uint64_t error_peer_id_retired = 0;
  std::uint64_t error_peer_rate_limited = 0;
  std::uint64_t error_peer_banned = 0;
  std::uint64_t error_session_invalid = 0;
  std::uint64_t error_session_expired = 0;
  std::uint64_t error_rate_limited = 0;
  std::uint64_t error_internal = 0;
};

/// 连接的会话快照（loop 线程读取）。
struct UVPP_API AccessConnectionSession {
  bool handshaked = false;
  bool registered = false;
  std::string peer_id;
  std::uint64_t session_id = 0;
  std::uint64_t last_seq = 0;
  std::uint32_t send_queue_depth = 0;
  std::uint64_t next_packet_id = 1;
};

/// L3 会话服务：实现 `AccessPacketHandler`（Handshake/Register/Heartbeat）。
class UVPP_API AccessSessionService final
    : public std::enable_shared_from_this<AccessSessionService> {
 public:
  /// `authenticator` 为空时拒绝一切长期凭证注册（仍可用已签发 session_token 恢复）；
  /// `store` 为空时使用 `MemoryAccessSessionStore`。
  static Result<std::shared_ptr<AccessSessionService>> Create(
      Loop* loop, AccessSessionOptions options,
      std::shared_ptr<AccessPeerAuthenticator> authenticator,
      std::shared_ptr<AccessSessionStore> store = {});

  /// 直接处理一条上行包（心跳请求要由本服务处理时，AccessOptions::local_heartbeat
  /// 应设为 false；默认 true 时心跳已在 L2 Access 内回复）。
  Task<void> Handle(std::shared_ptr<AccessConnection> connection, wire::SignalingPacket packet);

  /// 返回可交给 `AccessServer::Create(..., handler)` 的 `AccessPacketHandler`。
  AccessPacketHandler Handler();

  /// 清理某条连接上的握手/会话状态（连接断开后调用，避免状态表增长）。
  void ForgetConnection(std::uint64_t connection_id);

  std::optional<AccessConnectionSession> Connection(std::uint64_t connection_id) const;
  AccessSessionStats stats() const;
  const AccessSessionOptions& options() const noexcept;
  const AccessSessionKeys& keys() const noexcept;
  std::shared_ptr<AccessSessionStore> store() const;
  Loop* loop() const noexcept;

  ~AccessSessionService();

 private:
  AccessSessionService();
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace signaling
}  // namespace uvpp
