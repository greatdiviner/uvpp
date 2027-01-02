// uvpp - uvppd 可执行文件（PLAN-SIGNALING §14 L9 第二片）。
//
// 这一片只做一件事：把 `signaling::UvppdDaemon` 从「可单测的对象」变成「可启动的进程」——
// 命令行/配置文件、TLS 监听装配、accept 循环、`/healthz` `/readyz` `/metrics` 运维面、
// SIGTERM 平滑退出。信号端口映射、Redis 会话/幂等写路径、compose 部署仍留给后续切片。
//
//   uvppd --node-id sig-xa-01 --listen 0.0.0.0:8443 --cert server.pem --key server.key \
//         --admin-listen 127.0.0.1:9101
//
//   --quic-listen 0.0.0.0:8443 同时开 QUIC（同一份 cert/key）；QUIC 与 TLS/TCP、WSS 三条入口
//   并行，`Access` 看到的 `TransportType::kQuic` 与另外两条没有区别。
//
// 退出码：0 正常排空退出；1 启动失败（参数/监听/证书）；2 运行期错误。
//
// SPDX-License-Identifier: MIT

#include <uvpp/uvpp.h>
#include <uvpp/signaling/quic_access.h>
#include <uvpp/signaling/session_route.h>
#include <uvpp/store/redis/redis_connection.h>
#include <uvpp/store/redis/redis_subscriber.h>
#include <uvpp/transport/stream_adapter.h>
#include <uvpp/transport/udp.h>
#include <uvpp/web/websocket.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

constexpr const char* kWssSubprotocol = "uvpp-signal";

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;
using uvpp::TlsContext;
using uvpp::TlsOptions;
using uvpp::TlsStream;
using uvpp::http::Connection;
using uvpp::http::Method;
using uvpp::http::Response;
using uvpp::signaling::MemoryAccessPeerAuthenticator;
using uvpp::signaling::UvppdDaemon;
using uvpp::transport::WsStreamAdapter;
using uvpp::signaling::UvppdOptions;
using uvpp::signaling::UvppdRemoteRooms;
using uvpp::signaling::wire::TransportType;

struct Config {
  UvppdOptions options;
  std::string listen;
  std::string admin_listen = "127.0.0.1:9101";
  std::string cert;
  std::string key;
  std::string wss_listen;
  std::string quic_listen;
  std::string wss_path = "/ws";
  std::string redis_url;
  bool wss_requested = false;
  bool rooms = false;
  std::size_t room_max_members = 0;
  bool push_node = false;
  std::size_t push_node_max_members = 0;
  std::size_t push_node_max_fanout = 0;
  double tenant_rate = 0.0;
  double tenant_burst = 0.0;
  bool show_help = false;
  bool show_version = false;
  bool load_certificate = false;
};

void PrintUsage() {
  std::printf(
      "uvppd %s - signaling + access daemon\n"
      "\n"
      "usage: uvppd [options]\n"
      "\n"
      "  --node-id <id>              node identity (metrics label, registry key)\n"
      "  --region <name>             region label\n"
      "  --listen <ip:port>          TLS/TCP signaling listener (needs --cert/--key)\n"
      "  --wss-listen <ip:port>      WSS listener for browsers (needs --cert/--key)\n"
      "  --quic-listen <ip:port>     QUIC listener, one UDP socket per connection (needs --cert/--key)\n"
      "  --wss-path <path>           WebSocket upgrade path (default /ws)\n"
      "  --admin-listen <ip:port>    /healthz /readyz /metrics over plain HTTP\n"
      "  --redis-url <host:port>     use Redis for sig:session / sig:conn (needs UVPP_REDIS=ON)\n"
      "  --cert <file>               PEM certificate chain\n"
      "  --key <file>                PEM private key\n"
      "  --max-connections <n>       accept cap (default 1024)\n"
      "  --shutdown-grace-ms <n>     drain grace before forced close (default 5000)\n"
      "  --heartbeat-timeout-ms <n>  idle timeout (default 45000)\n"
      "  --rooms                     handle room.join/leave/fanout in-process (fan-out push)\n"
      "  --room-max-members <n>      per-room member cap (default 8192, needs --rooms)\n"
      "  --push-node                 cross-node rooms over Redis (sig:room / sig:route / sig:push;\n"
      "                              needs --redis-url and excludes --rooms)\n"
      "  --push-node-max-members <n> per-room member cap in cross-node mode (default 8192)\n"
      "  --push-node-max-fanout <n>  max targets fanned out per announce (default 8192)\n"
      "  --tenant-rate-limit <n>     tenant-tier tokens per second (default 200)\n"
      "  --tenant-burst <n>          tenant-tier burst size (default 400)\n"
      "  --config <file>             key = value config, flags win over file\n"
      "  --version                   print version and exit\n"
      "  --help                      this text\n",
      UVPP_VERSION_STRING);
}

bool ReadFile(const std::string& path, std::string* out) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  *out = std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  return true;
}

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
  std::size_t end = text.size();
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) --end;
  return std::string(text.substr(begin, end - begin));
}

