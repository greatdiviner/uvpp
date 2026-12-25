// Pipe (Unix domain socket / Windows named pipe) tests, plus the handle-level
// escape hatches (uv_fileno, native socket, kernel buffers, write queue).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Pipe;
using uvpp::Tcp;
using uvpp::Timer;
using uvpp::Udp;

constexpr int kBacklog = 64;
constexpr int kPending = 1;

/// A name nothing else in the test run uses.
std::string UniquePipeName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
#if defined(_WIN32)
  const std::string base =
      std::string("uvpp-test-") + tag + "-" + std::to_string(::_getpid()) + "-" + std::to_string(seq);
#else
  const std::string base = std::string("/tmp/uvpp-test-") + tag + "-" + std::to_string(::getpid()) +
                           "-" + std::to_string(seq) + ".sock";
#endif
  return Pipe::Name(base);
}

void RemovePipeName(const std::string& name) {
#if !defined(_WIN32)
  std::remove(name.c_str());  // POSIX sockets leave the path behind on purpose
#else
  (void)name;
#endif
}

}  // namespace

UVPP_TEST(pipe, server_echoes_back_to_client) {
  LoopThread thread("uvpp.pipe.echo");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("echo");

  std::shared_ptr<Pipe> server;
  std::shared_ptr<Pipe> client;
  std::vector<std::shared_ptr<Pipe>> sessions;
  uvpp_test::Text received;
  std::string local_name;
  int create_status = 0;
  int bind_status = 1;
  int listen_status = 1;
  int connect_call = 1;
  uvpp_test::Cell<int> connect_status{kPending};
  uvpp_test::Cell<int> write_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Pipe::Create(thread.loop(), &create_status);
    bind_status = server->Bind(name);
    local_name = server->LocalName();
    listen_status = server->Listen(kBacklog, [&sessions](int status,
                                                         std::shared_ptr<Pipe> connection) {
      if (status != 0 || !connection) {
        return;
      }
      sessions.push_back(connection);
      Pipe* session = connection.get();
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
  CHECK(!local_name.empty());

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client = Pipe::Create(thread.loop(), &create_status);
    connect_call = client->Connect(name, [&](int status) {
      connect_status = status;
      if (status != 0) {
        return;
      }
      client->ReadStart([&](int read_status, std::string_view data) {
        if (read_status == 0) {
          received.append(data.data(), data.size());
        }
      });
      write_status = client->Write("hello pipe");
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(connect_call, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect_status != kPending; }));
  CHECK_EQ(connect_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status != kPending; }));
  CHECK_EQ(write_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received == "hello pipe"; }));

  // The client knows where it connected to.
  CHECK_EQ(client->PeerName().empty(), false);

  client->Close();
  server->Close();
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

UVPP_TEST(pipe, connect_without_a_server_reports_enoent) {
  LoopThread thread("uvpp.pipe.enoent");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("missing");
  std::shared_ptr<Pipe> client;
  int connect_call = 1;
  uvpp_test::Cell<int> connect_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client = Pipe::Create(thread.loop());
    connect_call = client->Connect(name, [&](int status) { connect_status = status; });
  }));

  CHECK_EQ(connect_call, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect_status != kPending; }));
  CHECK_EQ(connect_status, UV_ENOENT);

  client->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(pipe, binding_the_same_name_twice_fails) {
  LoopThread thread("uvpp.pipe.bind2");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("dup");
  std::shared_ptr<Pipe> first;
  std::shared_ptr<Pipe> second;
  int first_status = 1;
  int second_status = 0;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    first = Pipe::Create(thread.loop());
    first_status = first->Bind(name);
    second = Pipe::Create(thread.loop());
    // EADDRINUSE on POSIX, EACCES on Windows (the pipe exists and is taken).
    second_status = second->Bind(name);
  }));

  CHECK_EQ(first_status, 0);
  CHECK(second_status < 0);

  second->Close();
  first->Close();
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

