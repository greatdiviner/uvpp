// Tests for the HTTP/HTTPS server and client over real loopback sockets: routing,
// keep-alive reuse, redirect following, HEAD, the 405/404 split, TLS, WebSocket and
// WSS upgrades, and a graceful stop.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <uv.h>

#include <uvpp/uvpp.h>
#include <uvpp/web/http_content.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"
#include "test_tls_certificate.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::http::Client;
using uvpp::http::ClientOptions;
using uvpp::http::ClientResponse;
using uvpp::http::Method;
using uvpp::http::Request;
using uvpp::http::RequestContext;
using uvpp::http::Response;
using uvpp::http::Server;
using uvpp::http::ServerOptions;

/// What a client coroutine reports back to the test thread.
struct Outcome {
  std::atomic<int> done{0};
  int error = 0;
  int status = 0;
  int redirects = 0;
  bool reused = false;
  std::string body;
  std::string extra;
  uvpp::StopReport report;
};

#if defined(UVPP_HAS_DNS)

Task<void> RunServer(std::shared_ptr<Server> server) {
  co_await server->Serve();
}

std::string Url(unsigned short port, std::string_view path) {
  return std::string("http://127.0.0.1:") + std::to_string(port) + std::string(path);
}

// --- server routes used by the scenarios below -------------------------------

void InstallRoutes(Server& server) {
  server.OnGet("/", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, "index");
  });
  server.OnPost("/echo", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 200;
    head.headers.Set("Content-Type", "text/plain; charset=utf-8");
    head.headers.Set("X-Len", std::to_string(ctx.body().size()));
    co_await ctx.Respond(head, ctx.body());
  });
  server.OnGet("/json", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.RespondJson(200, R"({"ok":true})");
  });
  // A prefix route: registration order decides, and "/api/*" only matches a
  // prefix, never "/apix".
  server.OnGet("/api/*", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, std::string("api:") + std::string(ctx.path()));
  });
  server.OnGet("/redirect/relative", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 302;
    head.headers.Set("Location", "/final");
    co_await ctx.Respond(head, "");
  });
  server.OnAny("/redirect/absolute", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 303;
    head.headers.Set("Location", "/final");
    co_await ctx.Respond(head, "");
  });
  server.OnGet("/redirect/loop", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 307;
    head.headers.Set("Location", "/redirect/loop");
    co_await ctx.Respond(head, "");
  });
  server.OnGet("/final", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, "final");
  });
  server.OnGet("/post-only", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, "plain");
  });
  server.OnPost("/only-post", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, "post");
  });
  server.OnGet("/silent", [](RequestContext& ctx) -> Task<void> {
    (void)ctx;  // never responds: the server must turn this into a 500
    co_return;
  });
  server.OnGet("/stream", [](RequestContext& ctx) -> Task<void> {
    auto head = co_await ctx.WriteHead(200, "text/plain");
    if (!head) co_return;
    for (const std::string_view piece : {"one ", "two ", "three"}) {
      auto wrote = co_await ctx.connection().WriteBody(piece);
      if (!wrote) co_return;
    }
    co_await ctx.connection().EndBody();
  });
  server.OnGet("/slow", [](RequestContext& ctx) -> Task<void> {
    // Proves the client's own deadline does not fire early, and that a handler may
    // suspend for a while without breaking the keep-alive loop.
    co_await uvpp::SleepFor(20ms);
    co_await ctx.Respond(200, "slow");
  });
}

// --- client scenarios --------------------------------------------------------

Task<void> ScenarioRouting(Client* client, unsigned short port, Outcome* out) {
  auto index = co_await client->Get(Url(port, "/"));
  if (!index) {
    out->error = index.error();
    out->done.store(1);
    co_return;
  }
  out->body = (*index).body;
  out->status = (*index).head.status;
  out->reused = (*index).reused;

  auto echo = co_await client->Post(Url(port, "/echo"), "hello body", "text/plain");
  if (!echo) {
    out->error = echo.error();
    out->done.store(1);
    co_return;
  }
  out->extra = (*echo).body;
  // The second request must have come off the pool: one dial for two exchanges.
  out->reused = (*echo).reused;

  auto api = co_await client->Get(Url(port, "/api/v1/thing"));
  if (!api) {
    out->error = api.error();
    out->done.store(1);
    co_return;
  }
  out->extra += "|" + (*api).body;
  // Successful exchanges stay on the pooled connection.
  out->reused = (*echo).reused && (*api).reused;

  auto missing = co_await client->Get(Url(port, "/nope"));
  if (!missing) {
    out->error = missing.error();
    out->done.store(1);
    co_return;
  }
  out->extra += "|" + std::to_string((*missing).head.status);
  // A 4xx reply must close the connection (smuggling/misframing defense).
  if (const std::string* conn = (*missing).head.headers.Get("Connection");
      conn == nullptr || *conn != "close") {
    out->reused = false;
  }

  // Wrong method: 405 with the Allow list, not a 404.
  auto wrong = co_await client->Post(Url(port, "/post-only"), "x", "text/plain");
  if (!wrong) {
    out->error = wrong.error();
    out->done.store(1);
    co_return;
  }
  const std::string* allow = (*wrong).head.headers.Get("Allow");
  out->extra += "|" + std::to_string((*wrong).head.status) + ":" +
                (allow != nullptr ? *allow : std::string("-"));
  if ((*wrong).reused) out->reused = false;
  out->done.store(1);
}

