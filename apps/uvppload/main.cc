// uvppload - uvppd 整链压测客户端（PLAN-SIGNALING §14 L9 第十四片）。
//
// SPDX-License-Identifier: MIT
//
// 它只做一件事：对着一个真跑起来的 `uvppd` 开 N 条 TLS/TCP 信令连接，每条依次
// Handshake → Register → 心跳，然后按阶段记录耗时，最后给 P50/P95/P99。
//
//   ./apps/uvppload --endpoint 127.0.0.1:17000 --connections 200 --seconds 10
//   ./apps/uvppload --endpoint 127.0.0.1:17000 --connections 500 --json
//
// 三个数字分别对应"用户能感知到什么"：
//   * connect_ms   TCP 建连（含内核 SYN 队列）；
//   * tls_ms       证书交换（自签证书时就是一次完整握手，没有会话复用）；
//   * register_ms  Handshake 请求 + Register 请求两个来回——竞速（race）比的就是这一段。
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
using uvpp::signaling::wire::Packet;
using uvpp::signaling::wire::PacketType;

using Clock = std::chrono::steady_clock;

struct Options {
  std::string endpoint = "127.0.0.1:7000";
  int connections = 100;
  int batch = 16;
  int seconds = 5;
  int heartbeat_ms = 1000;
  bool json = false;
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
    } else if (std::strcmp(arg, "--json") == 0) {
      options.json = true;
    } else if (std::strcmp(arg, "--help") == 0) {
      std::printf(
          "usage: uvppload [--endpoint host:port] [--connections N] [--batch K]\n"
          "                [--seconds S] [--heartbeat-ms MS] [--json]\n"
          "  --batch      同时在建的连接数（默认 16）；调大压力更大，调小更平滑\n"
          "  --seconds    注册完成后保持并心跳的时长\n");
      std::exit(0);
    }
  }
  if (options.connections < 1) options.connections = 1;
  if (options.batch < 1) options.batch = 1;
  if (options.batch > options.connections) options.batch = options.connections;
  if (options.seconds < 0) options.seconds = 0;
  if (options.heartbeat_ms < 1) options.heartbeat_ms = 1;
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

Task<Result<void>> SendPacket(const std::shared_ptr<Stream>& stream, const Packet& packet) {
  auto encoded = w::EncodeFramedPacket(w::TransportType::kTlsTcp, packet);
  if (!encoded) co_return Error(encoded.error());
  auto written = co_await stream->Write(*encoded);
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

/// 一条连接的完整生命周期：建连 → TLS → Handshake → Register → 心跳 → 关闭。
Task<void> RunOne(const Options& options, uvpp::Endpoint target,
                  std::shared_ptr<uvpp::TlsContext> context, Stats* stats, int index) {
  const auto start = Clock::now();

  int error = 0;
  auto socket = uvpp::Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    stats->tcp_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }
  auto raw = TcpStream::Create(socket);
  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    stats->tcp_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    raw->Close();
    co_return;
  }
  const auto connected_at = Clock::now();
  stats->connect.Add(Millis(connected_at - start));

  // 客户端上下文与证书名都用调用方给的；`verify_peer=false` 时自签证书也能过。
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    stats->tls_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    raw->Close();
    co_return;
  }
  auto tls_handshake = co_await tls->Handshake();
  if (!tls_handshake) {
    stats->tls_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  const auto tls_at = Clock::now();
  stats->tls.Add(Millis(tls_at - connected_at));

  std::shared_ptr<Stream> stream = tls;
  w::FrameDecoder decoder(w::TransportType::kTlsTcp);

  w::HandshakeRequest handshake;
  handshake.client_version = static_cast<std::uint32_t>(UVPP_VERSION_MAJOR * 10000 +
                                                        UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH);
  handshake.platform = "linux";
  handshake.device_id = "load-" + std::to_string(index);
  handshake.supported_transports = 1u | 2u | 4u;
  handshake.network_type = "wifi";
  handshake.client_time_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
  handshake.nonce = "load-nonce-" + std::to_string(index);

  auto handshake_payload = w::EncodeHandshakeRequest(handshake);
  if (!handshake_payload) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  Packet handshake_packet =
      BasePacket(PacketType::kHandshakeRequest, "hs-" + std::to_string(index), 1);
  handshake_packet.payload = *handshake_payload;
  auto sent = co_await SendPacket(stream, handshake_packet);
  if (!sent) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  // 只关心"有没有回包、多久回来"：内容由服务端决定，压测不解析。
  auto handshake_reply = co_await ReadPacket(stream, &decoder, std::chrono::seconds(10));
  if (!handshake_reply || handshake_reply->header.type != PacketType::kHandshakeResponse) {
    stats->handshake_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }

  // 空 peer_id + 长期凭证：让服务端按"首次注册"分配 peer（等价于线上新设备首启）。
  w::RegisterRequest register_request;
  register_request.peer_id.clear();
  register_request.credential = "load-credential";
  register_request.session_token.clear();
  register_request.last_seq = 0;
  register_request.client_register_id = "load-" + std::to_string(index);
  register_request.client_version = handshake.client_version;
  register_request.platform = "linux";
  register_request.region = "local";
  register_request.isp = "test";
  register_request.device_id = handshake.device_id;

  auto register_payload = w::EncodeRegisterRequest(register_request);
  if (!register_payload) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  Packet register_packet =
      BasePacket(PacketType::kRegisterRequest, "reg-" + std::to_string(index), 2);
  register_packet.payload = *register_payload;
  auto register_sent = co_await SendPacket(stream, register_packet);
  if (!register_sent) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  auto register_reply = co_await ReadPacket(stream, &decoder, std::chrono::seconds(10));
  if (!register_reply || register_reply->header.type != PacketType::kRegisterResponse) {
    stats->register_failed.fetch_add(1, std::memory_order_relaxed);
    stats->finished.fetch_add(1, std::memory_order_relaxed);
    tls->Close();
    co_return;
  }
  stats->register_ms.Add(Millis(Clock::now() - tls_at));
  stats->registered.fetch_add(1, std::memory_order_relaxed);

  // 保持期：按固定间隔心跳，并读回响应（不读的话接收缓冲会一直涨，读数失真）。
  const auto hold_until = Clock::now() + std::chrono::seconds(options.seconds);
  std::uint64_t packet_id = 3;
  while (Clock::now() < hold_until) {
    co_await uvpp::SleepFor(std::chrono::milliseconds(options.heartbeat_ms));
    if (Clock::now() >= hold_until) break;
    w::HeartbeatRequest heartbeat;
    heartbeat.client_time_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
            .count());
    auto heartbeat_payload = w::EncodeHeartbeatRequest(heartbeat);
    if (!heartbeat_payload) break;
    Packet heartbeat_packet =
        BasePacket(PacketType::kHeartbeatRequest, "hb-" + std::to_string(packet_id), packet_id);
    heartbeat_packet.payload = *heartbeat_payload;
    ++packet_id;
    auto heartbeat_sent = co_await SendPacket(stream, heartbeat_packet);
    if (!heartbeat_sent) {
      stats->heartbeat_failed.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    auto heartbeat_reply = co_await ReadPacket(stream, &decoder, std::chrono::seconds(10));
    if (!heartbeat_reply) {
      stats->heartbeat_failed.fetch_add(1, std::memory_order_relaxed);
      break;
    }
    stats->heartbeats.fetch_add(1, std::memory_order_relaxed);
  }

  tls->Close();
  stats->finished.fetch_add(1, std::memory_order_relaxed);
  co_return;
}

