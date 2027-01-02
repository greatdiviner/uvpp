// v5.100.0: Access session plane (PLAN-SIGNALING §14 L3).
//
// 覆盖：
//   1. 三阶段全流程：Handshake → Register → Heartbeat，身份绑定、会话记录只存
//      token SHA-256、`sig:session:{hex}` 键名；
//   2. `client_register_id` 重复 Register 幂等；有效 session_token 续期轮换并让旧
//      token 失效；
//   3. session_token 过期返回 2006，篡改/畸形返回 2005，credential 重新注册成功；
//   4. 9 个错误码路径：1001/1002/2001/2002/2003/2004/2005/2006/4001。

#include <uvpp/uvpp.h>

#include <uvpp/core/hash.h>

#include "test_framework.h"
#include "test_support.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::hash::Algorithm;
using uvpp::signaling::AccessAuthDecision;
using uvpp::signaling::AccessConnection;
using uvpp::signaling::AccessConnectionSession;
using uvpp::signaling::AccessOptions;
using uvpp::signaling::AccessPeerAuthenticator;
using uvpp::signaling::AccessSessionKeys;
using uvpp::signaling::AccessSessionOptions;
using uvpp::signaling::AccessSessionRecord;
using uvpp::signaling::AccessSessionService;
using uvpp::signaling::AccessSessionStats;
using uvpp::signaling::AccessServer;
using uvpp::signaling::MemoryAccessPeerAuthenticator;
using uvpp::signaling::MemoryAccessSessionStore;
using namespace uvpp::signaling::wire;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.signal.access_session") {}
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

std::string Sha256Hex(std::string_view text) {
  const auto* data = reinterpret_cast<const std::byte*>(text.data());
  auto digest = uvpp::hash::Digest(Algorithm::kSha256,
                                   std::span<const std::byte>(data, text.size()));
  if (!digest) {
    return {};
  }
  const auto* bytes = reinterpret_cast<const std::byte*>(digest->data());
  return uvpp::hash::ToHex(std::span<const std::byte>(bytes, digest->size()));
}

Packet BasePacket(PacketType type, const std::string& request_id,
                           std::uint32_t version = kProtocolVersion) {
  Packet packet;
  packet.header.version = version;
  packet.header.type = type;
  packet.header.packet_id = 1;
  packet.header.request_id = request_id;
  packet.header.payload_encoding = kPayloadProtobuf;
  return packet;
}

