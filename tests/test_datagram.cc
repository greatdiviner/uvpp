// Tests for the datagram layer: request/reply, timeout, and the in-flight cap.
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

using uvpp::DatagramClient;
using uvpp::DatagramClientOptions;
using uvpp::DatagramServer;
using uvpp::DatagramServerOptions;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;

struct Server {
  std::shared_ptr<DatagramServer> server;
  Endpoint local;
};

/// Echo, addressed back to the sender. `slow` answers late so the in-flight cap
/// has something to overflow.
bool StartServer(LoopThread& thread, DatagramServerOptions policy, Server* out, bool serve = true) {
  bool ok = false;
  Server* slot = out;
  thread.RunInLoopSync([&]() {
    auto listened = DatagramServer::Listen(
        thread.loop(), Endpoint::LoopbackIpv4(0),
        [slot](const Endpoint& from, std::string_view payload) -> Task<void> {
          // The view dies with the callback, so anything that survives a
          // suspension has to be owned.
          std::string body(payload);
          const bool slow = body == "slow";
          (void)co_await uvpp::SchedYield();
          if (slow) co_await uvpp::SleepFor(80ms);
          if (!slot->server) co_return;
          (void)slot->server->socket()->TrySend(from, body);
        },
        policy);
    if (!listened) return;
    out->server = *listened;
    out->local = out->server->local_endpoint();
    if (serve) UVPP_GO(thread.loop(), out->server->Serve());
    ok = true;
  });
  return ok;
}

struct Reply {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text body;
};

Task<void> Ask(DatagramClient* client, Endpoint to, std::string payload,
               std::chrono::milliseconds timeout, Reply* out) {
  auto answer = co_await client->Request(to, payload, timeout);
  if (!answer) {
    out->status = answer.error();
    out->done = 1;
    co_return;
  }
  out->body.append(answer->data(), answer->size());
  out->status = 0;
  out->done = 1;
}

std::shared_ptr<DatagramClient> MakeClient(LoopThread& thread, DatagramClientOptions policy) {
  std::shared_ptr<DatagramClient> client;
  thread.RunInLoopSync([&]() {
    auto created = DatagramClient::Create(thread.loop(), policy);
    if (created) client = *created;
  });
  return client;
}

}  // namespace

UVPP_TEST(datagram, request_reply_round_trip) {
  LoopThread thread("uvpp.datagram.echo");
  CHECK_EQ(thread.Start(), 0);

  Server server;
  CHECK_TRUE(StartServer(thread, DatagramServerOptions{}, &server));
  CHECK_TRUE(server.server != nullptr);
  CHECK_TRUE(server.local.port() != 0);

  std::shared_ptr<DatagramClient> client = MakeClient(thread, DatagramClientOptions{});
  CHECK_TRUE(client != nullptr);

  Reply reply;
  UVPP_GO(thread.loop(), Ask(client.get(), server.local, "ping", 2s, &reply));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reply.done.get() == 1; }, 10s));
  CHECK_EQ(reply.status.get(), 0);
  CHECK_EQ(reply.body.str(), std::string("ping"));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.server->datagrams() >= 1; }, 2s));
  CHECK_EQ(server.server->dropped(), 0u);

  thread.RunInLoopSync([&]() {
    server.server->Close();
    client->socket()->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(datagram, request_times_out_without_an_answer) {
  LoopThread thread("uvpp.datagram.timeout");
  CHECK_EQ(thread.Start(), 0);

  Server server;
  CHECK_TRUE(StartServer(thread, DatagramServerOptions{}, &server));
  std::shared_ptr<DatagramClient> client = MakeClient(thread, DatagramClientOptions{});
  CHECK_TRUE(client != nullptr);

  // Address the request at the server but make the server ignore it: port 1 on
  // loopback has nobody listening, so nothing can come back.
  Reply reply;
  UVPP_GO(thread.loop(), Ask(client.get(), Endpoint::LoopbackIpv4(1), "ping", 60ms, &reply));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reply.done.get() == 1; }, 10s));
  CHECK_EQ(reply.status.get(), UV_ETIMEDOUT);

  thread.RunInLoopSync([&]() {
    server.server->Close();
    client->socket()->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(datagram, inflight_cap_drops_instead_of_queueing) {
  LoopThread thread("uvpp.datagram.cap");
  CHECK_EQ(thread.Start(), 0);

  DatagramServerOptions server_options;
  server_options.max_inflight = 1;
  Server server;
  CHECK_TRUE(StartServer(thread, server_options, &server));
  // The same knob bag, under the same name as every other layer: readable back.
  CHECK_EQ(server.server->options().max_inflight, std::size_t{1});
  std::shared_ptr<DatagramClient> client = MakeClient(thread, DatagramClientOptions{});
  CHECK_TRUE(client != nullptr);

  // Five "slow" datagrams into a one-slot server: at least four are dropped.
  thread.RunInLoopSync([&]() {
    for (int i = 0; i < 5; ++i) {
      (void)client->SendTo(server.local, "slow");
    }
  });
  // Every send is queued asynchronously: wait until all five reached the server
  // (the dropped counter can flip after the second datagram arrives).
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.server->datagrams() >= 5; }, 5s));
  CHECK_EQ(server.server->datagrams(), 5u);
  CHECK_TRUE(server.server->dropped() >= 1);

  thread.RunInLoopSync([&]() {
    server.server->Close();
    client->socket()->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(datagram, serve_returns_when_shutdown) {
  LoopThread thread("uvpp.datagram.shutdown");
  CHECK_EQ(thread.Start(), 0);

  Server server;
  CHECK_TRUE(StartServer(thread, DatagramServerOptions{}, &server, false));
  CHECK_FALSE(server.server->serving());

  std::atomic<int> stopped{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<DatagramServer> target,
                              std::atomic<int>* flag) -> Task<void> {
      auto served = co_await target->Serve();
      flag->store(served ? 0 : served.error());
    }(server.server, &stopped));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.server->serving(); }, 5s));
  // A second Serve is refused instead of fighting over the receive slot.
  std::atomic<int> second{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<DatagramServer> target,
                              std::atomic<int>* flag) -> Task<void> {
      auto served = co_await target->Serve();
      flag->store(served ? 0 : served.error());
    }(server.server, &second));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.load() != -1; }, 5s));
  CHECK_EQ(second.load(), UV_EALREADY);

  thread.RunInLoopSync([&]() { server.server->Shutdown(); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stopped.load() != -1; }, 5s));
  CHECK_EQ(stopped.load(), 0);
  CHECK_FALSE(server.server->serving());

  // After the stop, Serve has nothing left to wait for.
  std::atomic<int> after{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<DatagramServer> target,
                              std::atomic<int>* flag) -> Task<void> {
      auto served = co_await target->Serve();
      flag->store(served ? 0 : served.error());
    }(server.server, &after));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return after.load() != -1; }, 5s));
  CHECK_EQ(after.load(), UV_EOF);

  thread.RunInLoopSync([&]() { server.server->Close(); });
  thread.Stop();
  thread.Join();
}
