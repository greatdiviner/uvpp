// UDP echo: one loop runs both the server socket and the connected client.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;
  using uvpp::Endpoint;
  using uvpp::Udp;

  uvpp::LoopThread thread("uvpp.example.udp");
  int rc = thread.Start();
  if (rc < 0) {
    std::printf("LoopThread::Start failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  std::shared_ptr<Udp> server;
  std::shared_ptr<Udp> client;
  std::string reply;
  int status = 0;

  thread.RunInLoopSync([&]() {
    // ---- 服务端 ----
    server = Udp::Create(thread.loop(), &status);
    if (!server) {
      return;
    }
    status = server->Bind(Endpoint::LoopbackIpv4(0));
    if (status != 0) {
      return;
    }
    const Endpoint bound = server->Local();
    std::printf("udp server on %s\n", bound.ToString().c_str());

    status = server->RecvStart([server](int recv_status, const Endpoint& from,
                                        std::string_view data) {
      if (recv_status != 0) {
        std::printf("recv: %s\n", uvpp::StrError(recv_status).c_str());
        return;
      }
      std::printf("server got %zu bytes from %s\n", data.size(), from.ToString().c_str());
      server->SendTo(from, data);  // echo
    });
    if (status != 0) {
      return;
    }

    // ---- 客户端 ----
    client = Udp::Create(thread.loop(), &status);
    if (!client) {
      return;
    }
    status = client->Connect(bound);  // 绑定对端，之后 Send() 不用带地址
    if (status != 0) {
      return;
    }
    status = client->RecvStart([&](int recv_status, const Endpoint&, std::string_view data) {
      if (recv_status == 0) {
        reply.assign(data.data(), data.size());
        std::printf("client got reply: %s\n", reply.c_str());
      }
    });
    if (status != 0) {
      return;
    }
    status = client->Send("ping over udp");
  });

  if (status < 0) {
    std::printf("setup failed: %s\n", uvpp::StrError(status).c_str());
  }

  std::this_thread::sleep_for(300ms);

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
  return status < 0 ? 1 : 0;
}
