// Tests for store::redis Connection (任务书 §18.4) + Timeout + Dial/TLS wiring (T4/T6).
//
// MockStream (CreatePair on a LoopThread) supplies the wire and the scripted fake
// Redis server; real loopback TCP (and TLS when UVPP_TLS is on) covers Dial().
// CHECKs only run on the test thread: the framework reports failures by throwing,
// which must not happen inside a coroutine on the loop thread.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/store/redis/redis_timeout.h>
#include <uvpp/transport/tls.h>
#include <uvpp/transport/tcp_stream.h>

#if defined(UVPP_HAS_TLS)
#include "test_tls_certificate.h"
#endif

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpStream;
using uvpp::store::redis::Command;
using uvpp::store::redis::Connection;
using uvpp::store::redis::Reply;
using uvpp::store::redis::Timeout;
using uvpp_test::Cell;
using uvpp_test::Guarded;
using uvpp_test::Text;

static_assert(!std::is_copy_constructible_v<Command>, "Command views its own storage; copying would dangle");
static_assert(std::is_move_constructible_v<Command>, "Command must stay movable");

using Responder = std::function<std::string(std::string_view command)>;

Responder QueueResponder(std::shared_ptr<std::deque<std::string>> queue) {
  return [queue](std::string_view) -> std::string {
    if (queue->empty()) return std::string();  // hold: no reply yet
    std::string reply = std::move(queue->front());
    queue->pop_front();
    return reply;
  };
}

/// A fake Redis server on one end of a wire: read one command chunk, write the
/// scripted reply (nothing when the script is empty) and wait for the next one.
Task<void> FakeRedis(std::shared_ptr<Stream> server, Responder on_command, Text* received, Cell<bool>* done) {
  for (;;) {
    auto chunk = co_await server->Read();
    if (!chunk) break;
    if (chunk->empty()) continue;
    received->append(chunk->data(), chunk->size());
    std::string reply = on_command(*chunk);
    if (!reply.empty()) {
      auto written = co_await server->Write(reply);
      if (!written) break;
    }
  }
  *done = true;
}

struct Obs {
  int create = 0;
  int handshake = 0;
  int handshake2 = 0;
  int exec = 0;
  int exec2 = 0;
  int reply_type = -1;
  std::string reply_text;
  std::int64_t reply_int = 0;
  bool healthy = false;
  bool healthy_after = false;
  bool open = false;
  bool endpoint_valid = false;
  unsigned short endpoint_port = 0;
  std::uint32_t setname_failures = 0;
};

void RecordReply(Obs* obs, const Reply& reply) {
  obs->reply_type = static_cast<int>(reply.type());
  const std::string_view view = reply.View();
  if (view.empty()) {
    obs->reply_text.clear();
  } else {
    obs->reply_text.assign(view.data(), view.size());
  }
  obs->reply_int = reply.AsInt();
}

struct MockCtx {
  MockStream::Pair wire;
  std::shared_ptr<std::deque<std::string>> replies = std::make_shared<std::deque<std::string>>();
  Responder responder = QueueResponder(replies);
  Text received;
  Cell<bool> server_done{false};
  Cell<bool> done{false};
  Guarded<Obs> obs;

  explicit MockCtx(Loop* loop) : wire(MockStream::CreatePair(loop)) {}
};

template <class F>
void Update(MockCtx* ctx, F&& fn) {
  ctx->obs.with([&](Obs& obs) { fn(obs); });
}

void StartFakeServer(Loop* loop, MockCtx* ctx) {
  UVPP_GO(loop, FakeRedis(ctx->wire.server, ctx->responder, &ctx->received, &ctx->server_done));
}

// ---------------------------------------------------------------------------
// MockStream flows
// ---------------------------------------------------------------------------

