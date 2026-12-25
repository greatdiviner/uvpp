// TURN 客户端：一个假服务器把 401 挑战、Allocate、Permission、ChannelBind、
// ChannelData 与 Data indication 都走一遍；外加纯函数的分帧、类型拼装与 ICE 候选桥接。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

// 一轮真实的登记/权限/通道往返需要 MESSAGE-INTEGRITY，而无 TLS 构型下面
// 摘要不可用（stun::LongTermSecret 直接 UV_ENOTSUP），所以只有类型与分帧
// 这两条纯函数的用例在所有构型里都跑。
using uvpp::turn::Class;
using uvpp::turn::Method;

#if defined(UVPP_HAS_TLS)

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::stun::Attribute;
using uvpp::stun::Message;
constexpr const char* kRealm = "uvpp.test";
constexpr const char* kUser = "alice";
constexpr const char* kPassword = "s3cr3t";

std::string U32(std::uint32_t value) {
  std::string bytes(4, '\0');
  bytes[0] = static_cast<char>((value >> 24) & 0xFF);
  bytes[1] = static_cast<char>((value >> 16) & 0xFF);
  bytes[2] = static_cast<char>((value >> 8) & 0xFF);
  bytes[3] = static_cast<char>(value & 0xFF);
  return bytes;
}

/// 一个够用的假 TURN 服务端：只做测试里会遇到的那几条路径。
struct FakeTurn {
  std::shared_ptr<uvpp::Udp> socket;
  Endpoint address;
  std::string username_value{kUser};
  std::string password_value{kPassword};
  const char* username() const { return username_value.c_str(); }
  const char* password() const { return password_value.c_str(); }
  Endpoint relayed = Endpoint::LoopbackIpv4(49152);

  int allocate_requests = 0;
  int refresh_requests = 0;
  int permission_requests = 0;
  int bind_requests = 0;
  int channel_datagrams = 0;
  int indications = 0;
  int unsigned_requests = 0;
  int rejected_integrity = 0;
  std::uint16_t last_channel = 0;
  std::string last_channel_payload;
  bool echo_channel_data = true;
  bool always_challenge = false;
};

void StartFakeTurn(LoopThread& thread, FakeTurn* turn) {
  thread.RunInLoopSync([&]() {
    int error = 0;
    turn->socket = uvpp::Udp::Create(thread.loop(), &error);
    if (!turn->socket) return;
    if (turn->socket->Bind(Endpoint::LoopbackIpv4(0)) != 0) return;
    turn->address = turn->socket->Local();

    uvpp::Udp* raw = turn->socket.get();
    turn->socket->RecvStart([turn, raw](int status, const Endpoint& from, std::string_view data) {
      if (status != 0) return;

      // 通道数据：4 字节头的通道号落在 0x4000 以上，和 STUN 类型不重叠。
      if (auto channel = uvpp::turn::ParseChannelData(data); channel) {
        ++turn->channel_datagrams;
        turn->last_channel = channel->channel;
        turn->last_channel_payload.assign(channel->payload.data(), channel->payload.size());
        if (turn->echo_channel_data) {
          // 假装对端立刻回了一句同样的话：客户端应把它解成"来自绑定对端"。
          raw->TrySend(from, uvpp::turn::EncodeChannelData(channel->channel, channel->payload));
        }
        return;
      }

      auto request = Message::Decode(data);
      if (!request) return;
      const std::uint16_t type = static_cast<std::uint16_t>(request->type());
      const Class cls = uvpp::turn::ClassOf(type);
      if (cls == Class::kIndication) {
        ++turn->indications;
        return;
      }
      if (cls != Class::kRequest) return;

      const Method method = uvpp::turn::MethodOf(type);
      const auto challenge = [&](int code) {
        Message reply(static_cast<uvpp::stun::MessageType>(
                          uvpp::turn::TypeOf(method, Class::kError)),
                      request->transaction());
        std::string value(4, '\0');
        value[2] = static_cast<char>((code / 100) & 0x07);
        value[3] = static_cast<char>(code % 100);
        reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kErrorCode), value);
        reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kRealm), kRealm);
        reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kNonce), "nonce-1");
        raw->TrySend(from, reply.Encode());
      };

      if (!request->has_message_integrity()) {
        ++turn->unsigned_requests;
        challenge(401);
        return;
      }
      if (turn->always_challenge) {
        challenge(401);
        return;
      }
      auto secret = uvpp::stun::LongTermSecret(turn->username(), kRealm, turn->password());
      if (!secret || !uvpp::stun::VerifyIntegrity(data, *secret)) {
        ++turn->rejected_integrity;
        challenge(401);
        return;
      }

      Message reply(static_cast<uvpp::stun::MessageType>(
                        uvpp::turn::TypeOf(method, Class::kSuccess)),
                    request->transaction());
      switch (method) {
        case Method::kAllocate: {
          ++turn->allocate_requests;
          auto relayed = uvpp::stun::EncodeXorAddress(turn->relayed, request->transaction());
          if (relayed) {
            reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kXorRelayedAddress),
                                  *relayed);
          }
          reply.SetXorMappedAddress(from);
          reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kLifetime), U32(600));
          break;
        }
        case Method::kRefresh: {
          ++turn->refresh_requests;
          const auto lifetime = request->raw(Attribute::kLifetime);
          reply.SetRawAttribute(static_cast<std::uint16_t>(Attribute::kLifetime),
                                lifetime ? std::string(*lifetime) : U32(600));
          break;
        }
        case Method::kCreatePermission:
          ++turn->permission_requests;
          break;
        case Method::kChannelBind:
          ++turn->bind_requests;
          break;
        default:
          break;
      }
      raw->TrySend(from, reply.Encode());
    });
  });
}

