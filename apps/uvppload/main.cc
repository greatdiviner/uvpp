// uvppload - uvppd 整链压测客户端（PLAN-SIGNALING §14 L9 第十四片）。
//
// SPDX-License-Identifier: MIT
//
// 它只做一件事：对着一个真跑起来的 `uvppd` 开 N 条信令连接（TLS/TCP 或 QUIC，由
// `--transport` 选），每条依次 Handshake → Register → 心跳，然后按阶段记录耗时，最后给
// P50/P95/P99。
//
//   ./apps/uvppload --endpoint 127.0.0.1:17000 --connections 200 --seconds 10
//   ./apps/uvppload --endpoint 127.0.0.1:17000 --connections 500 --json
//   ./apps/uvppload --endpoint 127.0.0.1:17000 --transport quic --alpn uvpp-signal/1
//
// 三个数字分别对应"用户能感知到什么"：
//   * connect_ms   TLS/TCP 是 TCP 建连（含内核 SYN 队列）；QUIC 是 UDP socket 创建并绑定
//                  （无 RTT），所以这一列在 QUIC 下恒接近 0；
//   * tls_ms       加密握手。TLS/TCP 是一次 TCP 上的完整 1.3 握手；QUIC 是 `Connect()` 到
//                  `ready()` 的整段 1.3 握手（含 1-RTT 的传输参数协商），这才是 QUIC 的
//                  "建连成本"，别把 connect_ms 当它；
//   * register_ms  Handshake 请求 + Register 请求两个来回——竞速（race）比的就是这一段。
//
// 两种传输走**同一套** `RunOne`：只有"怎么把字节送进一条已加密的流"和"帧要不要加长度前缀"
// 两处分叉（`OpenLink` 与 `Link::framing`），Handshake/Register/心跳/房间全段共用。
//
// 退出码 1 = 有连接在建连/TLS/Register 任一阶段失败（失败数按阶段分类打印）。
//
// `--insecure` 默认开着：压测环境用的都是自签证书，验链只会在客户端侧制造噪声。

#include <uvpp/core/loop.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/core/timer.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/transport/tls.h>
#include <uvpp/version.h>
#include <uvpp/features.h>

#if UVPP_HAS_NGTCP2
#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/transport/udp.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

namespace w = uvpp::signaling::wire;

using uvpp::Error;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Spawn;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpStream;
using uvpp::TlsStream;
using uvpp::signaling::wire::TransportType;
using uvpp::signaling::wire::Packet;
using uvpp::signaling::wire::PacketType;

using Clock = std::chrono::steady_clock;

struct Options {
  std::string endpoint = "127.0.0.1:7000";
  /// "tls"（默认，TLS/TCP）或 "quic"。两条路共用除建连与帧格式之外的全部逻辑。
  std::string transport = "tls";
  /// ALPN；空 = 按 transport 取默认（tls → "uvpp/1"，quic → "uvpp-signal/1"）。
  std::string alpn;
  int connections = 100;
  int batch = 16;
  int seconds = 5;
  int heartbeat_ms = 1000;
  bool json = false;
  /// 房间扇出模式（L9 第十五片）：0 = 关（只压建连/注册/心跳）。
  int room_size = 0;
  int announces = 0;
  int announce_interval_ms = 1000;
  int warmup_ms = 2000;
  /// 每次进程启动一个 nonce：幂等键（`client_msg_id`）在服务端 30 s 内是去重窗口，跨轮次
  /// 复用同一个键会让第二轮直接吃"重放"，根本没进房间。
  std::uint64_t run_id = 0;
};