Task<void> BasicFlow(MockCtx* ctx, uvpp::store::redis::Connection::Options options) {
  auto created = Connection::Create(ctx->wire.client, std::move(options));
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  auto handshake2 = co_await conn->Handshake();
  const Command cmd = Command::Of({"SET", "k", "v"});
  auto reply = co_await conn->Execute(cmd);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.handshake2 = handshake2 ? 0 : handshake2.error();
    obs.exec = reply ? 0 : reply.error();
    if (reply) RecordReply(&obs, *reply);
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
    obs.setname_failures = conn->setname_failures();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> HandshakeFlow(MockCtx* ctx, uvpp::store::redis::Connection::Options options) {
  auto created = Connection::Create(ctx->wire.client, std::move(options));
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  bool failed = !handshake;
  int after_error = 0;
  if (failed) {
    const Command ping = Command::Of({"PING"});
    auto after = co_await conn->Execute(ping);
    after_error = after ? 0 : after.error();
  }
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec2 = failed ? after_error : -1;
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
    obs.setname_failures = conn->setname_failures();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> BeforeHandshakeFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  const Command ping = Command::Of({"PING"});
  auto reply = co_await conn->Execute(ping);
  Update(ctx, [&](Obs& obs) {
    obs.exec = reply ? 0 : reply.error();
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> ReadChunkFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  ctx->wire.client->SetReadChunk(1);  // every Read() returns exactly one byte
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec = reply ? 0 : reply.error();
    if (reply) RecordReply(&obs, *reply);
    obs.healthy = conn->healthy();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> TransportFailFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  ctx->wire.client->FailNextRead(UV_ECONNRESET);
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd);
  const Command ping = Command::Of({"PING"});
  auto again = co_await conn->Execute(ping);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec = reply ? 0 : reply.error();
    obs.exec2 = again ? 0 : again.error();
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> TrailingBytesFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd);  // server answers with two frames
  const Command ping = Command::Of({"PING"});
  auto again = co_await conn->Execute(ping);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec = reply ? 0 : reply.error();
    obs.exec2 = again ? 0 : again.error();
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> FirstExecute(MockCtx* ctx, std::shared_ptr<Connection> conn) {
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd);
  Update(ctx, [&](Obs& obs) {
    obs.exec = reply ? 0 : reply.error();
    if (reply) RecordReply(&obs, *reply);
  });
}

Task<void> BusyFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  // Starts running inline and parks on the (unanswered) first GET.
  uvpp::JoinHandle first = uvpp::Spawn(ctx->wire.client->loop(), FirstExecute(ctx, conn));
  const Command second = Command::Of({"GET", "other"});
  auto busy = co_await conn->Execute(second);
  ctx->wire.client->Feed("+OK\r\n");  // the late reply for the first GET
  co_await first;
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec2 = busy ? 0 : busy.error();
    obs.healthy = conn->healthy();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> ExecuteOnCancel(MockCtx* ctx, std::shared_ptr<Connection> conn, uvpp::CancelToken token) {
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd, token);
  Update(ctx, [&](Obs& obs) { obs.exec = reply ? 0 : reply.error(); });
}

Task<void> CancelFlow(MockCtx* ctx) {
  auto created = Connection::Create(ctx->wire.client, uvpp::store::redis::Connection::Options{});
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  uvpp::CancelSource source(ctx->wire.client->loop());
  uvpp::JoinHandle pending = uvpp::Spawn(ctx->wire.client->loop(), ExecuteOnCancel(ctx, conn, source.Token()));
  source.Cancel();  // parent cancellation: not a timeout
  co_await pending;
  const Command ping = Command::Of({"PING"});
  auto again = co_await conn->Execute(ping);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec2 = again ? 0 : again.error();
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

Task<void> TimeoutFlow(MockCtx* ctx, uvpp::store::redis::Connection::Options options) {
  auto created = Connection::Create(ctx->wire.client, std::move(options));
  if (!created) {
    Update(ctx, [&](Obs& obs) { obs.create = created.error(); });
    ctx->wire.server->Close();
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  const Command cmd = Command::Of({"GET", "k"});
  auto reply = co_await conn->Execute(cmd);  // nobody ever answers
  const Command ping = Command::Of({"PING"});
  auto again = co_await conn->Execute(ping);
  Update(ctx, [&](Obs& obs) {
    obs.handshake = handshake ? 0 : handshake.error();
    obs.exec = reply ? 0 : reply.error();
    obs.exec2 = again ? 0 : again.error();
    obs.healthy = conn->healthy();
    obs.open = ctx->wire.client->IsOpen();
  });
  ctx->wire.server->Close();
  ctx->done = true;
}

// ---------------------------------------------------------------------------
// Dial flows (real loopback TCP / TLS)
// ---------------------------------------------------------------------------

struct DialCtx {
  Cell<bool> done{false};
  Cell<bool> server_done{false};
  Guarded<Obs> obs;
  Text received;
};

Task<void> TcpRedisSession(std::shared_ptr<Stream> stream, Cell<bool>* done) {
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) break;
    if (chunk->find("PING") == std::string::npos) break;
    auto written = co_await stream->Write("+PONG\r\n");
    if (!written) break;
  }
  stream->Close();
  *done = true;
}

