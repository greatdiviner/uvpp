// Tests for the HTTP content-coding layer: `Content-Encoding` negotiation,
// transparent decoding on the client, encoding on the server, and the guards that
// keep it from being a slow way to waste CPU or memory.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CompressionOptions;
using uvpp::ContentCodec;
using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::http::Client;
using uvpp::http::ClientOptions;
using uvpp::http::ClientResponse;
using uvpp::http::Response;
using uvpp::http::Server;
using uvpp::http::ServerOptions;

/// Mostly-repetitive text: compresses to a fraction of its size, so a test can
/// tell "it compressed" from "it did not".
std::string SampleBody() {
  std::string body;
  for (int i = 0; i < 200; ++i) body += "uvpp content coding test line\n";
  return body;
}

// --- negotiation -------------------------------------------------------------

#if !defined(UVPP_HAS_ZLIB)

UVPP_TEST(compress, without_zlib_nothing_is_negotiated) {
  CHECK_FALSE(uvpp::ContentCodecAvailable(uvpp::ContentCodec::kGzip));
  CHECK_FALSE(uvpp::ContentCodecAvailable(uvpp::ContentCodec::kDeflate));
  CHECK_TRUE(uvpp::AdvertisedEncodings().empty());
  CHECK_TRUE(uvpp::NegotiateEncoding("gzip, deflate, *").empty());
  // Identity always works: it is the absence of a coding.
  CHECK_TRUE(static_cast<bool>(uvpp::Compress(uvpp::ContentCodec::kIdentity, "x")));
  CHECK_EQ(uvpp::Decompress(uvpp::ContentCodec::kGzip, "x").error(),
           static_cast<int>(UV_ENOTSUP));
}

#else

UVPP_TEST(compress, negotiation_prefers_the_cheapest_good_coding) {
  using uvpp::NegotiateEncoding;
  using uvpp::ContentCodecName;

  // Nothing asked for: nothing negotiated.
  CHECK_TRUE(NegotiateEncoding("").empty());
  CHECK_TRUE(NegotiateEncoding("identity").empty());
  CHECK_TRUE(NegotiateEncoding("br, zstd").empty());  // neither built in by default

  const std::vector<ContentCodec> both = NegotiateEncoding("gzip, deflate");
  CHECK_EQ(both.size(), std::size_t{2});
  CHECK_EQ(std::string(ContentCodecName(both[0])), std::string("gzip"));

  // q=0 is "not acceptable", not "lowest priority".
  const std::vector<ContentCodec> deflate_only = NegotiateEncoding("gzip;q=0, deflate");
  CHECK_EQ(deflate_only.size(), std::size_t{1});
  CHECK_EQ(std::string(ContentCodecName(deflate_only[0])), std::string("deflate"));

  // Equal quality keeps the server's preference order, not the client's.
  const std::vector<ContentCodec> swapped = NegotiateEncoding("deflate, gzip");
  CHECK_EQ(swapped.size(), std::size_t{2});
  CHECK_EQ(std::string(ContentCodecName(swapped[0])), std::string("gzip"));

  // A higher q on the weaker coding still wins: q is the client's word.
  const std::vector<ContentCodec> weighted = NegotiateEncoding("gzip;q=0.4, deflate;q=0.9");
  CHECK_EQ(weighted.size(), std::size_t{2});
  CHECK_EQ(std::string(ContentCodecName(weighted[0])), std::string("deflate"));

  // "Anything but gzip": "*" fills in what the client did not name, and a named
  // refusal still wins over the wildcard.
  const std::vector<ContentCodec> anything_but_gzip = NegotiateEncoding("gzip;q=0, *");
  CHECK_EQ(anything_but_gzip.size(), std::size_t{1});
  CHECK_EQ(std::string(ContentCodecName(anything_but_gzip[0])), std::string("deflate"));

  // A wildcard alone means "whatever you have".
  CHECK_EQ(NegotiateEncoding("*").size(), std::size_t{2});

  // An explicit identity beats a lower-quality coding: send it plain.
  CHECK_TRUE(NegotiateEncoding("identity;q=1, gzip;q=0.5").empty());
  // ...but a normal list without identity is a request for a coding.
  CHECK_EQ(NegotiateEncoding("gzip").size(), std::size_t{1});

  // Junk is ignored instead of failing the whole header.
  CHECK_TRUE(NegotiateEncoding(",,;q= ,;").empty());
  CHECK_EQ(NegotiateEncoding("br, gzip").size(), std::size_t{1});
}

#endif  // UVPP_HAS_ZLIB

