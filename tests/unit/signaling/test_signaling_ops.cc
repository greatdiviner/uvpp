// signaling: 运维面（v3.34）—— `stats` 快照、Prometheus 文本、会话迁移。
//
// 这套用例守的是四件事，每条都对应一个真实会踩的坑：
//
//   * **快照是纯数据，编码/解码/格式化都能逐字节验证**：所以 `Pack`/`Parse`/`ToPrometheus`
//     的用例不碰 loop、不建 Server，跑得比网络用例快一个数量级。
//   * **畸形字段不能被读成 0**：计数器"归零"在监控上等于"这台机器挂了又活过来"，
//     比报错更危险。所以畸形 varint 必须在 `ParseSnapshot` 失败。
//   * **没开服务时不能静默**：`stats` 请求打到一个没装 OpsService 的节点上，必须回
//     `error{kUnsupported}`——沉默会让运维以为"网络问题"。
//   * **迁移的两条消息都要到**：`policy{reconnect_to}` 告诉去哪，`bye{kMigrate}` 断开；
//     只到一条，客户端要么不知道自己被迁移，要么不知道新地址。
//
// 场景一律写成"自由函数 + State 指针"：lambda 是临时对象，首个挂起之后就是 UAF。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

#include <uvpp/core/clock.h>
#include <uvpp/core/tlv.h>
#include <uvpp/version.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::ErrorReply;
using uvpp::signaling::MemoryClientStore;
using uvpp::signaling::MemoryRoutingStore;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::NodeSnapshot;
using uvpp::signaling::OpsOptions;
using uvpp::signaling::OpsService;
using uvpp::signaling::ParseSnapshot;
using uvpp::signaling::PackSnapshot;
using uvpp::signaling::Server;
using uvpp::signaling::ServerDependencies;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::ServerStats;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::SnowflakeIds;
using uvpp::signaling::Status;
using uvpp::signaling::ToPrometheus;
using uvpp::signaling::Unknown;

constexpr int kPending = 1 << 30;

class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<Result<uvpp::signaling::UserId>> Verify(std::string_view token,
                                               const ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return Error(UV_EACCES);
    }
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

// ---------------------------------------------------------------------------
// 只有运维面一个服务的最小节点
// ---------------------------------------------------------------------------

struct Node {
  std::shared_ptr<OpsService> ops;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

bool StartNode(LoopThread& thread, Node* node, OpsOptions ops_options) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    auto ops = OpsService::Create(std::move(ops_options));
    if (!ops) {
      return;
    }
    node->ops = *ops;
    auto chain = ServiceChain::Create({node->ops});
    if (!chain) {
      return;
    }

    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "n1";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    ServerDependencies deps;
    deps.clients = std::make_shared<MemoryClientStore>();
    deps.routing = std::make_shared<MemoryRoutingStore>();
    deps.ids = std::make_shared<SnowflakeIds>(7);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = *chain;
    auto created = Server::Create(thread.loop(), options, deps);
    if (!created) {
      return;
    }
    node->server = *created;
    node->port = node->server->local_endpoint().port();
    node->ops->AttachServer(node->server);
    UVPP_GO(thread.loop(), node->server->Serve());
    started = true;
  });
  return started;
}

std::shared_ptr<Client> MakeClient(LoopThread& thread, unsigned short port, const char* user) {
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = std::string("good:") + user;
    options.device_hint = user;
    auto created = Client::Create(thread.loop(), options);
    if (created) {
      client = *created;
    }
  });
  return client;
}

void Spawn(LoopThread& thread, Task<void> task) {
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), std::move(task)); });
}

Task<void> ConnectInto(std::shared_ptr<Client> client, ClientId* id, uvpp_test::Cell<int>* status) {
  auto connected = co_await client->Connect();
  if (!connected) {
    *status = connected.error();
    co_return;
  }
  *id = client->client_id();
  *status = 0;
}

/// 拉一次快照：`stats` 请求 → `Unknown{kStats}` → `ParseSnapshot`。
struct Scrape {
  std::shared_ptr<Client> client;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<unsigned> sessions{0};
  uvpp_test::Cell<unsigned> handshakes{0};
  uvpp_test::Cell<unsigned> frames_in{0};
  uvpp_test::Text node_name;
  uvpp_test::Text version;
};