Task<void> DialFlow(Loop* loop, Endpoint target, uvpp::store::redis::Connection::DialOptions dial_options,
                    DialCtx* ctx) {
  Obs obs;
  // Named locals: GCC 11.4 double-destroys an aggregate temporary passed to a
  // coroutine by value (same defect as CHANGELOG 5.6.2).
  uvpp::store::redis::Connection::Options conn_options;
  auto dialed = co_await Connection::Dial(loop, target, std::move(conn_options), std::move(dial_options));
  if (!dialed) {
    obs.create = dialed.error();
    ctx->obs.with([&](Obs& slot) { slot = obs; });
    ctx->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *dialed;
  auto handshake = co_await conn->Handshake();
  const Command ping = Command::Of({"PING"});
  auto reply = co_await conn->Execute(ping);
  obs.handshake = handshake ? 0 : handshake.error();
  obs.exec = reply ? 0 : reply.error();
  if (reply) RecordReply(&obs, *reply);
  obs.healthy = conn->healthy();
  const Endpoint endpoint = conn->endpoint();
  obs.endpoint_valid = endpoint.valid();
  obs.endpoint_port = endpoint.port();
  conn->Close();
  ctx->obs.with([&](Obs& slot) { slot = obs; });
  ctx->done = true;
}

#if defined(UVPP_HAS_TLS)
Task<void> TlsRedisSession(std::shared_ptr<uvpp::TlsStream> tls, Cell<bool>* done) {
  auto handshake = co_await tls->Handshake();
  if (handshake) {
    for (;;) {
      auto chunk = co_await tls->Read();
      if (!chunk) break;
      if (chunk->find("PING") == std::string::npos) break;
      auto written = co_await tls->Write("+PONG\r\n");
      if (!written) break;
    }
  }
  tls->Close();
  *done = true;
}
#else
Task<void> NoTlsDialFlow(Loop* loop, DialCtx* ctx) {
  uvpp::store::redis::Connection::DialOptions dial_options;
  dial_options.tls.enabled = true;
  uvpp::store::redis::Connection::Options conn_options;
  auto dialed = co_await Connection::Dial(loop, Endpoint::LoopbackIpv4(1), std::move(conn_options),
                                          std::move(dial_options));
  Obs obs;
  obs.create = dialed ? 0 : dialed.error();
  ctx->obs.with([&](Obs& slot) { slot = obs; });
  ctx->done = true;
}
#endif

// ===========================================================================
// Tests
// ===========================================================================

// §18.4-1: Create(stream) + MockStream reply +OK -> Execute returns kStatus.
UVPP_TEST(redis_connection, execute_returns_status_and_second_handshake_is_idempotent) {
  LoopThread thread("uvpp.redis.conn.basic");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("+OK\r\n");
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), BasicFlow(&ctx, uvpp::store::redis::Connection::Options{}));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.create, 0);
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.handshake2, 0);
    CHECK_EQ(obs.exec, 0);
    CHECK_EQ(obs.reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(obs.reply_text, std::string("OK"));
    CHECK_TRUE(obs.healthy);
    CHECK_TRUE(obs.open);
  });
  // The encoding of "SET k v" went out as one request frame.
  CHECK_EQ(ctx.wire.client->written(),
           std::string("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n"));
  thread.Stop();
  thread.Join();
}

