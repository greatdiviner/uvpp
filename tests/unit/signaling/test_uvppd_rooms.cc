// uvpp - uvppd 房间扇出的端到端测试（PLAN-SIGNALING §14 L9 第十五片）。
//
// 走真链路：`MockStream` → `AcceptStream` → Handshake/Register → `room.join` → `room.fanout`
// → 同房间另一条连接收到 `kPushDeliver`。验的是「`room.*` 不进业务钩子 + 扇出真的落到别人的
// 发送队列」这条接线，而不是 `RoomService` 的计数器（那些在 `test_room_service.cc`）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/timer.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/session_route.h>
#include <uvpp/signaling/room_directory.h>
#include <uvpp/signaling/signaling_cluster.h>
#include <uvpp/signaling/uvppd_daemon.h>

#include "test_framework.h"
#include "test_support.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace {

using namespace std::chrono_literals;
namespace w = uvpp::signaling::wire;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Spawn;
using uvpp::Stream;
using uvpp::Task;
using uvpp::signaling::MemoryAccessPeerAuthenticator;
using uvpp::signaling::MemoryBus;
using uvpp::signaling::MemoryPushRouteResolver;
using uvpp::signaling::AccessDrainReport;
using uvpp::signaling::MemoryPushRouteWriter;
using uvpp::signaling::PushRouteWriter;
using uvpp::signaling::MemoryRoomDirectory;
using uvpp::signaling::UvppdRemoteRooms;
using uvpp::signaling::UvppdDaemon;
using uvpp::signaling::UvppdOptions;
using w::Packet;
using w::PacketType;

Packet BasePacket(PacketType type, std::string request_id, std::uint64_t packet_id) {
  Packet packet;
  packet.header.version = w::kProtocolVersion;
  packet.header.type = type;
  packet.header.packet_id = packet_id;
  packet.header.request_id = std::move(request_id);
  packet.header.payload_encoding = w::kPayloadProtobuf;
  return packet;
}

