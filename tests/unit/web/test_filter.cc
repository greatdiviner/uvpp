// Tests for the filter layer: byte-level stream filters, message-level filters,
// and the selectable implementations behind them.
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

using uvpp::Codec;
using uvpp::Result;
using uvpp::Endpoint;
using uvpp::LengthPrefixedCodec;
using uvpp::LengthPrefixedOptions;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

namespace filter = uvpp::filter;

struct TextOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string text;
  std::size_t bytes = 0;
};

LengthPrefixedOptions VarintFrames() {
  LengthPrefixedOptions options;
  options.prefix = uvpp::FramePrefix::kVarint;
  options.max_message = 1024 * 1024;
  return options;
}

[[maybe_unused]] uvpp::filter::AeadOptions TestKey() {
  uvpp::filter::AeadOptions options;
  for (std::size_t i = 0; i < options.key.size(); ++i) {
    options.key[i] = static_cast<std::uint8_t>(0x11 * (i + 1));
  }
  options.nonce_prefix = {0xde, 0xad, 0xbe, 0xef};
  options.aad = "uvpp/filter-test";
  return options;
}

// --- coroutines ------------------------------------------------------------------

Task<void> WriteOne(Codec* codec, std::string text, TextOutcome* out) {
  auto written = co_await codec->WriteMessage(text);
  out->bytes = written ? *written : 0;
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

[[maybe_unused]] Task<void> ReadCount(Codec* codec, int count, std::string separator, TextOutcome* out) {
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

Task<void> WriteText(Stream* stream, std::string text, TextOutcome* out) {
  auto written = co_await stream->Write(text);
  out->status.store(written ? 0 : written.error());
  out->bytes = written ? *written : 0;
  out->done.store(1);
}

Task<void> ReadTextChunk(Stream* stream, TextOutcome* out) {
  auto chunk = co_await stream->Read();
  if (!chunk) {
    out->status.store(chunk.error());
    out->done.store(1);
    co_return;
  }
  out->text = *chunk;
  out->status.store(0);
  out->done.store(1);
}

/// Echoes until the peer closes: the handler must not return while a write is
/// still queued, or `Serve` closes the stream underneath it.
[[maybe_unused]] Task<void> EchoLoop(Codec* codec) {
  for (;;) {
    auto message = co_await codec->ReadMessage();
    if (!message) co_return;
    auto written = co_await codec->WriteMessage(*message);
    if (!written) co_return;
  }
}

// --- base64 ----------------------------------------------------------------------

UVPP_TEST(filter, base64_round_trips_and_rejects_bad_input) {
  LoopThread thread("uvpp.filter.b64");
  CHECK_EQ(thread.Start(), 0);

  {
    // A text transport: line framing (text) + base64 payload (text) = text end to end.
    auto wire = MockStream::CreatePair(thread.loop());
    auto client = filter::MakeBase64(uvpp::LineCodec::Create(wire.client));
    auto server = filter::MakeBase64(uvpp::LineCodec::Create(wire.server));
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);

    // Every tail length, so the padding paths are all covered.
    const std::string payloads[] = {"", "a", "ab", "abc", "abcd", "hello, filter layer"};
    for (const std::string& payload : payloads) {
      TextOutcome written;
      UVPP_GO(thread.loop(), WriteOne(client.get(), payload, &written));
      CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
      CHECK_EQ(written.status.load(), 0);

      TextOutcome read;
      UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
      CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
      CHECK_EQ(read.status.load(), 0);
      CHECK_EQ(read.text, payload);
    }

    // The wire really is text: base64 payloads plus the line framing's newline.
    const std::string wire_bytes = wire.client->written();
    for (const char c : wire_bytes) {
      const bool printable = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=' ||
                             c == '\n' || c == '\r';
      CHECK_TRUE(printable);
    }
  }

  {
    // A hand-made message that is not base64 must be an error, not garbage.
    auto wire = MockStream::CreatePair(thread.loop());
    auto server = filter::MakeBase64(uvpp::LineCodec::Create(wire.server));
    // A complete line, but not base64: the decoder must refuse it, not pass it.
    wire.server->Feed(std::string("@@\n", 3));

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.status.load(), static_cast<int>(UV_EINVAL));
  }

  thread.Stop();
  thread.Join();
}

