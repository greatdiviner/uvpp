// signaling:: 压测示例：N 条空闲连接 + 可选心跳风暴 + Prometheus 收尾。
//
// 用途不只是"跑个数字"：它把运维面的三件事串成一条可复现的线——
//
//   1. `OpsService` 挂在 `ServiceChain` 上，`stats` 请求能在压测**中途**取快照；
//   2. `ToPrometheus` 的输出可以直接喂给 Prometheus 的 file_sd / textfile collector；
//   3. 关停时打印最终快照，并用"接受数 == 关闭数 + 存活数"这条守恒关系自检。
//
//   ./uvpp_example_signaling_soak --connections 1000 --seconds 10 --storm
//
// `--storm` 把服务端心跳压到 20ms（默认 5s）：这是"节点被大量小包打满"的最短复现
// 路径，也是 KCP 信令在生产上真正会遇到的形状。退出码 1 = 有连接没建立起来，或守恒
// 关系不成立。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::Client;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::MemoryClientStore;
using uvpp::signaling::MemoryRoutingStore;
using uvpp::signaling::MessageType;
using uvpp::signaling::NodeSnapshot;
using uvpp::signaling::OpsOptions;
using uvpp::signaling::OpsService;
using uvpp::signaling::ParseSnapshot;
using uvpp::signaling::Server;
using uvpp::signaling::ServerDependencies;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::SnowflakeIds;
using uvpp::signaling::ToPrometheus;
using uvpp::signaling::Unknown;
using uvpp::signaling::UserId;

/// 压测不关心身份：token 一律通过，用户名就是 token 本身。
class AcceptAllAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<Result<UserId>> Verify(std::string_view token, const uvpp::signaling::ClientId*) override {
    co_return UserId{std::string(token)};
  }
};

struct Options {
  int connections = 1000;
  int seconds = 10;
  bool storm = false;
  std::chrono::milliseconds heartbeat{5000};
};

Options ParseArgs(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    if (std::strcmp(arg, "--connections") == 0 && i + 1 < argc) {
      options.connections = std::atoi(argv[++i]);
    } else if (std::strcmp(arg, "--seconds") == 0 && i + 1 < argc) {
      options.seconds = std::atoi(argv[++i]);
    } else if (std::strcmp(arg, "--storm") == 0) {
      options.storm = true;
    } else if (std::strcmp(arg, "--help") == 0) {
      std::printf("usage: %s [--connections N] [--seconds S] [--storm]\n", argv[0]);
      std::exit(0);
    }
  }
  if (options.connections < 1) {
    options.connections = 1;
  }
  if (options.seconds < 1) {
    options.seconds = 1;
  }
  if (options.storm) {
    options.heartbeat = 20ms;
  }
  return options;
}

/// 压测的全部状态。成员都是普通数据：协程帧里只有 `Soak*`，没有会失效的临时对象。
struct Soak {
  Options options;
  std::shared_ptr<Server> server;
  std::shared_ptr<OpsService> ops;
  std::vector<std::shared_ptr<Client>> clients;
  int failures = 0;
  int exit_code = 0;
};

Task<void> ConnectOne(std::shared_ptr<Client> client, Soak* soak) {
  auto connected = co_await client->Connect();
  if (!connected) {
    ++soak->failures;
  }
}

/// 用一个客户端拉一次快照，走的是线上协议（`stats` 请求），不是进程内读内存。
Task<void> ScrapeOnce(std::shared_ptr<Client> client) {
  Unknown request;
  request.type = MessageType::kStats;
  auto reply = co_await client->Request(uvpp::signaling::Message{request}, 5s);
  if (!reply) {
    std::fprintf(stderr, "stats: %s\n", uvpp::StrError(reply.error()).c_str());
    co_return;
  }
  auto* unknown = std::get_if<Unknown>(&*reply);
  if (unknown == nullptr) {
    std::fprintf(stderr, "stats: 非预期应答类型\n");
    co_return;
  }
  auto snapshot = ParseSnapshot(unknown->body);
  if (!snapshot) {
    std::fprintf(stderr, "stats: %s\n", uvpp::StrError(snapshot.error()).c_str());
    co_return;
  }
  std::printf("--- 压测中途走线上协议取到的快照 ---\n");
  std::printf("%s", ToPrometheus(*snapshot).c_str());
}

