// v5.69.0: browser signaling over WSS — ws:: subprotocol negotiation, the
// signaling::WssGateway upgrade path and a full signaling session (allocate ->
// hello -> service echo -> duplicate -> close) carried as binary WebSocket
// messages over the same FrameReader/EncodeFrame codec as native transports.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"
#include "test_tls_certificate.h"

using namespace std::chrono_literals;

namespace {

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP && defined(UVPP_HAS_TRANSPORT_ADAPTERS) && \
    UVPP_HAS_TRANSPORT_ADAPTERS

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::signaling::Envelope;
using uvpp::signaling::FrameReader;
using uvpp::signaling::Message;
using uvpp::signaling::WssGateway;
using uvpp::signaling::WssGatewayStats;
using uvpp::signaling::WssOptions;

/// 接受 `good:<user>` 的参考 AuthVerifier（与 test_signaling.cc 同口径）。
class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<Result<uvpp::signaling::UserId>> Verify(std::string_view token,
                                               const uvpp::signaling::ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) co_return Error(UV_EACCES);
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

/// 0x90 原样回显，其余说不支持。
class EchoService final : public uvpp::signaling::Service {
 public:
  std::atomic<std::uint64_t> calls{0};

  Task<Result<uvpp::signaling::ServiceReply>> Handle(
      std::shared_ptr<uvpp::signaling::Session> session, const Envelope& request) override {
    (void)session;
    calls.fetch_add(1, std::memory_order_relaxed);
    if (request.type == static_cast<uvpp::signaling::MessageType>(0x90)) {
      uvpp::signaling::Unknown echo;
      echo.type = request.type;
      echo.body = request.body;
      co_return uvpp::signaling::ServiceReply::Of(Message{std::move(echo)});
    }
    co_return uvpp::signaling::ServiceReply::Ignored();
  }
};

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.signal.wss") {}
  int Start() { return thread_.Start(); }
  uvpp::Loop* loop() const noexcept { return thread_.loop(); }
  void RunInLoopSync(const std::function<void()>& fn) { thread_.RunInLoopSync(fn); }

 private:
  LoopThread thread_;
};

struct Node {
  std::shared_ptr<uvpp::signaling::MemoryClientStore> clients =
      std::make_shared<uvpp::signaling::MemoryClientStore>();
  std::shared_ptr<uvpp::signaling::MemoryRoutingStore> routing =
      std::make_shared<uvpp::signaling::MemoryRoutingStore>();
  std::shared_ptr<EchoService> service = std::make_shared<EchoService>();
  std::shared_ptr<uvpp::signaling::Server> server;
  std::shared_ptr<WssGateway> gateway;
  unsigned short wss_port = 0;
};

bool StartNode(LoopFixture& thread, Node* node, WssOptions wss_options) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    uvpp::signaling::ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "wss-node";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    uvpp::signaling::ServerDependencies deps;
    deps.clients = node->clients;
    deps.routing = node->routing;
    deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(7);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = node->service;
    auto created = uvpp::signaling::Server::Create(thread.loop(), options, deps);
    if (!created) return;
    node->server = *created;
    UVPP_GO(thread.loop(), node->server->Serve());

    wss_options.bind = Endpoint::LoopbackIpv4(0);
    auto gateway = WssGateway::Create(thread.loop(), wss_options, node->server);
    if (!gateway) return;
    node->gateway = *gateway;
    node->wss_port = node->gateway->local_endpoint().port();
    UVPP_GO(thread.loop(), node->gateway->Serve());
    started = true;
  });
  return started;
}

void StopNode(LoopFixture& thread, Node* node) {
  thread.RunInLoopSync([&]() {
    if (node->gateway) node->gateway->Close();
    if (node->server) node->server->Close();
  });
  node->gateway.reset();
  node->server.reset();
}

struct BrowserOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Cell<int> duplicate_seen{0};
  uvpp_test::Text subprotocol;
  uvpp_test::Text echo;
};

struct BrowserArgs {
  unsigned short port = 0;
  bool use_tls = false;
  bool full_session = true;
  std::string subprotocol = "uvpp-signal";
  std::vector<std::pair<std::string, std::string>> headers;
  BrowserOutcome* out = nullptr;
};

/// 写一帧：EncodeFrame 的字节装进**一条** binary WebSocket 消息 —— 这正是
/// 浏览器端 `ws.send(bytes)` 的对端形状，和原生传输用的是同一份编码。
Task<Result<void>> SendEnvelope(const std::shared_ptr<Stream>& stream, std::uint32_t* seq,
                                std::uint32_t ack, Envelope envelope) {
  envelope.version = uvpp::signaling::kProtocolVersion;
  envelope.seq = (*seq)++;
  envelope.ack = ack;
  std::string bytes;
  uvpp::signaling::EncodeFrame(envelope, &bytes);
  auto wrote = co_await stream->Write(bytes);
  if (!wrote) co_return Error(wrote.error());
  co_return Result<void>{};
}

