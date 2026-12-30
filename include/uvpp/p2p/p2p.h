// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/cancel.h>
#include <uvpp/core/clock.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/transport/kcp.h>
#include <uvpp/transport/kcp_stream.h>
#include <uvpp/core/loop.h>
#include <uvpp/p2p/nat.h>
#include <uvpp/p2p/nat_discovery.h>
#include <uvpp/p2p/port_mapper.h>
#include <uvpp/core/result.h>
#include <uvpp/platform/socket_options.h>
#include <uvpp/p2p/stun.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace p2p {

/// **一个 UDP 端口，一个 `RecvStart`，三班房客：KCP / STUN / NAT-PMP。**
///
/// 这不是"把几个客户端塞进一个类"，而是 NAT 逼出来的物理约束：
///
///  ・**映射是 per-socket 的。** 公网地址:端口是"这个本地端口 × 这个目的地"算出来的。
///    另起一个 socket 去问 STUN "我长什么样"，得到的答案是另一个端口的映射，对数据面
///    毫无意义；用 `nat::Pmp` 自带 socket 去开映射，网关映射的是一个没人在听的端口
///    （严格实现还会按源端口校验并拒绝）。
///  ・**一个 `uv_udp_t` 只能有一个 `RecvStart`。** 谁先调谁独占，第二个人拿到
///    `UV_EALREADY`。所以"共用 socket"不可能靠各自注册回调实现，必须有一个分发点。
///
/// 因此这个类拥有唯一的 socket 与唯一的接收回调，按载荷形状分派：STUN 靠 magic cookie、
/// NAT-PMP 靠"来自网关 + 版本 0"、KCP 靠前 8 字节的 conv64；都不认识就计数丢弃
/// （`stats().unknown`，静默丢弃是错的，丢多少要能看见）。
///
///     auto socket = *p2p::Socket::Create(loop, {.bind = Endpoint::AnyIpv4(0)});
///     auto behavior = co_await socket->DiscoverNat(stun_server);   // 我是什么 NAT
///     auto mapping  = co_await socket->MapPort(nat::Protocol::kUdp); // 同一个端口的映射
///     auto session  = co_await socket->DialKcp(peer);              // 同一个端口的 KCP
///     // 三件事看到的都是 socket->local_endpoint() 这一个端口
struct UVPP_API Options {
  /// 绑定地址。端口 0 = 让内核挑——**挑了之后就用这一个**，`local_endpoint()` 回读。
  Endpoint bind = Endpoint::AnyIpv4(0);
  /// 透传给 socket（`reuse_address`、内核缓冲等）。`reuse_port` 在这里没有意义：
  /// 这个对象的前提就是"一个端口一个人"。
  SocketOptions socket;
  /// NAT-PMP 网关。空 = `FindDefaultGatewayIpv4()` 读路由表 + 端口 5351。
  /// 显式给出来有两个用处：多出口主机要指定走哪条链路；测试里要指到一个假网关。
  Endpoint gateway;
  /// 同时在线的 KCP 会话上限（含主动与被动的）。超了丢新会话、回 backlog 满。
  std::size_t max_sessions = 128;
  /// 被动连接的 accept 队列深度。
  std::size_t backlog = 64;
  /// 未知/被拒报文限速（每秒令牌数）；<= 0 关闭限速。未知洪水只消耗自己的桶，
  /// 不影响已建立的 STUN/KCP 合法流。
  double unknown_rate_per_second = 2000.0;
  /// 未知报文限速桶容量（突发）。<= 0 时取 `max(rate * 0.01, 1.0)`。
  double unknown_burst = 500.0;
};
using P2pOptions [[deprecated("use Options")]] = Options;

