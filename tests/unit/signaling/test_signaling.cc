// Tests for signaling: the wire format, the session state machine, seq/ack,
// de-duplication, the offline queue, migration and graceful shutdown.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <memory>
#include <optional>
#include <atomic>
#include <string>
#include <vector>

#include <uvpp/core/clock.h>
#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Deadline;
using uvpp::Error;
using uvpp::IsError;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::Envelope;
using uvpp::signaling::FrameReader;
using uvpp::signaling::HelloOk;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::Server;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::Service;
using uvpp::signaling::Session;
using uvpp::signaling::SessionId;
using uvpp::signaling::Status;

/// 接受 `good:<user>` 的参考 AuthVerifier。生产实现是 JWT / 网关签名，
/// 这里只要能区分「有身份」和「没身份」就够了。
class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<uvpp::Result<uvpp::signaling::UserId>> Verify(
      std::string_view token, const uvpp::signaling::ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return Error(UV_EACCES);
    }
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

/// 记录调用次数的 service：把 `0x90` 类型原样回显，其他类型说「不支持」。
class CountingService final : public Service {
 public:
  std::uint64_t calls = 0;

  Task<uvpp::Result<uvpp::signaling::ServiceReply>> Handle(std::shared_ptr<Session> session,
                                                           const Envelope& request) override {
    (void)session;
    ++calls;
    if (request.type == static_cast<MessageType>(0x90)) {
      uvpp::signaling::Unknown echo;
      echo.type = request.type;
      echo.body = request.body;
      co_return uvpp::signaling::ServiceReply::Of(Message{std::move(echo)});
    }
    co_return uvpp::signaling::ServiceReply::Ignored();
  }
};

/// 记录握手协商后的 Session::capabilities() 位图，供集成测试断言。
class CapsProbeService final : public Service {
 public:
  std::atomic<std::uint64_t> mask{0};

  Task<uvpp::Result<uvpp::signaling::ServiceReply>> Handle(std::shared_ptr<Session> session,
                                                           const Envelope& request) override {
    const auto& caps = session->capabilities();
    std::uint64_t bits = 0;
    if (caps.fec) bits |= 1;
    if (caps.push) bits |= 2;
    if (caps.quic) bits |= 4;
    if (caps.metrics) bits |= 8;
    if (caps.block_bytes == (8u << 20)) bits |= 16;
    mask.store(bits, std::memory_order_release);
    uvpp::signaling::Unknown echo;
    echo.type = request.type;
    echo.body = request.body;
    co_return uvpp::signaling::ServiceReply::Of(Message{std::move(echo)});
  }
};

struct Node {
  std::shared_ptr<uvpp::signaling::MemoryClientStore> clients =
      std::make_shared<uvpp::signaling::MemoryClientStore>();
  std::shared_ptr<uvpp::signaling::MemoryRoutingStore> routing =
      std::make_shared<uvpp::signaling::MemoryRoutingStore>();
  std::shared_ptr<CountingService> service = std::make_shared<CountingService>();
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

bool StartNode(LoopThread& thread, Node* node, const std::string& name,
               std::size_t max_message_bytes = uvpp::signaling::kDefaultMaxMessageBytes,
               bool with_service = true,
               const uvpp::signaling::Caps& caps = uvpp::signaling::Caps{},
               std::shared_ptr<Service> override_service = nullptr,
               const std::string& cipher_key = {}) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = name;
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    options.max_message_bytes = max_message_bytes;
    options.caps = caps;
    options.cipher_key = cipher_key;
    if (options.caps.block_bytes == 0) {
      options.caps.block_bytes = 8u << 20;
    }
    uvpp::signaling::ServerDependencies deps;
    deps.clients = node->clients;
    deps.routing = node->routing;
    deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(7);
    deps.auth = std::make_shared<TestAuth>();
    if (override_service) {
      deps.service = std::move(override_service);
    } else if (with_service) {
      deps.service = node->service;
    }
    auto created = Server::Create(thread.loop(), options, deps);
    if (!created) {
      return;
    }
    node->server = *created;
    node->port = node->server->local_endpoint().port();
    UVPP_GO(thread.loop(), node->server->Serve());
    started = true;
  });
  return started;
}

struct ClientRun {
  uvpp_test::Cell<int> status{-1};
  HelloOk hello;
  std::shared_ptr<Client> client;
};

void MakeClient(LoopThread& thread, unsigned short port, ClientOptions options, ClientRun* run) {
  thread.RunInLoopSync([&]() {
    options.server = Endpoint::LoopbackIpv4(port);
    if (options.token.empty()) {
      options.token = "good:alice";
    }
    auto created = Client::Create(thread.loop(), options);
    if (!created) {
      run->status = created.error();
      return;
    }
    run->client = *created;
  });
}

std::uint32_t MonotonicMs() {
  return static_cast<std::uint32_t>(uvpp::MonotonicNanos() / 1'000'000ull);
}

/// 一个带 tag 0x100（业务扩展）+ 未知 tag 的 TLV 体。
std::string ExtensionBody(const std::string& text) {
  std::string body;
  uvpp::tlv::Writer writer(&body);
  writer.WriteString(0x100, text);
  writer.WriteUint(0x101, 42);
  return body;
}

std::string ExtensionText(const std::string& body) {
  auto map = uvpp::tlv::Map::Parse(body, uvpp::tlv::Limits{}, /*allow_repeated=*/true);
  if (!map) {
    return {};
  }
  auto value = map->GetBytes(0x100);
  return value ? std::string(*value) : std::string();
}

// ---------------------------------------------------------------------------
// 场景（都是自由函数：协程帧里只放值/指针，绝不放被销毁的闭包）
// ---------------------------------------------------------------------------

Task<void> ConnectScenario(std::shared_ptr<Client> client, ClientRun* run) {
  auto hello = co_await client->Connect();
  if (!hello) {
    run->status = hello.error();
    co_return;
  }
  run->hello = *hello;
  run->status = 0;
}

