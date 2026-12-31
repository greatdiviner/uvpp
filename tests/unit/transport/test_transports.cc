// The per-transport namespaces: `tcp::` / `pipe::` / `kcp::` / `udp::` / `http::` / `ws::`.
//
// One vocabulary across six transports - `Client` dials, `Server` listens and
// stops, `Session` is the connection. These cases exist so the names cannot drift
// back into `StreamClient`-only spelling without a red suite, and so the facade is
// proven to be a facade (the engine behind it is still `StreamClient` /
// `StreamServer`).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <type_traits>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;

/// A name nothing else in the test run uses.
std::string UniquePipeName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
#if defined(_WIN32)
  const std::string base = std::string("uvpp-test-") + tag + "-" +
                           std::to_string(::_getpid()) + "-" + std::to_string(seq);
#else
  const std::string base = std::string("/tmp/uvpp-test-") + tag + "-" +
                           std::to_string(::getpid()) + "-" + std::to_string(seq) + ".sock";
#endif
  return uvpp::Pipe::Name(base);
}

void RemovePipeName(const std::string& name) {
#if !defined(_WIN32)
  std::remove(name.c_str());
#else
  (void)name;
#endif
}

/// Server side of every case below: echo a line back.
Task<void> EchoLine(std::shared_ptr<uvpp::Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) co_return;
    auto wrote = co_await stream->Write(*line);
    if (!wrote) co_return;
  }
}

/// Client side: write one line, expect it back.
Task<void> PingLine(std::shared_ptr<uvpp::Stream> stream, uvpp_test::Cell<int>* status,
                    uvpp_test::Cell<int>* done, uvpp_test::Text* echoed) {
  auto wrote = co_await stream->Write("ping\n");
  if (!wrote) {
    *status = wrote.error();
    *done = 1;
    co_return;
  }
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    *status = line.error();
    *done = 1;
    co_return;
  }
  echoed->append(line->data(), line->size());
  *status = 0;
  *done = 1;
}

// The namespace spellings are exactly the types they claim to be - an alias is not
// allowed to quietly become a copy or a subclass.
static_assert(std::is_same_v<uvpp::tcp::Session, uvpp::TcpStream>);
static_assert(std::is_same_v<uvpp::tcp::Listener, uvpp::TcpListener>);
static_assert(std::is_same_v<uvpp::pipe::Session, uvpp::PipeStream>);
static_assert(std::is_same_v<uvpp::pipe::Listener, uvpp::PipeListener>);
#if UVPP_HAS_KCP
static_assert(std::is_same_v<uvpp::kcp::Session, uvpp::KcpStream>);
static_assert(std::is_same_v<uvpp::kcp::Listener, uvpp::KcpListener>);
#endif
static_assert(std::is_same_v<uvpp::udp::Client, uvpp::DatagramClient>);
static_assert(std::is_same_v<uvpp::udp::Server, uvpp::DatagramServer>);
static_assert(std::is_same_v<uvpp::http::Session, uvpp::http::Connection>);
static_assert(std::is_same_v<uvpp::ws::Session, uvpp::ws::Connection>);
// `ws::Server` is `http::Server`: the upgrade happens inside it, not beside it.
static_assert(std::is_same_v<uvpp::ws::Server, uvpp::http::Server>);

// Every session type is a `Stream`, which is what makes the echo handler above
// transport-agnostic.
static_assert(std::is_base_of_v<uvpp::Stream, uvpp::tcp::Session>);
static_assert(std::is_base_of_v<uvpp::Stream, uvpp::pipe::Session>);
#if UVPP_HAS_KCP
static_assert(std::is_base_of_v<uvpp::Stream, uvpp::kcp::Session>);
#endif

}  // namespace

