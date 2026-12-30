// Tests for the client layer: retries, the dial counter, and the options it owns.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Stream;
using uvpp::StreamClient;
using uvpp::StreamClientOptions;
using uvpp::StreamServer;
using uvpp::StreamServerOptions;
using uvpp::Task;

Task<void> EchoLine(std::shared_ptr<Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) co_return;
    auto wrote = co_await stream->Write(*line);
    if (!wrote) co_return;
  }
}

/// A loopback port with a listener that was closed right after binding: connecting
/// gets a refusal, which is what makes "this attempt failed" deterministic.
unsigned short ClosedPort(LoopThread& thread) {
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listener = uvpp::TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (!listener) return;
    port = (*listener)->handle()->Local().port();
    (*listener)->Close();
  });
  return port;
}

struct DialOutcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  std::shared_ptr<Stream> stream;
};

Task<void> RunDial(StreamClient* client, Endpoint target, DialOutcome* out) {
  auto dialed = co_await client->DialEndpoint(target);
  if (!dialed) {
    out->status = dialed.error();
    out->done = 1;
    co_return;
  }
  out->stream = (*dialed).stream;
  auto wrote = co_await out->stream->Write("ping\n");
  if (!wrote) {
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  auto line = co_await out->stream->ReadUntil("\n");
  if (!line) {
    out->status = line.error();
    out->done = 1;
    co_return;
  }
  out->echoed.append(line->data(), line->size());
  out->status = 0;
  out->done = 1;
}

std::shared_ptr<StreamClient> MakeClient(LoopThread& thread, StreamClientOptions policy) {
  std::shared_ptr<StreamClient> client;
  thread.RunInLoopSync([&]() {
    auto created = StreamClient::Create(thread.loop(), policy);
    if (created) client = *created;
  });
  return client;
}

/// A name nothing else in the test run uses (POSIX sockets leave the path behind).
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

}  // namespace

