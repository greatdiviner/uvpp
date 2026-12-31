// KCP as a `Stream`: real sockets, real timers, one loop.
//
// The ARQ itself is covered by test_kcp.cc with a deterministic simulated link;
// these cases are about the glue - demultiplexing, the timer that drives
// `Update()`, half-close, cancellation, and backpressure.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <functional>
#include <thread>
#include <cstdio>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::Endpoint;
#if UVPP_HAS_KCP
using uvpp::KcpOptions;
using uvpp::KcpListener;
using uvpp::KcpMode;
#endif  // UVPP_HAS_KCP
using uvpp::JoinHandle;
#if UVPP_HAS_KCP
using uvpp::KcpOptions;
using uvpp::KcpStream;
#endif  // UVPP_HAS_KCP
using uvpp::ListenOptions;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::SocketOptions;
using uvpp::Stream;
using uvpp::Task;

constexpr std::size_t kPayload = 200 * 1024;

/// Deterministic payload: a byte pattern, so a reordering bug shows up as a
/// mismatch rather than as "roughly the right size".
std::string MakePayload(std::size_t size) {
  std::string out(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<char>((i * 31 + 7) & 0xFF);
  }
  return out;
}

/// A config tuned for a loopback test: kcptun's fastest profile, small windows so
/// the test finishes in milliseconds instead of seconds.
KcpOptions TestConfig() {
  KcpOptions config = KcpOptions::Preset(KcpMode::kFast3);
  config.send_window = 256;
  config.recv_window = 256;
  config.mtu = 1200;
  return config;
}

struct Outcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string text;
  std::size_t bytes = 0;
};

/// Server side: read the client's payload, then send it straight back.
Task<void> EchoServer(std::shared_ptr<Stream> conn, Outcome* out) {
  std::string received;
  for (;;) {
    auto chunk = co_await conn->Read();
    if (!chunk) {
      out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
      break;
    }
    received.append(*chunk);
    auto written = co_await conn->Write(*chunk);
    if (!written || *written != chunk->size()) {
      out->status.store(written ? UV_EIO : written.error());
      out->text = std::move(received);
      out->done.store(1);
      co_return;
    }
  }
  out->text = std::move(received);
  out->bytes = out->text.size();
  out->done.store(1);
  // Half-close back: the peer is done sending, and so are we.
  conn->Close();
}

Task<void> ClientTask(Loop* loop, Endpoint server, std::string payload, Outcome* out) {
  auto dialed = KcpStream::Dial(loop, server, TestConfig());
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  auto written = co_await stream->Write(payload);
  if (!written || *written != payload.size()) {
    out->status.store(written ? UV_EIO : written.error());
    out->done.store(1);
    co_return;
  }
  auto closed = co_await stream->Shutdown();
  if (!closed) out->status.store(closed.error());

  std::string echoed;
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
      break;
    }
    echoed.append(*chunk);
  }
  out->text = std::move(echoed);
  out->bytes = out->text.size();
  stream->Close();
  out->done.store(1);
}

Task<void> AcceptOne(KcpListener* listener, Outcome* out) {
  auto accepted = co_await listener->Accept();
  if (!accepted) {
    out->status.store(accepted.error());
    out->done.store(1);
    co_return;
  }
  co_await EchoServer(*accepted, out);
}

/// One parked `Read()`, reporting only its status code.
struct DoubleRead {
  std::atomic<int> first{-1};
  std::atomic<int> second{-1};
  std::atomic<int> done{0};
};

Task<void> ReadOnce(Stream* stream, std::atomic<int>* slot) {
  auto chunk = co_await stream->Read();
  slot->store(chunk ? 0 : chunk.error());
}

