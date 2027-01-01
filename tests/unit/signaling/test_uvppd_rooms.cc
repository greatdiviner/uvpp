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

void TearDown(Harness* harness) {
  harness->thread.RunInLoopSync([&]() {
    if (harness->daemon != nullptr) harness->daemon->access().Close();
  });
  harness->thread.Stop();
}

}  // namespace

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