// 配置文件只支持 `key = value`，够运维写死节点身份与监听，不引 JSON 解析器。
bool ApplyConfigLine(const std::string& line, Config* config, std::string* error) {
  const std::string trimmed = Trim(line);
  if (trimmed.empty() || trimmed[0] == '#') return true;
  const std::size_t eq = trimmed.find('=');
  if (eq == std::string::npos) {
    *error = "config: missing '=' in: " + trimmed;
    return false;
  }
  const std::string key = Trim(trimmed.substr(0, eq));
  const std::string value = Trim(trimmed.substr(eq + 1));
  auto assign = [&](std::string* field) {
    *field = value;
    return true;
  };
  auto number = [&](auto* field) {
    char* end = nullptr;
    const long long parsed = std::strtoll(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0') return false;
    *field = static_cast<typename std::remove_reference<decltype(*field)>::type>(parsed);
    return true;
  };
  if (key == "node_id") return assign(&config->options.node_id);
  if (key == "region") return assign(&config->options.region);
  if (key == "listen") return assign(&config->listen);
  if (key == "admin_listen") return assign(&config->admin_listen);
  if (key == "wss_listen") return assign(&config->wss_listen);
  if (key == "quic_listen") return assign(&config->quic_listen);
  if (key == "wss_path") return assign(&config->wss_path);
  if (key == "redis_url") return assign(&config->redis_url);
  if (key == "cert") return assign(&config->cert);
  if (key == "key") return assign(&config->key);
  if (key == "max_connections") return number(&config->options.max_connections);
  if (key == "shutdown_grace_ms") return number(&config->options.shutdown_grace);
  if (key == "heartbeat_timeout_ms") return number(&config->options.heartbeat_timeout);
  *error = "config: unknown key: " + key;
  return false;
}

bool ParseArgs(int argc, char** argv, Config* config, int* exit_code) {
  std::vector<std::string> args(argv + 1, argv + argc);
  // 先处理 --config，再让命令行覆盖文件：运维习惯「文件写默认、命令行改本次」。
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] != "--config" || i + 1 >= args.size()) continue;
    std::string content;
    if (!ReadFile(args[i + 1], &content)) {
      std::fprintf(stderr, "uvppd: cannot read config %s\n", args[i + 1].c_str());
      *exit_code = 1;
      return false;
    }
    std::size_t begin = 0;
    while (begin <= content.size()) {
      const std::size_t end = content.find('\n', begin);
      const std::string line = content.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
      std::string error;
      if (!ApplyConfigLine(line, config, &error)) {
        std::fprintf(stderr, "uvppd: %s\n", error.c_str());
        *exit_code = 1;
        return false;
      }
      if (end == std::string::npos) break;
      begin = end + 1;
    }
  }

  auto next = [&](std::size_t* i, const char* flag) -> const char* {
    if (*i + 1 >= args.size()) {
      std::fprintf(stderr, "uvppd: %s needs a value\n", flag);
      return nullptr;
    }
    return args[++(*i)].c_str();
  };
  auto parse_ms = [](const char* text, std::chrono::milliseconds* out) {
    char* end = nullptr;
    const long long parsed = std::strtoll(text, &end, 10);
    if (end == text || *end != '\0' || parsed < 0) return false;
    *out = std::chrono::milliseconds(parsed);
    return true;
  };
  auto parse_size = [](const char* text, std::size_t* out) {
    char* end = nullptr;
    const long long parsed = std::strtoll(text, &end, 10);
    if (end == text || *end != '\0' || parsed < 0) return false;
    *out = static_cast<std::size_t>(parsed);
    return true;
  };

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& arg = args[i];
    if (arg == "--help" || arg == "-h") {
      config->show_help = true;
      return true;
    }
    if (arg == "--version") {
      config->show_version = true;
      return true;
    }
    if (arg == "--config") {
      ++i;  // 已在上面读过
      continue;
    }
    if (arg == "--node-id") {
      const char* value = next(&i, "--node-id");
      if (value == nullptr) return false;
      config->options.node_id = value;
      continue;
    }
    if (arg == "--region") {
      const char* value = next(&i, "--region");
      if (value == nullptr) return false;
      config->options.region = value;
      continue;
    }
    if (arg == "--listen") {
      const char* value = next(&i, "--listen");
      if (value == nullptr) return false;
      config->listen = value;
      continue;
    }
    if (arg == "--wss-listen") {
      const char* value = next(&i, "--wss-listen");
      if (value == nullptr) return false;
      config->wss_listen = value;
      config->wss_requested = true;
      continue;
    }
    if (arg == "--quic-listen") {
      const char* value = next(&i, "--quic-listen");
      if (value == nullptr) return false;
      config->quic_listen = value;
      continue;
    }
    if (arg == "--wss-path") {
      const char* value = next(&i, "--wss-path");
      if (value == nullptr) return false;
      config->wss_path = value;
      continue;
    }
    if (arg == "--redis-url") {
      const char* value = next(&i, "--redis-url");
      if (value == nullptr) return false;
      config->redis_url = value;
      continue;
    }
    if (arg == "--admin-listen") {
      const char* value = next(&i, "--admin-listen");
      if (value == nullptr) return false;
      config->admin_listen = value;
      continue;
    }
    if (arg == "--cert") {
      const char* value = next(&i, "--cert");
      if (value == nullptr) return false;
      config->cert = value;
      continue;
    }
    if (arg == "--key") {
      const char* value = next(&i, "--key");
      if (value == nullptr) return false;
      config->key = value;
      continue;
    }
    if (arg == "--max-connections") {
      const char* value = next(&i, "--max-connections");
      if (value == nullptr || !parse_size(value, &config->options.max_connections)) return false;
      continue;
    }
    if (arg == "--rooms") {
      config->rooms = true;
      continue;
    }
    if (arg == "--room-max-members") {
      const char* value = next(&i, "--room-max-members");
      if (value == nullptr || !parse_size(value, &config->room_max_members)) return false;
      continue;
    }
    if (arg == "--push-node") {
      config->push_node = true;
      continue;
    }
    if (arg == "--push-node-max-members") {
      const char* value = next(&i, "--push-node-max-members");
      if (value == nullptr || !parse_size(value, &config->push_node_max_members)) return false;
      continue;
    }
    if (arg == "--push-node-max-fanout") {
      const char* value = next(&i, "--push-node-max-fanout");
      if (value == nullptr || !parse_size(value, &config->push_node_max_fanout)) return false;
      continue;
    }
    if (arg == "--tenant-rate-limit") {
      const char* value = next(&i, "--tenant-rate-limit");
      if (value == nullptr) return false;
      config->tenant_rate = std::atof(value);
      continue;
    }
    if (arg == "--tenant-burst") {
      const char* value = next(&i, "--tenant-burst");
      if (value == nullptr) return false;
      config->tenant_burst = std::atof(value);
      continue;
    }
    if (arg == "--shutdown-grace-ms") {
      const char* value = next(&i, "--shutdown-grace-ms");
      if (value == nullptr || !parse_ms(value, &config->options.shutdown_grace)) return false;
      continue;
    }
    if (arg == "--heartbeat-timeout-ms") {
      const char* value = next(&i, "--heartbeat-timeout-ms");
      if (value == nullptr || !parse_ms(value, &config->options.heartbeat_timeout)) return false;
      continue;
    }
    std::fprintf(stderr, "uvppd: unknown argument: %s (try --help)\n", arg.c_str());
    *exit_code = 1;
    return false;
  }
  if (config->tenant_rate > 0.0) {
    config->options.rate_limit.tenant.rate_per_second = config->tenant_rate;
  }
  if (config->tenant_burst > 0.0) {
    config->options.rate_limit.tenant.burst = config->tenant_burst;
  }
  if (config->rooms) {
    config->options.enable_rooms = true;
    if (config->room_max_members != 0) {
      config->options.room_options.max_members_per_room = config->room_max_members;
      config->options.room_options.max_fanout_per_message =
          std::max<std::size_t>(config->room_max_members, 1);
    }
  }
  if (config->push_node) {
    if (config->rooms) {
      // 两个真相：本地成员表与跨节点目录会各说各话（daemon 里也这么拒，这里提前说人话）。
      std::fprintf(stderr, "uvppd: --push-node and --rooms are mutually exclusive\n");
      *exit_code = 1;
      return false;
    }
    if (config->redis_url.empty()) {
      std::fprintf(stderr, "uvppd: --push-node needs --redis-url (sig:room / sig:route / sig:push)\n");
      *exit_code = 1;
      return false;
    }
  }
  config->load_certificate = !config->cert.empty() || !config->key.empty();
  if (config->load_certificate && (config->cert.empty() || config->key.empty())) {
    std::fprintf(stderr, "uvppd: --cert and --key must be given together\n");
    *exit_code = 1;
    return false;
  }
  if (!config->listen.empty() && !config->load_certificate) {
    std::fprintf(stderr, "uvppd: --listen requires --cert/--key (TLS/TCP only in this slice)\n");
    *exit_code = 1;
    return false;
  }
  if (config->wss_requested && config->wss_path.empty()) {
    std::fprintf(stderr, "uvppd: --wss-path must not be empty\n");
    *exit_code = 1;
    return false;
  }
  return true;
}

