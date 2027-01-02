// Tests for the HTTP/1.1 message layer: head framing, body framing, serialization
// and reuse - all driven by byte-exact input through MockStream, plus one real
// socket round trip that proves the layer composes with a transport.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::http::Connection;
using uvpp::http::Headers;
using uvpp::http::IsHopByHopHeader;
using uvpp::http::PercentDecode;
using uvpp::http::Limits;
using uvpp::http::Method;
using uvpp::http::Request;
using uvpp::http::Response;

struct Outcome {
  std::atomic<int> done{0};
  int error = 0;
  std::string text;
  std::string extra;
  std::size_t count = 0;
  int status = 0;
  bool flag = false;
  bool keep_alive = false;
};

std::shared_ptr<Connection> Make(std::shared_ptr<MockStream> stream, Limits limits = {}) {
  return Connection::Create(std::static_pointer_cast<Stream>(std::move(stream)), limits);
}

Task<void> ParseRequest(Connection* connection, Outcome* out) {
  auto request = co_await connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  const std::string* host = request->headers.Get("host");
  out->text = request->method_text;
  out->extra = request->target;
  out->count = request->headers.size();
  out->status = request->minor_version;
  out->flag = host != nullptr;
  out->keep_alive = connection->keep_alive();
  out->done.store(1);
}

Task<void> ReadRequestBody(Connection* connection, Outcome* out) {
  auto request = co_await connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  auto body = co_await connection->ReadBody();
  out->error = body ? 0 : body.error();
  out->done.store(1);
}

Task<void> ReadResponseThenBody(Connection* connection, Outcome* out) {
  auto response = co_await connection->ReadResponse();
  if (!response) {
    out->error = response.error();
    out->done.store(1);
    co_return;
  }
  out->status = response->status;
  auto body = co_await connection->ReadBody();
  if (!body) {
    out->error = body.error();
    out->done.store(1);
    co_return;
  }
  out->text = *body;
  out->keep_alive = connection->keep_alive();
  out->done.store(1);
}

Task<void> ReadWholeBody(Connection* connection, Outcome* out) {
  auto body = co_await connection->ReadBody();
  if (!body) {
    out->error = body.error();
    out->done.store(1);
    co_return;
  }
  out->text = *body;
  out->keep_alive = connection->keep_alive();
  out->flag = connection->body_pending();
  out->done.store(1);
}

Task<void> WriteHeadOnly(Connection* connection, Response response, Outcome* out) {
  auto wrote = co_await connection->WriteResponseHead(response);
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  out->done.store(1);
}

Task<void> WriteStreamedResponse(Connection* connection, Outcome* out) {
  Response response;
  response.status = 200;
  auto head = co_await connection->WriteResponseHead(response);
  if (!head) {
    out->error = head.error();
    out->done.store(1);
    co_return;
  }
  auto body = co_await connection->WriteBody("hi");
  if (!body) {
    out->error = body.error();
    out->done.store(1);
    co_return;
  }
  auto end = co_await connection->EndBody();
  if (!end) {
    out->error = end.error();
    out->done.store(1);
    co_return;
  }
  out->done.store(1);
}

Task<void> WriteOverlongBody(Connection* connection, Outcome* out) {
  Response response;
  response.status = 200;
  response.headers.Set("Content-Length", "3");
  auto head = co_await connection->WriteResponseHead(response);
  if (!head) {
    out->error = head.error();
    out->done.store(1);
    co_return;
  }
  auto body = co_await connection->WriteBody("toolong");
  out->error = body ? 0 : body.error();
  if (body) {
    auto end = co_await connection->EndBody();
    out->text = end ? std::string("ok") : std::string("end-failed");
  }
  out->done.store(1);
}

