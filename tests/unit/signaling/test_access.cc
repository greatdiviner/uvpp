// v5.96.0: Access connection plane (PLAN-SIGNALING §14 L2).
//
// 覆盖：
//   1. SendQueue 的 1000 条 / 2 MiB 高水位与硬水位、丢最旧可丢弃帧、关键帧保留、
//      慢消费迟滞与精确字节/条数账本；
//   2. LocalConnectionTable 生命周期：AcceptStream 加入、BindIdentity、按 peer 查、
//      连接断开后移除；
//   3. 心跳：HeartbeatRequest 应答、最近活跃刷新、超时关闭连接并计数；
//   4. 连接级限流：令牌桶超限回 Error{RATE_LIMITED, retry_after_ms}；
//   5. 协议版本不兼容：回 Error{PROTOCOL_VERSION_UNSUPPORTED} 后关连接；
//   6. 三监听同 Loop 共存：TLS/TCP + WSS + QUIC（服务端后端未选型前用 MockStream
//      作为 Accepted QUIC stream 入口，验证同表/同统计/同 Loop）。

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"
#include "test_tls_certificate.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::signaling::AccessConnection;
using uvpp::signaling::AccessOptions;
using uvpp::signaling::AccessPacketHandler;
using uvpp::signaling::AccessServer;
using uvpp::signaling::AccessStats;
using uvpp::signaling::LocalConnectionTable;
using uvpp::signaling::SendQueue;
using uvpp::signaling::SendQueueDisposition;
using uvpp::signaling::SendQueueLimits;
using namespace uvpp::signaling::wire;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.signal.access") {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  bool RunInLoopSync(const std::function<void()>& fn) { return thread_.RunInLoopSync(fn); }
  void Stop() {
    thread_.Stop();
    thread_.Join();
  }

 private:
  LoopThread thread_;
};

Packet MakePacket(PacketType type, const std::string& request_id,
                           std::string payload = {}, std::uint64_t packet_id = 1) {
  Packet packet;
  packet.header.version = kProtocolVersion;
  packet.header.type = type;
  packet.header.packet_id = packet_id;
  packet.header.request_id = request_id;
  packet.header.payload_encoding = kPayloadProtobuf;
  packet.payload = std::move(payload);
  return packet;
}

Packet MakeHeartbeatRequest(const std::string& request_id, std::uint64_t packet_id = 1,
                                     std::uint64_t session_id = 0) {
  HeartbeatRequest request;
  request.client_time_ms = 1234;
  auto payload = EncodeHeartbeatRequest(request);
  Packet packet = MakePacket(PacketType::kHeartbeatRequest, request_id,
                                      payload ? *payload : std::string(), packet_id);
  packet.header.session_id = session_id;
  return packet;
}

Task<Result<Packet>> ReadPacket(std::shared_ptr<Stream> stream, FrameDecoder* decoder) {
  for (;;) {
    auto next = decoder->Next();
    if (!next) co_return Error(next.error());
    if (next->has_value()) {
      auto packet = DecodePacket(**next);
      if (!packet) co_return Error(packet.error());
      co_return *packet;
    }
    auto chunk = co_await stream->Read();
    if (!chunk) co_return Error(chunk.error());
    auto appended = decoder->Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) co_return Error(appended.error());
  }
}

Task<void> WritePackets(const std::shared_ptr<Stream>& stream, TransportType transport,
                        const std::vector<Packet>& packets) {
  std::string bytes;
  for (const auto& packet : packets) {
    auto encoded = EncodeFramedPacket(transport, packet);
    if (!encoded) co_return;
    bytes += *encoded;
  }
  (void)co_await stream->Write(bytes);
  co_return;
}

// ---------------------------------------------------------------------------
// 1. SendQueue
// ---------------------------------------------------------------------------