/// Park one reader, then ask for a second one: a `Stream` has one reader, so the
/// second call must be told `UV_EBUSY` instead of parking on nothing.
Task<void> TwoReaders(std::shared_ptr<KcpStream> stream, DoubleRead* out) {
  JoinHandle first = uvpp::Spawn(stream->loop(), ReadOnce(stream.get(), &out->first));
  co_await uvpp::SleepFor(30ms);  // the first reader is now on the slot
  auto second = co_await stream->Read();
  out->second.store(second ? 0 : second.error());
  stream->Close();  // releases the parked reader with UV_EOF
  co_await first;
  out->done.store(1);
}

Task<void> DialAndDoubleRead(Loop* loop, Endpoint server, DoubleRead* out) {
  
  auto dialed = KcpStream::Dial(loop, server, TestConfig());
  if (!dialed) {
    out->second.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  co_await TwoReaders(*dialed, out);
}

}  // namespace

UVPP_TEST(kcp_stream, echo_roundtrip_over_real_udp) {
  LoopThread thread("uvpp.kcp_stream.echo");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));
  CHECK_TRUE(listener != nullptr);

  Outcome server;
  Outcome client;
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &server));

  const std::string payload = MakePayload(kPayload);
  UVPP_GO(thread.loop(), ClientTask(thread.loop(), listener->local_endpoint(), payload, &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 30s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(client.text, payload);
  CHECK_EQ(server.text, payload);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_stream, half_close_becomes_eof_on_the_peer) {
  LoopThread thread("uvpp.kcp_stream.halfclose");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  Outcome server;
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &server));

  Outcome client;
  UVPP_GO(thread.loop(), ClientTask(thread.loop(), listener->local_endpoint(), "bye", &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 30s));
  // The server saw the payload and then a clean EOF, not a timeout.
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(server.text, std::string("bye"));
  CHECK_EQ(client.status.load(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_stream, the_listener_keeps_one_session_per_peer) {
  LoopThread thread("uvpp.kcp_stream.demux");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  Outcome first;
  Outcome second;
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &first));
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &second));

  Outcome client_a;
  Outcome client_b;
  UVPP_GO(thread.loop(), ClientTask(thread.loop(), listener->local_endpoint(), "one", &client_a));
  UVPP_GO(thread.loop(), ClientTask(thread.loop(), listener->local_endpoint(), "two", &client_b));

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return client_a.done.load() == 1 && client_b.done.load() == 1 && first.done.load() == 1 &&
           second.done.load() == 1;
  }, 30s));
  CHECK_EQ(client_a.text, std::string("one"));
  CHECK_EQ(client_b.text, std::string("two"));
  // Both conversations were routed back by their own conv, never crossed.
  CHECK_TRUE((first.text == "one" && second.text == "two") ||
             (first.text == "two" && second.text == "one"));

  thread.Stop();
  thread.Join();
}

namespace {

struct ParkedRead {
  std::atomic<int> reading{0};
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
};

/// Dials, then parks in Read() with |source|'s token and reports the verdict.
Task<void> ReadWithToken(Loop* loop, Endpoint server, CancelSource* source, ParkedRead* out) {
  auto dialed = uvpp::KcpStream::Dial(loop, server, TestConfig());
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  out->reading.store(1);
  auto chunk = co_await stream->Read(source->Token());
  out->status.store(chunk ? 0 : chunk.error());
  out->done.store(1);
  stream->Close();
}

}  // namespace

UVPP_TEST(kcp_stream, a_parked_read_is_cancellable) {
  LoopThread thread("uvpp.kcp_stream.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  Outcome server;
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &server));

  CancelSource source(thread.loop());  // Cancel() delivers on this loop
  ParkedRead parked;
  UVPP_GO(thread.loop(), ReadWithToken(thread.loop(), listener->local_endpoint(), &source, &parked));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return parked.reading.load() == 1; }, 10s));
  // Queue the cancel behind the reader: by the time it runs, the reader is parked.
  CHECK_TRUE(thread.RunInLoopSync([&]() { source.Cancel(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return parked.done.load() == 1; }, 10s));
  CHECK_EQ(parked.status.load(), UV_ECANCELED);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_stream, a_second_concurrent_read_is_ebusy) {
  LoopThread thread("uvpp.kcp_stream.ebusy");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  DoubleRead outcome;
  UVPP_GO(thread.loop(), DialAndDoubleRead(thread.loop(), listener->local_endpoint(), &outcome));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 20s));
  CHECK_EQ(outcome.second.load(), UV_EBUSY);
  // The parked reader was released by Close(), not left hanging.
  CHECK_EQ(outcome.first.load(), UV_EOF);

  thread.Stop();
  thread.Join();
}

