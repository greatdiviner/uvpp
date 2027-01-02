// uvpp - QUIC 准入压测（PLAN-SIGNALING §14.8：`uvppd --quic-listen` 的容量证据）。
//
//   uvpp_bench_quic_acceptance --cert <pem> --key <pem> [--clients 32] [--rounds 5]
//                              [--alpn uvpp-signal/1] [--cap 4096] [--timeout-ms 10000]
//
// 拓扑全在环回口上、单线程一个 `Loop`：一条服务端 UDP socket + `QuicAccessListener`
// （就是 `uvppd --quic-listen` 的那套装配），每轮 `--clients` 条客户端各自一条 UDP
// socket + 一个 `Ngtcp2Backend` 并发握手。客户端握手完立刻开流发 1 字节——服务端的
// `accept` 只在"握手完成且对端已开流"时发生（见 `QuicAccessListener`），所以"开出流"
// 才算真的被接入。
//
// 报的列（每轮一行 + 汇总）：
//   accepted/round    这一轮被服务端交出去的连接数（= 客户端数才算满编）
//   accept/s          服务端交出的速率（按本轮墙钟时间）
//   connect p50/p95   客户端 `Connect()` 完成耗时（含真 TLS 1.3 握手）
//   rtt-ish p50/p95   客户端 "Connect 返回 → 服务端 accept 回调" 的观察延迟
//   created/ready     服务端 stats：建连接数 / 握手完成数
//   rejected_*        服务端 stats：over_cap / unroutable / not_initial
//
// 退出码恒 0：这是报告，不是门禁（门禁口径见 docs/BENCH-SIGNALING-E2E.md）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/core/timer.h>
#include <uvpp/signaling/quic_access.h>
#include <uvpp/transport/udp.h>
#include <uvpp/uvpp.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Udp;
using uvpp::p2p::Ngtcp2Backend;
using uvpp::p2p::Ngtcp2Options;
using uvpp::p2p::QuicBackendContext;
using uvpp::signaling::QuicAccessListener;
using uvpp::signaling::QuicAccessOptions;
using uvpp::SecurityMode;

using Clock = std::chrono::steady_clock;
using Millis = std::chrono::duration<double, std::milli>;

struct Args {
  std::string cert;
  std::string key;
  std::string alpn = "uvpp-signal/1";
  int clients = 32;
  int rounds = 5;
  std::size_t cap = 4096;
  int timeout_ms = 10000;
  int settle_ms = 50;
};

Args ParseArgs(int argc, char** argv) {
  Args args;
  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    const char* next = (i + 1 < argc) ? argv[i + 1] : nullptr;
    auto take = [&](std::string* out) {
      if (next != nullptr) {
        *out = next;
        ++i;
      }
    };
    if (std::strcmp(arg, "--cert") == 0) {
      take(&args.cert);
    } else if (std::strcmp(arg, "--key") == 0) {
      take(&args.key);
    } else if (std::strcmp(arg, "--alpn") == 0) {
      take(&args.alpn);
    } else if (std::strcmp(arg, "--clients") == 0 && next != nullptr) {
      args.clients = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--rounds") == 0 && next != nullptr) {
      args.rounds = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--cap") == 0 && next != nullptr) {
      args.cap = static_cast<std::size_t>(std::atoll(next));
      ++i;
    } else if (std::strcmp(arg, "--timeout-ms") == 0 && next != nullptr) {
      args.timeout_ms = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--settle-ms") == 0 && next != nullptr) {
      args.settle_ms = std::atoi(next);
      ++i;
    } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
      std::printf("usage: uvpp_bench_quic_acceptance --cert <pem> --key <pem> "
                  "[--clients N] [--rounds N] [--alpn S] [--cap N] [--settle-ms N]\n");
      std::exit(0);
    }
  }
  if (args.cert.empty() || args.key.empty()) {
    std::fprintf(stderr, "bench: --cert and --key are required (ngtcp2 reads PEM by path)\n");
    std::exit(2);
  }
  if (args.clients < 1) args.clients = 1;
  if (args.rounds < 1) args.rounds = 1;
  return args;
}

double Percentile(std::vector<double> values, double p) {
  if (values.empty()) return 0.0;
  std::sort(values.begin(), values.end());
  const std::size_t index = static_cast<std::size_t>(
      (p / 100.0) * static_cast<double>(values.size() - 1) + 0.5);
  return values[std::min(index, values.size() - 1)];
}

/// 一端的全部家当：socket + 后端必须活到连接关闭，压完之后一起 drop。
struct Client {
  std::shared_ptr<Udp> socket;
  std::shared_ptr<Ngtcp2Backend> backend;
  double connect_ms = 0.0;
  bool connected = false;
};

struct Round {
  std::atomic<int> finished{0};
};

