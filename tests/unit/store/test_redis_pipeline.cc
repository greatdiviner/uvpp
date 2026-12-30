// Tests for store::redis Pipeline / redirects / SlotCache (任务书 §10、§18.5) + R4 扩展。
//
// Same harness idea as test_redis_connection.cc: MockStream pairs on one LoopThread
// act as Redis nodes; a scripted FakeServer answers each received chunk. Redirect
// targets are separate MockStream "nodes" handed out by FakeDialer (plus one test
// with the real DirectDialer over loopback TCP).
//
// CHECKs only on the test thread: the framework reports failures by throwing,
// which must not happen inside a coroutine on the loop thread.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/tcp_stream.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
using uvpp::store::redis::BatchResult;
using uvpp::store::redis::Command;
using uvpp::store::redis::CommandOutcome;
using uvpp::store::redis::Connection;
using uvpp::store::redis::DirectDialer;
using uvpp::store::redis::ParseRedirectEndpoint;
using uvpp::store::redis::PipelineOptions;
using uvpp::store::redis::RedirectDialer;
using uvpp::store::redis::Reply;
using uvpp::store::redis::SlotCache;

using uvpp_test::Cell;
using uvpp_test::Guarded;
using uvpp_test::Text;

using Responder = std::function<std::string(std::string_view)>;

Responder QueueResponder(std::shared_ptr<std::deque<std::string>> queue) {
  return [queue](std::string_view) -> std::string {
    if (queue->empty()) return std::string();  // hold: no reply yet
    std::string reply = std::move(queue->front());
    queue->pop_front();
    return reply;
  };
}

/// Forwards every Stream call to a MockStream and records each WriteV payload
/// size: "one batch == one contiguous write" is only observable at this level
/// (MockStream logs bytes, not writes).
class WriteSpy final : public Stream {
 public:
  explicit WriteSpy(std::shared_ptr<MockStream> inner) : inner_(std::move(inner)) {}

  Loop* loop() const noexcept override { return inner_->loop(); }
  bool IsOpen() const noexcept override { return inner_->IsOpen(); }
  std::string LocalName() const override { return inner_->LocalName(); }
  std::string PeerName() const override { return inner_->PeerName(); }

  Task<uvpp::Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                         uvpp::CancelToken token = {}) override {
    std::size_t total = 0;
    for (const std::string_view part : parts) total += part.size();
    writes_.with([total](std::vector<std::size_t>& slot) { slot.push_back(total); });
    co_return co_await inner_->WriteV(parts, token);
  }
  Task<uvpp::Result<std::size_t>> WriteShared(std::shared_ptr<const uvpp::ByteBuffer> owner,
                                              std::string_view slice = {},
                                              uvpp::CancelToken token = {}) override {
    co_return co_await inner_->WriteShared(std::move(owner), slice, token);
  }
  Task<uvpp::Result<void>> Shutdown(uvpp::CancelToken token = {}) override {
    co_return co_await inner_->Shutdown(token);
  }
  Task<uvpp::Result<void>> WaitClosed(uvpp::CancelToken token = {}) override {
    co_return co_await inner_->WaitClosed(token);
  }
  void Close() noexcept override { inner_->Close(); }

  std::vector<std::size_t> writes() const {
    return writes_.with([](const std::vector<std::size_t>& slot) { return slot; });
  }

 protected:
  Task<uvpp::Result<std::string>> ReadChunk(uvpp::CancelToken token = {}) override {
    co_return co_await inner_->Read(token);
  }

 private:
  std::shared_ptr<MockStream> inner_;
  Guarded<std::vector<std::size_t>> writes_;
};

/// One fake Redis node: a MockStream pair + write spy + scripted replies.
struct Node {
  std::shared_ptr<MockStream> client;
  std::shared_ptr<MockStream> server;
  std::shared_ptr<WriteSpy> spy;
  std::shared_ptr<std::deque<std::string>> script = std::make_shared<std::deque<std::string>>();
  Responder responder;
  Text received;
  Guarded<std::vector<std::string>> chunks;
  Cell<bool> server_done{false};

  explicit Node(Loop* loop) {
    auto pair = MockStream::CreatePair(loop);
    client = pair.client;
    server = pair.server;
    spy = std::make_shared<WriteSpy>(client);
    responder = QueueResponder(script);
  }
};

Task<void> FakeServer(std::shared_ptr<Stream> server, Node* node) {
  for (;;) {
    auto chunk = co_await server->Read();
    if (!chunk) break;
    if (chunk->empty()) continue;
    node->received.append(chunk->data(), chunk->size());
    node->chunks.with([&](std::vector<std::string>& slot) { slot.push_back(*chunk); });
    std::string reply = node->responder(*chunk);
    if (!reply.empty()) {
      auto written = co_await server->Write(reply);
      if (!written) break;
    }
  }
  node->server_done = true;
}

/// RedirectDialer backed by pre-wired Node connections.
class FakeDialer final : public RedirectDialer {
 public:
  std::map<std::string, std::shared_ptr<Connection>> targets;
  int fail_code = 0;
  Guarded<std::vector<std::string>> opened;

  Task<uvpp::Result<std::shared_ptr<Connection>>> Open(const Endpoint& endpoint, uvpp::CancelToken) override {
    opened.with([&](std::vector<std::string>& slot) { slot.push_back(endpoint.ToString()); });
    if (fail_code != 0) co_return uvpp::Error(fail_code);
    const auto it = targets.find(endpoint.ToString());
    if (it == targets.end()) co_return uvpp::Error(UV_EHOSTUNREACH);
    co_return it->second;
  }
};

