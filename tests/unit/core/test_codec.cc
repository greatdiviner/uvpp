// Tests for the message layer: MockStream (the in-memory transport) and the codecs
// built on top of any Stream.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::ByteBufferPool;
using uvpp::Codec;
using uvpp::Endpoint;
using uvpp::LengthPrefixedCodec;
using uvpp::LengthPrefixedOptions;
using uvpp::LineCodec;
using uvpp::LineCodecOptions;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

struct TextOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string text;
  std::size_t bytes = 0;
};

/// Server side of the pair test: one line in, one line out.
struct LineServerOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string line;
};

Task<void> EchoOneLine(MockStream* server, LineServerOutcome* out) {
  auto line = co_await server->ReadUntil("\n");
  if (!line) {
    out->status.store(line.error());
    out->done.store(1);
    co_return;
  }
  out->line = *line;
  auto written = co_await server->Write("pong\n");
  out->status.store(written ? 0 : written.error());
  out->done.store(1);
}

Task<void> PingPongClient(MockStream* client, TextOutcome* out) {
  auto written = co_await client->Write("ping\n");
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto line = co_await client->ReadUntil("\n");
  if (line) out->text = *line;
  out->status.store(line ? 0 : line.error());
  out->done.store(1);
}

/// The scripted-failure probe: one failing read, one real read, one failing write,
/// then a write that has to succeed because the failures are one shot.
struct FailureOutcome {
  std::atomic<int> done{0};
  int first_read = 0;
  std::string second_read;
  int write = 0;
  int retry = 0;
};

Task<void> RunFailureScript(MockStream* stream, FailureOutcome* out) {
  auto first = co_await stream->Read();
  out->first_read = first ? 0 : first.error();
  auto second = co_await stream->Read();
  if (second) out->second_read = *second;
  auto write = co_await stream->Write("x");
  out->write = write ? 0 : write.error();
  auto retry = co_await stream->Write("x");
  out->retry = retry ? 0 : retry.error();
  out->done.store(1);
}

Task<void> ParkedRead(MockStream* stream, TextOutcome* out) {
  auto chunk = co_await stream->Read();
  out->status.store(chunk ? 0 : chunk.error());
  out->done.store(1);
}

// --- coroutines used by more than one test ---------------------------------------
//
// They are named free functions, never immediate-invoked coroutine lambdas: a
// lambda invoked as a temporary is destroyed before its own frame starts.

Task<void> ReadChunks(Stream* stream, std::size_t want, TextOutcome* out) {
  std::string seen;
  while (seen.size() < want) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      out->status.store(chunk.error());
      out->done.store(1);
      co_return;
    }
    seen.append(*chunk);
  }
  out->text = std::move(seen);
  out->status.store(0);
  out->done.store(1);
}

Task<void> ReadUntilEof(Stream* stream, TextOutcome* out) {
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      out->status.store(chunk.error());
      out->done.store(1);
      co_return;
    }
    out->text.append(*chunk);
  }
}

Task<void> WriteThenShutdownStream(Stream* stream, std::string payload, TextOutcome* out) {
  auto written = co_await stream->Write(payload);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  out->bytes = *written;
  auto shut = co_await stream->Shutdown();
  out->status.store(shut ? 0 : shut.error());
  out->done.store(1);
}

Task<void> TryWrite(Stream* stream, std::string payload, TextOutcome* out) {
  auto written = co_await stream->Write(payload);
  out->status.store(written ? 0 : written.error());
  out->done.store(1);
}

Task<void> ReadOne(Codec* codec, TextOutcome* out) {
  auto message = co_await codec->ReadMessage();
  if (!message) {
    out->status.store(message.error());
    out->done.store(1);
    co_return;
  }
  out->text = *message;
  out->bytes = message->size();
  out->status.store(0);
  out->done.store(1);
}

/// Reads |count| messages, joining them with |separator|.
Task<void> ReadMessages(Codec* codec, int count, std::string separator, TextOutcome* out) {
  for (int i = 0; i < count; ++i) {
    auto message = co_await codec->ReadMessage();
    if (!message) {
      out->status.store(message.error());
      out->done.store(1);
      co_return;
    }
    if (i > 0) out->text.append(separator);
    out->text.append(*message);
  }
  out->status.store(0);
  out->done.store(1);
}