Task<void> ScenarioRedirects(Client* client, unsigned short port, Outcome* out) {
  auto followed = co_await client->Get(Url(port, "/redirect/relative"));
  if (!followed) {
    out->error = followed.error();
    out->done.store(1);
    co_return;
  }
  out->body = (*followed).body;
  out->redirects = (*followed).redirects;
  out->status = (*followed).head.status;

  auto posted = co_await client->Post(Url(port, "/redirect/absolute"), "payload", "text/plain");
  if (!posted) {
    out->error = posted.error();
    out->done.store(1);
    co_return;
  }
  // 303 turned the POST into a GET of /final.
  out->extra = (*posted).body;

  auto limited = co_await client->Get(Url(port, "/redirect/loop"));
  if (!limited) out->error = limited.error();
  out->done.store(1);
}

Task<void> ScenarioHeadAndStreaming(Client* client, unsigned short port, Outcome* out) {
  auto head = co_await client->Head(Url(port, "/"));
  if (!head) {
    out->error = head.error();
    out->done.store(1);
    co_return;
  }
  const std::string* length = (*head).head.headers.Get("Content-Length");
  out->body = (*head).body;  // must be empty
  out->extra = length != nullptr ? *length : "";

  auto streamed = co_await client->Get(Url(port, "/stream"));
  if (!streamed) {
    out->error = streamed.error();
    out->done.store(1);
    co_return;
  }
  out->body += "|" + (*streamed).body;

  auto slow = co_await client->Get(Url(port, "/slow"));
  out->body += "|" + (slow ? (*slow).body : std::string("<slow failed>"));
  out->done.store(1);
}

Task<void> ScenarioSilentHandler(Client* client, unsigned short port, Outcome* out) {
  auto silent = co_await client->Get(Url(port, "/silent"));
  out->status = silent ? (*silent).head.status : 0;
  out->error = silent ? 0 : silent.error();
  out->done.store(1);
}

Task<void> ScenarioShutdown(std::shared_ptr<Server> server, Outcome* out) {
  auto report = co_await server->Shutdown(2s);
  if (!report) {
    out->error = report.error();
    out->done.store(1);
    co_return;
  }
  out->report = *report;
  out->done.store(1);
}

#if defined(UVPP_HAS_TLS)
Task<void> ScenarioWebSocket(Loop* loop, unsigned short port, bool secure, const char* body,
                             Outcome* out) {
  const std::string url = secure ? std::string("wss://localhost:") + std::to_string(port) + "/ws"
                                 : std::string("ws://127.0.0.1:") + std::to_string(port) + "/ws";
  // Named, not `{}` inline: see the GCC 11 note in include/uvpp/core/coro_io.h.
  uvpp::ws::HandshakeOptions handshake;
  std::shared_ptr<uvpp::TlsContext> tls = uvpp_test::ClientTlsContext();
  auto dialed = co_await uvpp::ws::DialUrl(loop, url, handshake, tls);
  if (!dialed) {
    out->error = dialed.error();
    out->done.store(1);
    co_return;
  }
  auto socket = *dialed;
  auto wrote = co_await socket->WriteMessage(uvpp::ws::Opcode::kText, body);
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto echoed = co_await socket->ReadMessage();
  if (!echoed) {
    out->error = echoed.error();
    out->done.store(1);
    co_return;
  }
  out->body = (*echoed).payload;
  auto closed = co_await socket->WriteClose(1000, "bye");
  out->error = closed ? 0 : closed.error();
  out->done.store(1);
}
namespace {

Task<void> PoolRequest(uvpp::http::Pool* pool, const std::string& url, Outcome* out) {
  auto response = co_await pool->Get(url);
  if (!response) {
    out->error = response.error();
  } else {
    out->status = response->head.status;
    out->body = response->body;
    out->reused = response->reused;
  }
  out->done.store(1);
}

}  // namespace