Task<void> Reply(Connection& connection, int status, std::string content_type, std::string body) {
  Response response;
  response.status = status;
  response.headers.Set("Content-Type", std::move(content_type));
  response.headers.Set("Server", "uvppd/" UVPP_VERSION_STRING);
  (void)co_await connection.WriteResponse(response, body);
  co_return;
}

std::string HealthBody(const UvppdDaemon& daemon) {
  const auto health = daemon.health();
  const std::string phase(uvpp::signaling::AccessPhaseName(health.phase));
  char buffer[256];
  std::snprintf(buffer, sizeof(buffer),
                "{\"status\":\"%s\",\"phase\":\"%s\",\"serving\":%s,\"connections\":%zu,"
                "\"uptime_ms\":%llu,\"node_id\":\"%s\",\"version\":\"%s\"}\n",
                health.status.c_str(), phase.c_str(),
                health.serving ? "true" : "false", health.connections,
                static_cast<unsigned long long>(health.uptime_ms), health.node_id.c_str(),
                health.version.c_str());
  return buffer;
}

Task<void> ServeAdmin(std::shared_ptr<Stream> stream, std::shared_ptr<UvppdDaemon> daemon) {
  auto connection = uvpp::http::Connection::Create(std::move(stream));
  if (connection == nullptr) co_return;
  for (;;) {
    auto request = co_await connection->ReadRequest();
    if (!request) break;
    if (request->method != Method::kGet && request->method != Method::kHead) {
      co_await Reply(*connection, 405, "text/plain", "only GET/HEAD\n");
    } else if (request->target == "/healthz" || request->target == "/readyz") {
      const auto health = daemon->health();
      const bool serving = request->target == "/healthz" ? health.status != "stopped" : health.serving;
      co_await Reply(*connection, serving ? 200 : 503, "application/json", HealthBody(*daemon));
    } else if (request->target == "/metrics") {
      co_await Reply(*connection, 200, "text/plain; version=0.0.4", daemon->MetricsText());
    } else {
      co_await Reply(*connection, 404, "text/plain", "no such route\n");
    }
    if (!connection->keep_alive()) break;
  }
  // 最后一个响应必须排空再放手：`TcpStream` 把小响应攒在 cork 缓冲里等下一次读事件，
  // 直接 `co_return` 会把 `/healthz`、`/readyz` 这类短回答连同流一起丢掉（客户端只
  // 看到空连接）。排空期探针正是走这条路，所以这一步是"排空期还得能观测"的前提。
  (void)co_await connection->Finish();
}