Task<void> StoresScenario(uvpp::signaling::MemoryClientStore* clients,
                          uvpp::signaling::MemoryRoutingStore* routing,
                          uvpp_test::Cell<int>* out) {
  uvpp::signaling::ClientRecord record;
  record.id = ClientId::FromUint64(77);
  record.user = uvpp::signaling::UserId{"alice"};
  record.device_hint = "dev-1";
  auto inserted = co_await clients->Insert(record);
  if (!inserted) {
    *out = inserted.error();
    co_return;
  }
  // 同一台设备再插一次就是 EEXIST（幂等由 FindByDevice 提供）。
  auto again = co_await clients->Insert(record);
  if (!IsError(again, UV_EEXIST)) {
    *out = -1000;
    co_return;
  }
  auto by_device = co_await clients->FindByDevice(uvpp::signaling::UserId{"alice"}, "dev-1");
  if (!by_device || by_device->id.ToString() != record.id.ToString()) {
    *out = -1001;
    co_return;
  }
  auto missing = co_await clients->Find(ClientId::FromUint64(1));
  if (!IsError(missing, UV_ENOENT)) {
    *out = -1002;
    co_return;
  }
  auto frozen = co_await clients->SetState(record.id, uvpp::signaling::ClientState::kFrozen);
  if (!frozen) {
    *out = frozen.error();
    co_return;
  }
  auto refetched = co_await clients->Find(record.id);
  if (!refetched || refetched->state != uvpp::signaling::ClientState::kFrozen) {
    *out = -1003;
    co_return;
  }

  uvpp::signaling::SessionRecord route;
  route.session = *SessionId::FromString("00112233445566778899aabbccddeeff");
  route.client = record.id;
  route.node = "node-a";
  route.ttl = 50ms;
  auto upserted = co_await routing->Upsert(route);
  if (!upserted) {
    *out = upserted.error();
    co_return;
  }
  auto found = co_await routing->Lookup(record.id);
  if (!found || found->node != "node-a") {
    *out = -1004;
    co_return;
  }
  auto touched = co_await routing->Touch(record.id, 50ms);
  if (!touched) {
    *out = touched.error();
    co_return;
  }
  // TTL 过期之后就不该再找得到：节点崩溃时没人会替你 Remove。
  co_await uvpp::SleepFor(120ms);
  auto expired = co_await routing->Lookup(record.id);
  if (!IsError(expired, UV_ENOENT)) {
    *out = -1005;
    co_return;
  }
  co_await routing->Upsert(route);
  co_await routing->Remove(route.session);
  auto removed = co_await routing->Lookup(record.id);
  if (!IsError(removed, UV_ENOENT)) {
    *out = -1006;
    co_return;
  }
  *out = 0;
  co_return;
}

Task<void> RouteScenario(uvpp::signaling::MemoryRoutingStore* routing, ClientId client,
                         SessionId session, uvpp_test::Cell<int>* out) {
  auto record = co_await routing->Lookup(client);
  if (!record) {
    *out = record.error();
    co_return;
  }
  if (record->node != "node-a" || record->session.ToString() != session.ToString()) {
    *out = -1;
    co_return;
  }
  *out = 0;
  co_return;
}

Task<void> HeartbeatScenario(std::shared_ptr<Client> client, uvpp_test::Cell<int>* out) {
  uvpp::signaling::Heartbeat heartbeat;
  heartbeat.ts = MonotonicMs();
  auto reply = co_await client->Request(Message{heartbeat}, 3s);
  if (!reply) {
    *out = reply.error();
    co_return;
  }
  auto* echo = std::get_if<uvpp::signaling::Heartbeat>(&*reply);
  if (echo == nullptr || echo->ts != heartbeat.ts) {
    *out = -1;
    co_return;
  }
  *out = 0;
  co_return;
}

Task<void> CloseScenario(std::shared_ptr<Client> client, uvpp_test::Cell<int>* out) {
  auto done = co_await client->Close();
  *out = done ? 0 : done.error();
  co_return;
}

/// 在 loop 还活着的时候把客户端关干净：`Client::Close()` 是协程，
/// 只调用不等待等于什么都没做，而留下活着的 Tcp 到 loop 线程退出之后就会踩内存。
void CloseClient(LoopThread& thread, const std::shared_ptr<Client>& client) {
  if (!client) {
    return;
  }
  uvpp_test::Cell<int> done{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CloseScenario(client, &done)); });
  uvpp_test::WaitFor([&]() { return done.get() != -1; }, 5s);
}

Task<void> DeliverScenario(Server* server, ClientId client, uvpp_test::Cell<int>* queued,
                           uvpp_test::Cell<int>* realtime) {
  for (int i = 0; i < 3; ++i) {
    uvpp::signaling::Unknown notify;
    notify.type = static_cast<MessageType>(0x90);  // 业务扩展类型：解析后仍是 Unknown
    notify.body = ExtensionBody(std::string("n") + std::to_string(i));
    auto placed = co_await server->Deliver(client, Message{notify}, uvpp::signaling::flags::kReliable);
    if (!placed || *placed != Server::Delivery::kQueued) {
      *queued = placed ? -1 : placed.error();
      co_return;
    }
  }
  *queued = 0;

  uvpp::signaling::Unknown live;
  live.type = static_cast<MessageType>(0x90);
  live.body = ExtensionBody("live");
  auto now = co_await server->Deliver(client, Message{live}, 0);
  *realtime = now ? static_cast<int>(*now) : now.error();
  co_return;
}