struct OutcomeSnap {
  int error = 0;
  int reply_type = -1;
  std::string reply_text;
  int redirects = 0;
  bool redelivered = false;
};

struct RunSnap {
  int create_error = 0;
  int handshake = 0;
  int dialer_setup_error = 0;
  int pipeline_error = 0;
  bool pipeline_ok = false;
  int outcome_count = 0;
  std::vector<OutcomeSnap> outcomes;
  std::uint32_t moved = 0;
  std::uint32_t ask = 0;
  std::uint32_t cross_slot = 0;
  bool healthy = false;
  bool open = false;
  int probe_error = -999;
  std::vector<bool> extra_healthy;
  // Guard flow extras
  int before_handshake = -999;
  int empty_command = -999;
  int empty_batch = -999;
  int empty_batch_outcomes = -1;
  int poisoned = -999;
  int first_error = -999;
};

struct Plan {
  Loop* loop = nullptr;
  std::unique_ptr<Node> primary;
  std::map<std::string, std::unique_ptr<Node>> extra;  // endpoint text -> replay node
  Connection::Options conn_options;
  PipelineOptions pipe_options;
  std::vector<std::vector<std::string>> commands;
  bool use_default_overload = false;
  bool probe = false;
  FakeDialer dialer;
  Guarded<RunSnap> snap;
  Cell<bool> done{false};

  explicit Plan(Loop* loop_in) : loop(loop_in), primary(std::make_unique<Node>(loop_in)) {}
};

void StartAllServers(Plan* plan) {
  UVPP_GO(plan->loop, FakeServer(plan->primary->server, plan->primary.get()));
  for (auto& entry : plan->extra) {
    UVPP_GO(plan->loop, FakeServer(entry.second->server, entry.second.get()));
  }
}

bool AllServersDone(const Plan& plan) {
  if (!plan.primary->server_done.get()) return false;
  for (const auto& entry : plan.extra) {
    if (!entry.second->server_done.get()) return false;
  }
  return true;
}

void RecordResult(RunSnap* snap, const uvpp::Result<BatchResult>& result) {
  snap->pipeline_ok = static_cast<bool>(result);
  snap->pipeline_error = result ? 0 : result.error();
  if (result) {
    const BatchResult& batch = *result;
    snap->moved = batch.moved;
    snap->ask = batch.ask;
    snap->cross_slot = batch.cross_slot;
    snap->outcome_count = static_cast<int>(batch.outcomes.size());
    for (const CommandOutcome& outcome : batch.outcomes) {
      OutcomeSnap item;
      item.error = outcome.error;
      item.reply_type = static_cast<int>(outcome.reply.type());
      const std::string_view view = outcome.reply.View();
      item.reply_text.assign(view.data(), view.size());
      item.redirects = outcome.redirects;
      item.redelivered = outcome.redelivered;
      snap->outcomes.push_back(std::move(item));
    }
  }
}

void FinishPlan(Plan* plan, const RunSnap& snap) {
  plan->snap.with([&](RunSnap& slot) { slot = snap; });
  plan->primary->server->Close();
  for (auto& entry : plan->extra) entry.second->server->Close();
  plan->done = true;
}