UVPP_TEST(http_server, pool_limits_queues_prewarms_and_reuses) {
  LoopThread thread("uvpp.http.pool");
  CHECK_EQ(thread.Start(), 0);
  std::atomic<int> active{0};
  std::atomic<int> max_active{0};
  std::shared_ptr<Server> server;
  unsigned short port = 0;
  bool started = false;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    server->OnGet("/slow", [&](RequestContext& ctx) -> Task<void> {
      const int current = active.fetch_add(1) + 1;
      int seen = max_active.load();
      while (current > seen && !max_active.compare_exchange_weak(seen, current)) {
      }
      co_await uvpp::SleepFor(80ms);
      active.fetch_sub(1);
      co_await ctx.Respond(200, "slow");
    });
    UVPP_GO(thread.loop(), RunServer(server));
    started = true;
  });
  CHECK_TRUE(started);
  CHECK_TRUE(server != nullptr);

  uvpp::http::PoolOptions options;
  options.client.request_timeout = 5s;
  options.max_per_origin = 2;
  options.max_total = 4;
  std::shared_ptr<uvpp::http::Pool> pool;
  int create_error = 0;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::http::Pool::Create(thread.loop(), options);
    if (!created) create_error = created.error();
    if (created) pool = *created;
  });
  CHECK_EQ(create_error, 0);
  CHECK_TRUE(pool != nullptr);
  if (pool == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }
  const std::string url = Url(port, "/slow");

  // 预热 2 条连接后请求应直接复用，不新建传输连接。
  int warmed = -1;
  // Keep the coroutine lambda alive for the whole request: a temporary closure
  // would be destroyed before the spawned frame runs.
  auto warm_task = [&]() -> Task<void> {
    auto result = co_await pool->Prewarm(url, 2);
    warmed = result ? static_cast<int>(*result) : result.error();
  };
  UVPP_GO(thread.loop(), warm_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return warmed != -1; }, 5s));
  CHECK_EQ(warmed, 2);
  CHECK_EQ(pool->IdleConnections(), std::size_t{2});
  CHECK_EQ(pool->stats().prewarm_dials, std::uint64_t{2});
  CHECK_EQ(pool->stats().new_connections, std::uint64_t{2});

  std::vector<std::unique_ptr<Outcome>> outcomes;
  for (int i = 0; i < 4; ++i) {
    outcomes.push_back(std::make_unique<Outcome>());
    UVPP_GO(thread.loop(), PoolRequest(pool.get(), url, outcomes.back().get()));
  }
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        for (const auto& outcome : outcomes) {
          if (outcome->done.load() != 1) return false;
        }
        return true;
      },
      10s));
  int reused = 0;
  for (const auto& outcome : outcomes) {
    CHECK_EQ(outcome->error, 0);
    CHECK_EQ(outcome->status, 200);
    CHECK_EQ(outcome->body, std::string("slow"));
    if (outcome->reused) ++reused;
  }
  // 并发受 max_per_origin=2 限制：服务器看到的最大同时处理数不超过 2，其余请求排队。
  CHECK_TRUE(max_active.load() <= 2);
  CHECK_TRUE(max_active.load() >= 2);
  const auto stats = pool->stats();
  CHECK_EQ(stats.requests, std::uint64_t{4});
  CHECK_EQ(stats.completed, std::uint64_t{4});
  CHECK_EQ(stats.failed, std::uint64_t{0});
  CHECK_TRUE(stats.queued_waits > 0);
  CHECK_TRUE(stats.reused >= 2);
  CHECK_EQ(reused, static_cast<int>(stats.reused));
  // 预热的两条连接已够两路并发，没有无限建连。
  CHECK_EQ(stats.new_connections, std::uint64_t{2});
  const auto origins = pool->Origins();
  CHECK_EQ(origins.size(), std::size_t{1});
  if (!origins.empty()) {
    CHECK_EQ(origins[0].limit, std::size_t{2});
    CHECK_EQ(origins[0].completed, std::uint64_t{4});
    CHECK_EQ(origins[0].reused, stats.reused);
  }
  CHECK_GE(pool->IdleConnections(), std::size_t{1});
  thread.RunInLoopSync([&]() {
    pool->CloseIdle();
    server->Close();
  });
  CHECK_EQ(pool->IdleConnections(), std::size_t{0});
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_TLS

#endif  // UVPP_HAS_DNS

}  // namespace

// --- the tests ---------------------------------------------------------------

#if defined(UVPP_HAS_DNS)

