// HTTP/1.1 without a framework: three routes, one connection, three round trips.
//
// The point of the example is what is *not* here - no request buffering, no
// per-connection state machine, no manual `Content-Length` bookkeeping. The head
// is parsed by the message layer, the body streams through it, and because the
// body framing follows the head, keep-alive keeps working without a special case.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::http::Connection;
using uvpp::http::Method;
using uvpp::http::Request;
using uvpp::http::Response;

uvpp::Task<void> Reply(Connection& connection, int status, std::string content_type,
                       std::string body) {
  Response response;
  response.status = status;
  response.headers.Set("Content-Type", std::move(content_type));
  response.headers.Set("Server", "uvpp-example");
  (void)co_await connection.WriteResponse(response, body);
  co_return;
}

/// One route table, one keep-alive loop. This is the whole server.
uvpp::Task<void> Handle(std::shared_ptr<Stream> stream) {
  auto connection = Connection::Create(std::move(stream));
  if (connection == nullptr) co_return;

  for (;;) {
    auto request = co_await connection->ReadRequest();
    if (!request) co_return;  // UV_EOF: the client is done; anything else: give up

    if (request->method == Method::kPost && request->target == "/echo") {
      auto body = co_await connection->ReadBody();
      if (!body) co_return;
      const std::string* type = request->headers.Get("Content-Type");
      std::printf("  [server] POST /echo with %zu bytes\n", body->size());
      // Named locals, not temporaries inside the `co_await`: GCC 11 destroys a
      // conditional temporary in a co_await expression twice.
      const std::string content_type = type != nullptr ? *type : "application/octet-stream";
      co_await Reply(*connection, 200, content_type, *body);
    } else if (request->target == "/stream") {
      // No Content-Length: the layer switches to chunked and the connection stays
      // reusable. Three pieces, one write each.
      Response response;
      response.status = 200;
      response.headers.Set("Content-Type", "text/plain");
      if (auto head = co_await connection->WriteResponseHead(response); !head) co_return;
      for (const char* piece : {"one ", "two ", "three\n"}) {
        if (auto wrote = co_await connection->WriteBody(piece); !wrote) co_return;
      }
      if (auto end = co_await connection->EndBody(); !end) co_return;
      std::printf("  [server] GET /stream as chunked\n");
    } else if (request->target == "/") {
      co_await Reply(*connection, 200, "text/plain", "uvpp http\n");
    } else {
      co_await Reply(*connection, 404, "text/plain", "no such route\n");
    }

    if (!connection->keep_alive()) co_return;
  }
}

uvpp::Task<void> Client(const Endpoint& address, std::atomic<int>* failures) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  auto stream = socket ? TcpStream::Create(socket) : nullptr;
  if (stream == nullptr) {
    std::fprintf(stderr, "client: %s\n", uvpp::StrError(error).c_str());
    failures->fetch_add(1);
    co_return;
  }
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), address);
  if (!connected) {
    std::fprintf(stderr, "connect: %s\n", uvpp::StrError(connected.error()).c_str());
    failures->fetch_add(1);
    co_return;
  }

  auto connection = Connection::Create(stream);

  struct Step {
    Method method;
    const char* target;
    const char* body;
  };
  const Step steps[] = {
      {Method::kGet, "/", ""},
      {Method::kPost, "/echo", "the body streams through the message layer"},
      {Method::kGet, "/stream", ""},
      {Method::kGet, "/nope", ""},
  };

  for (const Step& step : steps) {
    Request request;
    request.SetMethod(step.method);
    request.target = step.target;
    request.headers.Set("Host", "127.0.0.1");
    if (step.body[0] != '\0') request.headers.Set("Content-Type", "text/plain");

    if (auto wrote = co_await connection->WriteRequest(request, step.body); !wrote) {
      std::fprintf(stderr, "write: %s\n", uvpp::StrError(wrote.error()).c_str());
      failures->fetch_add(1);
      co_return;
    }
    auto response = co_await connection->ReadResponse();
    if (!response) {
      std::fprintf(stderr, "read: %s\n", uvpp::StrError(response.error()).c_str());
      failures->fetch_add(1);
      co_return;
    }
    auto body = co_await connection->ReadBody();
    if (!body) {
      failures->fetch_add(1);
      co_return;
    }
    std::printf("  [client] %s %s -> %d (%zu bytes) %s\n", uvpp::http::MethodText(step.method),
                step.target, response->status, body->size(), body->c_str());
    if (!connection->keep_alive()) {
      std::printf("  [client] the connection is not reusable after %s\n", step.target);
      break;
    }
  }

  std::printf("  [client] four routes, one socket, no reconnect\n");
  co_return;
}

Task<void> Demo(std::atomic<int>* failures) {
  auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
  if (!created) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(created.error()).c_str());
    failures->fetch_add(1);
    Loop::Current()->Stop();
    co_return;
  }
  std::shared_ptr<TcpListener> listener = *created;
  const Endpoint bound = listener->handle()->Local();
  std::printf("http/1.1 server on %s\n", bound.ToString().c_str());

  uvpp::SessionSet sessions;
  UVPP_GO(Loop::Current(), uvpp::Serve(listener, sessions, Handle));

  co_await Client(bound, failures);

  listener->Close();
  co_await uvpp::SleepFor(50ms);
  listener.reset();
  Loop::Current()->Stop();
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
