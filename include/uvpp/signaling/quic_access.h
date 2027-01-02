// uvpp - QUIC 接入监听：把一条 QUIC 连接变成一个交给 `Access` 的 `Stream`。
// SPDX-License-Identifier: MIT
//
// 为什么需要这一层：`UvppdDaemon::AcceptStream(kQuic, stream)` 早就收"已经建好的
// stream"，但那一步之前的活没人干——QUIC 是**面向连接**的，一条 UDP 数据报进来
// 属于哪条连接、要不要为它新建连接、握手完没完，都是监听层的判断。这里就是那段。
//
// 形状：不持有 socket。`Feed()` 收数据报、`Attach` 下来的 `send` 吐数据报，所以它
// 既能挂在一个真 socket 上（`uvppd` 的 `--quic-listen`），也能在单测里用两个引擎
// 互相喂——不引入端口就不需要 mock 网络。
//
// 路由：QUIC 的 short header 只带 DCID，所以"这条数据报是谁的"只能靠 CID 表回答。
// 见 `Ngtcp2Backend::local_cids()`——那是唯一权威来源，本层不自己造 CID。
//

#pragma once

#include <uvpp/signaling/signaling.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/core/endpoint.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/stream.h>
#include <uvpp/p2p/p2p_transport.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

namespace uvpp {
namespace signaling {

/// 监听侧参数。证书/私钥留空 = 只能建出 client-only 后端，`Create()` 会拒绝：
/// 一条接不进来的监听器比一个"看起来起来了"的端口更难查。
struct UVPP_API QuicAccessOptions {
  std::string cert_file;
  std::string key_file;
  std::string alpn = "uvpp";
  /// ngtcp2 的拥塞控制；空 = CUBIC。信令面是"短连接 + 小包"，BBR 在丢包链路上更稳，
  /// 但默认仍取 CUBIC，与本仓库其他 QUIC 路径保持一致。
  std::string cc_algo;
  /// 同时在手的连接上限。到顶后新 Initial 一律拒绝并记账（`rejected_over_cap`），
  /// **不**挤掉老连接：信令面的老连接往往正在搬房间状态。
  std::size_t max_connections = 256;
  /// 从收到第一个 Initial 到握手完成的上限。超时关掉并记 `handshake_timeouts`。
  std::chrono::milliseconds handshake_timeout{10'000};
  /// 本端地址，交给 ngtcp2 记到它的 path 里（它不持有 socket，问不到）。
  Endpoint local{};
};

class UVPP_API QuicAccessListener final
    : public std::enable_shared_from_this<QuicAccessListener> {
 public:
  /// 有一条**可用**的 stream 时回调一次，参数是它和对端地址。
  ///
  /// 为什么不是"握手完成就交"：QUIC 的流是**对端开**的。握手刚完成时服务端手里还没有
  /// 任何流（`Ngtcp2Backend::stream()` 仍为空），此时交出去只能交个 nullptr。信令面
  /// 本来就由客户端先开口（它先发 `Hello`），所以"握手完成 + 对端第一条带数据的报文到"
  /// 才是上层真正能用的那个时刻。
  ///
  /// 回调在 `Feed()`/`Pump()` 的调用栈里执行，必须立刻返回（`UvppdDaemon`
  /// 的 `AcceptStream` 就是这种形状：投一个协程就走）。
  using AcceptHandler = std::function<void(std::shared_ptr<Stream>, const Endpoint&)>;

  struct Stats {
    std::uint64_t datagrams_in = 0;
    std::uint64_t datagrams_out = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t connections_created = 0;
    std::uint64_t connections_ready = 0;     ///< TLS 1.3 握手完成
    std::uint64_t connections_accepted = 0;  ///< 已交出可用 stream（= 上层拿到的条数）
    std::uint64_t connections_closed = 0;
    std::uint64_t rejected_over_cap = 0;      ///< 连接数到顶，丢新 Initial
    std::uint64_t rejected_unroutable = 0;    ///< DCID 不在表里（或报文太短）
    std::uint64_t rejected_not_initial = 0;   ///< 未知 CID 且不是 Initial
    std::uint64_t handshake_timeouts = 0;
    std::uint64_t send_errors = 0;
  };

  /// `send` 是唯一的出口：外层前缀、socket、统计都归调用方。
  ///
  /// 返回值约定和 `p2p::QuicSendFn` 一致：**0 = 发出去了**，负数 = 错误码。注意别回
  /// `Udp::TrySend()` 的字节数——正数在后端会被判成 `UV_EIO`（写成功了却报 I/O 错误）。
  static Result<std::shared_ptr<QuicAccessListener>> Create(Loop* loop,
                                                            QuicAccessOptions options,
                                                            p2p::QuicSendFn send);
  ~QuicAccessListener();

  void SetAcceptHandler(AcceptHandler handler);

  /// 喂一条**已剥掉外层前缀**的 QUIC 报文。回 0；`<0` 只用于"这一批彻底没法处理"
  /// 的错误，单条报文的处置问题一律记账后回 0（监听器不能因为一条脏包就停摆）。
  int Feed(const Endpoint& from, std::span<const std::uint8_t> datagram);

  /// 驱动所有连接：把 ngtcp2 想发的发出去、把握手完成的交上去、把到期的收拾掉。
  ///
  /// 有 `Loop` 时**不必**自己调：`Create(loop, …)` 会起一个 100 ms 的巡检 timer（握手超时
  /// 与连接回收），而重传/ACK/空闲超时由每条连接自己的 `Ngtcp2Backend` 按 ngtcp2 的 expiry
  /// arm 精确 timer。没有 `Loop` 时（单测、或在别的事件循环里跑）由调用方自己调。
  void Pump();

  /// 不再接受新连接并关掉现有的（发 CONNECTION_CLOSE）。可以重复调用。
  void Stop(std::string reason) noexcept;

  bool stopped() const noexcept;
  std::size_t connections() const noexcept;
  Stats stats() const;
  const QuicAccessOptions& options() const noexcept;

 private:
  QuicAccessListener(Loop* loop, QuicAccessOptions options, p2p::QuicSendFn send);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_NGTCP2