UVPP_TEST(compress, media_types_that_are_already_compressed_are_left_alone) {
  CHECK_TRUE(uvpp::IsCompressedMediaType("image/png"));
  CHECK_TRUE(uvpp::IsCompressedMediaType("image/jpeg; charset=binary"));
  CHECK_TRUE(uvpp::IsCompressedMediaType("application/zip"));
  CHECK_TRUE(uvpp::IsCompressedMediaType("video/mp4"));
  CHECK_FALSE(uvpp::IsCompressedMediaType("text/plain; charset=utf-8"));
  CHECK_FALSE(uvpp::IsCompressedMediaType("application/json"));
  CHECK_FALSE(uvpp::IsCompressedMediaType("application/wasm"));
}

#if defined(UVPP_HAS_ZLIB)

UVPP_TEST(compress, round_trip_gzip_and_deflate) {
  const std::string body = SampleBody();

  uvpp::Result<std::string> gz = uvpp::Compress(ContentCodec::kGzip, body, 6);
  CHECK_TRUE(static_cast<bool>(gz));
  CHECK_TRUE(gz->size() < body.size() / 2);
  // gzip magic, so this is really gzip and not raw deflate.
  CHECK_EQ(static_cast<unsigned char>((*gz)[0]), 0x1f);
  CHECK_EQ(static_cast<unsigned char>((*gz)[1]), 0x8b);
  uvpp::Result<std::string> plain = uvpp::Decompress(ContentCodec::kGzip, *gz, 1 << 20);
  CHECK_TRUE(static_cast<bool>(plain));
  CHECK_EQ(*plain, body);

  uvpp::Result<std::string> df = uvpp::Compress(ContentCodec::kDeflate, body, 6);
  CHECK_TRUE(static_cast<bool>(df));
  uvpp::Result<std::string> back = uvpp::Decompress(ContentCodec::kDeflate, *df, 1 << 20);
  CHECK_TRUE(static_cast<bool>(back));
  CHECK_EQ(*back, body);

  // Identity is a pass-through, not an error.
  uvpp::Result<std::string> same = uvpp::Compress(ContentCodec::kIdentity, body, 6);
  CHECK_TRUE(static_cast<bool>(same));
  CHECK_EQ(*same, body);
}

UVPP_TEST(compress, hostile_and_broken_input_is_refused) {
  // A gzip stream that inflates past the budget is a decompression bomb: the
  // decoder must stop at the budget instead of eating the heap.
  const std::string zeros(8u << 20, '\0');
  uvpp::Result<std::string> bomb = uvpp::Compress(ContentCodec::kGzip, zeros, 6);
  CHECK_TRUE(static_cast<bool>(bomb));
  CHECK_TRUE(bomb->size() < 64 * 1024);

  uvpp::Result<std::string> limited = uvpp::Decompress(ContentCodec::kGzip, *bomb, 64 * 1024);
  CHECK_FALSE(static_cast<bool>(limited));
  CHECK_EQ(limited.error(), UV_EMSGSIZE);

  // Truncated input is a decode error, not a silent half-body.
  std::string truncated = bomb->substr(0, bomb->size() / 2);
  uvpp::Result<std::string> cut = uvpp::Decompress(ContentCodec::kGzip, truncated, 1 << 20);
  CHECK_FALSE(static_cast<bool>(cut));

  // Garbage is a decode error too.
  uvpp::Result<std::string> junk =
      uvpp::Decompress(ContentCodec::kGzip, std::string("not a gzip stream at all"), 1 << 20);
  CHECK_FALSE(static_cast<bool>(junk));

  // `deflate` on the wire may be zlib-wrapped or raw; both must decode.
  uvpp::Result<std::string> raw =
      uvpp::Compress(ContentCodec::kDeflate, SampleBody(), 6);
  CHECK_TRUE(static_cast<bool>(raw));
  uvpp::Result<std::string> lenient =
      uvpp::DecompressDeflateLenient(*raw, 1 << 20);
  CHECK_TRUE(static_cast<bool>(lenient));
  CHECK_EQ(*lenient, SampleBody());
}

#endif  // UVPP_HAS_ZLIB

#if defined(UVPP_HAS_DNS)

Task<void> RunServer(std::shared_ptr<Server> server) {
  co_await server->Serve();
}

/// What a client coroutine reports back to the test thread.
struct Outcome {
  std::atomic<int> done{0};
  int error = 0;
  int status = 0;
  bool decoded = false;
  std::string encoding;
  std::string body;
  std::string vary;
  std::string content_length;
  std::string extra;
};

