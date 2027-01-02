// uvpp - uvppd 进程外壳装配测试（PLAN-SIGNALING §14 L9 第一片）。
//
// 覆盖：装配/启动/健康、逐帧三档限流拒绝、空载排空、带连接排空（MigrateNotify）、
// 指标文本、非法参数、WSS 传输（浏览器前端接到 daemon 的那条路）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/signaling/uvppd_daemon.h>

#include "test_framework.h"
#include "test_support.h"

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace uvpp {
namespace signaling {
namespace {

using namespace std::chrono_literals;

namespace w = uvpp::signaling::wire;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::signaling::AccessDrainReport;
using uvpp::signaling::AccessPeerAuthenticator;
using uvpp::signaling::AccessPhase;
using uvpp::signaling::MemoryAccessPeerAuthenticator;
using uvpp::signaling::UvppdDaemon;
using uvpp::signaling::UvppdOptions;
using w::DecodeError;
using w::DecodeHeartbeatRequest;
using w::DecodePacket;
using w::EncodeFramedPacket;
using w::EncodeHeartbeatRequest;
using w::FrameDecoder;
using w::Packet;
using w::PacketType;
using w::TransportType;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.app.uvppd") {}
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

w::Packet MakePacket(w::PacketType type, const std::string& request_id, std::string payload,
                  std::uint64_t packet_id = 1) {
  w::Packet packet;
  packet.header.version = w::kProtocolVersion;
  packet.header.type = type;
  packet.header.packet_id = packet_id;
  packet.header.request_id = request_id;
  packet.header.payload_encoding = w::kPayloadProtobuf;
  packet.payload = std::move(payload);
  return packet;
}

Task<Result<w::Packet>> ReadPacket(std::shared_ptr<Stream> stream, w::FrameDecoder* decoder) {
  for (;;) {
    auto next = decoder->Next();
    if (!next) co_return Error(next.error());
    if (next->has_value()) {
      auto packet = w::DecodePacket(**next);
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

Task<void> WritePackets(const std::shared_ptr<Stream>& stream, w::TransportType transport,
                        const std::vector<w::Packet>& packets) {
  std::string bytes;
  for (const auto& packet : packets) {
    auto encoded = w::EncodeFramedPacket(transport, packet);
    if (!encoded) co_return;
    bytes += *encoded;
  }
  (void)co_await stream->Write(bytes);
  co_return;
}

w::Packet HeartbeatPacket(std::uint64_t packet_id) {
  w::HeartbeatRequest request;
  request.client_time_ms = 1234;
  auto payload = w::EncodeHeartbeatRequest(request);
  return MakePacket(w::PacketType::kHeartbeatRequest, "hb-" + std::to_string(packet_id),
                    payload ? *payload : std::string(), packet_id);
}

struct StartState {
  std::atomic<int> done{0};
  std::atomic<int> status{-1};
};

Task<void> RunStart(std::shared_ptr<UvppdDaemon> daemon, StartState* state) {
  auto started = co_await daemon->Start();
  state->status = started ? 0 : started.error();
  state->done = 1;
  co_return;
}

struct StopState {
  std::atomic<int> done{0};
  std::atomic<int> status{0};
  AccessDrainReport report{};
};

struct ClientState {
  std::atomic<int> first_done{0};
  std::atomic<int> done{0};
  std::atomic<int> status{0};
  w::PacketType first_type = w::PacketType::kUnspecified;
  w::PacketType second_type = w::PacketType::kUnspecified;
  std::uint32_t second_code = 0;
  std::uint32_t retry_after_ms = 0;
};

Task<void> RunStop(std::shared_ptr<UvppdDaemon> daemon, StopState* state, std::string reason) {
  auto drained = co_await daemon->Stop(std::move(reason));
  if (!drained) {
    state->status = drained.error();
    state->done = 1;
    co_return;
  }
  state->report = *drained;
  state->status = 0;
  state->done = 1;
  co_return;
}

Task<void> TwoFrameClient(std::shared_ptr<Stream> client, ClientState* state) {
  w::FrameDecoder decoder(w::TransportType::kTlsTcp);
  std::vector<w::Packet> first_batch;
  first_batch.push_back(HeartbeatPacket(1));
  co_await WritePackets(client, w::TransportType::kTlsTcp, first_batch);
  auto first = co_await ReadPacket(client, &decoder);
  if (!first) {
    state->status = first.error();
    state->done = 1;
    co_return;
  }
  state->first_type = first->header.type;

  std::vector<w::Packet> second_batch;
  second_batch.push_back(HeartbeatPacket(2));
  co_await WritePackets(client, w::TransportType::kTlsTcp, second_batch);
  auto second = co_await ReadPacket(client, &decoder);
  if (!second) {
    state->status = second.error();
    state->done = 1;
    co_return;
  }
  state->second_type = second->header.type;
  if (second->header.type == w::PacketType::kError) {
    auto decoded = w::DecodeError(second->payload);
    if (decoded) {
      state->second_code = decoded->code;
      state->retry_after_ms = decoded->retry_after_ms;
    }
  }
  state->status = 0;
  state->done = 1;
  co_return;
}

Task<void> DrainClient(std::shared_ptr<Stream> client, ClientState* state) {
  w::FrameDecoder decoder(w::TransportType::kTlsTcp);
  std::vector<w::Packet> first_batch;
  first_batch.push_back(HeartbeatPacket(1));
  co_await WritePackets(client, w::TransportType::kTlsTcp, first_batch);
  auto first = co_await ReadPacket(client, &decoder);
  if (!first) {
    state->status = first.error();
    state->done = 1;
    co_return;
  }
  state->first_type = first->header.type;
  state->first_done = 1;

  auto migrated = co_await ReadPacket(client, &decoder);
  if (!migrated) {
    state->status = migrated.error();
    state->done = 1;
    co_return;
  }
  state->second_type = migrated->header.type;
  state->status = 0;
  state->done = 1;
  co_return;
}

// 浏览器前端（`apps/uvppd` 的 WSS 面）把升级后的 WebSocket 包成 `Stream`，再交给
// `AcceptStream(kWss, ...)`；这里用 `MockStream` 顶替那条流，验 daemon 侧的 WSS 分帧。
Task<void> WssHeartbeatClient(std::shared_ptr<Stream> client, ClientState* state) {
  w::FrameDecoder decoder(w::TransportType::kWss);
  std::vector<w::Packet> batch;
  batch.push_back(HeartbeatPacket(1));
  co_await WritePackets(client, w::TransportType::kWss, batch);
  auto reply = co_await ReadPacket(client, &decoder);
  if (!reply) {
    state->status = reply.error();
    state->done = 1;
    co_return;
  }
  state->first_type = reply->header.type;
  if (reply->header.type == w::PacketType::kError) {
    auto decoded = w::DecodeError(reply->payload);
    if (decoded) state->second_code = decoded->code;
  }
  state->status = 0;
  state->done = 1;
  co_return;
}

UvppdOptions BaseOptions() {
  UvppdOptions options;
  options.node_id = "node-test";
  options.region = "cn-xa";
  options.install_signals = false;
  options.heartbeat_timeout = 5s;
  options.shutdown_grace = 500ms;
  options.drain.delay_min_ms = 0;
  options.drain.delay_max_ms = 10;
  options.drain.deadline_after = 2000ms;
  options.drain.poll = 5ms;
  options.drain.force_close_on_deadline = true;
  options.drain.discard_unacked_on_deadline = true;
  return options;
}

std::shared_ptr<AccessPeerAuthenticator> MakeAuthenticator() {
  auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
  authenticator->AddPeer("peer-test", "credential-1");
  return authenticator;
}

// ---------------------------------------------------------------------------
// 1. 装配 / 启动 / 健康 / 指标
// ---------------------------------------------------------------------------

UVPP_TEST(uvppd_daemon, create_start_health_and_metrics) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);

  auto health = daemon->health();
  CHECK_EQ(health.status, std::string("starting"));
  CHECK_EQ(health.node_id, std::string("node-test"));
  CHECK_FALSE(health.serving);

  auto start_state = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), RunStart(daemon, start_state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return start_state->done == 1; }));
  CHECK_EQ(start_state->status.load(), 0);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));
  health = daemon->health();
  CHECK_EQ(health.status, std::string("ok"));
  CHECK_TRUE(health.healthy());
  CHECK_EQ(static_cast<int>(health.phase), static_cast<int>(AccessPhase::kActive));

  const std::string metrics = daemon->MetricsText();
  CHECK(metrics.find("uvppd_up 1") != std::string::npos);
  CHECK(metrics.find("uvppd_access_phase_info{phase=\"ACTIVE\",node=\"node-test\"} 1") !=
        std::string::npos);
  CHECK(metrics.find("uvppd_connections_active 0") != std::string::npos);
  CHECK(metrics.find("uvppd_rate_limited 0") != std::string::npos);
  CHECK(metrics.find("# TYPE uvppd_frames_in counter") != std::string::npos);

  // 二次 Start 拒绝。
  auto again_state = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), RunStart(daemon, again_state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return again_state->done == 1; }));
  CHECK_EQ(again_state->status.load(), static_cast<int>(UV_EALREADY));

  thread.RunInLoopSync([&]() { daemon->access().Close(); });
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 2. 逐帧限流：第二帧回 RATE_LIMITED
// ---------------------------------------------------------------------------

