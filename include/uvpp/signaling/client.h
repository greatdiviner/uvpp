// uvpp - signaling: client side (dial, handshake, heartbeat, resume).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/protocol.h>
#include <uvpp/core/endpoint.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#if defined(UVPP_HAS_KCP)
#include <uvpp/transport/kcp.h>
#include <uvpp/p2p/p2p.h>
#endif

#include <uvpp/transport/tls.h>

namespace uvpp {

class Loop;

namespace signaling {

namespace detail {
struct ClientImpl;
}  // namespace detail

// ---------------------------------------------------------------------------
// 统计
// ---------------------------------------------------------------------------

struct UVPP_API ClientStats {
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t requests = 0;
  std::uint64_t responses = 0;
  /// 主动推给 `Receive()` 的帧数（`notify`/`policy`/重连补发）。
  std::uint64_t pushes = 0;
  std::uint64_t timeouts = 0;
  std::uint64_t errors = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t reconnects = 0;
  std::uint64_t bytes_replayed = 0;
  std::uint32_t rtt_us = 0;
  std::uint32_t jitter_us = 0;
};
// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

struct UVPP_API ClientOptions {
  Endpoint server;
#if defined(UVPP_HAS_KCP)
  /// `kKcp` = 走 KCP 建连。与 TCP 的差别只在"怎么建立这条 `Stream`"。
  Transport transport = Transport::kTcp;
  /// `transport == kKcp` 时的 ARQ 参数。
  KcpOptions kcp;
  /// `transport == kKcp` 且没有 `shared_socket` 时，自建 socket 的选项。
  SocketOptions socket;
  /// 已经有 `p2p::Socket` 的节点**必须**把它传进来：NAT 类型、映射端口、KCP 数据面
  /// 只有共用同一个 UDP 端口才互相成立。传了它，`kcp`/`socket` 就不再用于建连。
  std::shared_ptr<p2p::Socket> shared_socket;
#endif
  /// 首次安装时无效：先 `allocate_client_id` 再 `hello`（`Connect()` 自动做）。
  ClientId client_id;
  std::string token;
  std::string device_hint;
  std::vector<std::string> labels;
  std::string policy;
  Caps caps;
  /// 空 = 明文。
#if defined(UVPP_HAS_TLS)
  std::shared_ptr<TlsContext> tls;
#endif
  std::size_t max_message_bytes = kDefaultMaxMessageBytes;
  /// 32 字节应用层帧加密密钥（空 = 明文）。
  std::string cipher_key;
  std::chrono::milliseconds connect_timeout{5'000};
  /// `Request()` 的默认超时（0 = 不超时，不推荐）。
  std::chrono::milliseconds request_timeout{10'000};
  /// 主动推送的收件箱容量。满了 `Receive()` 还没被调用就是业务的问题，
  /// 但库不能因此丢帧：满了会让读循环等在那里（背压往 TCP 传）。
  std::size_t inbox = 256;
};

class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options);

  /// 拨号 + 握手（必要时先申领 ClientId）+ 启动读循环和心跳。
  ///
  /// 重连时它会带上 `last_server_seq`；`node` 变了就自动归零。
  Task<Result<HelloOk>> Connect(CancelToken token = {});

  /// 发一条（不等应答）。
  Result<void> Send(const Message& message, std::uint8_t flags = 0);

  /// 直接发一帧：`request_id`、标志位、体都由调用方决定（转发、以及需要
  /// 「同一个 request_id 发两次」这种测试/重放场景）。
  Result<void> SendFrame(Envelope envelope);

  /// 上报"别人怎么连到我"，并拿回服务端观察到的出口地址。
  ///
  /// 服务端会校验形状：`kDirect`/`kMapped` 必须带 `address`，`kNatted` 必须带
  /// `local`；不合法回 `error{kBadRequest}`，不会静默存一条用不了的记录。
  Task<Result<ReachabilityOk>> ReportReachability(Reachability reachability, CancelToken token = {});

  /// 发一条并等应答（按 `request_id` 配对）。等不到 = `UV_ETIMEDOUT`。
  Task<Result<Message>> Request(const Message& message, CancelToken token = {});
  Task<Result<Message>> Request(const Message& message, std::chrono::milliseconds timeout);

  /// 收主动推送（`notify`/`policy`/重连补发）。`UV_EOF` = 连接关了。
  Task<Result<Envelope>> Receive(CancelToken token = {});

  /// 发 `bye{kNormal}` 并关连接。幂等，可重复调用。
  Task<Result<void>> Close();

  ClientId client_id() const noexcept;
  /// 当前生效的应用层帧密钥编号（0 = 未启用加密）。
  std::uint32_t key_id() const noexcept;
  SessionId session_id() const noexcept;
  /// 服务端节点名（`hello_ok.node`）。
  const std::string& node() const noexcept;
  bool connected() const noexcept;
  /// 最近一次 `bye{kMigrate}` 带来的目标（空 = 没被迁移）。
  const std::string& migration_target() const noexcept;
  ClientStats stats() const;
  /// 收帧上限（节点间链路拿它算"包一层还能不能塞下"）。
  std::size_t max_message_bytes() const noexcept;
  Loop* loop() const noexcept;

  ~Client();

 private:
  Client();
  std::shared_ptr<detail::ClientImpl> impl_;
};

}  // namespace signaling
}  // namespace uvpp