namespace {

struct SinkOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string text;
};

/// Client that writes |payload| and then calls `Close()` *without* `Shutdown()`
/// and without draining: the ARQ still holds a good part of it, and a close that
/// drops that queue would truncate the stream.
Task<void> WriteThenClose(Loop* loop, Endpoint server, std::string payload, SinkOutcome* out) {
  auto dialed = uvpp::KcpStream::Dial(loop, server, TestConfig());
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  auto written = co_await stream->Write(payload);
  if (!written || *written != payload.size()) {
    out->status.store(written ? UV_EIO : written.error());
    out->done.store(1);
    co_return;
  }
  stream->Close();  // graceful: must flush before the FIN
  out->status.store(stream->IsClosing() ? 1 : 0);  // 1 = it decided to linger
  // Let the linger finish before the loop goes away: a still-lingering session has
  // no one left to tick it, and the test would leak it (and its ikcp buffers).
  co_await stream->WaitClosed();
  out->done.store(1);
}

/// Server side of the same conversation: read to EOF, record what arrived.
Task<void> Sink(uvpp::KcpListener* listener, SinkOutcome* out) {
  auto accepted = co_await listener->Accept();
  if (!accepted) {
    out->status.store(accepted.error());
    out->done.store(1);
    co_return;
  }
  std::string got;
  for (;;) {
    auto chunk = co_await (*accepted)->Read();
    if (!chunk) {
      out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
      break;
    }
    got.append(*chunk);
  }
  out->text = std::move(got);
  out->done.store(1);
  (*accepted)->Close();
}

}  // namespace

// Regression: `Close()` used to FIN and tear the socket down while ikcp still had
// a queue, so a 200 KB write that had only partly reached the peer was cut at
// whatever had been transmitted (observed: 107016 of 204800 bytes). Close() now
// lingers until the queue is acknowledged.
UVPP_TEST(kcp_stream, close_flushes_the_queue_instead_of_truncating) {
  LoopThread thread("uvpp.kcp_stream.linger");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  const std::string payload = MakePayload(kPayload);

  SinkOutcome server;
  UVPP_GO(thread.loop(), Sink(listener.get(), &server));
  SinkOutcome client;
  UVPP_GO(thread.loop(), WriteThenClose(thread.loop(), listener->local_endpoint(), payload, &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 30s));
  CHECK_EQ(client.status.load(), 1);  // the queue was non-empty: it lingered
  CHECK_EQ(server.status.load(), 0);  // and then a clean EOF, not a timeout
  CHECK_EQ(server.text.size(), payload.size());
  CHECK_EQ(server.text, payload);

  thread.Stop();
  thread.Join();
}

namespace {

struct AbortOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
};

/// Writes a window-deep burst and aborts: `Abort()` is the hard close, so it must
/// not linger - `IsOpen()` false and `IsClosing()` false the moment it returns.
Task<void> WriteThenAbort(Loop* loop, Endpoint server, std::string payload, AbortOutcome* out) {
  auto dialed = uvpp::KcpStream::Dial(loop, server, TestConfig());
  if (!dialed) {
    out->status.store(1);
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  (void)co_await stream->Write(payload);
  stream->Abort();
  out->status.store((stream->IsOpen() || stream->IsClosing()) ? 1 : 0);
  co_await stream->WaitClosed();  // already gone: this must not park
  out->done.store(1);
}

}  // namespace