UVPP_TEST(uvppd_daemon, guard_rejects_second_frame_with_retry_after) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  auto options = BaseOptions();
  options.rate_limit.connection = TierRateLimit{1.0, 1.0};
  options.rate_limit.tenant = TierRateLimit{1000.0, 1000.0};
  options.rate_limit.server = TierRateLimit{100000.0, 100000.0};

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), options, MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);
  auto started = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStart(daemon, started.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->done == 1; }));
  CHECK_EQ(started->status.load(), 0);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(),
                      daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));

  auto state = std::make_shared<ClientState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), TwoFrameClient(pair.client, state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done == 1; }));
  CHECK_EQ(state->status.load(), 0);
  CHECK_EQ(static_cast<int>(state->second_type), static_cast<int>(w::PacketType::kError));
  CHECK_EQ(state->second_code, static_cast<std::uint32_t>(w::ErrorCode::kRateLimited));
  CHECK_GE(state->retry_after_ms, 1u);

  const std::string metrics = daemon->MetricsText();
  CHECK(metrics.find("uvppd_rate_limited 1") != std::string::npos);
  CHECK(metrics.find("uvppd_packets 0") == std::string::npos);

  thread.RunInLoopSync([&]() { daemon->access().Close(); });
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 3. 空载排空：EMPTY → STOPPED
// ---------------------------------------------------------------------------

