// uvpp - QUIC 接入监听的单测（PLAN-SIGNALING §14.8 落地：信令面 QUIC 监听）。
//
// 前三条**没有 socket**：两个 ngtcp2 引擎通过彼此的 `Feed`/`send` 互相喂数据报，握手是
// 真的（真 TLS 1.3、真 Initial/Handshake/ACK），但没有端口和内核往返。
//
// 最后一条 `real_socket_loop_handshake_end_to_end` 把同一套装配放进**真事件循环 + 真 UDP
// 端口**：`Udp` 收 → `Feed()` → 监听器 → `send` → `Udp::TrySend`，客户端也走真 socket。
// 它验的正是 `uvppd --quic-listen` 会踩的那条路——包括"timer 由谁驱动"（这里谁都不 Pump，
// 全靠监听器内部的巡检 timer 与每条连接自己 arm 的 ngtcp2 expiry timer）。
//
// 验的是监听层自己那三件事：数据报怎么找到它的连接（CID 路由）、什么时候才把
// stream 交上去（握手完成，且只交一次）、以及到顶/脏包怎么记账而不停摆。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/quic_access.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/udp.h>

#include "test_framework.h"
#include "../support/test_support.h"
#include "../support/test_tls_certificate.h"


#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using uvpp::Endpoint;
using uvpp::Error;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::QuicAccessListener;
using uvpp::signaling::QuicAccessOptions;
using uvpp::p2p::Ngtcp2Backend;
using uvpp::p2p::Ngtcp2Options;
using uvpp::p2p::QuicBackendContext;
using uvpp::p2p::QuicSendFn;
using uvpp::SecurityMode;

/// 证书落到 /tmp 再交给 ngtcp2：它按路径读 PEM，不给内存里的 PEM。
std::string TempPem(const char* suffix, const char* body) {
  std::string path = "/tmp/uvpp-quic-access-" + std::to_string(::getpid()) + suffix;
  std::ofstream(path) << body;
  return path;
}

struct PemFiles {
  std::string cert = TempPem("-cert.pem", uvpp_test::kTestCertificatePem);
  std::string key = TempPem("-key.pem", uvpp_test::kTestPrivateKeyPem);
  ~PemFiles() {
    std::remove(cert.c_str());
    std::remove(key.c_str());
  }
};

/// 两个引擎之间的"网线"：谁吐数据报就喂给对方。没有 socket、没有线程。
struct Wire {
  QuicAccessListener* listener = nullptr;
  Ngtcp2Backend* client = nullptr;
  Endpoint listener_ep = Endpoint::FromString("127.0.0.1:4433");
  Endpoint client_ep = Endpoint::FromString("127.0.0.1:54433");
  std::uint64_t crossed = 0;
};

/// 单测里最常用的形态：建一对（监听器 + client），把线连上。
struct Pair {
  PemFiles pems;
  Wire wire;
  std::shared_ptr<QuicAccessListener> listener;
  std::shared_ptr<Ngtcp2Backend> client;

  bool Build(std::size_t max_connections = 8) {
    QuicAccessOptions opts;
    opts.cert_file = pems.cert;
    opts.key_file = pems.key;
    opts.max_connections = max_connections;
    opts.local = wire.listener_ep;
    opts.handshake_timeout = 5s;

    wire.listener_ep = Endpoint::FromString("127.0.0.1:4433");
    wire.client_ep = Endpoint::FromString("127.0.0.1:54433");

    auto made = QuicAccessListener::Create(nullptr, opts,
                                          [this](const Endpoint&, std::span<const std::uint8_t> b) {
                                            if (client == nullptr) return 0;
                                            ++wire.crossed;
                                            // 客户端看到的数据报来自"服务端地址"——喂错地址会让
                                            // ngtcp2 认为这是一条新路径，握手永远凑不齐。
                                            return client->FeedDatagram(wire.listener_ep, b);
                                          });
    if (!made) return false;
    listener = std::move(*made);
    wire.listener = listener.get();

    Ngtcp2Options co;
    co.alpn = "uvpp";
    co.local = wire.client_ep;
    auto made_client = Ngtcp2Backend::Create(nullptr, std::move(co));
    if (!made_client) return false;
    client = std::move(*made_client);
    wire.client = client.get();

    QuicBackendContext ctx;
    ctx.peer = wire.listener_ep;
    ctx.security = SecurityMode::kTransportNative;
    ctx.alpn = "uvpp";
    ctx.send = [this](const Endpoint&, std::span<const std::uint8_t> b) {
      ++wire.crossed;
      return listener->Feed(wire.client_ep, b);
    };
    return static_cast<bool>(client->Attach(std::move(ctx)));
  }