Task<Result<Envelope>> RequestFrame(const std::shared_ptr<Stream>& stream, FrameReader* reader,
                                    std::uint32_t* seq, std::uint32_t request_id,
                                    const Message& message) {
  Envelope envelope = uvpp::signaling::MakeEnvelope(message);
  envelope.request_id = request_id;
  envelope.flags =
      static_cast<std::uint8_t>(envelope.flags | uvpp::signaling::flags::kAckRequested);
  auto sent = co_await SendEnvelope(stream, seq, 0, envelope);
  if (!sent) co_return Error(sent.error());
  for (int i = 0; i < 32; ++i) {
    auto frame = co_await reader->Read(*stream);
    if (!frame) co_return Error(frame.error());
    if (frame->request_id == request_id && frame->response()) co_return *frame;
  }
  co_return Error(UV_EPROTO);
}

Task<void> BrowserCoroutine(BrowserArgs* args) {
  BrowserOutcome* out = args->out;
  int error = 0;
  auto socket = uvpp::Tcp::Create(uvpp::Loop::Current(), &error);
  if (!socket) {
    out->status = error != 0 ? error : UV_EINVAL;
    out->done = 1;
    co_return;
  }
  auto stream = uvpp::TcpStream::Create(socket);
  auto connected = co_await uvpp::ConnectTo(socket.get(), Endpoint::LoopbackIpv4(args->port));
  if (!connected) {
    stream->Close();
    out->status = connected.error();
    out->done = 1;
    co_return;
  }
  std::shared_ptr<Stream> base = stream;
#if defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
  if (args->use_tls) {
    auto context = uvpp_test::ClientTlsContext(true, "localhost");
    if (!context) {
      stream->Close();
      out->status = UV_EINVAL;
      out->done = 1;
      co_return;
    }
    auto tls = uvpp::TlsStream::Create(stream, context, &error);
    if (!tls) {
      stream->Close();
      out->status = error != 0 ? error : UV_EINVAL;
      out->done = 1;
      co_return;
    }
    auto handshake = co_await tls->Handshake();
    if (!handshake) {
      tls->Close();
      out->status = handshake.error();
      out->done = 1;
      co_return;
    }
    base = tls;
  }
#else
  if (args->use_tls) {
    stream->Close();
    out->status = UV_ENOTSUP;
    out->done = 1;
    co_return;
  }
#endif

  uvpp::ws::HandshakeOptions handshake;
  handshake.host = std::string(args->use_tls ? "localhost" : "127.0.0.1") + ":" +
                   std::to_string(args->port);
  handshake.target = "/ws";
  handshake.subprotocol = args->subprotocol;
  handshake.require_subprotocol = true;  // 浏览器语义：101 必须原样回提议的子协议
  handshake.headers = args->headers;
  auto upgraded = co_await uvpp::ws::Dial(base, handshake, {});
  if (!upgraded) {
    base->Close();
    out->status = upgraded.error();
    out->done = 1;
    co_return;
  }
  auto connection = *upgraded;
  out->subprotocol.assign(connection->subprotocol().data(), connection->subprotocol().size());
  if (!args->full_session) {
    (void)co_await connection->WriteClose(1000, "done");
    out->status = 0;
    out->done = 1;
    co_return;
  }

  auto adapter = uvpp::transport::WsStreamAdapter::Create(connection);
  if (!adapter) {
    connection->stream()->Close();
    out->status = UV_ENOMEM;
    out->done = 1;
    co_return;
  }
  std::shared_ptr<Stream> framed = adapter;
  FrameReader reader;
  std::uint32_t seq = 1;

  // 1) allocate_client_id —— 凭证在首条消息里，不在 URL query。
  uvpp::signaling::AllocateClientId allocate;
  allocate.token = "good:alice";
  allocate.device_hint = "browser";
  auto granted = co_await RequestFrame(framed, &reader, &seq, 1, Message{allocate});
  if (!granted) {
    out->status = granted.error();
    out->done = 1;
    co_return;
  }
  auto parsed_grant = uvpp::signaling::ParseMessage(*granted);
  auto* grant = parsed_grant ? std::get_if<uvpp::signaling::AllocateClientId>(&*parsed_grant) : nullptr;
  if (grant == nullptr || !grant->client_id.valid()) {
    out->status = -10;
    out->done = 1;
    co_return;
  }

  // 2) hello -> hello_ok
  uvpp::signaling::Hello hello;
  hello.client_id = grant->client_id;
  hello.token = "good:alice";
  hello.device_hint = "browser";
  auto greeted = co_await RequestFrame(framed, &reader, &seq, 2, Message{hello});
  if (!greeted) {
    out->status = greeted.error();
    out->done = 1;
    co_return;
  }
  auto parsed_greet = uvpp::signaling::ParseMessage(*greeted);
  auto* ok = parsed_greet ? std::get_if<uvpp::signaling::HelloOk>(&*parsed_greet) : nullptr;
  if (ok == nullptr || !ok->client_id.valid() || !ok->session_id.valid() ||
      ok->node != "wss-node") {
    out->status = -11;
    out->done = 1;
    co_return;
  }

  // 3) 业务请求：0x90 原样回显
  uvpp::signaling::Unknown echo;
  echo.type = static_cast<uvpp::signaling::MessageType>(0x90);
  echo.body = "hello-from-browser";
  auto echoed = co_await RequestFrame(framed, &reader, &seq, 3, Message{echo});
  if (!echoed) {
    out->status = echoed.error();
    out->done = 1;
    co_return;
  }
  auto parsed_echo = uvpp::signaling::ParseMessage(*echoed);
  auto* reply = parsed_echo ? std::get_if<uvpp::signaling::Unknown>(&*parsed_echo) : nullptr;
  if (reply == nullptr || reply->type != echo.type || reply->body != echo.body) {
    out->status = -12;
    out->done = 1;
    co_return;
  }
  out->echo.assign(reply->body.data(), reply->body.size());

  // 4) 同一个 request_id 再来一次：去重窗口回 kDuplicate，不重放副作用。
  Envelope duplicate = uvpp::signaling::MakeEnvelope(Message{echo});
  duplicate.request_id = 3;
  auto resent = co_await SendEnvelope(framed, &seq, 0, duplicate);
  if (!resent) {
    out->status = resent.error();
    out->done = 1;
    co_return;
  }
  bool saw_duplicate = false;
  for (int i = 0; i < 32 && !saw_duplicate; ++i) {
    auto frame = co_await reader.Read(*framed);
    if (!frame) {
      out->status = frame.error();
      out->done = 1;
      co_return;
    }
    // SendError 的错误帧只有 kControl（不是 kResponse），按 request_id 认即可。
    if (frame->request_id != 3) continue;
    auto parsed = uvpp::signaling::ParseMessage(*frame);
    auto* failure = parsed ? std::get_if<uvpp::signaling::ErrorReply>(&*parsed) : nullptr;
    saw_duplicate = failure != nullptr && failure->status == uvpp::signaling::Status::kDuplicate;
  }
  if (!saw_duplicate) {
    out->status = -13;
    out->done = 1;
    co_return;
  }
  out->duplicate_seen = 1;

  // 5) 浏览器关页：发 close(1000)，服务端会话随读循环退出收尾。
  (void)co_await connection->WriteClose(1000, "bye");
  out->status = 0;
  out->done = 1;
  co_return;
}