Task<void> CollectScenario(std::shared_ptr<Client> client, int count, uvpp_test::Text* text,
                           uvpp_test::Cell<int>* out) {
  for (int i = 0; i < count; ++i) {
    Deadline deadline = Deadline(Loop::Current(), 3s);
    auto envelope = co_await client->Receive(deadline.Token());
    if (!envelope) {
      *out = envelope.error();
      co_return;
    }
    auto parsed = uvpp::signaling::ParseMessage(*envelope);
    if (!parsed) {
      *out = -1;
      co_return;
    }
    const auto* unknown = std::get_if<uvpp::signaling::Unknown>(&*parsed);
    if (unknown == nullptr) {
      *out = -2;
      co_return;
    }
    const std::string text_value = ExtensionText(unknown->body);
    text->append(text_value.data(), text_value.size());
    text->append("\n", 1);
  }
  *out = 0;
  co_return;
}

Task<void> ExpectByeScenario(std::shared_ptr<Client> client, uvpp::signaling::ByeReason reason,
                             uvpp_test::Cell<int>* out) {
  for (;;) {
    Deadline deadline = Deadline(Loop::Current(), 3s);
    auto envelope = co_await client->Receive(deadline.Token());
    if (!envelope) {
      *out = envelope.error();
      co_return;
    }
    auto parsed = uvpp::signaling::ParseMessage(*envelope);
    if (!parsed) {
      *out = -1;
      co_return;
    }
    const auto* bye = std::get_if<uvpp::signaling::Bye>(&*parsed);
    if (bye == nullptr) {
      continue;  // policy 之类的帧先到
    }
    *out = bye->reason == reason ? 0 : -2;
    co_return;
  }
}

Task<void> MigrateScenario(Server* server, ClientId client, std::string target,
                           uvpp_test::Cell<int>* out) {
  auto done = co_await server->Migrate(client, std::move(target));
  *out = done ? 0 : done.error();
  co_return;
}

Task<void> ShutdownScenario(Server* server, uvpp_test::Cell<int>* out) {
  auto report = co_await server->Shutdown(2s);
  *out = report ? 0 : report.error();
  co_return;
}

Task<void> DedupeScenario(std::shared_ptr<Client> client, uvpp_test::Cell<int>* out) {
  Envelope frame;
  frame.type = static_cast<MessageType>(0x90);
  frame.body = ExtensionBody("once");
  frame.request_id = 77;
  frame.flags = uvpp::signaling::flags::kReliable;

  auto first = client->SendFrame(frame);
  if (!first) {
    *out = first.error();
    co_return;
  }
  Deadline first_deadline = Deadline(Loop::Current(), 3s);
  auto echo = co_await client->Receive(first_deadline.Token());
  if (!echo) {
    *out = echo.error();
    co_return;
  }
  if (echo->request_id != 77 || !echo->response()) {
    *out = -1;
    co_return;
  }

  // 同一个 request_id 再来一次：副作用不重做，回一个明确的 kDuplicate。
  auto second = client->SendFrame(frame);
  if (!second) {
    *out = second.error();
    co_return;
  }
  Deadline second_deadline = Deadline(Loop::Current(), 3s);
  auto duplicate = co_await client->Receive(second_deadline.Token());
  if (!duplicate) {
    *out = duplicate.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*duplicate);
  if (!parsed) {
    *out = -2;
    co_return;
  }
  const auto* failure = std::get_if<uvpp::signaling::ErrorReply>(&*parsed);
  *out = (failure != nullptr && failure->status == Status::kDuplicate) ? 0 : -3;
  co_return;
}

/// 裸连接探针：拿一条 TcpStream，不走 Client 的状态机。
struct RawProbe {
  unsigned short port = 0;
  int version = 1;
  std::string body;
  MessageType type = MessageType::kQuery;
  std::uint32_t request_id = 0;
  uvpp_test::Cell<int>* status = nullptr;
  uvpp_test::Cell<int>* saw_error = nullptr;
  bool expect_error_then_eof = false;
  bool expect_not_ready_keeps_open = false;
};