/// Reads messages until a clean close at a boundary, joining them with |separator|.
Task<void> ReadAllUntilEof(Codec* codec, std::string separator, TextOutcome* out) {
  for (;;) {
    auto message = co_await codec->ReadMessage();
    if (!message) {
      out->status.store(message.error());
      out->done.store(1);
      co_return;
    }
    if (!out->text.empty()) out->text.append(separator);
    out->text.append(*message);
  }
}

struct ScriptMessages {
  std::vector<std::string> messages;
  bool shutdown = true;
};

Task<void> WriteScript(Codec* codec, ScriptMessages script, TextOutcome* out) {
  for (const std::string& message : script.messages) {
    auto written = co_await codec->WriteMessage(message);
    if (!written) {
      out->status.store(written.error());
      out->done.store(1);
      co_return;
    }
    out->bytes += *written;
  }
  if (script.shutdown) {
    auto shut = co_await codec->stream().Shutdown();
    out->status.store(shut ? 0 : shut.error());
  } else {
    out->status.store(0);
  }
  out->done.store(1);
}

Task<void> WriteSharedPayload(Stream* stream, std::string payload, TextOutcome* out) {
  auto buffer = ByteBufferPool::Default()->Acquire(payload.size());
  buffer->Append(payload);
  auto written = co_await stream->WriteShared(buffer);
  out->status.store(written ? 0 : written.error());
  out->bytes = written ? *written : 0;
  out->done.store(1);
}

// --- MockStream ------------------------------------------------------------------