Task<void> RunPlan(Plan* plan) {
  RunSnap snap;
  Connection::Options create_options = plan->conn_options;
  auto created = Connection::Create(plan->primary->spy, create_options);
  if (!created) {
    snap.create_error = created.error();
    FinishPlan(plan, snap);
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  snap.handshake = handshake ? 0 : handshake.error();

  bool targets_ok = true;
  for (auto& entry : plan->extra) {
    Connection::Options target_options = plan->conn_options;
    auto made = Connection::Create(entry.second->spy, target_options);
    if (!made) {
      snap.dialer_setup_error = made.error();
      targets_ok = false;
      break;
    }
    std::shared_ptr<Connection> target_conn = *made;
    auto target_handshake = co_await target_conn->Handshake();
    if (!target_handshake) {
      snap.dialer_setup_error = target_handshake.error();
      targets_ok = false;
      break;
    }
    plan->dialer.targets[entry.first] = target_conn;
  }

  if (targets_ok) {
    std::vector<Command> commands;
    commands.reserve(plan->commands.size());
    for (const auto& argv : plan->commands) {
      Command command = Command::Of({std::string_view(argv[0])});
      for (std::size_t i = 1; i < argv.size(); ++i) command.Arg(argv[i]);
      commands.push_back(std::move(command));
    }
    if (plan->use_default_overload) {
      auto result = co_await conn->Pipeline(std::span<const Command>(commands));
      RecordResult(&snap, result);
    } else {
      PipelineOptions options = plan->pipe_options;
      auto result = co_await conn->Pipeline(std::span<const Command>(commands), options);
      RecordResult(&snap, result);
    }
    if (plan->probe) {
      const Command ping = Command::Of({"PING"});
      auto reply = co_await conn->Execute(ping);
      snap.probe_error = reply ? 0 : reply.error();
    }
  }
  snap.healthy = conn->healthy();
  snap.open = plan->primary->spy->IsOpen();
  for (auto& entry : plan->extra) {
    const auto it = plan->dialer.targets.find(entry.first);
    snap.extra_healthy.push_back(it != plan->dialer.targets.end() && it->second && it->second->healthy());
  }
  FinishPlan(plan, snap);
  co_return;
}

// --- Guard flow: call-order validation without any expectable wire traffic ---

Task<void> GuardFlow(Plan* plan) {
  RunSnap snap;
  Connection::Options options = plan->conn_options;
  auto created = Connection::Create(plan->primary->spy, options);
  if (!created) {
    snap.create_error = created.error();
    plan->snap.with([&](RunSnap& slot) { slot = snap; });
    plan->primary->server->Close();
    plan->done = true;
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;

  std::vector<Command> ping_batch;
  Command ping = Command::Of({"PING"});
  ping_batch.push_back(std::move(ping));
  {
    PipelineOptions pipeline_options;
    auto result = co_await conn->Pipeline(std::span<const Command>(ping_batch), pipeline_options);
    snap.before_handshake = result ? 0 : result.error();
  }

  auto handshake = co_await conn->Handshake();
  snap.handshake = handshake ? 0 : handshake.error();

  {
    std::vector<Command> with_empty;
    Command empty;
    with_empty.push_back(std::move(empty));
    PipelineOptions pipeline_options;
    auto result = co_await conn->Pipeline(std::span<const Command>(with_empty), pipeline_options);
    snap.empty_command = result ? 0 : result.error();
  }
  {
    std::vector<Command> no_commands;
    PipelineOptions pipeline_options;
    auto result = co_await conn->Pipeline(std::span<const Command>(no_commands), pipeline_options);
    snap.empty_batch = result ? 0 : result.error();
    if (result) snap.empty_batch_outcomes = static_cast<int>(result->outcomes.size());
  }

  conn->Poison();
  {
    std::vector<Command> again;
    Command ping_again = Command::Of({"PING"});
    again.push_back(std::move(ping_again));
    PipelineOptions pipeline_options;
    auto result = co_await conn->Pipeline(std::span<const Command>(again), pipeline_options);
    snap.poisoned = result ? 0 : result.error();
  }
  snap.healthy = conn->healthy();
  plan->snap.with([&](RunSnap& slot) { slot = snap; });
  plan->primary->server->Close();
  plan->done = true;
}

// --- Busy flow: a second Pipeline while the first is parked -> UV_EBUSY ------

Task<void> FirstPipelineRun(std::shared_ptr<Connection> conn, Cell<int>* result) {
  std::vector<Command> batch;
  Command ping = Command::Of({"PING"});
  batch.push_back(std::move(ping));
  PipelineOptions pipeline_options;
  auto outcome = co_await conn->Pipeline(std::span<const Command>(batch), pipeline_options);
  *result = outcome ? 0 : outcome.error();
}

Task<void> BusyFlow(Plan* plan) {
  RunSnap snap;
  Connection::Options options = plan->conn_options;
  auto created = Connection::Create(plan->primary->spy, options);
  if (!created) {
    snap.create_error = created.error();
    FinishPlan(plan, snap);
    co_return;
  }
  std::shared_ptr<Connection> conn = *created;
  auto handshake = co_await conn->Handshake();
  snap.handshake = handshake ? 0 : handshake.error();

  Cell<int> first_result{-9};
  uvpp::JoinHandle first = uvpp::Spawn(plan->loop, FirstPipelineRun(conn, &first_result));
  // The first Pipeline has written its request and parked on the unanswered reply.
  std::vector<Command> second;
  Command get = Command::Of({"GET", "k"});
  second.push_back(std::move(get));
  PipelineOptions pipeline_options;
  auto busy = co_await conn->Pipeline(std::span<const Command>(second), pipeline_options);
  snap.pipeline_error = busy ? 0 : busy.error();
  plan->primary->client->Feed("+OK\r\n");  // the late reply for the parked first Pipeline
  co_await first;
  snap.first_error = first_result.get();
  snap.healthy = conn->healthy();
  FinishPlan(plan, snap);
}

// --- Real TCP replay target for DirectDialer ---------------------------------

Task<void> TcpReplaySession(std::shared_ptr<Stream> stream, Cell<bool>* done) {
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) break;
    auto written = co_await stream->Write("+OK\r\n");
    if (!written) break;
  }
  stream->Close();
  *done = true;
}

// ===========================================================================
// Tests
// ===========================================================================

// §18.5-1: 3 commands go out in ONE contiguous WriteV.
UVPP_TEST(redis_pipeline, three_commands_written_once) {
  LoopThread thread("uvpp.redis.pipe.one_write");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k1", "v1"}, {"SET", "k2", "v2"}, {"SET", "k3", "v3"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("+OK\r\n+OK\r\n+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  const std::string expected =
      "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n"
      "*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n"
      "*3\r\n$3\r\nSET\r\n$2\r\nk3\r\n$2\r\nv3\r\n";
  const std::vector<std::size_t> writes = plan.primary->spy->writes();
  CHECK_EQ(writes.size(), std::size_t{1});
  CHECK_EQ(writes[0], expected.size());
  const auto chunks = plan.primary->chunks.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(chunks.size(), std::size_t{1});
  CHECK_EQ(chunks[0], expected);
  plan.snap.with([&](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 3);
    for (const OutcomeSnap& item : snap.outcomes) {
      CHECK_EQ(item.error, 0);
      CHECK_EQ(item.reply_type, static_cast<int>(Reply::Type::kStatus));
      CHECK_EQ(item.reply_text, std::string("OK"));
      CHECK_EQ(item.redirects, 0);
      CHECK_FALSE(item.redelivered);
    }
    CHECK_TRUE(snap.healthy);
  });
  thread.Stop();
  thread.Join();
}