Task<void> Fetch(Client* client, std::string url, std::vector<std::pair<std::string, std::string>> headers,
                 Outcome* out) {
  uvpp::Result<uvpp::Url> target = uvpp::Url::Parse(url);
  if (!target) {
    out->error = target.error();
    out->done.store(1);
    co_return;
  }
  uvpp::Result<ClientResponse> got = co_await client->Do(uvpp::http::Method::kGet, *target, headers);
  if (!got) {
    out->error = got.error();
    out->done.store(1);
    co_return;
  }
  out->status = got->head.status;
  out->decoded = got->decoded;
  out->encoding = got->content_encoding;
  out->body = got->body;
  if (const std::string* vary = got->head.headers.Get("Vary")) out->vary = *vary;
  if (const std::string* len = got->head.headers.Get("Content-Length")) out->content_length = *len;
  out->done.store(1);
}

struct Fixture {
  LoopThread thread{"uvpp.compress.e2e"};
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

bool StartFixture(Fixture* fixture) {
  if (fixture->thread.Start() != 0) return false;
  bool ok = false;
  fixture->thread.RunInLoopSync([&]() {
    ServerOptions options;
    options.compression.enabled = true;
    options.compression.min_bytes = 256;
    auto listened = Server::Listen(fixture->thread.loop(), Endpoint::LoopbackIpv4(0), options);
    if (!listened) return;
    fixture->server = *listened;
    fixture->port = fixture->server->local_endpoint().port();

    Server& server = *fixture->server;
    server.OnGet("/text", [](uvpp::http::RequestContext& ctx) -> Task<void> {
      Response head;
      head.status = 200;
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await ctx.Respond(head, SampleBody());
    });
    server.OnGet("/small", [](uvpp::http::RequestContext& ctx) -> Task<void> {
      Response head;
      head.status = 200;
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await ctx.Respond(head, "tiny");
    });
    // Already-compressed media: re-encoding it would be pure loss.
    server.OnGet("/image", [](uvpp::http::RequestContext& ctx) -> Task<void> {
      Response head;
      head.status = 200;
      head.headers.Set("Content-Type", "image/png");
      co_await ctx.Respond(head, SampleBody());
    });
    // A handler that picked its own coding keeps it.
    server.OnGet("/preencoded", [](uvpp::http::RequestContext& ctx) -> Task<void> {
      Response head;
      head.status = 200;
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      head.headers.Set("Content-Encoding", "identity");
      co_await ctx.Respond(head, SampleBody());
    });
    UVPP_GO(fixture->thread.loop(), RunServer(fixture->server));
    ok = true;
  });
  return ok;
}

void StopFixture(Fixture* fixture) {
  fixture->thread.RunInLoopSync([&]() {
    if (fixture->server) fixture->server->Close();
  });
  fixture->thread.Stop();
  fixture->thread.Join();
}

std::shared_ptr<Client> MakeClient(LoopThread& thread, bool compression, int* error) {
  ClientOptions options;
  options.request_timeout = 5s;
  options.compression.enabled = compression;
  return Client::Create(thread.loop(), options, error);
}

bool WaitDone(const Outcome& out) {
  return uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s);
}

#if defined(UVPP_HAS_ZLIB)

UVPP_TEST(compress, server_negotiates_and_client_decodes) {
  Fixture fixture;
  CHECK_TRUE(StartFixture(&fixture));

  int error = 0;
  std::shared_ptr<Client> client = MakeClient(fixture.thread, true, &error);
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(error, 0);

  const std::string base = "http://127.0.0.1:" + std::to_string(fixture.port);
  // Named, not `{}` inline: see the GCC 11 coroutine note in include/uvpp/coro_io.h.
  const std::vector<std::pair<std::string, std::string>> no_headers;
  Outcome out;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), base + "/text", no_headers, &out));
  CHECK_TRUE(WaitDone(out));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.status, 200);
  CHECK_TRUE(out.decoded);
  CHECK_EQ(out.encoding, std::string("gzip"));
  CHECK_EQ(out.body, SampleBody());
  // A negotiated response is a cache-variant response.
  CHECK_TRUE(out.vary.find("Accept-Encoding") != std::string::npos);
  // The length on the wire is the encoded one, so a proxy cannot be tricked.
  CHECK_TRUE(out.content_length.empty() || std::stoul(out.content_length) < SampleBody().size());

  // Below `min_bytes`: no coding, no Vary, no decode.
  Outcome small;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), base + "/small", no_headers, &small));
  CHECK_TRUE(WaitDone(small));
  CHECK_EQ(small.status, 200);
  CHECK_FALSE(small.decoded);
  CHECK_EQ(small.encoding, std::string());
  CHECK_EQ(small.body, std::string("tiny"));

  // Already-compressed media type: left alone even though it is big.
  Outcome image;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), base + "/image", no_headers, &image));
  CHECK_TRUE(WaitDone(image));
  CHECK_FALSE(image.decoded);
  CHECK_EQ(image.body, SampleBody());

  // The handler set `Content-Encoding` itself: the server must not overwrite it.
  Outcome pre;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), base + "/preencoded", no_headers, &pre));
  CHECK_TRUE(WaitDone(pre));
  CHECK_FALSE(pre.decoded);
  CHECK_EQ(pre.encoding, std::string("identity"));
  CHECK_EQ(pre.body, SampleBody());

  fixture.thread.RunInLoopSync([&]() {
    client->CloseIdle();
    fixture.server->Close();
  });
  StopFixture(&fixture);
}

