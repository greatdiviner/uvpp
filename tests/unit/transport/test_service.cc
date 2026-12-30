// Tests for the service shell: session tracking, dispatch, and graceful stop.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <utility>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::SessionSet;
using uvpp::StopReport;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

/// A Stream with no kernel behind it: the session bookkeeping is exercised
/// without sockets when only the accounting matters.
class StubStream final : public Stream {
 public:
  Loop* loop() const noexcept override { return nullptr; }
  bool IsOpen() const noexcept override { return open_; }
  std::string LocalName() const override { return "stub"; }
  std::string PeerName() const override { return "stub"; }

  Task<uvpp::Result<std::string>> ReadChunk(CancelToken) override { co_return uvpp::Error(UV_EOF); }
  Task<uvpp::Result<std::size_t>> WriteV(std::span<const std::string_view>, CancelToken) override {
    co_return std::size_t{0};
  }
  Task<uvpp::Result<std::size_t>> WriteShared(std::shared_ptr<const uvpp::ByteBuffer>,
                                              std::string_view, CancelToken) override {
    co_return std::size_t{0};
  }
  Task<uvpp::Result<void>> Shutdown(CancelToken) override { co_return uvpp::Result<void>{}; }
  Task<uvpp::Result<void>> WaitClosed(CancelToken) override { co_return uvpp::Result<void>{}; }
  void Close() noexcept override { open_ = false; }

 private:
  bool open_ = true;
};

/// Reads one line and echoes it back. Returning ends the session, so the wrapper
/// closes the connection - this is what makes a client observe EOF afterwards.
Task<void> AnswerOnce(std::shared_ptr<Stream> stream) {
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    co_return;
  }
  (void)co_await stream->Write(*line);
}

Task<void> EchoUntilEof(std::shared_ptr<Stream> stream, std::atomic<int>* eof_code) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) {
      eof_code->store(line.error());
      co_return;
    }
    auto written = co_await stream->Write(*line);
    if (!written) {
      eof_code->store(written.error());
      co_return;
    }
  }
}

/// A handler that only suspends: it never reads, so it cannot notice the EOF the
/// graceful stop sends. Only the forced-close path can end such a session.
Task<void> SleepForever() {
  for (;;) {
    co_await uvpp::SleepFor(20ms);
  }
}

struct ClientOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> eof{-2};
  std::atomic<int> done{0};
};

/// Connects, sends one line, reads the echo, then reads once more and records the
/// EOF that the server's session wrapper produces.
Task<void> PingOnceClient(Endpoint target, ClientOutcome* out) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    out->status.store(create_error != 0 ? create_error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    out->status.store(connected.error());
    out->done.store(1);
    co_return;
  }
  auto written = co_await stream->Write("hello\n");
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto reply = co_await stream->ReadUntil("\n");
  if (!reply) {
    out->status.store(reply.error());
    out->done.store(1);
    co_return;
  }
  // The handler returned, so the service closed the connection: the next read is
  // an EOF, not a hang.
  auto tail = co_await stream->ReadExactly(1);
  out->eof.store(tail ? 0 : tail.error());
  out->status.store(0);
  out->done.store(1);
}

/// Connects, exchanges one line, then waits for the server to end the session.
Task<void> HoldClient(Endpoint target, std::atomic<int>* ready, std::atomic<int>* eof) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    eof->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    eof->store(connected.error());
    co_return;
  }
  auto written = co_await stream->Write("line\n");
  if (!written) {
    eof->store(written.error());
    co_return;
  }
  auto reply = co_await stream->ReadUntil("\n");
  if (!reply) {
    eof->store(reply.error());
    co_return;
  }
  ready->store(1);
  auto tail = co_await stream->ReadExactly(1);
  eof->store(tail ? 0 : tail.error());
}

/// Connects and does nothing else: used against a handler that ignores EOF.
Task<void> SilentClient(Endpoint target, std::atomic<int>* connected_flag, std::atomic<int>* eof) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    eof->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    eof->store(connected.error());
    co_return;
  }
  connected_flag->store(1);
  auto tail = co_await stream->ReadExactly(1);
  eof->store(tail ? 0 : tail.error());
}