UVPP_TEST(access, send_queue_backpressure_drops_oldest_and_keeps_critical) {
  SendQueueLimits defaults;
  CHECK_EQ(defaults.high_water_count, std::size_t{1000});
  CHECK_EQ(defaults.high_water_bytes, std::size_t{2u * 1024u * 1024u});
  CHECK_EQ(defaults.hard_water_count, std::size_t{2000});
  CHECK_EQ(defaults.hard_water_bytes, std::size_t{4u * 1024u * 1024u});

  SendQueueLimits limits;
  limits.high_water_count = 2;
  limits.high_water_bytes = 10;
  limits.hard_water_count = 4;
  limits.hard_water_bytes = 20;
  SendQueue queue(limits);

  // 两条可丢弃帧正好占满高水位。
  auto r1 = queue.Push("aaaa", /*droppable=*/true);
  CHECK_TRUE(r1.accepted());
  CHECK_EQ(static_cast<int>(r1.disposition), static_cast<int>(SendQueueDisposition::kAccepted));
  CHECK_EQ(r1.dropped_oldest, std::size_t{0});
  CHECK_TRUE(!r1.slow_consumer);

  auto r2 = queue.Push("bbbb", true);
  CHECK_TRUE(r2.accepted());
  CHECK_EQ(queue.size(), std::size_t{2});
  CHECK_EQ(queue.bytes(), std::size_t{8});
  CHECK_TRUE(!queue.slow_consumer());

  // 再入关键帧：丢最旧可丢弃帧（aaaa），关键帧入队并进入慢消费。
  auto r3 = queue.Push("cccc", /*droppable=*/false);
  CHECK_EQ(static_cast<int>(r3.disposition),
           static_cast<int>(SendQueueDisposition::kAcceptedWithDrop));
  CHECK_EQ(r3.dropped_oldest, std::size_t{1});
  CHECK_TRUE(r3.slow_consumer);
  CHECK_TRUE(r3.entered_slow_consumer);
  CHECK_EQ(queue.size(), std::size_t{2});
  CHECK_EQ(queue.bytes(), std::size_t{8});

  // 队列里只剩 bbbb 可丢弃；再来关键帧把它挤掉。
  auto r4 = queue.Push("dddd", false);
  CHECK_EQ(r4.dropped_oldest, std::size_t{1});
  CHECK_TRUE(!r4.entered_slow_consumer);  // 已经是慢消费态，不重复计事件
  CHECK_TRUE(queue.slow_consumer());

  // 现在队列全是关键帧：允许超过高水位，直到硬水位（4 条 / 20 字节）。
  auto r5 = queue.Push("eeee", false);
  CHECK_TRUE(r5.accepted());
  CHECK_EQ(queue.size(), std::size_t{3});
  CHECK_EQ(queue.bytes(), std::size_t{12});
  auto r6 = queue.Push("ffff", false);
  CHECK_TRUE(r6.accepted());
  CHECK_EQ(queue.size(), std::size_t{4});
  CHECK_EQ(queue.bytes(), std::size_t{16});

  // 超过硬条数 → 拒绝关键帧。
  auto r7 = queue.Push("gggg", false);
  CHECK_EQ(static_cast<int>(r7.disposition), static_cast<int>(SendQueueDisposition::kRejected));
  CHECK_TRUE(!r7.accepted());

  // 全是关键帧时，可丢弃新帧直接丢弃自己，不动关键帧。
  auto r8 = queue.Push("hh", true);
  CHECK_EQ(static_cast<int>(r8.disposition), static_cast<int>(SendQueueDisposition::kDroppedNew));
  CHECK_TRUE(!r8.accepted());
  CHECK_EQ(queue.size(), std::size_t{4});

  auto stats = queue.stats();
  CHECK_EQ(stats.accepted, std::uint64_t{6});
  CHECK_EQ(stats.dropped_oldest, std::uint64_t{2});
  CHECK_EQ(stats.dropped_new, std::uint64_t{1});
  CHECK_EQ(stats.rejected, std::uint64_t{1});
  CHECK_EQ(stats.count, std::size_t{4});
  CHECK_EQ(stats.bytes, std::size_t{16});
  CHECK_TRUE(stats.over_high_water);
  CHECK_TRUE(stats.slow_consumer);

  // FIFO 顺序保留：bbbb 被挤掉，剩 cccc/dddd/eeee/ffff。
  std::string frame;
  CHECK_TRUE(queue.Pop(&frame));
  CHECK_EQ(frame, std::string("cccc"));
  CHECK_TRUE(queue.Pop(&frame));
  CHECK_EQ(frame, std::string("dddd"));
  CHECK_TRUE(queue.Pop(&frame));
  CHECK_EQ(frame, std::string("eeee"));
  CHECK_TRUE(queue.Pop(&frame));
  CHECK_EQ(frame, std::string("ffff"));
  CHECK_TRUE(!queue.Pop(&frame));

  // 回落到高水位一半以下后慢消费标志清除。
  CHECK_TRUE(queue.empty());
  CHECK_TRUE(!queue.slow_consumer());
  CHECK_TRUE(!queue.stats().over_high_water);
}