Packet MakeHandshakePacket(const std::string& request_id,
                                    const std::string& nonce = "client-nonce") {
  HandshakeRequest request;
  request.client_version = 20261230;
  request.platform = "android";
  request.device_id = "device-1";
  request.supported_transports = 1u | 2u | 4u;
  request.network_type = "wifi";
  request.client_time_ms = 1700000000000;
  request.nonce = nonce;
  request.supported_compressions = {"gzip", "zstd"};
  auto payload = EncodeHandshakeRequest(request);
  Packet packet = BasePacket(PacketType::kHandshakeRequest, request_id);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet MakeRegisterPacket(const std::string& request_id,
                                   const std::string& peer_id,
                                   const std::string& credential,
                                   const std::string& session_token,
                                   const std::string& client_register_id,
                                   const std::string& device_id = "device-1") {
  RegisterRequest request;
  request.peer_id = peer_id;
  request.credential = credential;
  request.session_token = session_token;
  request.last_seq = 0;
  request.client_register_id = client_register_id;
  request.client_version = 20261230;
  request.platform = "android";
  request.region = "cn-xa";
  request.isp = "cmcc";
  request.device_id = device_id;
  request.ext["mode"] = "test";
  auto payload = EncodeRegisterRequest(request);
  Packet packet = BasePacket(PacketType::kRegisterRequest, request_id);
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Packet MakeHeartbeatPacket(const std::string& request_id, std::uint64_t last_seq,
                                    std::uint32_t queue_depth,
                                    std::uint64_t session_id = 0) {
  HeartbeatRequest request;
  request.client_time_ms = 1700000000123;
  request.last_seq = last_seq;
  request.send_queue_depth = queue_depth;
  auto payload = EncodeHeartbeatRequest(request);
  Packet packet = BasePacket(PacketType::kHeartbeatRequest, request_id);
  packet.header.session_id = session_id;
  packet.payload = payload ? *payload : std::string();
  return packet;
}

Task<Result<Packet>> ReadPacket(std::shared_ptr<Stream> stream, FrameDecoder* decoder) {
  for (;;) {
    auto next = decoder->Next();
    if (!next) co_return uvpp::Error(next.error());
    if (next->has_value()) {
      auto packet = DecodePacket(**next);
      if (!packet) co_return uvpp::Error(packet.error());
      co_return *packet;
    }
    auto chunk = co_await stream->Read();
    if (!chunk) co_return uvpp::Error(chunk.error());
    auto appended = decoder->Append(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(chunk->data()), chunk->size()));
    if (!appended) co_return uvpp::Error(appended.error());
  }
}

Task<void> ServeTask(std::shared_ptr<AccessServer> server) {
  (void)co_await server->Serve();
  co_return;
}

Task<void> AcceptTask(std::shared_ptr<AccessServer> server, std::shared_ptr<Stream> stream) {
  (void)co_await server->AcceptStream(TransportType::kTlsTcp, std::move(stream));
  co_return;
}

Task<void> ExchangeTask(std::shared_ptr<Stream> client, FrameDecoder* decoder,
                        Packet packet, Packet* reply,
                        uvpp_test::Cell<int>* done, uvpp_test::Cell<int>* error) {
  auto encoded = EncodeFramedPacket(TransportType::kTlsTcp, packet);
  if (!encoded) {
    *error = static_cast<int>(encoded.error());
    *done = 1;
    co_return;
  }
  auto wrote = co_await client->Write(*encoded);
  if (!wrote) {
    *error = wrote.error();
    *done = 1;
    co_return;
  }
  auto incoming = co_await ReadPacket(client, decoder);
  if (!incoming) {
    *error = incoming.error();
    *done = 1;
    co_return;
  }
  *reply = std::move(*incoming);
  *done = 1;
  co_return;
}

Task<void> DirectHandleTask(std::shared_ptr<AccessSessionService> service,
                            std::shared_ptr<AccessConnection> connection,
                            std::shared_ptr<Stream> client, FrameDecoder* decoder,
                            Packet packet, Packet* reply,
                            uvpp_test::Cell<int>* done, uvpp_test::Cell<int>* error) {
  co_await service->Handle(std::move(connection), std::move(packet));
  auto incoming = co_await ReadPacket(client, decoder);
  if (!incoming) {
    *error = incoming.error();
    *done = 1;
    co_return;
  }
  *reply = std::move(*incoming);
  *done = 1;
  co_return;
}

class Harness {
 public:
  Harness() = default;
  ~Harness() {
    if (started_) {
      thread_.RunInLoopSync([this]() {
        if (server_) {
          server_->Close();
        }
        if (client_) {
          client_->Close();
        }
      });
      thread_.Stop();
    }
  }

  bool Start(std::shared_ptr<AccessPeerAuthenticator> authenticator,
             AccessSessionOptions session_options,
             std::shared_ptr<MemoryAccessSessionStore> store = {}) {
    if (thread_.Start() != 0) {
      return false;
    }
    started_ = true;
    if (!store) {
      store = std::make_shared<MemoryAccessSessionStore>();
    }
    store_ = store;
    auto created = AccessSessionService::Create(thread_.loop(), std::move(session_options),
                                                std::move(authenticator), store_);
    if (!created) {
      return false;
    }
    service_ = *created;

    AccessOptions access_options;
    access_options.local_heartbeat = false;
    auto server = AccessServer::Create(thread_.loop(), access_options, service_->Handler());
    if (!server) {
      return false;
    }
    server_ = *server;

    thread_.RunInLoopSync([this]() {
      UVPP_GO(thread_.loop(), ServeTask(server_));
    });
    if (!uvpp_test::WaitFor([this]() { return server_->serving(); })) {
      return false;
    }

    auto pair = MockStream::CreatePair(thread_.loop());
    client_ = pair.client;
    server_stream_ = pair.server;
    thread_.RunInLoopSync([this]() {
      UVPP_GO(thread_.loop(), AcceptTask(server_, server_stream_));
    });
    return uvpp_test::WaitFor([this]() { return server_->connection_count() == 1; });
  }

  bool Exchange(const Packet& packet, Packet* reply) {
    op_done_ = 0;
    op_error_ = 0;
    reply_ = Packet{};
    thread_.RunInLoopSync([this, packet]() {
      UVPP_GO(thread_.loop(),
                    ExchangeTask(client_, &decoder_, packet, &reply_, &op_done_, &op_error_));
    });
    if (!uvpp_test::WaitFor([this]() { return op_done_.get() == 1; })) {
      return false;
    }
    if (op_error_.get() != 0) {
      return false;
    }
    *reply = reply_;
    return true;
  }

  bool DirectHandle(const Packet& packet, Packet* reply) {
    op_done_ = 0;
    op_error_ = 0;
    reply_ = Packet{};
    bool found = false;
    thread_.RunInLoopSync([this, packet, &found]() {
      auto connections = server_->connections().Snapshot();
      if (connections.empty()) {
        op_error_ = 1;
        op_done_ = 1;
        return;
      }
      found = true;
      UVPP_GO(thread_.loop(),
                    DirectHandleTask(service_, connections.front(), client_, &decoder_, packet,
                                     &reply_, &op_done_, &op_error_));
    });
    if (!found) {
      return false;
    }
    if (!uvpp_test::WaitFor([this]() { return op_done_.get() == 1; })) {
      return false;
    }
    if (op_error_.get() != 0) {
      return false;
    }
    *reply = reply_;
    return true;
  }

  std::uint64_t ConnectionId() {
    std::uint64_t id = 0;
    thread_.RunInLoopSync([this, &id]() {
      auto connections = server_->connections().Snapshot();
      if (!connections.empty()) {
        id = connections.front()->id();
      }
    });
    return id;
  }

  AccessConnectionSession SessionSnapshot() {
    AccessConnectionSession snapshot;
    const auto id = ConnectionId();
    thread_.RunInLoopSync([this, &snapshot, id]() {
      auto current = service_->Connection(id);
      if (current) {
        snapshot = *current;
      }
    });
    return snapshot;
  }

  std::pair<std::string, std::uint64_t> BoundIdentity() {
    std::pair<std::string, std::uint64_t> identity;
    thread_.RunInLoopSync([this, &identity]() {
      auto connections = server_->connections().Snapshot();
      if (!connections.empty()) {
        identity = {connections.front()->peer_id(), connections.front()->session_id()};
      }
    });
    return identity;
  }

  LoopFixture thread_;
  bool started_ = false;
  std::shared_ptr<AccessSessionService> service_;
  std::shared_ptr<MemoryAccessSessionStore> store_;
  std::shared_ptr<AccessServer> server_;
  std::shared_ptr<MockStream> client_;
  std::shared_ptr<MockStream> server_stream_;
  FrameDecoder decoder_{TransportType::kTlsTcp};
  uvpp_test::Cell<int> op_done_{0};
  uvpp_test::Cell<int> op_error_{0};
  Packet reply_;
};

class ScriptedAuthenticator final : public AccessPeerAuthenticator {
 public:
  explicit ScriptedAuthenticator(AccessAuthDecision decision) : decision_(std::move(decision)) {}
  Task<AccessAuthDecision> Authenticate(const RegisterRequest&, const Header&) override {
    co_return decision_;
  }

 private:
  AccessAuthDecision decision_;
};

// ---------------------------------------------------------------------------
// 1. 三阶段全流程
// ---------------------------------------------------------------------------

UVPP_TEST(access_session, three_phase_handshake_register_heartbeat) {
  auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
  const std::string peer_id = auth->AddPeer("peer-alpha", "secret-alpha");
  CHECK_EQ(peer_id, std::string("peer-alpha"));

  AccessSessionOptions options;
  options.heartbeat_interval = 15s;
  options.heartbeat_timeout = 45s;
  options.max_frame_bytes = 512 * 1024;
  options.supported_compressions = {"gzip", "zstd"};
  options.endpoint_list_version = 7;
  Endpoint endpoint;
  endpoint.endpoint_id = "edge-1";
  endpoint.host = "10.0.0.1";
  endpoint.port = 4433;
  endpoint.transport = TransportType::kQuic;
  options.endpoints = {endpoint};
  options.tenant_config["region"] = "cn-xa";

  Harness harness;
  CHECK_TRUE(harness.Start(auth, options));
  CHECK_TRUE(harness.store_ != nullptr);
  uvpp_test::LogCapture logs;

  Packet reply;
  CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kHandshakeResponse));
  CHECK_EQ(reply.header.request_id, std::string("hs-1"));
  CHECK_EQ(reply.header.version, kProtocolVersion);
  auto handshake = DecodeHandshakeResponse(reply.payload);
  CHECK_TRUE(handshake.has_value());
  CHECK_TRUE(handshake->server_version != 0);
  CHECK_EQ(handshake->heartbeat_interval_sec, std::uint32_t{15});
  CHECK_EQ(handshake->heartbeat_timeout_sec, std::uint32_t{45});
  CHECK_EQ(handshake->max_frame_bytes, std::uint32_t{512 * 1024});
  CHECK_EQ(handshake->server_nonce.size(), std::size_t{16});
  CHECK_FALSE(handshake->session_challenge.empty());
  CHECK_EQ(handshake->supported_compressions.size(), std::size_t{2});
  CHECK_EQ(handshake->supported_compressions[0], std::string("gzip"));

  CHECK_TRUE(harness.Exchange(MakeRegisterPacket("reg-1", peer_id, "secret-alpha", "", "reg-id-1"),
                              &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kRegisterResponse));
  auto registered = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(registered.has_value());
  CHECK_FALSE(registered->session_token.empty());
  CHECK_TRUE(registered->session_id != 0);
  CHECK_EQ(reply.header.session_id, registered->session_id);
  CHECK_EQ(registered->heartbeat_interval_sec, std::uint32_t{15});
  CHECK_EQ(registered->heartbeat_timeout_sec, std::uint32_t{45});
  CHECK_EQ(registered->endpoint_list_version, std::uint64_t{7});
  CHECK_EQ(registered->endpoints.size(), std::size_t{1});
  CHECK_EQ(registered->endpoints[0].endpoint_id, std::string("edge-1"));
  CHECK_FALSE(registered->resync_required);
  CHECK_EQ(registered->tenant_config.at("region"), std::string("cn-xa"));

  // 会话键与只存 SHA-256 的会话记录。
  const std::string expected_key = "sig:session:" + [&]() {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx",
                  static_cast<unsigned long long>(registered->session_id));
    return std::string(buf);
  }();
  CHECK_EQ(harness.service_->keys().Session(registered->session_id), expected_key);
  CHECK_TRUE(harness.store_->Contains(expected_key));
  auto record = harness.store_->Get(expected_key);
  CHECK_TRUE(record.has_value());
  CHECK_EQ(record->peer_id, peer_id);
  CHECK_EQ(record->session_id, registered->session_id);
  CHECK_EQ(record->token_hash.size(), std::size_t{64});
  CHECK_EQ(record->token_hash, Sha256Hex(registered->session_token));
  CHECK_TRUE(record->token_hash != registered->session_token);
  CHECK_TRUE(record->observed_name.find("mock") != std::string::npos ||
             !record->observed_name.empty());

  const auto session = harness.SessionSnapshot();
  CHECK_TRUE(session.handshaked);
  CHECK_TRUE(session.registered);
  CHECK_EQ(session.peer_id, peer_id);
  CHECK_EQ(session.session_id, registered->session_id);
  const auto identity = harness.BoundIdentity();
  CHECK_EQ(identity.first, peer_id);
  CHECK_EQ(identity.second, registered->session_id);

  CHECK_TRUE(harness.Exchange(MakeHeartbeatPacket("hb-1", 42, 7, registered->session_id),
                              &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kHeartbeatResponse));
  auto heartbeat = DecodeHeartbeatResponse(reply.payload);
  CHECK_TRUE(heartbeat.has_value());
  CHECK_EQ(heartbeat->server_seq, std::uint64_t{1});
  CHECK_EQ(heartbeat->heartbeat_interval_sec, std::uint32_t{15});
  CHECK_TRUE(heartbeat->server_time_ms != 0);

  const auto after_hb = harness.SessionSnapshot();
  CHECK_EQ(after_hb.last_seq, std::uint64_t{42});
  CHECK_EQ(after_hb.send_queue_depth, std::uint32_t{7});

  CHECK_TRUE(harness.Exchange(MakeHeartbeatPacket("hb-2", 43, 8, registered->session_id),
                              &reply));
  auto heartbeat2 = DecodeHeartbeatResponse(reply.payload);
  CHECK_TRUE(heartbeat2.has_value());
  CHECK_EQ(heartbeat2->server_seq, std::uint64_t{2});

  const AccessSessionStats stats = harness.service_->stats();
  CHECK_EQ(stats.handshakes, std::uint64_t{1});
  CHECK_EQ(stats.registers, std::uint64_t{1});
  CHECK_EQ(stats.sessions_issued, std::uint64_t{1});
  CHECK_EQ(stats.heartbeats, std::uint64_t{2});

  // 注册成功必须留一行 `signaling.register`：peer / session / 接入点条数 / 版本都要在。
  CHECK_EQ(logs.CountTag("signaling.register"), std::size_t{1});
  auto reg = logs.FirstTag("signaling.register");
  CHECK_TRUE(reg.has_value());
  if (reg) {
    CHECK_EQ(reg->message, "registered");
    bool peer_ok = false;
    bool endpoints_ok = false;
    bool version_ok = false;
    for (const auto& field : reg->fields) {
      if (field.key == "peer.id") peer_ok = (field.text == peer_id);
      if (field.key == "endpoint.count") endpoints_ok = (field.i64 == 1);
      if (field.key == "endpoint.version") version_ok = (field.i64 == 7);
    }
    CHECK_TRUE(peer_ok);
    CHECK_TRUE(endpoints_ok);
    CHECK_TRUE(version_ok);
  }
}