Packet HandshakePacket(std::string device) {
  w::HandshakeRequest request;
  request.client_version = 20270101;
  request.platform = "linux";
  request.device_id = std::move(device);
  request.supported_transports = 1u | 2u | 4u;
  request.network_type = "wifi";
  request.client_time_ms = 1700000000000;
  request.nonce = "room-nonce";
  auto payload = w::EncodeHandshakeRequest(request);
  Packet packet = BasePacket(PacketType::kHandshakeRequest, "hs-1", 1);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet RegisterPacket(std::string peer_id, std::string credential) {
  w::RegisterRequest request;
  request.peer_id = peer_id;
  request.credential = std::move(credential);
  request.client_register_id = "reg-" + peer_id;
  request.client_version = 20270101;
  request.platform = "linux";
  request.region = "cn-xa";
  request.isp = "cmcc";
  request.device_id = "device-" + peer_id;
  auto payload = w::EncodeRegisterRequest(request);
  Packet packet = BasePacket(PacketType::kRegisterRequest, "reg-" + peer_id, 2);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet RoomPacket(std::string_view msg_type, std::string room_id, std::uint64_t tenant_seq,
                  std::string request_id, std::uint64_t packet_id, std::string body) {
  w::TenantPacket tenant;
  tenant.header.tenant_id = "tenant-a";
  tenant.header.app_id = "app-a";
  tenant.header.tenant_msg_type = std::string(msg_type);
  tenant.header.tenant_seq = tenant_seq;
  tenant.header.client_msg_id = request_id + "-msg";
  tenant.header.version = 1;
  tenant.header.ext["room_id"] = std::move(room_id);
  tenant.payload = std::move(body);

  auto payload = w::EncodeTenantPacket(tenant);
  Packet packet = BasePacket(PacketType::kTenantMessage, std::move(request_id), packet_id);
  packet.header.tenant_id = "tenant-a";
  packet.header.app_id = "app-a";
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Task<Result<Packet>> ReadPacket(std::shared_ptr<Stream> stream, w::FrameDecoder* decoder,
                                std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    auto next = decoder->Next();
    if (!next) co_return Error(next.error());
    if (next->has_value()) {
      auto packet = w::DecodePacket(**next);
      if (!packet) co_return Error(packet.error());
      co_return *packet;
    }
    if (std::chrono::steady_clock::now() >= deadline) co_return Error(UV_ETIMEDOUT);
    auto chunk = co_await stream->Read();
    if (!chunk) co_return Error(chunk.error());
    auto appended = decoder->Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) co_return Error(appended.error());
  }
}

Task<Result<void>> Send(std::shared_ptr<Stream> stream, const Packet& packet) {
  auto encoded = w::EncodeFramedPacket(w::TransportType::kTlsTcp, packet);
  if (!encoded) co_return Error(encoded.error());
  auto written = co_await stream->Write(*encoded);
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

struct ClientState {
  std::atomic<int> joined{0};
  std::atomic<int> done{0};
  std::atomic<int> deliver_wait_done{0};
  std::atomic<int> status{0};
  int register_type = -1;
  int join_type = -1;
  std::uint32_t join_code = 999;
  std::string join_message;
  int announce_type = -1;
  std::uint32_t announce_code = 999;
  std::string announce_message;
  int deliver_type = -1;
  std::string deliver_target;
  std::string deliver_body;
  std::string deliver_room;
};

/// Handshake → Register → room.join；`announce_body` 非空时紧跟一条 `room.fanout` 并读回 Ack。
Task<void> JoinAndMaybeAnnounce(std::shared_ptr<Stream> client, std::string peer_id,
                                std::string credential, w::FrameDecoder* decoder, ClientState* st,
                                std::string announce_body) {
  auto sent = co_await Send(client, HandshakePacket("device-" + peer_id));
  if (!sent) {
    st->status = sent.error();
    st->done = 1;
    co_return;
  }
  auto handshake = co_await ReadPacket(client, decoder, 10s);
  if (!handshake) {
    st->status = handshake.error();
    st->done = 1;
    co_return;
  }
  auto registered = co_await Send(client, RegisterPacket(peer_id, std::move(credential)));
  if (!registered) {
    st->status = registered.error();
    st->done = 1;
    co_return;
  }
  auto register_reply = co_await ReadPacket(client, decoder, 10s);
  if (!register_reply) {
    st->status = register_reply.error();
    st->done = 1;
    co_return;
  }
  st->register_type = static_cast<int>(register_reply->header.type);

  // 幂等键是**全局**的（同一 client_msg_id 只生效一次），所以不同 peer 必须用自己的 id——
  // 两条连接共用 "join-1" 会让第二条被当成重放，Ack 拿的是别人的结果、序号窗口也不推进。
  auto join_sent = co_await Send(client,
                                 RoomPacket("room.join", "room-1", 1, "join-" + peer_id, 3, {}));
  if (!join_sent) {
    st->status = join_sent.error();
    st->done = 1;
    co_return;
  }
  auto join_reply = co_await ReadPacket(client, decoder, 10s);
  if (!join_reply) {
    st->status = join_reply.error();
    st->done = 1;
    co_return;
  }
  st->join_type = static_cast<int>(join_reply->header.type);
  if (join_reply->header.type == PacketType::kAck) {
    auto ack = w::DecodeAck(join_reply->payload);
    if (ack) {
      st->join_code = ack->code;
      st->join_message = ack->message;
    }
  }
  st->joined = 1;

  if (!announce_body.empty()) {
    auto announce_sent =
        co_await Send(client, RoomPacket("room.fanout", "room-1", 2, "ann-1", 4, announce_body));
    if (!announce_sent) {
      st->status = announce_sent.error();
      st->done = 1;
      co_return;
    }
    auto announce_reply = co_await ReadPacket(client, decoder, 10s);
    if (!announce_reply) {
      st->status = announce_reply.error();
      st->done = 1;
      co_return;
    }
    st->announce_type = static_cast<int>(announce_reply->header.type);
    if (announce_reply->header.type == PacketType::kAck) {
      auto ack = w::DecodeAck(announce_reply->payload);
      if (ack) {
        st->announce_code = ack->code;
        st->announce_message = ack->message;
      }
    }
  }

  st->status = 0;
  st->done = 1;
  co_return;
}

/// 进房后停在读循环里等一条 `kPushDeliver`（扇出的下行）。
Task<void> WaitForDeliver(std::shared_ptr<Stream> client, w::FrameDecoder* decoder, ClientState* st) {
  while (st->joined.load() == 0) {
    co_await uvpp::SleepFor(2ms);
  }
  auto frame = co_await ReadPacket(client, decoder, 5s);
  if (!frame) {
    st->status = frame.error();
    st->deliver_wait_done = 1;
    co_return;
  }
  st->deliver_type = static_cast<int>(frame->header.type);
  if (frame->header.type == PacketType::kPushDeliver) {
    auto deliver = w::DecodePushDeliver(frame->payload);
    if (deliver) {
      st->deliver_target = deliver->target_peer_id;
      auto tenant = w::DecodeTenantPacket(deliver->tenant_packet);
      if (tenant) {
        st->deliver_body = tenant->payload;
        const auto room = tenant->header.ext.find("room_id");
        if (room != tenant->header.ext.end()) st->deliver_room = room->second;
      }
    } else {
      st->status = deliver.error();
    }
  }
  st->deliver_wait_done = 1;
  co_return;
}

UvppdOptions BaseOptions() {
  UvppdOptions options;
  options.node_id = "node-rooms";
  options.region = "cn-xa";
  options.install_signals = false;
  options.heartbeat_timeout = 5s;
  options.shutdown_grace = 200ms;
  options.enable_rooms = true;
  return options;
}

struct Harness {
  LoopThread thread{"uvpp.app.uvppd.rooms"};
  std::shared_ptr<UvppdDaemon> daemon;
  MockStream::Pair a;
  MockStream::Pair b;
  std::shared_ptr<ClientState> state_a = std::make_shared<ClientState>();
  std::shared_ptr<ClientState> state_b = std::make_shared<ClientState>();
};

bool StartHarness(Harness* harness) {
  if (harness->thread.Start() != 0) return false;
  if (!harness->thread.RunInLoopSync([&]() {
        auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
        authenticator->AddPeer("peer-a", "cred-a");
        authenticator->AddPeer("peer-b", "cred-b");
        auto created = UvppdDaemon::Create(harness->thread.loop(), BaseOptions(), authenticator);
        CHECK_TRUE(static_cast<bool>(created));
        if (created) harness->daemon = *created;
      })) {
    return false;
  }
  if (harness->daemon == nullptr) return false;

  harness->a = MockStream::CreatePair(harness->thread.loop());
  harness->b = MockStream::CreatePair(harness->thread.loop());
  harness->thread.RunInLoopSync([&]() {
    (void)Spawn(harness->thread.loop(),
                harness->daemon->AcceptStream(w::TransportType::kTlsTcp, harness->a.server));
    (void)Spawn(harness->thread.loop(),
                harness->daemon->AcceptStream(w::TransportType::kTlsTcp, harness->b.server));
  });
  return uvpp_test::WaitFor([&]() { return harness->daemon->access().stats().active == 2; });
}

Task<void> ShutdownLocalDaemon(std::shared_ptr<UvppdDaemon> daemon) {
  (void)co_await daemon->Stop("test teardown");
  co_return;
}

void TearDown(Harness* harness) {
  // `Close()` 只是"关连接"的请求，不等连接协程收尾；`LoopThread::Stop()` 也不 Join。
  // 两者加起来在"销毁 daemon 时 loop 线程还在跑"的窗口里必炸（实测 UAF：连接协程收尾
  // 调 `on_closed` 时 impl 已释放）。所以 teardown 必须是 Stop（等排空）+ Stop + Join。
  if (harness->daemon != nullptr) {
    harness->thread.RunInLoopSync([&]() {
      (void)Spawn(harness->thread.loop(), ShutdownLocalDaemon(harness->daemon));
    });
    (void)uvpp_test::WaitFor([&]() {
      return harness->daemon->pending_peer_detach() == 0 &&
             harness->daemon->access().stats().active == 0;
    });
  }
  harness->thread.Stop();
  harness->thread.Join();
}


// ---------------------------------------------------------------------------
// 跨节点房间（L9 第十八片）：进程外壳真的装上目录 + 协调器 + 帧传输 + 收件箱
// ---------------------------------------------------------------------------

/// 两个 `uvppd`（node-a / node-b）共用一条 `MemoryBus`、一份目录、一份路由表：
/// 与真集群的差别只是 pub/sub 走内存而不是 Redis，装配路径完全一致。
struct RemoteHarness {
  LoopThread thread{"uvpp.app.uvppd.remote_rooms"};
  std::shared_ptr<MemoryBus> bus = std::make_shared<MemoryBus>();
  std::shared_ptr<MemoryRoomDirectory> directory = std::make_shared<MemoryRoomDirectory>();
  std::shared_ptr<MemoryPushRouteResolver> routes = std::make_shared<MemoryPushRouteResolver>();
  std::shared_ptr<UvppdDaemon> daemon_a;
  std::shared_ptr<UvppdDaemon> daemon_b;
  MockStream::Pair a;
  MockStream::Pair b;
  std::shared_ptr<ClientState> state_a = std::make_shared<ClientState>();
  std::shared_ptr<ClientState> state_b = std::make_shared<ClientState>();
  bool start_error = false;
};

UvppdOptions RemoteOptions(std::string node_id, const RemoteHarness& harness,
                           bool enable_local_rooms) {
  UvppdOptions options;
  options.node_id = std::move(node_id);
  options.region = "cn-xa";
  options.install_signals = false;
  options.heartbeat_timeout = 5s;
  options.shutdown_grace = 200ms;
  options.enable_rooms = enable_local_rooms;
  UvppdRemoteRooms remote;
  remote.bus = harness.bus;
  remote.routes = harness.routes;
  remote.directory = harness.directory;
  options.remote_rooms = std::move(remote);
  return options;
}

bool StartRemoteHarness(RemoteHarness* harness) {
  harness->routes->SetRoute("peer-a", "node-a");
  harness->routes->SetRoute("peer-b", "node-b");
  if (harness->thread.Start() != 0) return false;
  if (!harness->thread.RunInLoopSync([&]() {
        auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
        authenticator->AddPeer("peer-a", "cred-a");
        authenticator->AddPeer("peer-b", "cred-b");
        auto created_a =
            UvppdDaemon::Create(harness->thread.loop(), RemoteOptions("node-a", *harness, false),
                                authenticator);
        auto created_b =
            UvppdDaemon::Create(harness->thread.loop(), RemoteOptions("node-b", *harness, false),
                                authenticator);
        CHECK_TRUE(static_cast<bool>(created_a));
        CHECK_TRUE(static_cast<bool>(created_b));
        if (!created_a || !created_b) {
          harness->start_error = true;
          return;
        }
        harness->daemon_a = *created_a;
        harness->daemon_b = *created_b;
      })) {
    return false;
  }
  if (harness->daemon_a == nullptr || harness->daemon_b == nullptr) return false;

  harness->a = MockStream::CreatePair(harness->thread.loop());
  harness->b = MockStream::CreatePair(harness->thread.loop());
  harness->thread.RunInLoopSync([&]() {
    // 先 Start 再收连接：收件箱的订阅在 Start 里完成，晚订阅会漏掉第一批帧。
    (void)Spawn(harness->thread.loop(), harness->daemon_a->Start());
    (void)Spawn(harness->thread.loop(), harness->daemon_b->Start());
    (void)Spawn(harness->thread.loop(),
                harness->daemon_a->AcceptStream(w::TransportType::kTlsTcp, harness->a.server));
    (void)Spawn(harness->thread.loop(),
                harness->daemon_b->AcceptStream(w::TransportType::kTlsTcp, harness->b.server));
  });
  return uvpp_test::WaitFor([&]() {
    return harness->daemon_a->access().stats().active == 1 &&
           harness->daemon_b->access().stats().active == 1;
  });
}

Task<void> ShutdownRemoteDaemon(std::shared_ptr<UvppdDaemon> daemon) {
  (void)co_await daemon->Stop("test teardown");
  co_return;
}

void TearDownRemote(RemoteHarness* harness) {
  // 必须先 `Stop()`：退房消费协程挂在 loop 上，直接 `thread.Stop()` + 销毁 daemon 会让
  // 它的定时器在 loop 收尾时复活并写坏已释放的内存（崩点还落在下一个用例里）。
  harness->thread.RunInLoopSync([&]() {
    if (harness->daemon_a != nullptr) {
      (void)Spawn(harness->thread.loop(), ShutdownRemoteDaemon(harness->daemon_a));
    }
    if (harness->daemon_b != nullptr) {
      (void)Spawn(harness->thread.loop(), ShutdownRemoteDaemon(harness->daemon_b));
    }
  });
  (void)uvpp_test::WaitFor([&]() {
    const bool a = harness->daemon_a == nullptr || harness->daemon_a->pending_peer_detach() == 0;
    const bool b = harness->daemon_b == nullptr || harness->daemon_b->pending_peer_detach() == 0;
    return a && b;
  });
  harness->thread.Stop();
  harness->thread.Join();
}


// ---------------------------------------------------------------------------
// `sig:route` 写侧（L9 第十九片）：真实连接 → 注册写路由 → 断开删路由
// ---------------------------------------------------------------------------

/// 只走 握手 → 注册，不碰房间（`enable_rooms=false` 的装配）。
Task<void> RegisterOnly(std::shared_ptr<Stream> client, std::string peer_id, std::string credential,
                        w::FrameDecoder* decoder, ClientState* st) {
  auto sent = co_await Send(client, HandshakePacket("device-" + peer_id));
  if (!sent) {
    st->status = sent.error();
    st->done = 1;
    co_return;
  }
  auto handshake = co_await ReadPacket(client, decoder, 10s);
  if (!handshake) {
    st->status = handshake.error();
    st->done = 1;
    co_return;
  }
  auto registered = co_await Send(client, RegisterPacket(peer_id, std::move(credential)));
  if (!registered) {
    st->status = registered.error();
    st->done = 1;
    co_return;
  }
  auto reply = co_await ReadPacket(client, decoder, 10s);
  if (!reply) {
    st->status = reply.error();
    st->done = 1;
    co_return;
  }
  st->register_type = static_cast<int>(reply->header.type);
  st->status = 0;
  st->done = 1;
  co_return;
}

UVPP_TEST(uvppd_rooms, register_writes_sig_route_and_disconnect_retracts_it) {
  LoopThread thread("uvpp.app.uvppd.route");
  CHECK_EQ(thread.Start(), 0);

  // 单节点也能验：`MemoryPushRouteWriter` 写的是 `MemoryPushRouteResolver` 那张表，
  // 正是 `RoomRemote`/`PushCoordinator` 在 Redis 树里读的那套键语义。
  auto routes = std::make_shared<MemoryPushRouteResolver>();
  auto writer = MemoryPushRouteWriter::Create(routes);
  CHECK_TRUE(writer != nullptr);

  std::shared_ptr<UvppdDaemon> daemon;
  UvppdOptions options = BaseOptions();
  options.enable_rooms = false;  // 与 remote_rooms 互斥，也与本用例无关
  options.push_route_writer = writer;
  options.route_ttl = 60s;
  options.route_refresh = 20s;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
    authenticator->AddPeer("peer-r", "cred-r");
    auto created = UvppdDaemon::Create(thread.loop(), options, authenticator);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) daemon = *created;
  }));
  CHECK_TRUE(daemon != nullptr);
  CHECK_TRUE(daemon->session_route() != nullptr);

  // `Start()` 才起那条"断开收尾 + 路由续期"的后台协程（空载运行：没配监听也能起）。
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), [](std::shared_ptr<UvppdDaemon> self) -> Task<void> {
      (void)co_await self->Start();
      co_return;
    }(daemon));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(),
                daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));

  auto state = std::make_shared<ClientState>();
  auto decoder = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  thread.RunInLoopSync([state, decoder, &pair, &thread, &daemon]() {
    (void)Spawn(thread.loop(), RegisterOnly(pair.client, "peer-r", "cred-r", decoder.get(),
                                            state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done.load() == 1; }));
  CHECK_EQ(state->status.load(), 0);
  CHECK_EQ(state->register_type, static_cast<int>(PacketType::kRegisterResponse));

  // 注册包处理完 → 路由表里出现"peer-r 在本节点"，指标也跟着动。
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return routes->size() == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return daemon->MetricsText().find("uvppd_route_published 1") != std::string::npos;
  }));
  CHECK_EQ(daemon->session_route()->live(), std::size_t{1});

  // 断开：`on_closed` 只入队，由唯一的收尾协程删路由（不能在同步回调里 Spawn）。
  thread.RunInLoopSync([&]() { daemon->access().Close(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return daemon->access().stats().active == 0 && routes->size() == 0;
  }));
  CHECK_EQ(daemon->session_route()->live(), std::size_t{0});
  CHECK_EQ(daemon->pending_peer_detach(), std::size_t{0});
  CHECK_TRUE(daemon->MetricsText().find("uvppd_route_retracted 1") != std::string::npos);

  thread.RunInLoopSync([&]() { (void)Spawn(thread.loop(), ShutdownLocalDaemon(daemon)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 0; }));
  thread.Stop();
  thread.Join();
}