Task<void> ServeWss(std::shared_ptr<uvpp::http::Server> server) {
  auto served = co_await server->Serve();
  (void)served;
  co_return;
}

/// `sig:push:{node}` 的订阅连接：pub/sub 要一条**独占**连接（进订阅态后不能跑普通命令，
/// 也不走池），所以这里自己拨、自己建 `Subscriber`，挂到总线上再起泵。
/// 断线由 `RedisClusterBus::RunForever` 自愈（退避 + `Reattach` 重放订阅），与 `sig:kick`
/// 用的是同一套策略——两条通道的性子完全一样，不该有两套退避。
#if UVPP_HAS_REDIS
Task<void> ServePushChannel(Loop* loop, std::shared_ptr<uvpp::signaling::RedisClusterBus> bus,
                           std::string node_id, std::string endpoint_text,
                           uvpp::store::redis::Connection::Options conn_options,
                           uvpp::store::redis::Connection::DialOptions dial_options) {
  std::uint32_t attempt = 0;
  for (;;) {
    Endpoint endpoint = Endpoint::FromString(endpoint_text.c_str());
    auto connection =
        co_await uvpp::store::redis::Connection::Dial(loop, endpoint, conn_options, dial_options);
    if (!connection) {
      uvpp::signaling::KickReconnectOptions policy;
      co_await uvpp::SleepFor(uvpp::signaling::KickReconnectDelay(attempt, policy));
      ++attempt;
      continue;
    }
    auto subscriber = co_await uvpp::store::redis::Subscriber::Create(*connection);
    if (!subscriber) {
      uvpp::signaling::KickReconnectOptions policy;
      co_await uvpp::SleepFor(uvpp::signaling::KickReconnectDelay(attempt, policy));
      ++attempt;
      continue;
    }
    auto attached = co_await bus->AttachSubscriber(*subscriber);
    if (!attached) {
      std::fprintf(stderr, "uvppd: sig:push subscriber attach: %s\n",
                   uvpp::StrError(attached.error()).c_str());
      co_return;
    }
    std::printf("uvppd: sig:push:%s subscribed on %s (self-healing)\n", node_id.c_str(),
                endpoint_text.c_str());
    auto dialer = [loop, endpoint_text, conn_options, dial_options]()
        -> Task<Result<std::shared_ptr<uvpp::store::redis::Connection>>> {
      Endpoint replacement = Endpoint::FromString(endpoint_text.c_str());
      uvpp::store::redis::Connection::Options options = conn_options;
      uvpp::store::redis::Connection::DialOptions dial = dial_options;
      co_return co_await uvpp::store::redis::Connection::Dial(loop, replacement,
                                                              std::move(options), dial);
    };
    auto ran = co_await bus->RunForever(dialer);
    if (ran && ran.error() == UV_ECANCELED) co_return;
    std::fprintf(stderr, "uvppd: sig:push pump stopped: %s\n",
                 ran ? "ok" : uvpp::StrError(ran.error()).c_str());
    co_return;
  }
}
#endif

Task<void> AdminAcceptLoop(std::shared_ptr<TcpListener> listener, std::shared_ptr<UvppdDaemon> daemon) {
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) co_return;
    (void)uvpp::Spawn(listener->loop(), ServeAdmin(*accepted, daemon));
  }
}