// §18.5-2: replies bind in ARRIVAL order (RESP2 has no correlation id: the nth
// frame is the nth command's reply). Feeding [k2's reply][k1's reply] proves the
// client does not - and cannot - sort by content.
UVPP_TEST(redis_pipeline, replies_bind_in_arrival_order) {
  LoopThread thread("uvpp.redis.pipe.order");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"GET", "k1"}, {"GET", "k2"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("$2\r\nv2\r\n$2\r\nv1\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 2);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kBulk));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("v2"));  // first frame received
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("v1"));  // second frame received
  });
  thread.Stop();
  thread.Join();
}

// §18.5-3: one -MOVED: only that command is replayed on the target endpoint,
// the others keep their results, redirects == 1, slot cache learns the owner.
UVPP_TEST(redis_pipeline, moved_replays_only_that_command_and_learns_slot) {
  LoopThread thread("uvpp.redis.pipe.moved");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k1", "v1"}, {"SET", "k2", "v2"}, {"SET", "k3", "v3"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("+OK\r\n-MOVED 100 127.0.0.1:7001\r\n+OK\r\n");
  plan.extra["127.0.0.1:7001"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7001"]->script->push_back("+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 3);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_EQ(snap.outcomes[1].reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[1].redirects, 1);
    CHECK_TRUE(snap.outcomes[1].redelivered);
    CHECK_EQ(snap.outcomes[1].error, 0);
    CHECK_EQ(snap.outcomes[2].reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(snap.outcomes[2].redirects, 0);
    CHECK_EQ(snap.moved, 1u);
    CHECK_EQ(snap.ask, 0u);
    CHECK_EQ(snap.cross_slot, 0u);
    CHECK_EQ(snap.extra_healthy.size(), std::size_t{1});
    CHECK_TRUE(snap.extra_healthy[0]);
  });
  // The replay node saw exactly the one redirected command, nothing else.
  CHECK_EQ(plan.extra["127.0.0.1:7001"]->received.str(),
           std::string("*3\r\n$3\r\nSET\r\n$2\r\nk2\r\n$2\r\nv2\r\n"));
  CHECK_EQ(plan.extra["127.0.0.1:7001"]->spy->writes().size(), std::size_t{1});
  const auto opened = plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(opened.size(), std::size_t{1});
  CHECK_EQ(opened[0], std::string("127.0.0.1:7001"));
  const auto slot = plan.pipe_options.slots->Lookup(100);
  CHECK_TRUE(slot.has_value());
  CHECK_TRUE(*slot == Endpoint::LoopbackIpv4(7001));
  thread.Stop();
  thread.Join();
}

// §18.5-4: -ASK: ASKING is sent first and the replayed command is written in the
// SAME WriteV, byte-adjacent; slot cache is NOT updated (ASK is temporary).
UVPP_TEST(redis_pipeline, ask_sends_asking_byte_adjacent_and_does_not_teach_slots) {
  LoopThread thread("uvpp.redis.pipe.ask");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"GET", "k"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("-ASK 200 127.0.0.1:7002\r\n");
  plan.extra["127.0.0.1:7002"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7002"]->script->push_back("+OK\r\n$3\r\nval\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kBulk));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("val"));
    CHECK_EQ(snap.outcomes[0].redirects, 1);
    CHECK_TRUE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.ask, 1u);
    CHECK_EQ(snap.moved, 0u);
  });
  Node* node = plan.extra["127.0.0.1:7002"].get();
  const std::string expected =
      "*1\r\n$6\r\nASKING\r\n"
      "*2\r\n$3\r\nGET\r\n$1\r\nk\r\n";
  CHECK_EQ(node->received.str(), expected);
  CHECK_EQ(node->client->written(), expected);
  const std::vector<std::size_t> writes = node->spy->writes();
  CHECK_EQ(writes.size(), std::size_t{1});  // one write: ASKING + command, nothing between
  CHECK_FALSE(plan.pipe_options.slots->Lookup(200).has_value());
  thread.Stop();
  thread.Join();
}

// §18.5-5: max_redirects exhausted -> that entry fails, the others are untouched.
UVPP_TEST(redis_pipeline, max_redirects_exhausted_fails_only_that_entry) {
  LoopThread thread("uvpp.redis.pipe.maxredir");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "a", "1"}, {"SET", "b", "2"}};
  plan.pipe_options.max_redirects = 1;
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("+OK\r\n-MOVED 300 127.0.0.1:7001\r\n");
  plan.extra["127.0.0.1:7001"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7001"]->script->push_back("-MOVED 300 127.0.0.1:7003\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 2);
    CHECK_EQ(snap.outcomes[0].error, 0);
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    // Second entry: one replay happened, the next -MOVED is the final reply.
    CHECK_EQ(snap.outcomes[1].error, 0);
    CHECK_EQ(snap.outcomes[1].reply_type, static_cast<int>(Reply::Type::kError));
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("MOVED 300 127.0.0.1:7003"));
    CHECK_EQ(snap.outcomes[1].redirects, 1);
    CHECK_TRUE(snap.outcomes[1].redelivered);
    CHECK_EQ(snap.moved, 2u);
    CHECK_TRUE(snap.healthy);
  });
  const auto opened = plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(opened.size(), std::size_t{1});
  CHECK_EQ(opened[0], std::string("127.0.0.1:7001"));
  // The last MOVED was still learned even though it was not followed.
  const auto slot = plan.pipe_options.slots->Lookup(300);
  CHECK_TRUE(slot.has_value());
  CHECK_TRUE(*slot == Endpoint::LoopbackIpv4(7003));
  thread.Stop();
  thread.Join();
}