// ---------------------------------------------------------------------------
// 排空对账（L9 第二十片）：`Stop()` 的 `stale_routes` 用 `sig:route` 写侧的真实在线集合
// ---------------------------------------------------------------------------

/// 删不掉的写侧：模拟"Redis 抖动/主从切换"时 `Retract` 一直失败。
/// 预期是排空**等不到** `stale_routes == 0`，按 deadline 判 `timed_out`，而不是假装干净。
class StubbornRouteWriter final : public PushRouteWriter {
 public:
  bool fail_retract = false;
  bool fail_put = false;
  std::shared_ptr<MemoryPushRouteResolver> routes = std::make_shared<MemoryPushRouteResolver>();

  Task<Result<void>> Put(std::string_view peer_id, std::string_view node_id,
                         std::chrono::milliseconds) override {
    if (fail_put) co_return Error(UV_EIO);
    routes->SetRoute(std::string(peer_id), std::string(node_id));
    co_return Result<void>{};
  }
  Task<Result<bool>> Touch(std::string_view peer_id, std::string_view node_id,
                           std::chrono::milliseconds) override {
    const std::vector<std::string> peers{std::string(peer_id)};
    auto resolved = co_await routes->ResolveBatch(peers);
    if (!resolved) co_return Error(resolved.error());
    const auto it = resolved->find(std::string(peer_id));
    const bool same = it != resolved->end() && it->second.node_id == node_id;
    co_return same;
  }
  Task<Result<bool>> Retract(std::string_view peer_id, std::string_view node_id) override {
    if (fail_retract) co_return Error(UV_EIO);
    const std::vector<std::string> peers{std::string(peer_id)};
    auto resolved = co_await routes->ResolveBatch(peers);
    if (!resolved) co_return Error(resolved.error());
    const auto it = resolved->find(std::string(peer_id));
    if (it == resolved->end() || it->second.node_id != node_id) co_return false;
    co_return routes->RemoveRoute(peer_id);
  }
};