Task<void> SignalingAcceptLoop(std::shared_ptr<TcpListener> listener, std::shared_ptr<TlsContext> tls,
                               std::shared_ptr<UvppdDaemon> daemon) {
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) co_return;
    std::shared_ptr<Stream> stream = *accepted;
    if (tls != nullptr) {
      auto tls_stream = TlsStream::Create(stream, tls);
      if (tls_stream == nullptr) {
        stream->Close();
        continue;
      }
      auto handshake = co_await tls_stream->Handshake();
      if (!handshake) continue;  // 握手失败：TLS 层已关连接
      stream = tls_stream;
    }
    (void)uvpp::Spawn(listener->loop(), daemon->AcceptStream(TransportType::kTlsTcp, std::move(stream)));
  }
}

}  // namespace

int main(int argc, char** argv) {
  Config config;
  int exit_code = 0;
  if (!ParseArgs(argc, argv, &config, &exit_code)) return exit_code == 0 ? 1 : exit_code;
  if (config.show_help) {
    PrintUsage();
    return 0;
  }
  if (config.show_version) {
    std::printf("%s\n", UVPP_VERSION_STRING);
    return 0;
  }

  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "uvppd: cannot create an event loop\n");
    return 1;
  }

  std::shared_ptr<TlsContext> tls;
  if (config.load_certificate) {
    std::string certificate_pem;
    std::string private_key_pem;
    if (!ReadFile(config.cert, &certificate_pem) || !ReadFile(config.key, &private_key_pem)) {
      std::fprintf(stderr, "uvppd: cannot read --cert/--key\n");
      return 1;
    }
    TlsOptions tls_options;
    tls_options.role = uvpp::TlsRole::kServer;
    tls_options.alpn_protocols = {"uvpp-signal/1"};
    int tls_error = 0;
    tls = TlsContext::Create(tls_options, &tls_error);
    if (tls == nullptr) {
      std::fprintf(stderr, "uvppd: tls context: %s\n", uvpp::StrError(tls_error).c_str());
      return 1;
    }
    if (const int loaded = tls->UseCertificatePem(certificate_pem, private_key_pem); loaded != 0) {
      std::fprintf(stderr, "uvppd: load certificate: %s\n", uvpp::StrError(loaded).c_str());
      return 1;
    }
  }

  UvppdOptions options = std::move(config.options);
  // 排空开始的日志锚点：排空可能只有 1 ms，轮询抓不到 `draining`，钩子是唯一可靠的时间点。
  options.on_drain_start = []() {
    std::printf("uvppd: draining\n");
    std::fflush(stdout);
  };
  options.tls = tls;

  std::shared_ptr<uvpp::http::Server> wss_server;
  if (!config.wss_listen.empty()) {
    const Endpoint bind = Endpoint::FromString(config.wss_listen.c_str());
    if (!bind.valid()) {
      std::fprintf(stderr, "uvppd: bad --wss-listen: %s\n", config.wss_listen.c_str());
      return 1;
    }
    uvpp::http::ServerOptions server_options;
    server_options.tls = tls;
    server_options.server_header = std::string("uvppd/") + UVPP_VERSION_STRING;
    // 浏览器端的 `new WebSocket(url, "uvpp-signal")` 要求 101 回显子协议，否则连接被页面拒绝。
    server_options.websocket_options.subprotocols.push_back(kWssSubprotocol);
    auto listened = uvpp::http::Server::Listen(loop.get(), bind, server_options);
    if (!listened) {
      std::fprintf(stderr, "uvppd: wss listen %s: %s\n", config.wss_listen.c_str(),
                   uvpp::StrError(listened.error()).c_str());
      return 1;
    }
    wss_server = *listened;
  }

  auto authenticator = std::make_shared<MemoryAccessPeerAuthenticator>();
  std::shared_ptr<uvpp::store::redis::Client> redis_client_holder;
#if UVPP_HAS_REDIS
  std::shared_ptr<uvpp::signaling::RedisClusterBus> push_bus;