Task<void> WriteShortBody(Connection* connection, Outcome* out) {
  Response response;
  response.status = 200;
  response.headers.Set("Content-Length", "5");
  auto head = co_await connection->WriteResponseHead(response);
  if (!head) {
    out->error = head.error();
    out->done.store(1);
    co_return;
  }
  auto body = co_await connection->WriteBody("abc");
  if (!body) {
    out->error = body.error();
    out->done.store(1);
    co_return;
  }
  auto end = co_await connection->EndBody();
  out->error = end ? 0 : end.error();
  out->done.store(1);
}

Task<void> WriteWholeRequest(Connection* connection, Outcome* out) {
  Request request;
  request.SetMethod(Method::kPost);
  request.target = "/echo";
  auto wrote = co_await connection->WriteRequest(request, "payload");
  out->error = wrote ? 0 : wrote.error();
  out->done.store(1);
}

Task<void> ParseResponseHead(Connection* connection, Outcome* out) {
  auto response = co_await connection->ReadResponse();
  if (!response) {
    out->error = response.error();
    out->done.store(1);
    co_return;
  }
  out->status = response->status;
  out->flag = connection->body_pending();
  out->keep_alive = connection->keep_alive();
  out->done.store(1);
}

Task<void> ReadTwoResponses(Connection* connection, Outcome* out) {
  auto first = co_await connection->ReadResponse();
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  out->status = first->status;
  auto second = co_await connection->ReadResponse();
  out->error = second ? 0 : second.error();
  out->keep_alive = connection->keep_alive();
  out->done.store(1);
}

Task<void> DrawTwoRequests(Connection* connection, Outcome* out) {
  // The first body is deliberately never read: the layer has to drain it before
  // the second head can be trusted.
  auto first = co_await connection->ReadRequest();
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  auto second = co_await connection->ReadRequest();
  if (!second) {
    out->error = second.error();
    out->done.store(1);
    co_return;
  }
  out->text = second->target;
  out->keep_alive = connection->keep_alive();
  out->done.store(1);
}

Task<void> TakeLeftover(Connection* connection, Outcome* out) {
  auto request = co_await connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  out->text = connection->TakeBuffered();
  out->done.store(1);
}

Task<void> SendThenShutdown(MockStream* stream, std::string bytes, Outcome* out) {
  auto wrote = co_await stream->Write(bytes);
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto closed = co_await stream->Shutdown();
  out->error = closed ? 0 : closed.error();
  out->done.store(1);
}

Task<void> ServeEcho(std::shared_ptr<Stream> stream) {
  auto connection = Connection::Create(std::move(stream));
  if (connection == nullptr) co_return;
  for (;;) {
    auto request = co_await connection->ReadRequest();
    if (!request) break;
    auto body = co_await connection->ReadBody();
    if (!body) break;

    Response response;
    response.status = 200;
    response.headers.Set("Content-Type", "text/plain");
    auto wrote = co_await connection->WriteResponse(response, *body);
    if (!wrote) break;
    if (!connection->keep_alive()) break;
  }
  connection->stream()->Close();
}

Task<void> TwoRoundTrips(unsigned short port, Outcome* out) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    out->error = error != 0 ? error : UV_EINVAL;
    out->done.store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    out->error = connected.error();
    out->done.store(1);
    co_return;
  }

  auto connection = Connection::Create(stream);
  for (int i = 0; i < 2; ++i) {
    const std::string body = i == 0 ? std::string("first") : std::string(4000, 'z');
    Request request;
    request.SetMethod(Method::kPost);
    request.target = "/echo";
    auto wrote = co_await connection->WriteRequest(request, body);
    if (!wrote) {
      out->error = wrote.error();
      out->done.store(1);
      co_return;
    }
    auto response = co_await connection->ReadResponse();
    if (!response) {
      out->error = response.error();
      out->done.store(1);
      co_return;
    }
    if (response->status != 200) {
      out->error = UV_EPROTO;
      out->done.store(1);
      co_return;
    }
    auto echoed = co_await connection->ReadBody();
    if (!echoed) {
      out->error = echoed.error();
      out->done.store(1);
      co_return;
    }
    if (*echoed != body) {
      out->error = UV_EIO;
      out->done.store(1);
      co_return;
    }
    out->text += *echoed;
  }
  out->done.store(1);
}

