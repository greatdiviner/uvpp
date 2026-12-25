// TCP echo: one loop runs both the server and the client.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;
  using uvpp::Endpoint;
  using uvpp::Tcp;

  uvpp::LoopThread thread("uvpp.example.tcp");
  int rc = thread.Start();
  if (rc < 0) {
    std::printf("LoopThread::Start failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  std::shared_ptr<Tcp> server;
  std::shared_ptr<Tcp> client;
  std::vector<std::shared_ptr<Tcp>> sessions;
  int status = 0;

  thread.RunInLoopSync([&]() {
    // ---- 服务端 ----
    server = Tcp::Create(thread.loop(), &status);
    if (!server) {
      return;
    }
    status = server->Bind(Endpoint::LoopbackIpv4(0));  // 0 = 让内核挑端口
    if (status != 0) {
      return;
    }
    const Endpoint bound = server->Local();
    std::printf("listening on %s\n", bound.ToString().c_str());

    status = server->Listen(64, [&sessions](int accept_status, std::shared_ptr<Tcp> connection) {
      if (accept_status != 0 || !connection) {
        std::printf("accept failed: %s\n", uvpp::StrError(accept_status).c_str());
        return;
      }
      std::printf("accepted %s\n", connection->Remote().ToString().c_str());
      sessions.push_back(connection);
      Tcp* session = connection.get();
      session->ReadStart([session](int read_status, std::string_view data) {
        if (read_status == 0 && !data.empty()) {
          session->Write(data);  // echo
        }
      });
    });
    if (status != 0) {
      return;
    }

    // ---- 客户端 ----
    client = Tcp::Create(thread.loop(), &status);
    if (!client) {
      return;
    }
    status = client->Connect(bound, [&](int connect_status) {
      std::printf("connect: %s\n", uvpp::StrError(connect_status).c_str());
      if (connect_status != 0) {
        return;
      }
      client->ReadStart([](int read_status, std::string_view data) {
        std::printf("client received %zu bytes: %.*s\n", data.size(), static_cast<int>(data.size()),
                    data.data());
      });
      client->Write("hello from the client");
    });
  });

  if (status < 0) {
    std::printf("setup failed: %s\n", uvpp::StrError(status).c_str());
  }

  std::this_thread::sleep_for(300ms);

  client->Close();
  for (auto& session : sessions) {
    session->Close();
  }
  server->Close();

  thread.Stop();
  thread.Join();
  return status < 0 ? 1 : 0;
}