// §18.5-6: -CROSSSLOT is not retried; counted; no dialer call.
UVPP_TEST(redis_pipeline, crossslot_is_not_retried) {
  LoopThread thread("uvpp.redis.pipe.crossslot");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "a", "1"}, {"MGET", "a", "b"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("+OK\r\n-CROSSSLOT Keys in request don't hash to the same slot\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 2);
    CHECK_EQ(snap.outcomes[1].error, 0);
    CHECK_EQ(snap.outcomes[1].reply_type, static_cast<int>(Reply::Type::kError));
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("CROSSSLOT Keys in request don't hash to the same slot"));
    CHECK_EQ(snap.outcomes[1].redirects, 0);
    CHECK_FALSE(snap.outcomes[1].redelivered);
    CHECK_EQ(snap.cross_slot, 1u);
  });
  CHECK_TRUE(plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; }).empty());
  thread.Stop();
  thread.Join();
}

// §18.5-7: transport failure mid-pipeline -> overall Result error, no partial
// outcomes; the connection is poisoned + closed.
UVPP_TEST(redis_pipeline, transport_failure_returns_error_without_partial_outcomes) {
  LoopThread thread("uvpp.redis.pipe.transport");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"GET", "a"}, {"GET", "b"}, {"GET", "c"}};
  plan.pipe_options.dialer = &plan.dialer;
  Node* node = plan.primary.get();
  node->responder = [node](std::string_view) -> std::string {
    node->client->FailNextRead(UV_ECONNRESET);
    return std::string("+OK\r\n+OK\r\n");  // only 2 of 3 frames; the 3rd read fails
  };
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_FALSE(snap.pipeline_ok);
    CHECK_EQ(snap.pipeline_error, static_cast<int>(UV_ECONNRESET));
    CHECK_EQ(snap.outcome_count, 0);  // no half-finished outcomes
    CHECK_FALSE(snap.healthy);
    CHECK_FALSE(snap.open);
  });
  thread.Stop();
  thread.Join();
}

// Extra frames beyond the batch's reply count -> protocol error, poison + close.
UVPP_TEST(redis_pipeline, trailing_extra_frames_are_protocol_error) {
  LoopThread thread("uvpp.redis.pipe.trailing");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"GET", "a"}, {"GET", "b"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("+OK\r\n+OK\r\n+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_FALSE(snap.pipeline_ok);
    CHECK_EQ(snap.pipeline_error, static_cast<int>(UV_EPROTO));
    CHECK_EQ(snap.outcome_count, 0);
    CHECK_FALSE(snap.healthy);
    CHECK_FALSE(snap.open);
  });
  thread.Stop();
  thread.Join();
}

// A second -MOVED on the replay target is followed while budget remains (2).
UVPP_TEST(redis_pipeline, chained_moved_follows_until_budget) {
  LoopThread thread("uvpp.redis.pipe.chain");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}};
  plan.pipe_options.max_redirects = 2;
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("-MOVED 10 127.0.0.1:7001\r\n");
  plan.extra["127.0.0.1:7001"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7002"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7001"]->script->push_back("-MOVED 10 127.0.0.1:7002\r\n");
  plan.extra["127.0.0.1:7002"]->script->push_back("+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[0].redirects, 2);
    CHECK_TRUE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.moved, 2u);  // initial reply + the one from :7001; :7002 answered +OK
  });
  const auto opened = plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(opened.size(), std::size_t{2});
  CHECK_EQ(opened[0], std::string("127.0.0.1:7001"));
  CHECK_EQ(opened[1], std::string("127.0.0.1:7002"));
  const auto slot = plan.pipe_options.slots->Lookup(10);
  CHECK_TRUE(slot.has_value());
  CHECK_TRUE(*slot == Endpoint::LoopbackIpv4(7002));
  // Each replay connection carried exactly the one command.
  CHECK_EQ(plan.extra["127.0.0.1:7001"]->received.str(),
           std::string("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n"));
  CHECK_EQ(plan.extra["127.0.0.1:7002"]->received.str(),
           std::string("*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n"));
  thread.Stop();
  thread.Join();
}

// Two entries moved to the same target reuse ONE Open() and one connection.
UVPP_TEST(redis_pipeline, moved_to_same_target_reuses_one_replay_connection) {
  LoopThread thread("uvpp.redis.pipe.reuse");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "a", "1"}, {"SET", "b", "2"}, {"SET", "c", "3"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("-MOVED 1 127.0.0.1:7001\r\n+OK\r\n-MOVED 2 127.0.0.1:7001\r\n");
  plan.extra["127.0.0.1:7001"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7001"]->script->push_back("+OK\r\n");
  plan.extra["127.0.0.1:7001"]->script->push_back("+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 3);
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[0].redirects, 1);
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[1].redirects, 0);
    CHECK_EQ(snap.outcomes[2].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[2].redirects, 1);
    CHECK_TRUE(snap.outcomes[2].redelivered);
  });
  const auto opened = plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(opened.size(), std::size_t{1});  // one Open() for both redirected entries
  Node* node = plan.extra["127.0.0.1:7001"].get();
  const auto chunks = node->chunks.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(chunks.size(), std::size_t{2});
  CHECK_EQ(chunks[0], std::string("*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n"));
  CHECK_EQ(chunks[1], std::string("*3\r\n$3\r\nSET\r\n$1\r\nc\r\n$1\r\n3\r\n"));
  CHECK_TRUE(chunks[0].find("b") == std::string::npos);
  thread.Stop();
  thread.Join();
}