// §18.4-2: one byte per Read() still reassembles a bulk reply.
UVPP_TEST(redis_connection, execute_reassembles_single_byte_reads) {
  LoopThread thread("uvpp.redis.conn.chunk");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("$5\r\nhello\r\n");
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), ReadChunkFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, 0);
    CHECK_EQ(obs.reply_type, static_cast<int>(Reply::Type::kBulk));
    CHECK_EQ(obs.reply_text, std::string("hello"));
    CHECK_TRUE(obs.healthy);
  });
  thread.Stop();
  thread.Join();
}

// §18.4-3: a transport read failure poisons + closes; later calls are UV_EBUSY.
UVPP_TEST(redis_connection, transport_failure_poisons_and_closes) {
  LoopThread thread("uvpp.redis.conn.fail");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);  // replies queue stays empty
  UVPP_GO(thread.loop(), TransportFailFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, static_cast<int>(UV_ECONNRESET));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// §18.4-4 (a): no password -> no AUTH at all.
UVPP_TEST(redis_connection, handshake_without_password_sends_nothing) {
  LoopThread thread("uvpp.redis.conn.nohs");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, uvpp::store::redis::Connection::Options{}));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_TRUE(obs.healthy);
    CHECK_TRUE(obs.open);
  });
  CHECK_EQ(ctx.wire.client->written(), std::string());
  CHECK_EQ(ctx.received.str(), std::string());
  thread.Stop();
  thread.Join();
}

// §18.4-4 (b): password only -> AUTH pass, then SELECT 3, then CLIENT SETNAME,
// byte for byte, and never HELLO.
UVPP_TEST(redis_connection, handshake_bytes_auth_password_select_setname) {
  LoopThread thread("uvpp.redis.conn.bytes");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("+OK\r\n");
  ctx.replies->push_back("+OK\r\n");
  ctx.replies->push_back("+OK\r\n");
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.password = "s3cret";
  options.db = 3;
  options.client_name = "uvpp";
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_TRUE(obs.healthy);
    CHECK_EQ(obs.setname_failures, 0u);
  });
  const std::string expected =
      "*2\r\n$4\r\nAUTH\r\n$6\r\ns3cret\r\n"
      "*2\r\n$6\r\nSELECT\r\n$1\r\n3\r\n"
      "*3\r\n$6\r\nCLIENT\r\n$7\r\nSETNAME\r\n$4\r\nuvpp\r\n";
  CHECK_EQ(ctx.wire.client->written(), expected);
  CHECK_EQ(ctx.wire.client->written().find("HELLO"), std::string::npos);
  CHECK_EQ(ctx.received.str(), expected);
  thread.Stop();
  thread.Join();
}

// §18.4-4 (c): user + password -> AUTH user pass.
UVPP_TEST(redis_connection, handshake_bytes_auth_with_user) {
  LoopThread thread("uvpp.redis.conn.user");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("+OK\r\n");
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.user = "alice";
  options.password = "s3cret";
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_TRUE(obs.healthy);
  });
  CHECK_EQ(ctx.wire.client->written(),
           std::string("*3\r\n$4\r\nAUTH\r\n$5\r\nalice\r\n$6\r\ns3cret\r\n"));
  thread.Stop();
  thread.Join();
}

// §18.4-5: -WRONGPASS during handshake -> UV_EACCES, closed, poisoned; the
// failed step stops the sequence (no SELECT is sent afterwards).
UVPP_TEST(redis_connection, handshake_wrongpass_returns_eacces_and_closes) {
  LoopThread thread("uvpp.redis.conn.wrongpass");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("-WRONGPASS invalid username-password pair or user is disabled.\r\n");
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.password = "wrong";
  options.db = 2;
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, static_cast<int>(UV_EACCES));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));  // poisoned + closed
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  CHECK_EQ(ctx.wire.client->written(), std::string("*2\r\n$4\r\nAUTH\r\n$5\r\nwrong\r\n"));
  thread.Stop();
  thread.Join();
}