  /// 两边轮流推进，直到 `pred` 成立（或超时）。两个后端都没有 Loop，
  /// 所以"发出去"只进队列，必须自己 Pump 才能把数据报推过线。
  bool PumpUntil(const std::function<bool()>& pred, std::chrono::milliseconds budget = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
      (void)client->Pump();
      listener->Pump();
      if (std::getenv("UVPP_QA_DEBUG")) {
        std::fprintf(stderr, "[round] ready=%d acc=%d stats_acc=%llu\n", (int)client->ready(),
                     (int)(accepted != nullptr),
                     (unsigned long long)listener->stats().connections_accepted);
      }
      if (pred()) return true;
      std::this_thread::sleep_for(2ms);
    }
    const auto st = listener->stats();
    std::fprintf(stderr,
                 "[quic_access] timeout: crossed=%llu in=%llu out=%llu created=%llu accepted=%llu "
                 "not_initial=%llu unroutable=%llu cap=%llu send_err=%llu client_ready=%d\n",
                 (unsigned long long)wire.crossed, (unsigned long long)st.datagrams_in,
                 (unsigned long long)st.datagrams_out, (unsigned long long)st.connections_created,
                 (unsigned long long)st.connections_accepted,
                 (unsigned long long)st.rejected_not_initial,
                 (unsigned long long)st.rejected_unroutable,
                 (unsigned long long)st.rejected_over_cap,
                 (unsigned long long)st.send_errors, (int)client->ready());
    return false;
  }

  /// 推到 TLS 1.3 握手完成。accept 不在这里发生：那时服务端还没有流。
  bool Handshake(std::chrono::milliseconds budget = 5s) {
    // `Connect()` 只把第一程塞进队列：没有 Loop 就没有人去 resume 那个协程，
    // 所以要像 bench 一样手动把它推到第一个挂起点。
    Result<void> connected = Error(UV_EIO);
    {
      Task<Result<void>> task = client->Connect(wire.listener_ep);
      if (auto handle = task.release()) {
        handle.resume();
        if (handle.promise().done) connected = std::move(*handle.promise().result);
        uvpp::detail::FrameOpsFor<Task<Result<void>>::promise_type>::Release(handle);
      }
    }
    if (!connected.has_value()) return false;
    return PumpUntil([this]() { return client->ready(); }, budget);
  }

  std::shared_ptr<uvpp::Stream> accepted;
};

UVPP_TEST(quic_access, create_rejects_missing_send_or_missing_certificate) {
  QuicAccessOptions opts;
  auto no_send = QuicAccessListener::Create(nullptr, opts, QuicSendFn{});
  CHECK_FALSE(no_send);
  CHECK_EQ(no_send.error(), UV_EINVAL);

  // 只有一半的证书也是 client-only 上下文：一条接不进来的监听器必须建不出来，
  // 而不是"起来了但从不 accept"。
  opts.cert_file = "/tmp/none.pem";
  auto send = [](const Endpoint&, std::span<const std::uint8_t>) { return 0; };
  auto half = QuicAccessListener::Create(nullptr, opts, send);
  CHECK_FALSE(half);
  CHECK_EQ(half.error(), UV_EINVAL);
}