Task<void> RunScrape(Scrape* s) {
  Unknown request;
  request.type = MessageType::kStats;
  auto reply = co_await s->client->Request(Message{request});
  if (!reply) {
    s->status = reply.error();
    co_return;
  }
  auto* unknown = std::get_if<Unknown>(&*reply);
  if (unknown == nullptr || unknown->type != MessageType::kStats) {
    s->status = -2;
    co_return;
  }
  auto snapshot = ParseSnapshot(unknown->body);
  if (!snapshot) {
    s->status = -3;
    co_return;
  }
  s->node_name.assign(snapshot->node.c_str(), snapshot->node.size());
  s->version.assign(snapshot->version.c_str(), snapshot->version.size());
  s->sessions = static_cast<unsigned>(snapshot->sessions);
  s->handshakes = static_cast<unsigned>(snapshot->server.handshakes);
  s->frames_in = static_cast<unsigned>(snapshot->server.frames_in);
  s->status = 0;
}

// ---------------------------------------------------------------------------
// 1. 快照：每个计数器都能原样往返，畸形字段必须失败
// ---------------------------------------------------------------------------

UVPP_TEST(ops, snapshot_round_trips_every_counter) {
  NodeSnapshot in;
  in.node = "node-a";
  in.version = "9.9.9";
  in.uptime_ms = 123456789;
  in.taken_unix = 1766400000;
  in.sessions = 7;
  in.clients = 11;
  in.routes = 13;
  in.loop.loop_count = 101;
  in.loop.events = 202;
  in.loop.events_waiting = 3;
  in.loop.idle_time_ns = 404;
  ServerStats& server = in.server;
  server.accepted = 1;
  server.handshakes = 2;
  server.frames_in = 3;
  server.frames_out = 4;
  server.bytes_in = 5;
  server.bytes_out = 6;
  server.rejected = 7;
  server.duplicates = 8;
  server.malformed = 9;
  server.delivered = 10;
  server.not_online = 11;
  server.sessions_closed = 12;
  server.offline_queued = 13;
  server.offline_replayed = 14;
  server.offline_dropped = 15;
  server.reachability_reports = 16;

  auto body = PackSnapshot(in);
  CHECK_TRUE(static_cast<bool>(body));
  auto out = ParseSnapshot(*body);
  CHECK_TRUE(static_cast<bool>(out));
  CHECK_EQ(out->node, in.node);
  CHECK_EQ(out->version, in.version);
  CHECK_EQ(out->uptime_ms, in.uptime_ms);
  CHECK_EQ(out->taken_unix, in.taken_unix);
  CHECK_EQ(out->sessions, in.sessions);
  CHECK_EQ(out->clients, in.clients);
  CHECK_EQ(out->routes, in.routes);
  CHECK_EQ(out->loop.loop_count, in.loop.loop_count);
  CHECK_EQ(out->loop.events, in.loop.events);
  CHECK_EQ(out->loop.events_waiting, in.loop.events_waiting);
  CHECK_EQ(out->loop.idle_time_ns, in.loop.idle_time_ns);
  CHECK_EQ(out->server.accepted, server.accepted);
  CHECK_EQ(out->server.handshakes, server.handshakes);
  CHECK_EQ(out->server.frames_in, server.frames_in);
  CHECK_EQ(out->server.frames_out, server.frames_out);
  CHECK_EQ(out->server.bytes_in, server.bytes_in);
  CHECK_EQ(out->server.bytes_out, server.bytes_out);
  CHECK_EQ(out->server.rejected, server.rejected);
  CHECK_EQ(out->server.duplicates, server.duplicates);
  CHECK_EQ(out->server.malformed, server.malformed);
  CHECK_EQ(out->server.delivered, server.delivered);
  CHECK_EQ(out->server.not_online, server.not_online);
  CHECK_EQ(out->server.sessions_closed, server.sessions_closed);
  CHECK_EQ(out->server.offline_queued, server.offline_queued);
  CHECK_EQ(out->server.offline_replayed, server.offline_replayed);
  CHECK_EQ(out->server.offline_dropped, server.offline_dropped);
  CHECK_EQ(out->server.reachability_reports, server.reachability_reports);

  // 空快照不占字节：字段为 0 就不写（线格式上"没有"和"是 0"等价）。
  NodeSnapshot empty;
  auto empty_body = PackSnapshot(empty);
  CHECK_TRUE(static_cast<bool>(empty_body));
  CHECK_EQ(empty_body->size(), 0u);
  auto empty_out = ParseSnapshot(*empty_body);
  CHECK_TRUE(static_cast<bool>(empty_out));
  CHECK_EQ(empty_out->sessions, 0u);
  CHECK_TRUE(empty_out->node.empty());

  // 未知 tag 不能误伤：新版本加的字段，旧版本解析器要照常工作。
  std::string forward = *body;
  forward.push_back(static_cast<char>(0x7F));  // tag
  forward.push_back(static_cast<char>(0x01));  // len
  forward.push_back(static_cast<char>(0x2A));  // value
  auto tolerant = ParseSnapshot(forward);
  CHECK_TRUE(static_cast<bool>(tolerant));
  CHECK_EQ(tolerant->sessions, in.sessions);

  // 畸形 varint（0x80 是续位但没有后续字节）：必须失败，不能折叠成 0。
  CHECK_EQ(uvpp::signaling::stats_tags::kSessions, 0x4Bu);
  std::string broken;
  broken.push_back(static_cast<char>(0x4B));
  broken.push_back(static_cast<char>(0x01));
  broken.push_back(static_cast<char>(0x80));
  auto rejected = ParseSnapshot(broken);
  CHECK_TRUE(!rejected);
}