Task<void> RawProbeScenario(RawProbe probe) {
  int error = 0;
  auto tcp = uvpp::Tcp::Create(Loop::Current(), &error);
  if (!tcp) {
    *probe.status = error;
    co_return;
  }
  auto connected = co_await uvpp::ConnectTo(tcp.get(), Endpoint::LoopbackIpv4(probe.port));
  if (!connected) {
    *probe.status = connected.error();
    co_return;
  }
  auto stream = uvpp::TcpStream::Create(std::move(tcp));

  Envelope frame;
  frame.version = static_cast<std::uint8_t>(probe.version);
  frame.type = probe.type;
  frame.request_id = probe.request_id;
  frame.body = probe.body;
  std::string bytes;
  uvpp::signaling::EncodeFrame(frame, &bytes);
  auto wrote = co_await stream->Write(bytes);
  if (!wrote) {
    *probe.status = wrote.error();
    co_return;
  }

  FrameReader reader;
  {
    Deadline deadline = Deadline(Loop::Current(), 3s);
    auto reply = co_await reader.Read(*stream, deadline.Token());
    if (!reply) {
      *probe.status = reply.error();
      stream->Close();
      co_return;
    }
    auto parsed = uvpp::signaling::ParseMessage(*reply);
    if (!parsed) {
      *probe.status = -1;
      stream->Close();
      co_return;
    }
    const auto* failure = std::get_if<uvpp::signaling::ErrorReply>(&*parsed);
    if (probe.saw_error != nullptr) {
      *probe.saw_error = failure != nullptr ? 1 : -1;
    }
    if (probe.expect_not_ready_keeps_open) {
      *probe.status = (failure != nullptr && failure->status == Status::kNotReady &&
                       stream->IsOpen())
                          ? 0
                          : -2;
      stream->Close();
      co_return;
    }
    if (probe.expect_error_then_eof) {
      Deadline again = Deadline(Loop::Current(), 3s);
      auto rest = co_await reader.Read(*stream, again.Token());
      *probe.status = IsError(rest, UV_EOF) ? 0 : -3;
      stream->Close();
      co_return;
    }
    *probe.status = 0;
    stream->Close();
    co_return;
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// 线格式
// ---------------------------------------------------------------------------

UVPP_TEST(signaling, frame_round_trip_and_rejections) {
  Envelope original;
  original.type = MessageType::kHello;
  original.flags = uvpp::signaling::flags::kReliable | uvpp::signaling::flags::kAckRequested;
  original.seq = 7;
  original.ack = 5;
  original.request_id = 42;
  original.body = std::string("body-bytes");

  std::string bytes;
  uvpp::signaling::EncodeFrame(original, &bytes);

  Envelope decoded;
  auto used = uvpp::signaling::DecodeFrame(bytes, &decoded);
  CHECK_TRUE(static_cast<bool>(used));
  CHECK_EQ(*used, bytes.size());
  CHECK_EQ(static_cast<int>(decoded.type), static_cast<int>(original.type));
  CHECK_EQ(static_cast<int>(decoded.flags), static_cast<int>(original.flags));
  CHECK_EQ(decoded.seq, 7u);
  CHECK_EQ(decoded.ack, 5u);
  CHECK_EQ(decoded.request_id, 42u);
  CHECK_EQ(decoded.body, original.body);

  // 半帧：不是错误，是「再读一点」。
  Envelope partial;
  auto more =
      uvpp::signaling::DecodeFrame(std::string_view(bytes).substr(0, bytes.size() - 1), &partial);
  CHECK_TRUE(IsError(more, UV_EAGAIN));

  // 头里的 body_len 和 varint 总长必须自洽，否则就是 UV_EPROTO。
  std::string corrupt = bytes;
  corrupt[17] = 0;
  corrupt[18] = 0;
  corrupt[19] = 0;
  corrupt[20] = 1;
  Envelope broken;
  auto mismatch = uvpp::signaling::DecodeFrame(corrupt, &broken);
  CHECK_TRUE(IsError(mismatch, UV_EPROTO));

  // 超过上限：不等收全就报 EMSGSIZE。
  Envelope big;
  big.body = std::string(300, 'x');
  std::string big_bytes;
  uvpp::signaling::EncodeFrame(big, &big_bytes);
  Envelope sink;
  auto too_big = uvpp::signaling::DecodeFrame(big_bytes, &sink, 128);
  CHECK_TRUE(IsError(too_big, UV_EMSGSIZE));

  // 只收到长度前缀就已经超限：同样立刻报。
  std::string prefix_only;
  uvpp::codec::AppendVarint(prefix_only, 1u << 20);
  Envelope sink2;
  auto prefix_big = uvpp::signaling::DecodeFrame(prefix_only, &sink2, 1024);
  CHECK_TRUE(IsError(prefix_big, UV_EMSGSIZE));
}

UVPP_TEST(signaling, messages_round_trip) {
  uvpp::signaling::Hello hello;
  hello.client_id = ClientId::FromUint64(0x1122334455667788ull);
  hello.token = "good:alice";
  hello.device_hint = "dev-1";
  hello.labels = {"lan", "ssd"};
  hello.caps.fec = true;
  hello.caps.max_p2p = 8;
  hello.last_server_seq = 9;
  hello.net.type = 3;
  hello.net.rtt_us = 12'000;
  hello.net.jitter_us = 300;
  hello.node = "node-a";

  auto parsed_hello = uvpp::signaling::ParseMessage(uvpp::signaling::MakeEnvelope(hello));
  CHECK_TRUE(static_cast<bool>(parsed_hello));
  const auto* back_hello = std::get_if<uvpp::signaling::Hello>(&*parsed_hello);
  CHECK_TRUE(back_hello != nullptr);
  CHECK_EQ(back_hello->client_id.ToString(), hello.client_id.ToString());
  CHECK_EQ(back_hello->token, hello.token);
  CHECK_EQ(back_hello->device_hint, hello.device_hint);
  CHECK_EQ(back_hello->labels.size(), 2u);
  CHECK_TRUE(back_hello->caps.fec);
  CHECK_EQ(back_hello->caps.max_p2p, 8u);
  CHECK_EQ(back_hello->last_server_seq, 9u);
  CHECK_EQ(back_hello->net.type, 3u);
  CHECK_EQ(back_hello->net.rtt_us, 12'000u);
  CHECK_EQ(back_hello->node, hello.node);

  HelloOk ok;
  ok.session_id.bytes[0] = 1;
  ok.session_id.bytes[15] = 2;
  ok.client_id = hello.client_id;
  ok.heartbeat_ms = 15'000;
  ok.max_message_bytes = 65'536;
  ok.stun = {Endpoint::FromString("1.2.3.4:3478")};
  ok.turn = {Endpoint::FromString("5.6.7.8:3478")};
  ok.policy = "opaque";
  ok.caps.block_bytes = 8u << 20;
  ok.node = "node-a";
  ok.server_seq = 11;
  auto parsed_ok = uvpp::signaling::ParseMessage(uvpp::signaling::MakeEnvelope(ok));
  CHECK_TRUE(static_cast<bool>(parsed_ok));
  const auto* back_ok = std::get_if<HelloOk>(&*parsed_ok);
  CHECK_TRUE(back_ok != nullptr);
  CHECK_EQ(back_ok->session_id.ToString(), ok.session_id.ToString());
  CHECK_EQ(back_ok->client_id.ToString(), hello.client_id.ToString());
  CHECK_EQ(back_ok->heartbeat_ms, 15'000u);
  CHECK_EQ(back_ok->stun.size(), 1u);
  CHECK_EQ(back_ok->turn.size(), 1u);
  CHECK_EQ(back_ok->policy, std::string("opaque"));
  CHECK_EQ(back_ok->caps.block_bytes, 8u << 20);
  CHECK_EQ(back_ok->node, ok.node);
  CHECK_EQ(back_ok->server_seq, 11u);

  uvpp::signaling::Bye bye;
  bye.reason = uvpp::signaling::ByeReason::kMigrate;
  bye.detail = "10.0.0.2:9000";
  auto parsed_bye = uvpp::signaling::ParseMessage(uvpp::signaling::MakeEnvelope(bye));
  CHECK_TRUE(static_cast<bool>(parsed_bye));
  const auto* back_bye = std::get_if<uvpp::signaling::Bye>(&*parsed_bye);
  CHECK_TRUE(back_bye != nullptr);
  CHECK_EQ(static_cast<int>(back_bye->reason),
           static_cast<int>(uvpp::signaling::ByeReason::kMigrate));
  CHECK_EQ(back_bye->detail, bye.detail);

  uvpp::signaling::ErrorReply failure;
  failure.status = Status::kDuplicate;
  auto parsed_error = uvpp::signaling::ParseMessage(uvpp::signaling::MakeEnvelope(failure));
  CHECK_TRUE(static_cast<bool>(parsed_error));
  const auto* back_error = std::get_if<uvpp::signaling::ErrorReply>(&*parsed_error);
  CHECK_TRUE(back_error != nullptr);
  CHECK_EQ(static_cast<int>(back_error->status), static_cast<int>(Status::kDuplicate));

  uvpp::signaling::Heartbeat beat;
  beat.ts = 1234;
  beat.load_up_bps = 900'000;
  beat.p2p_count = 3;
  auto parsed_beat = uvpp::signaling::ParseMessage(uvpp::signaling::MakeEnvelope(beat));
  CHECK_TRUE(static_cast<bool>(parsed_beat));
  const auto* back_beat = std::get_if<uvpp::signaling::Heartbeat>(&*parsed_beat);
  CHECK_TRUE(back_beat != nullptr);
  CHECK_EQ(back_beat->ts, 1234u);
  CHECK_EQ(back_beat->load_up_bps, 900'000u);
  CHECK_EQ(back_beat->p2p_count, 3u);
}

UVPP_TEST(signaling, unknown_messages_and_tags_survive_a_round_trip) {
  // 业务扩展类型：库既不解释也不改写。
  Envelope original;
  original.type = static_cast<MessageType>(0x90);
  original.flags = uvpp::signaling::flags::kReliable;  // 业务消息的默认标志
  original.body = ExtensionBody("payload");

  std::string first;
  uvpp::signaling::EncodeFrame(original, &first);

  Envelope decoded;
  auto used = uvpp::signaling::DecodeFrame(first, &decoded);
  CHECK_TRUE(static_cast<bool>(used));

  auto parsed = uvpp::signaling::ParseMessage(decoded);
  CHECK_TRUE(static_cast<bool>(parsed));
  const auto* unknown = std::get_if<uvpp::signaling::Unknown>(&*parsed);
  CHECK_TRUE(unknown != nullptr);
  CHECK_EQ(static_cast<int>(unknown->type), 0x90);
  CHECK_EQ(unknown->body, original.body);

  Envelope reencoded = uvpp::signaling::MakeEnvelope(*unknown);
  CHECK_EQ(static_cast<int>(reencoded.type), 0x90);
  CHECK_EQ(reencoded.body, original.body);

  std::string second;
  uvpp::signaling::EncodeFrame(reencoded, &second);
  CHECK_EQ(second, first);
}

UVPP_TEST(signaling, ids_and_snowflake_are_stable_and_monotonic) {
  const ClientId id = ClientId::FromUint64(0x0102030405060708ull);
  CHECK_EQ(id.ToString(), std::string("0102030405060708"));
  auto parsed = ClientId::FromString("0102030405060708");
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_EQ(parsed->ToString(), id.ToString());
  CHECK_FALSE(static_cast<bool>(ClientId::FromString("nope")));

  auto session = SessionId::FromString("00112233445566778899aabbccddeeff");
  CHECK_TRUE(static_cast<bool>(session));
  CHECK_EQ(session->ToString(), std::string("00112233445566778899aabbccddeeff"));

  uvpp::signaling::SnowflakeIds ids(9);
  std::uint64_t previous = 0;
  for (int i = 0; i < 2000; ++i) {
    auto next = ids.Next();
    CHECK_TRUE(static_cast<bool>(next));
    const std::uint64_t value = next->value();
    CHECK_TRUE(value > previous);
    previous = value;
    // 节点号占 10 位（紧挨着 12 位序列）：低 22 位的节点域必须就是 9。
    CHECK_EQ((value >> 12) & 0x3ff, 9ull);
  }
}

#if UVPP_HAS_FILTER_CRYPTO
UVPP_TEST(signaling, hmac_tickets_sign_verify_and_reject) {
  auto signer = uvpp::signaling::HmacTicketSigner::Create("current-key", "previous-key");
  CHECK_TRUE(static_cast<bool>(signer));

  uvpp::signaling::TicketClaims claims;
  claims.p2p_session_id = std::string(16, 's');
  claims.issuer = ClientId::FromUint64(1);
  claims.peer = ClientId::FromUint64(2);
  claims.file_id = "https://cdn.example.com/a.bin";
  claims.block_id = 17;
  claims.expires_unix = 2'000'000'000;
  claims.extra = "scope=read";

  auto ticket = (*signer)->Sign(claims, 1'900'000'000);
  CHECK_TRUE(static_cast<bool>(ticket));

  auto verified = (*signer)->Verify(*ticket, 1'900'000'000);
  CHECK_TRUE(static_cast<bool>(verified));
  CHECK_EQ(verified->p2p_session_id, claims.p2p_session_id);
  CHECK_EQ(verified->issuer.ToString(), claims.issuer.ToString());
  CHECK_EQ(verified->peer.ToString(), claims.peer.ToString());
  CHECK_EQ(verified->file_id, claims.file_id);
  CHECK_EQ(verified->block_id, 17u);
  CHECK_EQ(verified->extra, std::string("scope=read"));

  // 篡改一个字节就验不过。
  std::string tampered = *ticket;
  tampered[0] = tampered[0] == 'A' ? 'B' : 'A';
  auto rejected = (*signer)->Verify(tampered, 1'900'000'000);
  CHECK_TRUE(IsError(rejected, UV_EACCES) || IsError(rejected, UV_EPROTO));

  // 过期。
  auto expired = (*signer)->Verify(*ticket, 2'000'000'001);
  CHECK_TRUE(IsError(expired, UV_EACCES));

  // 换一把钥匙（没有 previous）就验不过。
  auto other = uvpp::signaling::HmacTicketSigner::Create("different-key");
  auto wrong_key = (*other)->Verify(*ticket, 1'900'000'000);
  CHECK_TRUE(IsError(wrong_key, UV_EACCES));

  // 空密钥不给创建：没有「凑合的默认密钥」。
  CHECK_FALSE(static_cast<bool>(uvpp::signaling::HmacTicketSigner::Create("")));
}
#endif  // UVPP_HAS_FILTER_CRYPTO

UVPP_TEST(signaling, memory_stores_behave_like_the_contract) {
  LoopThread thread("uvpp.signaling.stores");
  CHECK_EQ(thread.Start(), 0);

  uvpp::signaling::MemoryClientStore clients;
  uvpp::signaling::MemoryRoutingStore routing;
  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), StoresScenario(&clients, &routing, &status)); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 端到端
// ---------------------------------------------------------------------------

UVPP_TEST(signaling, server_requires_an_auth_verifier) {
  LoopThread thread("uvpp.signaling.noauth");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    uvpp::signaling::ServerDependencies deps;  // 没有 auth
    auto created = Server::Create(thread.loop(), options, deps);
    status = created ? 0 : created.error();
  });
  CHECK_EQ(status.get(), UV_ENOTSUP);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, handshake_heartbeat_and_routing) {
  LoopThread thread("uvpp.signaling.handshake");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));
  CHECK_TRUE(node.port != 0);

  ClientRun run;
  MakeClient(thread, node.port, ClientOptions{}, &run);
  CHECK_TRUE(run.client != nullptr);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);

  CHECK_TRUE(run.hello.client_id.valid());
  CHECK_TRUE(run.hello.session_id.valid());
  CHECK_EQ(run.hello.node, std::string("node-a"));
  CHECK_EQ(run.hello.heartbeat_ms, 200u);
  CHECK_EQ(run.hello.max_message_bytes,
           static_cast<std::uint32_t>(uvpp::signaling::kDefaultMaxMessageBytes));
  CHECK_EQ(run.hello.caps.block_bytes, 8u << 20);
  CHECK_EQ(run.hello.session_id.ToString(), run.client->session_id().ToString());
  CHECK_EQ(run.client->client_id().ToString(), run.hello.client_id.ToString());

  CHECK_EQ(node.server->stats().handshakes, 1ull);
  CHECK_EQ(node.server->session_count(), 1u);
  CHECK_EQ(node.clients->size(), 1u);

  uvpp_test::Cell<int> route{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            RouteScenario(node.routing.get(), run.hello.client_id, run.hello.session_id, &route));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return route.get() != -1; }, 5s));
  CHECK_EQ(route.get(), 0);

  uvpp_test::Cell<int> beat{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), HeartbeatScenario(run.client, &beat)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return beat.get() != -1; }, 5s));
  CHECK_EQ(beat.get(), 0);

  uvpp_test::Cell<int> closed{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CloseScenario(run.client, &closed)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.get() != -1; }, 5s));
  CHECK_EQ(closed.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return node.server->session_count() == 0; }, 5s));
  CHECK_TRUE(node.server->stats().sessions_closed >= 1);

  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, duplicate_request_id_runs_the_side_effect_once) {
  LoopThread thread("uvpp.signaling.dedupe");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));

  ClientRun run;
  MakeClient(thread, node.port, ClientOptions{}, &run);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);

  uvpp_test::Cell<int> result{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), DedupeScenario(run.client, &result)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.get() != -1; }, 10s));
  CHECK_EQ(result.get(), 0);
  CHECK_EQ(node.service->calls, 1ull);
  CHECK_EQ(node.server->stats().duplicates, 1ull);

  CloseClient(thread, run.client);
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, offline_queue_is_replayed_after_reconnect) {
  LoopThread thread("uvpp.signaling.replay");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));

  ClientRun first_run;
  MakeClient(thread, node.port, ClientOptions{}, &first_run);
  UVPP_GO(thread.loop(), ConnectScenario(first_run.client, &first_run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_run.status.get() != -1; }, 10s));
  CHECK_EQ(first_run.status.get(), 0);
  const ClientId client_id = first_run.hello.client_id;

  uvpp_test::Cell<int> closed{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CloseScenario(first_run.client, &closed)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.get() != -1; }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return node.server->session_count() == 0; }, 5s));

  // 离线期间投递三条可靠消息 + 一条实时消息。
  uvpp_test::Cell<int> queued{-1};
  uvpp_test::Cell<int> realtime{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), DeliverScenario(node.server.get(), client_id, &queued, &realtime));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return queued.get() != -1; }, 5s));
  CHECK_EQ(queued.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return realtime.get() != -1; }, 5s));
  CHECK_EQ(realtime.get(), static_cast<int>(Server::Delivery::kNotOnline));
  CHECK_EQ(node.server->stats().offline_queued, 3ull);
  CHECK_EQ(node.server->stats().not_online, 1ull);

  // 同一个 ClientId 重连：三条可靠消息按原 seq 顺序补发。
  ClientOptions options;
  options.client_id = client_id;
  ClientRun second_run;
  MakeClient(thread, node.port, options, &second_run);
  UVPP_GO(thread.loop(), ConnectScenario(second_run.client, &second_run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second_run.status.get() != -1; }, 10s));
  CHECK_EQ(second_run.status.get(), 0);
  CHECK_EQ(second_run.hello.client_id.ToString(), client_id.ToString());

  uvpp_test::Text received;
  uvpp_test::Cell<int> collected{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), CollectScenario(second_run.client, 3, &received, &collected));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return collected.get() != -1; }, 10s));
  CHECK_EQ(collected.get(), 0);
  CHECK_EQ(node.server->stats().offline_replayed, 3ull);

  const std::string bodies = received.str();
  CHECK_TRUE(bodies.find("n0") != std::string::npos);
  CHECK_TRUE(bodies.find("n0") < bodies.find("n1"));
  CHECK_TRUE(bodies.find("n1") < bodies.find("n2"));

  CloseClient(thread, second_run.client);
  CloseClient(thread, first_run.client);
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, migration_hands_the_client_to_another_node) {
  LoopThread thread("uvpp.signaling.migrate");
  CHECK_EQ(thread.Start(), 0);

  // 两个「节点」共享身份与路由：生产里是同一个 Redis / 数据库。
  Node node_a;
  Node node_b;
  node_b.clients = node_a.clients;
  node_b.routing = node_a.routing;
  CHECK_TRUE(StartNode(thread, &node_a, "node-a"));
  CHECK_TRUE(StartNode(thread, &node_b, "node-b"));

  ClientRun run;
  MakeClient(thread, node_a.port, ClientOptions{}, &run);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);
  CHECK_EQ(run.hello.node, std::string("node-a"));

  const std::string target = "127.0.0.1:" + std::to_string(node_b.port);
  uvpp_test::Cell<int> migrated{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            MigrateScenario(node_a.server.get(), run.hello.client_id, target, &migrated));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return migrated.get() != -1; }, 5s));
  CHECK_EQ(migrated.get(), 0);

  uvpp_test::Cell<int> said_bye{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            ExpectByeScenario(run.client, uvpp::signaling::ByeReason::kMigrate, &said_bye));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return said_bye.get() != -1; }, 10s));
  CHECK_EQ(said_bye.get(), 0);
  CHECK_EQ(run.client->migration_target(), target);

  // 用同一个 ClientId 连新节点：node 变了，所以 seq 重新对齐，握手照常成功。
  ClientOptions options;
  options.client_id = run.hello.client_id;
  ClientRun second;
  MakeClient(thread, node_b.port, options, &second);
  UVPP_GO(thread.loop(), ConnectScenario(second.client, &second));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.status.get() != -1; }, 10s));
  CHECK_EQ(second.status.get(), 0);
  CHECK_EQ(second.hello.node, std::string("node-b"));
  CHECK_EQ(second.hello.client_id.ToString(), run.hello.client_id.ToString());
  CHECK_TRUE(second.hello.session_id.ToString() != run.hello.session_id.ToString());

  CloseClient(thread, second.client);
  CloseClient(thread, run.client);
  thread.RunInLoopSync([&]() {
    node_a.server->Close();
    node_b.server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, bad_version_is_rejected_and_the_connection_closes) {
  LoopThread thread("uvpp.signaling.version");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));

  RawProbe probe;
  probe.port = node.port;
  probe.version = 2;
  probe.type = MessageType::kHello;
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> saw_error{-1};
  probe.status = &status;
  probe.saw_error = &saw_error;
  probe.expect_error_then_eof = true;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), RawProbeScenario(probe)); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(saw_error.get(), 1);
  CHECK_EQ(node.server->stats().rejected, 1ull);

  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, oversized_frames_kill_the_connection) {
  LoopThread thread("uvpp.signaling.oversize");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a", 512));

  RawProbe probe;
  probe.port = node.port;
  probe.type = MessageType::kHello;
  probe.body = std::string(1024, 'x');  // 超过 512 的上限
  uvpp_test::Cell<int> status{-1};
  probe.status = &status;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), RawProbeScenario(probe)); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_TRUE(node.server->stats().malformed >= 1);

  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, graceful_shutdown_says_bye_then_stops) {
  LoopThread thread("uvpp.signaling.shutdown");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));

  ClientRun run;
  MakeClient(thread, node.port, ClientOptions{}, &run);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);

  uvpp_test::Cell<int> bye_seen{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            ExpectByeScenario(run.client, uvpp::signaling::ByeReason::kShutdown, &bye_seen));
  });

  uvpp_test::Cell<int> stopped{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), ShutdownScenario(node.server.get(), &stopped)); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bye_seen.get() != -1; }, 10s));
  CHECK_EQ(bye_seen.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stopped.get() != -1; }, 10s));
  CHECK_EQ(stopped.get(), 0);
  CHECK_FALSE(node.server->serving());
  // handler 也要跟着收尾：这一步是异步的，但必须在合理时间内归零。
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return node.server->session_count() == 0; }, 5s));

  CloseClient(thread, run.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling, not_ready_before_hello) {
  LoopThread thread("uvpp.signaling.notready");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-a"));

  RawProbe probe;
  probe.port = node.port;
  probe.type = MessageType::kQuery;
  probe.request_id = 5;
  uvpp_test::Cell<int> status{-1};
  probe.status = &status;
  probe.expect_not_ready_keeps_open = true;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), RawProbeScenario(probe)); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}