UVPP_TEST(quic_access, dirty_datagrams_are_counted_never_fatal) {
  PemFiles pems;
  QuicAccessOptions opts;
  opts.cert_file = pems.cert;
  opts.key_file = pems.key;
  auto made = QuicAccessListener::Create(
      nullptr, opts, [](const Endpoint&, std::span<const std::uint8_t>) { return 0; });
  CHECK_TRUE(made.has_value());
  auto listener = std::move(*made);
  const Endpoint peer = Endpoint::FromString("127.0.0.1:9000");

  // 1) 短首部但还没学过 CID 长度：没有连接可能存在，记账即可。
  const std::uint8_t short_hdr[8] = {0x40, 1, 2, 3, 4, 5, 6, 7};
  CHECK_EQ(listener->Feed(peer, short_hdr), 0);
  CHECK_EQ(listener->stats().rejected_unroutable, std::uint64_t{1});

  // 2) long header 但不是 Initial（Handshake），且 CID 不在表里：不许为它建连接。
  std::vector<std::uint8_t> handshake(1400, 0);
  handshake[0] = 0xE0;  // long header, type=2 (Handshake)
  handshake[1] = 0x00;
  handshake[2] = 0x00;
  handshake[3] = 0x00;
  handshake[4] = 0x01;
  handshake[5] = 8;  // DCID 长度
  CHECK_EQ(listener->Feed(peer, handshake), 0);
  CHECK_EQ(listener->stats().rejected_not_initial, std::uint64_t{1});
  CHECK_EQ(listener->connections(), std::size_t{0});

  // 3) 太小（<1200）的"Initial"是垃圾：不值得为它开连接。
  std::vector<std::uint8_t> tiny(64, 0);
  tiny[0] = 0xC0;  // long header, type=0 (Initial)
  tiny[4] = 0x01;
  tiny[5] = 8;
  CHECK_EQ(listener->Feed(peer, tiny), 0);
  CHECK_EQ(listener->stats().rejected_unroutable, std::uint64_t{2});
  CHECK_EQ(listener->connections(), std::size_t{0});

  // 空数据报也不该被当成错误。
  CHECK_EQ(listener->Feed(peer, std::span<const std::uint8_t>()), 0);
}

UVPP_TEST(quic_access, real_handshake_hands_one_stream_to_the_handler) {
  Pair pair;
  CHECK_TRUE(pair.Build());
  pair.listener->SetAcceptHandler([&pair](std::shared_ptr<uvpp::Stream> stream,
                                          const Endpoint& from) {
    pair.accepted = std::move(stream);
    CHECK_TRUE(from.valid());
  });
  CHECK_TRUE(pair.Handshake());
  CHECK_TRUE(pair.client->ready());
  // 客户端先开口（信令面就是这样：它先发 Hello），服务端这才有流可交。
  CHECK_EQ(pair.client->QueueStreamData(0, "hello-sig", false), 0);
  CHECK_TRUE(pair.PumpUntil([&]() { return pair.accepted != nullptr; }));
  CHECK_EQ(pair.listener->stats().connections_created, std::uint64_t{1});
  CHECK_EQ(pair.listener->stats().connections_ready, std::uint64_t{1});
  CHECK_EQ(pair.listener->stats().connections_accepted, std::uint64_t{1});
  CHECK_TRUE(pair.accepted != nullptr);
  CHECK_TRUE(pair.accepted->IsOpen());
  // 交出来的流里已经有客户端那 9 个字节：说明它不是"空壳句柄"。
  auto as_ngtcp2 = std::dynamic_pointer_cast<uvpp::p2p::Ngtcp2Stream>(pair.accepted);
  CHECK_TRUE(as_ngtcp2 != nullptr);
  if (as_ngtcp2 != nullptr) CHECK_EQ(as_ngtcp2->ReadableSize(), std::size_t{9});
  // 真握手一定至少有 Initial/Handshake/ACK 来回，双向计数都得动过。
  CHECK_GE(pair.listener->stats().datagrams_in, std::uint64_t{2});
  CHECK_GE(pair.listener->stats().datagrams_out, std::uint64_t{2});
  CHECK_GE(pair.listener->stats().bytes_in, std::uint64_t{1200});

  // 再推一轮：`accept` 只交一次，重复 Pump 不能重复交付（否则上层会拿到两条连接
  // 却只认得一条，另一条永远没人读）。
  pair.listener->Pump();
  pair.listener->Pump();
  CHECK_EQ(pair.listener->stats().connections_accepted, std::uint64_t{1});

  pair.listener->Stop("test over");
  CHECK_TRUE(pair.listener->stopped());
  CHECK_EQ(pair.listener->connections(), std::size_t{0});
  CHECK_EQ(pair.listener->stats().connections_closed, std::uint64_t{1});
  // Stop 之后再喂也不该建新连接。
  const std::uint8_t junk[1200] = {0xC0};
  (void)pair.listener->Feed(pair.wire.client_ep, junk);
  CHECK_EQ(pair.listener->stats().connections_created, std::uint64_t{1});
}