UVPP_TEST(codec, mock_stream_delivers_what_was_fed_in_chunks) {
  LoopThread thread("uvpp.codec.feed");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("abcdefg");
  stream->SetReadChunk(3);
  CHECK_EQ(stream->ReadableSize(), std::size_t{7});

  TextOutcome out;
  UVPP_GO(thread.loop(), ReadChunks(stream.get(), 7, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.status.load(), 0);
  CHECK_EQ(out.text, std::string("abcdefg"));
  CHECK_EQ(stream->ReadableSize(), std::size_t{0});

  // A read on an empty stream parks, and Feed wakes it.
  TextOutcome late;
  UVPP_GO(thread.loop(), ReadChunks(stream.get(), 2, &late));
  // RunInLoopSync is queued behind the reader task, so by the time it runs the
  // reader is parked - no sleeping, no polling.
  CHECK_TRUE(thread.RunInLoopSync([&]() { stream->Feed("hi"); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return late.done.load() == 1; }, 5s));
  CHECK_EQ(late.text, std::string("hi"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, mock_stream_pair_is_a_two_way_wire) {
  LoopThread thread("uvpp.codec.pair");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());

  LineServerOutcome server;
  UVPP_GO(thread.loop(), EchoOneLine(wire.server.get(), &server));

  TextOutcome client;
  UVPP_GO(thread.loop(), PingPongClient(wire.client.get(), &client));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.done.load() == 1 && client.done.load() == 1; }, 5s));
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(server.line, std::string("ping\n"));
  CHECK_EQ(client.text, std::string("pong\n"));
  CHECK_EQ(wire.client->written(), std::string("ping\n"));
  CHECK_EQ(wire.server->written(), std::string("pong\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, mock_stream_shutdown_is_the_peer_eof) {
  LoopThread thread("uvpp.codec.shutdown");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());

  TextOutcome reader;
  UVPP_GO(thread.loop(), ReadUntilEof(wire.server.get(), &reader));

  TextOutcome writer;
  UVPP_GO(thread.loop(), WriteThenShutdownStream(wire.client.get(), "tail", &writer));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return writer.done.load() == 1; }, 5s));
  CHECK_EQ(writer.status.load(), 0);
  CHECK_EQ(writer.bytes, std::size_t{4});

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader.done.load() == 1; }, 5s));
  CHECK_EQ(reader.text, std::string("tail"));   // buffered bytes first
  CHECK_EQ(reader.status.load(), static_cast<int>(UV_EOF));

  // Writing after our own half close fails with EPIPE, like a real stream.
  TextOutcome after;
  UVPP_GO(thread.loop(), TryWrite(wire.client.get(), "more", &after));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return after.done.load() == 1; }, 5s));
  CHECK_EQ(after.status.load(), static_cast<int>(UV_EPIPE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, mock_stream_scripted_failures_are_one_shot) {
  LoopThread thread("uvpp.codec.failures");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("data");
  stream->FailNextRead(UV_EAGAIN);
  stream->FailNextWrite(UV_ENOSPC);

  FailureOutcome out;
  UVPP_GO(thread.loop(), RunFailureScript(stream.get(), &out));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.first_read, static_cast<int>(UV_EAGAIN));  // the scripted failure came first
  CHECK_EQ(out.second_read, std::string("data"));         // then the real bytes
  CHECK_EQ(out.write, static_cast<int>(UV_ENOSPC));
  CHECK_EQ(out.retry, 0);                                 // one shot: the retry works
  CHECK_EQ(stream->written(), std::string("x"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, mock_stream_close_fails_a_pending_read_with_eof) {
  LoopThread thread("uvpp.codec.close");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  TextOutcome out;
  UVPP_GO(thread.loop(), ParkedRead(stream.get(), &out));

  // Close on the loop thread, the way any other stream is closed.
  CHECK_TRUE(thread.RunInLoopSync([&]() { stream->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.status.load(), static_cast<int>(UV_EOF));
  CHECK_FALSE(stream->IsOpen());

  thread.Stop();
  thread.Join();
}

// --- varint -----------------------------------------------------------------------

UVPP_TEST(codec, varint_round_trips_and_rejects_truncation) {
  const std::uint64_t values[] = {0,          1,          127,           128,       300,
                                  16383,      16384,      0xffffffffull, 0xffffffffffull,
                                  ~std::uint64_t{0}};
  for (const std::uint64_t value : values) {
    std::string encoded;
    uvpp::codec::AppendVarint(encoded, value);
    CHECK_EQ(encoded.size(), uvpp::codec::VarintSize(value));

    std::size_t consumed = 0;
    auto decoded = uvpp::codec::DecodeVarint(encoded, &consumed);
    CHECK_TRUE(static_cast<bool>(decoded));
    CHECK_EQ(*decoded, value);
    CHECK_EQ(consumed, encoded.size());
  }

  CHECK_FALSE(uvpp::codec::DecodeVarint(std::string_view("\x80", 1)));          // truncated
  CHECK_FALSE(uvpp::codec::DecodeVarint(std::string_view("\x80\x80", 2)));      // still truncated
  CHECK_FALSE(uvpp::codec::DecodeVarint(std::string(11, '\x80')));              // not a u64

  std::size_t consumed = 0;
  auto one = uvpp::codec::DecodeVarint(std::string_view("\x2a\xff", 2), &consumed);
  CHECK_TRUE(static_cast<bool>(one));
  CHECK_EQ(*one, std::uint64_t{42});
  CHECK_EQ(consumed, std::size_t{1});  // the trailing byte belongs to the next field
}

// --- LengthPrefixedCodec -----------------------------------------------------------

UVPP_TEST(codec, length_prefixed_u32_frames_round_trip) {
  LoopThread thread("uvpp.codec.lp32");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  auto client = LengthPrefixedCodec::Create(wire.client);
  auto server = LengthPrefixedCodec::Create(wire.server);
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteScript(client.get(), {{"one", "two", "three"}, true}, &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);
  CHECK_EQ(written.bytes, std::size_t{3 + 3 + 5});  // payload bytes, framing excluded

  // Wire format: 4 byte big endian length, then the payload.
  const std::string bytes = wire.client->written();
  CHECK_EQ(bytes.size(), std::size_t{3 * 4 + 3 + 3 + 5});
  CHECK_EQ(bytes.substr(0, 7), std::string("\x00\x00\x00\x03one", 7));

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadAllUntilEof(server.get(), "|", &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.text, std::string("one|two|three"));
  CHECK_EQ(read.status.load(), static_cast<int>(UV_EOF));  // clean close at a boundary

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, length_prefixed_varint_and_little_endian) {
  LoopThread thread("uvpp.codec.lpvarint");
  CHECK_EQ(thread.Start(), 0);

  {
    auto wire = MockStream::CreatePair(thread.loop());
    LengthPrefixedOptions options;
    options.prefix = uvpp::FramePrefix::kVarint;
    auto client = LengthPrefixedCodec::Create(wire.client, options);
    auto server = LengthPrefixedCodec::Create(wire.server, options);
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);

    TextOutcome written;
    UVPP_GO(thread.loop(), WriteScript(client.get(), {{std::string(200, 'v')}, false}, &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
    CHECK_EQ(written.status.load(), 0);
    // 200 = 0xC8 0x01 in LEB128: two framing bytes for a 200 byte message.
    CHECK_EQ(wire.client->written().substr(0, 2), std::string("\xC8\x01", 2));

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.status.load(), 0);
    CHECK_EQ(read.bytes, std::size_t{200});
  }

  {
    auto wire = MockStream::CreatePair(thread.loop());
    LengthPrefixedOptions options;
    options.prefix = uvpp::FramePrefix::kU16;
    options.big_endian = false;
    auto client = LengthPrefixedCodec::Create(wire.client, options);
    auto server = LengthPrefixedCodec::Create(wire.server, options);
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);

    TextOutcome written;
    UVPP_GO(thread.loop(), WriteScript(client.get(), {{"abcdefgh"}, false}, &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
    CHECK_EQ(wire.client->written().substr(0, 2), std::string("\x08\x00", 2));  // LE 8

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.text, std::string("abcdefgh"));
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, length_prefixed_refuses_an_oversized_frame) {
  LoopThread thread("uvpp.codec.lpoversize");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  // A u32 length of 0xFFFFFFFF is not a message, it is a desynchronised stream.
  stream->Feed(std::string("\xff\xff\xff\xff", 4));

  LengthPrefixedOptions options;
  options.max_message = 1024;
  auto codec = LengthPrefixedCodec::Create(stream, options);
  CHECK_TRUE(codec != nullptr);

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(codec.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.status.load(), static_cast<int>(UV_EMSGSIZE));

  // The write side refuses to produce such a frame in the first place.
  TextOutcome write;
  UVPP_GO(thread.loop(), WriteScript(codec.get(), {{std::string(2048, 'x')}, false}, &write));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write.done.load() == 1; }, 5s));
  CHECK_EQ(write.status.load(), static_cast<int>(UV_EMSGSIZE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(codec, a_prefixless_codec_reads_until_the_peer_closes) {
  LoopThread thread("uvpp.codec.noprefix");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  LengthPrefixedOptions options;
  options.prefix = uvpp::FramePrefix::kNone;
  auto reader = LengthPrefixedCodec::Create(wire.server, options);
  auto writer = LengthPrefixedCodec::Create(wire.client, options);
  CHECK_TRUE(reader != nullptr);
  CHECK_TRUE(writer != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteScript(writer.get(), {{"body part 1, ", "body part 2"}, true}, &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(reader.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.status.load(), 0);
  CHECK_EQ(read.text, std::string("body part 1, body part 2"));

  thread.Stop();
  thread.Join();
}

// --- LineCodec ---------------------------------------------------------------------

UVPP_TEST(codec, line_codec_strips_the_delimiter_and_enforces_the_limit) {
  LoopThread thread("uvpp.codec.line");
  CHECK_EQ(thread.Start(), 0);

  {
    auto wire = MockStream::CreatePair(thread.loop());
    auto client = LineCodec::Create(wire.client);
    auto server = LineCodec::Create(wire.server);
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);

    TextOutcome written;
    UVPP_GO(thread.loop(), WriteScript(client.get(), {{"GET / HTTP/1.1", "Host: x"}, true}, &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
    CHECK_EQ(written.status.load(), 0);
    CHECK_EQ(wire.client->written(), std::string("GET / HTTP/1.1\nHost: x\n"));

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadAllUntilEof(server.get(), "|", &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.text, std::string("GET / HTTP/1.1|Host: x"));  // delimiter stripped
    CHECK_EQ(read.status.load(), static_cast<int>(UV_EOF));
  }

  {
    // keep_delimiter with CRLF, then a line that never ends: an error, not a leak.
    auto stream = MockStream::Create(thread.loop());
    LineCodecOptions options;
    options.delimiter = "\r\n";
    options.keep_delimiter = true;
    options.max_message = 16;
    auto codec = LineCodec::Create(stream, options);
    CHECK_TRUE(codec != nullptr);
    stream->Feed("a\r\nb\r\n");

    TextOutcome first;
    UVPP_GO(thread.loop(), ReadOne(codec.get(), &first));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.done.load() == 1; }, 5s));
    CHECK_EQ(first.text, std::string("a\r\n"));

    TextOutcome second;
    UVPP_GO(thread.loop(), ReadOne(codec.get(), &second));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.load() == 1; }, 5s));
    CHECK_EQ(second.text, std::string("b\r\n"));

    stream->Feed("this line is far too long for the limit");
    TextOutcome third;
    UVPP_GO(thread.loop(), ReadOne(codec.get(), &third));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return third.done.load() == 1; }, 5s));
    CHECK_EQ(third.status.load(), static_cast<int>(UV_EMSGSIZE));
  }

  thread.Stop();
  thread.Join();
}