struct UVPP_API Stats {
  std::uint64_t datagrams = 0;
  std::uint64_t stun = 0;
  std::uint64_t nat = 0;
  std::uint64_t kcp = 0;
  /// 三个房间都不认领的报文（端口被扫、协议错、别人的流量）。必须能看见。
  std::uint64_t unknown = 0;
  /// 创建过的 KCP 会话总数（含已关闭），用来看"这个端口上跑过多少会话"。
  std::uint64_t kcp_sessions = 0;
  /// 因为 `max_sessions` / backlog 满而拒掉的入向会话。
  std::uint64_t kcp_rejected = 0;
  /// 被未知报文令牌桶拦下的数量（这些报文同时仍计入 `unknown`）。
  std::uint64_t unknown_rate_limited = 0;
};
using P2pStats [[deprecated("use Stats")]] = Stats;

/// 大响应源地址校验（无状态 cookie，防 UDP 放大/反射）。
///
/// 服务端对 `RequiresProbe(request_bytes, response_bytes)` 成立的大响应，先向来源
/// 回一个短探测（例如小尺寸 challenge），客户端必须带回 `Issue(peer)` 生成的 16 字节
/// cookie；服务端 `Verify` 通过后才发送大响应。cookie 由进程内随机密钥对
/// `peer + 时间窗口` 做 SHA-256 截断得到，不存储每个客户端状态；时间窗口轮换后
/// 只接受当前及前 `previous_windows` 个窗口，过期 cookie 自动失效。
struct UVPP_API CookieGuardOptions {
  /// 服务端密钥；空 = 创建时用系统随机源生成 32 字节。
  std::string secret;
  /// 时间窗口长度（纳秒）；默认 30 秒。
  std::uint64_t window_nanos = 30'000'000'000ULL;
  /// 允许回看的旧窗口数；默认 1（即当前 + 上一个窗口）。
  std::size_t previous_windows = 1;
  /// 响应超过多少字节才要求 cookie 探测；默认 512。
  std::size_t large_response_threshold = 512;
  /// 响应大于请求的放大倍数才要求探测；默认 3 倍（RFC 5389 口径）。
  std::size_t amplification_factor = 3;
};

struct UVPP_API CookieGuardStats {
  std::uint64_t issued = 0;
  std::uint64_t verified = 0;
  std::uint64_t rejected = 0;
  std::uint64_t probes_required = 0;
};

class UVPP_API CookieGuard {
 public:
  static Result<CookieGuard> Create(CookieGuardOptions options = {});

  CookieGuard(CookieGuard&&) noexcept = default;
  CookieGuard& operator=(CookieGuard&&) noexcept = default;
  CookieGuard(const CookieGuard&) = delete;
  CookieGuard& operator=(const CookieGuard&) = delete;

  /// 该请求是否触发放大防护（大响应且放大倍数超阈值）。
  bool RequiresProbe(std::size_t request_bytes, std::size_t response_bytes) const noexcept;
  /// 为 |peer| 在当前窗口生成 16 字节二进制 cookie。
  std::string Issue(const Endpoint& peer, std::uint64_t now_nanos = MonotonicNanos());
  /// 校验 cookie：当前或允许回看的旧窗口匹配即通过。
  bool Verify(const Endpoint& peer, std::string_view cookie,
              std::uint64_t now_nanos = MonotonicNanos());
  std::string_view secret() const noexcept { return options_.secret; }
  const CookieGuardStats& stats() const noexcept { return stats_; }

  /// cookie 二进制长度。
  static constexpr std::size_t kCookieBytes = 16;

 private:
  CookieGuard() = default;
  std::string Compute(const Endpoint& peer, std::uint64_t window) const;

  CookieGuardOptions options_;
  CookieGuardStats stats_;
};

/// 探测结果：一个端口能问出来的关于自己的全部事实。
struct UVPP_API NatReport {
  /// RFC 5780 的映射/过滤行为。坐标不全时对应半边是 `kUnknown`——报告测到的，不猜。
  stun::Behavior behavior;
  /// STUN 服务器看到的公网地址（= 这个端口的映射）。
  Endpoint reflexive;
  /// NAT-PMP 开出来的映射（`protocol`/`external_port`/`lifetime`，IP 可能为空：
  /// NAT-PMP 的映射应答不带地址，这里用地址查询补上）。
  nat::Mapping mapping;
  bool mapped = false;