// ---------------------------------------------------------------------------
// 2. Prometheus：标签转义、命名空间前缀、每行都是合法样本
// ---------------------------------------------------------------------------

namespace {

/// 逐行校验：注释行只能是 `# HELP` / `# TYPE`，样本行必须是 `name{标签} 数字`。
bool PrometheusTextIsWellFormed(const std::string& text, std::size_t* samples) {
  std::size_t lines = 0;
  std::size_t index = 0;
  while (index < text.size()) {
    auto end = text.find('\n', index);
    if (end == std::string::npos) {
      return false;  // 最后一行没有换行符：抓取点会拼坏下一条
    }
    std::string line = text.substr(index, end - index);
    index = end + 1;
    if (line.empty()) {
      return false;
    }
    if (line[0] == '#') {
      if (line.rfind("# HELP ", 0) != 0 && line.rfind("# TYPE ", 0) != 0) {
        return false;
      }
      continue;
    }
    auto space = line.rfind(' ');
    if (space == std::string::npos || space == 0) {
      return false;
    }
    const std::string value = line.substr(space + 1);
    char* stop = nullptr;
    const double parsed = std::strtod(value.c_str(), &stop);
    if (stop == nullptr || *stop != '\0' || !std::isfinite(parsed)) {
      return false;
    }
    // 名字段：`metric` 或 `metric{...}`，且引号必须成对（未转义的引号会把标签拼坏）。
    const std::string head = line.substr(0, space);
    auto brace = head.find('{');
    const std::string name = brace == std::string::npos ? head : head.substr(0, brace);
    if (name.empty()) {
      return false;
    }
    std::size_t quotes = 0;
    for (std::size_t i = 0; i < head.size(); ++i) {
      if (head[i] == '\\') {
        ++i;
        continue;
      }
      if (head[i] == '"') {
        ++quotes;
      }
    }
    if (quotes % 2 != 0) {
      return false;
    }
    ++lines;
  }
  if (samples != nullptr) {
    *samples = lines;
  }
  return lines > 0;
}

}  // namespace

