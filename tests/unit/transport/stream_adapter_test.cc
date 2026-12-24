// v3.68: unified Stream adapters for WebSocket and p2p::Mux.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/mock_stream.h>
#include <uvpp/p2p_mux.h>
#include <uvpp/uvpp.h>

#include "../../test_framework.h"
#include "../../test_support.h"

#if defined(UVPP_HAS_TRANSPORT_ADAPTERS) && UVPP_HAS_TRANSPORT_ADAPTERS

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Stream;
using uvpp::Task;
using uvpp::transport::P2pStreamAdapter;
namespace p2p = uvpp::p2p;
using uvpp::CancelSource;
namespace ws = uvpp::ws;
#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP
using uvpp::transport::WsStreamAdapter;
#endif

struct Outcome {
  std::atomic<int> done{0};
  int status = -1;
  std::string data;
};

void Finish(Outcome* out, int status, std::string data = {}) {
  out->status = status;
  out->data = std::move(data);
  out->done.store(1, std::memory_order_release);
}

Task<void> WriteParts(std::shared_ptr<Stream> stream, std::vector<std::string> parts,
                      Outcome* out) {
  std::vector<std::string_view> views;
  views.reserve(parts.size());
  for (const auto& part : parts) views.emplace_back(part);
  auto written = co_await stream->WriteV(views);
  if (!written) {
    Finish(out, written.error());
    co_return;
  }
  Finish(out, 0, std::to_string(*written));
}

Task<void> ReadExactlyBytes(std::shared_ptr<Stream> stream, std::size_t bytes, Outcome* out) {
  auto data = co_await stream->ReadExactly(bytes);
  if (!data) {
    Finish(out, data.error());
    co_return;
  }
  Finish(out, 0, *data);
}

Task<void> ReadOnce(std::shared_ptr<Stream> stream, Outcome* out) {
  auto data = co_await stream->Read();
  if (!data) {
    Finish(out, data.error());
    co_return;
  }
  Finish(out, 0, *data);
}

Task<void> ShutdownStream(std::shared_ptr<Stream> stream, Outcome* out) {
  auto closed = co_await stream->Shutdown();
  Finish(out, closed ? 0 : closed.error());
}

Task<void> WaitStreamClosed(std::shared_ptr<Stream> stream, Outcome* out) {
  auto closed = co_await stream->WaitClosed();
  Finish(out, closed ? 0 : closed.error());
}

bool WaitDone(const Outcome& out) {
  return uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s);
}

struct ReadOutcome {
  std::atomic<int> done{0};
  int status = -1;
};