#endif

  std::shared_ptr<uvpp::signaling::AccessSessionStore> session_store;
  if (!config.redis_url.empty()) {
#if UVPP_HAS_REDIS
    const Endpoint redis_endpoint = Endpoint::FromString(config.redis_url.c_str());
    if (!redis_endpoint.valid()) {
      std::fprintf(stderr, "uvppd: bad --redis-url: %s\n", config.redis_url.c_str());
      return 1;
    }
    auto redis_client = uvpp::store::redis::Client::Create(loop.get(), redis_endpoint);
    if (!redis_client) {
      std::fprintf(stderr, "uvppd: redis client %s: %s\n", config.redis_url.c_str(),
                   uvpp::StrError(redis_client.error()).c_str());
      return 1;
    }
    redis_client_holder = *redis_client;
    session_store = uvpp::signaling::RedisAccessSessionStore::Create(redis_client_holder);
    options.conns = uvpp::signaling::RedisConnRegistry::Create(redis_client_holder);
    options.kick_publisher = uvpp::signaling::KickPublisher::Create(redis_client_holder);
    if (session_store == nullptr || options.conns == nullptr || options.kick_publisher == nullptr) {
      std::fprintf(stderr, "uvppd: redis media setup failed\n");
      return 1;
    }
    std::printf("uvppd: sig:session / sig:conn / sig:kick(发布) on redis %s\n",
                config.redis_url.c_str());
    {
      // `sig:route:{peer_id}` 的写侧：别的节点扇出前要查"这个 peer 在哪个节点"，
      // 只要这个进程能接会话就该写（不依赖是否 `--push-node`）。
      auto route_writer = uvpp::signaling::RedisPushRouteWriter::Create(redis_client_holder);
      if (route_writer == nullptr) {
        std::fprintf(stderr, "uvppd: sig:route writer setup failed\n");
        return 1;
      }
      options.push_route_writer = std::move(route_writer);
      std::printf("uvppd: sig:route(写侧) on redis (ttl %lldms / refresh %lldms)\n",
                  static_cast<long long>(options.route_ttl.count()),
                  static_cast<long long>(options.route_refresh.count()));
    }
    if (config.push_node) {
      // 跨节点房间：目录（sig:room / sig:proom）+ 路由（sig:route）+ 兜底队列（sig:deliver）
      // 都走同一个客户端；总线在 Create 时还拨不出订阅连接（Redis 可能比进程晚起来），
      // 所以先建"只发不收"的总线，Start 之后再 `ServePushChannel` 挂订阅。
      auto executor = std::make_shared<uvpp::signaling::ClientRedisExecutor>(redis_client_holder);
      uvpp::signaling::RedisClusterBusOptions bus_options;
      bus_options.channel_prefix = std::string(uvpp::signaling::kPushInboxChannelPrefix);
      auto bus = uvpp::signaling::RedisClusterBus::Create(loop.get(), executor, nullptr, bus_options);
      if (!bus) {
        std::fprintf(stderr, "uvppd: sig:push bus: %s\n",
                     uvpp::StrError(bus.error()).c_str());
        return 1;
      }
      push_bus = *bus;

      UvppdRemoteRooms remote;
      remote.bus = push_bus;
      remote.routes = uvpp::signaling::RedisPushRouteResolver::Create(redis_client_holder);
      remote.directory = uvpp::signaling::RedisRoomDirectory::Create(redis_client_holder);
      remote.fallback = uvpp::signaling::RedisPushFallbackStore::Create(redis_client_holder);
      if (remote.routes == nullptr || remote.directory == nullptr || remote.fallback == nullptr) {
        std::fprintf(stderr, "uvppd: cross-node room setup failed\n");
        return 1;
      }
      if (config.push_node_max_members != 0) {
        remote.room.max_members_per_room = config.push_node_max_members;
      }
      if (config.push_node_max_fanout != 0) {
        remote.room.max_fanout_per_message = config.push_node_max_fanout;
      }
      options.remote_rooms = std::move(remote);
      std::printf("uvppd: cross-node rooms on (sig:room / sig:route / sig:deliver / sig:push)\n");
    }
#else
    std::fprintf(stderr,
                 "uvppd: --redis-url needs a build with UVPP_REDIS=ON (this binary has no "
                 "uvpp::store::redis)\n");
    return 1;
#endif
  }

  auto daemon_result = UvppdDaemon::Create(loop.get(), options, authenticator, session_store);
  if (!daemon_result) {
    std::fprintf(stderr, "uvppd: create daemon: %s\n", uvpp::StrError(daemon_result.error()).c_str());
    return 1;
  }
  std::shared_ptr<UvppdDaemon> daemon = *daemon_result;

  // QUIC 入口：一条 UDP socket 收全部连接的数据报，监听层按 CID 分派。
  // 三条入口（TLS/TCP、WSS、QUIC）共用同一个 daemon，所以 `Access` 之后的语义完全一致。
#if UVPP_HAS_NGTCP2
  std::shared_ptr<uvpp::Udp> quic_socket;
  std::shared_ptr<uvpp::signaling::QuicAccessListener> quic_listener;