Options ParseArgs(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    const char* next = (i + 1 < argc) ? argv[i + 1] : nullptr;
    if (std::strcmp(arg, "--endpoint") == 0 && next != nullptr) {
      options.endpoint = next;
      ++i;
    } else if (std::strcmp(arg, "--connections") == 0 && next != nullptr) {
      options.connections = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--batch") == 0 && next != nullptr) {
      options.batch = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--seconds") == 0 && next != nullptr) {
      options.seconds = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--heartbeat-ms") == 0 && next != nullptr) {
      options.heartbeat_ms = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--room-size") == 0 && next != nullptr) {
      options.room_size = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--announces") == 0 && next != nullptr) {
      options.announces = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--announce-interval-ms") == 0 && next != nullptr) {
      options.announce_interval_ms = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--warmup-ms") == 0 && next != nullptr) {
      options.warmup_ms = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--transport") == 0 && next != nullptr) {
      options.transport = next;
      ++i;
    } else if (std::strcmp(arg, "--alpn") == 0 && next != nullptr) {
      options.alpn = next;
      ++i;
    } else if (std::strcmp(arg, "--json") == 0) {
      options.json = true;
    } else if (std::strcmp(arg, "--help") == 0) {
      std::printf(
          "usage: uvppload [--endpoint host:port] [--connections N] [--batch K]\n"
          "                [--seconds S] [--heartbeat-ms MS] [--json]\n"
          "                [--room-size S] [--announces N] [--announce-interval-ms MS]\n"
          "                [--warmup-ms MS] [--transport tls|quic] [--alpn S]\n"
          "  --transport   tls（默认）= TLS/TCP 信令口；quic = QUIC 信令口（需 UVPP_NGTCP2）\n"
          "  --alpn        ALPN；缺省按 transport 取 uvpp/1 或 uvpp-signal/1\n"
          "  --batch      同时在建的连接数（默认 16）；调大压力更大，调小更平滑\n"
          "  --seconds    注册完成后保持并心跳的时长\n"
          "  --room-size  S>0 时进房间扇出模式：每 S 条连接同处一间（room-<i/S>），\n"
          "               房间第 0 号成员按 --announce-interval-ms 发 --announces 条 room.fanout\n"
          "  --warmup-ms  注册完成后等这么久再开始 announce（给同房间成员进房的时间）\n");
      std::exit(0);
    }
  }
  if (options.connections < 1) options.connections = 1;
  if (options.batch < 1) options.batch = 1;
  if (options.batch > options.connections) options.batch = options.connections;
  if (options.seconds < 0) options.seconds = 0;
  if (options.heartbeat_ms < 1) options.heartbeat_ms = 1;
  if (options.room_size < 0) options.room_size = 0;
  if (options.announces < 0) options.announces = 0;
  if (options.announce_interval_ms < 1) options.announce_interval_ms = 1;
  if (options.warmup_ms < 0) options.warmup_ms = 0;
  if (options.room_size == 0) options.announces = 0;
  if (options.transport != "tls" && options.transport != "quic") {
    std::fprintf(stderr, "uvppload: --transport must be tls or quic (got %s)\n",
                 options.transport.c_str());
    std::exit(2);
  }
  if (options.alpn.empty()) {
    options.alpn = options.transport == "quic" ? "uvpp-signal/1" : "uvpp/1";
  }
  options.run_id = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
  return options;
}

double Millis(Clock::duration span) {
  return std::chrono::duration<double, std::milli>(span).count();
}

struct Samples {
  void Add(double value) {
    std::lock_guard<std::mutex> lock(mutex);
    values.push_back(value);
  }
  std::size_t Count() const {
    std::lock_guard<std::mutex> lock(mutex);
    return values.size();
  }
  double Percentile(double fraction) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (values.empty()) return 0.0;
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    std::size_t index = static_cast<std::size_t>(std::floor(fraction * (sorted.size() - 1) + 0.5));
    if (index >= sorted.size()) index = sorted.size() - 1;
    return sorted[index];
  }
  double Max() const {
    std::lock_guard<std::mutex> lock(mutex);
    if (values.empty()) return 0.0;
    return *std::max_element(values.begin(), values.end());
  }
  mutable std::mutex mutex;
  std::vector<double> values;
};

struct Stats {
  Samples connect;
  Samples tls;
  Samples register_ms;
  std::atomic<int> tcp_failed{0};
  std::atomic<int> tls_failed{0};
  std::atomic<int> handshake_failed{0};
  std::atomic<int> register_failed{0};
  std::atomic<int> registered{0};
  std::atomic<int> heartbeats{0};
  std::atomic<int> heartbeat_failed{0};
  Samples fanout_ms;
  std::atomic<int> room_joined{0};
  std::atomic<int> room_join_failed{0};
  std::atomic<int> announce_sent{0};
  std::atomic<int> announce_failed{0};
  std::atomic<int> announce_acks{0};
  std::atomic<int> delivered{0};
  std::atomic<int> deliver_failed{0};
  std::atomic<int> finished{0};
};

Packet BasePacket(PacketType type, std::string request_id, std::uint64_t packet_id) {
  Packet packet;
  packet.header.version = w::kProtocolVersion;
  packet.header.type = type;
  packet.header.packet_id = packet_id;
  packet.header.request_id = std::move(request_id);
  packet.header.payload_encoding = w::kPayloadProtobuf;
  return packet;
}