#endif  // UVPP_HAS_HTTP && UVPP_HAS_TRANSPORT_ADAPTERS

}  // namespace

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP && defined(UVPP_HAS_TRANSPORT_ADAPTERS) && \
    UVPP_HAS_TRANSPORT_ADAPTERS

UVPP_TEST(signaling_wss, browser_session_round_trip_over_ws) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  Node node;
  WssOptions options;
  CHECK_TRUE(StartNode(thread, &node, options));

  BrowserOutcome out;
  BrowserArgs args;
  args.port = node.wss_port;
  args.out = &out;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&args)); });

  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done != 0; }));
  CHECK_EQ(out.status.get(), 0);
  CHECK_EQ(out.subprotocol, std::string("uvpp-signal"));
  CHECK_EQ(out.echo, std::string("hello-from-browser"));
  CHECK_EQ(out.duplicate_seen.get(), 1);
  CHECK_EQ(node.service->calls.load(), std::uint64_t{1});

  // 会话收尾后 counters 归位：已接受 1、活跃 0、已关闭 1。
  CHECK_TRUE(uvpp_test::WaitFor([&] {
    const WssGatewayStats stats = node.gateway->stats();
    return stats.accepted == 1 && stats.active == 0 && stats.closed == 1;
  }));
  StopNode(thread, &node);
}