// Handshake: SELECT rejected is a configuration error (UV_EINVAL), never ignored.
UVPP_TEST(redis_connection, handshake_select_rejected_is_configuration_error) {
  LoopThread thread("uvpp.redis.conn.select");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("-ERR SELECT is not allowed in cluster mode\r\n");
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.db = 1;
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, static_cast<int>(UV_EINVAL));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// §13: CLIENT SETNAME rejection is not fatal - count it and keep going.
UVPP_TEST(redis_connection, handshake_setname_rejection_is_non_fatal) {
  LoopThread thread("uvpp.redis.conn.setname");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("-ERR unknown subcommand 'SETNAME'\r\n");
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.client_name = "uvpp";
  UVPP_GO(thread.loop(), HandshakeFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.setname_failures, 1u);
    CHECK_TRUE(obs.healthy);
    CHECK_TRUE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// §9.1-5: Execute before Handshake -> UV_EPROTO, nothing written.
UVPP_TEST(redis_connection, execute_before_handshake_returns_eproto) {
  LoopThread thread("uvpp.redis.conn.proto");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), BeforeHandshakeFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.exec, static_cast<int>(UV_EPROTO));
    CHECK_FALSE(obs.healthy);
  });
  CHECK_EQ(ctx.wire.client->written(), std::string());
  thread.Stop();
  thread.Join();
}

// §18.4-6: a second Execute while the first is in flight -> UV_EBUSY; the first
// still completes normally once its reply arrives.
UVPP_TEST(redis_connection, concurrent_execute_returns_busy) {
  LoopThread thread("uvpp.redis.conn.busy");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);  // the first GET gets no reply until Feed()
  UVPP_GO(thread.loop(), BusyFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, 0);
    CHECK_EQ(obs.reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_TRUE(obs.healthy);
  });
  thread.Stop();
  thread.Join();
}

// §18.4-7: command_timeout with no reply -> UV_ETIMEDOUT and the connection is
// closed and poisoned.
UVPP_TEST(redis_connection, command_timeout_returns_etimedout_and_closes) {
  LoopThread thread("uvpp.redis.conn.timeout");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);
  uvpp::store::redis::Connection::Options options;
  options.command_timeout = 10ms;
  UVPP_GO(thread.loop(), TimeoutFlow(&ctx, options));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, static_cast<int>(UV_ETIMEDOUT));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// Parent cancellation is NOT a timeout: UV_ECANCELED, poisoned + closed.
UVPP_TEST(redis_connection, parent_cancel_returns_ecanceled_and_poisons) {
  LoopThread thread("uvpp.redis.conn.cancel");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), CancelFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, static_cast<int>(UV_ECANCELED));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// Extra bytes after the reply frame mean the stream is out of sync: UV_EPROTO,
// poison + close, never "ignore the tail".
UVPP_TEST(redis_connection, trailing_bytes_after_reply_are_protocol_error) {
  LoopThread thread("uvpp.redis.conn.trailing");
  CHECK_EQ(thread.Start(), 0);
  MockCtx ctx(thread.loop());
  ctx.replies->push_back("+OK\r\n+EXTRA\r\n");
  StartFakeServer(thread.loop(), &ctx);
  UVPP_GO(thread.loop(), TrailingBytesFlow(&ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get() && ctx.server_done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) {
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, static_cast<int>(UV_EPROTO));
    CHECK_EQ(obs.exec2, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(obs.healthy);
    CHECK_FALSE(obs.open);
  });
  thread.Stop();
  thread.Join();
}

// --- Timeout unit behaviour (no socket) ------------------------------------

Task<void> TimeoutExpireFlow(Loop* loop, Cell<int>* rc) {
  auto armed = Timeout::Arm(loop, uvpp::CancelToken{}, 10ms);
  if (!armed) {
    *rc = armed.error();
    co_return;
  }
  Timeout timeout = std::move(*armed);
  auto result = co_await uvpp::SleepFor(5s, timeout.token());
  *rc = timeout.expired() ? UV_ETIMEDOUT : (result ? 0 : result.error());
}