UVPP_TEST(quic_access, second_initial_over_the_cap_is_rejected_not_evicted) {
  PemFiles pems;
  QuicAccessOptions opts;
  opts.cert_file = pems.cert;
  opts.key_file = pems.key;
  opts.max_connections = 1;
  auto made = QuicAccessListener::Create(
      nullptr, opts, [](const Endpoint&, std::span<const std::uint8_t>) { return 0; });
  CHECK_TRUE(made.has_value());
  auto listener = std::move(*made);
  const Endpoint peer_a = Endpoint::FromString("127.0.0.1:9101");
  const Endpoint peer_b = Endpoint::FromString("127.0.0.1:9102");

  // 两条来自不同 DCID 的 Initial：第一条建连接（尽管没人回应，它的 CID 会进表），
  // 第二条必须被计成 over_cap 而**不是**把第一条挤掉。
  auto initial = [](std::uint8_t seed) {
    std::vector<std::uint8_t> p(1200, 0);
    p[0] = 0xC0;
    p[4] = 0x01;
    p[5] = 8;
    for (int i = 0; i < 8; ++i) p[6 + i] = static_cast<std::uint8_t>(seed + i);
    return p;
  };
  const auto first = initial(0x10);
  const auto second = initial(0x40);
  (void)listener->Feed(peer_a, first);  // 垃圾 Initial：ngtcp2 的 accept 会拒，返回值不作断言
  CHECK_EQ(listener->connections(), std::size_t{1});
  CHECK_EQ(listener->stats().connections_created, std::uint64_t{1});

  (void)listener->Feed(peer_b, second);
  CHECK_EQ(listener->stats().rejected_over_cap, std::uint64_t{1});
  CHECK_EQ(listener->stats().connections_created, std::uint64_t{1});
  CHECK_EQ(listener->connections(), std::size_t{1});
}