UVPP_TEST(http_server, routing_keep_alive_and_error_shapes) {
  LoopThread thread("uvpp.http.routes");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  bool started = false;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
    started = true;
  });
  CHECK_TRUE(started);
  CHECK_TRUE(server != nullptr);

  ClientOptions options;
  options.request_timeout = 5s;
  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), options);
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioRouting(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 200);
  CHECK_EQ(out.body, std::string("index"));
  CHECK_EQ(out.extra, std::string("hello body|api:/api/v1/thing|404|405:GET"));
  CHECK_TRUE(out.reused);  // successful exchanges reused the pooled socket

  std::size_t idle = 0;
  thread.RunInLoopSync([&]() {
    idle = client->IdleConnections();
    client->CloseIdle();
    server->Close();
  });
  // The final 405 closed its connection, so no idle connection remains.
  CHECK_EQ(idle, std::size_t{0});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http_server, redirects_are_followed_and_loops_are_capped) {
  LoopThread thread("uvpp.http.redirect");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
  });
  CHECK_TRUE(server != nullptr);

  ClientOptions options;
  options.max_redirects = 3;
  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), options);
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioRedirects(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.body, std::string("final"));
  CHECK_EQ(out.redirects, 1);
  CHECK_EQ(out.status, 200);
  CHECK_EQ(out.extra, std::string("final"));
  // The loop route redirects to itself: capped at max_redirects with UV_ELOOP.
  CHECK_EQ(out.error, UV_ELOOP);

  thread.RunInLoopSync([&]() {
    client->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(http_server, head_has_headers_but_no_body_and_streaming_works) {
  LoopThread thread("uvpp.http.head");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
  });
  CHECK_TRUE(server != nullptr);

  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), ClientOptions{});
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioHeadAndStreaming(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  // HEAD: empty body, but the length a GET would have produced.
  CHECK_EQ(out.body, std::string("|one two three|slow"));
  CHECK_EQ(out.extra, std::string("5"));

  thread.RunInLoopSync([&]() {
    client->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(http_server, a_handler_that_never_responds_becomes_a_500) {
  LoopThread thread("uvpp.http.silent");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
  });
  CHECK_TRUE(server != nullptr);

  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), ClientOptions{});
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioSilentHandler(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 500);

  thread.RunInLoopSync([&]() {
    client->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(http_server, graceful_shutdown_reports_a_clean_stop) {
  LoopThread thread("uvpp.http.shutdown");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> server;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    if (!listened) return;
    server = *listened;
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
  });
  CHECK_TRUE(server != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioShutdown(server, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_TRUE(out.report.graceful());
  CHECK_EQ(out.report.forced, std::size_t{0});

  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_TLS)
UVPP_TEST(http_server, https_round_trip_verifies_the_certificate) {
  LoopThread thread("uvpp.https");
  CHECK_EQ(thread.Start(), 0);

  ServerOptions server_options;
  server_options.tls = uvpp_test::ServerTlsContext({"http/1.1"});
  CHECK_TRUE(server_options.tls != nullptr);

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0),
                                   std::move(server_options));
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    UVPP_GO(thread.loop(), RunServer(server));
  });
  CHECK_TRUE(server != nullptr);

  ClientOptions client_options;
  client_options.tls_context = uvpp_test::ClientTlsContext();
  CHECK_TRUE(client_options.tls_context != nullptr);
  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), client_options);
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), [](Client* c, unsigned short p, Outcome* o) -> Task<void> {
    const std::string url = std::string("https://localhost:") + std::to_string(p) + "/json";
    auto response = co_await c->Get(url);
    if (!response) {
      o->error = response.error();
    } else {
      o->status = (*response).head.status;
      o->body = (*response).body;
    }
    o->done.store(1);
  }(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 200);
  CHECK_EQ(out.body, std::string(R"({"ok":true})"));

  thread.RunInLoopSync([&]() {
    client->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

namespace {

// One listener, one upgrade handler: the plain and the TLS listener differ only in
// the transport in front of the same `http::Server` code path.
std::shared_ptr<Server> ListenWithWebSocket(Loop* loop, std::shared_ptr<uvpp::TlsContext> tls,
                                           unsigned short* port_out) {
  ServerOptions options;
  options.tls = std::move(tls);
  auto listened = Server::Listen(loop, Endpoint::LoopbackIpv4(0), std::move(options));
  if (!listened) return nullptr;
  std::shared_ptr<Server> server = *listened;
  *port_out = server->local_endpoint().port();
  InstallRoutes(*server);
  server->OnWebSocket("/ws", [](RequestContext& ctx,
                                std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
    (void)ctx;
    for (;;) {
      auto message = co_await socket->ReadMessage();
      if (!message) co_return;  // transport died or close frame
      if ((*message).opcode == uvpp::ws::Opcode::kClose) co_return;
      auto wrote = co_await socket->WriteMessage((*message).opcode, (*message).payload);
      if (!wrote) co_return;
    }
  });
  UVPP_GO(loop, RunServer(server));
  return server;
}

}  // namespace

// `ws://` and `wss://` against the same server code: a TLS listener only speaks
// TLS (no protocol sniffing), so the plain and the secure case each get their own
// port while sharing `OnWebSocket` and the frame layer.
UVPP_TEST(http_server, websocket_and_wss_upgrade_paths) {
  LoopThread thread("uvpp.wss");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Server> plain_server;
  std::shared_ptr<Server> tls_server;
  unsigned short plain_port = 0;
  unsigned short tls_port = 0;
  thread.RunInLoopSync([&]() {
    plain_server = ListenWithWebSocket(thread.loop(), nullptr, &plain_port);
    tls_server = ListenWithWebSocket(thread.loop(), uvpp_test::ServerTlsContext({"http/1.1"}),
                                     &tls_port);
  });
  CHECK_TRUE(plain_server != nullptr);
  CHECK_TRUE(tls_server != nullptr);

  Outcome plain;
  UVPP_GO(thread.loop(), ScenarioWebSocket(thread.loop(), plain_port, false, "over ws", &plain));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plain.done.load() == 1; }, 10s));
  CHECK_EQ(plain.error, 0);
  CHECK_EQ(plain.body, std::string("over ws"));

  Outcome secure;
  UVPP_GO(thread.loop(), ScenarioWebSocket(thread.loop(), tls_port, true, "over wss", &secure));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return secure.done.load() == 1; }, 10s));
  CHECK_EQ(secure.error, 0);
  CHECK_EQ(secure.body, std::string("over wss"));

  thread.RunInLoopSync([&]() {
    plain_server->Close();
    tls_server->Close();
  });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_TLS