Task<void> TimeoutDisarmFlow(Loop* loop, Cell<int>* rc) {
  auto armed = Timeout::Arm(loop, uvpp::CancelToken{}, 10ms);
  if (!armed) {
    *rc = armed.error();
    co_return;
  }
  Timeout timeout = std::move(*armed);
  timeout.Disarm();
  auto result = co_await uvpp::SleepFor(30ms, timeout.token());
  *rc = result ? 0 : result.error();
}

UVPP_TEST(redis_timeout, expires_with_etimedout_and_disarm_stops_it) {
  LoopThread thread("uvpp.redis.timeout.unit");
  CHECK_EQ(thread.Start(), 0);
  Cell<int> expired_rc{-99};
  UVPP_GO(thread.loop(), TimeoutExpireFlow(thread.loop(), &expired_rc));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return expired_rc.get() != -99; }, 5s));
  CHECK_EQ(expired_rc.get(), static_cast<int>(UV_ETIMEDOUT));

  Cell<int> disarmed_rc{-99};
  UVPP_GO(thread.loop(), TimeoutDisarmFlow(thread.loop(), &disarmed_rc));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return disarmed_rc.get() != -99; }, 5s));
  CHECK_EQ(disarmed_rc.get(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_timeout, null_loop_is_einval) {
  auto armed = Timeout::Arm(nullptr, uvpp::CancelToken{}, 10ms);
  CHECK_TRUE(uvpp::IsError(armed, UV_EINVAL));
}

// --- Create() input validation ---------------------------------------------

UVPP_TEST(redis_connection, create_rejects_bad_inputs) {
  auto null_stream = Connection::Create(nullptr, uvpp::store::redis::Connection::Options{});
  CHECK_TRUE(uvpp::IsError(null_stream, UV_EINVAL));

  auto loopless = MockStream::Create(nullptr);
  auto no_loop = Connection::Create(loopless, uvpp::store::redis::Connection::Options{});
  CHECK_TRUE(uvpp::IsError(no_loop, UV_EINVAL));

  LoopThread thread("uvpp.redis.conn.validate");
  CHECK_EQ(thread.Start(), 0);
  auto wire = MockStream::CreatePair(thread.loop());
  uvpp::store::redis::Connection::Options negative_db;
  negative_db.db = -1;
  auto bad_db = Connection::Create(wire.client, negative_db);
  CHECK_TRUE(uvpp::IsError(bad_db, UV_EINVAL));
  uvpp::store::redis::Connection::Options negative_timeout;
  negative_timeout.command_timeout = -1ms;
  auto bad_timeout = Connection::Create(wire.client, negative_timeout);
  CHECK_TRUE(uvpp::IsError(bad_timeout, UV_EINVAL));
  thread.Stop();
  thread.Join();
}

// --- Dial(): real loopback TCP ---------------------------------------------

UVPP_TEST(redis_connection, dial_tcp_loopback_handshake_and_execute) {
  LoopThread thread("uvpp.redis.conn.dial_tcp");
  CHECK_EQ(thread.Start(), 0);
  DialCtx ctx;
  int create_error = 0;
  auto listener = Tcp::Create(thread.loop(), &create_error);
  CHECK_TRUE(listener != nullptr);
  int bind_rc = -1;
  int listen_rc = -1;
  Endpoint bound;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    bind_rc = listener->Bind(Endpoint::AnyIpv4(0));
    if (bind_rc == 0) {
      bound = listener->Local();
      listen_rc = listener->Listen(128, [&ctx](int status, std::shared_ptr<Tcp> connection) {
        if (status != 0 || !connection) return;
        auto stream = TcpStream::Create(std::move(connection));
        UVPP_GO(stream->loop(), TcpRedisSession(stream, &ctx.server_done));
      });
    }
  }));
  CHECK_EQ(bind_rc, 0);
  CHECK_EQ(listen_rc, 0);
  CHECK_TRUE(bound.valid());
  const Endpoint target = Endpoint::LoopbackIpv4(bound.port());
  UVPP_GO(thread.loop(), DialFlow(thread.loop(), target, uvpp::store::redis::Connection::DialOptions{}, &ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get(); }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.server_done.get(); }, 5s));
  ctx.obs.with([&](const Obs& obs) {
    CHECK_EQ(obs.create, 0);
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, 0);
    CHECK_EQ(obs.reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(obs.reply_text, std::string("PONG"));
    CHECK_TRUE(obs.healthy);
    CHECK_TRUE(obs.endpoint_valid);
    CHECK_EQ(obs.endpoint_port, bound.port());
  });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_TLS)
