// L5 信令竞速：真 socket 上的 QUIC 拨号（PLAN-SIGNALING §14.8 收尾）。
//
// 现有 `test_signaling_race.cc` 全程用 `MockStream` + 注入 dialer，验的是**排序与回退逻辑**，
// 一条真 socket 都没开。于是"QUIC 到底能不能参赛"这件事一直没被覆盖：msquic 下线后
// `TransportDialers::Default().quic` 直接回 `UV_ENOTSUP`，竞速里 QUIC 候选等于永远弃权，
// 单元测试却全绿——因为它们根本不走这个 dialer。
//
// 这里补两件事，全部真 socket、真 UDP、真 TLS 1.3：
//   1. 默认 dialer 能拨通 `QuicAccessListener`，拿到一条能双向搬字节的流，关掉之后两端都收；
//   2. `RaceClient::Connect` 在两个真端点之间选出冠军：快的（活着的那台）赢，死的那个候选
//      被取消并记进 attempts，冠军的流可以继续读写。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/quic_access.h>

#if UVPP_HAS_NGTCP2

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/tls.h>
#include <uvpp/signaling/signaling_race.h>
#include <uvpp/signaling/signaling_transport.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/transport/udp.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "test_framework.h"
#include "../support/test_support.h"
#include "../support/test_tls_certificate.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Udp;
using uvpp::signaling::QuicAccessListener;
using uvpp::signaling::QuicAccessOptions;
using uvpp::signaling::RaceCandidate;
using uvpp::signaling::RaceClient;
using uvpp::signaling::RaceClientOptions;
using uvpp::signaling::RacePolicy;
using uvpp::signaling::RaceResult;
using uvpp::signaling::SignalingEndpoint;
using uvpp::signaling::TransportDialers;
using uvpp::signaling::TransportKind;
namespace wire = uvpp::signaling::wire;
using uvpp_test::WaitFor;

std::string TempPem(const std::string& suffix, const std::string& body) {
  std::string path = "/tmp/uvpp-race-sock-" + std::to_string(::getpid()) + suffix;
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

/// 一台"只会回显"的 QUIC 服务端：真 UDP socket + `QuicAccessListener`（与 `uvppd
/// --quic-listen` 同一套装配）。每条被接入的流都进一个 echo 协程。
class EchoQuicServer {
 public:
  bool Start(Loop* loop, const PemFiles& pems, const std::string& alpn) {
    loop_ = loop;
    int error = 0;
    auto socket = Udp::Create(loop, &error);
    if (socket == nullptr) return false;
    // 与 `uvppd --quic-listen 0.0.0.0:8443` 一致：绑通配，端口交给内核。
    if (socket->Bind(Endpoint::AnyIpv4(0)) != 0) return false;

    QuicAccessOptions options;
    options.cert_file = pems.cert;
    options.key_file = pems.key;
    options.alpn = alpn;
    options.max_connections = 16;
    options.handshake_timeout = 5s;
    options.local = socket->Local();
    auto made = QuicAccessListener::Create(
        loop, options, [socket](const Endpoint& to, std::span<const std::uint8_t> bytes) {
          const int sent = socket->TrySend(
              to, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
          return sent < 0 ? sent : 0;  // QuicSendFn：0 = 成功
        });
    if (!made) return false;
    listener_ = *made;
    socket_ = std::move(socket);
    accepted_.store(0);

    listener_->SetAcceptHandler([this](std::shared_ptr<Stream> stream, const Endpoint&) {
      accepted_.fetch_add(1, std::memory_order_relaxed);
      if (stream != nullptr) {
        (void)uvpp::Spawn(loop_, EchoLoop(std::move(stream)));
      }
    });
    if (socket_->RecvStart([listener = listener_](int status, const Endpoint& from,
                                                  std::string_view data) {
          if (status != 0) return;
          (void)listener->Feed(
              from, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()),
                                                  data.size()));
        }) != 0) {
      return false;
    }
    return true;
  }

  /// 通配绑定的 socket 不能当拨号目标（0.0.0.0 是"任意本机地址"，不是目的地）；
  /// 拨号方要用回环地址，和线上客户端拿到的是同一种东西。
  Endpoint endpoint() const {
    if (!socket_) return Endpoint{};
    const Endpoint local = socket_->Local();
    return Endpoint::LoopbackIpv4(local.port());
  }
  int accepted() const { return accepted_.load(std::memory_order_relaxed); }
  std::uint64_t closed() const { return listener_ ? listener_->stats().connections_closed : 0; }
  QuicAccessListener::Stats stats() const {
    return listener_ ? listener_->stats() : QuicAccessListener::Stats{};
  }
  void Stop() {
    if (listener_) listener_->Stop("test teardown");
    if (socket_) socket_->RecvStop();
  }

 private:
  /// 读到多少回多少，直到对端关流。竞速的 Handshake/Register 都是"一问一答"，回显即可。
  static Task<void> EchoLoop(std::shared_ptr<Stream> stream) {
    for (;;) {
      auto chunk = co_await stream->Read();
      if (!chunk || chunk->empty()) break;
      auto written = co_await stream->Write(*chunk);
      if (!written) break;
    }
    stream->Close();
    co_return;
  }

  Loop* loop_ = nullptr;
  std::shared_ptr<Udp> socket_;
  std::shared_ptr<QuicAccessListener> listener_;
  std::atomic<int> accepted_{0};
};