struct StopOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  StopReport report{};
};

Task<void> RunStop(std::shared_ptr<TcpListener> listener, SessionSet* sessions,
                   std::chrono::milliseconds grace, StopOutcome* out) {
  auto result = co_await uvpp::GracefulStop(std::move(listener), *sessions, grace, CancelToken{});
  if (result) {
    out->report = *result;
    out->status.store(0);
  } else {
    out->status.store(result.error());
  }
  out->done.store(1);
}

Task<void> WaitEmptyInto(SessionSet* sessions, CancelToken token, std::atomic<int>* status) {
  auto result = co_await sessions->WaitEmpty(std::move(token));
  status->store(result ? 0 : result.error());
}

std::size_t SessionsOnLoop(LoopThread* thread, SessionSet* sessions) {
  std::size_t size = 0;
  thread->RunInLoopSync([&]() { size = sessions->size(); });
  return size;
}

}  // namespace

UVPP_TEST(service, wait_empty_parks_until_the_last_session_leaves) {
  LoopThread thread("uvpp.service.wait_empty");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  auto first = std::make_shared<StubStream>();
  auto second = std::make_shared<StubStream>();
  std::atomic<int> status{-1};

  // Everything that touches the set runs on the loop thread: SessionSet is not
  // thread safe by design, it is a loop-thread object.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    const bool added = sessions.Add(first) && sessions.Add(second);
    UVPP_GO(thread.loop(), WaitEmptyInto(&sessions, CancelToken{}, &status));
    if (!added || sessions.size() != 2) {
      status.store(-100);
    }
  }));

  std::this_thread::sleep_for(50ms);
  CHECK_EQ(status.load(), -1);  // parked: two sessions are still tracked

  thread.RunInLoopSync([&]() { sessions.Remove(first.get()); });
  std::this_thread::sleep_for(50ms);
  CHECK_EQ(status.load(), -1);  // still parked on the second one

  thread.RunInLoopSync([&]() { sessions.Remove(second.get()); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() == 0; }, 5s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(service, wait_empty_reports_cancellation_and_stop_accepting_refuses_sessions) {
  LoopThread thread("uvpp.service.cancel");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  auto source = std::make_shared<CancelSource>(thread.loop());
  auto session = std::make_shared<StubStream>();
  std::atomic<int> status{-1};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    if (!sessions.Add(session)) {
      status.store(-100);
      return;
    }
    UVPP_GO(thread.loop(), WaitEmptyInto(&sessions, source->Token(), &status));
  }));

  std::this_thread::sleep_for(50ms);
  CHECK_EQ(status.load(), -1);

  source->Cancel();  // thread safe on purpose: cancellation may come from anywhere
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() == static_cast<int>(UV_ECANCELED); }, 5s));

  bool stopping = false;
  bool refused = false;
  std::size_t tracked = 0;
  thread.RunInLoopSync([&]() {
    sessions.StopAccepting();
    stopping = sessions.stopping();
    refused = !sessions.Add(std::make_shared<StubStream>());
    tracked = sessions.size();
  });
  CHECK_TRUE(stopping);
  CHECK_TRUE(refused);
  CHECK_EQ(tracked, std::size_t{1});  // the refused session was not tracked

  CHECK_EQ(sessions.CloseAll(), std::size_t{1});
  CHECK_FALSE(session->IsOpen());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(service, serve_dispatches_sessions_and_releases_them) {
  LoopThread thread("uvpp.service.serve");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream> stream) {
                                         return AnswerOnce(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(bound.valid());

  constexpr int kClients = 3;
  ClientOutcome outcomes[kClients];
  for (int i = 0; i < kClients; ++i) {
    UVPP_GO(thread.loop(), PingOnceClient(bound, &outcomes[i]));
  }
  for (int i = 0; i < kClients; ++i) {
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcomes[i].done.load() == 1; }, 10s));
    CHECK_EQ(outcomes[i].status.load(), 0);
    CHECK_EQ(outcomes[i].eof.load(), static_cast<int>(UV_EOF));
  }
  // The wrapper removed every finished session, so the set drains on its own.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return SessionsOnLoop(&thread, &sessions) == 0; }, 5s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(service, graceful_stop_ends_the_accept_loop_and_waits_for_handlers) {
  LoopThread thread("uvpp.service.graceful");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;
  std::atomic<int> handler_eof{-2};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [&handler_eof](std::shared_ptr<Stream> stream) {
                                         return EchoUntilEof(std::move(stream), &handler_eof);
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  std::atomic<int> ready{0};
  std::atomic<int> client_eof{-2};
  UVPP_GO(thread.loop(), HoldClient(bound, &ready, &client_eof));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ready.load() == 1; }, 10s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return SessionsOnLoop(&thread, &sessions) == 1; }, 5s));

  StopOutcome stop;
  UVPP_GO(thread.loop(), RunStop(listener, &sessions, 2000ms, &stop));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stop.done.load() == 1; }, 10s));
  CHECK_EQ(stop.status.load(), 0);
  CHECK_EQ(stop.report.sessions, std::size_t{1});
  CHECK_EQ(stop.report.forced, std::size_t{0});
  CHECK_TRUE(stop.report.graceful());

  // The half-close reached the peer and the handler saw the EOF: nothing had to be
  // forced, and the handler got to finish on its own terms.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_eof.load() != -2; }, 5s));
  CHECK_EQ(client_eof.load(), static_cast<int>(UV_EOF));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return handler_eof.load() != -2; }, 5s));
  CHECK_EQ(handler_eof.load(), static_cast<int>(UV_EOF));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return SessionsOnLoop(&thread, &sessions) == 0; }, 5s));
  CHECK_FALSE(sessions.Add(std::make_shared<StubStream>()));  // accept stopped for good

  thread.Stop();
  thread.Join();
}