// --- byte level ------------------------------------------------------------------

UVPP_TEST(filter, byte_counter_counts_both_directions) {
  LoopThread thread("uvpp.filter.count");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  auto counts = std::make_shared<filter::Counts>();
  int error = 0;
  auto counter = filter::MakeByteCounter(wire.client, counts, &error);
  CHECK_TRUE(counter != nullptr);
  CHECK_EQ(error, 0);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteText(counter.get(), "hello", &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);
  CHECK_EQ(counts->bytes_out, std::uint64_t{5});
  CHECK_EQ(counts->writes, std::uint64_t{1});
  CHECK_EQ(wire.client->written(), std::string("hello"));  // bytes pass through unchanged

  // Reading through the counter counts what arrived on the wire.
  wire.client->Feed("hello");
  TextOutcome read;
  UVPP_GO(thread.loop(), ReadTextChunk(counter.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.text, std::string("hello"));
  CHECK_EQ(counts->bytes_in, std::uint64_t{5});
  CHECK_EQ(counts->reads, std::uint64_t{1});

  thread.Stop();
  thread.Join();
}

// --- the serialiser plug-in -------------------------------------------------------

/// Stands in for a real serialiser: protobuf/JSON/TLV would be exactly this pair of
/// functions, with the dependency kept on the application side.
Result<std::string> UpperEncode(std::string_view in) {
  std::string out(in);
  for (char& c : out) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return out;
}

Result<std::string> LowerDecode(std::string_view in) {
  std::string out(in);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

UVPP_TEST(filter, encode_filter_plugs_in_a_serialiser) {
  LoopThread thread("uvpp.filter.plug");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  filter::EncodeFilterFns fns;
  fns.encode = UpperEncode;
  fns.decode = LowerDecode;

  auto client =
      filter::MakeEncodeFilter(LengthPrefixedCodec::Create(wire.client, VarintFrames()), fns);
  auto server =
      filter::MakeEncodeFilter(LengthPrefixedCodec::Create(wire.server, VarintFrames()), fns);
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteOne(client.get(), "some Object Bytes", &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);
  CHECK_EQ(wire.client->written().find("SOME OBJECT BYTES") != std::string::npos, true);

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  // The decode side lowercased it: both halves of the plug-in ran, in order.
  CHECK_EQ(read.text, std::string("some object bytes"));

  // Half a plug-in is a programming error, not a runtime surprise.
  int error = 0;
  filter::EncodeFilterFns partial;
  partial.encode = UpperEncode;
  CHECK_TRUE(filter::MakeEncodeFilter(LengthPrefixedCodec::Create(wire.client), partial, &error) ==
             nullptr);
  CHECK_EQ(error, static_cast<int>(UV_EINVAL));

  thread.Stop();
  thread.Join();
}

// --- compression -----------------------------------------------------------------

#if UVPP_HAS_FILTER_ZLIB

UVPP_TEST(filter, deflate_shrinks_and_round_trips) {
  LoopThread thread("uvpp.filter.deflate");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  int error = 0;
  auto client = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                                       filter::Compressor::kDeflate, 6, 1 << 20, &error);
  auto server = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                                       filter::Compressor::kDeflate, 6, 1 << 20, &error);
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);
  CHECK_EQ(error, 0);

  const std::string repetitive(4096, 'k');
  TextOutcome written;
  UVPP_GO(thread.loop(), WriteOne(client.get(), repetitive, &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
  CHECK_EQ(written.status.load(), 0);
  CHECK_EQ(written.bytes, repetitive.size());  // returns plaintext bytes, not wire bytes

  const std::string wire_bytes = wire.client->written();
  CHECK_TRUE(wire_bytes.size() < repetitive.size() / 4);  // it actually compressed

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.status.load(), 0);
  CHECK_EQ(read.text.size(), repetitive.size());
  CHECK_EQ(read.text, repetitive);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, deflate_refuses_a_decompression_bomb) {
  LoopThread thread("uvpp.filter.bomb");
  CHECK_EQ(thread.Start(), 0);

  // Build the bomb with a generous limit, then read it back with a small one.
  auto wire = MockStream::CreatePair(thread.loop());
  int error = 0;
  auto bomb_writer =
      filter::MakeCompressor(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                             filter::Compressor::kDeflate, 9, 4 * 1024 * 1024, &error);
  auto limited_reader =
      filter::MakeCompressor(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                             filter::Compressor::kDeflate, 6, 1024, &error);
  CHECK_TRUE(bomb_writer != nullptr);
  CHECK_TRUE(limited_reader != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteOne(bomb_writer.get(), std::string(2 * 1024 * 1024, 'z'), &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 10s));
  CHECK_EQ(written.status.load(), 0);

  // 2 MiB of plaintext arrives as a few KiB; the reader must refuse it while
  // inflating, not after allocating 2 MiB.
  CHECK_TRUE(wire.client->written().size() < 64 * 1024);
  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(limited_reader.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 10s));
  CHECK_EQ(read.status.load(), static_cast<int>(UV_EMSGSIZE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, deflate_rejects_corrupt_and_truncated_input) {
  LoopThread thread("uvpp.filter.corrupt");
  CHECK_EQ(thread.Start(), 0);

  {
    // Random bytes are not a deflate stream.
    auto wire = MockStream::CreatePair(thread.loop());
    int error = 0;
    auto server = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                                         filter::Compressor::kDeflate, 6, 1 << 20, &error);
    CHECK_TRUE(server != nullptr);
    const std::string garbage = std::string("\x06garbage", 8);  // varint 6 + junk
    wire.server->Feed(garbage);

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.status.load(), static_cast<int>(UV_EPROTO));
  }

  {
    // A healthy stream that is cut in half is a protocol error, not a short
    // message: the connection cannot be resynchronised.
    auto wire = MockStream::CreatePair(thread.loop());
    int error = 0;
    auto writer = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                                         filter::Compressor::kDeflate, 6, 1 << 20, &error);
    CHECK_TRUE(writer != nullptr);

    TextOutcome written;
    UVPP_GO(thread.loop(), WriteOne(writer.get(), std::string(4096, 'x'), &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));

    const std::string whole = wire.client->written();
    // Re-frame a truncated deflate stream by hand: varint length + half the bytes.
    std::size_t prefix = 0;
    auto framed = uvpp::codec::DecodeVarint(whole, &prefix);
    CHECK_TRUE(static_cast<bool>(framed));
    const std::string body = whole.substr(prefix);
    const std::string half = body.substr(0, body.size() / 2);
    std::string truncated;
    uvpp::codec::AppendVarint(truncated, half.size());
    truncated.append(half);

    auto wire2 = MockStream::CreatePair(thread.loop());
    auto reader = filter::MakeCompressor(LengthPrefixedCodec::Create(wire2.server, VarintFrames()),
                                         filter::Compressor::kDeflate, 6, 1 << 20, &error);
    CHECK_TRUE(reader != nullptr);
    wire2.server->Feed(truncated);

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(reader.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.status.load(), static_cast<int>(UV_EPROTO));
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, gzip_and_zlib_containers_are_selectable) {
  LoopThread thread("uvpp.filter.containers");
  CHECK_EQ(thread.Start(), 0);

  const filter::Compressor algorithms[] = {filter::Compressor::kGzip, filter::Compressor::kZlib};
  for (const filter::Compressor algorithm : algorithms) {
    auto wire = MockStream::CreatePair(thread.loop());
    int error = 0;
    auto client = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                                         algorithm, 6, 1 << 20, &error);
    auto server = filter::MakeCompressor(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                                         algorithm, 6, 1 << 20, &error);
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);

    TextOutcome written;
    UVPP_GO(thread.loop(), WriteOne(client.get(), "container format", &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));
    CHECK_EQ(written.status.load(), 0);

    // The first two bytes identify the container on the wire.
    const std::string wire_bytes = wire.client->written();
    std::size_t prefix = 0;
    CHECK_TRUE(static_cast<bool>(uvpp::codec::DecodeVarint(wire_bytes, &prefix)));
    const std::string magic = wire_bytes.substr(prefix, 2);
    if (algorithm == filter::Compressor::kGzip) {
      CHECK_EQ(magic, std::string("\x1f\x8b", 2));
    } else {
      CHECK_EQ(static_cast<unsigned char>(magic[0]), 0x78u);  // zlib CMF
    }

    TextOutcome read;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
    CHECK_EQ(read.text, std::string("container format"));
  }

  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_FILTER_ZLIB

