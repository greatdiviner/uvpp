// Tests for store::redis Subscriber (任务书 §12、§18.7) + 订阅态 Connection 守卫。
//
// MockStream pairs on one LoopThread: the client end backs a Connection, the
// server end is driven directly by the test coroutine (Write frames / Read
// written commands via client->written()). CHECKs only on the test thread.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/store/redis/redis_subscriber.h>

#include <chrono>
#include <memory>
#include <string>
#include <utility>

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Task;
using uvpp::store::redis::Command;
using uvpp::store::redis::Connection;
using uvpp::store::redis::Message;
using uvpp::store::redis::Subscriber;
using uvpp_test::Cell;

std::string Bulk(std::string_view text) { return "$" + std::to_string(text.size()) + "\r\n" + std::string(text) + "\r\n"; }
std::string SubscribeFrame(std::string_view channel, int count) {
  return "*3\r\n" + Bulk("subscribe") + Bulk(channel) + ":" + std::to_string(count) + "\r\n";
}
std::string UnsubscribeFrame(std::string_view channel, int count) {
  return "*3\r\n" + Bulk("unsubscribe") + Bulk(channel) + ":" + std::to_string(count) + "\r\n";
}
std::string MessageFrame(std::string_view channel, std::string_view payload) {
  return "*3\r\n" + Bulk("message") + Bulk(channel) + Bulk(payload);
}
std::string PongFrame(std::string_view payload) { return "*2\r\n" + Bulk("pong") + Bulk(payload); }

struct Wire {
  MockStream::Pair pair;
  std::shared_ptr<Connection> conn;
  std::shared_ptr<Subscriber> sub;
  int create = 0;
  int handshake = 0;
  int subscribe = 0;
  int unsubscribe = 0;
  int ping = 0;
  int next = 0;
  int kind = -1;
  std::string channel;
  std::string payload;
  std::int64_t count = -1;
  bool healthy_after = false;
  bool subscribed_after = false;
  int execute = 0;
  int pipeline = 0;
  int reattach = 0;
  int bad_next = 0;
  int good_next_after_bad = 0;
  int timeout_next = 0;
  int recovered_next = 0;
  bool healthy_after_timeout = false;
  bool channel_cleared = false;
  std::string written;
};

Connection::Options FastOptions() {
  Connection::Options options;
  options.client_name.clear();  // Handshake sends nothing
  options.command_timeout = 300ms;
  return options;
}

Task<void> MakeSubscriber(Wire* wire, Loop* loop) {
  auto created = Connection::Create(wire->pair.client, FastOptions());
  if (!created) {
    wire->create = created.error();
    co_return;
  }
  wire->conn = *created;
  auto sub = co_await Subscriber::Create(wire->conn);
  if (!sub) {
    wire->handshake = sub.error();
    co_return;
  }
  wire->sub = *sub;
  wire->create = 0;
  wire->handshake = 0;
}

Task<void> CreateSecondConnection(Wire* first, MockStream::Pair second, Connection::Options options,
                                  std::shared_ptr<Connection>* out) {
  auto created = Connection::Create(second.client, options);
  if (!created) {
    first->create = created.error();
    co_return;
  }
  *out = *created;
}

