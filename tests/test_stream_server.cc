// Tests for the server layer: listener + sessions + cap + graceful stop.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::KcpOptions;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Stream;
using uvpp::StreamServer;
using uvpp::StreamServerPolicy;
using uvpp::Task;
using uvpp::TcpStream;

Task<void> EchoLine(std::shared_ptr<Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) co_return;
    auto wrote = co_await stream->Write(*line);
    if (!wrote) co_return;
  }
}

struct Server {
  std::shared_ptr<StreamServer> server;
  unsigned short port = 0;
};

bool StartEchoServer(LoopThread& thread, StreamServerPolicy policy, Server* out) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine,
                                         policy);
    if (!listened) return;
    out->server = *listened;
    out->port = out->server->local_endpoint().port();
    UVPP_GO(thread.loop(), out->server->Serve());
    ok = true;
  });
  return ok;
}

struct ClientOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
};

Task<uvpp::Result<std::shared_ptr<Stream>>> DialLocal(Loop* loop, unsigned short port) {
  int rc = 0;
  std::shared_ptr<uvpp::Tcp> tcp = uvpp::Tcp::Create(loop, &rc);
  if (!tcp) co_return uvpp::Error(rc != 0 ? rc : UV_ENOMEM);
  auto connected = co_await uvpp::ConnectTo(tcp.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) co_return uvpp::Error(connected.error());
  co_return uvpp::Result<std::shared_ptr<Stream>>(uvpp::TcpStream::Create(std::move(tcp)));
}

Task<void> TalkOnce(Loop* loop, unsigned short port, std::string text, ClientOutcome* out) {
  auto dialed = co_await DialLocal(loop, port);
  if (!dialed) {
    out->status = dialed.error();
    out->done = 1;
    co_return;
  }
  std::shared_ptr<Stream> stream = *dialed;
  auto wrote = co_await stream->Write(text);
  if (!wrote) {
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    out->status = line.error();
    out->done = 1;
    co_return;
  }
  out->echoed.append(line->data(), line->size());
  stream->Close();
  out->status = 0;
  out->done = 1;
}

}  // namespace

UVPP_TEST(stream_server, serves_echo_and_tracks_sessions) {
  LoopThread thread("uvpp.stream_server.echo");
  CHECK_EQ(thread.Start(), 0);

  Server server;
  CHECK_TRUE(StartEchoServer(thread, StreamServerPolicy{}, &server));
  CHECK_TRUE(server.server != nullptr);
  CHECK_TRUE(server.port != 0);
  CHECK_TRUE(server.server->serving());

  ClientOutcome out;
  UVPP_GO(thread.loop(), TalkOnce(thread.loop(), server.port, "hello\n", &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  CHECK_EQ(out.status.get(), 0);
  CHECK_EQ(out.echoed.str(), std::string("hello\n"));

  // The session is removed once its handler returns; the accept loop keeps going.
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.server->ConnectionCount() == 0; }, 10s));

  std::atomic<int> graceful{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<StreamServer> target,
                              std::atomic<int>* flag) -> Task<void> {
      auto stopped = co_await target->Shutdown(1s);
      flag->store(stopped ? (stopped->graceful() ? 1 : 2) : 3);
    }(server.server, &graceful));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return graceful.load() != -1; }, 10s));
  CHECK_EQ(graceful.load(), 1);
  CHECK_FALSE(server.server->serving());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_server, connection_cap_closes_the_excess) {
  LoopThread thread("uvpp.stream_server.cap");
  CHECK_EQ(thread.Start(), 0);

  StreamServerPolicy policy;
  policy.max_connections = 1;
  Server server;
  CHECK_TRUE(StartEchoServer(thread, policy, &server));

  // Hold the single slot open with a client that never closes.
  std::shared_ptr<Stream> held;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Loop* loop, unsigned short port,
                              std::shared_ptr<Stream>* slot) -> Task<void> {
      auto dialed = co_await DialLocal(loop, port);
      if (!dialed) co_return;
      *slot = *dialed;
      // Sit on the slot until the server closes it (or the test does).
      (void)co_await (*slot)->Read();
    }(thread.loop(), server.port, &held));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.server->ConnectionCount() == 1; }, 10s));

  // The second connection is accepted and closed straight away: read gets EOF.
  ClientOutcome out;
  UVPP_GO(thread.loop(), TalkOnce(thread.loop(), server.port, "over\n", &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  CHECK_TRUE(out.status.get() != 0);

  thread.RunInLoopSync([&]() {
    if (held) held->Close();
    server.server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_server, adopt_pipe_listener) {
  LoopThread thread("uvpp.stream_server.pipe");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<StreamServer> server;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::ListenPipe(thread.loop(), "uvpp-stream-server-test", EchoLine);
    if (listened) server = *listened;
  });
  CHECK_TRUE(server != nullptr);
  // A pipe name is not an address; the endpoint stays empty on purpose.
  CHECK_FALSE(server->local_endpoint().valid());

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_server, listen_kcp_shares_the_same_lifecycle) {
  LoopThread thread("uvpp.stream_server.kcp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<StreamServer> server;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::ListenKcp(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine,
                                            KcpOptions{});
    if (listened) server = *listened;
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(server->local_endpoint().port() != 0);

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}