// --- head parsing --------------------------------------------------------------------

UVPP_TEST(http, parses_a_get_head_with_headers_and_keep_alive) {
  LoopThread thread("uvpp.http.get");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "GET /path?x=1 HTTP/1.1\r\n"
      "Host: example.com\r\n"
      "X-Trace: abc\r\n"
      "Accept: */*\r\n"
      "\r\n");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("GET"));
  CHECK_EQ(out.extra, std::string("/path?x=1"));
  CHECK_EQ(out.count, std::size_t{3});
  CHECK_EQ(out.status, 1);
  CHECK_TRUE(out.flag);
  CHECK_TRUE(out.keep_alive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, http_1_0_needs_the_keep_alive_token) {
  LoopThread thread("uvpp.http.one-zero");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("GET / HTTP/1.0\r\n\r\n");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 0);
  CHECK_FALSE(out.keep_alive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, connection_close_disables_reuse) {
  LoopThread thread("uvpp.http.close");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("GET / HTTP/1.1\r\nConnection: keep-alive, close\r\n\r\n");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_FALSE(out.keep_alive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, a_clean_close_between_requests_is_eof) {
  LoopThread thread("uvpp.http.eof");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Close();  // nothing was ever sent
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EOF));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, header_budget_and_count_are_enforced) {
  LoopThread thread("uvpp.http.limits");
  CHECK_EQ(thread.Start(), 0);

  Limits tight;
  tight.max_head_bytes = 96;
  auto long_head = MockStream::Create(thread.loop());
  long_head->Feed("GET / HTTP/1.1\r\nX-Pad: " + std::string(200, 'p') + "\r\n\r\n");
  auto too_big = Make(long_head, tight);
  CHECK_TRUE(too_big != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(too_big.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EMSGSIZE));

  Limits narrow;
  narrow.max_headers = 2;
  auto many = MockStream::Create(thread.loop());
  many->Feed("GET / HTTP/1.1\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n");
  auto too_many = Make(many, narrow);
  CHECK_TRUE(too_many != nullptr);

  Outcome second;
  UVPP_GO(thread.loop(), ParseRequest(too_many.get(), &second));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.load() == 1; }, 5s));
  CHECK_EQ(second.error, static_cast<int>(UV_EMSGSIZE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, oversized_start_line_is_uri_too_long_not_header_too_large) {
  LoopThread thread("uvpp.http.414");
  CHECK_EQ(thread.Start(), 0);

  Limits tight;
  tight.max_head_bytes = 96;
  auto stream = MockStream::Create(thread.loop());
  stream->Feed("GET /" + std::string(200, 'a') + " HTTP/1.1\r\nHost: x\r\n\r\n");
  auto connection = Make(stream, tight);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_ENAMETOOLONG));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, a_chunk_larger_than_the_limit_is_emsgsize) {
  LoopThread thread("uvpp.http.chunk-cap");
  CHECK_EQ(thread.Start(), 0);

  Limits tight;
  tight.max_chunk_bytes = 8;
  auto stream = MockStream::Create(thread.loop());
  stream->Feed("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n10\r\n");
  auto connection = Make(stream, tight);

  Outcome out;
  UVPP_GO(thread.loop(), ReadRequestBody(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EMSGSIZE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, percent_decoding_is_strict_and_single_pass) {
  auto dots = PercentDecode("%2e%2e");
  CHECK_TRUE(dots.has_value());
  CHECK_EQ(*dots, std::string(".."));
  auto once = PercentDecode("%252e%252e");
  CHECK_TRUE(once.has_value());
  CHECK_EQ(*once, std::string("%2e%2e"));  // never decoded twice
  CHECK_FALSE(PercentDecode("%zz").has_value());
  CHECK_FALSE(PercentDecode("%00").has_value());
  CHECK_FALSE(PercentDecode("abc%2").has_value());
}

UVPP_TEST(http, hop_by_hop_and_list_header_joining) {
  CHECK_TRUE(IsHopByHopHeader("Transfer-Encoding"));
  CHECK_TRUE(IsHopByHopHeader("connection"));
  CHECK_FALSE(IsHopByHopHeader("Content-Length"));
  Headers connection;
  connection.Set("Connection", "keep-alive, x-foo");
  CHECK_TRUE(IsHopByHopHeader(connection, "X-Foo"));
  CHECK_FALSE(IsHopByHopHeader(connection, "X-Bar"));

  Headers list;
  list.Add("X-List", "one");
  list.Add("X-List", "two");
  list.Add("Set-Cookie", "a=1");
  list.Add("Set-Cookie", "b=2");
  CHECK_EQ(list.GetJoined("X-List"), std::string("one, two"));
  CHECK_EQ(list.GetAll("Set-Cookie").size(), std::size_t{2});
}

UVPP_TEST(http, malformed_heads_are_rejected) {
  LoopThread thread("uvpp.http.malformed");
  CHECK_EQ(thread.Start(), 0);

  const char* cases[] = {
      "GET / SP/1.1\r\n\r\n",                     // wrong protocol
      "GET / HTTP/1.1\r\nNoColonHere\r\n\r\n",    // header without a colon
      "GET / HTTP/1.1\r\nA: 1\r\n  folded\r\n\r\n",  // obs-fold
      "GET / HTTP/1.1\r\nBad Name: 1\r\n\r\n",    // space in a field name
  };
  for (const char* raw : cases) {
    auto stream = MockStream::Create(thread.loop());
    stream->Feed(raw);
    auto connection = Make(stream);
    Outcome out;
    UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
    CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  }

  thread.Stop();
  thread.Join();
}

// --- body framing --------------------------------------------------------------------

UVPP_TEST(http, content_length_body_is_read_in_full) {
  LoopThread thread("uvpp.http.length");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("POST /up HTTP/1.1\r\nContent-Length: 11\r\n\r\nhello world");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);

  Outcome body;
  UVPP_GO(thread.loop(), ReadWholeBody(connection.get(), &body));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return body.done.load() == 1; }, 5s));
  CHECK_EQ(body.error, 0);
  CHECK_EQ(body.text, std::string("hello world"));
  CHECK_FALSE(body.flag);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, chunked_body_is_reassembled_and_terminated) {
  LoopThread thread("uvpp.http.chunked");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "POST /up HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n"
      "7\r\n, world\r\n"
      "0\r\n\r\n");
  auto connection = Make(stream);

  Outcome head;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &head));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return head.done.load() == 1; }, 5s));
  CHECK_EQ(head.error, 0);

  Outcome body;
  UVPP_GO(thread.loop(), ReadWholeBody(connection.get(), &body));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return body.done.load() == 1; }, 5s));
  CHECK_EQ(body.error, 0);
  CHECK_EQ(body.text, std::string("hello, world"));
  CHECK_TRUE(body.keep_alive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, chunk_extensions_and_trailers_are_tolerated) {
  LoopThread thread("uvpp.http.trailers");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "POST /up HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
      "5;name=value\r\nhello\r\n"
      "0\r\nX-Checksum: 1234\r\n\r\n");
  auto connection = Make(stream);

  Outcome head;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &head));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return head.done.load() == 1; }, 5s));
  CHECK_EQ(head.error, 0);

  Outcome body;
  UVPP_GO(thread.loop(), ReadWholeBody(connection.get(), &body));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return body.done.load() == 1; }, 5s));
  CHECK_EQ(body.error, 0);
  CHECK_EQ(body.text, std::string("hello"));
  const std::string* trailer = connection->trailers().Get("X-Checksum");
  CHECK_TRUE(trailer != nullptr);
  CHECK_EQ(trailer != nullptr ? *trailer : std::string(), std::string("1234"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, content_length_plus_transfer_encoding_is_rejected) {
  LoopThread thread("uvpp.http.precedence");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "POST /up HTTP/1.1\r\nContent-Length: 999\r\nTransfer-Encoding: chunked\r\n\r\n"
      "3\r\nabc\r\n0\r\n\r\n");
  auto connection = Make(stream);

  Outcome head;
  UVPP_GO(thread.loop(), ParseRequest(connection.get(), &head));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return head.done.load() == 1; }, 5s));
  CHECK_EQ(head.error, static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, a_response_without_framing_is_close_delimited) {
  LoopThread thread("uvpp.http.delimited");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  // The peer sends a head with no framing and then finishes writing: the body ends
  // at EOF and the connection is spent.
  Outcome sent;
  UVPP_GO(thread.loop(),
          SendThenShutdown(wire.client.get(), "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nabc",
                           &sent));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return sent.done.load() == 1; }, 5s));
  CHECK_EQ(sent.error, 0);

  auto connection = Connection::Create(std::static_pointer_cast<Stream>(wire.server));
  Outcome out;
  UVPP_GO(thread.loop(), ReadResponseThenBody(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("abc"));
  CHECK_FALSE(out.keep_alive);

  thread.Stop();
  thread.Join();
}