/// 一台会说 TLS 的 TCP 回显服务端（信令的 kTlsTcp 入口）。`delay_ms` 用来把这条入口
/// 人为做慢——跨传输竞速要验"谁快谁赢"，两头一样快就验不出排序。
class EchoTlsServer {
 public:
  bool Start(Loop* loop, std::vector<std::string> alpn, int delay_ms) {
    loop_ = loop;
    delay_ms_ = delay_ms;
    context_ = uvpp_test::ServerTlsContext(std::move(alpn));
    if (context_ == nullptr) return false;
    auto listened = uvpp::TcpListener::Listen(loop, Endpoint::FromString("127.0.0.1:0"));
    if (!listened) return false;
    listener_ = *listened;
    (void)uvpp::Spawn(loop, AcceptLoop());
    return true;
  }

  Endpoint endpoint() const { return listener_ ? listener_->local_endpoint() : Endpoint{}; }
  int accepted() const { return accepted_.load(std::memory_order_relaxed); }
  void Stop() {
    if (listener_) listener_->Close();
  }

 private:
  Task<void> AcceptLoop() {
    for (;;) {
      auto accepted = co_await listener_->Accept();
      if (!accepted) co_return;  // 关监听会把 Accept 踢成 UV_EOF
      accepted_.fetch_add(1, std::memory_order_relaxed);
      (void)uvpp::Spawn(loop_, Serve(std::move(*accepted), context_, delay_ms_));
    }
  }

  static Task<void> Serve(std::shared_ptr<Stream> raw, std::shared_ptr<uvpp::TlsContext> context,
                          int delay_ms) {
    int error = 0;
    auto tls = uvpp::TlsStream::Create(std::move(raw), context, &error);
    if (!tls) co_return;
    auto handshake = co_await tls->Handshake();
    if (!handshake) {
      tls->Close();
      co_return;
    }
    if (delay_ms > 0) co_await uvpp::SleepFor(std::chrono::milliseconds(delay_ms));
    for (;;) {
      auto chunk = co_await tls->Read();
      if (!chunk || chunk->empty()) break;
      auto written = co_await tls->Write(*chunk);
      if (!written) break;
    }
    tls->Close();
    co_return;
  }

  Loop* loop_ = nullptr;
  int delay_ms_ = 0;
  std::shared_ptr<uvpp::TlsContext> context_;
  std::shared_ptr<uvpp::TcpListener> listener_;
  std::atomic<int> accepted_{0};
};