// No dialer: -MOVED stays the entry's final reply (error == 0, IsError), the slot
// is still learned, nothing is dialed.
UVPP_TEST(redis_pipeline, moved_without_dialer_returns_reply_and_learns_slot) {
  LoopThread thread("uvpp.redis.pipe.nodialer");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}};
  plan.pipe_options.dialer = nullptr;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("-MOVED 42 127.0.0.1:7001\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].error, 0);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kError));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("MOVED 42 127.0.0.1:7001"));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_FALSE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.moved, 1u);
  });
  const auto slot = plan.pipe_options.slots->Lookup(42);
  CHECK_TRUE(slot.has_value());
  CHECK_TRUE(*slot == Endpoint::LoopbackIpv4(7001));
  thread.Stop();
  thread.Join();
}

// A hostname redirect target is not resolved here (no DNS in the redis module):
// the reply stays final, nothing is dialed, the slot is not learned.
UVPP_TEST(redis_pipeline, hostname_redirect_endpoint_is_not_replayed) {
  LoopThread thread("uvpp.redis.pipe.hostname");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("-MOVED 7 redis-node-1.cluster:7001\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kError));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("MOVED 7 redis-node-1.cluster:7001"));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_FALSE(snap.outcomes[0].redelivered);
  });
  CHECK_TRUE(plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; }).empty());
  CHECK_FALSE(plan.pipe_options.slots->Lookup(7).has_value());
  thread.Stop();
  thread.Join();
}

// Replay dial failure: only that entry carries error != 0; the others and the
// primary connection are unaffected.
UVPP_TEST(redis_pipeline, replay_dial_failure_is_isolated_to_entry) {
  LoopThread thread("uvpp.redis.pipe.dialfail");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}, {"SET", "ok", "1"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.pipe_options.slots = std::make_shared<SlotCache>(16384);
  plan.dialer.fail_code = UV_ECONNREFUSED;
  plan.primary->script->push_back("-MOVED 5 127.0.0.1:7001\r\n+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 2);
    CHECK_EQ(snap.outcomes[0].error, static_cast<int>(UV_ECONNREFUSED));
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kNil));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_FALSE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.outcomes[1].error, 0);
    CHECK_EQ(snap.outcomes[1].reply_text, std::string("OK"));
    CHECK_TRUE(snap.healthy);
  });
  CHECK_EQ(plan.dialer.opened.with([](const std::vector<std::string>& slot) { return slot; }).size(), std::size_t{1});
  const auto slot = plan.pipe_options.slots->Lookup(5);
  CHECK_TRUE(slot.has_value());
  thread.Stop();
  thread.Join();
}

// ASKING answered with an error -> UV_EPROTO for that entry, replay connection
// poisoned + closed; the primary connection stays healthy.
UVPP_TEST(redis_pipeline, asking_rejected_poisons_replay_connection) {
  LoopThread thread("uvpp.redis.pipe.asking_rejected");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"GET", "k"}};
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("-ASK 9 127.0.0.1:7001\r\n");
  plan.extra["127.0.0.1:7001"] = std::make_unique<Node>(thread.loop());
  plan.extra["127.0.0.1:7001"]->script->push_back("-ERR unknown command 'ASKING'\r\n+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].error, static_cast<int>(UV_EPROTO));
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kNil));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_FALSE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.ask, 1u);
    CHECK_TRUE(snap.healthy);  // the primary connection is unaffected
    CHECK_EQ(snap.extra_healthy.size(), std::size_t{1});
    CHECK_FALSE(snap.extra_healthy[0]);  // the replay connection was poisoned + closed
  });
  thread.Stop();
  thread.Join();
}

// max_batch_bytes splits into two contiguous writes; replies line up per batch.
UVPP_TEST(redis_pipeline, max_batch_bytes_splits_writes) {
  LoopThread thread("uvpp.redis.pipe.split");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "a", "1"}, {"SET", "b", "2"}, {"SET", "c", "3"}};
  plan.pipe_options.max_batch_bytes = 60;  // two 28-byte commands = 56; the third pushes over
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("+OK\r\n+OK\r\n");
  plan.primary->script->push_back("+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  const std::string first = "*3\r\n$3\r\nSET\r\n$1\r\na\r\n$1\r\n1\r\n*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$1\r\n2\r\n";
  const std::string second = "*3\r\n$3\r\nSET\r\n$1\r\nc\r\n$1\r\n3\r\n";
  const std::vector<std::size_t> writes = plan.primary->spy->writes();
  CHECK_EQ(writes.size(), std::size_t{2});
  CHECK_EQ(writes[0], first.size());
  CHECK_EQ(writes[1], second.size());
  const auto chunks = plan.primary->chunks.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(chunks.size(), std::size_t{2});
  CHECK_EQ(chunks[0], first);
  CHECK_EQ(chunks[1], second);
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 3);
    for (const OutcomeSnap& item : snap.outcomes) CHECK_EQ(item.reply_text, std::string("OK"));
  });
  thread.Stop();
  thread.Join();
}