/// 客户端协程：Connect → 等 `ready()`（真 TLS 1.3 完成）→ 开流发 1 字节 → 等 settle → 关闭。
/// 用 `ready()` 而不是 `Connect()` 返回当"握上了"：后者只是把 Initial 塞进队列就返回，
/// 报它的耗时等于报"入队有多快"。settle 是留给服务端 accept 回调的窗口，关太早连接会
/// 被算到下一轮、甚至直接消失，量出来的 accepted 就少一条。
Task<void> RunClient(std::shared_ptr<Client> client, Endpoint target, Round* round,
                     int settle_ms) {
  const auto begin = Clock::now();
  auto started = co_await client->backend->Connect(target);
  if (!started) {
    round->finished.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }
  const auto deadline = Clock::now() + std::chrono::milliseconds(5000);
  while (!client->backend->ready() && Clock::now() < deadline) {
    co_await uvpp::SleepFor(1ms);
  }
  if (!client->backend->ready()) {
    client->backend->Close();
    round->finished.fetch_add(1, std::memory_order_relaxed);
    co_return;
  }
  client->connect_ms = Millis(Clock::now() - begin).count();
  client->connected = true;
  // 握手完成才开流：QUIC 里服务端的流由对端开，所以这 1 字节就是"我来了"。
  (void)client->backend->QueueStreamData(0, "a", false);
  co_await uvpp::SleepFor(std::chrono::milliseconds(settle_ms));
  client->backend->Close();
  round->finished.fetch_add(1, std::memory_order_relaxed);
  co_return;
}

}  // namespace

