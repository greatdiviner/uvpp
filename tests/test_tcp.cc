// TCP client + server tests.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Tcp;

constexpr int kBacklog = 64;
/// "callback has not run yet" sentinel; a real status is 0 or negative.
constexpr int kPending = 1;

}  // namespace

UVPP_TEST(tcp, server_echoes_back_to_client) {
  LoopThread thread("uvpp.tcp.echo");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> server;
  std::shared_ptr<Tcp> client;
  std::vector<std::shared_ptr<Tcp>> sessions;
  uvpp_test::Text received;
  Endpoint bound;
  int create_status = 0;
  int bind_status = 1;
  int listen_status = 1;
  int connect_call = 1;
  uvpp_test::Cell<int> connect_status{kPending};
  uvpp_test::Cell<int> write_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Tcp::Create(thread.loop(), &create_status);
    bind_status = server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    listen_status = server->Listen(kBacklog, [&sessions](int status,
                                                       std::shared_ptr<Tcp> connection) {
      if (status != 0 || !connection) {
        return;
      }
      // The server owns its accepted sessions; a callback must never be the only
      // owner of the handle it is registered on (that would be a cycle).
      sessions.push_back(connection);
      Tcp* session = connection.get();
      session->ReadStart([session](int read_status, std::string_view data) {
        if (read_status == 0 && !data.empty()) {
          session->Write(data);  // echo
        }
      });
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(listen_status, 0);
  CHECK(bound.port() != 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client = Tcp::Create(thread.loop(), &create_status);
    connect_call = client->Connect(bound, [&](int status) {
      connect_status = status;
      if (status != 0) {
        return;
      }
      client->ReadStart([&](int read_status, std::string_view data) {
        if (read_status == 0) {
          received.append(data.data(), data.size());
        }
      });
      write_status = client->Write("hello tcp");
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(connect_call, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect_status != kPending; }));
  CHECK_EQ(connect_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status != kPending; }));
  CHECK_EQ(write_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received == "hello tcp"; }));

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(tcp, several_clients_are_served_concurrently) {
  LoopThread thread("uvpp.tcp.many");
  CHECK_EQ(thread.Start(), 0);

  constexpr int kClients = 4;

  std::shared_ptr<Tcp> server;
  std::vector<std::shared_ptr<Tcp>> sessions;
  std::vector<std::shared_ptr<Tcp>> clients(kClients);
  uvpp_test::Guarded<std::set<std::string>> echoed;
  Endpoint bound;
  uvpp_test::Cell<int> accepted{0};
  int create_status = 0;
  int bind_status = 1;
  int listen_status = 1;
  uvpp_test::Cell<int> connected{0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Tcp::Create(thread.loop(), &create_status);
    bind_status = server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    listen_status = server->Listen(kBacklog, [&](int status, std::shared_ptr<Tcp> connection) {
      if (status != 0 || !connection) {
        return;
      }
      accepted = accepted.get() + 1;
      sessions.push_back(connection);
      Tcp* session = connection.get();
      session->ReadStart([session](int read_status, std::string_view data) {
        if (read_status == 0 && !data.empty()) {
          session->Write(data);
        }
      });
    });

    for (int i = 0; i < kClients; ++i) {
      const std::string payload = "client-" + std::to_string(i);
      clients[i] = Tcp::Create(thread.loop(), &create_status);
      auto client = clients[i];
      client->Connect(bound, [client, payload, &connected, &echoed](int status) {
        if (status != 0) {
          return;
        }
        connected = connected.get() + 1;
        client->ReadStart([client, &echoed](int read_status, std::string_view data) {
          if (read_status == 0) {
            echoed.with([&](std::set<std::string>& seen) { seen.insert(std::string(data)); });
          }
        });
        client->Write(payload);
      });
    }
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(listen_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.get() == kClients; }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return echoed.with([](const std::set<std::string>& seen) {
             return seen.size() >= static_cast<std::size_t>(kClients);
           });
  }));
  CHECK_EQ(accepted.get(), kClients);

  for (auto& client : clients) {
    client->Close();
  }
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(tcp, connect_to_closed_port_reports_refused) {
  LoopThread thread("uvpp.tcp.refused");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> probe;
  std::shared_ptr<Tcp> client;
  Endpoint dead;
  int create_status = 0;
  int connect_call = 1;
  uvpp_test::Cell<int> connect_status{kPending};

  // Bind an ephemeral port and close the listener, so the port is (almost
  // certainly) not accepting.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    probe = Tcp::Create(thread.loop(), &create_status);
    probe->Bind(Endpoint::LoopbackIpv4(0));
    dead = probe->Local();
    probe->Close();
  }));

  CHECK_EQ(create_status, 0);
  CHECK(dead.port() != 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client = Tcp::Create(thread.loop(), &create_status);
    connect_call = client->Connect(dead, [&](int status) { connect_status = status; });
  }));

  CHECK_EQ(connect_call, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect_status != kPending; }));
  CHECK_EQ(connect_status, UV_ECONNREFUSED);

  client->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(tcp, half_close_is_reported_as_eof) {
  LoopThread thread("uvpp.tcp.eof");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> server;
  std::shared_ptr<Tcp> client;
  std::vector<std::shared_ptr<Tcp>> sessions;
  std::string server_received;
  Endpoint bound;
  int create_status = 0;
  uvpp_test::Cell<int> eof_status{kPending};
  uvpp_test::Cell<int> shutdown_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Tcp::Create(thread.loop(), &create_status);
    server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    server->Listen(kBacklog, [&](int status, std::shared_ptr<Tcp> connection) {
      if (status != 0 || !connection) {
        return;
      }
      sessions.push_back(connection);
      connection->ReadStart([&](int read_status, std::string_view data) {
        if (read_status == 0) {
          server_received.append(data.data(), data.size());
        } else {
          eof_status = read_status;  // UV_EOF after the client half-closed
        }
      });
    });

    client = Tcp::Create(thread.loop(), &create_status);
    client->Connect(bound, [&](int status) {
      if (status != 0) {
        return;
      }
      client->Write("bye");
      client->Shutdown([&](int result) { shutdown_status = result; });
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return eof_status != kPending; }));
  CHECK_EQ(eof_status, UV_EOF);
  CHECK_EQ(server_received, "bye");
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return shutdown_status != kPending; }));
  CHECK_EQ(shutdown_status, 0);

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(tcp, write_after_close_is_rejected) {
  LoopThread thread("uvpp.tcp.write_closed");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> client;
  int create_status = 0;
  int write_status = 0;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client = Tcp::Create(thread.loop(), &create_status);
    client->Close();
    write_status = client->Write("nobody listens");
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(write_status, UV_ECANCELED);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(endpoint, parse_and_format) {
  Endpoint endpoint;

  CHECK_EQ(Endpoint::Parse("127.0.0.1:8080", 0, &endpoint), 0);
  CHECK_EQ(endpoint.port(), 8080);
  CHECK_EQ(endpoint.family(), AF_INET);
  CHECK_EQ(endpoint.ToString(), "127.0.0.1:8080");

  CHECK_EQ(Endpoint::Parse("[::1]:443", 0, &endpoint), 0);
  CHECK_EQ(endpoint.family(), AF_INET6);
  CHECK_EQ(endpoint.port(), 443);
  CHECK_EQ(endpoint.ToString(), "[::1]:443");

  // A missing port falls back to the default.
  CHECK_EQ(Endpoint::Parse("10.0.0.7", 1234, &endpoint), 0);
  CHECK_EQ(endpoint.port(), 1234);

  // ":port" means "any address".
  CHECK_EQ(Endpoint::Parse(":9000", 0, &endpoint), 0);
  CHECK_EQ(endpoint.port(), 9000);
  CHECK_EQ(endpoint.ToString(), "0.0.0.0:9000");

  CHECK(Endpoint::Parse("not-an-ip:80", 0, &endpoint) < 0);
  CHECK(Endpoint::Parse("127.0.0.1:99999", 0, &endpoint) < 0);
  CHECK(Endpoint::Parse("", 0, &endpoint) < 0);

  CHECK(Endpoint::LoopbackIpv4(7000) == Endpoint::LoopbackIpv4(7000));
  CHECK(Endpoint::LoopbackIpv4(7000) != Endpoint::LoopbackIpv4(7001));
  CHECK(Endpoint::AnyIpv4(0) != Endpoint::LoopbackIpv4(0));
}