UVPP_TEST(access, send_queue_byte_hard_water_rejects_oversized_critical_frame) {
  SendQueueLimits limits;
  limits.high_water_count = 10;
  limits.high_water_bytes = 8;
  limits.hard_water_count = 10;
  limits.hard_water_bytes = 16;
  SendQueue queue(limits);

  // 单帧超过硬字节上限：即使关键帧也拒绝。
  auto oversized = queue.Push("0123456789abcdefg", false);
  CHECK_EQ(static_cast<int>(oversized.disposition),
           static_cast<int>(SendQueueDisposition::kRejected));
  CHECK_TRUE(queue.empty());
}

// ---------------------------------------------------------------------------
// 2. 连接表生命周期 + 身份绑定
// ---------------------------------------------------------------------------

struct LifecycleState {
  uvpp_test::Cell<std::uint64_t> handler_conn_id{0};
  uvpp_test::Cell<int> handler_calls{0};
  uvpp_test::Cell<int> client_status{-1};
  uvpp_test::Cell<int> client_done{0};
  uvpp_test::Text reply_request_id;
};

Task<void> LifecycleClient(std::shared_ptr<MockStream> client, LifecycleState* state) {
  HandshakeRequest request;
  request.client_version = 7;
  auto payload = EncodeHandshakeRequest(request);
  if (!payload) {
    state->client_status = payload.error();
    state->client_done = 1;
    co_return;
  }
  std::vector<Packet> request_packets = {
      MakePacket(PacketType::kHandshakeRequest, "hs-1", *payload)};
  co_await WritePackets(client, TransportType::kTlsTcp, request_packets);
  FrameDecoder decoder(TransportType::kTlsTcp);
  auto reply = co_await ReadPacket(client, &decoder);
  if (!reply) {
    state->client_status = reply.error();
  } else {
    state->client_status = reply->header.type == PacketType::kHandshakeResponse ? 0 : UV_EPROTO;
    state->reply_request_id.assign(reply->header.request_id.data(),
                                   reply->header.request_id.size());
  }
  // 保持连接打开，交由用例在同一连接上核对身份绑定后再由测试端关闭。
  state->client_done = 1;
  co_return;
}