#if !UVPP_HAS_FILTER_ZLIB

UVPP_TEST(filter, a_module_that_is_not_compiled_in_reports_not_supported) {
  auto wire = MockStream::CreatePair(nullptr);
  auto codec = LengthPrefixedCodec::Create(wire.client, VarintFrames());
  int error = 0;
  CHECK_TRUE(filter::MakeCompressor(codec, filter::Compressor::kDeflate, 6, 1 << 20, &error) ==
             nullptr);
  CHECK_EQ(error, static_cast<int>(UV_ENOTSUP));
}

#endif  // !UVPP_HAS_FILTER_ZLIB

// --- AEAD ------------------------------------------------------------------------

#if UVPP_HAS_FILTER_CRYPTO

UVPP_TEST(filter, aead_round_trips_and_never_repeats_a_ciphertext) {
  LoopThread thread("uvpp.filter.aead");
  CHECK_EQ(thread.Start(), 0);

  const filter::Cipher ciphers[] = {filter::Cipher::kAes256Gcm,
                                    filter::Cipher::kChaCha20Poly1305};
  for (const filter::Cipher cipher : ciphers) {
    auto wire = MockStream::CreatePair(thread.loop());
    int error = 0;
    auto client = filter::MakeCipher(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                                     cipher, TestKey(), &error);
    auto server = filter::MakeCipher(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                                     cipher, TestKey(), &error);
    CHECK_TRUE(client != nullptr);
    CHECK_TRUE(server != nullptr);
    CHECK_EQ(error, 0);

    // The same plaintext twice must not produce the same ciphertext: the nonce
    // advances with every message.
    TextOutcome first;
    UVPP_GO(thread.loop(), WriteOne(client.get(), "same plaintext", &first));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.done.load() == 1; }, 5s));
    const std::string first_wire = wire.client->written();

    TextOutcome second;
    UVPP_GO(thread.loop(), WriteOne(client.get(), "same plaintext", &second));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.load() == 1; }, 5s));
    const std::string both_wire = wire.client->written();
    CHECK_TRUE(both_wire.size() > first_wire.size());
    CHECK_TRUE(both_wire != first_wire + first_wire);
    // ciphertext + 16 byte tag, and nothing else on the wire
    CHECK_EQ(first_wire.size(), std::size_t{1 + 14 + 16});

    TextOutcome read_first;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read_first));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_first.done.load() == 1; }, 5s));
    CHECK_EQ(read_first.text, std::string("same plaintext"));

    TextOutcome read_second;
    UVPP_GO(thread.loop(), ReadOne(server.get(), &read_second));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_second.done.load() == 1; }, 5s));
    CHECK_EQ(read_second.text, std::string("same plaintext"));
  }

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, aead_detects_tampering_and_poisons_the_filter) {
  LoopThread thread("uvpp.filter.tamper");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  int error = 0;
  auto client = filter::MakeCipher(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                                   filter::Cipher::kAes256Gcm, TestKey(), &error);
  auto server = filter::MakeCipher(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                                   filter::Cipher::kAes256Gcm, TestKey(), &error);
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);

  TextOutcome written;
  UVPP_GO(thread.loop(), WriteOne(client.get(), "authentic", &written));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 5s));

  std::string bytes = wire.client->TakeWritten();
  bytes[2] = static_cast<char>(bytes[2] ^ 0x01);  // flip one ciphertext bit

  // Replay the tampered bytes into a reader that has not seen a message yet, so the
  // sequence numbers line up and only the tag is wrong.
  auto tampered_wire = MockStream::CreatePair(thread.loop());
  auto reader = filter::MakeCipher(LengthPrefixedCodec::Create(tampered_wire.server, VarintFrames()),
                                   filter::Cipher::kAes256Gcm, TestKey(), &error);
  CHECK_TRUE(reader != nullptr);
  tampered_wire.server->Feed(bytes);

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadOne(reader.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.status.load(), static_cast<int>(UV_EPROTO));

  // Poisoned: the sequence numbers are no longer trustworthy, so the filter keeps
  // refusing instead of silently continuing with a gap.
  TextOutcome again;
  UVPP_GO(thread.loop(), ReadOne(reader.get(), &again));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return again.done.load() == 1; }, 5s));
  CHECK_EQ(again.status.load(), static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, aead_rejects_bad_key_material) {
  auto wire = MockStream::CreatePair(nullptr);
  auto codec = LengthPrefixedCodec::Create(wire.client, VarintFrames());

  int error = 0;
  filter::AeadOptions zero_key;  // all zero: a bug, not a default
  CHECK_TRUE(filter::MakeCipher(codec, filter::Cipher::kAes256Gcm, zero_key, &error) == nullptr);
  CHECK_EQ(error, static_cast<int>(UV_EINVAL));

  // The tag travels inside the frame, so the plaintext ceiling shrinks by 16.
  auto cipher = filter::MakeCipher(codec, filter::Cipher::kAes256Gcm, TestKey(), &error);
  CHECK_TRUE(cipher != nullptr);
  CHECK_EQ(cipher->max_message_size(), std::size_t{1024 * 1024 - 16});
}