UVPP_TEST(kcp_stream, abort_is_immediate_and_drops_the_queue) {
  LoopThread thread("uvpp.kcp_stream.abort");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
  }));

  const std::string payload = MakePayload(kPayload);
  Outcome server;
  UVPP_GO(thread.loop(), AcceptOne(listener.get(), &server));
  AbortOutcome client;
  UVPP_GO(thread.loop(), WriteThenAbort(thread.loop(), listener->local_endpoint(), payload, &client));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);  // nothing is left open or lingering

  thread.Stop();
  thread.Join();
}

namespace {

/// Accept until the listener is closed, counting the sessions it got and draining
/// each one. Nothing is echoed: the test is about which worker the kernel hands a
/// datagram to, not about the payload.
Task<void> DrainOne(std::shared_ptr<Stream> conn) {
  for (;;) {
    auto chunk = co_await conn->Read();
    if (!chunk) break;
  }
  conn->Close();
}

Task<void> CountSessions(std::shared_ptr<KcpListener> listener, std::atomic<int>* accepted) {
  for (;;) {
    auto conn = co_await listener->Accept();
    if (!conn) co_return;  // listener closed
    accepted->fetch_add(1);
    UVPP_GO(listener->loop(), DrainOne(*conn));
  }
}

}  // namespace

// Two listeners on one port: the second bind must not only *succeed* (which
// `reuse_address` alone already allows on Linux) but actually receive its share.
// Before `UV_UDP_REUSEPORT` was passed through, bind #2 was accepted by the kernel
// and then swallowed every datagram, so one worker served nothing while looking
// healthy.
UVPP_TEST(kcp_stream, two_listeners_share_one_port_and_both_get_sessions) {
  LoopThread thread("uvpp.kcp_stream.reuse_port");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<KcpListener> first;
  std::shared_ptr<KcpListener> second;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    // `KcpListener` takes the bind flags through `SocketOptions` (the same knob
    // `signaling` uses for multi-process KCP), not through `ListenOptions`.
    SocketOptions sock;
    sock.reuse_port = true;
    auto a = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), KcpOptions{}, sock);
    CHECK_TRUE(static_cast<bool>(a));
    if (!a) return;
    first = *a;
    auto b = KcpListener::Listen(thread.loop(), first->local_endpoint(), KcpOptions{}, sock);
    CHECK_TRUE(static_cast<bool>(b));
    if (b) second = *b;
  }));
  CHECK_TRUE(first != nullptr);
  CHECK_TRUE(second != nullptr);
  if (first == nullptr || second == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::atomic<int> on_first{0};
  std::atomic<int> on_second{0};
  UVPP_GO(thread.loop(), CountSessions(first, &on_first));
  UVPP_GO(thread.loop(), CountSessions(second, &on_second));

  constexpr int kClients = 16;  // 2^-15 that every 4-tuple hashes to one listener
  std::vector<std::unique_ptr<Outcome>> clients;
  clients.reserve(kClients);
  for (int i = 0; i < kClients; ++i) {
    clients.push_back(std::make_unique<Outcome>());
    UVPP_GO(thread.loop(), ClientTask(thread.loop(), first->local_endpoint(), "x",
                                      clients.back().get()));
  }

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    for (const auto& client : clients) {
      if (client->done.load() != 1) return false;
    }
    return true;
  }, 30s));
  for (const auto& client : clients) {
    CHECK_EQ(client->done.load(), 1);
    CHECK_TRUE(client->status.load() == 0 || client->status.load() == UV_EOF);
  }

  // Every session landed somewhere, and both listeners were used: the port is
  // shared rather than owned by whichever socket bound last.
  CHECK_EQ(on_first.load() + on_second.load(), kClients);
  CHECK_TRUE(on_first.load() > 0);
  CHECK_TRUE(on_second.load() > 0);

  thread.Stop();
  thread.Join();
}
