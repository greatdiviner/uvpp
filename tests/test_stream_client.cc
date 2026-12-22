// Tests for the client layer: retries, the dial counter, and the options it owns.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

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
using uvpp::StreamClientPolicy;
using uvpp::StreamServer;
using uvpp::StreamServerPolicy;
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

std::shared_ptr<StreamClient> MakeClient(LoopThread& thread, StreamClientPolicy policy) {
  std::shared_ptr<StreamClient> client;
  thread.RunInLoopSync([&]() {
    auto created = StreamClient::Create(thread.loop(), policy);
    if (created) client = *created;
  });
  return client;
}

}  // namespace

UVPP_TEST(stream_client, retries_a_refused_port_and_counts_attempts) {
  LoopThread thread("uvpp.stream_client.retry");
  CHECK_EQ(thread.Start(), 0);

  StreamClientPolicy policy;
  policy.attempts = 3;
  policy.backoff = 5ms;
  std::shared_ptr<StreamClient> client = MakeClient(thread, policy);
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(client->policy().attempts, 3);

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
                                         StreamServerPolicy{});
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);

  StreamClientPolicy policy;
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

  std::shared_ptr<StreamClient> client = MakeClient(thread, StreamClientPolicy{});
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(client->policy().attempts, 1);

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

#endif  // UVPP_HAS_DNS