UVPP_TEST(access, local_connection_table_lifecycle_and_identity) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  auto state = std::make_shared<LifecycleState>();
  AccessOptions options;
  options.heartbeat_timeout = 5s;
  options.heartbeat_check_interval = 20ms;

  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto handler = [state](std::shared_ptr<AccessConnection> conn,
                           Packet packet) -> Task<void> {
      state->handler_calls = state->handler_calls.get() + 1;
      state->handler_conn_id = conn->id();
      conn->BindIdentity("peer-1", 42);

      HandshakeResponse response;
      response.server_version = 1;
      response.heartbeat_interval_sec = 15;
      response.heartbeat_timeout_sec = 45;
      response.max_frame_bytes = static_cast<std::uint32_t>(kMaxFrameBytes);
      auto payload = EncodeHandshakeResponse(response);
      if (!payload) co_return;
      Packet reply;
      reply.header.version = kProtocolVersion;
      reply.header.type = PacketType::kHandshakeResponse;
      reply.header.packet_id = 1;
      reply.header.request_id = packet.header.request_id;
      reply.header.payload_encoding = kPayloadProtobuf;
      reply.payload = *payload;
      (void)conn->SendPacket(reply, false);
      co_return;
    };
    auto created = AccessServer::Create(thread.loop(), options, std::move(handler));
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kTlsTcp,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));

  std::uint64_t connection_id = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connection_count(), std::size_t{1});
    CHECK_EQ(server->connections().size(), std::size_t{1});
    const auto snapshot = server->connections().Snapshot();
    CHECK_TRUE(snapshot.size() == 1);
    if (!snapshot.empty()) {
      connection_id = snapshot[0]->id();
      CHECK_TRUE(connection_id != 0);
      CHECK_EQ(static_cast<int>(snapshot[0]->transport()),
               static_cast<int>(TransportType::kTlsTcp));
      CHECK_TRUE(snapshot[0]->open());
      CHECK_TRUE(server->connections().Find(connection_id) == snapshot[0]);
      CHECK_EQ(server->connections().count(TransportType::kTlsTcp), std::size_t{1});
      CHECK_EQ(server->connections().count(TransportType::kWss), std::size_t{0});
    }
  }));

  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), LifecycleClient(pair.client, state.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->client_done == 1; }));
  CHECK_EQ(state->client_status.get(), 0);
  CHECK_EQ(state->reply_request_id, std::string("hs-1"));
  CHECK_EQ(state->handler_calls.get(), 1);
  CHECK_EQ(state->handler_conn_id.get(), connection_id);

  // 注册后可按 peer 查到同一条连接，身份字段绑定正确且连接仍活跃。
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto conn = server->connections().Find(connection_id);
    CHECK_TRUE(conn != nullptr);
    if (conn) {
      CHECK_EQ(conn->peer_id(), std::string("peer-1"));
      CHECK_EQ(conn->session_id(), std::uint64_t{42});
      CHECK_TRUE(server->connections().FindByPeer("peer-1") == conn);
      CHECK_TRUE(server->connections().FindByPeer("peer-2") == nullptr);
      CHECK_EQ(server->connections().Find(connection_id + 1), nullptr);
    }
  }));

  // 对端断开：连接从表里移除，统计归位。
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<MockStream> client) -> Task<void> {
      (void)co_await client->Shutdown();
      client->Close();
      co_return;
    }(pair.client));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const AccessStats stats = server->stats();
    return stats.active == 0 && stats.closed == 1;
  }));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connection_count(), std::size_t{0});
    CHECK_EQ(server->connections().size(), std::size_t{0});
    CHECK_TRUE(server->connections().Find(connection_id) == nullptr);
    CHECK_TRUE(server->connections().FindByPeer("peer-1") == nullptr);
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().frames_out == 1; }));
  const AccessStats stats = server->stats();
  CHECK_EQ(stats.accepted, std::uint64_t{1});
  CHECK_EQ(stats.tls_tcp_accepted, std::uint64_t{1});
  CHECK_EQ(stats.frames_in, std::uint64_t{1});
  CHECK_EQ(stats.frames_out, std::uint64_t{1});
  CHECK_EQ(stats.protocol_errors, std::uint64_t{0});

  thread.Stop();
}

// ---------------------------------------------------------------------------
// 3. 心跳应答 / 超时 / 限流 / 版本错误
// ---------------------------------------------------------------------------

UVPP_TEST(access, connection_lifecycle_emits_debug_log) {
  // 连接生命周期必须留痕：建立一条、关闭一条，字段是 connection.id / transport / 连接数。
  // 级别是 kDebug（每连接一次，生产开 Info 时不占空间），所以这里显式把捕获级别降到 Debug。
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  AccessOptions options;
  options.heartbeat_interval = 2000ms;
  options.heartbeat_timeout = 10s;
  options.heartbeat_check_interval = 20ms;

  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  uvpp_test::LogCapture logs(uvpp::log::Level::kDebug);
  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kTlsTcp,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return logs.CountTag("signaling.conn") >= 1; }));

  auto accepted = logs.FirstTag("signaling.conn");
  CHECK_TRUE(accepted.has_value());
  if (accepted) {
    CHECK_EQ(accepted->message, "connection accepted");
    bool transport_ok = false;
    for (const auto& field : accepted->fields) {
      if (field.key == "network.transport") transport_ok = (field.text == "tls_tcp");
    }
    CHECK_TRUE(transport_ok);
  }

  // 两端都关：只关客户端时服务端的读循环未必马上收尾，断言会不稳定。
  thread.RunInLoopSync([&]() {
    pair.client->Close();
    pair.server->Close();
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 0; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return logs.CountTag("signaling.conn") >= 2; }));
  bool closed_seen = false;
  for (const auto& record : logs.Snapshot()) {
    if (record.tag == "signaling.conn" && record.message == "connection closed") closed_seen = true;
  }
  CHECK_TRUE(closed_seen);
}