Task<void> ReadCancellable(std::shared_ptr<Stream> stream, CancelToken token, ReadOutcome* out) {
  auto data = co_await stream->Read(token);
  out->status = data ? 0 : data.error();
  out->done.store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(transport_adapters, p2p_mux_stream_contract) {
  LoopThread thread("uvpp.adapter.p2p");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<p2p::Mux> mux_a;
  std::shared_ptr<p2p::Mux> mux_b;
  std::shared_ptr<P2pStreamAdapter> a;
  std::shared_ptr<P2pStreamAdapter> b;
  std::deque<std::vector<std::byte>> to_b;
  std::deque<std::vector<std::byte>> to_a;

  thread.RunInLoopSync([&]() {
    p2p::MuxOptions oa;
    oa.role = p2p::Role::kClient;
    p2p::MuxOptions ob;
    ob.role = p2p::Role::kServer;
    mux_a = std::make_shared<p2p::Mux>(oa);
    mux_b = std::make_shared<p2p::Mux>(ob);
    auto opened = mux_a->Open();
    CHECK_TRUE(opened.has_value());
    while (mux_a->HasOutbound()) {
      auto datagram = mux_a->NextOutbound();
      CHECK_TRUE(mux_b->OnDatagram(datagram).has_value());
    }
    auto accepted = mux_b->Accept();
    CHECK_TRUE(accepted.has_value());
    CHECK_EQ(*opened, 1u);
    CHECK_EQ(*accepted, 1u);
    auto send_a = [&](std::span<const std::byte> datagram) -> uvpp::Result<void> {
      to_b.emplace_back(datagram.begin(), datagram.end());
      return uvpp::Result<void>{};
    };
    auto send_b = [&](std::span<const std::byte> datagram) -> uvpp::Result<void> {
      to_a.emplace_back(datagram.begin(), datagram.end());
      return uvpp::Result<void>{};
    };
    auto ca = P2pStreamAdapter::Create(mux_a, *opened, thread.loop(), send_a);
    auto cb = P2pStreamAdapter::Create(mux_b, *accepted, thread.loop(), send_b);
    CHECK_TRUE(ca.has_value());
    CHECK_TRUE(cb.has_value());
    if (ca) a = *ca;
    if (cb) b = *cb;
  });
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);
  CHECK_TRUE(a->IsOpen());
  CHECK_TRUE(b->IsOpen());

  auto drain = [&]() {
    thread.RunInLoopSync([&]() {
      while (!to_b.empty()) {
        auto datagram = std::move(to_b.front());
        to_b.pop_front();
        CHECK_TRUE(b->OnDatagram(datagram).has_value());
      }
      while (!to_a.empty()) {
        auto datagram = std::move(to_a.front());
        to_a.pop_front();
        CHECK_TRUE(a->OnDatagram(datagram).has_value());
      }
    });
  };

  // WriteV on one end, ReadExactly on the other, through the datagram pump.
  Outcome write_out;
  UVPP_GO(thread.loop(), WriteParts(a, {"hello", " "}, &write_out));
  CHECK_TRUE(WaitDone(write_out));
  CHECK_EQ(write_out.status, 0);
  CHECK_EQ(write_out.data, "6");
  drain();

  Outcome read_out;
  UVPP_GO(thread.loop(), ReadExactlyBytes(b, 6, &read_out));
  CHECK_TRUE(WaitDone(read_out));
  CHECK_EQ(read_out.status, 0);
  CHECK_EQ(read_out.data, "hello ");
  drain();

  // Half close becomes EOF on the reading side.
  Outcome shutdown_a;
  UVPP_GO(thread.loop(), ShutdownStream(a, &shutdown_a));
  CHECK_TRUE(WaitDone(shutdown_a));
  CHECK_EQ(shutdown_a.status, 0);
  drain();

  Outcome eof_b;
  UVPP_GO(thread.loop(), ReadOnce(b, &eof_b));
  CHECK_TRUE(WaitDone(eof_b));
  CHECK_EQ(eof_b.status, UV_EOF);

  Outcome shutdown_b;
  UVPP_GO(thread.loop(), ShutdownStream(b, &shutdown_b));
  CHECK_TRUE(WaitDone(shutdown_b));
  CHECK_EQ(shutdown_b.status, 0);
  drain();

  Outcome closed_a;
  UVPP_GO(thread.loop(), WaitStreamClosed(a, &closed_a));
  CHECK_TRUE(WaitDone(closed_a));
  CHECK_EQ(closed_a.status, 0);
  CHECK_TRUE(!a->IsOpen());
  CHECK_TRUE(!b->IsOpen());

  // Cancellation wakes a blocked Read.
  p2p::MuxOptions oc;
  oc.role = p2p::Role::kClient;
  p2p::MuxOptions od;
  od.role = p2p::Role::kServer;
  auto mux_c = std::make_shared<p2p::Mux>(oc);
  auto mux_d = std::make_shared<p2p::Mux>(od);
  auto opened = mux_c->Open();
  while (mux_c->HasOutbound()) (void)mux_d->OnDatagram(mux_c->NextOutbound());
  auto accepted = mux_d->Accept();
  std::shared_ptr<P2pStreamAdapter> c;
  std::shared_ptr<P2pStreamAdapter> d;
  thread.RunInLoopSync([&]() {
    auto noop = [](std::span<const std::byte>) -> uvpp::Result<void> { return {}; };
    auto cc = P2pStreamAdapter::Create(mux_c, *opened, thread.loop(), noop);
    auto dd = P2pStreamAdapter::Create(mux_d, *accepted, thread.loop(), noop);
    if (cc) c = *cc;
    if (dd) d = *dd;
  });
  CHECK_TRUE(c != nullptr);
  CHECK_TRUE(d != nullptr);
  ReadOutcome cancel;
  std::shared_ptr<CancelSource> source;
  CancelToken read_token;
  thread.RunInLoopSync([&]() {
    source = std::make_shared<CancelSource>(thread.loop());
    read_token = source->Token();
  });
  UVPP_GO(thread.loop(), ReadCancellable(c, read_token, &cancel));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return true; }, 10ms));
  thread.RunInLoopSync([&]() { source->Cancel(UV_ECANCELED); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return cancel.done.load() == 1; }, 5s));
  CHECK_EQ(cancel.status, UV_ECANCELED);
  thread.RunInLoopSync([&]() {
    c->Close();
    d->Close();
    source.reset();
    read_token = CancelToken{};
  });
}

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP
UVPP_TEST(transport_adapters, websocket_stream_contract) {
  LoopThread thread("uvpp.adapter.ws");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<WsStreamAdapter> a;
  std::shared_ptr<WsStreamAdapter> b;
  thread.RunInLoopSync([&]() {
    auto wire = MockStream::CreatePair(thread.loop());
    int err = 0;
    auto client_conn = ws::Connection::Create(wire.client, true, ws::Options{}, "", &err);
    CHECK_EQ(err, 0);
    auto server_conn = ws::Connection::Create(wire.server, false, ws::Options{}, "", &err);
    CHECK_EQ(err, 0);
    a = WsStreamAdapter::Create(client_conn);
    b = WsStreamAdapter::Create(server_conn);
  });
  CHECK_TRUE(a != nullptr);
  CHECK_TRUE(b != nullptr);
  CHECK_TRUE(a->loop() == thread.loop());
  CHECK_TRUE(a->IsOpen());
  CHECK_TRUE(b->IsOpen());

  // Multiple parts collapse into one binary frame.
  Outcome write_out;
  UVPP_GO(thread.loop(), WriteParts(a, {"hel", "lo"}, &write_out));
  CHECK_TRUE(WaitDone(write_out));
  CHECK_EQ(write_out.status, 0);
  CHECK_EQ(write_out.data, "5");

  Outcome read_out;
  UVPP_GO(thread.loop(), ReadExactlyBytes(b, 5, &read_out));
  CHECK_TRUE(WaitDone(read_out));
  CHECK_EQ(read_out.status, 0);
  CHECK_EQ(read_out.data, "hello");

  // Close handshake: Shutdown on A sends kClose, B sees EOF.
  Outcome shutdown_a;
  UVPP_GO(thread.loop(), ShutdownStream(a, &shutdown_a));
  CHECK_TRUE(WaitDone(shutdown_a));
  CHECK_EQ(shutdown_a.status, 0);
  CHECK_TRUE(!a->IsOpen());

  Outcome eof_b;
  UVPP_GO(thread.loop(), ReadOnce(b, &eof_b));
  CHECK_TRUE(WaitDone(eof_b));
  CHECK_EQ(eof_b.status, UV_EOF);
  CHECK_TRUE(!b->IsOpen());

  Outcome closed_a;
  UVPP_GO(thread.loop(), WaitStreamClosed(a, &closed_a));
  CHECK_TRUE(WaitDone(closed_a));
  CHECK_EQ(closed_a.status, 0);

  // Writing after close fails cleanly, no crash.
  Outcome write_closed;
  UVPP_GO(thread.loop(), WriteParts(a, {"x"}, &write_closed));
  CHECK_TRUE(WaitDone(write_closed));
  CHECK_EQ(write_closed.status, UV_EPIPE);
  thread.RunInLoopSync([&]() {
    a->Close();
    b->Close();
  });
}
#endif  // UVPP_HAS_HTTP

#endif  // UVPP_HAS_TRANSPORT_ADAPTERS