void PrintReport(const Options& options, const Stats& stats, double wall_ms) {
  const int failures = stats.tcp_failed.load() + stats.tls_failed.load() +
                       stats.handshake_failed.load() + stats.register_failed.load();
  if (options.json) {
    std::printf(
        "{\"connections\":%d,\"registered\":%zu,\"failures\":%d,"
        "\"tcp_failed\":%d,\"tls_failed\":%d,\"handshake_failed\":%d,\"register_failed\":%d,"
        "\"heartbeats\":%d,\"heartbeat_failed\":%d,\"wall_ms\":%.1f,"
        "\"connect_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f},"
        "\"tls_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f},"
        "\"register_ms\":{\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"max\":%.2f}}\n",
        options.connections, stats.register_ms.Count(), failures, stats.tcp_failed.load(),
        stats.tls_failed.load(), stats.handshake_failed.load(), stats.register_failed.load(),
        stats.heartbeats.load(), stats.heartbeat_failed.load(), wall_ms,
        stats.connect.Percentile(0.50), stats.connect.Percentile(0.95),
        stats.connect.Percentile(0.99), stats.connect.Max(), stats.tls.Percentile(0.50),
        stats.tls.Percentile(0.95), stats.tls.Percentile(0.99), stats.tls.Max(),
        stats.register_ms.Percentile(0.50), stats.register_ms.Percentile(0.95),
        stats.register_ms.Percentile(0.99), stats.register_ms.Max());
    return;
  }

  std::printf("uvppload: %d connection(s) to %s, %d registered, %d failed\n", options.connections,
              options.endpoint.c_str(), static_cast<int>(stats.register_ms.Count()), failures);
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

  uvpp::TlsOptions tls_options;
  tls_options.role = uvpp::TlsRole::kClient;
  tls_options.verify_peer = false;  // 压测环境是自签证书，验链只会制造噪声
  tls_options.server_name = "localhost";
  tls_options.alpn_protocols = {"uvpp/1"};
  auto context = uvpp::TlsContext::Create(tls_options, &error);
  if (context == nullptr) {
    std::fprintf(stderr, "uvppload: tls context: %s\n", uvpp::StrError(error).c_str());
    return 1;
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
