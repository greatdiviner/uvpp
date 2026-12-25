// Pipe echo: one loop runs both the server and the client over a Unix domain
// socket (POSIX) or a named pipe (Windows).
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

namespace {

std::string DemoName() {
#if defined(_WIN32)
  return uvpp::Pipe::Name("uvpp-pipe-echo");
#else
  // A real path: libuv does not unlink it, so main() removes it at the end.
  return uvpp::Pipe::Name("/tmp/uvpp-pipe-echo.sock");
#endif
}

}  // namespace

int main() {
  using namespace std::chrono_literals;
  using uvpp::Pipe;

  uvpp::LoopThread thread("uvpp.example.pipe");
  int rc = thread.Start();
  if (rc < 0) {
    std::printf("LoopThread::Start failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  const std::string name = DemoName();
  std::shared_ptr<Pipe> server;
  std::shared_ptr<Pipe> client;
  std::vector<std::shared_ptr<Pipe>> sessions;
  int status = 0;

  thread.RunInLoopSync([&]() {
    // ---- server ----
    server = Pipe::Create(thread.loop(), &status);
    if (!server) {
      return;
    }
    status = server->Bind(name);
    if (status != 0) {
      std::printf("bind(%s) failed: %s (stale socket left behind?)\n", name.c_str(),
                  uvpp::StrError(status).c_str());
      return;
    }
    std::printf("listening on %s\n", server->LocalName().c_str());

    status = server->Listen(64, [&sessions](int accept_status, std::shared_ptr<Pipe> connection) {
      if (accept_status != 0 || !connection) {
        std::printf("accept failed: %s\n", uvpp::StrError(accept_status).c_str());
        return;
      }
      std::printf("accepted %s\n", connection->PeerName().c_str());
      sessions.push_back(connection);
      Pipe* session = connection.get();
      session->ReadStart([session](int read_status, std::string_view data) {
        if (read_status == 0 && !data.empty()) {
          session->Write(data);  // echo
        }
      });
    });
    if (status != 0) {
      return;
    }

    // ---- client ----
    client = Pipe::Create(thread.loop(), &status);
    if (!client) {
      return;
    }
    status = client->Connect(name, [&](int connect_status) {
      std::printf("connect: %s\n", uvpp::StrError(connect_status).c_str());
      if (connect_status != 0) {
        return;
      }
      client->ReadStart([](int read_status, std::string_view data) {
        if (read_status != 0) {
          std::printf("client read: %s\n", uvpp::StrError(read_status).c_str());
          return;
        }
        std::printf("client received %zu bytes: %.*s\n", data.size(), static_cast<int>(data.size()),
                    data.data());
      });
      client->Write("hello over a pipe");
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

#if !defined(_WIN32)
  std::remove(name.c_str());
#endif
  return status < 0 ? 1 : 0;
}