Task<void> CapsSendScenario(std::shared_ptr<Client> client, uvpp_test::Cell<int>* out) {
  Envelope frame;
  frame.type = static_cast<MessageType>(0x90);
  frame.body = ExtensionBody("caps");
  frame.request_id = 501;
  frame.flags = uvpp::signaling::flags::kReliable;
  auto sent = client->SendFrame(frame);
  *out = sent ? 0 : sent.error();
  co_return;
}

UVPP_TEST(signaling, capabilities_negotiated_and_exposed) {
  LoopThread thread("uvpp.signaling.caps");
  CHECK_EQ(thread.Start(), 0);

  uvpp::signaling::Caps server_caps;
  server_caps.fec = true;
  server_caps.push = false;
  server_caps.quic = true;
  server_caps.metrics = true;
  server_caps.block_bytes = 8u << 20;

  Node node;
  auto probe = std::make_shared<CapsProbeService>();
  CHECK_TRUE(StartNode(thread, &node, "node-caps",
                       uvpp::signaling::kDefaultMaxMessageBytes, true, server_caps, probe));
  CHECK_TRUE(node.port != 0);

  ClientOptions options;
  options.caps.fec = true;
  options.caps.push = true;   // 服务端没开 push：协商结果必须关闭
  options.caps.quic = true;
  options.caps.metrics = true;
  options.caps.max_p2p = 4;
  ClientRun run;
  MakeClient(thread, node.port, options, &run);
  CHECK_TRUE(run.client != nullptr);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);
  CHECK_TRUE(run.hello.caps.fec);
  CHECK_FALSE(run.hello.caps.push);
  CHECK_TRUE(run.hello.caps.quic);
  CHECK_TRUE(run.hello.caps.metrics);
  CHECK_EQ(run.hello.caps.max_p2p, 4u);
  CHECK_EQ(run.hello.caps.block_bytes, 8u << 20);

  uvpp_test::Cell<int> sent{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CapsSendScenario(run.client, &sent)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return sent.get() != -1; }, 5s));
  CHECK_EQ(sent.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return probe->mask.load() != 0; }, 5s));
  // fec=1, push=0, quic=4, metrics=8, block_bytes=16 -> 29
  CHECK_EQ(probe->mask.load(), 29ull);

  CloseClient(thread, run.client);
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}