UVPP_TEST(pipe, adopt_wraps_an_existing_descriptor) {
  LoopThread thread("uvpp.pipe.adopt");
  CHECK_EQ(thread.Start(), 0);

  uv_file fds[2] = {-1, -1};
  CHECK_EQ(uv_pipe(fds, UV_NONBLOCK_PIPE, UV_NONBLOCK_PIPE), 0);

  std::shared_ptr<Pipe> pipe;
  uvpp_test::Text received;
  int adopt_status = 1;
  int write_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    pipe = Pipe::Adopt(thread.loop(), fds[0], &adopt_status);
    if (!pipe) {
      return;
    }
    // The handle owns fds[0] from now on.
    write_status = pipe->ReadStart([&](int status, std::string_view data) {
      if (status == 0) {
        received.append(data.data(), data.size());
      }
    });
  }));

  CHECK_EQ(adopt_status, 0);
  CHECK_EQ(write_status, 0);

#if defined(_WIN32)
  const int written = ::_write(fds[1], "adopted", 7);
#else
  const ssize_t written = ::write(fds[1], "adopted", 7);
#endif
  CHECK_EQ(written, 7);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received == "adopted"; }));

  pipe->Close();
#if defined(_WIN32)
  ::_close(fds[1]);
#else
  ::close(fds[1]);
#endif
  thread.Stop();
  thread.Join();
}

UVPP_TEST(handle, fileno_and_native_socket) {
  LoopThread thread("uvpp.handle.fileno");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> tcp;
  std::shared_ptr<Timer> timer;
  int fileno_status = 1;
  int socket_status = 1;
  int timer_fileno = 0;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    tcp = Tcp::Create(thread.loop());
    tcp->Bind(Endpoint::LoopbackIpv4(0));

    uv_os_fd_t fd = static_cast<uv_os_fd_t>(0);
    fileno_status = tcp->Fileno(&fd);

    uv_os_sock_t socket = static_cast<uv_os_sock_t>(-1);
    socket_status = tcp->NativeSocket(&socket);
    CHECK(socket != static_cast<uv_os_sock_t>(-1));

    timer = thread.loop()->MakeTimer();
    uv_os_fd_t timer_fd = static_cast<uv_os_fd_t>(0);
    timer_fileno = timer->Fileno(&timer_fd);
  }));

  CHECK_EQ(fileno_status, 0);
  CHECK_EQ(socket_status, 0);
  // uv_timer has no descriptor. libuv reports UV_EINVAL on Windows and UV_EBADF
  // elsewhere, so only "it failed" is portable.
  CHECK(timer_fileno < 0);

  tcp->Close();
  timer->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(tcp, kernel_buffers_and_write_queue) {
  LoopThread thread("uvpp.tcp.buffers");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> tcp;
  int send_status = 1;
  int recv_status = 1;
  std::size_t queue = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    tcp = Tcp::Create(thread.loop());
    tcp->Bind(Endpoint::LoopbackIpv4(0));
    send_status = tcp->SetKernelSendBufferSize(64 * 1024);
    recv_status = tcp->SetKernelRecvBufferSize(64 * 1024);
    queue = tcp->WriteQueueSize();
  }));

  CHECK_EQ(send_status, 0);
  CHECK_EQ(recv_status, 0);
  CHECK_EQ(queue, 0u);

  tcp->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(udp, kernel_buffers_and_send_queue) {
  LoopThread thread("uvpp.udp.buffers");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Udp> udp;
  int send_status = 1;
  int recv_status = 1;
  std::size_t queue_size = 1;
  std::size_t queue_count = 1;
  int socket_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    udp = Udp::Create(thread.loop());
    udp->Bind(Endpoint::LoopbackIpv4(0));
    send_status = udp->SetKernelSendBufferSize(128 * 1024);
    recv_status = udp->SetKernelRecvBufferSize(256 * 1024);
    queue_size = udp->SendQueueSize();
    queue_count = udp->SendQueueCount();

    uv_os_sock_t socket = static_cast<uv_os_sock_t>(-1);
    socket_status = udp->NativeSocket(&socket);
  }));

  CHECK_EQ(send_status, 0);
  CHECK_EQ(recv_status, 0);
  CHECK_EQ(queue_size, 0u);
  CHECK_EQ(queue_count, 0u);
  CHECK_EQ(socket_status, 0);

  udp->Close();
  thread.Stop();
  thread.Join();
}