struct StopOutcome {
  std::atomic<int> done{0};
  std::atomic<int> status{0};
  AccessDrainReport report{};
};

Task<void> RunDaemonStop(std::shared_ptr<UvppdDaemon> daemon, StopOutcome* state) {
  auto drained = co_await daemon->Stop("test drain");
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

/// 建一个"只配路由写侧"的 daemon（无房间），起停都由调用方负责。
bool CreateRouteDaemon(LoopThread* thread, const UvppdOptions& options,
                       std::shared_ptr<UvppdDaemon>* out) {
  return thread->RunInLoopSync([&]() {
    auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
    authenticator->AddPeer("peer-r", "cred-r");
    auto created = UvppdDaemon::Create(thread->loop(), options, authenticator);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) *out = *created;
  });
}

UVPP_TEST(uvppd_rooms, stop_waits_for_sig_route_to_reconcile_before_empty) {
  LoopThread thread("uvpp.app.uvppd.drain_route");
  CHECK_EQ(thread.Start(), 0);

  auto routes = std::make_shared<MemoryPushRouteResolver>();
  auto writer = MemoryPushRouteWriter::Create(routes);
  UvppdOptions options = BaseOptions();
  options.enable_rooms = false;
  options.push_route_writer = writer;
  options.shutdown_grace = 1s;
  options.drain.poll = 10ms;
  options.drain.deadline_after = 3s;

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(CreateRouteDaemon(&thread, options, &daemon));
  CHECK_TRUE(daemon != nullptr);
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), [](std::shared_ptr<UvppdDaemon> self) -> Task<void> {
      (void)co_await self->Start();
      co_return;
    }(daemon));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));

  // 一条真连接注册 → 路由写进去。
  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));
  auto state = std::make_shared<ClientState>();
  auto decoder = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  thread.RunInLoopSync([state, decoder, &pair, &thread]() {
    (void)Spawn(thread.loop(),
                RegisterOnly(pair.client, "peer-r", "cred-r", decoder.get(), state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done.load() == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return routes->size() == 1; }));

  // 排空必须等到这条路由被自己删掉才进 EMPTY：`stale_routes == 0` 是条件之一。
  auto outcome = std::make_shared<StopOutcome>();
  thread.RunInLoopSync([outcome, &thread, &daemon]() {
    (void)Spawn(thread.loop(), RunDaemonStop(daemon, outcome.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome->done.load() == 1; }, 10s));
  CHECK_EQ(outcome->status.load(), 0);
  const AccessDrainReport& report = outcome->report;
  CHECK_TRUE(report.emptied);
  CHECK_FALSE(report.timed_out);
  CHECK_FALSE(report.route_reconcile_failed);
  CHECK_EQ(report.remaining.stale_routes, std::size_t{0});
  CHECK_EQ(routes->size(), std::size_t{0});
  CHECK_TRUE(daemon->MetricsText().find("uvppd_drain_stale_routes 0") != std::string::npos);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(uvppd_rooms, stop_times_out_and_reports_stale_routes_when_retract_keeps_failing) {
  LoopThread thread("uvpp.app.uvppd.drain_route_fail");
  CHECK_EQ(thread.Start(), 0);

  auto writer = std::make_shared<StubbornRouteWriter>();
  UvppdOptions options = BaseOptions();
  options.enable_rooms = false;
  options.push_route_writer = writer;
  options.shutdown_grace = 500ms;
  options.drain.poll = 10ms;
  options.drain.deadline_after = 300ms;

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(CreateRouteDaemon(&thread, options, &daemon));
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), [](std::shared_ptr<UvppdDaemon> self) -> Task<void> {
      (void)co_await self->Start();
      co_return;
    }(daemon));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));
  auto state = std::make_shared<ClientState>();
  auto decoder = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  thread.RunInLoopSync([state, decoder, &pair, &thread]() {
    (void)Spawn(thread.loop(),
                RegisterOnly(pair.client, "peer-r", "cred-r", decoder.get(), state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done.load() == 1; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->session_route()->live() == 1; }));

  writer->fail_retract = true;  // Redis 删不动了
  auto outcome = std::make_shared<StopOutcome>();
  thread.RunInLoopSync([outcome, &thread, &daemon]() {
    (void)Spawn(thread.loop(), RunDaemonStop(daemon, outcome.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome->done.load() == 1; }, 10s));
  CHECK_EQ(outcome->status.load(), 0);
  const AccessDrainReport& report = outcome->report;
  // 排空**不该**假装干净：路由删不掉就按 deadline 判超时，并把残留如实报出来。
  CHECK_TRUE(report.timed_out);
  CHECK_FALSE(report.emptied);
  CHECK_GE(report.remaining.stale_routes, std::size_t{1});
  CHECK_GE(daemon->session_route()->stats().retract_failures, std::uint64_t{1});
  CHECK_TRUE(daemon->MetricsText().find("uvppd_drain_stale_routes 0") == std::string::npos);

  thread.Stop();
  thread.Join();
}

}  // namespace