UVPP_TEST(ops, prometheus_text_escapes_labels_and_honours_prefix) {
  NodeSnapshot snapshot;
  snapshot.node = "a\"b\\c";
  snapshot.version = "3.34.0";
  snapshot.uptime_ms = 2500;
  snapshot.sessions = 4;
  snapshot.clients = 0;  // 0 = 不导出这一行
  snapshot.routes = 6;
  snapshot.loop.loop_count = 9;
  snapshot.loop.events = 10;
  snapshot.loop.idle_time_ns = 1000000000;  // 1s
  snapshot.server.frames_in = 12;

  const std::string text = ToPrometheus(snapshot);
  CHECK_TRUE(text.find("uvpp_node_info{node=\"a\\\"b\\\\c\",version=\"3.34.0\"} 1\n") !=
             std::string::npos);
  CHECK_TRUE(text.find("uvpp_uptime_seconds{node=\"a\\\"b\\\\c\"} 2.500\n") !=
             std::string::npos);
  CHECK_TRUE(text.find("uvpp_loop_idle_seconds_total{node=\"a\\\"b\\\\c\"} 1.000\n") !=
             std::string::npos);
  CHECK_TRUE(text.find("# TYPE uvpp_sessions gauge\n") != std::string::npos);
  CHECK_TRUE(text.find("# TYPE uvpp_server_frames_in_total counter\n") != std::string::npos);
  // `clients == 0` 时不出现；`routes` 必须出现（探针配了才有值）。
  CHECK_TRUE(text.find("uvpp_clients{") == std::string::npos);
  CHECK_TRUE(text.find("uvpp_routes{") != std::string::npos);

  std::size_t samples = 0;
  CHECK_TRUE(PrometheusTextIsWellFormed(text, &samples));
  CHECK_TRUE(samples >= 18u);

  const std::string prefixed = ToPrometheus(snapshot, "acme");
  CHECK_TRUE(prefixed.find("acme_sessions{") != std::string::npos);
  CHECK_TRUE(prefixed.find("uvpp_sessions{") == std::string::npos);
  CHECK_TRUE(PrometheusTextIsWellFormed(prefixed, nullptr));

  // 空 prefix 退回默认命名空间，而不是生成 `_sessions` 这种没人认识的指标。
  const std::string fallback = ToPrometheus(snapshot, "");
  CHECK_TRUE(fallback.find("uvpp_sessions{") != std::string::npos);
}

// ---------------------------------------------------------------------------
// 3. `stats` 请求：一条请求换一份完整快照
// ---------------------------------------------------------------------------