UVPP_TEST(service, graceful_stop_forces_a_handler_that_never_reads) {
  LoopThread thread("uvpp.service.force");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  Endpoint bound;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    bound = listener->handle()->Local();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream>) { return SleepForever(); }));
  }));
  CHECK_TRUE(listener != nullptr);

  std::atomic<int> connected{0};
  std::atomic<int> client_eof{-2};
  UVPP_GO(thread.loop(), SilentClient(bound, &connected, &client_eof));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.load() == 1; }, 10s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return SessionsOnLoop(&thread, &sessions) == 1; }, 5s));

  const auto started = std::chrono::steady_clock::now();
  StopOutcome stop;
  UVPP_GO(thread.loop(), RunStop(listener, &sessions, 50ms, &stop));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stop.done.load() == 1; }, 10s));
  const auto elapsed = std::chrono::steady_clock::now() - started;

  CHECK_EQ(stop.status.load(), 0);
  CHECK_EQ(stop.report.sessions, std::size_t{1});
  CHECK_EQ(stop.report.forced, std::size_t{1});
  CHECK_FALSE(stop.report.graceful());
  // The grace period was honoured (not skipped) and did not turn into a hang.
  CHECK_TRUE(elapsed >= 40ms);
  CHECK_TRUE(elapsed < 3s);

  // Forced close still reaches the peer: the descriptor is really gone.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_eof.load() != -2; }, 5s));
  CHECK_EQ(client_eof.load(), static_cast<int>(UV_EOF));

  // The slot stays occupied on purpose: it counts running handlers, not open
  // sockets. A handler that ignores its closed connection keeps its slot until it
  // returns - C++ cannot cancel a suspended coroutine, and pretending otherwise
  // would make WaitEmpty lie. The socket itself is closed.
  bool socket_closed = false;
  thread.RunInLoopSync([&]() {
    auto snapshot = sessions.Snapshot();
    socket_closed = snapshot.size() == 1 && !snapshot[0]->IsOpen();
  });
  CHECK_TRUE(socket_closed);
  CHECK_EQ(SessionsOnLoop(&thread, &sessions), std::size_t{1});

  thread.Stop();
  thread.Join();
}