#endif  // UVPP_HAS_DNS

// --- R-17: access log + status counters --------------------------------------
// GCC 11 miscompiles closures declared inside a coroutine frame, so the four
// exchanges are written out instead of looped in a coroutine lambda.
Task<void> ScenarioAccessLog(Client* client, unsigned short port, Outcome* out) {
  auto get = co_await client->Get(Url(port, "/"));
  if (!get) {
    out->error = get.error();
    out->done.store(1);
    co_return;
  }
  out->extra += std::to_string((*get).head.status) + ",";

  auto missing = co_await client->Get(Url(port, "/missing"));
  if (!missing) {
    out->error = missing.error();
    out->done.store(1);
    co_return;
  }
  out->extra += std::to_string((*missing).head.status) + ",";

  auto post = co_await client->Post(Url(port, "/"), "x");
  if (!post) {
    out->error = post.error();
    out->done.store(1);
    co_return;
  }
  out->extra += std::to_string((*post).head.status) + ",";

  auto boom = co_await client->Get(Url(port, "/boom"));
  if (!boom) {
    out->error = boom.error();
    out->done.store(1);
    co_return;
  }
  out->extra += std::to_string((*boom).head.status) + ",";
  out->done.store(1);
  co_return;
}

UVPP_TEST(http_server, access_log_and_status_counters_account_for_every_response) {
  LoopThread thread("uvpp.http.accesslog");
  CHECK_EQ(thread.Start(), 0);

  auto records = std::make_shared<std::vector<uvpp::http::AccessRecord>>();
  auto records_mutex = std::make_shared<std::mutex>();

  std::shared_ptr<Server> server;
  unsigned short port = 0;
  bool started = false;
  thread.RunInLoopSync([&]() {
    ServerOptions options;
    options.idle_timeout = 2s;
    options.access_log = [records, records_mutex](const uvpp::http::AccessRecord& record) {
      std::lock_guard<std::mutex> guard(*records_mutex);
      records->push_back(record);
    };
    auto listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), std::move(options));
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    InstallRoutes(*server);
    server->OnGet("/boom", [](RequestContext& ctx) -> Task<void> {
      co_await ctx.Respond(500, "boom");
    });
    UVPP_GO(thread.loop(), RunServer(server));
    started = true;
  });
  CHECK_TRUE(started);
  CHECK_TRUE(server != nullptr);

  ClientOptions options;
  options.request_timeout = 5s;
  auto created = Client::Create(thread.loop(), options);
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ScenarioAccessLog(client.get(), port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.extra, std::string("200,404,405,500,"));

  uvpp::http::ServerStats stats;
  thread.RunInLoopSync([&]() { stats = server->stats(); });
  // Four requests, four responses. The 404 and the 405 were generated by the
  // framework (no handler ran), the 500 came from a handler.
  CHECK_EQ(stats.requests, std::uint64_t{4});
  CHECK_EQ(stats.responses_2xx, std::uint64_t{1});
  CHECK_EQ(stats.responses_4xx, std::uint64_t{2});
  CHECK_EQ(stats.responses_5xx, std::uint64_t{1});
  CHECK_EQ(stats.generated_4xx, std::uint64_t{2});
  CHECK_EQ(stats.generated_5xx, std::uint64_t{0});

  std::vector<uvpp::http::AccessRecord> captured;
  {
    std::lock_guard<std::mutex> guard(*records_mutex);
    captured = *records;
  }
  CHECK_EQ(captured.size(), std::size_t{4});
  if (captured.size() == 4) {
    CHECK_EQ(captured[0].status, 200);
    CHECK_EQ(captured[0].error, std::string(""));
    CHECK_EQ(captured[0].target, std::string("/"));
    CHECK_TRUE(captured[0].body_bytes == 5);  // "index"
    CHECK_EQ(captured[1].status, 404);
    CHECK_EQ(captured[1].error, std::string("not_found"));
    CHECK_EQ(captured[2].status, 405);
    CHECK_EQ(captured[2].error, std::string("method"));
    CHECK_EQ(captured[3].status, 500);
    CHECK_EQ(captured[3].error, std::string(""));
  }

  thread.RunInLoopSync([&]() {
    client->CloseIdle();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

// --- IOP-12: a proxy that answers 407 ----------------------------------------
//
// Two things must hold, and they are the two ways this is usually got wrong:
//   1. without credentials, 407 is reported as UV_EACCES ("authentication
//      required"), not as a broken tunnel;
//   2. with credentials, the client retries *once* on the same connection with
//      `Proxy-Authorization: Basic ...`, and does not pre-send the secret to a
//      proxy that never asked for it.
#if defined(UVPP_HAS_TLS)
namespace {

/// A one-connection fake CONNECT proxy: 407 to the anonymous attempt, capture the
/// authenticated retry, then answer 200 and close (the TLS handshake that follows
/// fails - the test only cares about the proxy exchange).
class FakeAuthProxy {
 public:
  struct Exchange {
    bool first_auth = false;
    bool retry_auth = false;
    std::string authorization;
  };

  FakeAuthProxy() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return;
    int one = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      ::close(fd_);
      fd_ = -1;
      return;
    }
    socklen_t len = sizeof(address);
    ::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &len);
    port_ = ntohs(address.sin_port);
    if (::listen(fd_, 8) != 0) {
      ::close(fd_);
      fd_ = -1;
    }
    // A 100 ms accept timeout so `Stop()` is honoured without a connection count
    // to guess: the client may retry, and guessing would flake the test.
    timeval timeout{};
    timeout.tv_usec = 100 * 1000;
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  }

  ~FakeAuthProxy() {
    Stop();
    if (fd_ >= 0) ::close(fd_);
  }

  unsigned short port() const noexcept { return port_; }
  bool valid() const noexcept { return fd_ >= 0; }

  void Start() { worker_ = std::thread([this] { AcceptLoop(); }); }

  void Stop() {
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
  }

  std::vector<Exchange> exchanges() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return exchanges_;
  }

 private:
  static std::string ReadHead(int fd) {
    std::string head;
    char buffer[1024];
    while (head.find("\r\n\r\n") == std::string::npos) {
      const ssize_t got = ::recv(fd, buffer, sizeof(buffer), 0);
      if (got <= 0) break;
      head.append(buffer, static_cast<std::size_t>(got));
    }
    return head;
  }

  static std::string AuthorizationOf(const std::string& head) {
    const std::size_t at = head.find("Proxy-Authorization: ");
    if (at == std::string::npos) return {};
    const std::size_t value = at + std::string("Proxy-Authorization: ").size();
    const std::size_t end = head.find("\r\n", value);
    return head.substr(value, end == std::string::npos ? std::string::npos : end - value);
  }

  void AcceptLoop() {
    while (!stop_.load()) {
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client < 0) continue;
      Exchange exchange;
      const std::string first = ReadHead(client);
      exchange.first_auth = first.find("Proxy-Authorization:") != std::string::npos;
      const std::string challenge =
          "HTTP/1.1 407 Proxy Authentication Required\r\n"
          "Proxy-Authenticate: Basic realm=\"corp\"\r\nContent-Length: 0\r\n\r\n";
      ::send(client, challenge.data(), challenge.size(), 0);
      const std::string second = ReadHead(client);
      exchange.retry_auth = second.find("Proxy-Authorization:") != std::string::npos;
      exchange.authorization = AuthorizationOf(second);
      if (exchange.retry_auth) {
        const std::string established = "HTTP/1.1 200 Connection Established\r\n\r\n";
        ::send(client, established.data(), established.size(), 0);
      }
      ::shutdown(client, SHUT_RDWR);
      ::close(client);
      {
        std::lock_guard<std::mutex> guard(mutex_);
        exchanges_.push_back(std::move(exchange));
      }
    }
  }

  int fd_ = -1;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread worker_;
  mutable std::mutex mutex_;
  std::vector<Exchange> exchanges_;
};

