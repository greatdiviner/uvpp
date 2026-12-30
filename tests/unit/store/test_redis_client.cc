// Tests for store::redis Client facade + metrics (任务书 §15/§16/§17、§18.9).
//
// Uses a loopback TCP fake Redis server that parses RESP2 commands. No real
// redis-server is required; §18.8 real-server tests live in
// test_redis_integration.cc and are opt-in via UVPP_TEST_REDIS_ENDPOINT.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uv.h>

#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/tcp_stream.h>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpStream;
using uvpp::metrics::MetricSink;
using uvpp::store::redis::Client;
using uvpp::store::redis::ClientOptions;
using uvpp::store::redis::Command;
using uvpp::store::redis::Connection;
using uvpp_test::Cell;

struct MetricPoint {
  std::string kind;
  std::string name;
  std::string labels;
  double value = 0;
};

class RecordingSink final : public MetricSink {
 public:
  void OnCounter(std::string_view name, double value, std::string_view labels, std::string_view) override {
    points.push_back(MetricPoint{"counter", std::string(name), std::string(labels), value});
  }
  void OnGauge(std::string_view name, double value, std::string_view labels, std::string_view) override {
    points.push_back(MetricPoint{"gauge", std::string(name), std::string(labels), value});
  }
  void OnHistogram(std::string_view name, double value, std::string_view labels, std::string_view) override {
    points.push_back(MetricPoint{"histogram", std::string(name), std::string(labels), value});
  }
  void OnEvent(std::string_view name, std::string_view labels, std::string_view) override {
    points.push_back(MetricPoint{"event", std::string(name), std::string(labels), 1});
  }
  double Sum(std::string_view name, std::string_view labels = {}) const {
    double total = 0;
    for (const auto& point : points) {
      if (point.name == name && (labels.empty() || point.labels == labels)) total += point.value;
    }
    return total;
  }
  bool Has(std::string_view name, std::string_view labels = {}) const {
    for (const auto& point : points) {
      if (point.name == name && (labels.empty() || point.labels == labels)) return true;
    }
    return false;
  }
  std::vector<MetricPoint> points;
};

bool ParseOneCommand(std::string_view in, std::size_t* pos, std::vector<std::string>* args) {
  std::size_t p = *pos;
  if (p >= in.size()) return false;
  auto line = [&](std::string_view* out) -> bool {
    const auto crlf = in.find("\r\n", p);
    if (crlf == std::string_view::npos) return false;
    *out = in.substr(p, crlf - p);
    p = crlf + 2;
    return true;
  };
  if (in[p] != '*') return false;
  std::string_view line_text;
  if (!line(&line_text)) return false;
  auto num = [](std::string_view text, std::size_t begin, std::size_t* out) -> bool {
    if (begin >= text.size()) return false;
    std::size_t value = 0;
    for (std::size_t i = begin; i < text.size(); ++i) {
      if (text[i] < '0' || text[i] > '9') return false;
      value = value * 10 + static_cast<std::size_t>(text[i] - '0');
    }
    *out = value;
    return true;
  };
  std::size_t argc = 0;
  if (line_text.empty() || !num(line_text, 1, &argc) || argc == 0) return false;
  args->clear();
  for (std::size_t i = 0; i < argc; ++i) {
    if (p >= in.size() || in[p] != '$') return false;
    if (!line(&line_text)) return false;
    std::size_t len = 0;
    if (line_text.empty() || !num(line_text, 1, &len) || in.size() - p < len + 2) return false;
    if (in[p + len] != '\r' || in[p + len + 1] != '\n') return false;
    args->push_back(std::string(in.substr(p, len)));
    p += len + 2;
  }
  *pos = p;
  return true;
}

struct FakeServer {
  Loop* loop = nullptr;
  std::shared_ptr<Tcp> listener;
  Endpoint bound;
  std::vector<std::shared_ptr<uvpp::Stream>> streams;
  std::function<std::string(const std::vector<std::string>&)> handler;
  int accepts = 0;

  explicit FakeServer(Loop* loop_in) : loop(loop_in) {}