SignalingEndpoint EndpointFor(const Endpoint& quic_endpoint, const std::string& alpn) {
  SignalingEndpoint endpoint;
  endpoint.server_id = "srv-" + quic_endpoint.ToString();
  endpoint.quic_endpoint = quic_endpoint;
  endpoint.server_name = "localhost";
  endpoint.alpn = alpn;
  endpoint.verify_peer = false;  // 自签证书：这一层测的是"拨得通"，不是验链
  return endpoint;
}

RacePolicy PolicyFor() {
  RacePolicy policy;
  policy.connect_timeout = 2s;
  policy.handshake_timeout = 2s;
  policy.register_timeout = 2s;
  policy.race_collect_window = 50ms;
  policy.max_race_candidates = 4;
  policy.circuit_breaker_failure_threshold = 5;
  policy.circuit_breaker_window = 5s;
  policy.circuit_breaker_half_open_after = 5s;
  policy.good_horse_consecutive_wins = 3;
  policy.good_horse_improvement_ratio = 0.8;
  policy.good_horse_sample_window = 16;
  return policy;
}

// ---------------------------------------------------------------------------
// 1. 默认 dialer：真 QUIC 流、双向字节、关掉两端都收
// ---------------------------------------------------------------------------
UVPP_TEST(signaling_race_socket, default_dialer_quic_round_trips_bytes_and_releases) {
  LoopThread thread("race.socket.dial");
  CHECK_EQ(thread.Start(), 0);
  PemFiles pems;
  EchoQuicServer server;
  CHECK_TRUE(server.Start(thread.loop(), pems, "uvpp-signal"));

  std::atomic<int> dialled{0};
  std::atomic<int> echoed{0};
  std::atomic<int> failed{0};
  auto client_stream = std::make_shared<std::shared_ptr<Stream>>();
  auto dialers = std::make_shared<TransportDialers>(
      TransportDialers::Default(thread.loop(), PolicyFor()));
  const SignalingEndpoint endpoint = EndpointFor(server.endpoint(), "uvpp-signal");

  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), [](std::shared_ptr<TransportDialers> dialers,
                                        SignalingEndpoint endpoint,
                                        std::shared_ptr<std::shared_ptr<Stream>> slot,
                                        std::atomic<int>* dialled, std::atomic<int>* echoed,
                                        std::atomic<int>* failed) -> Task<void> {
      auto dialed = co_await dialers->quic(endpoint, TransportKind::kQuic, CancelToken{});
      if (!dialed) {
        std::fprintf(stderr, "[dial] error=%d (%s)\n", dialed.error(),
                     uvpp::StrError(dialed.error()).c_str());
        failed->store(1);
        co_return;
      }
      std::shared_ptr<Stream> stream = *dialed;
      *slot = stream;
      dialled->store(1);
      auto written = co_await stream->Write("ping");
      if (!written) {
        failed->store(2);
        co_return;
      }
      std::string got;
      while (got.size() < 4) {
        auto chunk = co_await stream->Read();
        if (!chunk) {
          failed->store(3);
          co_return;
        }
        got += *chunk;
      }
      if (got.compare(0, 4, "ping") != 0) {
        failed->store(4);
        co_return;
      }
      echoed->store(1);
      co_return;
    }(dialers, endpoint, client_stream, &dialled, &echoed, &failed));
  });

  CHECK_TRUE(WaitFor([&]() { return dialled.load() == 1 || failed.load() != 0; }, 10s));

  CHECK_EQ(failed.load(), 0);
  CHECK_TRUE(WaitFor([&]() { return echoed.load() == 1; }, 10s));
  CHECK_EQ(server.accepted(), 1);

  // 关掉之后：服务端要看到这条连接被回收（`connections_closed` 是监听层自己的账）。
  // 这一条是"流活 ⇒ socket 与连接活，流关 ⇒ 三者一起收"的反面证据：只拨不关，
  // 服务端的连接会一直挂着，账上永远是 0。
  CHECK_TRUE(*client_stream != nullptr);
  (*client_stream)->Close();
  CHECK_TRUE(WaitFor([&]() { return server.closed() >= 1; }, 10s));

  thread.RunInLoopSync([&]() { server.Stop(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 2. RaceClient：两个真端点，活的赢、死的被取消，冠军的流还能用
// ---------------------------------------------------------------------------
UVPP_TEST(signaling_race_socket, real_sockets_champion_wins_and_dead_candidate_is_cancelled) {
  LoopThread thread("race.socket.race");
  CHECK_EQ(thread.Start(), 0);
  PemFiles pems;
  EchoQuicServer alive;
  CHECK_TRUE(alive.Start(thread.loop(), pems, "uvpp-signal"));

  // 死候选：绑一个临时端口再立刻放掉，这个端口上没有任何 UDP 听众，Initial 自然石沉大海。
  Endpoint dead_endpoint;
  thread.RunInLoopSync([&]() {
    int error = 0;
    auto probe = Udp::Create(thread.loop(), &error);
    if (probe == nullptr) return;
    if (probe->Bind(Endpoint::AnyIpv4(0)) != 0) return;
    dead_endpoint = probe->Local();
    probe->RecvStop();
  });
  CHECK_TRUE(dead_endpoint.valid() && dead_endpoint.port() != 0);
  CHECK_TRUE(dead_endpoint != alive.endpoint());

  RaceCandidate live;
  live.candidate_id = "live";
  live.transport = TransportKind::kQuic;
  live.endpoint = EndpointFor(alive.endpoint(), "uvpp-signal");
  live.priority = 1;

  RaceCandidate dead;
  dead.candidate_id = "dead";
  dead.transport = TransportKind::kQuic;
  dead.endpoint = EndpointFor(dead_endpoint, "uvpp-signal");
  dead.priority = 0;  // 优先，但拨不通

  struct Outcome {
    std::atomic<int> done{0};
    int error = 0;
    RaceResult result;
    bool has_result = false;
  };
  auto outcome = std::make_shared<Outcome>();

  auto client_holder = std::make_shared<std::shared_ptr<RaceClient>>();
  thread.RunInLoopSync([&]() {
    RaceClientOptions options;
    options.dialers = TransportDialers::Default(thread.loop(), PolicyFor());
    // 服务端只会回显，所以 RTT2/RTT3 都用"发 4 字节、收回 4 字节"，返回默认响应结构。
    options.handshake = [](const RaceCandidate&, Stream& stream, CancelToken token)
        -> Task<Result<wire::HandshakeResponse>> {
      auto written = co_await stream.Write("hs-r", token);
      if (!written) co_return uvpp::Error(written.error());
      std::string got;
      while (got.size() < 4) {
        auto chunk = co_await stream.Read(token);
        if (!chunk) co_return uvpp::Error(chunk.error());
        got += *chunk;
      }
      co_return wire::HandshakeResponse{};
    };
    options.register_fn = [](const RaceCandidate&, Stream& stream,
                             const wire::HandshakeResponse&, const wire::RegisterRequest&,
                             CancelToken token) -> Task<Result<wire::RegisterResponse>> {
      auto written = co_await stream.Write("rg-r", token);
      if (!written) co_return uvpp::Error(written.error());
      std::string got;
      while (got.size() < 4) {
        auto chunk = co_await stream.Read(token);
        if (!chunk) co_return uvpp::Error(chunk.error());
        got += *chunk;
      }
      co_return wire::RegisterResponse{};
    };
    auto made = RaceClient::Create(thread.loop(), PolicyFor(), options);
    CHECK_TRUE(static_cast<bool>(made));
    if (!made) return;
    *client_holder = *made;
    (void)uvpp::Spawn(thread.loop(),
                     [](std::shared_ptr<RaceClient> client, std::shared_ptr<Outcome> out,
                        RaceCandidate live, RaceCandidate dead) -> Task<void> {
      std::vector<RaceCandidate> candidates{dead, live};
      wire::RegisterRequest request;
      auto raced = co_await client->Connect(std::move(candidates), std::move(request),
                                            CancelToken{});
      if (raced) {
        out->result = std::move(*raced);
        out->has_result = true;
      } else {
        out->error = raced.error();
      }
      out->done.store(1);
      co_return;
    }(*client_holder, outcome, live, dead));
  });

  // 死候选要走完 handshake_timeout（2 s）才会被判负，给足余量。
  CHECK_TRUE(WaitFor([&]() { return outcome->done.load() == 1; }, 15s));
  CHECK_EQ(outcome->error, 0);
  CHECK_TRUE(outcome->has_result);
  if (outcome->has_result) {
    const RaceResult& result = outcome->result;
    // 冠军必须是活着的那台：优先级低的死候选先拨，但它永远握不上手。
    CHECK_EQ(result.candidate.candidate_id, std::string("live"));
    CHECK_EQ(static_cast<int>(result.connection.kind), static_cast<int>(TransportKind::kQuic));
    // 死候选必须在 attempts 里留痕，且失败阶段不是 Register（它连握手都没到）。
    bool saw_dead = false;
    for (const auto& attempt : result.attempts) {
      if (attempt.candidate_id != "dead") continue;
      saw_dead = true;
      CHECK_FALSE(attempt.register_attempted);
      // 两种合法形状：冠军先到 → 它在收集窗口之后被取消（`cancelled`）；或者它自己先
      // 走到超时 → 失败阶段落在拨号/握手之间。**不能**是 Register（它连握手都没到）。
      const auto stage = attempt.failure_stage;
      CHECK_TRUE(attempt.cancelled || stage == uvpp::signaling::RaceStage::kDial ||
                 stage == uvpp::signaling::RaceStage::kHandshake);
    }
    CHECK_TRUE(saw_dead);
    // 冠军的流接着还能用（真 socket，不是 mock）。
    auto write_ok = std::make_shared<std::atomic<int>>(0);
    thread.RunInLoopSync([&]() {
      (void)uvpp::Spawn(thread.loop(), [](std::shared_ptr<Stream> stream,
                                          std::shared_ptr<std::atomic<int>> ok) -> Task<void> {
        auto written = co_await stream->Write("zz");
        if (written) ok->store(1);
        co_return;
      }(result.connection.stream, write_ok));
    });
    CHECK_TRUE(WaitFor([&]() { return write_ok->load() == 1; }, 5s));
    thread.RunInLoopSync([&]() {
      if (result.connection.stream) result.connection.stream->Close();
    });
  }
  CHECK_TRUE(alive.accepted() >= 1);

  thread.RunInLoopSync([&]() { alive.Stop(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 3. 跨传输：TLS/TCP 与 QUIC 同场竞速，慢的那条不许赢
// ---------------------------------------------------------------------------
UVPP_TEST(signaling_race_socket, cross_transport_race_prefers_the_low_latency_entry) {
  LoopThread thread("race.socket.cross");
  CHECK_EQ(thread.Start(), 0);
  PemFiles pems;
  EchoQuicServer quic_server;
  EchoTlsServer tls_server;
  CHECK_TRUE(quic_server.Start(thread.loop(), pems, "uvpp/1"));
  // TLS 侧每次回包前多等 40 ms：QUIC 的握手 p50 在 10~20 ms 量级，差距足够大，
  // 排序不该靠运气。
  CHECK_TRUE(tls_server.Start(thread.loop(), {"uvpp/1"}, 40));

  RaceCandidate quic;
  quic.candidate_id = "quic";
  quic.transport = TransportKind::kQuic;
  quic.endpoint = EndpointFor(quic_server.endpoint(), "uvpp/1");
  quic.priority = 0;

  RaceCandidate tls;
  tls.candidate_id = "tls";
  tls.transport = TransportKind::kTlsTcp;
  tls.endpoint.server_id = "srv-tls-" + tls_server.endpoint().ToString();
  tls.endpoint.tls_endpoint = tls_server.endpoint();
  tls.endpoint.quic_endpoint = quic_server.endpoint();  // 键的一部分，不参与 TLS 拨号
  tls.endpoint.server_name = "localhost";
  tls.endpoint.alpn = "uvpp/1";
  tls.endpoint.verify_peer = false;
  tls.priority = 0;

  struct Outcome {
    std::atomic<int> done{0};
    int error = 0;
    RaceResult result;
    bool has_result = false;
  };
  auto outcome = std::make_shared<Outcome>();

  thread.RunInLoopSync([&]() {
    RaceClientOptions options;
    // 两条 dialer 都是**默认**实现：不加任何注入，验的就是线上会走的代码。
    options.dialers = TransportDialers::Default(thread.loop(), PolicyFor());
    options.handshake = [](const RaceCandidate&, Stream& stream, CancelToken token)
        -> Task<Result<wire::HandshakeResponse>> {
      auto written = co_await stream.Write("hs-r", token);
      if (!written) co_return uvpp::Error(written.error());
      std::string got;
      while (got.size() < 4) {
        auto chunk = co_await stream.Read(token);
        if (!chunk) co_return uvpp::Error(chunk.error());
        got += *chunk;
      }
      co_return wire::HandshakeResponse{};
    };
    options.register_fn = [](const RaceCandidate&, Stream& stream,
                             const wire::HandshakeResponse&, const wire::RegisterRequest&,
                             CancelToken token) -> Task<Result<wire::RegisterResponse>> {
      auto written = co_await stream.Write("rg-r", token);
      if (!written) co_return uvpp::Error(written.error());
      std::string got;
      while (got.size() < 4) {
        auto chunk = co_await stream.Read(token);
        if (!chunk) co_return uvpp::Error(chunk.error());
        got += *chunk;
      }
      co_return wire::RegisterResponse{};
    };
    auto made = RaceClient::Create(thread.loop(), PolicyFor(), options);
    CHECK_TRUE(static_cast<bool>(made));
    if (!made) return;
    std::shared_ptr<RaceClient> client = *made;
    (void)uvpp::Spawn(thread.loop(), [](std::shared_ptr<RaceClient> client,
                                        std::shared_ptr<Outcome> out, RaceCandidate quic,
                                        RaceCandidate tls) -> Task<void> {
      std::vector<RaceCandidate> candidates{quic, tls};
      wire::RegisterRequest request;
      auto raced = co_await client->Connect(std::move(candidates), std::move(request),
                                            CancelToken{});
      if (raced) {
        out->result = std::move(*raced);
        out->has_result = true;
      } else {
        out->error = raced.error();
      }
      out->done.store(1);
      co_return;
    }(client, outcome, quic, tls));
  });

  CHECK_TRUE(WaitFor([&]() { return outcome->done.load() == 1; }, 15s));
  CHECK_EQ(outcome->error, 0);
  CHECK_TRUE(outcome->has_result);
  if (outcome->has_result) {
    // 慢的那条（TLS，40 ms 延迟）不许赢：冠军必须是 QUIC，且连接就建在 QUIC 上。
    CHECK_EQ(outcome->result.candidate.candidate_id, std::string("quic"));
    CHECK_EQ(static_cast<int>(outcome->result.connection.kind),
             static_cast<int>(TransportKind::kQuic));
    // 两条候选都必须出现在 attempts 里：慢的那条要么已经完成（dial_ok，被收集窗口收下），
    // 要么在冠军胜出后被取消。少了任何一条，这条用例就退化成"只验 QUIC 能拨"。
    bool saw_quic = false;
    bool saw_tls = false;
    for (const auto& attempt : outcome->result.attempts) {
      if (attempt.candidate_id == "quic") {
        saw_quic = true;
        CHECK_TRUE(attempt.dial_ok);
      } else if (attempt.candidate_id == "tls") {
        saw_tls = true;
        CHECK_TRUE(attempt.dial_ok || attempt.cancelled);
      }
    }
    CHECK_TRUE(saw_quic);
    CHECK_TRUE(saw_tls);
    thread.RunInLoopSync([&]() {
      if (outcome->result.connection.stream) outcome->result.connection.stream->Close();
    });
  }

  thread.RunInLoopSync([&]() {
    quic_server.Stop();
    tls_server.Stop();
  });
  thread.Stop();
  thread.Join();
}

}  // namespace

#endif  // UVPP_HAS_NGTCP2