// A single command larger than max_batch_bytes still goes out (in its own batch).
UVPP_TEST(redis_pipeline, single_oversized_command_still_sent) {
  LoopThread thread("uvpp.redis.pipe.oversized");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "key", "value"}};
  plan.pipe_options.max_batch_bytes = 4;
  plan.pipe_options.dialer = &plan.dialer;
  plan.primary->script->push_back("+OK\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  const std::string expected = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n";
  const auto chunks = plan.primary->chunks.with([](const std::vector<std::string>& slot) { return slot; });
  CHECK_EQ(chunks.size(), std::size_t{1});
  CHECK_EQ(chunks[0], expected);
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("OK"));
  });
  thread.Stop();
  thread.Join();
}

// Guards: before Handshake -> UV_EPROTO; argc == 0 -> UV_EINVAL; empty batch ->
// empty BatchResult; poisoned -> UV_EBUSY. Nothing is written in any of them.
UVPP_TEST(redis_pipeline, guards_and_empty_batch) {
  LoopThread thread("uvpp.redis.pipe.guard");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), GuardFlow(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_EQ(snap.before_handshake, static_cast<int>(UV_EPROTO));
    CHECK_EQ(snap.handshake, 0);
    CHECK_EQ(snap.empty_command, static_cast<int>(UV_EINVAL));
    CHECK_EQ(snap.empty_batch, 0);
    CHECK_EQ(snap.empty_batch_outcomes, 0);
    CHECK_EQ(snap.poisoned, static_cast<int>(UV_EBUSY));
    CHECK_FALSE(snap.healthy);
  });
  CHECK_EQ(plan.primary->client->written(), std::string());
  thread.Stop();
  thread.Join();
}

// A second Pipeline while the first is parked -> UV_EBUSY; the first completes.
UVPP_TEST(redis_pipeline, pipeline_is_exclusive_while_in_flight) {
  LoopThread thread("uvpp.redis.pipe.busy");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  StartAllServers(&plan);  // scripted replies stay empty until Feed()
  UVPP_GO(thread.loop(), BusyFlow(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_EQ(snap.handshake, 0);
    CHECK_EQ(snap.pipeline_error, static_cast<int>(UV_EBUSY));
    CHECK_EQ(snap.first_error, 0);
    CHECK_TRUE(snap.healthy);
  });
  thread.Stop();
  thread.Join();
}

// The one-argument overload uses Connection::Options::pipeline (shared SlotCache
// learns the slot; no dialer in Options -> reply stays final).
UVPP_TEST(redis_pipeline, default_overload_uses_connection_options) {
  LoopThread thread("uvpp.redis.pipe.default");
  CHECK_EQ(thread.Start(), 0);
  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}};
  plan.use_default_overload = true;
  plan.conn_options.pipeline.slots = std::make_shared<SlotCache>(16384);
  plan.primary->script->push_back("-MOVED 55 127.0.0.1:7001\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kError));
    CHECK_EQ(snap.outcomes[0].redirects, 0);
    CHECK_EQ(snap.moved, 1u);
  });
  const auto slot = plan.conn_options.pipeline.slots->Lookup(55);
  CHECK_TRUE(slot.has_value());
  CHECK_TRUE(*slot == Endpoint::LoopbackIpv4(7001));
  thread.Stop();
  thread.Join();
}

// DirectDialer: the default redirect dialer opens a real loopback TCP connection
// (Dial + no-op Handshake because Options has no auth/db/name) and replays there.
UVPP_TEST(redis_pipeline, direct_dialer_replays_over_loopback_tcp) {
  LoopThread thread("uvpp.redis.pipe.direct");
  CHECK_EQ(thread.Start(), 0);
  Cell<bool> tcp_done{false};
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
      listen_rc = listener->Listen(128, [&tcp_done](int status, std::shared_ptr<Tcp> connection) {
        if (status != 0 || !connection) return;
        auto stream = TcpStream::Create(std::move(connection));
        UVPP_GO(stream->loop(), TcpReplaySession(stream, &tcp_done));
      });
    }
  }));
  CHECK_EQ(bind_rc, 0);
  CHECK_EQ(listen_rc, 0);
  CHECK_TRUE(bound.valid());

  Plan plan(thread.loop());
  plan.commands = {{"SET", "k", "v"}};
  Connection::Options dialer_conn_options;
  Connection::DialOptions dialer_dial_options;
  DirectDialer direct(thread.loop(), dialer_conn_options, dialer_dial_options);
  plan.pipe_options.dialer = &direct;
  plan.primary->script->push_back("-MOVED 77 127.0.0.1:" + std::to_string(bound.port()) + "\r\n");
  StartAllServers(&plan);
  UVPP_GO(thread.loop(), RunPlan(&plan));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plan.done.get() && AllServersDone(plan); }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return tcp_done.get(); }, 5s));
  plan.snap.with([](const RunSnap& snap) {
    CHECK_TRUE(snap.pipeline_ok);
    CHECK_EQ(snap.outcome_count, 1);
    CHECK_EQ(snap.outcomes[0].error, 0);
    CHECK_EQ(snap.outcomes[0].reply_type, static_cast<int>(Reply::Type::kStatus));
    CHECK_EQ(snap.outcomes[0].reply_text, std::string("OK"));
    CHECK_EQ(snap.outcomes[0].redirects, 1);
    CHECK_TRUE(snap.outcomes[0].redelivered);
    CHECK_EQ(snap.moved, 1u);
  });
  thread.RunInLoopSync([&]() { listener->Close(); });
  thread.Stop();
  thread.Join();
}