void StopFakeTurn(LoopThread& thread, FakeTurn* turn) {
  thread.RunInLoopSync([turn]() {
    if (turn->socket) turn->socket->Close();
  });
}

}  // namespace

#endif  // UVPP_HAS_TLS

// ---------------------------------------------------------------------------
// 1. 类型拼装与拆分：C1C0 的编码不是一个四段枚举
// ---------------------------------------------------------------------------
UVPP_TEST(turn, message_types_pack_the_class_into_bits_4_and_8) {
  CHECK_EQ(uvpp::turn::TypeOf(Method::kAllocate, Class::kRequest),
           static_cast<std::uint16_t>(0x0003));
  CHECK_EQ(uvpp::turn::TypeOf(Method::kAllocate, Class::kSuccess),
           static_cast<std::uint16_t>(0x0103));
  CHECK_EQ(uvpp::turn::TypeOf(Method::kAllocate, Class::kError),
           static_cast<std::uint16_t>(0x0113));
  CHECK_EQ(uvpp::turn::TypeOf(Method::kSend, Class::kIndication),
           static_cast<std::uint16_t>(0x0016));
  // RFC 5766 的经典例子：Binding request 0x0001 与 Send indication 0x0016 只差类位。
  CHECK_EQ(uvpp::turn::TypeOf(Method::kChannelBind, Class::kRequest),
           static_cast<std::uint16_t>(0x0009));

  for (const Method method : {Method::kAllocate, Method::kRefresh, Method::kSend, Method::kData,
                              Method::kCreatePermission, Method::kChannelBind}) {
    for (const Class cls :
         {Class::kRequest, Class::kIndication, Class::kSuccess, Class::kError}) {
      const std::uint16_t type = uvpp::turn::TypeOf(method, cls);
      CHECK_EQ(static_cast<int>(uvpp::turn::MethodOf(type)), static_cast<int>(method));
      CHECK_EQ(static_cast<int>(uvpp::turn::ClassOf(type)), static_cast<int>(cls));
    }
  }
}