/// 一条上行租户包（`kTenantMessage`）。房间号走 `TenantHeader.ext["room_id"]`，
/// 与 `uvppd --rooms` 的约定一致；`sent_ms` 只给接收端算扇出延迟用。
Packet TenantPacketFor(const Options& options, int index, std::string_view msg_type,
                       std::uint64_t tenant_seq, std::string request_id,
                       std::uint64_t packet_id) {
  w::TenantPacket tenant;
  tenant.header.tenant_id = "load";
  tenant.header.app_id = "load-app";
  tenant.header.tenant_msg_type = std::string(msg_type);
  tenant.header.tenant_seq = tenant_seq;
  tenant.header.client_msg_id = "c" + std::to_string(options.run_id) + "-" + std::to_string(index) +
                               "-" + std::to_string(tenant_seq);
  tenant.header.version = 1;
  const std::string room_id = "room-" + std::to_string(index / std::max(1, options.room_size));
  tenant.header.ext["room_id"] = room_id;
  char stamp[32];
  const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                          Clock::now().time_since_epoch())
                          .count();
  std::snprintf(stamp, sizeof(stamp), "%lld", static_cast<long long>(now_us));
  tenant.header.ext["sent_us"] = stamp;
  tenant.payload = room_id;

  Packet packet =
      BasePacket(PacketType::kTenantMessage, std::move(request_id), packet_id);
  packet.header.tenant_id = "load";
  packet.header.app_id = "load-app";
  auto payload = w::EncodeTenantPacket(tenant);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Task<Result<Packet>> ReadPacket(const std::shared_ptr<Stream>& stream, w::FrameDecoder* decoder,
                                std::chrono::milliseconds timeout) {
  const Clock::time_point deadline = Clock::now() + timeout;
  for (;;) {
    auto next = decoder->Next();
    if (!next) co_return Error(next.error());
    if (next->has_value()) {
      auto packet = w::DecodePacket(**next);
      if (!packet) co_return Error(packet.error());
      co_return *packet;
    }
    if (Clock::now() >= deadline) co_return Error(UV_ETIMEDOUT);
    auto chunk = co_await stream->Read();
    if (!chunk) co_return Error(chunk.error());
    auto appended = decoder->Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) co_return Error(appended.error());
  }
}

Task<Result<void>> SendPacket(const std::shared_ptr<Stream>& stream, TransportType framing,
                              const Packet& packet) {
  auto encoded = w::EncodeFramedPacket(framing, packet);
  if (!encoded) co_return Error(encoded.error());
  auto written = co_await stream->Write(*encoded);
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

/// 保持期的读侧（与发送侧分开跑）。`Stream::Read()` 会一直阻塞到有数据，把读写塞进同一个
/// 循环就没法按时发心跳/announce——那条路在 45 s 心跳超时后才会被服务端踢醒。
struct HoldState {
  std::atomic<int> stop{0};
  std::atomic<int> reader_done{0};
};

Task<void> ReaderLoop(std::shared_ptr<Stream> stream, std::shared_ptr<w::FrameDecoder> decoder,
                      Stats* stats, std::shared_ptr<HoldState> hold) {
  for (;;) {
    auto frame = co_await ReadPacket(stream, decoder.get(), std::chrono::hours(1));
    if (!frame) {
      // 收尾阶段主动关流会走到这里；只有"还在保持期就断了"才算失败。
      if (hold->stop.load() == 0) stats->heartbeat_failed.fetch_add(1, std::memory_order_relaxed);
      hold->reader_done = 1;
      co_return;
    }
    if (frame->header.type == PacketType::kHeartbeatResponse) {
      stats->heartbeats.fetch_add(1, std::memory_order_relaxed);
    } else if (frame->header.type == PacketType::kAck) {
      stats->announce_acks.fetch_add(1, std::memory_order_relaxed);
    } else if (frame->header.type == PacketType::kError) {
      stats->announce_failed.fetch_add(1, std::memory_order_relaxed);
    } else if (frame->header.type == PacketType::kPushDeliver) {
      auto deliver = w::DecodePushDeliver(frame->payload);
      if (!deliver) {
        stats->deliver_failed.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      auto tenant = w::DecodeTenantPacket(deliver->tenant_packet);
      if (!tenant) {
        stats->deliver_failed.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      stats->delivered.fetch_add(1, std::memory_order_relaxed);
      const auto stamp = tenant->header.ext.find("sent_us");
      if (stamp != tenant->header.ext.end()) {
        const long long sent_us = std::atoll(stamp->second.c_str());
        const auto received_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                     Clock::now().time_since_epoch())
                                     .count();
        if (sent_us > 0 && received_us >= sent_us) {
          stats->fanout_ms.Add(static_cast<double>(received_us - sent_us) / 1000.0);
        }
      }
    }
  }
}

/// 一条已加密的字节流 + "怎么把它关掉" + "帧要不要长度前缀"。
///
/// 只有这三件事在 TLS/TCP 与 QUIC 之间不同：`stream`/`close` 由 `OpenLink` 造，
/// `framing` 决定 `EncodeFramedPacket` 走 TCP 长度帧还是 QUIC 裸帧。
struct Link {
  std::shared_ptr<Stream> stream;
  TransportType framing = TransportType::kTlsTcp;
  std::function<void()> close;
  /// 首段耗时（TCP 建连 / UDP 绑定）与次段耗时（加密握手）。两段分开报不是装饰：
  /// QUIC 的首段几乎为 0、握手全在次段，混成一列就分不出"内核没排队"和"握手很快"。
  double connect_ms = 0.0;
  double secure_ms = 0.0;
};

/// `OpenLink` 的结果。`stage` 说明失败落在哪一段：0 = 成功，1 = 建连，2 = 加密握手，
/// 3 = 其它（证书、参数、ALPN 协商等）。压测报告按 stage 分类计数，不再靠猜。
struct OpenedLink {
  int stage = 0;
  int error = 0;
  Link link;
};

Task<OpenedLink> OpenTlsLink(const Options& options, uvpp::Endpoint target,
                             const std::shared_ptr<uvpp::TlsContext>& context) {
  OpenedLink out;
  const auto start = Clock::now();
  int error = 0;
  auto socket = uvpp::Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    out.stage = 1;
    out.error = error;
    co_return out;
  }
  auto raw = TcpStream::Create(socket);
  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    out.stage = 1;
    out.error = connected.error();
    raw->Close();
    co_return out;
  }
  out.link.connect_ms = Millis(Clock::now() - start);

  // 客户端上下文与证书名都用调用方给的；`verify_peer=false` 时自签证书也能过。
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out.stage = 3;
    out.error = error;
    raw->Close();
    co_return out;
  }
  const auto secure_start = Clock::now();
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out.stage = 2;
    out.error = handshake.error();
    tls->Close();
    co_return out;
  }
  out.link.secure_ms = Millis(Clock::now() - secure_start);
  out.link.stream = tls;
  out.link.framing = TransportType::kTlsTcp;
  out.link.close = [tls]() { tls->Close(); };
  co_return out;
}