#endif  // UVPP_HAS_FILTER_CRYPTO

// --- the whole chain --------------------------------------------------------------

#if UVPP_HAS_FILTER_ZLIB && UVPP_HAS_FILTER_CRYPTO

namespace {

filter::Stack FullStack() {
  filter::Stack stack;
  stack.compressor = filter::Compressor::kDeflate;
  stack.compress_level = 6;
  stack.max_expansion = 1024 * 1024;
  stack.cipher = filter::Cipher::kChaCha20Poly1305;
  stack.aead = TestKey();
  return stack;
}

}  // namespace

UVPP_TEST(filter, a_full_stack_composes_over_a_mock_wire) {
  LoopThread thread("uvpp.filter.stack");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  int error = 0;
  auto client = filter::Build(LengthPrefixedCodec::Create(wire.client, VarintFrames()),
                              FullStack(), &error);
  auto server = filter::Build(LengthPrefixedCodec::Create(wire.server, VarintFrames()),
                              FullStack(), &error);
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);
  CHECK_EQ(error, 0);

  const std::string messages[] = {"first", std::string(2048, 'q'), "", "last"};
  for (const std::string& message : messages) {
    TextOutcome written;
    UVPP_GO(thread.loop(), WriteOne(client.get(), message, &written));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return written.done.load() == 1; }, 10s));
    CHECK_EQ(written.status.load(), 0);
  }

  TextOutcome read;
  UVPP_GO(thread.loop(), ReadCount(server.get(), 4, "|", &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 10s));
  CHECK_EQ(read.status.load(), 0);
  CHECK_EQ(read.text, std::string("first|") + std::string(2048, 'q') + "||last");

  // The wire is binary (varint header + ciphertext), and it is smaller than the
  // plaintext because compression ran before encryption.
  const std::string wire_bytes = wire.client->written();
  // 2018 plaintext bytes, compressed before encryption: a few dozen bytes on the wire.
  CHECK_TRUE(wire_bytes.size() < 500);
  for (const std::string& needle : {std::string("first"), std::string("last")}) {
    CHECK_TRUE(wire_bytes.find(needle) == std::string::npos);  // and it is not plaintext
  }

  thread.Stop();
  thread.Join();
}