// ---------------------------------------------------------------------------
// 2. 重复 Register 幂等 + token 续期轮换
// ---------------------------------------------------------------------------

UVPP_TEST(access_session, idempotent_register_and_token_renewal) {
  auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
  const std::string peer_id = auth->AddPeer("peer-beta", "secret-beta");

  AccessSessionOptions options;
  options.session_token_ttl = 1h;
  options.session_token_renew_before = 2h;  // 有效 token 再次 Register 总是轮换

  Harness harness;
  CHECK_TRUE(harness.Start(auth, options));

  Packet reply;
  CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
  const Packet first_request =
      MakeRegisterPacket("reg-1", peer_id, "secret-beta", "", "register-dup-1");
  CHECK_TRUE(harness.Exchange(first_request, &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kRegisterResponse));
  auto first = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(first.has_value());
  const std::string first_token = first->session_token;
  const std::uint64_t session_id = first->session_id;

  // 相同 client_register_id 重复到达：回放同一响应，不新建会话。
  CHECK_TRUE(harness.Exchange(MakeRegisterPacket("reg-1-dup", peer_id, "secret-beta", "",
                                                 "register-dup-1"),
                              &reply));
  CHECK_EQ(reply.header.request_id, std::string("reg-1-dup"));
  auto duplicate = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(duplicate.has_value());
  CHECK_EQ(duplicate->session_id, session_id);
  CHECK_EQ(duplicate->session_token, first_token);
  AccessSessionStats stats = harness.service_->stats();
  CHECK_EQ(stats.idempotent_registers, std::uint64_t{1});
  CHECK_EQ(stats.sessions_issued, std::uint64_t{1});

  // 有效 session_token 再次 Register（新 client_register_id）触发轮换。
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-2", peer_id, "", first_token, "register-dup-2"), &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kRegisterResponse));
  auto renewed = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(renewed.has_value());
  CHECK_EQ(renewed->session_id, session_id);
  CHECK_TRUE(renewed->session_token != first_token);
  const std::string second_token = renewed->session_token;
  stats = harness.service_->stats();
  CHECK_EQ(stats.token_renewals, std::uint64_t{1});
  CHECK_EQ(stats.sessions_issued, std::uint64_t{1});

  const std::string key = harness.service_->keys().Session(session_id);
  auto record = harness.store_->Get(key);
  CHECK_TRUE(record.has_value());
  CHECK_EQ(record->token_hash, Sha256Hex(second_token));
  CHECK_TRUE(record->token_hash != Sha256Hex(first_token));

  // 旧 token 已轮换出去，再用返回 2005。
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-3", peer_id, "", first_token, "register-dup-3"), &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kError));
  auto old_error = DecodeError(reply.payload);
  CHECK_TRUE(old_error.has_value());
  CHECK_EQ(old_error->code, static_cast<std::uint32_t>(ErrorCode::kSessionInvalid));

  // 新 token 可以继续恢复（再次轮换）。
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-4", peer_id, "", second_token, "register-dup-4"), &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kRegisterResponse));
  auto third = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(third.has_value());
  CHECK_EQ(third->session_id, session_id);
  CHECK_TRUE(third->session_token != second_token);
  stats = harness.service_->stats();
  CHECK_EQ(stats.token_renewals, std::uint64_t{2});
}