UVPP_TEST(access, heartbeat_request_gets_response_and_rate_limit_returns_retry_after) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  AccessOptions options;
  options.heartbeat_interval = 2000ms;
  options.heartbeat_timeout = 10s;
  options.heartbeat_check_interval = 20ms;
  options.rate_limit.rate_per_second = 2.0;
  options.rate_limit.burst = 2.0;

  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kTlsTcp,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));

  // 三帧一次写入（TCP 粘包）：前两帧得到 HeartbeatResponse，第三帧被限流回 Error。
  std::vector<Packet> requests = {
      MakeHeartbeatRequest("hb-1", 1),
      MakeHeartbeatRequest("hb-2", 2),
      MakeHeartbeatRequest("hb-3", 3),
  };
  thread.RunInLoopSync(
      [&]() { UVPP_GO(thread.loop(), WritePackets(pair.client, TransportType::kTlsTcp, requests)); });

  uvpp_test::Cell<int> read_status{-1};
  uvpp_test::Cell<int> read_done{0};
  std::shared_ptr<MockStream> read_client = pair.client;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<MockStream> client, uvpp_test::Cell<int>* status,
                              uvpp_test::Cell<int>* done) -> Task<void> {
      FrameDecoder decoder(TransportType::kTlsTcp);
      auto p1 = co_await ReadPacket(client, &decoder);
      if (!p1) {
        *status = p1.error();
        *done = 1;
        co_return;
      }
      auto p2 = co_await ReadPacket(client, &decoder);
      if (!p2) {
        *status = p2.error();
        *done = 1;
        co_return;
      }
      auto p3 = co_await ReadPacket(client, &decoder);
      if (!p3) {
        *status = p3.error();
        *done = 1;
        co_return;
      }
      *status = 0;
      *done =
          (p1->header.type == PacketType::kHeartbeatResponse && p1->header.request_id == "hb-1" &&
                   p2->header.type == PacketType::kHeartbeatResponse &&
                   p2->header.request_id == "hb-2" &&
                   p3->header.type == PacketType::kError && p3->header.request_id == "hb-3"
               ? 1
               : -1);
      co_return;
    }(read_client, &read_status, &read_done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_done == 1; }));
  CHECK_EQ(read_status.get(), 0);
  CHECK_EQ(read_done.get(), 1);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto conn = server->connections().Find(1);
    CHECK_TRUE(conn != nullptr);
    if (conn) {
      CHECK_EQ(conn->send_queue_depth(), std::size_t{0});
      auto stats = conn->send_queue_stats();
      CHECK_EQ(stats.dropped_oldest, std::uint64_t{0});
    }
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().frames_out == 3; }));
  const AccessStats stats = server->stats();
  CHECK_EQ(stats.frames_in, std::uint64_t{3});
  CHECK_EQ(stats.heartbeats_in, std::uint64_t{2});
  CHECK_EQ(stats.heartbeats_out, std::uint64_t{2});
  CHECK_EQ(stats.rate_limited, std::uint64_t{1});
  CHECK_EQ(stats.frames_out, std::uint64_t{3});

  thread.RunInLoopSync([&]() { server->Close(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 0; }));
  thread.Stop();
}

UVPP_TEST(access, heartbeat_timeout_closes_idle_connection) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  AccessOptions options;
  options.heartbeat_interval = 20ms;
  options.heartbeat_timeout = 80ms;
  options.heartbeat_check_interval = 10ms;

  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kQuic,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));
  // 一条心跳都不发，等待超时主动关闭（客户端对端看到 EOF）。
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const AccessStats stats = server->stats();
    return stats.active == 0 && stats.closed == 1 && stats.heartbeat_timeouts == 1;
  }));
  CHECK_EQ(server->stats().quic_accepted, std::uint64_t{1});
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connection_count(), std::size_t{0});
    CHECK_EQ(server->connections().size(), std::size_t{0});
    CHECK_TRUE(!pair.server->IsOpen());
  }));

  thread.Stop();
}