// --- SlotCache (header-only) -----------------------------------------------

UVPP_TEST(redis_pipeline, slot_cache_roundtrip_and_capacity) {
  SlotCache cache;
  CHECK_EQ(cache.capacity(), std::size_t{16384});
  CHECK_EQ(cache.size(), std::size_t{0});
  CHECK_FALSE(cache.Lookup(0).has_value());

  cache.Set(0, Endpoint::LoopbackIpv4(7001));
  cache.Set(16383, Endpoint::LoopbackIpv4(7002));
  CHECK_EQ(cache.size(), std::size_t{2});
  const auto first = cache.Lookup(0);
  CHECK_TRUE(first.has_value());
  CHECK_TRUE(*first == Endpoint::LoopbackIpv4(7001));
  const auto last = cache.Lookup(16383);
  CHECK_TRUE(last.has_value());
  CHECK_TRUE(*last == Endpoint::LoopbackIpv4(7002));

  cache.Set(0, Endpoint::LoopbackIpv4(7003));  // update in place
  CHECK_EQ(cache.size(), std::size_t{2});
  CHECK_TRUE(*cache.Lookup(0) == Endpoint::LoopbackIpv4(7003));

  cache.Invalidate(0);
  CHECK_EQ(cache.size(), std::size_t{1});
  CHECK_FALSE(cache.Lookup(0).has_value());

  // Out-of-domain slots are ignored, never stored.
  cache.Set(16384, Endpoint::LoopbackIpv4(7004));
  CHECK_FALSE(cache.Lookup(16384).has_value());
  CHECK_EQ(cache.size(), std::size_t{1});

  cache.Clear();
  CHECK_EQ(cache.size(), std::size_t{0});
  CHECK_FALSE(cache.Lookup(16383).has_value());

  // Small capacity: new entries past capacity are dropped, updates still apply.
  SlotCache small(2);
  CHECK_EQ(small.capacity(), std::size_t{2});
  small.Set(1, Endpoint::LoopbackIpv4(8001));
  small.Set(2, Endpoint::LoopbackIpv4(8002));
  small.Set(3, Endpoint::LoopbackIpv4(8003));
  CHECK_EQ(small.size(), std::size_t{2});
  CHECK_FALSE(small.Lookup(3).has_value());
  small.Set(1, Endpoint::LoopbackIpv4(8009));
  CHECK_TRUE(*small.Lookup(1) == Endpoint::LoopbackIpv4(8009));
}

// --- ParseRedirectEndpoint (header-only) ------------------------------------

UVPP_TEST(redis_pipeline, redirect_endpoint_parse) {
  const Endpoint v4_source = Endpoint::LoopbackIpv4(6379);
  const Endpoint v6_source = Endpoint::LoopbackIpv6(6379);

  Endpoint out;
  CHECK_TRUE(ParseRedirectEndpoint("127.0.0.1:7001", v4_source, &out));
  CHECK_TRUE(out == Endpoint::LoopbackIpv4(7001));

  CHECK_TRUE(ParseRedirectEndpoint("[::1]:7003", v4_source, &out));
  CHECK_TRUE(out == Endpoint::LoopbackIpv6(7003));

  // ":port" (empty host) keeps the source host, swaps the port.
  CHECK_TRUE(ParseRedirectEndpoint(":7002", v4_source, &out));
  CHECK_TRUE(out == Endpoint::LoopbackIpv4(7002));
  CHECK_TRUE(ParseRedirectEndpoint(":7004", v6_source, &out));
  CHECK_TRUE(out == Endpoint::LoopbackIpv6(7004));

  CHECK_TRUE(ParseRedirectEndpoint("127.0.0.1:65535", v4_source, &out));
  CHECK_EQ(out.port(), 65535);

  // Failures leave |out| untouched.
  Endpoint sentinel = Endpoint::LoopbackIpv4(9);
  out = sentinel;
  CHECK_FALSE(ParseRedirectEndpoint("", v4_source, &out));
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1", v4_source, &out));        // no port
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:", v4_source, &out));       // empty port
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:0", v4_source, &out));      // port 0
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:65536", v4_source, &out));  // overflow
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:07001", v4_source, &out));  // leading zero
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:+80", v4_source, &out));    // sign
  CHECK_FALSE(ParseRedirectEndpoint("redis-1.cluster:6379", v4_source, &out));  // hostname
  CHECK_FALSE(ParseRedirectEndpoint("localhost:6379", v4_source, &out));   // hostname
  CHECK_FALSE(ParseRedirectEndpoint("::1:7001", v4_source, &out));         // unbracketed IPv6
  CHECK_FALSE(ParseRedirectEndpoint(":7001", Endpoint{}, &out));           // no source host
  CHECK_FALSE(ParseRedirectEndpoint("127.0.0.1:7001", v4_source, nullptr));
  CHECK_TRUE(out == sentinel);
  CHECK_EQ(out.port(), 9);
}

}  // namespace