UVPP_TEST(compress, client_asking_for_deflate_gets_deflate) {
  Fixture fixture;
  CHECK_TRUE(StartFixture(&fixture));

  int error = 0;
  std::shared_ptr<Client> client = MakeClient(fixture.thread, true, &error);
  CHECK_TRUE(client != nullptr);

  const std::string url = "http://127.0.0.1:" + std::to_string(fixture.port) + "/text";
  std::vector<std::pair<std::string, std::string>> deflate_only;
  deflate_only.emplace_back("Accept-Encoding", "deflate");
  Outcome out;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), url, std::move(deflate_only), &out));
  CHECK_TRUE(WaitDone(out));
  CHECK_EQ(out.status, 200);
  CHECK_TRUE(out.decoded);
  CHECK_EQ(out.encoding, std::string("deflate"));
  CHECK_EQ(out.body, SampleBody());

  fixture.thread.RunInLoopSync([&]() {
    client->CloseIdle();
    fixture.server->Close();
  });
  StopFixture(&fixture);
}

/// HEAD must describe the body the matching GET would send, encoded length
/// included, while writing no body at all.
UVPP_TEST(compress, head_describes_the_encoded_body_it_does_not_send) {
  Fixture fixture;
  CHECK_TRUE(StartFixture(&fixture));

  int error = 0;
  std::shared_ptr<Client> client = MakeClient(fixture.thread, true, &error);
  CHECK_TRUE(client != nullptr);

  const std::string url = "http://127.0.0.1:" + std::to_string(fixture.port) + "/text";
  const std::vector<std::pair<std::string, std::string>> no_headers;
  Outcome get;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), url, no_headers, &get));
  CHECK_TRUE(WaitDone(get));

  struct HeadOutcome {
    std::atomic<int> done{0};
    int status = 0;
    std::string length;
    std::string encoding;
    std::size_t body_size = 0;
  } head_out;
  auto run_head = [](Client* c, std::string target, HeadOutcome* out) -> Task<void> {
    uvpp::Result<ClientResponse> got = co_await c->Head(target);
    if (got) {
      out->status = got->head.status;
      out->body_size = got->body.size();
      if (const std::string* len = got->head.headers.Get("Content-Length")) out->length = *len;
      if (const std::string* enc = got->head.headers.Get("Content-Encoding")) out->encoding = *enc;
    }
    out->done.store(1);
  };
  UVPP_GO(fixture.thread.loop(), run_head(client.get(), url, &head_out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return head_out.done.load() == 1; }, 10s));
  CHECK_EQ(head_out.status, 200);
  CHECK_EQ(head_out.body_size, std::size_t{0});
  CHECK_EQ(head_out.encoding, std::string("gzip"));
  // Same length the GET advertised: HEAD is a GET without the body.
  CHECK_EQ(head_out.length, get.content_length);

  fixture.thread.RunInLoopSync([&]() {
    client->CloseIdle();
    fixture.server->Close();
  });
  StopFixture(&fixture);
}

#endif  // UVPP_HAS_ZLIB

// The "nothing to negotiate" path works without a codec, so it stays unguarded:
// a build without zlib must still serve and fetch plain bodies.
UVPP_TEST(compress, client_with_compression_off_gets_plain_bytes) {
  Fixture fixture;
  CHECK_TRUE(StartFixture(&fixture));

  int error = 0;
  std::shared_ptr<Client> client = MakeClient(fixture.thread, false, &error);
  CHECK_TRUE(client != nullptr);

  const std::string url = "http://127.0.0.1:" + std::to_string(fixture.port) + "/text";
  const std::vector<std::pair<std::string, std::string>> no_headers;
  Outcome out;
  UVPP_GO(fixture.thread.loop(), Fetch(client.get(), url, no_headers, &out));
  CHECK_TRUE(WaitDone(out));
  CHECK_EQ(out.status, 200);
  CHECK_FALSE(out.decoded);
  CHECK_EQ(out.encoding, std::string());
  CHECK_EQ(out.body, SampleBody());
  CHECK_TRUE(out.vary.empty());

  fixture.thread.RunInLoopSync([&]() {
    client->CloseIdle();
    fixture.server->Close();
  });
  StopFixture(&fixture);
}

#endif  // UVPP_HAS_DNS

}  // namespace