#endif
  if (!config.quic_listen.empty()) {
#if UVPP_HAS_NGTCP2
    if (!config.load_certificate) {
      std::fprintf(stderr, "uvppd: --quic-listen needs --cert/--key\n");
      return 1;
    }
    const Endpoint quic_bind = Endpoint::FromString(config.quic_listen.c_str());
    if (!quic_bind.valid()) {
      std::fprintf(stderr, "uvppd: bad --quic-listen: %s\n", config.quic_listen.c_str());
      return 1;
    }
    int udp_error = 0;
    auto udp = uvpp::Udp::Create(loop.get(), &udp_error);
    if (udp == nullptr) {
      std::fprintf(stderr, "uvppd: quic socket: %s\n", uvpp::StrError(udp_error).c_str());
      return 1;
    }
    if (const int bound = udp->Bind(quic_bind); bound != 0) {
      std::fprintf(stderr, "uvppd: quic bind %s: %s\n", config.quic_listen.c_str(),
                   uvpp::StrError(bound).c_str());
      return 1;
    }
    uvpp::signaling::QuicAccessOptions quic_options;
    // ngtcp2/picotls 按**路径**读 PEM（不像 TLS 上下文那样收内存里的 PEM）。
    quic_options.cert_file = config.cert;
    quic_options.key_file = config.key;
    quic_options.alpn = "uvpp-signal/1";
    quic_options.max_connections = config.options.max_connections;
    quic_options.local = udp->Local();
    auto made_quic = uvpp::signaling::QuicAccessListener::Create(
        loop.get(), quic_options,
        [udp](const Endpoint& to, std::span<const std::uint8_t> bytes) {
          // `QuicSendFn` 的约定是 0 = 发出去了；正数是"写了多少字节"，后端会当 EIO。
          const int sent = udp->TrySend(to, std::string_view(
                                                 reinterpret_cast<const char*>(bytes.data()),
                                                 bytes.size()));
          return sent < 0 ? sent : 0;
        });
    if (!made_quic) {
      std::fprintf(stderr, "uvppd: quic listener: %s\n", uvpp::StrError(made_quic.error()).c_str());
      return 1;
    }
    quic_listener = *made_quic;
    quic_socket = std::move(udp);
    Loop* raw_loop = loop.get();
    quic_listener->SetAcceptHandler(
        [daemon, raw_loop](std::shared_ptr<Stream> stream, const Endpoint&) {
          // 与两条 TCP 入口同一个入口函数：`Access` 只认 TransportType，不认"从哪来"。
          (void)uvpp::Spawn(raw_loop, daemon->AcceptStream(TransportType::kQuic, std::move(stream)));
        });
    const int recv_started = quic_socket->RecvStart(
        [listener = quic_listener](int status, const Endpoint& from, std::string_view data) {
          if (status != 0) return;  // UV_EMSGSIZE 等：丢弃并由 ngtcp2 自己重传
          (void)listener->Feed(
              from, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()),
                                                 data.size()));
        });
    if (recv_started != 0) {
      std::fprintf(stderr, "uvppd: quic recv: %s\n", uvpp::StrError(recv_started).c_str());
      return 1;
    }
    // QUIC 的计数挂进同一个 `/metrics`：监听层不认识 daemon，daemon 也不认识监听层，
    // 两边靠这个 appender 对接（见 `UvppdDaemon::SetMetricsAppender`）。
    daemon->SetMetricsAppender([listener = quic_listener]() {
      const auto s = listener->stats();
      std::string text;
      auto counter = [&text](const char* name, const char* help, std::uint64_t value) {
        text += "# HELP ";
        text += name;
        text += " ";
        text += help;
        text += "\n# TYPE ";
        text += name;
        text += " counter\n";
        text += name;
        text += " ";
        text += std::to_string(value);
        text += "\n";
      };
      counter("uvppd_quic_datagrams_in", "QUIC datagrams received on the listener socket",
              s.datagrams_in);
      counter("uvppd_quic_datagrams_out", "QUIC datagrams sent by the listener", s.datagrams_out);
      counter("uvppd_quic_bytes_in", "QUIC bytes received", s.bytes_in);
      counter("uvppd_quic_bytes_out", "QUIC bytes sent", s.bytes_out);
      counter("uvppd_quic_connections_created", "QUIC connections created from an Initial",
              s.connections_created);
      counter("uvppd_quic_connections_ready", "QUIC connections whose TLS 1.3 handshake finished",
              s.connections_ready);
      counter("uvppd_quic_connections_accepted",
              "QUIC connections handed to the daemon as a usable stream", s.connections_accepted);
      counter("uvppd_quic_connections_closed", "QUIC connections torn down", s.connections_closed);
      counter("uvppd_quic_rejected_over_cap",
              "new Initials rejected because the connection cap was reached", s.rejected_over_cap);
      counter("uvppd_quic_rejected_unroutable",
              "datagrams dropped for an unknown CID (or too short)", s.rejected_unroutable);
      counter("uvppd_quic_rejected_not_initial",
              "datagrams for an unknown connection that were not Initials",
              s.rejected_not_initial);
      counter("uvppd_quic_handshake_timeouts", "QUIC handshakes abandoned on timeout",
              s.handshake_timeouts);
      counter("uvppd_quic_send_errors", "QUIC datagrams the socket refused to take",
              s.send_errors);
      return text;
    });
#else
    std::fprintf(stderr,
                 "uvppd: --quic-listen needs a build with UVPP_NGTCP2=ON (this binary has no "
                 "ngtcp2 backend)\n");
    return 1;
#endif
  }

#if UVPP_HAS_REDIS
  // `sig:kick` 的订阅要一条**独占**连接（进了订阅态就不能再跑普通命令，也不走连接池），
  // 所以 daemon 自己拨，并自带断线自愈：Redis 重启/抖动时退避重拨 + `Reattach` 重放订阅。
  // 首次 Dial 失败也不退出进程——踢线通道是可选件，退化成 45 s TTL 自愈仍能服务。
  if (!config.redis_url.empty()) {
    uvpp::store::redis::Connection::Options kick_options;
    uvpp::store::redis::Connection::DialOptions kick_dial;
    const auto attached = daemon->AttachKickChannel(config.redis_url, kick_options, kick_dial);
    if (!attached) {
      std::fprintf(stderr, "uvppd: sig:kick channel: %s\n",
                   uvpp::StrError(attached.error()).c_str());
    } else {
      std::printf("uvppd: sig:kick channel arming on %s (self-healing)\n",
                  config.redis_url.c_str());
    }
  }
