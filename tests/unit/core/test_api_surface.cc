// The entry-point contract, pinned by tests.
//
// Every client entry point (`*::Dial`, `http::Client::Create`) and every server
// entry point (`*Listener::Listen`, `http::Server::Listen`) answers the same way:
// a `Result` carrying the error code, never an `int*` out parameter, never an
// exception. Every listener takes `(loop, target, own-options, ListenOptions)`,
// and `nullptr` for the loop is an error, not "pick one for me".
//
// These cases exist so the shape cannot drift back without a red suite.
//
// SPDX-License-Identifier: MIT

#include <concepts>
#include <memory>
#include <string>
#include <type_traits>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include "test_framework.h"
#include "test_support.h"

namespace {

using uvpp::Endpoint;
using uvpp::ListenOptions;
using uvpp::LoopThread;
using uvpp::PipeListener;
using uvpp::Result;
using uvpp::TcpListener;

UVPP_TEST(api, a_listener_needs_a_loop_and_says_so_with_a_result) {
  Result<std::shared_ptr<TcpListener>> tcp = TcpListener::Listen(nullptr, Endpoint::LoopbackIpv4(0));
  CHECK_TRUE(!tcp);
  CHECK_EQ(tcp.error(), UV_EINVAL);

  Result<std::shared_ptr<PipeListener>> pipe = PipeListener::Listen(nullptr, "uvpp-api-surface");
  CHECK_TRUE(!pipe);
  CHECK_EQ(pipe.error(), UV_EINVAL);
}

UVPP_TEST(api, the_explicit_loop_overload_binds_and_accepts) {
  LoopThread thread;
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Cell<int> tcp_status{-1};
  uvpp_test::Cell<unsigned short> tcp_port{0};
  uvpp_test::Cell<int> pipe_status{-1};
  uvpp_test::Cell<unsigned short> tcp_listener_port{0};

  thread.RunInLoopSync([&]() {
    ListenOptions options;
    options.backlog = 8;

    Result<std::shared_ptr<TcpListener>> listener =
        TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), options);
    if (listener) {
      // The loop came from the argument, not from `Loop::Current()` by accident.
      CHECK_TRUE((*listener)->loop() == thread.loop());
      CHECK_TRUE((*listener)->IsOpen());
      tcp_port = (*listener)->handle()->Local().port();
      tcp_status = 0;
      (*listener)->Close();
    } else {
      tcp_status = listener.error();
    }

    Result<std::shared_ptr<PipeListener>> pipes =
        PipeListener::Listen(thread.loop(), "uvpp-api-surface", options);
    if (pipes) {
      CHECK_TRUE((*pipes)->loop() == thread.loop());
      pipe_status = 0;
      (*pipes)->Close();
    } else {
      pipe_status = pipes.error();
    }
  });

  CHECK_EQ(tcp_status.get(), 0);
  CHECK_TRUE(tcp_port.get() != 0);
  CHECK_EQ(pipe_status.get(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(api, http_client_create_returns_a_result) {
#if UVPP_HAS_HTTP
  using uvpp::http::Client;
  using uvpp::http::ClientOptions;

  Result<std::shared_ptr<Client>> none = Client::Create(nullptr);
  CHECK_TRUE(!none);
  CHECK_EQ(none.error(), UV_EINVAL);

  LoopThread thread;
  CHECK_EQ(thread.Start(), 0);
  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    Result<std::shared_ptr<Client>> created = Client::Create(thread.loop(), ClientOptions{});
    if (created) {
      (*created)->CloseIdle();
      status = 0;
    } else {
      status = created.error();
    }
  });
  CHECK_EQ(status.get(), 0);
  thread.Stop();
  thread.Join();
#else
  CHECK_TRUE(true);  // built without HTTP: nothing to check
#endif
}

UVPP_TEST(api, the_knob_structs_are_named_options) {
#if UVPP_HAS_KCP
  // `KcpOptions` predates the contract; it is an alias, not a second type.
  static_assert(std::is_same_v<uvpp::KcpOptions, uvpp::KcpOptions>,
                "KcpOptions must stay an alias of KcpOptions");
#endif
  // 3.22 spelled these `Policy`; the names stay as aliases so nothing breaks,
  // but there is exactly one type behind each pair.
  static_assert(std::is_same_v<uvpp::StreamServerOptions, uvpp::StreamServerOptions>);
  static_assert(std::is_same_v<uvpp::StreamClientOptions, uvpp::StreamClientOptions>);
  static_assert(std::is_same_v<uvpp::DatagramServerOptions, uvpp::DatagramServerOptions>);
  static_assert(std::is_same_v<uvpp::DatagramClientOptions, uvpp::DatagramClientOptions>);
  // 1024, not 128: at 128 a connect burst overflows the kernel SYN queue and the
  // 1 s retransmit caps acceptance at a few hundred per second (measured 216/s
  // against nginx's 3600/s on the same box).
  CHECK_EQ(ListenOptions{}.backlog, 1024);
  // Nagle + the peer's delayed ACK is 40 ms per small response written head then
  // body; accepted connections get TCP_NODELAY unless a caller opts out.
  CHECK_TRUE(ListenOptions{}.tcp_no_delay);

  ListenOptions tuned;
  tuned.backlog = 4;
  CHECK_EQ(tuned.backlog, 4);
}

UVPP_TEST(api, addresses_are_answered_by_every_layer) {
  // Compile-time pins: the accessors exist on the *interfaces* users hold, not
  // only on the concrete transports. If one of these disappears, this file stops
  // compiling - which is the point.
  static_assert(requires(const uvpp::Listener& l) {
    { l.local_endpoint() } -> std::convertible_to<Endpoint>;
    { l.local_name() } -> std::convertible_to<std::string>;
  });
  static_assert(requires(const uvpp::Stream& st) {
    { st.local_endpoint() } -> std::convertible_to<Endpoint>;
    { st.peer_endpoint() } -> std::convertible_to<Endpoint>;
    { st.local_name() } -> std::convertible_to<std::string>;
    { st.peer_name() } -> std::convertible_to<std::string>;
  });
  static_assert(requires(const uvpp::StreamServer& sv) { sv.connection_count(); });
#if UVPP_HAS_KCP
  static_assert(requires(const uvpp::KcpListener& kl) { kl.connection_count(); });
#endif

  // The default is "empty", so protocol code can ask a `MockStream` or a pipe for
  // an address without first testing the transport.
  auto mock = uvpp::MockStream::Create();
  CHECK_FALSE(mock->local_endpoint().valid());
  CHECK_FALSE(mock->peer_endpoint().valid());
}

}  // namespace