UVPP_TEST(ops, stats_request_answers_a_snapshot) {
  LoopThread thread("uvpp.ops.stats");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, OpsOptions{}));

  Scrape state;
  state.client = MakeClient(thread, node.port, "scraper");
  CHECK_TRUE(state.client != nullptr);

  ClientId id;
  uvpp_test::Cell<int> connected{kPending};
  Spawn(thread, ConnectInto(state.client, &id, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != kPending; }, 10s));
  CHECK_EQ(connected.get(), 0);

  Spawn(thread, RunScrape(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 15s));
  CHECK_EQ(state.status.get(), 0);

  // 节点名来自 `ServerOptions::node`：运维面不能自带一份"我是谁"。
  CHECK_EQ(std::string(state.node_name), std::string("n1"));
  CHECK_EQ(std::string(state.version), std::string(UVPP_VERSION_STRING));
  CHECK_TRUE(state.sessions.get() >= 1u);
  CHECK_TRUE(state.handshakes.get() >= 1u);
  CHECK_TRUE(state.frames_in.get() >= 1u);

  std::uint64_t scrapes = 0;
  thread.RunInLoopSync([&]() { scrapes = node.ops->stats().scrapes; });
  CHECK_TRUE(scrapes >= 1u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 探针：计数来自存储而不是本节点缓存；`Snapshot()` 自己也算一次拉取
// ---------------------------------------------------------------------------

UVPP_TEST(ops, snapshot_reads_probe_counts_and_counts_scrapes) {
  LoopThread thread("uvpp.ops.probe");
  CHECK_EQ(thread.Start(), 0);

  auto clients = std::make_shared<std::atomic<std::size_t>>(5);
  auto routes = std::make_shared<std::atomic<std::size_t>>(6);
  OpsOptions options;
  options.node = "probe-node";
  options.clients = [clients] { return clients->load(); };
  options.routes = [routes] { return routes->load(); };

  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));

  NodeSnapshot first;
  NodeSnapshot second;
  std::uint64_t scrapes = 0;
  const std::int64_t before = uvpp::UnixSeconds();
  thread.RunInLoopSync([&]() {
    first = node.ops->Snapshot();
    clients->store(9);
    routes->store(10);
    second = node.ops->Snapshot();
    scrapes = node.ops->stats().scrapes;
  });

  CHECK_EQ(first.node, std::string("probe-node"));
  CHECK_EQ(first.clients, 5u);
  CHECK_EQ(first.routes, 6u);
  CHECK_EQ(second.clients, 9u);
  CHECK_EQ(second.routes, 10u);
  CHECK_EQ(scrapes, 2u);
  // 单调时钟算 uptime，墙上时钟只用来给"这份快照是什么时候的"打标。
  CHECK_TRUE(second.uptime_ms >= first.uptime_ms);
  CHECK_TRUE(second.taken_unix >= before - 1);
  CHECK_TRUE(second.taken_unix <= uvpp::UnixSeconds() + 1);
  // 这条节点没有客户端连上来：会话数必须是 0，而不是把探针的计数混进来。
  CHECK_EQ(second.sessions, 0u);

  // 没挂 Server 也要能出快照（只是 loop/server 全 0）：进程内 HTTP `/metrics`
  // 的典型装配顺序就是"先建 OpsService，再建 Server"。
  std::shared_ptr<OpsService> orphan;
  thread.RunInLoopSync([&]() {
    auto created = OpsService::Create(OpsOptions{});
    if (created) {
      orphan = *created;
    }
  });
  CHECK_TRUE(orphan != nullptr);
  NodeSnapshot bare;
  thread.RunInLoopSync([&]() { bare = orphan->Snapshot(); });
  CHECK_EQ(bare.node, std::string("unnamed"));
  CHECK_EQ(bare.sessions, 0u);
  CHECK_EQ(bare.server.accepted, 0u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4b. 三态契约：`Deferred()` 不回假失败，`Ignored()` 立刻回 `kUnsupported`
// ---------------------------------------------------------------------------
//
// 这一条是 v3.33 真 bug 的回归测试：那时候没有 `Deferred()`，"已接手、稍后回"只能
// 借用"不是我的"，于是核心给协商请求补了一个 `error{kUnsupported}`，客户端
// `Request()` 立刻配对到这个假失败，而真正的答复后到、被当成推送丢掉。

namespace {

constexpr MessageType kSlow = static_cast<MessageType>(0x91);
constexpr MessageType kNobody = static_cast<MessageType>(0x92);
constexpr std::uint32_t kSlowBodyTag = 0x01;

Task<void> ReplyLater(std::shared_ptr<Server> server, ClientId client, std::uint32_t request_id) {
  co_await uvpp::SleepFor(20ms);
  Unknown reply;
  reply.type = kSlow;
  std::string body;
  uvpp::tlv::Writer writer(&body);
  writer.WriteString(kSlowBodyTag, "later");
  reply.body = std::move(body);
  (void)co_await server->DeliverReply(client, request_id, Message{std::move(reply)}, 0);
}

/// 收下就返回 `Deferred()`，20ms 后自己用 `DeliverReply` 回。
class DeferredService final : public uvpp::signaling::Service,
                             public std::enable_shared_from_this<DeferredService> {
 public:
  void AttachServer(std::shared_ptr<Server> server) { server_ = server; }
  std::uint64_t deferred() const noexcept { return deferred_; }

  Task<Result<uvpp::signaling::ServiceReply>> Handle(std::shared_ptr<uvpp::signaling::Session> session,
                                                     const uvpp::signaling::Envelope& request) override {
    if (request.type != kSlow) {
      co_return uvpp::signaling::ServiceReply::Ignored();
    }
    auto server = server_.lock();
    if (!server || !session) {
      co_return Error(UV_ENOTCONN);
    }
    ++deferred_;
    UVPP_GO(server->loop(), ReplyLater(server, session->client_id(), request.request_id));
    co_return uvpp::signaling::ServiceReply::Deferred();
  }

 private:
  std::weak_ptr<Server> server_;
  std::uint64_t deferred_ = 0;
};

struct Deferred {
  std::shared_ptr<Client> client;
  std::shared_ptr<DeferredService> service;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<long long> slow_elapsed_ms{0};
  uvpp_test::Cell<int> slow_body_ok{0};
  uvpp_test::Cell<int> ignored_status{0};
  uvpp_test::Cell<long long> ignored_elapsed_ms{0};
  uvpp_test::Cell<int> stray_status{kPending};  // 期望 UV_ETIMEDOUT：收件箱里没有别的东西
};

Task<void> RunDeferred(Deferred* s) {
  const auto started = std::chrono::steady_clock::now();
  Unknown slow;
  slow.type = kSlow;
  auto replied = co_await s->client->Request(Message{slow}, 10s);
  s->slow_elapsed_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                           started)
          .count());
  if (!replied) {
    s->status = replied.error();
    co_return;
  }
  auto* unknown = std::get_if<Unknown>(&*replied);
  if (unknown == nullptr) {
    s->status = -2;
    co_return;
  }
  auto body = uvpp::tlv::Map::Parse(unknown->body, uvpp::tlv::Limits{});
  if (!body) {
    s->status = -3;
    co_return;
  }
  auto text = body->GetBytes(kSlowBodyTag);
  s->slow_body_ok = (text && *text == "later") ? 1 : 0;

  // 收件箱里不该有"顺手补的错误"：`Deferred` 的语义就是"这条请求的答复由业务给"。
  uvpp::Deadline drain(uvpp::Loop::Current(), 100ms);
  auto stray = co_await s->client->Receive(drain.Token());
  s->stray_status = stray ? 0 : stray.error();

  // 没有任何业务线认领的类型：必须**立刻**回 `kUnsupported`，而不是等满超时。
  const auto ignored_started = std::chrono::steady_clock::now();
  Unknown nobody;
  nobody.type = kNobody;
  auto rejected = co_await s->client->Request(Message{nobody}, 10s);
  s->ignored_elapsed_ms = static_cast<long long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                            ignored_started)
          .count());
  if (!rejected) {
    s->status = rejected.error();
    co_return;
  }
  auto* error = std::get_if<ErrorReply>(&*rejected);
  s->ignored_status = error != nullptr ? static_cast<int>(error->status) : -1;
  s->status = 0;
}

}  // namespace

