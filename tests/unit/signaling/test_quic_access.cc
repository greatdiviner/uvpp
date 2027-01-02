// uvpp - QUIC 接入监听的单测（PLAN-SIGNALING §14.8 落地：信令面 QUIC 监听）。
//
// 全程**没有 socket**：两个 ngtcp2 引擎通过彼此的 `Feed`/`send` 互相喂数据报，所以
// 握手是真的（真 TLS 1.3、真 Initial/Handshake/ACK），但没有任何端口和内核往返。
//
// 验的是监听层自己那三件事：数据报怎么找到它的连接（CID 路由）、什么时候才把
// stream 交上去（握手完成，且只交一次）、以及到顶/脏包怎么记账而不停摆。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/quic_access.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/p2p/ngtcp2_backend.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/core/task.h>

#include "test_framework.h"
#include "../support/test_tls_certificate.h"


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

}  // namespace

#endif  // UVPP_HAS_NGTCP2