UVPP_TEST(transports, tcp_client_and_server_speak_one_vocabulary) {
  LoopThread thread("uvpp.transports.tcp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::tcp::Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(port != 0);
  CHECK_TRUE(server->serving());
  // The facade still reports through the layer beneath it.
  CHECK_TRUE(server->engine() != nullptr);
  CHECK_TRUE(server->listener() != nullptr);
  CHECK_EQ(server->listener()->local_endpoint().port(), port);

  std::shared_ptr<uvpp::tcp::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::tcp::Client::Create(thread.loop(), uvpp::tcp::ClientOptions{.attempts = 2});
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  std::shared_ptr<uvpp::tcp::Session> session;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::tcp::Client* c, unsigned short target,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* dn,
                              uvpp_test::Text* text,
                              std::shared_ptr<uvpp::tcp::Session>* out) -> Task<void> {
      auto dialed = co_await c->Dial("127.0.0.1", target);
      if (!dialed) {
        *st = dialed.error();
        *dn = 1;
        co_return;
      }
      *out = *dialed;
      co_await PingLine(*dialed, st, dn, text);
    }(client.get(), port, &status, &done, &echoed, &session));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(echoed.str(), std::string("ping\n"));
  CHECK_EQ(client->dial_count(), 1u);

  thread.RunInLoopSync([&]() {
    CHECK_EQ(server->connection_count(), std::size_t{1});
    if (session) session->Close();
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->connection_count() == 0; }, 10s));

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transports, pipe_client_and_server_speak_one_vocabulary) {
  LoopThread thread("uvpp.transports.pipe");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("transports");
  std::shared_ptr<uvpp::pipe::Server> server;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::pipe::Server::Listen(thread.loop(), name, EchoLine);
    if (listened) server = *listened;
  });
  CHECK_TRUE(server != nullptr);
  CHECK_EQ(server->local_name(), name);

  std::shared_ptr<uvpp::pipe::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::pipe::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::pipe::Client* c, std::string path,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* dn,
                              uvpp_test::Text* text) -> Task<void> {
      auto dialed = co_await c->Dial(path);
      if (!dialed) {
        *st = dialed.error();
        *dn = 1;
        co_return;
      }
      co_await PingLine(*dialed, st, dn, text);
    }(client.get(), name, &status, &done, &echoed));
  });
  // The listener is bound but its accept loop only starts now: the connect still
  // succeeds because the socket is already listening and the kernel queues it.
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), server->Serve()); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(echoed.str(), std::string("ping\n"));

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

#if UVPP_HAS_KCP
UVPP_TEST(transports, kcp_client_and_server_speak_one_vocabulary) {
  LoopThread thread("uvpp.transports.kcp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::kcp::Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::kcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(port != 0);

  std::shared_ptr<uvpp::kcp::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::kcp::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::kcp::Client* c, unsigned short target,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* dn,
                              uvpp_test::Text* text) -> Task<void> {
      auto dialed = co_await c->Dial(Endpoint::LoopbackIpv4(target));
      if (!dialed) {
        *st = dialed.error();
        *dn = 1;
        co_return;
      }
      co_await PingLine(*dialed, st, dn, text);
    }(client.get(), port, &status, &done, &echoed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 1; }, 20s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(echoed.str(), std::string("ping\n"));
  CHECK_EQ(client->dial_count(), 1u);

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_KCP

UVPP_TEST(transports, udp_is_the_pair_it_says_it_is) {
  LoopThread thread("uvpp.transports.udp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::udp::Server> server;
  Endpoint local;
  thread.RunInLoopSync([&]() {
    // `udp::Server::ContextHandler` is `(self, from, payload)`: a reply goes out
    // through `self.socket()`, and there is still no session to write back to -
    // which is exactly why `udp` has no `Session`.
    uvpp::udp::Server::ContextHandler echo =
        [](uvpp::udp::Server& self, const Endpoint& from,
           std::string_view payload) -> Task<void> {
      (void)self.socket()->SendTo(from, payload);
      co_return;
    };
    auto listened = uvpp::udp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), echo);
    if (!listened) return;
    server = *listened;
    local = server->local_endpoint();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  std::shared_ptr<uvpp::udp::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::udp::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text reply;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::udp::Client* c, Endpoint target,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* dn,
                              uvpp_test::Text* text) -> Task<void> {
      auto answer = co_await c->Request(target, "ping", 2s);
      if (!answer) {
        *st = answer.error();
        *dn = 1;
        co_return;
      }
      text->append(answer->data(), answer->size());
      *st = 0;
      *dn = 1;
    }(client.get(), local, &status, &done, &reply));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(reply.str(), std::string("ping"));

  thread.RunInLoopSync([&]() {
    server->Close();
    client->socket()->Close();
  });
  thread.Stop();
  thread.Join();
}
