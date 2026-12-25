// The HTTP/HTTPS client and server in one program: `http::Server` owns the routes,
// `http::Client` owns the pooling, and neither one repeats the message layer.
//
// What to look for:
//
//   * one dial for six requests (`pooled: yes` after the first),
//   * a redirect followed with RFC 3986 resolution (`/final`, relative),
//   * `HEAD` with headers but no body,
//   * a WebSocket upgrade on the same listener that serves plain HTTP,
//   * and a graceful stop that waits for the last request.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Task;
using uvpp::http::Client;
using uvpp::http::ClientOptions;
using uvpp::http::Method;
using uvpp::http::RequestContext;
using uvpp::http::Response;
using uvpp::http::Server;
using uvpp::http::ServerOptions;

Task<void> Demo(std::atomic<int>* failures) {
  Loop* loop = Loop::Current();

  ServerOptions server_options;
  server_options.server_header = "uvpp-example";
  auto listened = Server::Listen(loop, Endpoint::LoopbackIpv4(0), std::move(server_options));
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    failures->fetch_add(1);
    loop->Stop();
    co_return;
  }
  std::shared_ptr<Server> server = *listened;
  const std::string authority = "127.0.0.1:" + std::to_string(server->local_endpoint().port());
  const std::string origin = "http://" + authority;
  const std::string ws_origin = "ws://" + authority;
  std::printf("http/1.1 server on %s\n", origin.c_str());

  server->OnGet("/", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, "index");
  });
  server->OnPost("/echo", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, ctx.body());
  });
  server->OnGet("/api/*", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.RespondJson(200, std::string(R"({"path":")") + std::string(ctx.path()) + "\"}");
  });
  server->OnGet("/moved", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 302;
    head.headers.Set("Location", "/");  // relative: resolved against the request URL
    co_await ctx.Respond(head, "");
  });
  server->OnGet("/stream", [](RequestContext& ctx) -> Task<void> {
    auto head = co_await ctx.WriteHead(200, "text/plain");
    if (!head) co_return;
    for (const std::string_view piece : {"chunked ", "response ", "body\n"}) {
      auto wrote = co_await ctx.connection().WriteBody(piece);
      if (!wrote) co_return;
    }
    co_await ctx.connection().EndBody();
  });
  server->OnWebSocket("/ws", [](RequestContext& ctx,
                                std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
    (void)ctx;
    for (;;) {
      auto message = co_await socket->ReadMessage();
      if (!message) co_return;
      if ((*message).opcode == uvpp::ws::Opcode::kClose) co_return;
      if (!(co_await socket->WriteMessage((*message).opcode, (*message).payload))) co_return;
    }
  });

  UVPP_GO(loop, [](std::shared_ptr<Server> serving) -> Task<void> {
    co_await serving->Serve();
  }(server));

  // --- the client -----------------------------------------------------------
  ClientOptions client_options;
  client_options.user_agent = "uvpp-example/1.0";
  client_options.request_timeout = 5s;
  uvpp::Result<std::shared_ptr<Client>> created = Client::Create(loop, client_options);
  if (!created) {
    std::fprintf(stderr, "client: %s\n", uvpp::StrError(created.error()).c_str());
    failures->fetch_add(1);
    loop->Stop();
    co_return;
  }
  std::shared_ptr<Client> client = std::move(*created);

  auto report = [failures](const char* label, const uvpp::http::ClientResponse& response) {
    std::printf("  %-18s %d  %zu bytes  redirects=%d pooled=%s\n", label, response.head.status,
                response.body.size(), response.redirects, response.reused ? "yes" : "no");
    if (response.head.status == 0) failures->fetch_add(1);
  };

  auto index = co_await client->Get(origin + "/");
  if (!index) {
    std::printf("  GET / -> %s\n", uvpp::StrError(index.error()).c_str());
    failures->fetch_add(1);
  } else {
    report("GET /", *index);
  }

  auto echo = co_await client->Post(origin + "/echo", "the pooled second request", "text/plain");
  if (!echo) {
    failures->fetch_add(1);
  } else {
    report("POST /echo", *echo);
  }

  auto api = co_await client->Get(origin + "/api/v1/items?limit=2");
  if (api) report("GET /api/v1/...", *api);

  auto moved = co_await client->Get(origin + "/moved");
  if (moved) report("GET /moved", *moved);

  auto head = co_await client->Head(origin + "/");
  if (head) {
    const std::string* length = (*head).head.headers.Get("Content-Length");
    std::printf("  %-18s %d  body=%zu  content-length=%s\n", "HEAD /", (*head).head.status,
                (*head).body.size(), length != nullptr ? length->c_str() : "-");
  }

  auto streamed = co_await client->Get(origin + "/stream");
  if (streamed) report("GET /stream", *streamed);

  const std::size_t sockets = client->IdleConnections();
  std::printf("  idle connections kept: %zu\n", sockets);

  auto socket = co_await uvpp::ws::DialUrl(loop, ws_origin + "/ws");
  if (!socket) {
    std::printf("  ws dial -> %s\n", uvpp::StrError(socket.error()).c_str());
    failures->fetch_add(1);
  } else {
    co_await (*socket)->WriteMessage(uvpp::ws::Opcode::kText, "hello over websocket");
    auto echoed = co_await (*socket)->ReadMessage();
    std::printf("  ws echo           %s\n",
                echoed ? (*echoed).payload.c_str() : uvpp::StrError(echoed.error()).c_str());
    co_await (*socket)->WriteClose(1000);
  }

  client->CloseIdle();
  auto stopped = co_await server->Shutdown(2s);
  std::printf("  shutdown          %s (%zu sessions)\n",
              stopped ? (stopped->graceful() ? "graceful" : "forced") : "error",
              stopped ? stopped->sessions : 0);
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }
  std::atomic<int> failures{0};
  UVPP_GO(loop.get(), Demo(&failures));
  loop->Run();
  std::printf("done\n");
  return failures.load() == 0 ? 0 : 1;
}