Task<void> RekeyScenario(Server* server, std::shared_ptr<Client> client,
                         std::uint32_t request_id, std::string marker,
                         uvpp_test::Cell<int>* out) {
  auto rekeyed = co_await server->Rekey();
  if (!rekeyed) {
    *out = rekeyed.error();
    co_return;
  }
  if (*rekeyed != 1) {
    *out = -2;
    co_return;
  }
  Envelope frame;
  frame.type = static_cast<MessageType>(0x90);
  frame.body = ExtensionBody(marker);
  frame.request_id = request_id;
  frame.flags = uvpp::signaling::flags::kReliable;
  auto sent = client->SendFrame(frame);
  if (!sent) {
    *out = sent.error();
    co_return;
  }
  Deadline deadline(Loop::Current(), 5s);
  auto reply = co_await client->Receive(deadline.Token());
  if (!reply) {
    *out = reply.error();
    co_return;
  }
  if (reply->request_id != request_id || !reply->response()) {
    *out = -3;
    co_return;
  }
  if (ExtensionText(reply->body) != marker) {
    *out = -4;
    co_return;
  }
  *out = 0;
  co_return;
}

UVPP_TEST(signaling, encrypted_frames_and_rekey_round_trip) {
#if !UVPP_HAS_FILTER_CRYPTO
  // 加密帧与密钥协商依赖 libcrypto；crypto-off 构建下这两个用例不适用，
  // 直接返回而不是失败，避免把"没开加密"误报成代码缺陷。
  return;
#endif
  LoopThread thread("uvpp.signaling.rekey");
  CHECK_EQ(thread.Start(), 0);

  const std::string key(32, 'k');
  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-rekey", uvpp::signaling::kDefaultMaxMessageBytes,
                       true, uvpp::signaling::Caps{}, nullptr, key));

  ClientOptions options;
  options.cipher_key = key;
  ClientRun run;
  MakeClient(thread, node.port, options, &run);
  CHECK_TRUE(run.client != nullptr);
  UVPP_GO(thread.loop(), ConnectScenario(run.client, &run));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 10s));
  CHECK_EQ(run.status.get(), 0);
  CHECK_EQ(run.client->key_id(), 0u);

  uvpp_test::Cell<int> result{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RekeyScenario(node.server.get(), run.client, 601, "after-rekey", &result));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.get() != -1; }, 10s));
  CHECK_EQ(result.get(), 0);
  CHECK_EQ(run.client->key_id(), 1u);

  // A second rotation keeps both directions in sync.
  uvpp_test::Cell<int> second{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RekeyScenario(node.server.get(), run.client, 602, "after-rekey-2", &second));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.get() != -1; }, 10s));
  CHECK_EQ(second.get(), 0);
  CHECK_EQ(run.client->key_id(), 2u);

  CloseClient(thread, run.client);
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