/// 真 socket + 真事件循环：`--quic-listen` 的全部装配（除了命令行旗）都在这里跑一遍。
///
/// 关键点：**没有一处调用 `Pump()`**。监听器内部的 100 ms 巡检 timer 与每条连接自己的
/// ngtcp2 expiry timer 必须足够把握手推到完成，否则进程里就只有 `Feed()` 在推进——
/// 那是漏了定时器的典型症状（握手能成、数据不能重传）。
UVPP_TEST(quic_access, real_socket_loop_handshake_end_to_end) {
  PemFiles pems;
  uvpp::LoopThread thread("quic-access-socket");
  CHECK_EQ(thread.Start(), 0);

  auto accepted = std::make_shared<std::atomic<int>>(0);
  auto accepted_bytes = std::make_shared<std::atomic<int>>(-1);
  auto accepted_peer_ok = std::make_shared<std::atomic<int>>(0);
  auto client_ready = std::make_shared<std::atomic<int>>(0);
  auto connect_failed = std::make_shared<std::atomic<int>>(0);
  auto server_local = std::make_shared<Endpoint>();
  auto client_backend = std::make_shared<std::shared_ptr<Ngtcp2Backend>>();
  auto listener_holder = std::make_shared<std::shared_ptr<QuicAccessListener>>();
  auto server_udp = std::make_shared<std::shared_ptr<uvpp::Udp>>();
  auto client_udp = std::make_shared<std::shared_ptr<uvpp::Udp>>();

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    uvpp::Loop* loop = thread.loop();
    int err = 0;
    auto su = uvpp::Udp::Create(loop, &err);
    CHECK_TRUE(su != nullptr);
    if (su == nullptr) return;
    CHECK_EQ(su->Bind(Endpoint::FromString("127.0.0.1:0")), 0);
    *server_local = su->Local();

    QuicAccessOptions opts;
    opts.cert_file = pems.cert;
    opts.key_file = pems.key;
    opts.alpn = "uvpp";
    opts.local = *server_local;
    auto made = QuicAccessListener::Create(loop, opts,
        [su](const Endpoint& to, std::span<const std::uint8_t> bytes) {
          const int sent = su->TrySend(to, std::string_view(
                                                 reinterpret_cast<const char*>(bytes.data()),
                                                 bytes.size()));
          return sent < 0 ? sent : 0;  // QuicSendFn: 0 = 成功，正数会被后端判成 EIO
        });
    CHECK_TRUE(made.has_value());
    if (!made) return;
    *listener_holder = *made;
    (*listener_holder)->SetAcceptHandler(
        [accepted, accepted_bytes, accepted_peer_ok](std::shared_ptr<uvpp::Stream> stream,
                                                     const Endpoint& from) {
          accepted->store(1);
          accepted_peer_ok->store(from.valid() ? 1 : 0);
          auto ngtcp2_stream = std::dynamic_pointer_cast<uvpp::p2p::Ngtcp2Stream>(stream);
          accepted_bytes->store(ngtcp2_stream != nullptr
                                    ? static_cast<int>(ngtcp2_stream->ReadableSize())
                                    : -1);
        });
    const int server_recv = su->RecvStart(
        [listener = *listener_holder](int status, const Endpoint& from, std::string_view data) {
          if (status != 0) return;
          (void)listener->Feed(from, std::span<const std::uint8_t>(
                                         reinterpret_cast<const std::uint8_t*>(data.data()),
                                         data.size()));
        });
    CHECK_EQ(server_recv, 0);
    *server_udp = su;

    auto cu = uvpp::Udp::Create(loop, &err);
    CHECK_TRUE(cu != nullptr);
    if (cu == nullptr) return;
    CHECK_EQ(cu->Bind(Endpoint::FromString("127.0.0.1:0")), 0);
    *client_udp = cu;

    Ngtcp2Options co;
    co.alpn = "uvpp";
    co.verify_peer = false;
    co.local = cu->Local();
    auto client = Ngtcp2Backend::Create(loop, std::move(co));
    CHECK_TRUE(client.has_value());
    if (!client) return;
    *client_backend = *client;
    QuicBackendContext ctx;
    ctx.peer = *server_local;
    ctx.security = SecurityMode::kTransportNative;
    ctx.alpn = "uvpp";
    ctx.send = [cu](const Endpoint& to, std::span<const std::uint8_t> bytes) {
      const int sent = cu->TrySend(to, std::string_view(
                                             reinterpret_cast<const char*>(bytes.data()),
                                             bytes.size()));
      return sent < 0 ? sent : 0;
    };
    CHECK_TRUE((*client_backend)->Attach(std::move(ctx)));
    const int client_recv = cu->RecvStart(
        [backend = *client_backend](int status, const Endpoint& from, std::string_view data) {
          if (status != 0) return;
          (void)backend->FeedDatagram(
              from, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()),
                                                  data.size()));
        });
    CHECK_EQ(client_recv, 0);
  }));

  // 客户端开口：Connect 是协程，必须在 loop 线程上投出去。
  thread.RunInLoopSync([&]() {
    struct Args {
      std::shared_ptr<std::shared_ptr<Ngtcp2Backend>> backend;
      Endpoint peer;
      std::shared_ptr<std::atomic<int>> ready;
      std::shared_ptr<std::atomic<int>> failed;
    };
    auto* args = new Args{client_backend, *server_local, client_ready, connect_failed};
    (void)uvpp::Spawn(thread.loop(), [](Args* a) -> Task<void> {
      std::unique_ptr<Args> owned(a);
      auto connected = co_await (*a->backend)->Connect(a->peer);
      if (!connected) {
        std::fprintf(stderr, "[socket] connect failed: %s\n",
                     uvpp::StrError(connected.error()).c_str());
        a->failed->store(1);
        co_return;
      }
      a->ready->store(1);
      // 客户端先开口（信令面就是这样），服务端才有流可交。
      (void)(*a->backend)->QueueStreamData(0, "hello-sig", false);
      co_return;
    }(args));
  });

  if (!uvpp_test::WaitFor([&]() { return client_ready->load() == 1; }, 5000ms)) {
    std::fprintf(stderr, "[socket] ready timeout: failed=%d server_in=%llu out=%llu created=%llu\n",
                 connect_failed->load(),
                 (unsigned long long)(*listener_holder)->stats().datagrams_in,
                 (unsigned long long)(*listener_holder)->stats().datagrams_out,
                 (unsigned long long)(*listener_holder)->stats().connections_created);
  }
  CHECK_TRUE(client_ready->load() == 1);
  CHECK_EQ(connect_failed->load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accepted->load() == 1; }, 5000ms));
  CHECK_EQ(accepted_peer_ok->load(), 1);
  CHECK_EQ(accepted_bytes->load(), 9);

  thread.RunInLoopSync([&]() {
    if (*listener_holder) (*listener_holder)->Stop("test teardown");
    if (*client_backend) (*client_backend)->Close();
    if (*client_udp) (*client_udp)->RecvStop();
    if (*server_udp) (*server_udp)->RecvStop();
  });
  thread.Stop();
  thread.Join();
}

}  // namespace

#endif  // UVPP_HAS_NGTCP2