UVPP_TEST(redis_subscriber, subscribe_writes_command_and_next_returns_confirmation) {
  LoopThread thread("uvpp.redis.sub1");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) {
      done = true;
      co_return;
    }
    auto ok = co_await wire.sub->Subscribe("foo");
    if (ok) wire.subscribe = 0; else wire.subscribe = ok.error();
    wire.subscribed_after = wire.sub->is_subscribed("foo");
    co_await wire.pair.server->Write(SubscribeFrame("foo", 1));
    auto next = co_await wire.sub->Next();
    if (!next) {
      wire.next = next.error();
    } else {
      wire.next = 0;
      wire.kind = static_cast<int>(next->kind);
      wire.channel = next->channel;
      wire.count = next->count;
    }
    wire.healthy_after = wire.conn->healthy();
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  wire.written = wire.pair.client->written();
  CHECK_EQ(wire.create, 0);
  CHECK_EQ(wire.handshake, 0);
  CHECK_EQ(wire.subscribe, 0);
  CHECK_TRUE(wire.subscribed_after);
  CHECK_EQ(wire.next, 0);
  CHECK_EQ(wire.kind, static_cast<int>(Message::Kind::kSubscribe));
  CHECK_EQ(wire.channel, std::string("foo"));
  CHECK_EQ(wire.count, std::int64_t{1});
  CHECK_TRUE(wire.healthy_after);
  // SUBSCRIBE foo 的 RESP2 字节完整写出。
  CHECK_EQ(wire.written, std::string("*2\r\n$9\r\nSUBSCRIBE\r\n$3\r\nfoo\r\n"));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, next_returns_message_payload) {
  LoopThread thread("uvpp.redis.sub2");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) { wire.next = wire.handshake; co_return; }
    auto ok = co_await wire.sub->Subscribe("foo");
    if (!ok) { wire.next = ok.error(); co_return; }
    co_await wire.pair.server->Write(SubscribeFrame("foo", 1));
    auto confirm = co_await wire.sub->Next();
    if (!confirm) { wire.next = confirm.error(); co_return; }
    co_await wire.pair.server->Write(MessageFrame("foo", "bar"));
    auto next = co_await wire.sub->Next();
    if (!next) {
      wire.next = next.error();
    } else {
      wire.next = 0;
      wire.kind = static_cast<int>(next->kind);
      wire.channel = next->channel;
      wire.payload = next->payload;
    }
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.next, 0);
  CHECK_EQ(wire.kind, static_cast<int>(Message::Kind::kMessage));
  CHECK_EQ(wire.channel, std::string("foo"));
  CHECK_EQ(wire.payload, std::string("bar"));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, execute_and_pipeline_fail_with_ebusy_in_subscriber_mode) {
  LoopThread thread("uvpp.redis.sub3");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) { wire.execute = wire.handshake; done = true; co_return; }
    const Command ping = Command::Of({"PING"});
    auto exec = co_await wire.conn->Execute(ping);
    wire.execute = exec ? 0 : exec.error();
    std::vector<Command> batch;
    batch.push_back(Command::Of({"PING"}));
    auto pipe = co_await wire.conn->Pipeline(batch);
    wire.pipeline = pipe ? 0 : pipe.error();
    wire.healthy_after = wire.conn->healthy();
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.execute, UV_EBUSY);
  CHECK_EQ(wire.pipeline, UV_EBUSY);
  CHECK_TRUE(wire.healthy_after);
  // 被拒绝的 Execute/Pipeline 一个字节都没写出去。
  CHECK_TRUE(wire.pair.client->written().empty());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, reattach_resends_every_subscribed_channel_on_new_connection) {
  LoopThread thread("uvpp.redis.sub4");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  auto second = MockStream::CreatePair(thread.loop());
  std::shared_ptr<uvpp::MockStream> second_server = second.server;
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) { wire.reattach = wire.handshake; done = true; co_return; }
    auto s1 = co_await wire.sub->Subscribe("foo");
    auto s2 = co_await wire.sub->Subscribe("bar");
    if (!s1 || !s2) { wire.reattach = 1; done = true; co_return; }
    std::shared_ptr<Connection> conn2;
    co_await CreateSecondConnection(&wire, second, FastOptions(), &conn2);
    if (!conn2) { wire.reattach = wire.create; done = true; co_return; }
    auto attached = co_await wire.sub->Reattach(conn2);
    wire.reattach = attached ? 0 : attached.error();
    if (attached) {
      // 推送从新连接读出，证明 conn_ 已切换。
      co_await second_server->Write(MessageFrame("bar", "v2"));
      auto next = co_await wire.sub->Next();
      if (next) {
        wire.next = 0;
        wire.kind = static_cast<int>(next->kind);
        wire.channel = next->channel;
        wire.payload = next->payload;
      } else {
        wire.next = next.error();
      }
    }
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.reattach, 0);
  CHECK_EQ(wire.next, 0);
  CHECK_EQ(wire.kind, static_cast<int>(Message::Kind::kMessage));
  CHECK_EQ(wire.channel, std::string("bar"));
  CHECK_EQ(wire.payload, std::string("v2"));
  // 新连接收到两条 SUBSCRIBE：foo 与 bar（std::set 字典序 foo < bar? "bar" < "foo"）。
  const std::string written2 = second.client->written();
  CHECK_EQ(written2, std::string("*2\r\n$9\r\nSUBSCRIBE\r\n$3\r\nbar\r\n*2\r\n$9\r\nSUBSCRIBE\r\n$3\r\nfoo\r\n"));
  CHECK_EQ(wire.sub->channel_count(), std::size_t{2});
  CHECK_TRUE(wire.sub->is_subscribed("foo"));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, next_returns_eof_after_disconnect) {
  LoopThread thread("uvpp.redis.sub5");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) { wire.next = wire.handshake; done = true; co_return; }
    auto ok = co_await wire.sub->Subscribe("foo");
    if (!ok) { wire.next = ok.error(); done = true; co_return; }
    co_await wire.pair.server->Write(SubscribeFrame("foo", 1));
    auto confirm = co_await wire.sub->Next();
    if (!confirm) { wire.next = confirm.error(); done = true; co_return; }
    co_await wire.pair.server->Shutdown();
    auto next = co_await wire.sub->Next();
    wire.next = next ? 1 : next.error();
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.next, UV_EOF);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, unsubscribe_ping_and_codec_edges) {
  LoopThread thread("uvpp.redis.sub6");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    co_await MakeSubscriber(&wire, thread.loop());
    if (!wire.sub) { wire.next = wire.handshake; done = true; co_return; }
    auto s = co_await wire.sub->Subscribe("foo");
    auto u = co_await wire.sub->Unsubscribe("foo");
    wire.unsubscribe = u ? 0 : u.error();
    wire.channel_cleared = wire.sub->channel_count() == 0;
    auto p = co_await wire.sub->Ping();
    wire.ping = p ? 0 : p.error();
    // 先喂一帧非规范数组：Next 返回 UV_EPROTO，连接仍健康。
    co_await wire.pair.server->Write("*2\r\n$7\r\nunknown\r\n:1\r\n");
    auto bad = co_await wire.sub->Next();
    wire.bad_next = bad ? 0 : bad.error();
    // 再喂合法 pong 帧：恢复正常读出。
    co_await wire.pair.server->Write(PongFrame("hi"));
    auto good = co_await wire.sub->Next();
    if (!good) {
      wire.good_next_after_bad = good.error();
    } else {
      wire.good_next_after_bad = 0;
      wire.kind = static_cast<int>(good->kind);
      wire.payload = good->payload;
    }
    wire.healthy_after = wire.conn->healthy();
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.unsubscribe, 0);
  CHECK_TRUE(wire.channel_cleared);
  CHECK_EQ(wire.ping, 0);
  CHECK_EQ(wire.bad_next, UV_EPROTO);
  CHECK_EQ(wire.good_next_after_bad, 0);
  CHECK_EQ(wire.kind, static_cast<int>(Message::Kind::kPong));
  CHECK_EQ(wire.payload, std::string("hi"));
  CHECK_TRUE(wire.healthy_after);
  const std::string written = wire.pair.client->written();
  CHECK_TRUE(written.find("UNSUBSCRIBE") != std::string::npos);
  CHECK_TRUE(written.find("PING") != std::string::npos);
  CHECK_TRUE(wire.subscribe == 0);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_subscriber, next_timeout_keeps_connection_and_half_frame_intact) {
  LoopThread thread("uvpp.redis.sub7");
  CHECK_EQ(thread.Start(), 0);
  Wire wire;
  Cell<bool> done{false};
  wire.pair = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), [&]() -> Task<void> {
    auto options = FastOptions();
    options.command_timeout = 30ms;
    auto created = Connection::Create(wire.pair.client, options);
    if (!created) { wire.create = created.error(); done = true; co_return; }
    wire.conn = *created;
    auto sub = co_await Subscriber::Create(wire.conn);
    if (!sub) { wire.handshake = sub.error(); done = true; co_return; }
    wire.sub = *sub;
    // 只喂半帧（前缀），Next 等剩余字节超时：返回 UV_ETIMEDOUT，不毒化连接。
    co_await wire.pair.server->Write("*3\r\n$7\r\nmessage\r\n$3\r\nfoo\r\n");
    auto timed_out = co_await wire.sub->Next();
    wire.timeout_next = timed_out ? 0 : timed_out.error();
    wire.healthy_after_timeout = wire.conn->healthy();
    // 补齐剩余字节：Reader 保留的半帧继续拼完整，下一次 Next 正常读出。
    co_await wire.pair.server->Write("$3\r\nbar\r\n");
    auto recovered = co_await wire.sub->Next();
    if (!recovered) {
      wire.recovered_next = recovered.error();
    } else {
      wire.recovered_next = 0;
      wire.kind = static_cast<int>(recovered->kind);
      wire.channel = recovered->channel;
      wire.payload = recovered->payload;
    }
    done = true;
    co_return;
  }());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5s));
  CHECK_EQ(wire.create, 0);
  CHECK_EQ(wire.handshake, 0);
  CHECK_EQ(wire.timeout_next, UV_ETIMEDOUT);
  CHECK_TRUE(wire.healthy_after_timeout);
  CHECK_EQ(wire.recovered_next, 0);
  CHECK_EQ(wire.kind, static_cast<int>(Message::Kind::kMessage));
  CHECK_EQ(wire.channel, std::string("foo"));
  CHECK_EQ(wire.payload, std::string("bar"));
  thread.Stop();
  thread.Join();
}

}  // namespace