int main(int argc, char** argv) {
  const Args args = ParseArgs(argc, argv);

  LoopThread thread("quic-acceptance");
  if (thread.Start() != 0) {
    std::fprintf(stderr, "bench: cannot start the loop thread\n");
    return 1;
  }

  std::shared_ptr<Udp> server_socket;
  std::shared_ptr<QuicAccessListener> listener;
  auto server_peer = std::make_shared<Endpoint>();
  auto accepted_total = std::make_shared<std::atomic<long long>>(0);

  const bool built = thread.RunInLoopSync([&]() {
    Loop* loop = thread.loop();
    int error = 0;
    auto udp = Udp::Create(loop, &error);
    if (udp == nullptr) return false;
    if (udp->Bind(Endpoint::FromString("127.0.0.1:0")) != 0) return false;
    *server_peer = udp->Local();

    QuicAccessOptions options;
    options.cert_file = args.cert;
    options.key_file = args.key;
    options.alpn = args.alpn;
    options.max_connections = args.cap;
    options.local = *server_peer;
    auto made = QuicAccessListener::Create(
        loop, options, [udp](const Endpoint& to, std::span<const std::uint8_t> bytes) {
          // QuicSendFn: 0 = 发出去了（正数会被后端判成 UV_EIO）。
          const int sent = udp->TrySend(
              to, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
          return sent < 0 ? sent : 0;
        });
    if (!made) {
      std::fprintf(stderr, "bench: listener: %s\n", uvpp::StrError(made.error()).c_str());
      return false;
    }
    listener = *made;
    listener->SetAcceptHandler(
        [accepted_total, weak = std::weak_ptr<QuicAccessListener>(listener)](
            std::shared_ptr<uvpp::Stream> stream, const Endpoint&) {
          accepted_total->fetch_add(1, std::memory_order_relaxed);
          (void)weak;
          if (stream != nullptr) stream->Close();  // 压测只要"被接入"这一步
        });
    if (udp->RecvStart([handle = listener](int status, const Endpoint& from,
                                           std::string_view data) {
          if (status != 0) return;
          (void)handle->Feed(from, std::span<const std::uint8_t>(
                                       reinterpret_cast<const std::uint8_t*>(data.data()),
                                       data.size()));
        }) != 0) {
      return false;
    }
    server_socket = udp;
    return true;
  });
  if (!built) {
    std::fprintf(stderr, "bench: cannot assemble the QUIC listener\n");
    thread.Stop();
    thread.Join();
    return 1;
  }

  std::printf("quic acceptance: cap %zu connections, alpn %s, clients %d, rounds %d, server %s\n",
              args.cap, args.alpn.c_str(), args.clients, args.rounds,
              server_peer->ToString().c_str());

  double total_accept_ms = 0.0;
  long long total_accepted = 0;
  std::vector<double> all_connect;

  for (int round_index = 0; round_index < args.rounds; ++round_index) {
    auto round = std::make_shared<Round>();
    auto clients = std::make_shared<std::vector<std::shared_ptr<Client>>>();

    const auto started = Clock::now();
    thread.RunInLoopSync([&]() {
      Loop* loop = thread.loop();
      for (int i = 0; i < args.clients; ++i) {
        auto client = std::make_shared<Client>();
        int error = 0;
        auto udp = Udp::Create(loop, &error);
        if (udp == nullptr) continue;
        if (udp->Bind(Endpoint::FromString("127.0.0.1:0")) != 0) continue;
        Ngtcp2Options options;
        options.alpn = args.alpn;
        options.verify_peer = false;
        options.local = udp->Local();
        auto backend = Ngtcp2Backend::Create(loop, std::move(options));
        if (!backend) continue;
        client->socket = udp;
        client->backend = *backend;
        QuicBackendContext context;
        context.peer = *server_peer;
        context.security = SecurityMode::kTransportNative;
        context.alpn = args.alpn;
        context.send = [udp](const Endpoint& to, std::span<const std::uint8_t> bytes) {
          const int sent = udp->TrySend(
              to, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
          return sent < 0 ? sent : 0;
        };
        if (!client->backend->Attach(std::move(context))) continue;
        if (udp->RecvStart([backend = client->backend](int status, const Endpoint& from,
                                                       std::string_view data) {
              if (status != 0) return;
              (void)backend->FeedDatagram(
                  from, std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
            }) != 0) {
          continue;
        }
        clients->push_back(client);
        (void)uvpp::Spawn(loop, RunClient(client, *server_peer, round.get(), args.settle_ms));
      }
    });

    const auto deadline = Clock::now() + std::chrono::milliseconds(args.timeout_ms);
    while (Clock::now() < deadline) {
      if (round->finished.load(std::memory_order_relaxed) >= static_cast<int>(clients->size())) {
        break;
      }
      std::this_thread::sleep_for(1ms);
    }
    const double elapsed_ms = Millis(Clock::now() - started).count();

    long long connected = 0;
    for (const auto& client : *clients) {
      if (client->connected) {
        ++connected;
        all_connect.push_back(client->connect_ms);
      }
    }
    const long long accepted = accepted_total->load(std::memory_order_relaxed);
    total_accepted = accepted;
    total_accept_ms += elapsed_ms;

    std::vector<double> round_connect;
    for (const auto& client : *clients) {
      if (client->connected) round_connect.push_back(client->connect_ms);
    }
    const auto stats = listener->stats();
    std::printf("round %d: clients %zu connected %lld accepted(cum) %lld  %.0f accept/s  "
                "connect p50 %.2f ms p95 %.2f ms  created %llu ready %llu rejected "
                "cap/unroutable/not_initial %llu/%llu/%llu\n",
                round_index, clients->size(), connected, accepted,
                elapsed_ms > 0.0 ? static_cast<double>(accepted) / (elapsed_ms / 1000.0) : 0.0,
                Percentile(round_connect, 50.0), Percentile(round_connect, 95.0),
                static_cast<unsigned long long>(stats.connections_created),
                static_cast<unsigned long long>(stats.connections_ready),
                static_cast<unsigned long long>(stats.rejected_over_cap),
                static_cast<unsigned long long>(stats.rejected_unroutable),
                static_cast<unsigned long long>(stats.rejected_not_initial));

    // 一轮结束：把客户端全放掉（socket 与后端都在这里析构）。
    thread.RunInLoopSync([&]() {
      for (const auto& client : *clients) {
        if (client->backend) client->backend->Close();
        if (client->socket) client->socket->RecvStop();
      }
      clients->clear();
    });
  }

  const auto stats = listener->stats();
  std::printf("total: accepted %lld over %.0f ms = %.0f accept/s  connect p50 %.2f ms p95 %.2f ms\n",
              total_accepted, total_accept_ms,
              total_accept_ms > 0.0 ? static_cast<double>(total_accepted) / (total_accept_ms / 1000.0)
                                    : 0.0,
              Percentile(all_connect, 50.0), Percentile(all_connect, 95.0));
  std::printf("server: datagrams in/out %llu/%llu  created %llu ready %llu accepted %llu "
              "closed %llu  timeouts %llu  send_errors %llu\n",
              static_cast<unsigned long long>(stats.datagrams_in),
              static_cast<unsigned long long>(stats.datagrams_out),
              static_cast<unsigned long long>(stats.connections_created),
              static_cast<unsigned long long>(stats.connections_ready),
              static_cast<unsigned long long>(stats.connections_accepted),
              static_cast<unsigned long long>(stats.connections_closed),
              static_cast<unsigned long long>(stats.handshake_timeouts),
              static_cast<unsigned long long>(stats.send_errors));

  thread.RunInLoopSync([&]() {
    if (listener) listener->Stop("bench done");
    if (server_socket) server_socket->RecvStop();
  });
  thread.Stop();
  thread.Join();
  return 0;
}

#else

#include <cstdio>

int main() {
  std::fprintf(stderr,
               "bench: this binary was built without UVPP_NGTCP2 (nothing to measure)\n");
  return 1;
}

#endif  // UVPP_HAS_NGTCP2