// T6: TLS is wired explicitly (TlsStream over TcpStream) and a real handshake
// runs before any Redis byte is exchanged.
UVPP_TEST(redis_connection, dial_tls_loopback_handshake_and_execute) {
  LoopThread thread("uvpp.redis.conn.dial_tls");
  CHECK_EQ(thread.Start(), 0);
  DialCtx ctx;
  auto server_context = uvpp_test::ServerTlsContext();
  CHECK_TRUE(server_context != nullptr);
  int create_error = 0;
  auto listener = Tcp::Create(thread.loop(), &create_error);
  CHECK_TRUE(listener != nullptr);
  int bind_rc = -1;
  int listen_rc = -1;
  Endpoint bound;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    bind_rc = listener->Bind(Endpoint::AnyIpv4(0));
    if (bind_rc == 0) {
      bound = listener->Local();
      listen_rc = listener->Listen(128, [&ctx, server_context](int status, std::shared_ptr<Tcp> connection) {
        if (status != 0 || !connection) return;
        auto raw = TcpStream::Create(std::move(connection));
        int tls_error = 0;
        auto tls = uvpp::TlsStream::Create(raw, server_context, &tls_error, "");
        if (!tls) {
          raw->Close();
          ctx.server_done = true;
          return;
        }
        UVPP_GO(tls->loop(), TlsRedisSession(tls, &ctx.server_done));
      });
    }
  }));
  CHECK_EQ(bind_rc, 0);
  CHECK_EQ(listen_rc, 0);
  CHECK_TRUE(bound.valid());
  uvpp::store::redis::Connection::DialOptions dial_options;
  dial_options.tls.enabled = true;
  dial_options.tls.server_name = "localhost";
  dial_options.tls.context = uvpp_test::ClientTlsContext(true, "localhost");
  CHECK_TRUE(dial_options.tls.context != nullptr);
  const Endpoint target = Endpoint::LoopbackIpv4(bound.port());
  UVPP_GO(thread.loop(), DialFlow(thread.loop(), target, dial_options, &ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get(); }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.server_done.get(); }, 5s));
  ctx.obs.with([&](const Obs& obs) {
    CHECK_EQ(obs.create, 0);
    CHECK_EQ(obs.handshake, 0);
    CHECK_EQ(obs.exec, 0);
    CHECK_EQ(obs.reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(obs.reply_text, std::string("PONG"));
    CHECK_TRUE(obs.healthy);
    CHECK_TRUE(obs.endpoint_valid);
  });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}
#else
// T6 acceptance: UVPP_TLS=OFF + tls.enabled -> UV_ENOTSUP, never cleartext.
UVPP_TEST(redis_connection, dial_tls_without_tls_build_returns_enotsup) {
  LoopThread thread("uvpp.redis.conn.no_tls");
  CHECK_EQ(thread.Start(), 0);
  DialCtx ctx;
  UVPP_GO(thread.loop(), NoTlsDialFlow(thread.loop(), &ctx));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ctx.done.get(); }, 5s));
  ctx.obs.with([](const Obs& obs) { CHECK_EQ(obs.create, static_cast<int>(UV_ENOTSUP)); });
  thread.Stop();
  thread.Join();
}
#endif

}  // namespace