UVPP_TEST(uvppd_daemon, stop_empty_daemon_reaches_stopped) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);
  auto started = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStart(daemon, started.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->done == 1; }));
  CHECK_EQ(started->status.load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));

  auto state = std::make_shared<StopState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), RunStop(daemon, state.get(), "sigterm"));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done == 1; }));

  CHECK_EQ(state->status.load(), 0);
  CHECK_EQ(static_cast<int>(state->report.started_phase), static_cast<int>(AccessPhase::kActive));
  CHECK_EQ(static_cast<int>(state->report.final_phase), static_cast<int>(AccessPhase::kStopped));
  CHECK_TRUE(state->report.emptied);
  CHECK_TRUE(state->report.stopped);
  CHECK_FALSE(state->report.timed_out);
  CHECK_EQ(state->report.migrated, std::size_t{0});

  auto health = daemon->health();
  CHECK_EQ(health.status, std::string("stopped"));
  CHECK_FALSE(health.serving);
  CHECK_FALSE(health.healthy());

  // 二次 Stop 拒绝。
  auto again = std::make_shared<StopState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), RunStop(daemon, again.get(), "sigterm"));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return again->done == 1; }));
  CHECK_EQ(again->status.load(), static_cast<int>(UV_EALREADY));

  thread.Stop();
}

// ---------------------------------------------------------------------------
// 4. 带连接排空：发 MigrateNotify 并进 EMPTY
// ---------------------------------------------------------------------------

UVPP_TEST(uvppd_daemon, stop_with_connection_sends_migrate_notify) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);
  auto started = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStart(daemon, started.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->done == 1; }));
  CHECK_EQ(started->status.load(), 0);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(),
                      daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));

  auto client = std::make_shared<ClientState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), DrainClient(pair.client, client.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client->first_done == 1; }));

  auto state = std::make_shared<StopState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), RunStop(daemon, state.get(), "sigterm"));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client->done == 1; }));
  CHECK_EQ(client->status.load(), 0);
  CHECK_EQ(static_cast<int>(client->second_type), static_cast<int>(w::PacketType::kMigrateNotify));

  CHECK_EQ(state->status.load(), 0);
  CHECK_EQ(state->report.migrated, std::size_t{1});
  CHECK_TRUE(state->report.emptied);
  CHECK_EQ(state->report.delays_ms.size(), std::size_t{1});
  CHECK(state->report.delay_min_observed <= state->report.delay_max_observed);
  CHECK_EQ(static_cast<int>(daemon->health().phase), static_cast<int>(AccessPhase::kStopped));

  thread.Stop();
}

// ---------------------------------------------------------------------------
// 5. 非法参数
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 6. WSS 传输：AcceptStream(kWss) 上的帧同样被 daemon 应答
// ---------------------------------------------------------------------------

UVPP_TEST(uvppd_daemon, accept_stream_wss_transport_answers_heartbeat) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  auto started = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStart(daemon, started.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->done == 1; }));
  CHECK_EQ(started->status.load(), 0);

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(),
                      daemon->AcceptStream(w::TransportType::kWss, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));

  auto state = std::make_shared<ClientState>();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), WssHeartbeatClient(pair.client, state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done == 1; }));
  CHECK_EQ(state->status.load(), 0);
  // 未注册就发心跳，L3 会话层回 SESSION_INVALID（"heartbeat before register"）。
  // 这正说明 WSS 上的帧已被解析并进到会话层，而不是被前端吞掉。
  CHECK_EQ(static_cast<int>(state->first_type), static_cast<int>(w::PacketType::kError));
  CHECK_EQ(state->second_code, static_cast<std::uint32_t>(w::ErrorCode::kSessionInvalid));
  CHECK(daemon->MetricsText().find("uvppd_connections_active 1") != std::string::npos);

  thread.RunInLoopSync([&]() { daemon->access().Close(); });
  thread.Stop();
}