  bool Start() {
    int create_error = 0;
    listener = Tcp::Create(loop, &create_error);
    if (!listener) return false;
    bool ok = false;
    loop->RunInLoopSync([&]() {
      if (listener->Bind(Endpoint::AnyIpv4(0)) != 0) return;
      bound = listener->Local();
      if (!bound.valid()) return;
      ok = listener->Listen(64, [this](int status, std::shared_ptr<Tcp> connection) {
        if (status != 0 || !connection) return;
        ++accepts;
        auto stream = TcpStream::Create(std::move(connection));
        if (!stream) return;
        streams.push_back(stream);
        UVPP_GO(loop, Serve(stream));
      }) == 0;
    });
    return ok;
  }

  Task<void> Serve(std::shared_ptr<uvpp::Stream> stream) {
    std::string pending;
    for (;;) {
      auto chunk = co_await stream->Read();
      if (!chunk) break;
      pending.append(*chunk);
      std::size_t pos = 0;
      std::string out;
      for (;;) {
        const std::size_t before = pos;
        std::vector<std::string> args;
        if (!ParseOneCommand(pending, &pos, &args)) {
          pos = before;
          break;
        }
        std::string reply = handler ? handler(args) : std::string("+OK\r\n");
        if (reply.find("PING") == 0) { /* never */ }
        out.append(reply);
      }
      pending.erase(0, pos);
      if (out.empty()) continue;
      auto written = co_await stream->Write(out);
      if (!written) break;
    }
  }

  void Shutdown() {
    loop->RunInLoopSync([&]() {
      if (listener) listener->Close();
      for (auto& stream : streams) stream->Close();
      streams.clear();
    });
  }
};

ClientOptions FastClientOptions() {
  ClientOptions options;
  options.conn.client_name.clear();
  options.conn.command_timeout = 500ms;
  options.dial.connect_timeout = 1000ms;
  options.pool.acquire_timeout = 1500ms;
  options.pool.max_idle = 2;
  options.pool.max_total = 4;
  options.pipeline.max_redirects = 2;
  return options;
}

struct Snap {
  int create = -9999;
  int exec_error = -9999;
  std::string exec_text;
  int pipe_error = -9999;
  std::size_t outcomes = 0;
  std::string out0;
  std::string out1;
  std::uint32_t moved = 0;
  std::uint32_t ask = 0;
  bool slot_found = false;
  Endpoint slot_endpoint;
  int close_acquire = 0;
};