// ---------------------------------------------------------------------------
// 2. ChannelData 分帧
// ---------------------------------------------------------------------------
UVPP_TEST(turn, channel_data_frames_and_rejects_garbage) {
  CHECK_TRUE(uvpp::turn::IsChannelNumber(0x4000));
  CHECK_TRUE(uvpp::turn::IsChannelNumber(0x7FFF));
  CHECK_TRUE(!uvpp::turn::IsChannelNumber(0x3FFF));
  CHECK_TRUE(!uvpp::turn::IsChannelNumber(0x8000));

  const std::string wire = uvpp::turn::EncodeChannelData(0x4001, "hello");
  CHECK_EQ(wire.size(), static_cast<std::size_t>(9));
  CHECK_EQ(static_cast<int>(static_cast<std::uint8_t>(wire[0])), 0x40);
  CHECK_EQ(static_cast<int>(static_cast<std::uint8_t>(wire[1])), 0x01);
  CHECK_EQ(static_cast<int>(static_cast<std::uint8_t>(wire[3])), 5);

  const auto parsed = uvpp::turn::ParseChannelData(wire);
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_EQ(parsed->channel, static_cast<std::uint16_t>(0x4001));
  CHECK_EQ(parsed->payload, std::string_view("hello"));

  // 空载荷是合法的（一个 4 字节的头）。
  const auto empty = uvpp::turn::ParseChannelData(uvpp::turn::EncodeChannelData(0x4002, ""));
  CHECK_TRUE(static_cast<bool>(empty));
  CHECK_EQ(empty->payload.size(), static_cast<std::size_t>(0));

  CHECK_EQ(uvpp::turn::ParseChannelData("abc").error(), UV_EPROTO);          // 不足 4 字节
  CHECK_EQ(uvpp::turn::ParseChannelData(std::string("\x00\x01\x00\x00", 4)).error(),
           UV_EPROTO);                                                       // 通道号越界
  CHECK_EQ(uvpp::turn::ParseChannelData(std::string("\x40\x01\x00\x08", 4)).error(),
           UV_EPROTO);                                                       // 长度超过实体
}

#if defined(UVPP_HAS_TLS)