  /// 有映射 = 外部可以主动连进来（哪怕是对称 NAT）。
  bool directly_reachable() const noexcept { return mapped && mapping.active(); }
};

class UVPP_API Socket final : public std::enable_shared_from_this<Socket> {
 public:
  static Result<std::shared_ptr<Socket>> Create(Loop* loop, Options options = {});

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  ~Socket();

  Endpoint local_endpoint() const;
  std::uint16_t port() const noexcept;
  Loop* loop() const noexcept;
  Stats stats() const;
  /// 活着的 KCP 会话数。
  std::size_t session_count() const;

  // --- KCP：同一个端口 ------------------------------------------------------
  /// 主动建一条 KCP 会话给 |peer|。会话的收发都走这一个 socket（不 `connect()`：
  /// 一个端口要同时对多个人说话）。
  Task<Result<std::shared_ptr<KcpStream>>> DialKcp(Endpoint peer, KcpOptions config = {},
                                                  CancelToken token = {});
  /// 允许别人主动打进来：之后的未知 conv 会被建成会话交给 `AcceptKcp`。
  /// 不调用就是纯客户端——未知 conv 一律计入 `kcp_rejected`。
  void SetKcpServer(KcpOptions config = {}, std::size_t backlog = 64);
  /// 等一条被动会话；没有开 server 模式时永远等不到（取消才返回）。
  Task<Result<std::shared_ptr<KcpStream>>> AcceptKcp(CancelToken token = {});

  // --- NAT：同一个端口 ------------------------------------------------------
  /// "我的公网地址是什么"（NAT-PMP opcode 0）。没有网关/不支持时是 `UV_ENOTSUP`。
  Task<Result<Endpoint>> ExternalAddress(std::chrono::milliseconds timeout = std::chrono::seconds(1),
                                        CancelToken token = {});
  /// 给**这个端口**开一个映射（NAT-PMP）。`suggested_external_port == 0` 让网关挑。
  /// 这是"外部可以主动连进来"的唯一可靠来源——STUN 的 srflx 只对目的地有效的 NAT 不成立。
  Task<Result<nat::Mapping>> MapPort(nat::Protocol transport, std::uint16_t suggested_external_port = 0,
                                     std::uint32_t lifetime_seconds = 7200, CancelToken token = {});
  /// 删掉映射（lifetime 0）。
  Task<Result<nat::Mapping>> UnmapPort(nat::Protocol transport, CancelToken token = {});
  /// 自动协议选择映射（PCP > NAT-PMP > UPnP IGD；NAT-PMP/PCP 走本 socket 主端口，
  /// UPnP 控制面独立 TCP 但映射到本 socket 端口）。返回活动租约与外部端点。
  Task<Result<nat::MappingLease>> MapPortAuto(nat::PortMappingRequest request = {},
                                               nat::PortMapperOptions options = {},
                                               CancelToken token = {});
  /// 删除 MapPortAuto 建立的当前映射（网关删除失败尽力而为，返回错误码）。
  Task<Result<void>> ReleasePortMapping(CancelToken token = {});