// ---------------------------------------------------------------------------
// 3. token 过期 / 篡改 / 畸形
// ---------------------------------------------------------------------------

UVPP_TEST(access_session, expired_and_tampered_token_fall_back_to_credential) {
  auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
  const std::string peer_id = auth->AddPeer("peer-gamma", "secret-gamma");

  AccessSessionOptions options;
  options.session_token_ttl = 1h;
  options.session_token_renew_before = 10min;

  Harness harness;
  CHECK_TRUE(harness.Start(auth, options));

  Packet reply;
  CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
  CHECK_TRUE(harness.Exchange(MakeRegisterPacket("reg-1", peer_id, "secret-gamma", "",
                                                 "register-exp-1"),
                              &reply));
  auto initial = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(initial.has_value());
  const std::string token = initial->session_token;
  const std::uint64_t session_id = initial->session_id;

  // 篡改最后一个 hex 字符 → 摘要不匹配 2005。
  std::string tampered = token;
  tampered.back() = tampered.back() == '0' ? '1' : '0';
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-tampered", peer_id, "", tampered, "register-exp-2"), &reply));
  auto tampered_error = DecodeError(reply.payload);
  CHECK_TRUE(tampered_error.has_value());
  CHECK_EQ(tampered_error->code, static_cast<std::uint32_t>(ErrorCode::kSessionInvalid));

  // 畸形 token → 2005。
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-malformed", peer_id, "", "not-a-token", "register-exp-3"),
      &reply));
  auto malformed_error = DecodeError(reply.payload);
  CHECK_TRUE(malformed_error.has_value());
  CHECK_EQ(malformed_error->code, static_cast<std::uint32_t>(ErrorCode::kSessionInvalid));

  // 模拟 TTL 到期：把记录 expires_at_ms 归零 → 2006。
  const std::string key = harness.service_->keys().Session(session_id);
  auto record = harness.store_->Get(key);
  CHECK_TRUE(record.has_value());
  record->expires_at_ms = 0;
  harness.store_->Put(key, *record);
  CHECK_TRUE(harness.Exchange(
      MakeRegisterPacket("reg-expired", peer_id, "", token, "register-exp-4"), &reply));
  auto expired_error = DecodeError(reply.payload);
  CHECK_TRUE(expired_error.has_value());
  CHECK_EQ(expired_error->code, static_cast<std::uint32_t>(ErrorCode::kSessionExpired));

  // 用长期 credential 重新注册：签发新会话与新 token。
  CHECK_TRUE(harness.Exchange(MakeRegisterPacket("reg-reauth", peer_id, "secret-gamma", "",
                                                 "register-exp-5"),
                              &reply));
  CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
           static_cast<std::uint32_t>(PacketType::kRegisterResponse));
  auto reauth = DecodeRegisterResponse(reply.payload);
  CHECK_TRUE(reauth.has_value());
  CHECK_TRUE(reauth->session_id != 0);
  CHECK_TRUE(reauth->session_token != token);
  const AccessSessionStats stats = harness.service_->stats();
  CHECK_EQ(stats.error_session_invalid, std::uint64_t{2});
  CHECK_EQ(stats.error_session_expired, std::uint64_t{1});
  CHECK_EQ(stats.sessions_issued, std::uint64_t{2});
}