UVPP_TEST(service, tri_state_reply_is_honoured) {
  LoopThread thread("uvpp.service.tristate");
  CHECK_EQ(thread.Start(), 0);

  Deferred state;
  // Server 必须活在测试作用域里：`Serve()` 挂着一条协程，但持有者一放手就会析构。
  std::shared_ptr<Server> keepalive;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto service = std::make_shared<DeferredService>();
    auto chain = ServiceChain::Create({service});
    if (!chain) {
      return;
    }
    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "n1";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    ServerDependencies deps;
    deps.clients = std::make_shared<MemoryClientStore>();
    deps.routing = std::make_shared<MemoryRoutingStore>();
    deps.ids = std::make_shared<SnowflakeIds>(7);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = *chain;
    auto server = Server::Create(thread.loop(), options, deps);
    if (!server) {
      return;
    }
    service->AttachServer(*server);
    state.service = service;
    keepalive = *server;
    port = keepalive->local_endpoint().port();
    UVPP_GO(thread.loop(), (*server)->Serve());
  });
  CHECK_TRUE(state.service != nullptr);
  CHECK_TRUE(port != 0);

  state.client = MakeClient(thread, port, "deferred");
  CHECK_TRUE(state.client != nullptr);

  ClientId id;
  uvpp_test::Cell<int> connected{kPending};
  Spawn(thread, ConnectInto(state.client, &id, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != kPending; }, 10s));
  CHECK_EQ(connected.get(), 0);

  Spawn(thread, RunDeferred(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 20s));
  CHECK_EQ(state.status.get(), 0);

  // `Deferred` 路径：拿到的是业务自己的答复，且**没有**被 20ms 之前的假失败抢走。
  CHECK_EQ(state.slow_body_ok.get(), 1);
  CHECK_TRUE(state.slow_elapsed_ms.get() >= 15);
  CHECK_TRUE(state.slow_elapsed_ms.get() < 2000);
  // 收件箱里没有别的东西：`Deadline` 到点是 `UV_ECANCELED`（取消），不是 `UV_ETIMEDOUT`。
  CHECK_EQ(state.stray_status.get(), UV_ECANCELED);

  // `Ignored` 路径：立刻失败，不是一个 `request_timeout` 的等待。
  CHECK_EQ(state.ignored_status.get(), static_cast<int>(Status::kUnsupported));
  CHECK_TRUE(state.ignored_elapsed_ms.get() < 1000);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 没开运维面：请求必须回 `kUnsupported`，而不是沉默