UVPP_TEST(access, heartbeat_request_refreshes_activity_past_timeout) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  AccessOptions options;
  options.heartbeat_interval = 1000ms;
  options.heartbeat_timeout = 120ms;
  options.heartbeat_check_interval = 10ms;
  options.rate_limit.rate_per_second = 0.0;  // 关限流，专注心跳续约

  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kTlsTcp,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));

  // 每 40ms 发一次心跳，累计超过 120ms 超时线仍应保持在线。
  for (int i = 0; i < 5; ++i) {
    uvpp_test::Cell<int> reply_ok{0};
    thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), [](std::shared_ptr<MockStream> client, std::string request_id,
                                uvpp_test::Cell<int>* ok) -> Task<void> {
        auto encoded = EncodeFramedPacket(TransportType::kTlsTcp,
                                          MakeHeartbeatRequest(std::move(request_id)));
        if (!encoded) co_return;
        auto wrote = co_await client->Write(*encoded);
        if (!wrote) co_return;
        FrameDecoder decoder(TransportType::kTlsTcp);
        auto reply = co_await ReadPacket(client, &decoder);
        if (reply && reply->header.type == PacketType::kHeartbeatResponse) *ok = 1;
        co_return;
      }(pair.client, "hb-" + std::to_string(i), &reply_ok));
    });
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return reply_ok == 1; }));
    std::this_thread::sleep_for(40ms);
  }
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().heartbeat_timeouts == 0; }));
  CHECK_EQ(server->stats().active, std::uint64_t{1});
  CHECK_EQ(server->stats().heartbeats_in, std::uint64_t{5});
  std::this_thread::sleep_for(200ms);
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const AccessStats stats = server->stats();
    return stats.active == 0 && stats.heartbeat_timeouts == 1;
  }));

  thread.RunInLoopSync([&]() { server->Close(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 0; }));
  thread.Stop();
}

UVPP_TEST(access, unsupported_packet_version_gets_error_and_closes) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  AccessOptions options;
  options.heartbeat_timeout = 10s;
  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kTlsTcp,
                                                                        pair.server)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));

  Packet bad = MakePacket(PacketType::kHandshakeRequest, "v2");
  bad.header.version = 2;
  thread.RunInLoopSync(
      [&]() { UVPP_GO(thread.loop(), WritePackets(pair.client, TransportType::kTlsTcp, {bad})); });

  uvpp_test::Cell<int> result_code{-1};
  uvpp_test::Cell<int> done{0};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<MockStream> client, uvpp_test::Cell<int>* code,
                              uvpp_test::Cell<int>* flag) -> Task<void> {
      FrameDecoder decoder(TransportType::kTlsTcp);
      auto reply = co_await ReadPacket(client, &decoder);
      if (!reply) {
        *code = reply.error();
      } else if (reply->header.type == PacketType::kError) {
        auto error = DecodeError(reply->payload);
        *code = error ? (error->code == static_cast<std::uint32_t>(ErrorCode::kProtocolVersionUnsupported)
                             ? 0
                             : static_cast<int>(error->code))
                      : error.error();
      } else {
        *code = UV_EPROTO;
      }
      *flag = 1;
      co_return;
    }(pair.client, &result_code, &done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done == 1; }));
  CHECK_EQ(result_code.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 0; }));
  CHECK_EQ(server->stats().version_errors, std::uint64_t{1});
  CHECK_EQ(server->stats().closed, std::uint64_t{1});
  thread.Stop();
}

#if UVPP_HAS_HTTP && \
    UVPP_HAS_TRANSPORT_ADAPTERS

// ---------------------------------------------------------------------------
// 4. 三监听同 Loop 共存（TLS/TCP + WSS + QUIC accepted stream）
// ---------------------------------------------------------------------------

struct WssOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text request_id;
  std::shared_ptr<uvpp::ws::Connection> connection;
};

Task<void> WssClient(unsigned short port, WssOutcome* out) {
  int error = 0;
  auto tcp = uvpp::Tcp::Create(uvpp::Loop::Current(), &error);
  if (!tcp) {
    out->status = error != 0 ? error : UV_EINVAL;
    out->done = 1;
    co_return;
  }
  auto tcp_stream = uvpp::TcpStream::Create(tcp);
  auto connected = co_await uvpp::ConnectTo(tcp.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    tcp_stream->Close();
    out->status = connected.error();
    out->done = 1;
    co_return;
  }
  std::shared_ptr<Stream> base = tcp_stream;
  uvpp::ws::HandshakeOptions handshake;
  handshake.host = "127.0.0.1:" + std::to_string(port);
  handshake.target = "/ws";
  handshake.subprotocol = "uvpp-signal";
  handshake.require_subprotocol = true;
  auto upgraded = co_await uvpp::ws::Dial(base, handshake, {});
  if (!upgraded) {
    base->Close();
    out->status = upgraded.error();
    out->done = 1;
    co_return;
  }
  auto connection = *upgraded;
  auto encoded = EncodeFramedPacket(TransportType::kWss, MakeHeartbeatRequest("wss-hb"));
  if (!encoded) {
    connection->stream()->Close();
    out->status = encoded.error();
    out->done = 1;
    co_return;
  }
  auto wrote = co_await connection->WriteMessage(uvpp::ws::Opcode::kBinary, *encoded);
  if (!wrote) {
    connection->stream()->Close();
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  auto message = co_await connection->ReadMessage();
  if (!message) {
    connection->stream()->Close();
    out->status = message.error();
    out->done = 1;
    co_return;
  }
  auto packet = DecodeWssFrame(message->payload);
  if (!packet) {
    connection->stream()->Close();
    out->status = packet.error();
    out->done = 1;
    co_return;
  }
  out->request_id.assign(packet->header.request_id.data(), packet->header.request_id.size());
  out->status = (message->opcode == uvpp::ws::Opcode::kBinary &&
                         packet->header.type == PacketType::kHeartbeatResponse &&
                         packet->header.request_id == "wss-hb"
                     ? 0
                     : UV_EPROTO);
  out->connection = connection;
  out->done = 1;
  co_return;
}

struct QuicMockOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  std::shared_ptr<MockStream> client;
};