Task<void> ReadTwoResponses(Connection* connection, bool first_has_body, Outcome* out) {
  auto first = co_await connection->ReadResponse(first_has_body);
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  out->status = first->status;
  out->keep_alive = connection->keep_alive();
  auto first_body = co_await connection->ReadBody();
  if (!first_body) {
    out->error = first_body.error();
    out->done.store(1);
    co_return;
  }
  out->text = *first_body;

  auto second = co_await connection->ReadResponse();
  if (!second) {
    out->error = second.error();
    out->done.store(1);
    co_return;
  }
  auto second_body = co_await connection->ReadBody();
  if (!second_body) {
    out->error = second_body.error();
    out->done.store(1);
    co_return;
  }
  out->extra = *second_body;
  out->done.store(1);
}

UVPP_TEST(http, a_204_response_has_no_body_and_keeps_the_connection) {
  LoopThread thread("uvpp.http.no-content");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "HTTP/1.1 204 No Content\r\n\r\n"
      "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ReadTwoResponses(connection.get(), true, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 204);
  CHECK_EQ(out.text, std::string());
  CHECK_EQ(out.extra, std::string("hi"));
  CHECK_TRUE(out.keep_alive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, a_head_response_is_read_without_waiting_for_a_body) {
  LoopThread thread("uvpp.http.head");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  // A HEAD reply announces a length but sends no body; the next head follows
  // immediately. Reading it as a body would consume the second response.
  stream->Feed(
      "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n"
      "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ReadTwoResponses(connection.get(), false, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string());
  CHECK_EQ(out.extra, std::string("ok"));

  thread.Stop();
  thread.Join();
}

// --- serialization -------------------------------------------------------------------

UVPP_TEST(http, response_head_is_serialized_with_length) {
  LoopThread thread("uvpp.http.serialize");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = Make(stream);

  Response response;
  response.status = 201;
  response.reason = "Made It";
  response.headers.Set("Content-Length", "2");
  response.headers.Set("X-One", "1");

  Outcome out;
  UVPP_GO(thread.loop(), WriteHeadOnly(connection.get(), response, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(stream->written(),
           std::string("HTTP/1.1 201 Made It\r\nContent-Length: 2\r\nX-One: 1\r\n\r\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, a_streamed_response_defaults_to_chunked) {
  LoopThread thread("uvpp.http.streamed");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), WriteStreamedResponse(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(stream->written(),
           std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n0\r\n\r\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, http_1_0_streaming_falls_back_to_close) {
  LoopThread thread("uvpp.http.one-zero-stream");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = Make(stream);

  Response response;
  response.status = 200;
  response.minor_version = 0;

  Outcome out;
  UVPP_GO(thread.loop(), WriteHeadOnly(connection.get(), response, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(stream->written(), std::string("HTTP/1.0 200 OK\r\nConnection: close\r\n\r\n"));
  CHECK_FALSE(connection->keep_alive());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, content_length_is_enforced_on_write) {
  LoopThread thread("uvpp.http.write-check");
  CHECK_EQ(thread.Start(), 0);

  auto over = MockStream::Create(thread.loop());
  auto over_connection = Make(over);
  Outcome too_much;
  UVPP_GO(thread.loop(), WriteOverlongBody(over_connection.get(), &too_much));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return too_much.done.load() == 1; }, 5s));
  CHECK_EQ(too_much.error, static_cast<int>(UV_EINVAL));

  auto under = MockStream::Create(thread.loop());
  auto under_connection = Make(under);
  Outcome too_little;
  UVPP_GO(thread.loop(), WriteShortBody(under_connection.get(), &too_little));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return too_little.done.load() == 1; }, 5s));
  CHECK_EQ(too_little.error, static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, write_request_sets_content_length) {
  LoopThread thread("uvpp.http.request-write");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), WriteWholeRequest(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(stream->written(),
           std::string("POST /echo HTTP/1.1\r\nContent-Length: 7\r\n\r\npayload"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, header_injection_is_refused) {
  LoopThread thread("uvpp.http.injection");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = Make(stream);

  Response response;
  response.status = 200;
  response.headers.Set("X-Evil", "value\r\nX-Injected: yes");

  Outcome out;
  UVPP_GO(thread.loop(), WriteHeadOnly(connection.get(), response, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EINVAL));
  CHECK_EQ(stream->written(), std::string());

  thread.Stop();
  thread.Join();
}

// --- reuse ---------------------------------------------------------------------------

UVPP_TEST(http, keep_alive_answers_no_while_a_body_is_pending) {
  LoopThread thread("uvpp.http.pending_body");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nabcd");
  auto connection = Make(stream);

  Outcome head;
  UVPP_GO(thread.loop(), ParseResponseHead(connection.get(), &head));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return head.done.load() == 1; }, 5s));
  CHECK_EQ(head.error, 0);
  CHECK_TRUE(head.flag);          // the body is still on the wire
  CHECK_FALSE(head.keep_alive);   // so no second message may start

  Outcome body;
  UVPP_GO(thread.loop(), ReadWholeBody(connection.get(), &body));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return body.done.load() == 1; }, 5s));
  CHECK_EQ(body.error, 0);
  CHECK_EQ(body.text, std::string("abcd"));
  CHECK_TRUE(body.keep_alive);    // consumed: reusable again

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, an_unread_body_over_the_drain_bound_refuses_the_next_head) {
  LoopThread thread("uvpp.http.drain_bound");
  CHECK_EQ(thread.Start(), 0);

  std::string wire = "HTTP/1.1 200 OK\r\nContent-Length: 200000\r\n\r\n";
  wire.append(100000, 'x');
  auto stream = MockStream::Create(thread.loop());
  stream->Feed(wire);
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), ReadTwoResponses(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));  // never a head from a desynced stream
  CHECK_FALSE(out.keep_alive);                        // and the connection is spent

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, an_unread_body_is_drained_before_the_next_head) {
  LoopThread thread("uvpp.http.drain");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "POST /one HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde"
      "GET /two HTTP/1.1\r\n\r\n");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), DrawTwoRequests(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("/two"));
  CHECK_FALSE(out.keep_alive);  // a drained body costs the connection

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, take_buffered_hands_extra_bytes_to_the_next_protocol) {
  LoopThread thread("uvpp.http.leftover");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("GET /ws HTTP/1.1\r\nUpgrade: websocket\r\n\r\nEARLYBYTES");
  auto connection = Make(stream);

  Outcome out;
  UVPP_GO(thread.loop(), TakeLeftover(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("EARLYBYTES"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(http, keep_alive_serves_two_requests_over_a_real_socket) {
  LoopThread thread("uvpp.http.tcp");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) return;
    listener = *created;
    port = listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream> stream) -> Task<void> {
                                         return ServeEcho(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), TwoRoundTrips(port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("first") + std::string(4000, 'z'));

  thread.Stop();
  thread.Join();
}

// --- Finish: the last response must reach the socket before the stream goes away ----------

Task<void> ServeOneLastReplyAndDrop(std::shared_ptr<Stream> stream, Outcome* out) {
  auto connection = Connection::Create(std::move(stream));
  if (connection == nullptr) {
    out->error = UV_EINVAL;
    out->done.store(1);
    co_return;
  }
  auto request = co_await connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  Response response;
  response.status = 200;
  response.headers.Set("Content-Type", "application/json");
  // A short body: far below `TcpStream::kEagerFlushBytes`, so it lands in the cork
  // buffer and only `Finish` can push it out.
  auto wrote = co_await connection->WriteResponse(response, std::string("{\"status\":\"draining\"}\n"));
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto finished = co_await connection->Finish();
  out->flag = static_cast<bool>(finished);
  if (!finished) out->error = finished.error();
  // Deliberately no Close(): the reference dies with this coroutine, exactly like a
  // hand-written admin loop that answers its last request and returns.
  out->done.store(1);
}

Task<void> AcceptOneAndServe(std::shared_ptr<TcpListener> listener, Outcome* served) {
  auto accepted = co_await listener->Accept();
  if (!accepted) {
    served->error = accepted.error();
    served->done.store(1);
    co_return;
  }
  co_await ServeOneLastReplyAndDrop(*accepted, served);
}

Task<void> ReadUntilEof(unsigned short port, Outcome* out) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    out->error = error != 0 ? error : UV_EINVAL;
    out->done.store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());
  auto connected = co_await uvpp::ConnectTo(socket.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    out->error = connected.error();
    out->done.store(1);
    co_return;
  }
  auto wrote = co_await stream->Write(
      "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      // EOF is the expected end of a `Connection: close` exchange.
      if (chunk.error() == UV_EOF) break;
      out->error = chunk.error();
      break;
    }
    if (chunk->empty()) break;
    out->text += *chunk;
  }
  out->done.store(1);
}