// --- over a real socket -------------------------------------------------------------

Task<void> EchoFrames(std::shared_ptr<Stream> stream) {
  auto codec = LengthPrefixedCodec::Create(std::move(stream));
  if (codec == nullptr) co_return;
  for (;;) {
    auto message = co_await codec->ReadMessage();
    if (!message) co_return;  // EOF at a boundary, or an error: either way, done
    auto written = co_await codec->WriteMessage(*message);
    if (!written) co_return;
  }
}

Task<void> TcpFrameClient(unsigned short port, std::string big, TextOutcome* out) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    out->status.store(connected.error());
    out->done.store(1);
    co_return;
  }

  auto codec = LengthPrefixedCodec::Create(stream);
  if (codec == nullptr) {
    out->status.store(UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  // Two frames of very different sizes: the kernel will split and coalesce them
  // differently than we wrote them, which is the whole point of the test.
  auto wrote_small = co_await codec->WriteMessage("hello");
  if (!wrote_small) {
    out->status.store(wrote_small.error());
    out->done.store(1);
    co_return;
  }
  auto wrote_big = co_await codec->WriteMessage(big);
  if (!wrote_big) {
    out->status.store(wrote_big.error());
    out->done.store(1);
    co_return;
  }

  auto first = co_await codec->ReadMessage();
  if (!first) {
    out->status.store(first.error());
    out->done.store(1);
    co_return;
  }
  auto second = co_await codec->ReadMessage();
  if (!second) {
    out->status.store(second.error());
    out->done.store(1);
    co_return;
  }
  out->text = *first + "|" + *second;
  out->status.store(0);
  out->done.store(1);
}

UVPP_TEST(codec, length_prefixed_frames_survive_a_real_tcp_stream) {
  LoopThread thread("uvpp.codec.tcp");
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
                                         return EchoFrames(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  const std::string big(4000, 'k');
  TextOutcome echo;
  UVPP_GO(thread.loop(), TcpFrameClient(port, big, &echo));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return echo.done.load() == 1; }, 10s));
  CHECK_EQ(echo.status.load(), 0);
  CHECK_EQ(echo.text, std::string("hello|") + big);

  thread.Stop();
  thread.Join();
}

// --- composition ---------------------------------------------------------------------

UVPP_TEST(codec, a_codec_reads_whatever_a_decorated_stream_produced) {
  LoopThread thread("uvpp.codec.decorator");
  CHECK_EQ(thread.Start(), 0);

  // The transport here is a mock pair; in production the same codec object sits on
  // a TcpStream or a TlsStream. Nothing in the codec knows the difference.
  auto wire = MockStream::CreatePair(thread.loop());
  auto codec = LineCodec::Create(wire.server);
  CHECK_TRUE(codec != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteSharedPayload(wire.client.get(), "line one\nline two\n", &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);
  CHECK_EQ(written.bytes, std::size_t{18});

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadMessages(codec.get(), 2, "|", &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.status.load(), 0);
  CHECK_EQ(read.text, std::string("line one|line two"));

  thread.Stop();
  thread.Join();
}

}  // namespace
