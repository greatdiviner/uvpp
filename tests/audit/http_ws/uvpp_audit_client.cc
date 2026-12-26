// CLI driver around uvpp::http::Client for the HTTP/WS/TLS audit.
// SPDX-License-Identifier: MIT

#include <uvpp/uvpp.h>
#include <uvpp/web/http_content.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

std::string ArgValue(const std::vector<std::string>& args, const std::string& name) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == name) return args[i + 1];
  }
  return {};
}

bool HasArg(const std::vector<std::string>& args, const std::string& name) {
  for (const auto& a : args) {
    if (a == name) return true;
  }
  return false;
}

std::string Escape(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (unsigned char c : in) {
    if (c == '\\') {
      out += "\\\\";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\r') {
      out += "\\r";
    } else if (c == '\t') {
      out += "\\t";
    } else if (c < 0x20 || c == 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\x%02x", c);
      out += buf;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

uvpp::Task<int> Run(std::vector<std::string> args, bool* ok, std::string* output) {
  uvpp::Loop* loop = uvpp::Loop::Current();
  if (args.empty()) {
    *ok = false;
    *output = "RESULT error=usage\n";
    co_return 2;
  }
  std::string url;
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (!args[i].empty() && args[i][0] != '-') {
      url = args[i];
      break;
    }
  }
  if (url.empty()) {
    *ok = false;
    *output = "RESULT error=usage\n";
    co_return 2;
  }

  // Library-level checks that have no wire form (H-47 three HTTP-date forms,
  // H-49 strict percent decoding, H-45 header list joining, H-64 hop-by-hop).
  if (HasArg(args, "--libchecks")) {
    using uvpp::http::Headers;
    std::time_t date = 0;
    const std::time_t expected = 784111777;  // Sun, 06 Nov 1994 08:49:37 GMT
    const bool imf = uvpp::http::ParseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT", &date) &&
                     date == expected;
    const bool rfc850 = uvpp::http::ParseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT", &date) &&
                        date == expected;
    const bool asctime = uvpp::http::ParseHttpDate("Sun Nov  6 08:49:37 1994", &date) &&
                         date == expected;
    std::time_t bad = 0;
    const bool rejects =
        !uvpp::http::ParseHttpDate("Sun, 06 Nov 1994 08:49:37 UTC", &bad) &&
        !uvpp::http::ParseHttpDate("Sun, 31 Feb 1994 08:49:37 GMT", &bad) &&
        !uvpp::http::ParseHttpDate("", &bad);
    const bool formatted =
        uvpp::http::FormatHttpDate(expected) == "Sun, 06 Nov 1994 08:49:37 GMT";

    auto decoded_dots = uvpp::http::PercentDecode("%2e%2e");
    auto decoded_double = uvpp::http::PercentDecode("%252e");
    auto bad_hex = uvpp::http::PercentDecode("%zz");
    auto nul = uvpp::http::PercentDecode("%00");
    auto trailing = uvpp::http::PercentDecode("abc%2");
    const bool percent = decoded_dots && *decoded_dots == ".." && decoded_double &&
                         *decoded_double == "%2e" && !bad_hex && !nul && !trailing;

    Headers connection;
    connection.Set("Connection", "keep-alive, x-foo");
    const bool hop = uvpp::http::IsHopByHopHeader("Transfer-Encoding") &&
                     uvpp::http::IsHopByHopHeader("connection") &&
                     !uvpp::http::IsHopByHopHeader("Content-Length") &&
                     uvpp::http::IsHopByHopHeader(connection, "X-Foo") &&
                     !uvpp::http::IsHopByHopHeader(connection, "X-Bar");

    Headers list;
    list.Add("X-List", "one");
    list.Add("X-List", "two");
    list.Add("Set-Cookie", "a=1");
    list.Add("Set-Cookie", "b=2");
    const bool joined = list.GetJoined("X-List") == "one, two" &&
                        list.GetAll("Set-Cookie").size() == 2 &&
                        list.GetJoined("Set-Cookie") == "a=1, b=2";

    *ok = imf && rfc850 && asctime && rejects && formatted && percent && hop && joined;
    *output = std::string("RESULT date_imf=") + (imf ? "1" : "0") +
              " date_rfc850=" + (rfc850 ? "1" : "0") +
              " date_asctime=" + (asctime ? "1" : "0") +
              " date_reject_bad=" + (rejects ? "1" : "0") +
              " date_imf_format=" + (formatted ? "1" : "0") +
              " percent_strict=" + (percent ? "1" : "0") +
              " hop_by_hop=" + (hop ? "1" : "0") +
              " header_join=" + (joined ? "1" : "0") + "\n";
    co_return *ok ? 0 : 1;
  }

  if (HasArg(args, "--ws-send")) {
    uvpp::ws::ClientOptions ws_options;
    if (HasArg(args, "--ws-follow-redirects")) ws_options.handshake.follow_redirects = true;
    const std::string ws_max_redirects = ArgValue(args, "--ws-max-redirects");
    if (!ws_max_redirects.empty()) ws_options.handshake.max_redirects = std::stoull(ws_max_redirects);
#if defined(UVPP_HAS_TLS)
    if (HasArg(args, "--insecure")) {
      uvpp::TlsOptions tls_options;
      tls_options.role = uvpp::TlsRole::kClient;
      tls_options.verify_peer = false;
      tls_options.alpn_protocols = {"http/1.1"};
      int tls_error = 0;
      auto tls = uvpp::TlsContext::Create(tls_options, &tls_error);
      if (!tls) {
        *ok = false;
        *output = "RESULT error=tls-context-" + std::to_string(tls_error) + "\n";
        co_return 1;
      }
      ws_options.tls_context = std::move(tls);
    }
#endif
    auto ws_created = uvpp::ws::Client::Create(loop, std::move(ws_options));
    if (!ws_created) {
      *ok = false;
      *output = "RESULT error=ws-client-" + std::to_string(ws_created.error()) + "\n";
      co_return 1;
    }
    auto ws_client = std::move(*ws_created);
    auto dialed = co_await ws_client->Dial(url);
    if (!dialed) {
      *ok = false;
      *output = "RESULT error=ws-dial-" + std::to_string(dialed.error()) + "\n";
      co_return 1;
    }
    auto sent = co_await (*dialed)->WriteMessage(uvpp::ws::Opcode::kText, "hello");
    if (!sent) {
      *ok = false;
      *output = "RESULT error=ws-send-" + std::to_string(sent.error()) + "\n";
      co_return 1;
    }
    *ok = true;
    *output = "RESULT ws_sent=1\n";
    co_return 0;
  }

  uvpp::http::ClientOptions options;
  options.user_agent = "uvpp-audit-client/1.0";
  const std::string timeout = ArgValue(args, "--timeout-ms");
  if (!timeout.empty()) options.request_timeout = std::chrono::milliseconds(std::stoll(timeout));
  if (HasArg(args, "--no-redirect")) options.follow_redirects = false;
  const std::string max_redirects = ArgValue(args, "--max-redirects");
  if (!max_redirects.empty()) options.max_redirects = std::stoi(max_redirects);
  if (HasArg(args, "--compress")) options.compression.enabled = true;
  if (HasArg(args, "--allow-insecure-redirects")) options.allow_insecure_redirects = true;
#if defined(UVPP_HAS_TLS)
  const bool need_tls_ctx = HasArg(args, "--insecure") || !ArgValue(args, "--ca-file").empty() ||
                            !ArgValue(args, "--tls-cert").empty();
  if (need_tls_ctx) {
    uvpp::TlsOptions tls_options;
    tls_options.role = uvpp::TlsRole::kClient;
    tls_options.verify_peer = !HasArg(args, "--insecure");
    tls_options.alpn_protocols = {"http/1.1"};
    const std::string& hs_timeout = ArgValue(args, "--tls-handshake-timeout-ms");
    if (!hs_timeout.empty()) tls_options.handshake_timeout = std::chrono::milliseconds(std::stoll(hs_timeout));
    int tls_error = 0;
    auto tls = uvpp::TlsContext::Create(tls_options, &tls_error);
    if (!tls) {
      *ok = false;
      *output = "RESULT error=tls-context-" + std::to_string(tls_error) + "\n";
      co_return 1;
    }
    const std::string& ca_file = ArgValue(args, "--ca-file");
    if (!ca_file.empty() && tls->AddTrustedCertificatePem(ReadFile(ca_file)) <= 0) {
      *ok = false;
      *output = "RESULT error=tls-ca\n";
      co_return 1;
    }
    const std::string& client_cert = ArgValue(args, "--tls-cert");
    const std::string& client_key = ArgValue(args, "--tls-key");
    if (!client_cert.empty()) {
      const int cert_rc = tls->UseCertificatePem(ReadFile(client_cert), ReadFile(client_key));
      if (cert_rc != 0) {
        *ok = false;
        *output = "RESULT error=tls-client-cert-" + std::to_string(cert_rc) + "\n";
        co_return 1;
      }
    }
    options.tls_context = std::move(tls);
  }
#endif
  const std::string& proxy = ArgValue(args, "--proxy");
  if (!proxy.empty()) options.proxy = proxy;
  const std::string& proxy_user = ArgValue(args, "--proxy-user");
  if (!proxy_user.empty()) options.proxy_username = proxy_user;
  const std::string& proxy_pass = ArgValue(args, "--proxy-pass");
  if (!proxy_pass.empty()) options.proxy_password = proxy_pass;

  auto created = uvpp::http::Client::Create(loop, options);
  if (!created) {
    *ok = false;
    *output = "RESULT error=" + std::to_string(created.error()) + "\n";
    co_return 1;
  }
  auto client = std::move(*created);

  // --- H-20: a response body that was only half read must not be reusable -----
  //
  // The pooled `Client` always reads a body to the end, so the gate is the
  // message layer: ask one `Connection` for a second response head while the
  // first body is still pending. Expected: an error (never a head from a
  // desynchronised stream) and `keep_alive() == false`.
  if (HasArg(args, "--partial-reuse")) {
    auto parsed = uvpp::Url::Parse(url);
    if (!parsed) {
      *ok = false;
      *output = "RESULT error=url-" + std::to_string(parsed.error()) + "\n";
      co_return 1;
    }
    auto opened = co_await client->Open(*parsed);
    if (!opened) {
      *ok = false;
      *output = "RESULT error=open-" + std::to_string(opened.error()) + "\n";
      co_return 1;
    }
    int conn_error = 0;
    auto connection = uvpp::http::Connection::Create(*opened, uvpp::http::Limits{}, &conn_error);
    if (!connection) {
      *ok = false;
      *output = "RESULT error=connection-" + std::to_string(conn_error) + "\n";
      co_return 1;
    }
    uvpp::http::Request request;
    request.method = uvpp::http::Method::kGet;
    request.method_text = "GET";
    request.target = parsed->path;
    if (!parsed->query.empty()) request.target += "?" + parsed->query;
    request.minor_version = 1;
    request.headers.Set("Host", parsed->host + (parsed->port == 0 ? "" : ":" + std::to_string(parsed->port)));
    request.headers.Set("User-Agent", "uvpp-audit-client/1.0");
    auto wrote = co_await connection->WriteRequest(request, "");
    if (!wrote) {
      *ok = false;
      *output = "RESULT error=write-" + std::to_string(wrote.error()) + "\n";
      co_return 1;
    }
    auto head = co_await connection->ReadResponse(true);
    if (!head) {
      *ok = false;
      *output = "RESULT error=read-" + std::to_string(head.error()) + "\n";
      co_return 1;
    }
    // Read half of the body, then ask for the next message on the same stream.
    std::string chunk;
    std::size_t read = 0;
    while (read < 100) {
      auto piece = co_await connection->ReadBodyChunk(&chunk);
      if (!piece || *piece == 0) break;
      read += *piece;
    }
    const bool pending_before = connection->body_pending();
    auto second = co_await connection->ReadResponse(true);
    std::string out = "RESULT status=" + std::to_string((*head).status);
    out += " read=" + std::to_string(read);
    out += " body_pending_before=" + std::string(pending_before ? "1" : "0");
    out += " second_error=" + std::to_string(second ? 0 : second.error());
    out += " second_status=" + std::to_string(second ? (*second).status : 0);
    out += " keep_alive=" + std::string(connection->keep_alive() ? "1" : "0");
    out += "\n";
    *ok = true;
    *output = std::move(out);
    co_return 0;
  }

  // `--repeat N`: N sequential GETs on one `Client`, so the idle pool and
  // keep-alive reuse are observable from a single process.
  const std::string repeat_arg = ArgValue(args, "--repeat");
  if (!repeat_arg.empty()) {
    const int repeat = std::max(1, std::stoi(repeat_arg));
    std::string out = "RESULT";
    for (int i = 0; i < repeat; ++i) {
      auto one = co_await client->Get(url);
      if (!one) {
        out += " error=" + std::to_string(one.error());
        *ok = false;
        *output = std::move(out) + "\n";
        co_return 1;
      }
      out += " r" + std::to_string(i) + "=" + std::to_string((*one).head.status) + "/" +
             std::to_string((*one).body.size()) + "/" + std::string((*one).reused ? "reuse" : "new");
    }
    out += "\n";
    *ok = true;
    *output = std::move(out);
    co_return 0;
  }

  std::vector<std::pair<std::string, std::string>> headers;
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == "--header") {
      std::string h = args[i + 1];
      const std::size_t colon = h.find(':');
      if (colon != std::string::npos) {
        std::string key = h.substr(0, colon);
        std::string value = h.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
        headers.emplace_back(std::move(key), std::move(value));
      }
    }
  }

  const std::string method_arg = ArgValue(args, "--method");
  const std::string body = ArgValue(args, "--body");
  uvpp::Result<uvpp::http::ClientResponse> result = uvpp::Error(UV_ENOTSUP);
  if (method_arg.empty() || method_arg == "GET") {
    if (headers.empty() && body.empty()) {
      result = co_await client->Get(url);
    } else {
      auto parsed = uvpp::Url::Parse(url);
      if (!parsed) {
        *ok = false;
        *output = "RESULT error=url-" + std::to_string(parsed.error()) + "\n";
        co_return 1;
      }
      result = co_await client->Do(uvpp::http::Method::kGet, *parsed, headers, body);
    }
  } else if (method_arg == "HEAD") {
    if (headers.empty()) {
      result = co_await client->Head(url);
    } else {
      auto parsed = uvpp::Url::Parse(url);
      if (!parsed) {
        *ok = false;
        *output = "RESULT error=url-" + std::to_string(parsed.error()) + "\n";
        co_return 1;
      }
      result = co_await client->Do(uvpp::http::Method::kHead, *parsed, headers, body);
    }
  } else {
    auto parsed = uvpp::Url::Parse(url);
    if (!parsed) {
      *ok = false;
      *output = "RESULT error=url-" + std::to_string(parsed.error()) + "\n";
      co_return 1;
    }
    uvpp::http::Method method = uvpp::http::Method::kGet;
    if (method_arg == "POST") method = uvpp::http::Method::kPost;
    else if (method_arg == "PUT") method = uvpp::http::Method::kPut;
    else if (method_arg == "DELETE") method = uvpp::http::Method::kDelete;
    else if (method_arg == "OPTIONS") method = uvpp::http::Method::kOptions;
    else if (method_arg == "PATCH") method = uvpp::http::Method::kPatch;
    result = co_await client->Do(method, *parsed, headers, body);
  }

  std::string out;
  if (!result) {
    out = "RESULT error=" + std::to_string(result.error()) + "\n";
    *ok = false;
    *output = std::move(out);
    co_return 1;
  }
  const auto& response = *result;
  out = "RESULT status=" + std::to_string(response.head.status);
  out += " body_len=" + std::to_string(response.body.size());
  out += " redirects=" + std::to_string(response.redirects);
  out += " reused=" + std::string(response.reused ? "1" : "0");
  out += " decoded=" + std::string(response.decoded ? "1" : "0");
  out += " encoding=" + Escape(response.content_encoding);
  const auto* content_type = response.head.headers.Get("Content-Type");
  out += " content_type=" + Escape(content_type ? std::string_view(*content_type) : std::string_view());
  const auto* location = response.head.headers.Get("Location");
  out += " location=" + Escape(location ? std::string_view(*location) : std::string_view());
  if (HasArg(args, "--timings")) {
    out += " dns_us=" + std::to_string(response.timings.dns.count());
    out += " tcp_us=" + std::to_string(response.timings.tcp.count());
    out += " tls_us=" + std::to_string(response.timings.tls.count());
    out += " ttfb_us=" + std::to_string(response.timings.ttfb.count());
    out += " total_us=" + std::to_string(response.timings.total.count());
  }
  out += "\n";
  if (HasArg(args, "--show-body")) {
    out += "BODY:";
    out += Escape(response.body);
    out += "\n";
  }
  *ok = true;
  *output = std::move(out);
  co_return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
  auto loop = uvpp::Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create loop\n");
    return 1;
  }
  bool ok = false;
  std::string output;
  int code = 0;
  UVPP_GO(loop.get(), [](uvpp::Loop* l, std::vector<std::string> a, bool* ok_out,
                          std::string* out, int* code_out) -> uvpp::Task<void> {
    (void)l;
    int rc = co_await Run(std::move(a), ok_out, out);
    *code_out = rc;
    if (uvpp::Loop::Current()) uvpp::Loop::Current()->Stop();
  }(loop.get(), std::move(args), &ok, &output, &code));
  loop->Run();
  std::fputs(output.c_str(), stdout);
  return ok ? 0 : 2;
}