UVPP_TEST(uvppd_daemon, metrics_appender_adds_foreign_counters_verbatim) {
  LoopThread thread("uvppd-metrics-appender");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);

  // 没有 appender 时就是本层自己的文本（QUIC 关掉的构建走这条）。
  CHECK_FALSE(daemon->MetricsText().find("uvppd_quic_datagrams_in") != std::string::npos);

  // 外部件挂上来：原样追加，且不破坏本层已有指标的分行。
  daemon->SetMetricsAppender([]() {
    return std::string("# HELP uvppd_quic_datagrams_in QUIC datagrams received\n"
                       "# TYPE uvppd_quic_datagrams_in counter\nuvppd_quic_datagrams_in 42\n");
  });
  const std::string with_quic = daemon->MetricsText();
  CHECK(with_quic.find("uvppd_quic_datagrams_in 42") != std::string::npos);
  CHECK(with_quic.find("uvppd_up 1") != std::string::npos);
  CHECK(with_quic.find("uvppd_quic") > with_quic.find("uvppd_up"));

  // 空实现也不该多出一行空行（scrape 端对空行很敏感）。
  daemon->SetMetricsAppender([]() { return std::string(); });
  const std::string blank = daemon->MetricsText();
  CHECK(blank.find("\n\n") == std::string::npos);

  // 摘掉之后回到原样。
  daemon->SetMetricsAppender({});
  CHECK_FALSE(daemon->MetricsText().find("uvppd_quic_datagrams_in") != std::string::npos);

  thread.Stop();
  thread.Join();
}

Task<void> AcceptRejected(std::shared_ptr<UvppdDaemon> daemon, std::shared_ptr<Stream> stream,
                         std::atomic<int>* out) {
  auto accepted = co_await daemon->AcceptStream(w::TransportType::kTlsTcp, std::move(stream));
  out->store(accepted ? 0 : accepted.error());
}

// 排空期不许有新连接进来：
// 收了会把 `sig:route` 写回去，`Drain` 的 `live()==0` 条件永远不成立，等于自己拆自己的
// 排空；拒绝的条数要能被 `/metrics` 看到（滚动重启时这是"还有流量打过来"的唯一信号）。
UVPP_TEST(uvppd_daemon, drain_rejects_a_new_connection_and_counts_it) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), BaseOptions(), MakeAuthenticator());
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);
  auto started = std::make_shared<StartState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStart(daemon, started.get())); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->done == 1; }));
  CHECK_EQ(started->status.load(), 0);
  CHECK_TRUE(daemon->accepting_new_connections());

  // 一条存量连接：排空有活干，"拒新连接"与"排空存量"必须能同时成立。
  auto live = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(),
                      daemon->AcceptStream(w::TransportType::kTlsTcp, live.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));

  auto stop = std::make_shared<StopState>();
  thread.RunInLoopSync([&]() { (void)uvpp::Spawn(thread.loop(), RunStop(daemon, stop.get(), "sigterm")); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return !daemon->accepting_new_connections(); }));

  auto fresh = MockStream::CreatePair(thread.loop());
  auto rejected = std::make_shared<std::atomic<int>>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), AcceptRejected(daemon, fresh.server, rejected.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return rejected->load() != 0; }));
  CHECK_EQ(rejected->load(), static_cast<int>(UV_ECANCELED));
  // 被拒的流当场关掉，别让对端挂着等一个永远不会来的握手。
  CHECK_FALSE(fresh.server->IsOpen());

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stop->done == 1; }));
  CHECK_EQ(stop->status.load(), 0);
  const std::string metrics = daemon->MetricsText();
  CHECK(metrics.find("uvppd_connections_rejected_draining 1") != std::string::npos);
  // 排空之后仍然拒（`stopping_` 是终态），第二枪不会意外接一个进来。
  CHECK_FALSE(daemon->accepting_new_connections());

  thread.Stop();
}

UVPP_TEST(uvppd_daemon, create_rejects_null_loop) {
  auto created = UvppdDaemon::Create(nullptr, BaseOptions());
  CHECK_FALSE(static_cast<bool>(created));
  CHECK_EQ(created.error(), UV_EINVAL);
}

}  // namespace
}  // namespace signaling
}  // namespace uvpp