// ---------------------------------------------------------------------------
// 3. 完整一轮：401 挑战 → Allocate → Permission → ChannelBind → 收发 → 续约 → 撤销
// ---------------------------------------------------------------------------
UVPP_TEST(turn, allocate_permission_channel_and_renewal) {
  LoopThread thread("uvpp.turn.full");
  CHECK_EQ(thread.Start(), 0);

  FakeTurn server;
  StartFakeTurn(thread, &server);
  CHECK_TRUE(server.address.valid());

  std::shared_ptr<uvpp::turn::Client> client;
  thread.RunInLoopSync([&]() {
    uvpp::turn::Options options;
    options.username = kUser;
    options.password = kPassword;
    options.timeout = 800ms;
    options.attempts = 2;
    auto created = uvpp::turn::Client::Create(thread.loop(), server.address, options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  const Endpoint peer = Endpoint::LoopbackIpv4(5000);
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<uvpp::turn::Allocation> allocation;
  uvpp_test::Guarded<uvpp::stun::RawDatagram> received;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::turn::Client* turn, Endpoint peer,
                              uvpp_test::Guarded<uvpp::turn::Allocation>* out,
                              uvpp_test::Guarded<uvpp::stun::RawDatagram>* got,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto allocated = co_await turn->Allocate();
      if (!allocated) {
        *result = allocated.error();
        co_return;
      }
      out->with([&](uvpp::turn::Allocation& slot) { slot = *allocated; });

      auto permission = co_await turn->CreatePermission({peer});
      if (!permission) {
        *result = permission.error();
        co_return;
      }
      auto bound = co_await turn->BindChannel(0x4001, peer);
      if (!bound) {
        *result = bound.error();
        co_return;
      }
      auto sent = co_await turn->Send(peer, "hello");
      if (!sent) {
        *result = sent.error();
        co_return;
      }
      auto datagram = co_await turn->Receive();
      if (!datagram) {
        *result = datagram.error();
        co_return;
      }
      got->with([&](uvpp::stun::RawDatagram& slot) { slot = std::move(*datagram); });
      *result = 0;
    }(client.get(), peer, &allocation, &received, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const uvpp::turn::Allocation got = allocation.with(
      [](const uvpp::turn::Allocation& slot) { return slot; });
  CHECK_TRUE(got.relayed == server.relayed);
  CHECK_TRUE(got.mapped.valid());
  CHECK_EQ(got.lifetime.count(), 600);

  CHECK_EQ(server.unsigned_requests, 1);   // 第一次匿名，拿 401
  CHECK_EQ(server.rejected_integrity, 0);  // 换到凭证之后必须验得过
  CHECK_EQ(server.allocate_requests, 1);
  CHECK_EQ(server.permission_requests, 1);
  CHECK_EQ(server.bind_requests, 1);
  CHECK_EQ(server.channel_datagrams, 1);   // 客户端发的这一条（回显是服务端自己发的）
  CHECK_EQ(static_cast<int>(server.last_channel), 0x4001);
  CHECK_EQ(server.last_channel_payload, std::string("hello"));

  const uvpp::stun::RawDatagram datagram =
      received.with([](const uvpp::stun::RawDatagram& slot) { return slot; });
  CHECK_TRUE(datagram.from == peer);       // 对端地址，不是 TURN 服务器
  CHECK_EQ(datagram.payload, std::string("hello"));

  // 通道绑定与续约间隔
  const auto channel = client->channel_for(peer);
  CHECK_TRUE(channel.has_value());
  CHECK_EQ(static_cast<int>(*channel), 0x4001);
  CHECK_EQ(client->RenewalInterval().count(), 300);  // 寿命的一半
  CHECK_EQ(client->stats().challenges, static_cast<std::uint64_t>(1));

  // Refresh + Deallocate
  uvpp_test::Cell<int> renewed{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::turn::Client* turn, uvpp_test::Cell<int>* result) -> Task<void> {
      auto refreshed = co_await turn->Refresh();
      if (!refreshed) {
        *result = refreshed.error();
        co_return;
      }
      if (refreshed->count() != 600) {
        *result = -2;
        co_return;
      }
      auto released = co_await turn->Deallocate();
      *result = released ? 0 : released.error();
    }(client.get(), &renewed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return renewed.get() != -1; }, 10s));
  CHECK_EQ(renewed.get(), 0);
  CHECK_EQ(server.refresh_requests, 2);  // Refresh + Deallocate 各一次
  CHECK_TRUE(!client->allocation().has_value());  // lifetime=0 等于把分配还回去

  StopFakeTurn(thread, &server);
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 口令不对：挑战永远不通过，报 UV_EACCES 而不是空成功
// ---------------------------------------------------------------------------
UVPP_TEST(turn, wrong_password_ends_as_access_denied) {
  LoopThread thread("uvpp.turn.denied");
  CHECK_EQ(thread.Start(), 0);

  FakeTurn server;
  server.always_challenge = true;  // 认证永远不过
  StartFakeTurn(thread, &server);

  std::shared_ptr<uvpp::turn::Client> client;
  thread.RunInLoopSync([&]() {
    uvpp::turn::Options options;
    options.username = kUser;
    options.password = "wrong";
    options.timeout = 500ms;
    options.attempts = 1;
    auto created = uvpp::turn::Client::Create(thread.loop(), server.address, options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::turn::Client* turn, uvpp_test::Cell<int>* result) -> Task<void> {
      auto allocated = co_await turn->Allocate();
      *result = allocated ? 0 : allocated.error();
    }(client.get(), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), UV_EACCES);
  CHECK_EQ(client->stats().last_error_code, 401);
  CHECK_EQ(client->stats().challenges, static_cast<std::uint64_t>(2));  // 匿名一次 + 错口令一次
  CHECK_TRUE(!client->allocation().has_value());

  StopFakeTurn(thread, &server);
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 没有绑定通道时走 Send indication（省不下 36 字节，但没有通道可用）
// ---------------------------------------------------------------------------
UVPP_TEST(turn, send_without_a_channel_uses_the_indication) {
  LoopThread thread("uvpp.turn.indication");
  CHECK_EQ(thread.Start(), 0);

  FakeTurn server;
  StartFakeTurn(thread, &server);

  std::shared_ptr<uvpp::turn::Client> client;
  thread.RunInLoopSync([&]() {
    uvpp::turn::Options options;
    options.username = kUser;
    options.password = kPassword;
    options.timeout = 800ms;
    auto created = uvpp::turn::Client::Create(thread.loop(), server.address, options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::turn::Client* turn, uvpp_test::Cell<int>* result) -> Task<void> {
      auto allocated = co_await turn->Allocate();
      if (!allocated) {
        *result = allocated.error();
        co_return;
      }
      auto sent = co_await turn->Send(Endpoint::LoopbackIpv4(6000), "ping");
      *result = sent ? 0 : sent.error();
    }(client.get(), &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);
  // 假服务器在 loop 线程上处理入站报文，`Send` 只保证交给了内核——先等它收到再断言。
  CHECK_TRUE(uvpp_test::WaitFor([&] { return server.indications >= 1; }, 5s));
  CHECK_EQ(server.indications, 1);
  CHECK_EQ(server.channel_datagrams, 0);
  CHECK_EQ(client->stats().indications, static_cast<std::uint64_t>(1));

  StopFakeTurn(thread, &server);
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 6. ICE 桥接：Allocator 给出一个合法 relay 候选，Agent 收下并如实记账
// ---------------------------------------------------------------------------
UVPP_TEST(turn, allocator_feeds_a_relay_candidate_to_ice) {
  LoopThread thread("uvpp.turn.ice");
  CHECK_EQ(thread.Start(), 0);

  FakeTurn server;
  StartFakeTurn(thread, &server);

  std::shared_ptr<uvpp::turn::Client> client;
  std::shared_ptr<uvpp::ice::Agent> agent;
  thread.RunInLoopSync([&]() {
    uvpp::turn::Options options;
    options.username = kUser;
    options.password = kPassword;
    options.timeout = 300ms;
    options.attempts = 1;
    auto created = uvpp::turn::Client::Create(thread.loop(), server.address, options);
    if (created) client = *created;
    uvpp::ice::AgentOptions ice_options;
    ice_options.local_ufrag = "local-ufrag";
    ice_options.local_password = "local-password";
    ice_options.remote_ufrag = "remote-ufrag";
    ice_options.remote_password = "remote-password";
    auto built = uvpp::ice::Agent::Create(thread.loop(), ice_options);
    if (built) agent = *built;
  });
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(agent != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<uvpp::ice::Candidate> candidate;
  // 分配器必须活在 agent 之后：`GatherRelay` 只存指针，数据面每次收发都回到它身上。
  // 放进协程里会变成一个悬垂栈地址（这也是 `RelayAllocator` 文档里那条约束的由来）。
  uvpp::turn::Allocator allocator(client);
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::turn::Allocator* relay, uvpp::ice::Agent* ice_agent,
                              uvpp_test::Guarded<uvpp::ice::Candidate>* out,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto relayed = co_await relay->AllocateRelay();
      if (!relayed) {
        *result = relayed.error();
        co_return;
      }
      out->with([&](uvpp::ice::Candidate& slot) { slot = *relayed; });
      auto added = co_await ice_agent->GatherRelay(*relay);
      *result = added ? 0 : added.error();
    }(&allocator, agent.get(), &candidate, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const uvpp::ice::Candidate relay = candidate.with(
      [](const uvpp::ice::Candidate& slot) { return slot; });
  CHECK_EQ(static_cast<int>(relay.type), static_cast<int>(uvpp::ice::CandidateType::kRelay));
  CHECK_TRUE(relay.address == server.relayed);
  CHECK_TRUE(relay.related == server.address);
  CHECK_TRUE(relay.base.valid());
  CHECK_TRUE(!relay.foundation.empty());

  // 收下一个 relay 候选，然后真的打一次：3.49 起中继是接通的数据面。
  CHECK_EQ(agent->local_candidates().size(), static_cast<std::size_t>(1));
  const auto added_remote = agent->AddRemoteCandidate(uvpp::ice::Candidate{
      uvpp::ice::CandidateType::kHost, Endpoint::LoopbackIpv4(9999), Endpoint(), Endpoint(), 1, 0,
      ""});
  CHECK_TRUE(static_cast<bool>(added_remote));
  uvpp_test::Cell<int> connect_status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::ice::Agent* ice_agent,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto pair = co_await ice_agent->Connect();
      *result = pair ? 0 : pair.error();
    }(agent.get(), &connect_status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connect_status.get() != -1; }, 10s));
  // 这里等的是"对端不回话"的超时，而不是"没有可检查的对"：检查真的从这条分配上
  // 发出去了。服务器侧的两个计数就是证据——先 CreatePermission，再一条 Send indication。
  CHECK_EQ(connect_status.get(), UV_ETIMEDOUT);
  // 一个假 TURN 服务器不会把数据转给对端，所以这次检查注定超时；要看的是"检查
  // 真的从分配上出去了"。每个事务都重发到 attempts 用尽，条数不固定——而且
  // 服务器在 loop 线程上计数，等它至少收到一条再比，别和它抢时序。
  CHECK_TRUE(uvpp_test::WaitFor([&] { return server.indications >= 1; }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return server.permission_requests >= 1; }, 5s));
  CHECK_EQ(server.permission_requests, 1);
  CHECK_TRUE(agent->stats().relay_checks >= 1);
  CHECK_EQ(agent->stats().relay_pairs_skipped, static_cast<std::uint64_t>(0));
  CHECK_TRUE(server.indications <= static_cast<int>(agent->stats().relay_checks));
  CHECK_TRUE(agent->relay_ready());

  StopFakeTurn(thread, &server);
  thread.RunInLoopSync([&]() { agent->Close(); });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_TLS