// ---------------------------------------------------------------------------
// 故障注入矩阵 第二格：写路由失败只降级扇出，不断会话
// ---------------------------------------------------------------------------
//
// `sig:route` 是加速器不是准入：Redis 写不进去时，跨节点扇出会退化成本地/offline，
// 但**正在服务的连接不能被踢**。这条如果破了，一次 Redis 抖动就会变成"全网断线重连"。
// 同时要证明恢复后能自愈：下一次心跳会重新写一次（keeper 里"没 tracked 就重新注册"）。

Task<void> SendHeartbeatAndReadReply(std::shared_ptr<Stream> client, w::FrameDecoder* decoder,
                                     ClientState* st) {
  w::HeartbeatRequest request;
  request.client_time_ms = 1234;
  auto payload = w::EncodeHeartbeatRequest(request);
  if (!payload) {
    st->status = payload.error();
    st->done = 1;
    co_return;
  }
  auto packet = BasePacket(PacketType::kHeartbeatRequest, "hb-1", 7);
  packet.payload = *payload;
  auto sent = co_await Send(client, packet);
  if (!sent) {
    st->status = sent.error();
    st->done = 1;
    co_return;
  }
  auto reply = co_await ReadPacket(client, decoder, 10s);
  if (!reply) {
    st->status = reply.error();
    st->done = 1;
    co_return;
  }
  st->register_type = static_cast<int>(reply->header.type);  // 复用字段：记回包类型
  st->done = 1;
  co_return;
}

