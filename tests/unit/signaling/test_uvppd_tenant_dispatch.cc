// uvpp - uvppd 租户上行消息分发的端到端测试（PLAN-SIGNALING §14 L9 第九片）。
//
// 与 `test_tenant_dispatch.cc` 的分工：那个文件断言纯函数（解码 + 回包映射），这个文件走
// 真链路——`MockStream` → `AcceptStream` → 会话层 Handshake/Register → 租户包 → `Ack`，
// 验的是「`HandlePacket` 对 `kTenantMessage` 不再下沉会话层」这条接线本身。
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/signaling/uvppd_daemon.h>

#include "test_framework.h"
#include "test_support.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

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
using uvpp::signaling::AccessAuthDecision;
using uvpp::signaling::AccessPeerAuthenticator;
using uvpp::signaling::MemoryAccessPeerAuthenticator;
using uvpp::signaling::UvppdDaemon;
using uvpp::signaling::UvppdOptions;
using w::Packet;
using w::PacketType;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.app.uvppd.tenant") {}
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

Packet BasePacket(PacketType type, std::string request_id, std::uint64_t packet_id) {
  Packet packet;
  packet.header.version = w::kProtocolVersion;
  packet.header.type = type;
  packet.header.packet_id = packet_id;
  packet.header.request_id = std::move(request_id);
  packet.header.payload_encoding = w::kPayloadProtobuf;
  return packet;
}

