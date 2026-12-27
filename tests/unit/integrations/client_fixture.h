// uvpp integrations tests — a loopback `web::Server` and a loop thread.
//
// The four service clients have no socket of their own (that is an invariant of
// the module: they only ever speak through `web::Client`), so the honest test is
// a real HTTP server on 127.0.0.1 answering whatever the test needs - not a
// mocked client. This header holds the ~50 lines all three client test files
// would otherwise repeat.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

namespace uvpp_itest {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;

/// `options.endpoint`-style URL for a server listening on this port.
inline std::string LoopbackUrl(unsigned short port) {
  return "http://127.0.0.1:" + std::to_string(port);
}

/// Starts a server on an ephemeral loopback port, registers |routes|, and begins
/// serving. Returns the port (0 on failure); the server is handed back so the
/// caller can close it after the assertions.
inline unsigned short StartHttp(LoopThread& thread, std::shared_ptr<uvpp::http::Server>* out,
                                const std::function<void(uvpp::http::Server&)>& routes) {
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    uvpp::http::ServerOptions options;
    auto listened = uvpp::http::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), options);
    if (!listened) return;
    std::shared_ptr<uvpp::http::Server> server = *listened;
    routes(*server);
    port = server->local_endpoint().port();
    *out = server;
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::http::Server> target) -> Task<void> {
      co_await target->Serve();
    }(server));
  });
  return port;
}

inline void StopHttp(LoopThread& thread, std::shared_ptr<uvpp::http::Server>* server) {
  if (!*server) return;
  thread.RunInLoopSync([&]() { (*server)->Close(); });
  uvpp_test::WaitFor([&]() { return (*server)->connection_count() == 0; }, std::chrono::seconds(5));
}

/// Read a field written on the loop thread.
inline std::string Str(const uvpp_test::Guarded<std::string>& field) {
  return field.with([](const std::string& value) { return value; });
}

/// A loop thread that lives as long as the fixture.
struct LoopThreadHolder {
  LoopThreadHolder() : thread("uvpp-integrations-test") { started = thread.Start() == 0; }
  ~LoopThreadHolder() {
    thread.Stop();
    thread.Join();
  }

  LoopThread thread;
  bool started = false;
};

/// Creates the HTTP client on the loop thread (its pool lives there).
inline std::shared_ptr<uvpp::http::Client> MakeHttpClient(LoopThread& thread) {
  std::shared_ptr<uvpp::http::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::http::Client::Create(thread.loop());
    if (created) client = *created;
  });
  return client;
}

/// One request as the server saw it (written on the loop thread, read by the
/// test thread).
struct SeenRequest {
  uvpp_test::Guarded<std::string> method;
  uvpp_test::Guarded<std::string> target;
  uvpp_test::Guarded<std::string> body;
  /// Body of the *first* request only (later ones overwrite `body`).
  uvpp_test::Guarded<std::string> first_body;
  uvpp_test::Guarded<std::string> query;
  uvpp_test::Guarded<std::map<std::string, std::string>> headers;
  uvpp_test::Cell<int> count{0};

  void Capture(uvpp::http::RequestContext& ctx) {
    const uvpp::http::Request& request = ctx.request();
    method.with([&](std::string& value) { value = request.method_text; });
    target.with([&](std::string& value) { value = std::string(ctx.path()); });
    body.with([&](std::string& value) { value = std::string(ctx.body()); });
    if (count.get() == 0) {
      first_body.with([&](std::string& value) { value = std::string(ctx.body()); });
    }
    query.with([&](std::string& value) { value = std::string(ctx.query()); });
    std::map<std::string, std::string> collected;
    for (const uvpp::http::Header& header : request.headers.entries()) {
      std::string name;
      name.reserve(header.name.size());
      for (char ch : header.name) {
        name.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch);
      }
      collected[name] = header.value;
    }
    headers.with([&](std::map<std::string, std::string>& all) { all = std::move(collected); });
    count = count.get() + 1;
  }

  /// Header value as seen by the last request ("" when absent).
  std::string Header(std::string_view name) const {
    std::string key(name);
    return headers.with([&key](const std::map<std::string, std::string>& all) {
      auto found = all.find(key);
      return found == all.end() ? std::string() : found->second;
    });
  }
};

}  // namespace uvpp_itest

#endif  // UVPP_HAS_DNS