Task<void> ProxyAttempt(std::shared_ptr<Client> client, std::atomic<int>* done, int* error) {
  auto got = co_await client->Get("https://localhost:9/");
  *error = got ? (*got).head.status : got.error();
  done->store(1);
  co_return;
}

}  // namespace

UVPP_TEST(http_client, proxy_407_asks_for_credentials_and_retries_with_basic) {
  LoopThread thread("uvpp.http.proxyauth");
  CHECK_EQ(thread.Start(), 0);

  FakeAuthProxy proxy;
  CHECK_TRUE(proxy.valid());
  unsigned short proxy_port = proxy.port();

  auto run = [&](const std::string& user, const std::string& password) {
    ClientOptions options;
    options.request_timeout = 3s;
    options.proxy = std::string("http://127.0.0.1:") + std::to_string(proxy_port);
    if (!user.empty()) {
      options.proxy_username = user;
      options.proxy_password = password;
    }
    auto created = Client::Create(thread.loop(), std::move(options));
    CHECK_TRUE(created);
    if (!created) return 0;
    std::shared_ptr<Client> client = *created;
    struct Result {
      std::atomic<int> done{0};
      int error = 0;
    } result;
    UVPP_GO(thread.loop(), ProxyAttempt(client, &result.done, &result.error));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return result.done.load() == 1; }, 10s));
    thread.RunInLoopSync([&]() { client->CloseIdle(); });
    return result.error;
  };

  proxy.Start();

  // No credentials: 407 is "authentication required", not "protocol error".
  const int anonymous = run("", "");
  CHECK_EQ(anonymous, UV_EACCES);

  // Credentials: one retry, `Basic base64(user:password)`.
  const int authenticated = run("alice", "s3cret");
  CHECK_TRUE(authenticated != UV_EACCES);  // the tunnel was established
  proxy.Stop();

  const std::vector<FakeAuthProxy::Exchange> exchanges = proxy.exchanges();
  CHECK_TRUE(exchanges.size() >= 2);
  if (exchanges.size() >= 2) {
    // The secret is never pre-sent: the first CONNECT of every connection is
    // anonymous, and only the one that saw a 407 carries credentials.
    CHECK_TRUE(!exchanges[0].first_auth);
    CHECK_TRUE(!exchanges[0].retry_auth);
    CHECK_TRUE(!exchanges[1].first_auth);
    CHECK_TRUE(exchanges[1].retry_auth);
    CHECK_EQ(exchanges[1].authorization, std::string("Basic YWxpY2U6czNjcmV0"));
  }

  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_TLS