Task<void> FilteredEchoClient(unsigned short port, std::string payload, TextOutcome* out) {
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
  auto codec = filter::Build(LengthPrefixedCodec::Create(stream), FullStack());
  if (codec == nullptr) {
    out->status.store(UV_EINVAL);
    out->done.store(1);
    co_return;
  }

  auto written = co_await codec->WriteMessage(payload);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto echoed = co_await codec->ReadMessage();
  if (!echoed) {
    out->status.store(echoed.error());
    out->done.store(1);
    co_return;
  }
  out->text = *echoed;
  out->status.store(*echoed == payload ? 0 : 1);
  out->done.store(1);
}

UVPP_TEST(filter, a_full_stack_composes_over_real_tcp) {
  LoopThread thread("uvpp.filter.stack-tcp");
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
                                         auto codec =
                                             filter::Build(LengthPrefixedCodec::Create(stream),
                                                           FullStack());
                                         if (codec == nullptr) co_return;
                                         co_await EchoLoop(codec.get());
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  TextOutcome echo;
  UVPP_GO(thread.loop(), FilteredEchoClient(port, std::string(1024, 'x') + " mixed in", &echo));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return echo.done.load() == 1; }, 15s));
  CHECK_EQ(echo.status.load(), 0);
  CHECK_EQ(echo.text.size(), std::size_t{1024 + 9});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(filter, an_empty_stack_returns_the_codec_unchanged) {
  auto wire = MockStream::CreatePair(nullptr);
  auto codec = LengthPrefixedCodec::Create(wire.client, VarintFrames());
  int error = 0;
  auto built = filter::Build(codec, filter::Stack{}, &error);
  CHECK_TRUE(built == codec);
  CHECK_EQ(error, 0);
}