UVPP_TEST(redis_client, create_validates_loop_endpoint_and_pool_options) {
  LoopThread thread("uvpp.redis.client1");
  CHECK_EQ(thread.Start(), 0);
  auto bad_loop = Client::Create(nullptr, Endpoint::LoopbackIpv4(6379), FastClientOptions());
  CHECK_EQ(bad_loop.error(), UV_EINVAL);

  ClientOptions bad_pool = FastClientOptions();
  bad_pool.pool.max_total = 0;
  auto p = Client::Create(thread.loop(), Endpoint::LoopbackIpv4(6379), bad_pool);
  CHECK_EQ(p.error(), UV_EINVAL);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_client, execute_and_pipeline_metrics_and_slot_cache) {
  LoopThread thread("uvpp.redis.client2");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  std::deque<std::string> canned;
  server.handler = [&](const std::vector<std::string>& args) -> std::string {
    if (!args.empty() && args[0] == "PING") return "+PONG\r\n";
    if (!canned.empty()) {
      std::string reply = std::move(canned.front());
      canned.pop_front();
      return reply;
    }
    return "+OK\r\n";
  };
  CHECK_TRUE(server.Start());

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options = FastClientOptions();
  options.sink = sink;

  Cell<bool> done{false};
  Cell<bool> done2{false};
  Cell<bool> ready{false};
  Snap snap;
  std::shared_ptr<Client> client;
  thread.loop()->RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), server.bound, options);
    snap.create = created ? 0 : created.error();
    if (created) client = *created;
    ready = true;
  });
  CHECK_EQ(snap.create, 0);
  CHECK_TRUE(ready.get());

  auto flow = [&]() -> Task<void> {
  canned.push_back("$5\r\nhello\r\n");
  Command get = Command::Of({"GET", "k"});
  auto first = co_await client->Execute(get);
  snap.exec_error = first ? 0 : first.error();
  if (first) snap.exec_text.assign(first->View().data(), first->View().size());

  canned.push_back("+OK\r\n");
  canned.push_back("$5\r\nworld\r\n");
  Command set = Command::Of({"SET", "k", "v"});
  Command get2 = Command::Of({"GET", "k"});
  std::vector<Command> batch;
  batch.push_back(std::move(set));
  batch.push_back(std::move(get2));
  auto piped = co_await client->Pipeline(std::span<const Command>(batch));
  snap.pipe_error = piped ? 0 : piped.error();
  if (piped) {
    snap.outcomes = piped->outcomes.size();
    snap.moved = piped->moved;
    snap.ask = piped->ask;
    if (!piped->outcomes.empty()) {
      snap.out0.assign(piped->outcomes[0].reply.View().data(), piped->outcomes[0].reply.View().size());
    }
    if (piped->outcomes.size() > 1) {
      snap.out1.assign(piped->outcomes[1].reply.View().data(), piped->outcomes[1].reply.View().size());
    }
  }
  done = true;
  co_return;
  };
  UVPP_GO(thread.loop(), flow());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms));
  CHECK_EQ(snap.exec_error, 0);
  CHECK_EQ(snap.exec_text, std::string("hello"));
  CHECK_EQ(snap.pipe_error, 0);
  CHECK_EQ(snap.outcomes, std::size_t{2});
  CHECK_EQ(snap.out0, std::string("OK"));
  CHECK_EQ(snap.out1, std::string("world"));
  CHECK_EQ(snap.moved, std::uint32_t{0});
  CHECK_TRUE(sink->Has("redis.cmd.total", "op=GET"));
  CHECK_TRUE(sink->Has("redis.cmd.total", "op=SET"));
  CHECK_TRUE(sink->Has("redis.pipeline.batches"));
  CHECK_TRUE(sink->Has("redis.pipeline.commands"));
  CHECK_TRUE(sink->Has("redis.cmd.latency_us"));
  CHECK_TRUE(sink->Has("redis.slot.cache_size"));
  CHECK_TRUE(sink->Has("redis.pool.idle"));
  CHECK_TRUE(sink->Has("redis.conn.created"));
  CHECK_GE(sink->Sum("redis.conn.created"), 1.0);

  thread.loop()->RunInLoopSync([&]() { client->Close(); });
  CHECK_EQ(client->idle(), std::size_t{0});
  CHECK_EQ(client->total(), std::size_t{0});
  // Closed client rejects new calls with UV_EBUSY.
  auto flow2 = [&]() -> Task<void> {
  Command ping = Command::Of({"PING"});
  auto res = co_await client->Execute(ping);
  snap.close_acquire = res ? 0 : res.error();
  done2 = true;
  co_return;
  };
  UVPP_GO(thread.loop(), flow2());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done2.get(); }, 5000ms));
  CHECK_EQ(snap.close_acquire, UV_EBUSY);
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_client, pipeline_replays_moved_on_target_and_learns_slot) {
  LoopThread thread("uvpp.redis.client3");
  CHECK_EQ(thread.Start(), 0);
  FakeServer a(thread.loop());
  FakeServer b(thread.loop());
  std::deque<std::string> canned_a;
  std::deque<std::string> canned_b;
  a.handler = [&](const std::vector<std::string>& args) -> std::string {
    if (!args.empty() && args[0] == "PING") return "+PONG\r\n";
    if (!canned_a.empty()) {
      std::string reply = std::move(canned_a.front());
      canned_a.pop_front();
      return reply;
    }
    return "+OK\r\n";
  };
  b.handler = [&](const std::vector<std::string>& args) -> std::string {
    if (!args.empty() && args[0] == "PING") return "+PONG\r\n";
    if (!canned_b.empty()) {
      std::string reply = std::move(canned_b.front());
      canned_b.pop_front();
      return reply;
    }
    return "+OK\r\n";
  };
  CHECK_TRUE(a.Start());
  CHECK_TRUE(b.Start());

  const std::string moved_reply =
      "-MOVED 42 127.0.0.1:" + std::to_string(static_cast<int>(b.bound.port())) + "\r\n";
  canned_a.push_back(moved_reply);
  canned_b.push_back("$2\r\nok\r\n");

  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options = FastClientOptions();
  options.sink = sink;
  Cell<bool> done{false};
  Snap snap;
  std::shared_ptr<Client> client;
  thread.loop()->RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), a.bound, options);
    snap.create = created ? 0 : created.error();
    if (created) client = *created;
  });
  CHECK_EQ(snap.create, 0);

  auto flow = [&]() -> Task<void> {
  Command get = Command::Of({"GET", "hot"});
  std::vector<Command> batch;
  batch.push_back(std::move(get));
  auto piped = co_await client->Pipeline(batch);
  snap.pipe_error = piped ? 0 : piped.error();
  if (piped) {
    snap.outcomes = piped->outcomes.size();
    snap.moved = piped->moved;
    if (!piped->outcomes.empty()) {
      snap.out0.assign(piped->outcomes[0].reply.View().data(), piped->outcomes[0].reply.View().size());
    }
  }
  if (client->slots()->Lookup(42)) {
    snap.slot_found = true;
    snap.slot_endpoint = *client->slots()->Lookup(42);
  }
  done = true;
  co_return;
  };
  UVPP_GO(thread.loop(), flow());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms));
  CHECK_EQ(snap.pipe_error, 0);
  CHECK_EQ(snap.outcomes, std::size_t{1});
  CHECK_EQ(snap.out0, std::string("ok"));
  CHECK_EQ(snap.moved, std::uint32_t{1});
  CHECK_TRUE(snap.slot_found);
  CHECK_EQ(snap.slot_endpoint.port(), b.bound.port());
  CHECK_TRUE(sink->Has("redis.redirect.moved"));
  CHECK_GE(sink->Sum("redis.redirect.moved"), 1.0);

  thread.loop()->RunInLoopSync([&]() { client->Close(); });
  a.Shutdown();
  b.Shutdown();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_client, execute_surfaces_timeout_error_and_metrics) {
  LoopThread thread("uvpp.redis.client4");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  server.handler = [&](const std::vector<std::string>& args) -> std::string {
    if (!args.empty() && args[0] == "PING") return "+PONG\r\n";
    return "-ERR boom\r\n";
  };
  CHECK_TRUE(server.Start());
  auto sink = std::make_shared<RecordingSink>();
  ClientOptions options = FastClientOptions();
  options.sink = sink;
  Cell<bool> done{false};
  Snap snap;
  std::shared_ptr<Client> client;
  thread.loop()->RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), server.bound, options);
    snap.create = created ? 0 : created.error();
    if (created) client = *created;
  });
  CHECK_EQ(snap.create, 0);
  auto flow = [&]() -> Task<void> {
  Command cmd = Command::Of({"GET", "missing"});
  auto res = co_await client->Execute(cmd);
  snap.exec_error = res ? 0 : res.error();
  if (res) snap.exec_text.assign(res->View().data(), res->View().size());
  done = true;
  co_return;
  };
  UVPP_GO(thread.loop(), flow());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms));
  CHECK_EQ(snap.exec_error, 0);  // Redis -ERR is a value, not a transport error
  CHECK_EQ(snap.exec_text, std::string("ERR boom"));
  CHECK_TRUE(sink->Has("redis.cmd.errors", "kind=generic"));
  CHECK_EQ(sink->Sum("redis.cmd.errors"), 1.0);
  thread.loop()->RunInLoopSync([&]() { client->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(redis_client, cancel_token_and_close_paths) {
  LoopThread thread("uvpp.redis.client5");
  CHECK_EQ(thread.Start(), 0);
  FakeServer server(thread.loop());
  server.handler = [&](const std::vector<std::string>& args) -> std::string {
    if (!args.empty() && args[0] == "PING") return "+PONG\r\n";
    return "+OK\r\n";
  };
  CHECK_TRUE(server.Start());
  Cell<bool> done{false};
  Snap snap;
  std::shared_ptr<Client> client;
  thread.loop()->RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), server.bound, FastClientOptions());
    snap.create = created ? 0 : created.error();
    if (created) client = *created;
  });
  CHECK_EQ(snap.create, 0);
  auto flow = [&]() -> Task<void> {
  CancelSource source(thread.loop());
  auto token = source.Token();
  source.Cancel();
  Command cmd = Command::Of({"GET", "k"});
  auto res = co_await client->Execute(cmd, token);
  snap.exec_error = res ? 0 : res.error();
  done = true;
  co_return;
  };
  UVPP_GO(thread.loop(), flow());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get(); }, 5000ms));
  CHECK_EQ(snap.exec_error, UV_ECANCELED);
  thread.loop()->RunInLoopSync([&]() { client->Close(); });
  server.Shutdown();
  thread.Stop();
  thread.Join();
}

}  // namespace