UVPP_TEST(uvppd_rooms, route_write_failure_degrades_routing_but_keeps_the_session) {
  LoopThread thread("uvpp.app.uvppd.route_write_fail");
  CHECK_EQ(thread.Start(), 0);

  auto writer = std::make_shared<StubbornRouteWriter>();
  writer->fail_put = true;  // 模拟 Redis 写不进去
  UvppdOptions options = BaseOptions();
  options.enable_rooms = false;
  options.push_route_writer = writer;
  options.shutdown_grace = 200ms;

  std::shared_ptr<UvppdDaemon> daemon;
  CHECK_TRUE(CreateRouteDaemon(&thread, options, &daemon));
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), [](std::shared_ptr<UvppdDaemon> self) -> Task<void> {
      (void)co_await self->Start();
      co_return;
    }(daemon));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->health().serving; }));

  auto pair = MockStream::CreatePair(thread.loop());
  thread.RunInLoopSync([&]() {
    (void)Spawn(thread.loop(), daemon->AcceptStream(w::TransportType::kTlsTcp, pair.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->access().stats().active == 1; }));
  auto state = std::make_shared<ClientState>();
  auto decoder = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  thread.RunInLoopSync([state, decoder, &pair, &thread]() {
    (void)Spawn(thread.loop(),
                RegisterOnly(pair.client, "peer-r", "cred-r", decoder.get(), state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state->done.load() == 1; }));
  CHECK_EQ(state->status.load(), 0);

  // 关键断言：写路由失败**没有**踢掉会话，也没把 peer 记成"我写过了"。
  CHECK_EQ(daemon->access().stats().active, std::size_t{1});
  CHECK_EQ(daemon->session_route()->live(), std::size_t{0});
  CHECK_GE(daemon->session_route()->stats().publish_failures, std::uint64_t{1});
  CHECK_TRUE(daemon->MetricsText().find("uvppd_route_publish_failures ") != std::string::npos);
  CHECK_TRUE(daemon->MetricsText().find("uvppd_route_tracked 0") != std::string::npos);

  // Redis 恢复：下一次心跳重新写一次就追上（keeper 的"没 tracked 就重新注册"）。
  writer->fail_put = false;
  auto beat = std::make_shared<ClientState>();
  thread.RunInLoopSync([beat, decoder, &pair, &thread]() {
    (void)Spawn(thread.loop(), SendHeartbeatAndReadReply(pair.client, decoder.get(), beat.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return beat->done.load() == 1; }));
  CHECK_EQ(beat->status.load(), 0);
  CHECK_EQ(beat->register_type, static_cast<int>(PacketType::kHeartbeatResponse));
  // 心跳照样回包（会话没断），恢复后路由也真的写回来了。
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->session_route()->live() == 1; }));
  CHECK_EQ(writer->routes->size(), std::size_t{1});

  thread.RunInLoopSync([&]() { (void)Spawn(thread.loop(), daemon->Stop("test over")); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return daemon->pending_peer_detach() == 0; }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(uvppd_remote_rooms, announce_reaches_a_peer_on_another_node) {
  RemoteHarness harness;
  if (!StartRemoteHarness(&harness)) {
    TearDownRemote(&harness);
    return;
  }

  // B 在 node-b 上进房并等下行；A 在 node-a 上进房后 announce —— 帧必须经总线到另一个
  // daemon 的收件箱，再由**它自己的** dispatcher 落到 B 的连接上。
  auto decoder_b = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_b, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.b.client, "peer-b", "cred-b", decoder_b.get(),
                                     harness.state_b.get(), std::string()));
    (void)Spawn(harness.thread.loop(),
                WaitForDeliver(harness.b.client, decoder_b.get(), harness.state_b.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->joined.load() == 1; }));

  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string("cross-node")));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->status.load(), 0);
  CHECK_EQ(harness.state_a->join_code, 0u);
  CHECK_EQ(harness.state_a->announce_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state_a->announce_code, 0u);
  // 目录是共享的：房间里 2 人（跨两个节点），除发送者外 1 个目标，落在 node-b 上。
  CHECK(harness.state_a->announce_message.find("members=2") != std::string::npos);
  CHECK(harness.state_a->announce_message.find("delivered=1") != std::string::npos);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->deliver_wait_done.load() == 1; }));
  CHECK_EQ(harness.state_b->status.load(), 0);
  CHECK_EQ(harness.state_b->deliver_type, static_cast<int>(PacketType::kPushDeliver));
  CHECK_EQ(harness.state_b->deliver_target, std::string("peer-b"));
  CHECK_EQ(harness.state_b->deliver_body, std::string("cross-node"));

  // 发送侧的指标：一帧发到 node-b；本地没有别的成员，所以本节点收到 0 帧。
  const std::string metrics_a = harness.daemon_a->MetricsText();
  CHECK(metrics_a.find("uvppd_remote_room_announces 1") != std::string::npos);
  CHECK(metrics_a.find("uvppd_remote_room_fanout_delivered 1") != std::string::npos);
  CHECK(metrics_a.find("uvppd_push_frames_sent 1") != std::string::npos);
  CHECK(metrics_a.find("uvppd_push_deliveries_sent 1") != std::string::npos);
  CHECK(metrics_a.find("uvppd_push_inbox_batches 0") != std::string::npos);

  // 接收侧的指标：收件箱解出 1 批 1 帧并真的写进了连接。
  const std::string metrics_b = harness.daemon_b->MetricsText();
  CHECK(metrics_b.find("uvppd_push_inbox_batches 1") != std::string::npos);
  CHECK(metrics_b.find("uvppd_push_inbox_frames 1") != std::string::npos);
  CHECK(metrics_b.find("uvppd_push_inbox_delivered 1") != std::string::npos);
  CHECK(metrics_b.find("uvppd_push_inbox_malformed 0") != std::string::npos);

  TearDownRemote(&harness);
}

UVPP_TEST(uvppd_remote_rooms, closing_a_connection_drops_its_directory_membership) {
  RemoteHarness harness;
  if (!StartRemoteHarness(&harness)) {
    TearDownRemote(&harness);
    return;
  }
  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->join_code, 0u);
  CHECK_EQ(harness.directory->member_total(), 1u);

  harness.thread.RunInLoopSync([&]() { harness.daemon_a->access().Close(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.daemon_a->access().stats().active == 0; }));
  // 退房是 `on_closed` 里 `Go` 起来的协程：等目录真的空掉。
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.directory->member_total() == 0; }));
  CHECK_EQ(harness.directory->room_count(), 0u);

  TearDownRemote(&harness);
}

// ---------------------------------------------------------------------------
// 故障注入矩阵 第一格：滚动重启一个节点，另一个节点上的 peer 零感知
// ---------------------------------------------------------------------------
//
// 这一格要证明的不是"重启后还能用"，而是**重启期间对端没被打断**：
//   * node-a 上没有任何 peer 时排空必须干净进 EMPTY（不留 stale_routes）；
//   * node-b 上的 peer 连接、房间成员关系、收件箱订阅全程不动；
//   * node-a 带着同一个 node_id 起回来之后，跨节点扇出仍然落到同一批 peer 上。
// 为什么值得单测：现实中"滚动升级"最常见的事故就是对端被顺手踢掉了——它在别的节点上，
// 我们这里的一次 Stop() 不该、也不能碰到它。

