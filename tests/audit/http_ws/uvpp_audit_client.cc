// CLI driver around uvpp::http::Client for the HTTP/WS/TLS audit.
// SPDX-License-Identifier: MIT

#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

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

  if (HasArg(args, "--ws-send")) {
    auto ws_created = uvpp::ws::Client::Create(loop);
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
    options.tls_context = std::move(tls);
  }
#endif

  auto created = uvpp::http::Client::Create(loop, options);
  if (!created) {
    *ok = false;
    *output = "RESULT error=" + std::to_string(created.error()) + "\n";
    co_return 1;
  }
  auto client = std::move(*created);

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