Task<void> RunSoak(Soak* soak) {
  auto loop = Loop::Current();

  OpsOptions ops_options;
  ops_options.node = "soak";
  auto ops = OpsService::Create(ops_options);
  if (!ops) {
    std::fprintf(stderr, "ops: %s\n", uvpp::StrError(ops.error()).c_str());
    soak->exit_code = 1;
    loop->Stop();
    co_return;
  }
  soak->ops = *ops;
  auto chain = ServiceChain::Create({soak->ops});
  if (!chain) {
    std::fprintf(stderr, "chain: %s\n", uvpp::StrError(chain.error()).c_str());
    soak->exit_code = 1;
    loop->Stop();
    co_return;
  }

  ServerOptions server_options;
  server_options.bind = Endpoint::LoopbackIpv4(0);
  server_options.node = "soak";
  server_options.heartbeat = soak->options.heartbeat;
  server_options.idle_timeout = 60s;

  ServerDependencies deps;
  deps.clients = std::make_shared<MemoryClientStore>();
  deps.routing = std::make_shared<MemoryRoutingStore>();
  deps.ids = std::make_shared<SnowflakeIds>(1);
  deps.auth = std::make_shared<AcceptAllAuth>();
  deps.service = *chain;

  auto server = Server::Create(loop, server_options, deps);
  if (!server) {
    std::fprintf(stderr, "server: %s\n", uvpp::StrError(server.error()).c_str());
    soak->exit_code = 1;
    loop->Stop();
    co_return;
  }
  soak->server = *server;
  soak->ops->AttachServer(soak->server);

  const Endpoint bound = soak->server->local_endpoint();
  auto serving = uvpp::Spawn(loop, soak->server->Serve());

  for (int i = 0; i < soak->options.connections; ++i) {
    ClientOptions client_options;
    client_options.server = bound;
    client_options.token = "soak-" + std::to_string(i);
    client_options.device_hint = "soak-" + std::to_string(i);
    auto client = Client::Create(loop, client_options);
    if (!client) {
      ++soak->failures;
      continue;
    }
    soak->clients.push_back(*client);
    UVPP_GO(loop, ConnectOne(*client, soak));
  }

  // 让连接建立并稳定：`--seconds` 是"压多久"，不是"等多久"。
  for (int spin = 0; spin < 500 && soak->server->session_count() < soak->clients.size(); ++spin) {
    co_await uvpp::SleepFor(10ms);
  }
  std::printf("soak: %zu/%d 条连接已建立（heartbeat %lld ms，storm=%s）\n",
              soak->server->session_count(), soak->options.connections,
              static_cast<long long>(soak->options.heartbeat.count()),
              soak->options.storm ? "on" : "off");

  int tick = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(soak->options.seconds);
  while (std::chrono::steady_clock::now() < deadline) {
    co_await uvpp::SleepFor(1000ms);
    const auto stats = soak->server->stats();
    std::printf("t+%ds sessions=%zu frames_in=%llu frames_out=%llu malformed=%llu not_online=%llu\n",
                ++tick, soak->server->session_count(),
                static_cast<unsigned long long>(stats.frames_in),
                static_cast<unsigned long long>(stats.frames_out),
                static_cast<unsigned long long>(stats.malformed),
                static_cast<unsigned long long>(stats.not_online));
    if (tick == 1 && !soak->clients.empty()) {
      UVPP_GO(loop, ScrapeOnce(soak->clients.front()));
    }
  }

  // 收尾：关掉客户端，让每条会话都走到 `Finish()`，再验守恒关系。
  // "接受数 == 关闭数 + 存活数" 不成立就说明有会话没走完关闭路径——这是最容易在
  // 压测里被忽视、上线后变成 fd 泄漏的一类 bug。
  for (const std::shared_ptr<Client>& client : soak->clients) {
    (void)co_await client->Close();
  }
  for (int spin = 0; spin < 500 && soak->server->session_count() != 0; ++spin) {
    co_await uvpp::SleepFor(10ms);
  }

  const auto stats = soak->server->stats();
  const NodeSnapshot snapshot = soak->ops->Snapshot();
  std::printf("--- 最终快照 ---\n");
  std::printf("%s", ToPrometheus(snapshot).c_str());
  std::printf("soak: accepted=%llu closed=%llu live=%zu\n",
              static_cast<unsigned long long>(stats.accepted),
              static_cast<unsigned long long>(stats.sessions_closed),
              soak->server->session_count());
  if (soak->failures != 0) {
    std::fprintf(stderr, "soak: %d 条连接建立失败\n", soak->failures);
    soak->exit_code = 1;
  }
  const std::uint64_t accounted =
      stats.sessions_closed + static_cast<std::uint64_t>(soak->server->session_count());
  if (accounted != stats.accepted) {
    std::fprintf(stderr, "soak: 会话账不平（accepted=%llu, closed+live=%llu）\n",
                 static_cast<unsigned long long>(stats.accepted),
                 static_cast<unsigned long long>(accounted));
    soak->exit_code = 1;
  }
  if (soak->exit_code == 0) {
    std::printf("soak: OK\n");
  }
  loop->Stop();
}

}  // namespace

int main(int argc, char** argv) {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  Soak soak;
  soak.options = ParseArgs(argc, argv);
  UVPP_GO(loop.get(), RunSoak(&soak));
  loop->Run();
  return soak.exit_code;
}
