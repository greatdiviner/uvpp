// UDP client + server tests.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Udp;

constexpr int kPending = 1;

}  // namespace

UVPP_TEST(udp, server_echoes_datagram_to_connected_client) {
  LoopThread thread("uvpp.udp.echo");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Udp> server;
  std::shared_ptr<Udp> client;
  uvpp_test::Text received;
  Endpoint bound;
  int create_status = 0;
  int bind_status = 1;
  int recv_status = 1;
  int connect_status = 1;
  uvpp_test::Cell<int> send_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Udp::Create(thread.loop(), &create_status);
    bind_status = server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    recv_status = server->RecvStart([](int status, const Endpoint& from, std::string_view data) {
      (void)status;
      (void)from;
      (void)data;
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(recv_status, 0);
  CHECK(bound.port() != 0);

  // Swap the server callback for a real echo now that the port is known.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server->RecvStart([server](int status, const Endpoint& from, std::string_view data) {
      if (status == 0) {
        server->SendTo(from, data);
      }
    });

    client = Udp::Create(thread.loop(), &create_status);
    connect_status = client->Connect(bound);
    client->RecvStart([&](int status, const Endpoint&, std::string_view data) {
      if (status == 0) {
        received.append(data.data(), data.size());
      }
    });
    send_status = client->Send("ping");
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(connect_status, 0);
  CHECK_EQ(send_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received == "ping"; }));

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(udp, sendto_without_connect_reaches_the_server) {
  LoopThread thread("uvpp.udp.sendto");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Udp> server;
  std::shared_ptr<Udp> client;
  uvpp_test::Text received;
  Endpoint bound;
  Endpoint client_local;
  uvpp_test::Cell<int> peer_port{0};
  int create_status = 0;
  uvpp_test::Cell<int> send_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Udp::Create(thread.loop(), &create_status);
    server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    server->RecvStart([&](int status, const Endpoint& from, std::string_view data) {
      if (status != 0) {
        return;
      }
      peer_port = from.port();
      received.assign(data.data(), data.size());
    });

    client = Udp::Create(thread.loop(), &create_status);
    send_status = client->SendTo(bound, "unconnected");
    client_local = client->Local();  // ephemeral port picked on the first send
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(send_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received == "unconnected"; }));
  CHECK(peer_port.get() != 0);
  CHECK(client_local.port() != 0);

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(udp, empty_datagram_is_delivered) {
  LoopThread thread("uvpp.udp.empty");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Udp> server;
  std::shared_ptr<Udp> client;
  Endpoint bound;
  int create_status = 0;
  uvpp_test::Cell<int> datagrams{0};
  uvpp_test::Cell<std::size_t> last_size{1};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Udp::Create(thread.loop(), &create_status);
    server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    server->RecvStart([&](int status, const Endpoint&, std::string_view data) {
      if (status != 0) {
        return;
      }
      last_size = data.size();
      datagrams = datagrams.get() + 1;  // flag last: it publishes |last_size|
    });

    client = Udp::Create(thread.loop(), &create_status);
    client->SendTo(bound, std::string_view());
  }));

  CHECK_EQ(create_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return datagrams.get() >= 1; }));
  CHECK_EQ(last_size.get(), static_cast<std::size_t>(0));

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(udp, bind_reports_ephemeral_port_and_options_apply) {
  LoopThread thread("uvpp.udp.bind");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Udp> socket;
  Endpoint local;
  int create_status = 0;
  int bind_status = 1;
  int broadcast_status = 1;
  int ttl_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    socket = Udp::Create(thread.loop(), &create_status);
    bind_status = socket->Bind(Endpoint::AnyIpv4(0), UV_UDP_REUSEADDR);
    local = socket->Local();
    broadcast_status = socket->SetBroadcast(true);
    ttl_status = socket->SetTtl(32);
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK(local.port() != 0);
  CHECK_EQ(broadcast_status, 0);
  CHECK_EQ(ttl_status, 0);

  socket->Close();
  thread.Stop();
  thread.Join();
}