Task<void> QuicMockClient(std::shared_ptr<MockStream> client, QuicMockOutcome* out) {
  auto encoded = EncodeFramedPacket(TransportType::kQuic, MakeHeartbeatRequest("quic-hb"));
  if (!encoded) {
    out->status = encoded.error();
    out->done = 1;
    co_return;
  }
  auto wrote = co_await client->Write(*encoded);
  if (!wrote) {
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  FrameDecoder decoder(TransportType::kQuic);
  auto packet = co_await ReadPacket(client, &decoder);
  if (!packet) {
    out->status = packet.error();
  } else {
    out->status = (packet->header.type == PacketType::kHeartbeatResponse &&
                           packet->header.request_id == "quic-hb"
                       ? 0
                       : UV_EPROTO);
  }
  out->client = client;
  out->done = 1;
  co_return;
}

struct TlsOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text request_id;
  std::shared_ptr<Stream> stream;
};

#if UVPP_HAS_TLS
Task<void> TlsClient(unsigned short port, TlsOutcome* out) {
  int error = 0;
  auto tcp = uvpp::Tcp::Create(uvpp::Loop::Current(), &error);
  if (!tcp) {
    out->status = error != 0 ? error : UV_EINVAL;
    out->done = 1;
    co_return;
  }
  auto tcp_stream = uvpp::TcpStream::Create(tcp);
  auto connected = co_await uvpp::ConnectTo(tcp.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    tcp_stream->Close();
    out->status = connected.error();
    out->done = 1;
    co_return;
  }
  auto context = uvpp_test::ClientTlsContext(true, "localhost");
  if (!context) {
    tcp_stream->Close();
    out->status = UV_EINVAL;
    out->done = 1;
    co_return;
  }
  auto tls = uvpp::TlsStream::Create(tcp_stream, context, &error);
  if (!tls) {
    tcp_stream->Close();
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
  std::shared_ptr<Stream> stream = tls;
  auto encoded = EncodeFramedPacket(TransportType::kTlsTcp, MakeHeartbeatRequest("tls-hb"));
  if (!encoded) {
    stream->Close();
    out->status = encoded.error();
    out->done = 1;
    co_return;
  }
  auto wrote = co_await stream->Write(*encoded);
  if (!wrote) {
    stream->Close();
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  FrameDecoder decoder(TransportType::kTlsTcp);
  auto packet = co_await ReadPacket(stream, &decoder);
  if (!packet) {
    out->status = packet.error();
  } else {
    out->status = (packet->header.type == PacketType::kHeartbeatResponse &&
                           packet->header.request_id == "tls-hb"
                       ? 0
                       : UV_EPROTO);
    out->request_id.assign(packet->header.request_id.data(), packet->header.request_id.size());
  }
  out->stream = stream;
  out->done = 1;
  co_return;
}
#endif

UVPP_TEST(access, three_transports_coexist_on_one_loop) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  AccessOptions options;
  options.heartbeat_interval = 5000ms;
  options.heartbeat_timeout = 10s;
  options.heartbeat_check_interval = 50ms;
  options.rate_limit.rate_per_second = 0.0;
  options.wss_bind = Endpoint::LoopbackIpv4(0);
  options.wss_path = "/ws";
  options.wss_subprotocol = "uvpp-signal";
#if UVPP_HAS_TLS
  constexpr bool kHasTlsOn = true;
  options.tls_tcp_bind = Endpoint::LoopbackIpv4(0);
  options.tls = uvpp_test::ServerTlsContext();
  CHECK_TRUE(options.tls != nullptr);
#else
  constexpr bool kHasTlsOn = false;
#endif
  std::shared_ptr<AccessServer> server;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = AccessServer::Create(thread.loop(), options, {});
    if (created) server = *created;
  }));
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->Serve()); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->serving(); }));

  // WSS 监听存在并可用；TLS 端口在 TLS 构型下非 0。
  CHECK_TRUE(server->wss_endpoint().port() != 0);
  const unsigned short wss_port = server->wss_endpoint().port();