#endif  // UVPP_HAS_FILTER_ZLIB && UVPP_HAS_FILTER_CRYPTO


// --- 流水线顺序：构造期就该拒绝，而不是留到生产里悄悄变慢 ----------------------

UVPP_TEST(filter, stage_order_is_checked_at_construction) {
  using filter::Stage;
  // 表驱动：这张表就是"哪条流水线合法"的完整定义，读代码的人不用去猜。
  CHECK_TRUE(filter::IsOrderValid(Stage::kSerde, Stage::kCompress));    // 序列化最外
  CHECK_TRUE(filter::IsOrderValid(Stage::kCompress, Stage::kCipher));   // 先压后加
  CHECK_TRUE(filter::IsOrderValid(Stage::kCipher, Stage::kFraming));    // 加密贴着帧
  CHECK_TRUE(filter::IsOrderValid(Stage::kFraming, Stage::kFraming));   // 帧层自由组合
  CHECK_TRUE(filter::IsOrderValid(Stage::kOpaque, Stage::kSerde));      // 自定义不参与
  CHECK_TRUE(filter::IsOrderValid(Stage::kFraming, Stage::kOpaque));

  // 三种典型的错序，每一种都"能跑、能通，只是更慢更弱"——所以必须拒绝。
  CHECK_TRUE(!filter::IsOrderValid(Stage::kCipher, Stage::kCompress));  // 压密文
  CHECK_TRUE(!filter::IsOrderValid(Stage::kCompress, Stage::kSerde));   // 压缩后再序列化
  CHECK_TRUE(!filter::IsOrderValid(Stage::kCipher, Stage::kCipher));    // 同层叠加
  CHECK_TRUE(!filter::IsOrderValid(Stage::kCompress, Stage::kCompress));
}