// ---------------------------------------------------------------------------
// 4. 九个错误码路径
// ---------------------------------------------------------------------------

UVPP_TEST(access_session, nine_error_code_paths) {
  // 1001 PROTOCOL_VERSION_UNSUPPORTED：直接向服务喂版本不符的包。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet bad = MakeHandshakePacket("hs-bad-version");
    bad.header.version = kProtocolVersion + 1;
    Packet reply;
    CHECK_TRUE(harness.DirectHandle(bad, &reply));
    CHECK_EQ(static_cast<std::uint32_t>(reply.header.type),
             static_cast<std::uint32_t>(PacketType::kError));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kProtocolVersionUnsupported));
    CHECK_EQ(harness.service_->stats().error_protocol_version, std::uint64_t{1});
  }

  // 1002 HANDSHAKE_FAILED：未 Handshake 直接 Register。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auth->AddPeer("peer-hs", "secret-hs");
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-no-handshake", "peer-hs", "secret-hs", "", "reg-1002"),
        &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kHandshakeFailed));
    CHECK_EQ(harness.service_->stats().error_handshake_failed, std::uint64_t{1});
  }

  // 2001 PEER_AUTH_FAILED：credential 不匹配。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auth->AddPeer("peer-auth", "right-secret");
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-auth", "peer-auth", "wrong-secret", "", "reg-2001"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kPeerAuthFailed));
    CHECK_EQ(harness.service_->stats().error_peer_auth_failed, std::uint64_t{1});
  }

  // 2002 PEER_ID_RETIRED。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auth->AddPeer("peer-retired", "secret");
    auth->RetirePeer("peer-retired");
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-retired", "peer-retired", "secret", "", "reg-2002"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kPeerIdRetired));
    CHECK_EQ(harness.service_->stats().error_peer_id_retired, std::uint64_t{1});
  }

  // 2003 PEER_RATE_LIMITED（带 retryable + retry_after_ms）。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auth->AddPeer("peer-limited", "secret");
    auth->RateLimitPeer("peer-limited", 1500);
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-limited", "peer-limited", "secret", "", "reg-2003"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kPeerRateLimited));
    CHECK_TRUE(error->retryable);
    CHECK_EQ(error->retry_after_ms, std::uint32_t{1500});
    CHECK_EQ(harness.service_->stats().error_peer_rate_limited, std::uint64_t{1});
  }

  // 2004 PEER_BANNED。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auth->AddPeer("peer-banned", "secret");
    auth->BanPeer("peer-banned");
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-banned", "peer-banned", "secret", "", "reg-2004"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kPeerBanned));
    CHECK_EQ(harness.service_->stats().error_peer_banned, std::uint64_t{1});
  }

  // 2005 SESSION_INVALID：畸形 session_token。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-invalid", "peer-x", "", "invalid-token", "reg-2005"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kSessionInvalid));
    CHECK_EQ(harness.service_->stats().error_session_invalid, std::uint64_t{1});
  }

  // 2006 SESSION_EXPIRED：会话记录存在、摘要匹配但 TTL 已过。
  {
    auto auth = std::make_shared<MemoryAccessPeerAuthenticator>();
    auto store = std::make_shared<MemoryAccessSessionStore>();
    const std::uint64_t sid = 0x1234;
    const std::string token = "0000000000001234." + std::string(64, 'a');
    AccessSessionRecord record;
    record.peer_id = "peer-expired";
    record.session_id = sid;
    record.token_hash = Sha256Hex(token);
    record.expires_at_ms = 0;
    store->Put("sig:session:0000000000001234", record);

    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options, store));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-expired", "peer-expired", "", token, "reg-2006"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kSessionExpired));
    CHECK_EQ(harness.service_->stats().error_session_expired, std::uint64_t{1});
  }

  // 4001 RATE_LIMITED：鉴权端口返回可重试限流。
  {
    AccessAuthDecision decision;
    decision.ok = false;
    decision.error = ErrorCode::kRateLimited;
    decision.message = "slow down";
    decision.retryable = true;
    decision.retry_after_ms = 250;
    auto auth = std::make_shared<ScriptedAuthenticator>(decision);
    AccessSessionOptions options;
    Harness harness;
    CHECK_TRUE(harness.Start(auth, options));
    Packet reply;
    CHECK_TRUE(harness.Exchange(MakeHandshakePacket("hs-1"), &reply));
    CHECK_TRUE(harness.Exchange(
        MakeRegisterPacket("reg-rate", "peer-any", "credential", "", "reg-4001"), &reply));
    auto error = DecodeError(reply.payload);
    CHECK_TRUE(error.has_value());
    CHECK_EQ(error->code, static_cast<std::uint32_t>(ErrorCode::kRateLimited));
    CHECK_TRUE(error->retryable);
    CHECK_EQ(error->retry_after_ms, std::uint32_t{250});
    CHECK_EQ(harness.service_->stats().error_rate_limited, std::uint64_t{1});
  }
}

}  // namespace