#if UVPP_HAS_TLS
  CHECK_TRUE(server->tls_tcp_endpoint().port() != 0);
  const unsigned short tls_port = server->tls_tcp_endpoint().port();
#else
  const unsigned short tls_port = 0;
#endif

  // QUIC 服务端后端选型前：用一对 MockStream 走 AcceptStream(kQuic) 验证同一
  // 连接表、同一 loop、同一统计下三种传输共存。
  auto quic_pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), server->AcceptStream(TransportType::kQuic, quic_pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->stats().active == 1; }));

  WssOutcome wss_out;
  QuicMockOutcome quic_out;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), WssClient(wss_port, &wss_out)); });
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), QuicMockClient(quic_pair.client, &quic_out));
  });
#if UVPP_HAS_TLS
  TlsOutcome tls_out;
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), TlsClient(tls_port, &tls_out)); });
#endif

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return wss_out.done == 1 && quic_out.done == 1
#if UVPP_HAS_TLS
           && tls_out.done == 1
#endif
        ;
  }));
  CHECK_EQ(wss_out.status.get(), 0);
  CHECK_EQ(wss_out.request_id, std::string("wss-hb"));
  CHECK_EQ(quic_out.status.get(), 0);
#if UVPP_HAS_TLS
  CHECK_EQ(tls_out.status.get(), 0);
  CHECK_EQ(tls_out.request_id, std::string("tls-hb"));
#endif

  // 三（或两）种传输都在同一张连接表、同一个 Loop 上，并各自计数。
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const AccessStats stats = server->stats();
    return stats.active == (kHasTlsOn ? 3u : 2u) &&
           stats.quic_accepted == 1 && stats.wss_accepted == 1
#if UVPP_HAS_TLS
           && stats.tls_tcp_accepted == 1
#endif
        ;
  }));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connection_count(), kHasTlsOn ? std::size_t{3} : std::size_t{2});
    CHECK_EQ(server->connections().count(TransportType::kWss), std::size_t{1});
    CHECK_EQ(server->connections().count(TransportType::kQuic), std::size_t{1});
#if UVPP_HAS_TLS
    CHECK_EQ(server->connections().count(TransportType::kTlsTcp), std::size_t{1});
#endif
  }));

  // 主动关闭三条客户端连接。
  thread.RunInLoopSync([&]() {
#if UVPP_HAS_TLS
    if (tls_out.stream) tls_out.stream->Close();
#endif
    if (wss_out.connection) wss_out.connection->stream()->Close();
    if (quic_out.client) {
      UVPP_GO(thread.loop(), [](std::shared_ptr<MockStream> client) -> Task<void> {
        (void)co_await client->Shutdown();
        client->Close();
        co_return;
      }(quic_out.client));
    }
  });

  // 所有连接关闭后表清空，统计归位。
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const AccessStats stats = server->stats();
    return stats.active == 0 && stats.closed == (kHasTlsOn ? 3u : 2u);
  }));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connections().size(), std::size_t{0});
  }));

  uvpp_test::Cell<int> shutdown_done{0};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<AccessServer> s,
                              uvpp_test::Cell<int>* done) -> Task<void> {
      auto report = co_await s->Shutdown(1s);
      *done = report && report->graceful() ? 1 : -1;
      co_return;
    }(server, &shutdown_done));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return shutdown_done == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return !server->serving(); }));

  thread.RunInLoopSync([&]() { server->Close(); });
  server.reset();
  thread.Stop();
}

#endif  // UVPP_HAS_HTTP && UVPP_HAS_TRANSPORT_ADAPTERS

}  // namespace