Task<void> ConnectWithDeadlineScenario(std::shared_ptr<Client> client, ClientRun* run,
                                      std::chrono::milliseconds budget) {
  Deadline deadline(Loop::Current(), budget);
  auto hello = co_await client->Connect(deadline.Token());
  if (!hello) {
    run->status = hello.error();
    co_return;
  }
  run->hello = *hello;
  run->status = 0;
  co_return;
}

UVPP_TEST(signaling, cipher_key_mismatch_rejects_connection) {
#if !UVPP_HAS_FILTER_CRYPTO
  // 加密帧与密钥协商依赖 libcrypto；crypto-off 构建下这两个用例不适用，
  // 直接返回而不是失败，避免把"没开加密"误报成代码缺陷。
  return;
#endif
  LoopThread thread("uvpp.signaling.cipher-mismatch");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, "node-cipher", uvpp::signaling::kDefaultMaxMessageBytes,
                       true, uvpp::signaling::Caps{}, nullptr, std::string(32, 'a')));

  ClientOptions plain;  // 明文客户端连加密服务端：握手应答无法解开，必须失败
  ClientRun run;
  MakeClient(thread, node.port, plain, &run);
  CHECK_TRUE(run.client != nullptr);
  UVPP_GO(thread.loop(), ConnectWithDeadlineScenario(run.client, &run, 800ms));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run.status.get() != -1; }, 5s));
  CHECK_TRUE(run.status.get() < 0);

  CloseClient(thread, run.client);
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}