#if UVPP_HAS_NGTCP2
/// QUIC 客户端：一条自己的 UDP socket + 一个 `Ngtcp2Backend`（服务端那一侧是
/// `QuicAccessListener`，两边都靠"0 = 发出去了"的 `QuicSendFn` 约定）。
///
/// `Connect()` 只是把 Initial 塞进队列就返回，所以**握手完成只能等 `ready()`**——
/// 拿 `Connect()` 的返回值当"握上了"会把握手耗时瞒报成入队耗时。
Task<OpenedLink> OpenQuicLink(const Options& options, uvpp::Endpoint target) {
  OpenedLink out;
  const auto start = Clock::now();
  int error = 0;
  auto udp = uvpp::Udp::Create(Loop::Current(), &error);
  if (udp == nullptr) {
    out.stage = 1;
    out.error = error;
    co_return out;
  }
  if (const int bound = udp->Bind(uvpp::Endpoint::FromString("0.0.0.0:0")); bound != 0) {
    out.stage = 1;
    out.error = bound;
    co_return out;
  }

  uvpp::p2p::Ngtcp2Options quic_options;
  quic_options.alpn = options.alpn;
  quic_options.verify_peer = false;  // 与 TLS 侧同一口径：压测环境是自签证书
  quic_options.sni = "localhost";
  quic_options.local = udp->Local();
  auto created = uvpp::p2p::Ngtcp2Backend::Create(Loop::Current(), std::move(quic_options));
  if (!created) {
    out.stage = 3;
    out.error = created.error();
    co_return out;
  }
  std::shared_ptr<uvpp::p2p::Ngtcp2Backend> backend = *created;

  uvpp::p2p::QuicBackendContext ctx;
  ctx.peer = target;
  ctx.security = uvpp::SecurityMode::kTransportNative;
  ctx.alpn = options.alpn;
  ctx.send = [udp](const uvpp::Endpoint& to, std::span<const std::uint8_t> bytes) {
    const int sent = udp->TrySend(
        to, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    return sent < 0 ? sent : 0;  // QuicSendFn：0 = 成功，正数会被后端当 EIO
  };
  if (!backend->Attach(std::move(ctx))) {
    out.stage = 3;
    out.error = UV_EINVAL;
    co_return out;
  }
  const int recv = udp->RecvStart(
      [backend](int status, const uvpp::Endpoint& from, std::string_view data) {
        if (status != 0) return;
        (void)backend->FeedDatagram(
            from, std::span<const std::uint8_t>(
                      reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
      });
  if (recv != 0) {
    out.stage = 1;
    out.error = recv;
    co_return out;
  }
  out.link.connect_ms = Millis(Clock::now() - start);

  const auto secure_start = Clock::now();
  auto connected = co_await backend->Connect(target);
  if (!connected) {
    out.stage = 2;
    out.error = connected.error();
    backend->Close();
    udp->RecvStop();
    co_return out;
  }
  const auto deadline = Clock::now() + std::chrono::seconds(10);
  while (!backend->ready() && Clock::now() < deadline) {
    co_await uvpp::SleepFor(std::chrono::milliseconds(1));
  }
  if (!backend->ready()) {
    out.stage = 2;
    out.error = UV_ETIMEDOUT;
    backend->Close();
    udp->RecvStop();
    co_return out;
  }
  out.link.secure_ms = Millis(Clock::now() - secure_start);
  out.link.stream = backend->stream();
  out.link.framing = TransportType::kQuic;
  out.link.close = [backend, udp]() {
    backend->Close();
    udp->RecvStop();
  };
  co_return out;
}
#endif  // UVPP_HAS_NGTCP2

Task<OpenedLink> OpenLink(const Options& options, uvpp::Endpoint target,
                          const std::shared_ptr<uvpp::TlsContext>& context) {
  if (options.transport == "quic") {
#if UVPP_HAS_NGTCP2
    co_return co_await OpenQuicLink(options, target);
#else
    OpenedLink out;
    out.stage = 3;
    out.error = UV_ENOTSUP;
    co_return out;
#endif
  }
  co_return co_await OpenTlsLink(options, target, context);
}

/// 一条连接的完整生命周期：建连 → TLS → Handshake → Register → 心跳 → 关闭。
Task<void> RunOne(const Options& options, uvpp::Endpoint target,
                  std::shared_ptr<uvpp::TlsContext> context, Stats* stats, int index) {
  auto opened = co_await OpenLink(options, target, context);
  if (opened.stage != 0) {
    // 1 = 建连，2 = 加密握手，3 = 证书/参数/ALPN。分三档而不是"失败"一个数，是因为
    // 这三档指向完全不同的东西：内核排队、密码学、配置。
    if (opened.stage == 1) {
      stats->tcp_failed.fetch_add(1, std::memory_order_relaxed);
    } else {
      stats->tls_failed.fetch_add(1, std::memory_order_relaxed);
    }
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }
  Link link = std::move(opened.link);
  const auto secure_at = Clock::now();
  stats->connect.Add(link.connect_ms);
  stats->tls.Add(link.secure_ms);

  std::shared_ptr<Stream> stream = link.stream;
  auto decoder = std::make_shared<w::FrameDecoder>(link.framing);

  w::HandshakeRequest handshake;
  handshake.client_version = static_cast<std::uint32_t>(UVPP_VERSION_MAJOR * 10000 +
                                                        UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH);
  handshake.platform = "linux";
  // 每一轮用一套全新的设备/注册标识：服务端的 peer 身份由 `client_register_id` 派生，
  // 标识不变就会撞上**上一轮**遗留的序号窗口（`seq` 已经推进过），本轮包被当重复回放。
  handshake.device_id = "load-" + std::to_string(options.run_id) + "-" + std::to_string(index);
  handshake.supported_transports = 1u | 2u | 4u;
  handshake.network_type = "wifi";
  handshake.client_time_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
  handshake.nonce = "load-nonce-" + std::to_string(index);

  auto handshake_payload = w::EncodeHandshakeRequest(handshake);
  if (!handshake_payload) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }
  Packet handshake_packet =
      BasePacket(PacketType::kHandshakeRequest, "hs-" + std::to_string(index), 1);
  handshake_packet.payload = *handshake_payload;
  auto sent = co_await SendPacket(stream, link.framing, handshake_packet);
  if (!sent) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }
  // 只关心"有没有回包、多久回来"：内容由服务端决定，压测不解析。
  auto handshake_reply = co_await ReadPacket(stream, decoder.get(), std::chrono::seconds(10));
  if (!handshake_reply || handshake_reply->header.type != PacketType::kHandshakeResponse) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }

  // 空 peer_id + 长期凭证：让服务端按"首次注册"分配 peer（等价于线上新设备首启）。
  w::RegisterRequest register_request;
  register_request.peer_id.clear();
  register_request.credential = "load-credential";
  register_request.session_token.clear();
  register_request.last_seq = 0;
  register_request.client_register_id =
      "load-" + std::to_string(options.run_id) + "-" + std::to_string(index);
  register_request.client_version = handshake.client_version;
  register_request.platform = "linux";
  register_request.region = "local";
  register_request.isp = "test";
  register_request.device_id = handshake.device_id;

  auto register_payload = w::EncodeRegisterRequest(register_request);
  if (!register_payload) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }
  Packet register_packet =
      BasePacket(PacketType::kRegisterRequest, "reg-" + std::to_string(index), 2);
  register_packet.payload = *register_payload;
  auto register_sent = co_await SendPacket(stream, link.framing, register_packet);
  if (!register_sent) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }
  auto register_reply = co_await ReadPacket(stream, decoder.get(), std::chrono::seconds(10));
  if (!register_reply || register_reply->header.type != PacketType::kRegisterResponse) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    link.close();
    co_return;
  }
  stats->register_ms.Add(Millis(Clock::now() - secure_at));
  stats->registered.fetch_add(1, std::memory_order_relaxed);

  // 房间模式：注册完先进房，进房 Ack 拿到"房间里有几个人"（房间号固定为 room-<i/S>）。
  const bool room_mode = options.room_size > 0;
  std::uint64_t tenant_seq = 1;
  std::uint64_t packet_id = 3;
  if (room_mode) {
    Packet join = TenantPacketFor(options, index, "room.join", tenant_seq,
                                  "rj-" + std::to_string(index), packet_id++);
    ++tenant_seq;
    auto joined = co_await SendPacket(stream, link.framing, join);
    if (!joined) {
      stats->room_join_failed.fetch_add(1, std::memory_order_relaxed);
      stats->finished.fetch_add(1, std::memory_order_relaxed);
      link.close();
      co_return;
    }
    bool acked = false;
    for (int attempt = 0; attempt < 10 && !acked; ++attempt) {
      auto reply = co_await ReadPacket(stream, decoder.get(), std::chrono::seconds(10));
      if (!reply) break;
      if (reply->header.type == PacketType::kAck) {
        acked = true;
        break;
      }
      if (reply->header.type != PacketType::kError) break;
      // 租户档限流是可重试的（服务端会带 retry_after_ms）：等一等、用同一份字节重发。
      // 真客户端也是这么干的，压测工具不重试的话量到的是"限流器"而不是"进房能力"。
      auto error = w::DecodeError(reply->payload);
      if (!error || !error->retryable ||
          error->code != static_cast<std::uint32_t>(w::ErrorCode::kRateLimited)) {
        break;
      }
      std::uint32_t wait_ms = error->retry_after_ms == 0 ? 50 : error->retry_after_ms;
      if (wait_ms > 1000) wait_ms = 1000;
      co_await uvpp::SleepFor(std::chrono::milliseconds(wait_ms));
      auto resent = co_await SendPacket(stream, link.framing, join);
      if (!resent) break;
    }
    if (!acked) {
      stats->room_join_failed.fetch_add(1, std::memory_order_relaxed);
      stats->finished.fetch_add(1, std::memory_order_relaxed);
      link.close();
      co_return;
    }
    stats->room_joined.fetch_add(1, std::memory_order_relaxed);
  }

  if (room_mode) {
    // 扇出压测的"开始"必须等所有人进完房：早 announce 会打给空气（房间还不满），
    // 量出来的 delivered 会小于 members-1 的乘积，看着像丢帧。
    const auto barrier_deadline = Clock::now() + std::chrono::seconds(30);
    while (stats->room_joined.load() < options.connections && Clock::now() < barrier_deadline) {
      co_await uvpp::SleepFor(std::chrono::milliseconds(5));
    }
  }

  // 保持期：读侧与发侧分开跑。读侧一进 `Stream::Read()` 就阻塞到有数据，和发送调度塞进
  // 同一个循环会让心跳只在"收到别人的帧"之后才发得出去——空闲连接会一直卡到服务端 45 s
  // 心跳超时，量到的全是超时而不是负载。
  const bool speaker = room_mode && (index % std::max(1, options.room_size)) == 0;
  auto hold = std::make_shared<HoldState>();
  (void)Spawn(uvpp::Loop::Current(), ReaderLoop(stream, decoder, stats, hold));

  const auto hold_until = Clock::now() + std::chrono::seconds(options.seconds);
  auto next_heartbeat = Clock::now() + std::chrono::milliseconds(options.heartbeat_ms);
  auto next_announce = Clock::now() + std::chrono::milliseconds(options.warmup_ms);
  int announces_left = speaker ? options.announces : 0;

  while (Clock::now() < hold_until) {
    const auto now = Clock::now();
    if (now >= next_heartbeat) {
      w::HeartbeatRequest heartbeat;
      heartbeat.client_time_ms = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
      auto heartbeat_payload = w::EncodeHeartbeatRequest(heartbeat);
      Packet heartbeat_packet =
          BasePacket(PacketType::kHeartbeatRequest, "hb-" + std::to_string(packet_id), packet_id);
      heartbeat_packet.payload = heartbeat_payload ? *heartbeat_payload : std::string();
      ++packet_id;
      auto heartbeat_sent = co_await SendPacket(stream, link.framing, heartbeat_packet);
      if (!heartbeat_sent) {
        stats->heartbeat_failed.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      next_heartbeat = now + std::chrono::milliseconds(options.heartbeat_ms);
    }
    if (announces_left > 0 && now >= next_announce) {
      Packet announce = TenantPacketFor(options, index, "room.fanout", tenant_seq,
                                        "ann-" + std::to_string(packet_id), packet_id);
      ++tenant_seq;
      ++packet_id;
      auto sent_announce = co_await SendPacket(stream, link.framing, announce);
      if (!sent_announce) {
        stats->announce_failed.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      stats->announce_sent.fetch_add(1, std::memory_order_relaxed);
      --announces_left;
      next_announce = now + std::chrono::milliseconds(options.announce_interval_ms);
    }

    auto wake = hold_until;
    if (next_heartbeat < wake) wake = next_heartbeat;
    if (announces_left > 0 && next_announce < wake) wake = next_announce;
    auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(wake - Clock::now());
    if (wait.count() < 1) wait = std::chrono::milliseconds(1);
    co_await uvpp::SleepFor(wait);
  }

  hold->stop = 1;
  link.close();
  for (int i = 0; i < 100 && hold->reader_done.load() == 0; ++i) {
    co_await uvpp::SleepFor(std::chrono::milliseconds(1));
  }
  stats->finished.fetch_add(1, std::memory_order_relaxed);
  co_return;
}

void PrintReport(const Options& options, const Stats& stats, double wall_ms) {
  const int failures = stats.tcp_failed.load() + stats.tls_failed.load() +
                       stats.handshake_failed.load() + stats.register_failed.load();
  if (options.json) {
    std::printf(
        "{\"transport\":\"%s\",\"connections\":%d,\"registered\":%zu,\"failures\":%d,"
        "\"tcp_failed\":%d,\"tls_failed\":%d,\"handshake_failed\":%d,\"register_failed\":%d,"
        "\"heartbeats\":%d,\"heartbeat_failed\":%d,\"wall_ms\":%.1f,"
        "\"room_size\":%d,\"room_joined\":%d,\"room_join_failed\":%d,"
        "\"announce_sent\":%d,\"announce_failed\":%d,\"announce_acks\":%d,"
        "\"delivered\":%d,\"deliver_failed\":%d,"
        "\"fanout_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f},"
        "\"connect_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f},"
        "\"tls_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f},"
        "\"register_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f}}\n",
        options.transport.c_str(), options.connections, stats.register_ms.Count(), failures,
        stats.tcp_failed.load(),
        stats.tls_failed.load(), stats.handshake_failed.load(), stats.register_failed.load(),
        stats.heartbeats.load(), stats.heartbeat_failed.load(), wall_ms, options.room_size,
        stats.room_joined.load(), stats.room_join_failed.load(), stats.announce_sent.load(),
        stats.announce_failed.load(), stats.announce_acks.load(), stats.delivered.load(),
        stats.deliver_failed.load(), stats.fanout_ms.Percentile(0.50),
        stats.fanout_ms.Percentile(0.95), stats.fanout_ms.Percentile(0.99),
        stats.fanout_ms.Max(),
        stats.connect.Percentile(0.50), stats.connect.Percentile(0.95),
        stats.connect.Percentile(0.99), stats.connect.Max(), stats.tls.Percentile(0.50),
        stats.tls.Percentile(0.95), stats.tls.Percentile(0.99), stats.tls.Max(),
        stats.register_ms.Percentile(0.50), stats.register_ms.Percentile(0.95),
        stats.register_ms.Percentile(0.99), stats.register_ms.Max());
    return;
  }

  std::printf("uvppload: %d connection(s) to %s over %s, %d registered, %d failed\n",
              options.connections, options.endpoint.c_str(), options.transport.c_str(),
              static_cast<int>(stats.register_ms.Count()), failures);
  if (failures != 0) {
    std::printf("  failures: tcp %d / tls %d / handshake %d / register %d\n",
                stats.tcp_failed.load(), stats.tls_failed.load(), stats.handshake_failed.load(),
                stats.register_failed.load());
  }
  std::printf("  connect  p50 %7.2f ms  p95 %7.2f ms  p99 %7.2f ms  max %7.2f ms\n",
              stats.connect.Percentile(0.50), stats.connect.Percentile(0.95),
              stats.connect.Percentile(0.99), stats.connect.Max());
  std::printf("  tls      p50 %7.2f ms  p95 %7.2f ms  p99 %7.2f ms  max %7.2f ms\n",
              stats.tls.Percentile(0.50), stats.tls.Percentile(0.95),
              stats.tls.Percentile(0.99), stats.tls.Max());
  std::printf("  register p50 %7.2f ms  p95 %7.2f ms  p99 %7.2f ms  max %7.2f ms\n",
              stats.register_ms.Percentile(0.50), stats.register_ms.Percentile(0.95),
              stats.register_ms.Percentile(0.99), stats.register_ms.Max());
  std::printf("  heartbeats %d (failed %d), wall %.1f ms\n", stats.heartbeats.load(),
              stats.heartbeat_failed.load(), wall_ms);
  if (options.room_size > 0) {
    std::printf("  rooms    size %d, joined %d (failed %d)\n", options.room_size,
                stats.room_joined.load(), stats.room_join_failed.load());
    std::printf("  announce sent %d (failed %d), acks %d\n", stats.announce_sent.load(),
                stats.announce_failed.load(), stats.announce_acks.load());
    std::printf("  fanout   received %d (decode failed %d)\n", stats.delivered.load(),
                stats.deliver_failed.load());
    std::printf("  fanout   p50 %7.2f ms  p95 %7.2f ms  p99 %7.2f ms  max %7.2f ms\n",
                stats.fanout_ms.Percentile(0.50), stats.fanout_ms.Percentile(0.95),
                stats.fanout_ms.Percentile(0.99), stats.fanout_ms.Max());
  }
}

}  // namespace