Packet HandshakePacket() {
  w::HandshakeRequest request;
  request.client_version = 20261231;
  request.platform = "linux";
  request.device_id = "device-tenant";
  request.supported_transports = 1u | 2u | 4u;
  request.network_type = "wifi";
  request.client_time_ms = 1700000000000;
  request.nonce = "tenant-nonce";
  auto payload = w::EncodeHandshakeRequest(request);
  Packet packet = BasePacket(PacketType::kHandshakeRequest, "hs-1", 1);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet RegisterPacket(std::string request_id, std::string client_register_id) {
  w::RegisterRequest request;
  request.peer_id = "peer-test";
  request.credential = "credential-1";
  request.session_token = "";
  request.last_seq = 0;
  request.client_register_id = std::move(client_register_id);
  request.client_version = 20261231;
  request.platform = "linux";
  request.region = "cn-xa";
  request.isp = "cmcc";
  request.device_id = "device-tenant";
  auto payload = w::EncodeRegisterRequest(request);
  Packet packet = BasePacket(PacketType::kRegisterRequest, std::move(request_id), 2);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet TenantPacketAt(std::string request_id, std::string client_msg_id, std::uint64_t seq,
                      std::uint64_t packet_id) {
  w::TenantPacket tenant;
  tenant.header.tenant_id = "tenant-a";
  tenant.header.app_id = "app-a";
  tenant.header.tenant_msg_type = "chat.send";
  tenant.header.tenant_seq = seq;
  tenant.header.client_msg_id = std::move(client_msg_id);
  tenant.header.version = 1;
  tenant.payload = "hello";

  auto payload = w::EncodeTenantPacket(tenant);
  Packet packet = BasePacket(PacketType::kTenantMessage, std::move(request_id), packet_id);
  packet.header.tenant_id = "tenant-a";
  packet.header.app_id = "app-a";
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Task<Result<Packet>> ReadPacket(std::shared_ptr<Stream> stream, w::FrameDecoder* decoder) {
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

Task<Result<void>> Send(std::shared_ptr<Stream> stream, const Packet& packet) {
  auto encoded = w::EncodeFramedPacket(w::TransportType::kTlsTcp, packet);
  if (!encoded) co_return Error(encoded.error());
  auto written = co_await stream->Write(*encoded);
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

struct TenantState {
  std::atomic<int> done{0};
  std::atomic<int> status{0};
  int handshake_type = -1;
  int register_type = -1;
  int tenant_type = -1;
  std::string ack_message;
  std::string ack_request_id;
  std::uint32_t ack_code = 999;
  std::uint32_t error_code = 0;
  bool error_retryable = false;
  int handler_calls = 0;
};

/// 完成 Handshake → Register 后发 `packets` 里每个租户包并各读一个回包。
Task<void> TenantClient(std::shared_ptr<Stream> client, const std::vector<Packet>& packets,
                        TenantState* state) {
  w::FrameDecoder decoder(w::TransportType::kTlsTcp);

  auto sent = co_await Send(client, HandshakePacket());
  if (!sent) {
    state->status = sent.error();
    state->done = 1;
    co_return;
  }
  auto handshake = co_await ReadPacket(client, &decoder);
  if (!handshake) {
    state->status = handshake.error();
    state->done = 1;
    co_return;
  }
  state->handshake_type = static_cast<int>(handshake->header.type);

  auto registered = co_await Send(client, RegisterPacket("reg-1", "reg-id-1"));
  if (!registered) {
    state->status = registered.error();
    state->done = 1;
    co_return;
  }
  auto register_reply = co_await ReadPacket(client, &decoder);
  if (!register_reply) {
    state->status = register_reply.error();
    state->done = 1;
    co_return;
  }
  state->register_type = static_cast<int>(register_reply->header.type);

  for (const auto& packet : packets) {
    auto ok = co_await Send(client, packet);
    if (!ok) {
      state->status = ok.error();
      state->done = 1;
      co_return;
    }
    auto reply = co_await ReadPacket(client, &decoder);
    if (!reply) {
      state->status = reply.error();
      state->done = 1;
      co_return;
    }
    state->tenant_type = static_cast<int>(reply->header.type);
    if (reply->header.type == PacketType::kAck) {
      auto ack = w::DecodeAck(reply->payload);
      if (ack) {
        state->ack_code = ack->code;
        state->ack_message = ack->message;
        state->ack_request_id = ack->request_id;
      }
    } else if (reply->header.type == PacketType::kError) {
      auto error = w::DecodeError(reply->payload);
      if (error) {
        state->error_code = error->code;
        state->error_retryable = error->retryable;
      }
    }
  }

  state->status = 0;
  state->done = 1;
  co_return;
}

UvppdOptions BaseOptions() {
  UvppdOptions options;
  options.node_id = "node-tenant";
  options.region = "cn-xa";
  options.install_signals = false;
  options.heartbeat_timeout = 5s;
  options.shutdown_grace = 200ms;
  return options;
}

std::shared_ptr<AccessPeerAuthenticator> MakeAuthenticator() {
  auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
  authenticator->AddPeer("peer-test", "credential-1");
  return authenticator;
}

struct Harness {
  LoopFixture thread;
  std::shared_ptr<UvppdDaemon> daemon;
  MockStream::Pair pair;
  std::shared_ptr<TenantState> state = std::make_shared<TenantState>();
};

/// 起 daemon + 一条已建连的 MockStream（还没做 Handshake/Register）。
bool StartHarness(Harness* harness, UvppdOptions options) {
  if (harness->thread.Start() != 0) return false;
  if (!harness->thread.RunInLoopSync([&]() {
        auto created = UvppdDaemon::Create(harness->thread.loop(), std::move(options),
                                           MakeAuthenticator());
        CHECK_TRUE(static_cast<bool>(created));
        if (created) harness->daemon = *created;
      })) {
    return false;
  }
  if (harness->daemon == nullptr) return false;
  harness->pair = MockStream::CreatePair(harness->thread.loop());
  harness->thread.RunInLoopSync([&]() {
    (void)Spawn(harness->thread.loop(),
                harness->daemon->AcceptStream(w::TransportType::kTlsTcp, harness->pair.server));
  });
  return uvpp_test::WaitFor([&]() { return harness->daemon->access().stats().active == 1; });
}

void RunClient(Harness* harness, const std::vector<Packet>& packets) {
  harness->thread.RunInLoopSync([&]() {
    (void)Spawn(harness->thread.loop(),
                TenantClient(harness->pair.client, packets, harness->state.get()));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return harness->state->done == 1; }));
}

void TearDown(Harness* harness) {
  harness->thread.RunInLoopSync([&]() {
    if (harness->daemon != nullptr) harness->daemon->access().Close();
  });
  harness->thread.Stop();
}

}  // namespace

UVPP_TEST(uvppd_tenant, dispatches_upstream_message_to_handler) {
  Harness harness;
  auto options = BaseOptions();
  options.on_tenant_message = [](std::shared_ptr<uvpp::signaling::AccessConnection>,
                                const w::TenantPacket& tenant) -> Task<Result<std::string>> {
    CHECK_EQ(tenant.header.client_msg_id, std::string("msg-1"));
    CHECK_EQ(tenant.payload, std::string("hello"));
    co_return std::string("processed");
  };
  if (!StartHarness(&harness, options)) {
    TearDown(&harness);
    return;
  }

  RunClient(&harness, {TenantPacketAt("t-1", "msg-1", 1, 3)});
  CHECK_EQ(harness.state->status.load(), 0);
  CHECK_EQ(harness.state->handshake_type, static_cast<int>(PacketType::kHandshakeResponse));
  CHECK_EQ(harness.state->register_type, static_cast<int>(PacketType::kRegisterResponse));
  CHECK_EQ(harness.state->tenant_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state->ack_code, 0u);
  CHECK_EQ(harness.state->ack_message, std::string("processed"));
  CHECK_EQ(harness.state->ack_request_id, std::string("t-1"));

  const std::string metrics = harness.daemon->MetricsText();
  CHECK(metrics.find("uvppd_tenant_dispatched 1") != std::string::npos);

  TearDown(&harness);
}

UVPP_TEST(uvppd_tenant, replays_duplicate_without_calling_handler_twice) {
  std::atomic<int> calls{0};
  Harness harness;
  auto options = BaseOptions();
  options.on_tenant_message = [&calls](std::shared_ptr<uvpp::signaling::AccessConnection>,
                                      const w::TenantPacket&) -> Task<Result<std::string>> {
    calls.fetch_add(1, std::memory_order_relaxed);
    co_return std::string("first-result");
  };
  if (!StartHarness(&harness, options)) {
    TearDown(&harness);
    return;
  }

  // 同一 client_msg_id + 同一 tenant_seq：命中幂等回放，handler 只该跑一次。
  RunClient(&harness, {TenantPacketAt("t-1", "msg-1", 1, 3),
                       TenantPacketAt("t-2", "msg-1", 1, 4)});
  CHECK_EQ(harness.state->status.load(), 0);
  CHECK_EQ(harness.state->tenant_type, static_cast<int>(PacketType::kAck));
  CHECK_EQ(harness.state->ack_message, std::string("first-result"));
  CHECK_EQ(calls.load(), 1);

  const std::string metrics = harness.daemon->MetricsText();
  CHECK(metrics.find("uvppd_tenant_duplicate 1") != std::string::npos);

  TearDown(&harness);
}

UVPP_TEST(uvppd_tenant, rejects_with_retryable_error_when_no_handler) {
  Harness harness;
  if (!StartHarness(&harness, BaseOptions())) {
    TearDown(&harness);
    return;
  }

  RunClient(&harness, {TenantPacketAt("t-1", "msg-1", 1, 3)});
  CHECK_EQ(harness.state->status.load(), 0);
  CHECK_EQ(harness.state->tenant_type, static_cast<int>(PacketType::kError));
  CHECK_TRUE(harness.state->error_retryable);
  CHECK_EQ(harness.state->error_code, static_cast<std::uint32_t>(w::ErrorCode::kUnspecified));

  const std::string metrics = harness.daemon->MetricsText();
  CHECK(metrics.find("uvppd_tenant_rejected 1") != std::string::npos);

  TearDown(&harness);
}