UVPP_TEST(signaling_wss, subprotocol_mismatch_is_refused_before_upgrade) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  Node node;
  WssOptions options;
  CHECK_TRUE(StartNode(thread, &node, options));

  // 浏览器提出别的子协议：101 之前就回 400，握手失败，不建会话。
  BrowserOutcome other;
  BrowserArgs args;
  args.port = node.wss_port;
  args.subprotocol = "other-protocol";
  args.out = &other;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&args)); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return other.done != 0; }));
  CHECK_EQ(other.status.get(), UV_EPROTO);

  // 完全不提供子协议也同样被拒。
  BrowserOutcome none;
  BrowserArgs bare;
  bare.port = node.wss_port;
  bare.subprotocol.clear();
  bare.out = &none;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&bare)); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return none.done != 0; }));
  CHECK_EQ(none.status.get(), UV_EPROTO);

  const WssGatewayStats stats = node.gateway->stats();
  CHECK_EQ(stats.upgrade_failed_subprotocol, std::uint64_t{2});
  CHECK_EQ(stats.accepted, std::uint64_t{0});
  CHECK_EQ(stats.active, std::uint64_t{0});
  StopNode(thread, &node);
}

UVPP_TEST(signaling_wss, origin_allowlist_blocks_foreign_pages_and_allows_listed) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  Node node;
  WssOptions options;
  options.allowed_origins = {"https://app.example"};
  CHECK_TRUE(StartNode(thread, &node, options));

  BrowserOutcome evil;
  BrowserArgs foreign_args;
  foreign_args.port = node.wss_port;
  foreign_args.full_session = false;
  foreign_args.headers = {{"Origin", "https://evil.example"}};
  foreign_args.out = &evil;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&foreign_args)); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return evil.done != 0; }));
  CHECK_EQ(evil.status.get(), UV_EPROTO);
  CHECK_EQ(node.gateway->stats().upgrade_failed_origin, std::uint64_t{1});

  BrowserOutcome good;
  BrowserArgs listed_args;
  listed_args.port = node.wss_port;
  listed_args.headers = {{"Origin", "https://app.example"}};
  listed_args.out = &good;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&listed_args)); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return good.done != 0; }));
  CHECK_EQ(good.status.get(), 0);
  CHECK_EQ(good.echo, std::string("hello-from-browser"));
  CHECK_EQ(node.gateway->stats().accepted, std::uint64_t{1});
  StopNode(thread, &node);
}

UVPP_TEST(signaling_wss, wss_over_tls_carries_the_full_session) {
#if defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
  auto server_context = uvpp_test::ServerTlsContext();
  CHECK_TRUE(server_context != nullptr);
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  Node node;
  WssOptions options;
  options.tls = server_context;
  CHECK_TRUE(StartNode(thread, &node, options));

  BrowserOutcome out;
  BrowserArgs args;
  args.port = node.wss_port;
  args.use_tls = true;
  args.out = &out;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), BrowserCoroutine(&args)); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return out.done != 0; }));
  CHECK_EQ(out.status.get(), 0);
  CHECK_EQ(out.subprotocol, std::string("uvpp-signal"));
  CHECK_EQ(out.echo, std::string("hello-from-browser"));
  CHECK_TRUE(uvpp_test::WaitFor([&] {
    const WssGatewayStats stats = node.gateway->stats();
    return stats.accepted == 1 && stats.closed == 1 && stats.active == 0;
  }));
  StopNode(thread, &node);
#else
  CHECK_TRUE(true);  // 该构型没有 TLS：wss 测试不编译运行
#endif
}

UVPP_TEST(signaling_wss, gateway_create_validates_arguments) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  WssOptions options;
  auto no_target = WssGateway::Create(thread.loop(), options, nullptr);
  CHECK_TRUE(!no_target);
  if (!no_target) CHECK_EQ(no_target.error(), UV_EINVAL);

  uvpp::signaling::ServerOptions server_options;
  server_options.bind = Endpoint::LoopbackIpv4(0);
  uvpp::signaling::ServerDependencies deps;
  deps.auth = std::make_shared<TestAuth>();
  auto server = uvpp::signaling::Server::Create(thread.loop(), server_options, deps);
  CHECK_TRUE(server.has_value());

  WssOptions bad_path = options;
  bad_path.path = "ws";
  auto rc = WssGateway::Create(thread.loop(), bad_path, *server);
  CHECK_TRUE(!rc);
  if (!rc) CHECK_EQ(rc.error(), UV_EINVAL);

  WssOptions bad_sub = options;
  bad_sub.subprotocol.clear();
  auto rc2 = WssGateway::Create(thread.loop(), bad_sub, *server);
  CHECK_TRUE(!rc2);
  if (!rc2) CHECK_EQ(rc2.error(), UV_EINVAL);

  thread.RunInLoopSync([&]() { (*server)->Close(); });
}

#endif  // UVPP_HAS_HTTP && UVPP_HAS_TRANSPORT_ADAPTERS