int main(int argc, char** argv) {
  const Options options = ParseArgs(argc, argv);

  int error = 0;
  auto loop = Loop::Create(&error);
  if (loop == nullptr) {
    std::fprintf(stderr, "uvppload: loop: %s\n", uvpp::StrError(error).c_str());
    return 1;
  }

  const uvpp::Endpoint target = uvpp::Endpoint::FromString(options.endpoint.c_str());
  if (!target.valid()) {
    std::fprintf(stderr, "uvppload: bad --endpoint %s\n", options.endpoint.c_str());
    return 1;
  }

  // QUIC 的身份校验走 ngtcp2/picotls 自己的 PEM 路径，不需要（也不需要能建）TlsContext。
  std::shared_ptr<uvpp::TlsContext> context;
  if (options.transport == "quic") {
#if !UVPP_HAS_NGTCP2
    std::fprintf(stderr,
                 "uvppload: this binary was built without UVPP_NGTCP2, --transport quic is "
                 "unavailable (rebuild with -DUVPP_NGTCP2=ON)\n");
    return 2;
#endif
  } else {
    uvpp::TlsOptions tls_options;
    tls_options.role = uvpp::TlsRole::kClient;
    tls_options.verify_peer = false;  // 压测环境是自签证书，验链只会制造噪声
    tls_options.server_name = "localhost";
    tls_options.alpn_protocols = {options.alpn};
    context = uvpp::TlsContext::Create(tls_options, &error);
    if (context == nullptr) {
      std::fprintf(stderr, "uvppload: tls context: %s\n", uvpp::StrError(error).c_str());
      return 1;
    }
  }

  auto stats = std::make_shared<Stats>();
  // 只让 batch 条同时在建：一次性铺满会把压力全丢给内核 SYN 队列，量到的是丢弃而不是服务端。
  const auto wall_start = Clock::now();

  struct Driver {
    Options options;
    uvpp::Endpoint target;
    std::shared_ptr<uvpp::TlsContext> context;
    std::shared_ptr<Stats> stats;
  };
  auto driver = std::make_shared<Driver>(
      Driver{options, target, context, stats});

  auto open_all = [driver]() -> Task<void> {
    for (int i = 0; i < driver->options.connections; ++i) {
      (void)Spawn(Loop::Current(), RunOne(driver->options, driver->target, driver->context,
                                          driver->stats.get(), i));
      // 每 batch 条等一次"上一批至少过半注册完成"，让在建数量稳定在 batch 附近。
      // 这里等 `registered` 而不是 `finished`：`finished` 要等整段保持期结束，
      // 用它会变成"一批一批串行压测"，量到的吞吐只有 batch / hold。
      if ((i + 1) % driver->options.batch == 0) {
        const int target_registered = i + 1 - driver->options.batch / 2;
        while (driver->stats->registered.load() < target_registered) {
          co_await uvpp::SleepFor(std::chrono::milliseconds(2));
        }
      }
    }
    co_return;
  };

  (void)Spawn(loop.get(), open_all());

  // `RunUntilIdle()` 一直在 loop 线程上跑到"最后一个协程也收尾"为止：
  // 心跳保持期靠 `SleepFor` 的定时器推进，不需要手动 `RunOnce()` 轮询。
  (void)loop->RunUntilIdle();
  const double wall_ms = Millis(Clock::now() - wall_start);

  PrintReport(options, *stats, wall_ms);

  const int failures = stats->tcp_failed.load() + stats->tls_failed.load() +
                       stats->handshake_failed.load() + stats->register_failed.load();
  return failures == 0 ? 0 : 1;
}