UVPP_TEST(http, finish_flushes_the_last_response_before_the_stream_is_dropped) {
  LoopThread thread("uvpp.http.finish");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
  auto served = std::make_shared<Outcome>();
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) return;
    listener = *created;
    port = listener->handle()->Local().port();
    // Deliberately hand-rolled accept (not `uvpp::Serve`): `Serve` closes the stream
    // when its coroutine returns, and `TcpStream::Close` flushes the cork buffer as a
    // best-effort try_write. `apps/uvppd`'s admin loop does neither - it just lets the
    // reference die with the coroutine - and that is the path this test has to mirror.
    UVPP_GO(thread.loop(), AcceptOneAndServe(listener, served.get()));
  }));
  CHECK_TRUE(listener != nullptr);

  Outcome client;
  UVPP_GO(thread.loop(), ReadUntilEof(port, &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return served->done.load() == 1; }, 10s));
  CHECK_EQ(served->error, 0);
  CHECK_TRUE(served->flag);  // Finish() itself succeeded
  CHECK_EQ(client.error, 0);
  // Before `Connection::Finish`, the corked reply died with the stream and this was empty.
  CHECK(client.text.find("{\"status\":\"draining\"}") != std::string::npos);

  thread.Stop();
  thread.Join();
}

}  // namespace