// ---------------------------------------------------------------------------

struct Denied {
  std::shared_ptr<Client> client;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<int> replied{kPending};  // 服务端回的错误码
};

Task<void> RunDenied(Denied* s) {
  Unknown request;
  request.type = MessageType::kStats;
  auto reply = co_await s->client->Request(Message{request});
  if (!reply) {
    s->status = reply.error();
    co_return;
  }
  auto* error = std::get_if<ErrorReply>(&*reply);
  s->replied = error != nullptr ? static_cast<int>(error->status) : -1;
  s->status = 0;
}

UVPP_TEST(ops, disabled_service_answers_unsupported) {
  LoopThread thread("uvpp.ops.denied");
  CHECK_EQ(thread.Start(), 0);

  OpsOptions options;
  options.expose_as_service = false;
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));

  Denied state;
  state.client = MakeClient(thread, node.port, "denied");
  CHECK_TRUE(state.client != nullptr);

  ClientId id;
  uvpp_test::Cell<int> connected{kPending};
  Spawn(thread, ConnectInto(state.client, &id, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != kPending; }, 10s));
  CHECK_EQ(connected.get(), 0);

  Spawn(thread, RunDenied(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 15s));
  CHECK_EQ(state.status.get(), 0);
  CHECK_EQ(state.replied.get(), static_cast<int>(Status::kUnsupported));

  // 关掉服务只关协议面：进程内导出照旧可用，这是 `/metrics` 端点的依赖。
  std::string text;
  thread.RunInLoopSync([&]() { text = node.ops->Prometheus(); });
  CHECK_TRUE(text.find("uvpp_sessions{") != std::string::npos);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 6. 会话迁移：`policy{reconnect_to}` + `bye{kMigrate}` 两条都要到
// ---------------------------------------------------------------------------

struct Migration {
  std::shared_ptr<Server> server;
  ClientId target;
  uvpp_test::Cell<int> status{kPending};
};

Task<void> RunMigrate(Migration* s) {
  auto migrated = co_await s->server->Migrate(s->target, "203.0.113.7:9000");
  s->status = migrated ? 0 : migrated.error();
}

UVPP_TEST(server, migrate_tells_the_client_where_to_reconnect) {
  LoopThread thread("uvpp.ops.migrate");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node, OpsOptions{}));

  std::shared_ptr<Client> client = MakeClient(thread, node.port, "mover");
  CHECK_TRUE(client != nullptr);

  ClientId id;
  uvpp_test::Cell<int> connected{kPending};
  Spawn(thread, ConnectInto(client, &id, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != kPending; }, 10s));
  CHECK_EQ(connected.get(), 0);

  Migration state;
  state.server = node.server;
  state.target = id;
  Spawn(thread, RunMigrate(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 10s));
  CHECK_EQ(state.status.get(), 0);

  // 客户端一侧：目标地址必须在断开之前记下来（先 `policy` 再 `bye` 的顺序保证这件事）。
  std::string target;
  bool disconnected = false;
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] {
        thread.RunInLoopSync([&]() {
          target = client->migration_target();
          disconnected = !client->connected();
        });
        return !target.empty() && disconnected;
      },
      10s));
  CHECK_EQ(target, std::string("203.0.113.7:9000"));

  thread.Stop();
  thread.Join();
}

}  // namespace