UVPP_TEST(uvppd_remote_rooms, restarting_node_a_never_disturbs_peer_on_node_b) {
  RemoteHarness harness;
  if (!StartRemoteHarness(&harness)) {
    TearDownRemote(&harness);
    return;
  }

  auto decoder_b = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_b, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.b.client, "peer-b", "cred-b", decoder_b.get(),
                                     harness.state_b.get(), std::string()));
    (void)Spawn(harness.thread.loop(),
                WaitForDeliver(harness.b.client, decoder_b.get(), harness.state_b.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->joined.load() == 1; }));

  // 重启前的一次跨节点扇出：基线。
  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string("before")));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->join_code, 0u);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->deliver_wait_done.load() == 1; }));
  CHECK_EQ(harness.state_b->deliver_body, std::string("before"));

  // node-a 滚动下线：排空必须干净（它名下没有 peer 的路由，stale_routes 必须是 0）。
  auto outcome = std::make_shared<StopOutcome>();
  harness.thread.RunInLoopSync([&harness, outcome]() {
    (void)Spawn(harness.thread.loop(), RunDaemonStop(harness.daemon_a, outcome.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome->done.load() == 1; }, 10s));
  CHECK_EQ(outcome->status.load(), 0);
  CHECK_TRUE(outcome->report.emptied);
  CHECK_FALSE(outcome->report.timed_out);
  CHECK_EQ(outcome->report.remaining.stale_routes, std::size_t{0});
  harness.thread.RunInLoopSync([&harness]() { harness.daemon_a.reset(); });

  // node-b 完全没被影响：连接还在、房间成员还在。
  CHECK_EQ(harness.daemon_b->access().stats().active, std::size_t{1});
  CHECK_EQ(harness.directory->member_total(), 1u);

  // node-a 带着同一个 node_id 起回来（同一套 bus / directory / routes）。
  bool restarted = false;
  harness.thread.RunInLoopSync([&harness, &restarted]() {
    auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
    authenticator->AddPeer("peer-a", "cred-a");
    authenticator->AddPeer("peer-b", "cred-b");
    auto created = UvppdDaemon::Create(harness.thread.loop(),
                                      RemoteOptions("node-a", harness, false), authenticator);
    if (!created) return;
    harness.daemon_a = *created;
    (void)Spawn(harness.thread.loop(), [](std::shared_ptr<UvppdDaemon> self) -> Task<void> {
      (void)co_await self->Start();
      co_return;
    }(harness.daemon_a));
    restarted = true;
  });
  CHECK_TRUE(restarted);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.daemon_a->health().serving; }));

  // 重连一条新连接（同一个 node、新的 socket）并再扇出一次。
  harness.thread.RunInLoopSync([&harness]() {
    harness.a = MockStream::CreatePair(harness.thread.loop());
    (void)Spawn(harness.thread.loop(), harness.daemon_a->AcceptStream(w::TransportType::kTlsTcp,
                                                                     harness.a.server));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.daemon_a->access().stats().active == 1; }));

  auto state_b_after = std::make_shared<ClientState>();
  // `WaitForDeliver` 用一个 `joined` 门等人先建好房间成员关系；peer-b 的连接从上一阶段
  // 一直活着、早已 joined，这里直接把门打开（不是"假装 joined"，是那条连接确实已入房）。
  state_b_after->joined = 1;
  auto state_a_after = std::make_shared<ClientState>();
  auto decoder_a_after = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_b, decoder_a_after, state_b_after, state_a_after,
                                &harness]() {
    (void)Spawn(harness.thread.loop(),
                WaitForDeliver(harness.b.client, decoder_b.get(), state_b_after.get()));
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a_after.get(),
                                     state_a_after.get(), std::string("after")));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state_a_after->done.load() == 1; }, 10s));
  CHECK_EQ(state_a_after->status.load(), 0);
  CHECK_EQ(state_a_after->join_code, 0u);
  CHECK_EQ(state_a_after->announce_type, static_cast<int>(PacketType::kAck));
  // 目录是共享的，重启后仍然是 2 人：说明重连的 peer-a 重新进了房间，没有残留旧成员。
  CHECK(state_a_after->announce_message.find("members=2") != std::string::npos);
  CHECK(state_a_after->announce_message.find("delivered=1") != std::string::npos);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state_b_after->deliver_wait_done.load() == 1; },
                                10s));
  CHECK_EQ(state_b_after->deliver_body, std::string("after"));
  CHECK_EQ(state_b_after->deliver_target, std::string("peer-b"));
  // 再确认一次：node-b 的连接从头到尾没被换过（不是"断掉又连上"）。
  CHECK_EQ(harness.daemon_b->access().stats().active, std::size_t{1});

  TearDownRemote(&harness);
}

// ---------------------------------------------------------------------------
// 故障注入矩阵 第三格：房间成员的节点已经没了（路由被 TTL 清掉 / 节点猝死）
// ---------------------------------------------------------------------------
//
// 这时扇出**必须**安静地降级成 offline 并照常回 Ack：卡住或报错都会让发送方挂在这里，
// 而它其实没有任何可做的动作。判据是 `uvppd_remote_room_fanout_offline` 涨、
// `delivered=0`、且 announce 仍然拿到 Ack。

UVPP_TEST(uvppd_remote_rooms, announce_to_a_member_without_route_reports_offline) {
  RemoteHarness harness;
  if (!StartRemoteHarness(&harness)) {
    TearDownRemote(&harness);
    return;
  }

  auto decoder_b = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_b, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.b.client, "peer-b", "cred-b", decoder_b.get(),
                                     harness.state_b.get(), std::string()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->joined.load() == 1; }));
  CHECK_EQ(harness.state_b->join_code, 0u);

  // peer-b 所在的节点"消失"：路由被 TTL 清掉（或它被 kill -9 之后没人删）。
  CHECK_TRUE(harness.routes->RemoveRoute("peer-b"));

  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string("orphan")));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->status.load(), 0);
  CHECK_EQ(harness.state_a->announce_type, static_cast<int>(PacketType::kAck));
  CHECK(harness.state_a->announce_message.find("members=2") != std::string::npos);
  CHECK(harness.state_a->announce_message.find("delivered=0") != std::string::npos);

  const std::string metrics = harness.daemon_a->MetricsText();
  CHECK(metrics.find("uvppd_remote_room_fanout_offline 1") != std::string::npos);
  CHECK(metrics.find("uvppd_remote_room_fanout_delivered 0") != std::string::npos);
  // 没有往任何节点发帧——"查不到路由"不该变成"发到一个猜出来的地址"。
  CHECK(metrics.find("uvppd_push_frames_sent 0") != std::string::npos);

  TearDownRemote(&harness);
}