// --- Range vs Accept-Encoding ------------------------------------------------
//
// Every real client (requests, curl, browsers, a CDN) sends
// `Accept-Encoding: gzip`. Keying the range decision off that header alone made
// every range request a full 200 as soon as the peer advertised gzip, even with
// compression disabled - which silently broke resumable downloads and CDN
// origin pulls. Ranges may only be dropped when the server can really change the
// representation.
UVPP_TEST(http_server, range_survives_accept_encoding_when_compression_is_off) {
  LoopThread thread("uvpp.http.range.encoding");
  CHECK_EQ(thread.Start(), 0);

  auto payload = std::make_shared<std::string>(1024, 'r');
  auto install = [payload](Server& server) {
    server.OnGet("/content", [payload](RequestContext& ctx) -> Task<void> {
      uvpp::http::ContentOptions content;
      content.content_type = "text/plain";
      co_await uvpp::http::ServeContent(ctx, *payload, content);
    });
  };

  std::shared_ptr<Server> plain;
  std::shared_ptr<Server> compressed;
  unsigned short plain_port = 0;
  unsigned short compressed_port = 0;
  bool started = false;
  thread.RunInLoopSync([&]() {
    auto plain_listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), ServerOptions{});
    ServerOptions compressing;
    compressing.compression.enabled = true;
    auto compressed_listened = Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0),
                                              std::move(compressing));
    if (!plain_listened || !compressed_listened) return;
    plain = *plain_listened;
    compressed = *compressed_listened;
    plain_port = plain->local_endpoint().port();
    compressed_port = compressed->local_endpoint().port();
    install(*plain);
    install(*compressed);
    UVPP_GO(thread.loop(), RunServer(plain));
    UVPP_GO(thread.loop(), RunServer(compressed));
    started = true;
  });
  CHECK_TRUE(started);

  auto probe = [](unsigned short port) {
    struct Reply {
      int status = 0;
      std::size_t body = 0;
      bool content_range = false;
    } reply;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
      ::close(fd);
      return reply;
    }
    const std::string request =
        "GET /content HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\n"
        "Range: bytes=0-9\r\nConnection: close\r\n\r\n";
    ::send(fd, request.data(), request.size(), 0);
    std::string data;
    char buffer[4096];
    for (;;) {
      const ssize_t got = ::recv(fd, buffer, sizeof(buffer), 0);
      if (got <= 0) break;
      data.append(buffer, static_cast<std::size_t>(got));
    }
    ::close(fd);
    const std::size_t head_end = data.find("\r\n\r\n");
    if (head_end == std::string::npos) return reply;
    const std::string head = data.substr(0, head_end);
    reply.status = std::atoi(head.c_str() + head.find(' ') + 1);
    reply.body = data.size() - head_end - 4;
    reply.content_range = head.find("Content-Range:") != std::string::npos;
    return reply;
  };

  const auto identity = probe(plain_port);
  CHECK_EQ(identity.status, 206);
  CHECK_EQ(identity.body, std::size_t{10});
  CHECK_TRUE(identity.content_range);

  // With compression enabled the representation may change, so dropping the
  // range (200 + Content-Encoding) is the correct answer.
  const auto encoded = probe(compressed_port);
  CHECK_EQ(encoded.status, 200);

  thread.RunInLoopSync([&]() {
    plain->Close();
    compressed->Close();
  });
  thread.Stop();
  thread.Join();
}

namespace {

/// The worker side of a hand-off: adopt the descriptor on this loop and serve it
/// through an attached server.
Task<void> ServeAdopted(Loop* loop, int fd, std::shared_ptr<Server> server,
                        std::atomic<int>* adopt_error) {
  int error = 0;
  auto stream = uvpp::TcpStream::Adopt(loop, fd, &error);
  if (stream == nullptr) {
    adopt_error->store(error);
    ::close(fd);
    co_return;
  }
  co_await server->HandleConnection(std::move(stream));
}

}  // namespace