#endif

  if (wss_server != nullptr) {
    const std::string path = config.wss_path;
    wss_server->OnWebSocket(path, [daemon](uvpp::http::RequestContext&, std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
      auto adapter = WsStreamAdapter::Create(std::move(socket));
      if (adapter == nullptr) co_return;
      auto served = co_await daemon->AcceptStream(TransportType::kWss, adapter);
      (void)served;
      co_return;
    });
  }

  std::shared_ptr<TcpListener> signaling_listener;
  if (!config.listen.empty()) {
    const Endpoint parsed = Endpoint::FromString(config.listen.c_str());
    if (!parsed.valid()) {
      std::fprintf(stderr, "uvppd: bad --listen: %s\n", config.listen.c_str());
      return 1;
    }
    auto listened = TcpListener::Listen(loop.get(), parsed);
    if (!listened) {
      std::fprintf(stderr, "uvppd: listen %s: %s\n", config.listen.c_str(),
                   uvpp::StrError(listened.error()).c_str());
      return 1;
    }
    signaling_listener = *listened;
  }

  std::shared_ptr<TcpListener> admin_listener;
  if (!config.admin_listen.empty() && config.admin_listen != "off") {
    const Endpoint parsed = Endpoint::FromString(config.admin_listen.c_str());
    if (!parsed.valid()) {
      std::fprintf(stderr, "uvppd: bad --admin-listen: %s\n", config.admin_listen.c_str());
      return 1;
    }
    auto listened = TcpListener::Listen(loop.get(), parsed);
    if (!listened) {
      std::fprintf(stderr, "uvppd: admin listen %s: %s\n", config.admin_listen.c_str(),
                   uvpp::StrError(listened.error()).c_str());
      return 1;
    }
    admin_listener = *listened;
    std::printf("uvppd: admin on %s\n", admin_listener->local_endpoint().ToString().c_str());
  }

  auto started = [&]() -> Task<void> {
    auto start = co_await daemon->Start();
    if (!start) {
      std::fprintf(stderr, "uvppd: start: %s\n", uvpp::StrError(start.error()).c_str());
      loop->Stop();
      co_return;
    }
    daemon->InstallSignalHandlers();
    if (signaling_listener != nullptr) {
      std::printf("uvppd: signaling on %s (node %s)\n",
                  signaling_listener->local_endpoint().ToString().c_str(),
                  daemon->options().node_id.c_str());
      (void)uvpp::Spawn(loop.get(),
                        SignalingAcceptLoop(signaling_listener, tls, daemon));
    } else {
      std::printf("uvppd: running without a signaling listener (drain/metrics only)\n");
    }
    if (admin_listener != nullptr) {
      (void)uvpp::Spawn(loop.get(), AdminAcceptLoop(admin_listener, daemon));
    }
#if UVPP_HAS_REDIS
    // 收件箱已经登记好 handler（`daemon->Start()` 里 `push_inbox_->Start()`），
    // 这里把订阅连接挂上去并起泵：之后 `sig:push:{node}` 上的帧才会流进来。
    if (push_bus != nullptr) {
      uvpp::store::redis::Connection::Options push_conn_options;
      uvpp::store::redis::Connection::DialOptions push_dial_options;
      (void)uvpp::Spawn(loop.get(),
                        ServePushChannel(loop.get(), push_bus, daemon->options().node_id,
                                         config.redis_url, push_conn_options, push_dial_options));
    }
#endif
#if UVPP_HAS_NGTCP2
    if (quic_listener != nullptr) {
      std::printf("uvppd: quic on %s (alpn uvpp-signal/1)\n",
                  quic_socket->Local().ToString().c_str());
    }
#endif
    if (wss_server != nullptr) {
      std::printf("uvppd: wss on %s%s\n", wss_server->local_endpoint().ToString().c_str(),
                  config.wss_path.c_str());
      (void)uvpp::Spawn(loop.get(), ServeWss(wss_server));
    }
    std::printf("uvppd: ready, version %s\n", UVPP_VERSION_STRING);
    co_return;
  };

  (void)uvpp::Spawn(loop.get(), started());
  loop->Run();

#if UVPP_HAS_NGTCP2
  if (quic_listener != nullptr) quic_listener->Stop("uvppd shutting down");
  if (quic_socket != nullptr) quic_socket->RecvStop();
#endif
  if (signaling_listener != nullptr) signaling_listener->Close();
  if (admin_listener != nullptr) admin_listener->Close();
  if (wss_server != nullptr) wss_server->Close();
  std::printf("uvppd: bye\n");
  return 0;
}