UVPP_TEST(uvppd_remote_rooms, local_rooms_and_remote_rooms_are_mutually_exclusive) {
  LoopThread thread("uvpp.app.uvppd.remote_rooms.conflict");
  CHECK_EQ(thread.Start(), 0);
  RemoteHarness harness;
  bool rejected = false;
  thread.RunInLoopSync([&]() {
    auto created = UvppdDaemon::Create(thread.loop(), RemoteOptions("node-a", harness, true));
    rejected = !created && created.error() == UV_EINVAL;
  });
  CHECK_TRUE(rejected);
  thread.Stop();
}

UVPP_TEST(uvppd_remote_rooms, remote_rooms_require_bus_routes_and_directory) {
  LoopThread thread("uvpp.app.uvppd.remote_rooms.missing");
  CHECK_EQ(thread.Start(), 0);
  RemoteHarness harness;
  bool missing_bus = false;
  bool missing_routes = false;
  bool missing_directory = false;
  thread.RunInLoopSync([&]() {
    UvppdOptions no_bus = RemoteOptions("node-a", harness, false);
    no_bus.remote_rooms->bus = nullptr;
    auto created = UvppdDaemon::Create(thread.loop(), std::move(no_bus));
    missing_bus = !created && created.error() == UV_EINVAL;

    UvppdOptions no_routes = RemoteOptions("node-a", harness, false);
    no_routes.remote_rooms->routes = nullptr;
    auto created_routes = UvppdDaemon::Create(thread.loop(), std::move(no_routes));
    missing_routes = !created_routes && created_routes.error() == UV_EINVAL;

    UvppdOptions no_directory = RemoteOptions("node-a", harness, false);
    no_directory.remote_rooms->directory = nullptr;
    auto created_directory = UvppdDaemon::Create(thread.loop(), std::move(no_directory));
    missing_directory = !created_directory && created_directory.error() == UV_EINVAL;
  });
  CHECK_TRUE(missing_bus);
  CHECK_TRUE(missing_routes);
  CHECK_TRUE(missing_directory);
  thread.Stop();
}

UVPP_TEST(uvppd_rooms, announce_fans_out_to_room_members_over_push_deliver) {
  Harness harness;
  if (!StartHarness(&harness)) {
    TearDown(&harness);
    return;
  }

  // B 先进房并停在读循环里等下行；A 随后进房并 announce——顺序反过来会测不到扇出。
  auto decoder_b = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_b, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.b.client, "peer-b", "cred-b", decoder_b.get(),
                                     harness.state_b.get(), std::string()));
    (void)Spawn(harness.thread.loop(),
                WaitForDeliver(harness.b.client, decoder_b.get(), harness.state_b.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->joined.load() == 1; }));

  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string("hello-room")));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->status.load(), 0);
  CHECK_EQ(harness.state_a->register_type, static_cast<int>(PacketType::kRegisterResponse));
  CHECK_EQ(harness.state_a->join_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state_a->join_code, 0u);
  CHECK_EQ(harness.state_a->announce_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state_a->announce_code, 0u);
  // Ack.message 是扇出计数：房间里 2 人，除发送者外 1 个目标且在线。
  CHECK(harness.state_a->announce_message.find("members=2") != std::string::npos);
  CHECK(harness.state_a->announce_message.find("delivered=1") != std::string::npos);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_b->deliver_wait_done.load() == 1; }));
  CHECK_EQ(harness.state_b->status.load(), 0);
  CHECK_EQ(harness.state_b->deliver_type, static_cast<int>(PacketType::kPushDeliver));
  CHECK_EQ(harness.state_b->deliver_target, std::string("peer-b"));
  CHECK_EQ(harness.state_b->deliver_body, std::string("hello-room"));
  CHECK_EQ(harness.state_b->deliver_room, std::string("room-1"));

  const std::string metrics = harness.daemon->MetricsText();
  CHECK(metrics.find("uvppd_room_members 2") != std::string::npos);
  CHECK(metrics.find("uvppd_room_join_duplicates 0") != std::string::npos);
  CHECK(metrics.find("uvppd_room_announces 1") != std::string::npos);
  CHECK(metrics.find("uvppd_room_fanout_delivered 1") != std::string::npos);

  TearDown(&harness);
}

UVPP_TEST(uvppd_rooms, room_frames_never_reach_the_business_hook) {
  Harness harness;
  if (!StartHarness(&harness)) {
    TearDown(&harness);
    return;
  }
  // 这个 daemon 没装 `on_tenant_message`：房间消息若走业务钩子就会吃到
  // "tenant message not handled here"，所以"进房成功"本身就证明它没走那条路。
  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK_EQ(harness.state_a->status.load(), 0);
  CHECK_EQ(harness.state_a->join_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state_a->join_code, 0u);
  TearDown(&harness);
}

UVPP_TEST(uvppd_rooms, closing_a_connection_evicts_its_memberships) {
  Harness harness;
  if (!StartHarness(&harness)) {
    TearDown(&harness);
    return;
  }
  auto decoder_a = std::make_shared<w::FrameDecoder>(w::TransportType::kTlsTcp);
  harness.thread.RunInLoopSync([decoder_a, &harness]() {
    (void)Spawn(harness.thread.loop(),
                JoinAndMaybeAnnounce(harness.a.client, "peer-a", "cred-a", decoder_a.get(),
                                     harness.state_a.get(), std::string()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.state_a->done.load() == 1; }));
  CHECK(harness.daemon->MetricsText().find("uvppd_room_members 1") != std::string::npos);

  harness.thread.RunInLoopSync([&]() {
    harness.daemon->access().Close();
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness.daemon->access().stats().active == 0; }));
  const bool evicted = uvpp_test::WaitFor([&]() {
    return harness.daemon->MetricsText().find("uvppd_room_members 0") != std::string::npos;
  });
  CHECK_TRUE(evicted);
  CHECK(harness.daemon->MetricsText().find("uvppd_room_members_evicted 1") != std::string::npos);
  TearDown(&harness);
}