UVPP_TEST(stream_client, retries_a_refused_port_and_counts_attempts) {
  LoopThread thread("uvpp.stream_client.retry");
  CHECK_EQ(thread.Start(), 0);

  StreamClientOptions policy;
  policy.attempts = 3;
  policy.backoff = 5ms;
  std::shared_ptr<StreamClient> client = MakeClient(thread, policy);
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(client->options().attempts, 3);

  const unsigned short port = ClosedPort(thread);
  CHECK_TRUE(port != 0);

  DialOutcome out;
  UVPP_GO(thread.loop(), RunDial(client.get(), Endpoint::LoopbackIpv4(port), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  // A refused connect is retryable, so every attempt was spent.
  CHECK_EQ(out.status.get(), UV_ECONNREFUSED);
  CHECK_EQ(client->dial_count(), 3u);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_client, first_attempt_wins_against_a_live_server) {
  LoopThread thread("uvpp.stream_client.live");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<StreamServer> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine,
                                         StreamServerOptions{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);

  StreamClientOptions policy;
  policy.attempts = 3;
  policy.backoff = 5ms;
  std::shared_ptr<StreamClient> client = MakeClient(thread, policy);

  DialOutcome out;
  UVPP_GO(thread.loop(), RunDial(client.get(), Endpoint::LoopbackIpv4(port), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  CHECK_EQ(out.status.get(), 0);
  CHECK_EQ(out.echoed.str(), std::string("ping\n"));
  // Retries exist for failures; a success must not spend them.
  CHECK_EQ(client->dial_count(), 1u);

  thread.RunInLoopSync([&]() {
    if (out.stream) out.stream->Close();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_client, cancellation_and_bad_arguments) {
  LoopThread thread("uvpp.stream_client.args");
  CHECK_EQ(thread.Start(), 0);

  // nullptr loop is an error, not a crash.
  auto created = StreamClient::Create(nullptr);
  CHECK_FALSE(created);
  CHECK_EQ(created.error(), UV_EINVAL);

  std::shared_ptr<StreamClient> client = MakeClient(thread, StreamClientOptions{});
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(client->options().attempts, 1);

  uvpp::CancelSource source;
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](StreamClient* target, uvpp::CancelToken token,
                              std::atomic<int>* out_status,
                              std::atomic<int>* out_done) -> Task<void> {
      auto dialed = co_await target->DialEndpoint(Endpoint::LoopbackIpv4(1), token);
      out_status->store(dialed ? 0 : dialed.error());
      out_done->store(1);
    }(client.get(), source.Token(), &status, &done));
    source.Cancel();
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }, 10s));
  CHECK_TRUE(status.load() != 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_client, the_stream_reports_the_same_endpoints_as_the_server) {
  LoopThread thread("uvpp.stream_client.endpoints");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<StreamServer> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(port != 0);

  std::shared_ptr<StreamClient> client = MakeClient(thread, StreamClientOptions{});
  DialOutcome out;
  UVPP_GO(thread.loop(), RunDial(client.get(), Endpoint::LoopbackIpv4(port), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  CHECK_EQ(out.status.get(), 0);

  thread.RunInLoopSync([&]() {
    // Layer by layer: the server, its listener and the connected stream all
    // answer with the same port, and the stream also knows who it is talking to.
    CHECK_EQ(server->local_endpoint().port(), port);
    CHECK_TRUE(server->listener() != nullptr);
    CHECK_EQ(server->listener()->local_endpoint().port(), port);
    CHECK_TRUE(out.stream->local_endpoint().valid());
    CHECK_EQ(out.stream->peer_endpoint().port(), port);
    CHECK_TRUE(!out.stream->peer_name().empty());
    CHECK_TRUE(!out.stream->local_name().empty());
    CHECK_TRUE(out.stream->local_name() == out.stream->LocalName());
    CHECK_EQ(server->connection_count(), std::size_t{1});
    CHECK_EQ(server->ConnectionCount(), server->connection_count());
  });

  thread.RunInLoopSync([&]() {
    if (out.stream) out.stream->Close();
    server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stream_client, dial_pipe_uses_the_same_entry_point) {
  LoopThread thread("uvpp.stream_client.pipe");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("client-dial");
  std::shared_ptr<StreamServer> server;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::ListenPipe(thread.loop(), name, EchoLine);
    if (!listened) return;
    server = *listened;
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  // A pipe has a name, not an address - one of the two accessors answers.
  thread.RunInLoopSync([&]() {
    CHECK_FALSE(server->local_endpoint().valid());
    CHECK_EQ(server->listener()->local_name(), name);
  });

  StreamClientOptions options;
  options.attempts = 3;
  options.backoff = 20ms;
  std::shared_ptr<StreamClient> client = MakeClient(thread, options);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  std::shared_ptr<uvpp::PipeStream> dialed_stream;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](StreamClient* target, std::string path,
                              uvpp_test::Cell<int>* out_status, uvpp_test::Cell<int>* out_done,
                              uvpp_test::Text* out_text,
                              std::shared_ptr<uvpp::PipeStream>* out_stream) -> Task<void> {
      auto dialed = co_await target->DialPipe(path);
      if (!dialed) {
        *out_status = dialed.error();
        *out_done = 1;
        co_return;
      }
      if ((*dialed).attempts != 1 || (*dialed).name != path) {
        *out_status = UV_EINVAL;
        *out_done = 1;
        co_return;
      }
      *out_stream = (*dialed).stream;
      auto wrote = co_await (*dialed).stream->Write("ping\n");
      if (!wrote) {
        *out_status = wrote.error();
        *out_done = 1;
        co_return;
      }
      auto line = co_await (*dialed).stream->ReadUntil("\n");
      if (!line) {
        *out_status = line.error();
        *out_done = 1;
        co_return;
      }
      out_text->append(line->data(), line->size());
      *out_status = 0;
      *out_done = 1;
    }(client.get(), name, &status, &done, &echoed, &dialed_stream));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(echoed.str(), std::string("ping\n"));
  CHECK_EQ(client->dial_count(), 1u);

  thread.RunInLoopSync([&]() {
    if (dialed_stream) dialed_stream->Close();
    server->Close();
  });
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
UVPP_TEST(stream_client, dial_kcp_uses_the_same_entry_point) {
  LoopThread thread("uvpp.stream_client.kcp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<StreamServer> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = StreamServer::ListenKcp(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(port != 0);

  std::shared_ptr<StreamClient> client = MakeClient(thread, StreamClientOptions{});
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](StreamClient* target, unsigned short kcp_port,
                              uvpp_test::Cell<int>* out_status, uvpp_test::Cell<int>* out_done,
                              uvpp_test::Text* out_text) -> Task<void> {
      auto dialed = co_await target->DialKcp(Endpoint::LoopbackIpv4(kcp_port));
      if (!dialed) {
        *out_status = dialed.error();
        *out_done = 1;
        co_return;
      }
      auto wrote = co_await (*dialed)->Write("ping\n");
      if (!wrote) {
        *out_status = wrote.error();
        *out_done = 1;
        co_return;
      }
      auto line = co_await (*dialed)->ReadUntil("\n");
      if (!line) {
        *out_status = line.error();
        *out_done = 1;
        co_return;
      }
      out_text->append(line->data(), line->size());
      *out_status = 0;
      *out_done = 1;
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

#endif  // UVPP_HAS_DNS