  /// 本机可用的 IPv6 源地址（端口 0）。**只做一件事**：告诉调用方"该拿哪个 IPv6 去开针孔"。
  ///
  /// 取值顺序：
  /// 1. `Options::bind` 是具体的 IPv6（不是 `::`）→ 直接返回该地址（调用方显式绑定的就是它，
  ///    即使是回环也照原样返回，不做"可公网"判断）；
  /// 2. 否则让内核挑源地址：建一个临时 UDP socket，`connect()` 到 IPv6 探测目标
  ///    （默认 `2001:4860:4860::8888:53`，`PortMapperOptions::ipv6_probe_target` 可换），
  ///    读回 `getsockname()`。**不发包**，只借路由表。
  /// 3. 拿到的地址必须是 `kGlobalUnicast` 或 `kUniqueLocal`；链路本地 / 回环 / IPv4-mapped /
  ///    文档前缀等一律 `UV_EADDRNOTAVAIL`（针孔候选不接受这类地址，见 `BuildPinholeCandidate`）。
  ///
  /// 没有任何 IPv6 出口时返回 libuv 负错误码（`UV_EADDRNOTAVAIL` / `UV_ENETUNREACH` 等）。
  Task<Result<Endpoint>> LocalIpv6(CancelToken token = {});

  /// 一键 IPv6 针孔：`request.ipv6_pinhole = true` + 本端口，本机 IPv6 由 `LocalIpv6()` 自动取
  /// （`options.upnp_ipv6_internal_client` 已填则不覆盖），然后走 `MapPortAuto()`。
  /// 也就是"不需要自己找 IPv6 地址、不需要自己拼 request"的针孔入口。
  Task<Result<nat::MappingLease>> MapPinholeAuto(nat::PortMapperOptions options = {},
                                                 CancelToken token = {});
  /// 把当前活动 PCP 租约的 FILTER 整组换掉（见 `nat::PortMapper::ReplacePcpFilters`）。
  /// 还没通过 MapPortAuto 建过映射 → `UV_ENOENT`；活动协议不是 PCP → `UV_ENOTSUP`。
  Task<Result<nat::MappingLease>> ReplacePcpFilters(
      std::vector<nat::PortMappingFilter> filters, CancelToken token = {});
#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
  /// 当前活动映射对应的 kDirectPublic 候选（未映射/租约丢失后为 nullopt）。
  std::optional<P2pCandidate> port_mapping_candidate() const;
#endif
  /// 租约丢失回调（续期失败/到期/网络变化）；在 loop 线程调用。
  void SetPortMappingLostCallback(
      std::function<void(const nat::MappingLostEvent&)> callback);
  /// RFC 5780 全套：三个目的地看同一个端口 → 映射行为；两组 change-request → 过滤行为。
  /// |server| 需要 `complete()` 才有完整结论，否则对应半边是 `kUnknown`。
  Task<Result<stun::Behavior>> DiscoverNat(const stun::Server& server, CancelToken token = {});
  /// 统一 NAT 画像（RFC 5780 单节点 / 多节点降级）：复用**当前主 UDP 端口**，
  /// 带单探针超时、重试、总预算和 mapped==local 早停，输出映射×过滤两轴、
  /// 标签与失败归因。UDP 完全不通时返回 `udp_blocked` 画像，而不是抛错误。
  Task<Result<NatProfile>> DiscoverNatProfile(const stun::Server& server,
                                               NatProbeOptions options = {},
                                               CancelToken token = {});
  /// Cached wrapper around DiscoverNatProfile(): returns a fresh cached profile
  /// for the server's family when one exists (TTL 600 s, `clock::uptime_ns()`),
  /// otherwise probes once, stores the result and returns it.  Call
  /// NatProfileCache::InvalidateOnNetworkChange() on route/network changes and
  /// consult ReprobeReason()/RecordConnectResult() for failure-triggered probes.
  Task<Result<NatProfile>> DiscoverNatProfileCached(const stun::Server& server,
                                                     NatProbeOptions options,
                                                     NatProfileCache& cache,
                                                     CancelToken token = {});
  /// 一次性把"我该怎么告诉服务端"算齐：行为 + srflx + 映射。
  Task<Result<NatReport>> Probe(const stun::Server& server, bool try_mapping = true,
                               CancelToken token = {});

 private:
  struct Impl;
  explicit Socket(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace p2p
}  // namespace uvpp