// One loop accepts and another loop serves: the descriptor is `dup()`ed, the
// original handle is closed, and the duplicate is adopted on the worker loop.
// This is the shape that fixes the "few long-lived connections" skew, and it is
// the only one that also works on Windows and for AF_UNIX.
UVPP_TEST(http_server, attach_and_adopt_serve_a_handed_off_connection) {
  LoopThread worker("uvpp.http.handoff.worker");
  LoopThread acceptor("uvpp.http.handoff.acceptor");
  CHECK_EQ(worker.Start(), 0);
  CHECK_EQ(acceptor.Start(), 0);

  // Worker side: an attached server (no listener) with one route.
  std::shared_ptr<Server> server;
  bool attached = false;
  worker.RunInLoopSync([&]() {
    auto created = Server::Attach(worker.loop(), ServerOptions{});
    if (!created) return;
    server = *created;
    server->OnGet("/health", [](RequestContext& ctx) -> Task<void> {
      co_await ctx.Respond(200, "ok adopted");
    });
    attached = true;
  });
  CHECK_TRUE(attached);
  CHECK_TRUE(server != nullptr);

  // Acceptor side: one plain listener (no reuse_port), one accept, one hand-off.
  std::atomic<int> adopt_error{0};
  std::atomic<int> handed{0};
  unsigned short port = 0;
  bool listening = false;
  acceptor.RunInLoopSync([&]() {
    auto listened = uvpp::TcpListener::Listen(acceptor.loop(), Endpoint::LoopbackIpv4(0));
    if (!listened) return;
    port = (*listened)->local_endpoint().port();
    auto listener = *listened;
    UVPP_GO(acceptor.loop(), [](Loop* loop, std::shared_ptr<uvpp::TcpListener> listener,
                                std::shared_ptr<Server> server, Loop* worker_loop,
                                std::atomic<int>* adopt_error,
                                std::atomic<int>* handed) -> Task<void> {
      auto accepted = co_await listener->Accept();
      if (!accepted) co_return;
      std::shared_ptr<uvpp::Stream> stream = *accepted;
      const int fd = stream->NativeFd();
      const int dup_fd = fd >= 0 ? ::dup(fd) : -1;
      stream->Close();
      if (dup_fd < 0) co_return;
      const bool posted = worker_loop->Post([worker_loop, dup_fd, server, adopt_error, handed]() {
        handed->fetch_add(1);
        UVPP_GO(worker_loop, ServeAdopted(worker_loop, dup_fd, server, adopt_error));
      });
      if (!posted) ::close(dup_fd);
      co_return;
    }(acceptor.loop(), listener, server, worker.loop(), &adopt_error, &handed));
    listening = true;
  });
  CHECK_TRUE(listening);
  CHECK_TRUE(port != 0);

  // Client on the acceptor loop: the reply must come from the worker's server.
  ClientOptions options;
  options.request_timeout = 5s;
  auto created = Client::Create(acceptor.loop(), options);
  CHECK_TRUE(created);
  std::shared_ptr<Client> client = created ? *created : nullptr;
  CHECK_TRUE(client != nullptr);

  Outcome out;
  UVPP_GO(acceptor.loop(), [](Client* client, unsigned short port, Outcome* out) -> Task<void> {
    auto got = co_await client->Get(Url(port, "/health"));
    if (!got) {
      out->error = got.error();
      out->done.store(1);
      co_return;
    }
    out->status = (*got).head.status;
    out->body = (*got).body;
    out->done.store(1);
  }(client.get(), port, &out));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 200);
  CHECK_EQ(out.body, std::string("ok adopted"));
  CHECK_EQ(handed.load(), 1);
  CHECK_EQ(adopt_error.load(), 0);

  worker.RunInLoopSync([&]() { server->Close(); });
  acceptor.RunInLoopSync([&]() { client->CloseIdle(); });
  acceptor.Stop();
  worker.Stop();
  acceptor.Join();
  worker.Join();
}

// `Adopt` on a descriptor that is not a socket must fail instead of producing a
// stream that misbehaves later, and must leave the descriptor to the caller.
UVPP_TEST(http_server, adopt_rejects_a_descriptor_that_is_not_a_socket) {
  LoopThread thread("uvpp.http.adopt.bad");
  CHECK_EQ(thread.Start(), 0);
  int error = 0;
  bool rejected = false;
  thread.RunInLoopSync([&]() {
    const int fd = ::open("/dev/null", O_RDONLY);
    if (fd < 0) return;
    auto stream = uvpp::TcpStream::Adopt(thread.loop(), fd, &error);
    if (stream == nullptr) {
      ::close(fd);  // the contract: a failed Adopt leaves the fd unowned
      rejected = true;
    } else {
      stream->Close();
    }
  });
  CHECK_TRUE(rejected);
  CHECK_TRUE(error < 0);
  thread.Stop();
  thread.Join();
}