UVPP_TEST(filter, factories_reject_a_wrong_wrap) {
  auto wire = MockStream::CreatePair(nullptr);
  auto framing = LengthPrefixedCodec::Create(wire.client, VarintFrames());
  // 帧层的最外层 stage 是 kFraming：任何消息过滤器都可以直接叠上去。
  CHECK_TRUE(filter::OuterStage(framing.get()) == filter::Stage::kFraming);

  filter::AeadOptions key;
  key.key[0] = 1;
  int error = 0;

#if UVPP_HAS_FILTER_CRYPTO
  // 正确：Compressor(Cipher(frame)) —— 出去时先压后加。
  auto cipher = filter::MakeCipher(framing, filter::Cipher::kChaCha20Poly1305, key, &error);
  CHECK_TRUE(cipher != nullptr);
  CHECK_EQ(error, 0);
  CHECK_TRUE(filter::OuterStage(cipher.get()) == filter::Stage::kCipher);

#if UVPP_HAS_FILTER_ZLIB
  auto compressed = filter::MakeCompressor(cipher, filter::Compressor::kDeflate, 6, 1 << 20, &error);
  CHECK_TRUE(compressed != nullptr);
  CHECK_EQ(error, 0);
  CHECK_TRUE(filter::OuterStage(compressed.get()) == filter::Stage::kCompress);

  // 错误一：给压缩后的字节再加密（压的是密文，等于白干）。
  error = 0;
  CHECK_TRUE(filter::MakeCipher(compressed, filter::Cipher::kChaCha20Poly1305, key, &error) ==
             nullptr);
  CHECK_EQ(error, static_cast<int>(UV_EINVAL));

  // base64 是字节转写而不是语义层：它可以出现在任何位置，所以这里不设顺序规则。
  // 出去时先加密、再 base64，正是文本链路（line codec / 日志 / 配置文件）的标准做法。
  error = 0;
  auto text = filter::MakeBase64(cipher, &error);
  CHECK_TRUE(text != nullptr);
  CHECK_EQ(error, 0);
  CHECK_TRUE(filter::OuterStage(text.get()) == filter::Stage::kOpaque);

  error = 0;
  auto text_over_compressed = filter::MakeBase64(compressed, &error);
  CHECK_TRUE(text_over_compressed != nullptr);
  CHECK_EQ(error, 0);
#endif  // UVPP_HAS_FILTER_ZLIB
#endif  // UVPP_HAS_FILTER_CRYPTO

  // 序列化之上不能再压：serde 是"对象 → 字节"，它必须编码最早。
  auto serde_fns = filter::EncodeFilterFns{
      [](std::string_view in) -> Result<std::string> { return std::string(in); },
      [](std::string_view in) -> Result<std::string> { return std::string(in); }};
  auto serde = filter::MakeEncodeFilter(framing, serde_fns, &error);
  CHECK_TRUE(serde != nullptr);
  CHECK_TRUE(filter::OuterStage(serde.get()) == filter::Stage::kSerde);

#if UVPP_HAS_FILTER_ZLIB
  error = 0;
  CHECK_TRUE(filter::MakeCompressor(serde, filter::Compressor::kDeflate, 6, 1 << 20, &error) ==
             nullptr);
  CHECK_EQ(error, static_cast<int>(UV_EINVAL));

  // 正确方向：序列化套在压缩外面。
  error = 0;
  auto inner = filter::MakeCompressor(framing, filter::Compressor::kDeflate, 6, 1 << 20, &error);
  CHECK_TRUE(inner != nullptr);
  error = 0;
  auto outer = filter::MakeEncodeFilter(inner, serde_fns, &error);
  CHECK_TRUE(outer != nullptr);
  CHECK_EQ(error, 0);
#endif  // UVPP_HAS_FILTER_ZLIB

  // 自定义 `MessageFilter` 默认是 `kOpaque`：老代码不改就能继续编译、继续按原样叠。
  CHECK_TRUE(filter::OuterStage(nullptr) == filter::Stage::kFraming);
}

}  // namespace
