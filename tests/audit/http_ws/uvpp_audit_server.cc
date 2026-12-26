// Standalone uvpp HTTP/HTTPS + WebSocket audit server.
// SPDX-License-Identifier: MIT
//
// This binary is audit infrastructure, not a product feature: it exposes only
// ordinary http::Server routes so the Python audit driver can exercise the
// library without relying on the self-contained examples.

#include <uvpp/uvpp.h>
#include <uvpp/web/http_content.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <cctype>
#include <csignal>
#include <string>
#include <string_view>
#include <vector>

using namespace std::chrono_literals;

namespace uvpp_audit {

/// JSON string escaping for the access log. Only the characters that must be
/// escaped are touched; the values are peer/target/error strings, which come off
/// the wire and therefore must never be pasted raw into a log line.
std::string JsonEscape(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (const char c : in) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out.push_back(c);
        }
    }
  }
  return out;
}

std::string PercentDecode(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      int a = hex(in[i + 1]);
      int b = hex(in[i + 2]);
      if (a >= 0 && b >= 0) {
        out.push_back(static_cast<char>((a << 4) | b));
        i += 2;
        continue;
      }
    }
    out.push_back(in[i]);
  }
  return out;
}

std::string QueryValue(std::string_view query, std::string_view key) {
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view part = query.substr(start, amp == std::string_view::npos ? std::string_view::npos : amp - start);
    const std::size_t eq = part.find('=');
    if (eq != std::string_view::npos && part.substr(0, eq) == key) {
      return PercentDecode(part.substr(eq + 1));
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  return {};
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return {};
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

const std::string& ArgValue(const std::vector<std::string>& args, const std::string& name) {
  static const std::string empty;
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == name) return args[i + 1];
  }
  return empty;
}

bool HasArg(const std::vector<std::string>& args, const std::string& name) {
  for (const auto& a : args) {
    if (a == name) return true;
  }
  return false;
}

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Task;
using uvpp::http::ContentOptions;
using uvpp::http::RequestContext;
using uvpp::http::Response;
using uvpp::http::Server;
using uvpp::http::AccessRecord;
using uvpp::http::ServerOptions;
using uvpp::http::ServerStats;
using uvpp::http::ServeContent;

Task<void> Run(std::vector<std::string> args) {
  Loop* loop = Loop::Current();
  ServerOptions options;
  options.server_header = "uvpp-audit";
  const std::string& idle = ArgValue(args, "--idle-ms");
  if (!idle.empty()) options.idle_timeout = std::chrono::milliseconds(std::stoll(idle));
  const std::string& body_timeout = ArgValue(args, "--body-timeout-ms");
  if (!body_timeout.empty()) options.body_timeout = std::chrono::milliseconds(std::stoll(body_timeout));
  const std::string& max_connections = ArgValue(args, "--max-connections");
  if (!max_connections.empty()) options.max_connections = std::stoull(max_connections);
  const std::string& max_requests = ArgValue(args, "--max-requests");
  if (!max_requests.empty()) options.max_requests_per_connection = std::stoull(max_requests);
  if (HasArg(args, "--no-keepalive-header")) options.advertise_keep_alive = false;
  const std::string& max_body = ArgValue(args, "--max-body");
  if (!max_body.empty()) options.limits.max_body_bytes = std::stoull(max_body);
  const std::string& max_chunk = ArgValue(args, "--max-chunk");
  if (!max_chunk.empty()) options.limits.max_chunk_bytes = std::stoull(max_chunk);
  const std::string& max_head = ArgValue(args, "--max-head");
  if (!max_head.empty()) options.limits.max_head_bytes = std::stoull(max_head);
  if (HasArg(args, "--compress")) options.compression.enabled = true;
  const std::string& max_conn_rate = ArgValue(args, "--max-new-connections");
  if (!max_conn_rate.empty()) options.max_new_connections_per_second = std::stoull(max_conn_rate);
  {
    const std::string& origins = ArgValue(args, "--ws-origins");
    if (!origins.empty()) {
      std::size_t start = 0;
      while (start <= origins.size()) {
        const std::size_t comma = origins.find(',', start);
        const std::string item = origins.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!item.empty()) options.websocket_options.allowed_origins.push_back(item);
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
    }
    const std::string& ws_max = ArgValue(args, "--ws-max-msg");
    if (!ws_max.empty()) options.websocket_options.max_message_bytes = std::stoull(ws_max);
    const std::string& ws_frag = ArgValue(args, "--ws-fragment");
    if (!ws_frag.empty()) options.websocket_options.send_fragment_bytes = std::stoull(ws_frag);
    const std::string& ws_msgs = ArgValue(args, "--ws-max-messages");
    if (!ws_msgs.empty()) options.websocket_options.max_messages = std::stoull(ws_msgs);
    const std::string& ws_life = ArgValue(args, "--ws-max-lifetime-ms");
    if (!ws_life.empty()) options.websocket_options.max_lifetime = std::chrono::milliseconds(std::stoll(ws_life));
    const std::string& hb_int = ArgValue(args, "--ws-heartbeat-interval-ms");
    if (!hb_int.empty()) options.websocket_options.heartbeat_interval = std::chrono::milliseconds(std::stoll(hb_int));
    const std::string& hb_to = ArgValue(args, "--ws-heartbeat-timeout-ms");
    if (!hb_to.empty()) options.websocket_options.heartbeat_timeout = std::chrono::milliseconds(std::stoll(hb_to));
    if (HasArg(args, "--ws-heartbeat-log")) {
      options.websocket_options.on_heartbeat_timeout = []() {
        std::fprintf(stderr, "WS_HEARTBEAT_TIMEOUT\n");
        std::fflush(stderr);
      };
    }
    if (HasArg(args, "--ws-log-close")) {
      ::setenv("UVPP_AUDIT_WS_LOG_CLOSE", "1", 1);
    }
  }

  std::shared_ptr<uvpp::TlsContext> audit_tls_context;
  std::string audit_cert_path = ArgValue(args, "--tls-cert");
  std::string audit_key_path = ArgValue(args, "--tls-key");
#if defined(UVPP_HAS_TLS)
  if (!audit_cert_path.empty() || !audit_key_path.empty()) {
    std::string cert = ReadFile(audit_cert_path);
    std::string key = ReadFile(audit_key_path);
    if (cert.empty() || key.empty()) {
      std::fprintf(stderr, "tls cert/key read failed\n");
      loop->Stop();
      co_return;
    }
    uvpp::TlsOptions tls_options;
    tls_options.role = uvpp::TlsRole::kServer;
    tls_options.verify_peer = false;
    tls_options.alpn_protocols = {"http/1.1"};
    const std::string& hs_timeout = ArgValue(args, "--tls-handshake-timeout-ms");
    if (!hs_timeout.empty()) tls_options.handshake_timeout = std::chrono::milliseconds(std::stoll(hs_timeout));
    const std::string& session_timeout = ArgValue(args, "--tls-session-timeout");
    if (!session_timeout.empty()) tls_options.session_timeout_seconds = static_cast<std::uint32_t>(std::stoul(session_timeout));
    const std::string& client_ca = ArgValue(args, "--tls-client-ca");
    if (!client_ca.empty()) {
      tls_options.verify_peer = true;
      tls_options.require_client_certificate = true;
    }
    int tls_error = 0;
    auto tls = uvpp::TlsContext::Create(tls_options, &tls_error);
    if (!tls) {
      std::fprintf(stderr, "tls context failed: %d\n", tls_error);
      loop->Stop();
      co_return;
    }
    int rc = tls->UseCertificatePem(cert, key);
    if (rc != 0) {
      std::fprintf(stderr, "tls cert load failed: %d\n", rc);
      loop->Stop();
      co_return;
    }
    if (!client_ca.empty()) {
      const int added = tls->AddTrustedCertificatePem(ReadFile(client_ca));
      if (added <= 0) {
        std::fprintf(stderr, "tls client ca load failed: %d\n", added);
        loop->Stop();
        co_return;
      }
    }
    const std::string& cert2_path = ArgValue(args, "--tls-cert2");
    const std::string& key2_path = ArgValue(args, "--tls-key2");
    const std::string& sni_name = ArgValue(args, "--tls-sni");
    if (!cert2_path.empty() && !key2_path.empty() && !sni_name.empty()) {
      const int add_rc = tls->AddCertificatePem(sni_name, ReadFile(cert2_path), ReadFile(key2_path));
      if (add_rc != 0) {
        std::fprintf(stderr, "tls sni cert load failed: %d\n", add_rc);
        loop->Stop();
        co_return;
      }
    }
    audit_tls_context = tls;
    options.tls = std::move(tls);
  }
#endif

  const std::string& port_arg = ArgValue(args, "--port");
  const int port = port_arg.empty() ? 0 : std::stoi(port_arg);
  const Endpoint bind = HasArg(args, "--ipv6")
                            ? Endpoint::AnyIpv6(static_cast<std::uint16_t>(port))
                            : Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port));
  // R-17：结构化访问日志。写成 JSON Lines，一行一条，字段固定，便于审计脚本
  // 逐条断言；计数器始终存在（`/stats`），日志文件按需开启。
  const std::string& access_log_path = ArgValue(args, "--access-log");
  if (!access_log_path.empty()) {
    auto sink = std::make_shared<std::ofstream>(access_log_path, std::ios::trunc);
    if (!*sink) {
      std::fprintf(stderr, "ACCESS_LOG_OPEN_FAILED %s\n", access_log_path.c_str());
      co_return;
    }
    options.access_log = [sink](const AccessRecord& r) {
      std::string line = "{\"peer\":\"" + JsonEscape(r.peer) + "\",\"method\":\"" +
                         JsonEscape(r.method) + "\",\"target\":\"" + JsonEscape(r.target) +
                         "\",\"status\":" + std::to_string(r.status) +
                         ",\"body_bytes\":" + std::to_string(r.body_bytes) +
                         ",\"duration_us\":" + std::to_string(r.duration.count()) +
                         ",\"request_index\":" + std::to_string(r.request_index) +
                         ",\"keep_alive\":" + (r.keep_alive ? "true" : "false") +
                         ",\"websocket\":" + (r.websocket ? "true" : "false") +
                         ",\"error\":\"" + JsonEscape(r.error != nullptr ? r.error : "") +
                         "\"}\n";
      (*sink) << line;
      sink->flush();
    };
  }
  if (HasArg(args, "--log-requests")) options.log_requests = true;

  auto listened = Server::Listen(loop, bind, std::move(options));
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    loop->Stop();
    co_return;
  }
  std::shared_ptr<Server> server = *listened;

  // 计数器快照（R-17 的“计数”一半）。同一 loop 线程读，值自洽。
  std::weak_ptr<Server> weak_server = server;
  server->OnGet("/stats", [weak_server](RequestContext& ctx) -> Task<void> {
    std::shared_ptr<Server> alive = weak_server.lock();
    if (!alive) {
      co_await ctx.Respond(503, "gone");
      co_return;
    }
    const ServerStats st = alive->stats();
    std::string body = "{\"connections\":" + std::to_string(st.connections) +
                       ",\"requests\":" + std::to_string(st.requests) +
                       ",\"responses_1xx\":" + std::to_string(st.responses_1xx) +
                       ",\"responses_2xx\":" + std::to_string(st.responses_2xx) +
                       ",\"responses_3xx\":" + std::to_string(st.responses_3xx) +
                       ",\"responses_4xx\":" + std::to_string(st.responses_4xx) +
                       ",\"responses_5xx\":" + std::to_string(st.responses_5xx) +
                       ",\"generated_4xx\":" + std::to_string(st.generated_4xx) +
                       ",\"generated_5xx\":" + std::to_string(st.generated_5xx) +
                       ",\"websocket_upgrades\":" + std::to_string(st.websocket_upgrades) +
                       ",\"body_bytes\":" + std::to_string(st.body_bytes) + "}";
    co_await ctx.RespondJson(200, body);
  });

  server->OnGet("/", [](RequestContext& ctx) -> Task<void> {
    ContentOptions content;
    content.last_modified = 1700000000;  // 2023-11-14T22:13:20Z, fixed for repeatable audits
    content.cache_control = "public, max-age=60";
    auto result = co_await ServeContent(ctx, "uvpp-audit\n", content);
    (void)result;
  });
  server->OnHead("/head", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 200;
    head.headers.Set("Content-Length", "5");
    head.headers.Set("Content-Type", "text/plain");
    co_await ctx.Respond(head, "");
  });
  server->OnPost("/echo", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, ctx.body(), "application/octet-stream");
  });
  server->OnPut("/echo", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, ctx.body(), "application/octet-stream");
  });
  server->OnPost("/trailers", [](RequestContext& ctx) -> Task<void> {
    std::string body;
    for (const auto& entry : ctx.trailers().entries()) {
      if (!body.empty()) body += "|";
      body += entry.name;
      body += "=";
      body += entry.value;
    }
    co_await ctx.Respond(200, body);
  });
  server->OnGet("/stream", [](RequestContext& ctx) -> Task<void> {
    auto head = co_await ctx.WriteHead(200, "text/plain");
    if (!head) co_return;
    for (const std::string_view piece : {"one ", "two ", "three\n"}) {
      auto wrote = co_await ctx.connection().WriteBody(piece);
      if (!wrote) co_return;
    }
    co_await ctx.connection().EndBody();
  });
  server->OnGet("/large", [](RequestContext& ctx) -> Task<void> {
    static const std::string payload(1024 * 1024, 'x');
    // Derived once: an empty `etag` makes ServeContent() hash the whole
    // representation on every request, which is 1 MiB of FNV per Range hit.
    static const std::string tag = uvpp::http::MakeETag(payload);
    ContentOptions content;
    content.content_type = "application/octet-stream";
    content.etag = tag;
    content.last_modified = 1700000000;
    auto result = co_await ServeContent(ctx, payload, content);
    (void)result;
  });
  // Streaming 100 MiB with backpressure (R-01): the handler blocks on the stream
  // watermark instead of buffering, so a 1 KB/s reader must not grow server RSS.
  server->OnGet("/huge", [](RequestContext& ctx) -> Task<void> {
    std::uint64_t total = 100ull * 1024 * 1024;
    const std::string requested = QueryValue(ctx.query(), "bytes");
    if (!requested.empty()) {
      try {
        total = std::stoull(requested);
      } catch (...) {
        total = 100ull * 1024 * 1024;
      }
    }
    auto head = co_await ctx.WriteHead(200, "application/octet-stream");
    if (!head) co_return;
    const std::string piece(64 * 1024, 'h');
    std::uint64_t sent = 0;
    while (sent < total) {
      const std::size_t take =
          static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), total - sent));
      auto wrote = co_await ctx.connection().WriteBody(std::string_view(piece.data(), take));
      if (!wrote) co_return;
      sent += take;
    }
    co_await ctx.connection().EndBody();
  });
  server->OnGet("/stream-range", [](RequestContext& ctx) -> Task<void> {
    std::uint64_t total = 64ull * 1024 * 1024;
    const std::string requested = QueryValue(ctx.query(), "bytes");
    if (!requested.empty()) {
      try {
        total = std::stoull(requested);
      } catch (...) {
        total = 64ull * 1024 * 1024;
      }
    }
    std::uint64_t start = 0;
    std::uint64_t end = total == 0 ? 0 : total - 1;
    int status = 200;
    const std::string* range = ctx.request().headers.Get("Range");
    if (range != nullptr && range->rfind("bytes=", 0) == 0) {
      const std::string_view spec(*range);
      const std::size_t dash = spec.find('-', 6);
      if (dash != std::string_view::npos) {
        try {
          const std::string s_start(spec.substr(6, dash - 6));
          const std::string s_end(spec.substr(dash + 1));
          if (!s_start.empty()) start = std::stoull(s_start);
          if (!s_end.empty()) end = std::stoull(s_end);
          else end = total == 0 ? 0 : total - 1;
          if (total == 0 || start >= total) {
            Response bad;
            bad.status = 416;
            bad.reason = "Range Not Satisfiable";
            bad.headers.Set("Content-Range", "bytes */" + std::to_string(total));
            bad.headers.Set("Content-Length", "0");
            bad.headers.Set("Connection", "close");
            co_await ctx.WriteResponseHead(bad);
            co_return;
          }
          if (end >= total) end = total - 1;
          if (end < start) end = start;
          status = 206;
        } catch (...) {
          status = 200;
          start = 0;
          end = total == 0 ? 0 : total - 1;
        }
      }
    }
    const std::uint64_t length = end >= start ? end - start + 1 : 0;
    Response head;
    head.status = status;
    head.reason = uvpp::http::StatusText(status);
    head.headers.Set("Content-Type", "application/octet-stream");
    head.headers.Set("Accept-Ranges", "bytes");
    head.headers.Set("Content-Length", std::to_string(length));
    if (status == 206) {
      head.headers.Set("Content-Range", "bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(total));
    }
    auto wrote_head = co_await ctx.WriteResponseHead(head);
    if (!wrote_head) co_return;
    const std::string piece(64 * 1024, 'r');
    std::uint64_t sent = 0;
    while (sent < length) {
      const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(piece.size(), length - sent));
      auto wrote = co_await ctx.connection().WriteBody(std::string_view(piece.data(), take));
      if (!wrote) co_return;
      sent += take;
    }
    co_await ctx.connection().EndBody();
  });
  server->OnPost("/reload-cert", [audit_tls_context, audit_cert_path, audit_key_path](RequestContext& ctx) -> Task<void> {
    if (!audit_tls_context) {
      co_await ctx.Respond(503, "no tls");
      co_return;
    }
    const std::string cert = ReadFile(audit_cert_path);
    const std::string key = ReadFile(audit_key_path);
    const int rc = audit_tls_context->UseCertificatePem(cert, key);
    // Keep the body alive across the suspended Respond coroutine; a temporary
    // std::string bound to string_view would dangle while bytes are flushed.
    std::string body = rc == 0 ? "reloaded" : ("reload-failed rc=" + std::to_string(rc));
    co_await ctx.Respond(rc == 0 ? 200 : 500, body);
  });
  server->OnGet("/dupe", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 200;
    head.headers.Add("Set-Cookie", "a=1; Path=/");
    head.headers.Add("Set-Cookie", "b=2; Path=/");
    head.headers.Add("X-List", "one");
    head.headers.Add("X-List", "two");
    head.headers.Set("Content-Type", "text/plain");
    co_await ctx.Respond(head, "dupe-ok");
  });
  server->OnGet("/compressible", [](RequestContext& ctx) -> Task<void> {
    std::string body;
    body.reserve(4096);
    for (int i = 0; i < 256; ++i) body += "uvpp compressible line 0123456789abcdef\n";
    co_await ctx.Respond(200, body, "text/plain; charset=utf-8");
  });
  server->OnGet("/go", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 302;
    head.headers.Set("Location", QueryValue(ctx.query(), "url"));
    co_await ctx.Respond(head, "");
  });
  server->OnAny("/any", [](RequestContext& ctx) -> Task<void> {
    std::string body = std::string(ctx.request().method_text) + ":" + std::string(ctx.body());
    co_await ctx.Respond(200, body);
  });
  server->OnGet("/request", [](RequestContext& ctx) -> Task<void> {
    co_await ctx.Respond(200, ctx.request().target);
  });
  server->OnGet("/header", [](RequestContext& ctx) -> Task<void> {
    const std::string value = QueryValue(ctx.query(), "value");
    Response head;
    head.status = 200;
    head.headers.Set("X-Echo", value);
    auto result = co_await ctx.Respond(head, "header-ok");
    if (!result && !ctx.responded()) {
      Response err;
      err.status = 400;
      co_await ctx.Respond(err, "invalid-header");
    }
  });
  server->OnAny("/redirect", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 302;
    head.headers.Set("Location", "/");
    co_await ctx.Respond(head, "");
  });
  server->OnAny("/redirect/*", [](RequestContext& ctx) -> Task<void> {
    const std::string_view path = ctx.path();
    const std::string_view suffix = path.substr(std::string_view("/redirect/").size());
    int status = 302;
    try {
      status = std::stoi(std::string(suffix));
    } catch (...) {
      status = 302;
    }
    Response head;
    head.status = status;
    head.headers.Set("Location", "/any");
    co_await ctx.Respond(head, "");
  });
  server->OnGet("/loop", [](RequestContext& ctx) -> Task<void> {
    Response head;
    head.status = 302;
    head.headers.Set("Location", "/loop");
    co_await ctx.Respond(head, "");
  });
  server->OnGet("/status/*", [](RequestContext& ctx) -> Task<void> {
    const std::string_view path = ctx.path();
    const std::string_view suffix = path.substr(std::string_view("/status/").size());
    int status = 200;
    try {
      status = std::stoi(std::string(suffix));
    } catch (...) {
      status = 500;
    }
    Response head;
    head.status = status;
    if (status == 302) head.headers.Set("Location", "/");
    if (status == 204 || status == 304 || status == 101 || (status >= 100 && status < 200)) {
      co_await ctx.Respond(head, "");
      co_return;
    }
    co_await ctx.Respond(head, "status-body");
  });
  auto echo = [](RequestContext& ctx,
                 std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
    (void)ctx;
    for (;;) {
      auto message = co_await socket->ReadMessage();
      if (!message) {
        if (std::getenv("UVPP_AUDIT_WS_LOG_CLOSE") != nullptr) {
          std::fprintf(stderr, "WS_ECHO_END error=%d close_code=%u\n", message.error(),
                       static_cast<unsigned>(socket->close_code()));
          std::fflush(stderr);
        }
        co_return;
      }
      if ((*message).opcode == uvpp::ws::Opcode::kClose) co_return;
      if (!(co_await socket->WriteMessage((*message).opcode, (*message).payload))) co_return;
    }
  };
  // Two concurrent senders on one connection (W-33): every frame the client
  // receives must be one whole message, never two payloads interleaved.
  auto sender = [](std::shared_ptr<uvpp::ws::Connection> socket, char fill) -> Task<void> {
    std::string payload(8192, fill);
    for (int i = 0; i < 40; ++i) {
      auto wrote = co_await socket->WriteMessage(uvpp::ws::Opcode::kBinary, payload);
      if (!wrote) co_return;
    }
  };
  auto multi = [sender](RequestContext& ctx,
                        std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
    (void)ctx;
    uvpp::TaskGroup group(uvpp::Loop::Current());
    group.Spawn(sender(socket, 'A'));
    group.Spawn(sender(socket, 'B'));
    auto waited = co_await group;
    (void)waited;
    for (;;) {
      auto message = co_await socket->ReadMessage();
      if (!message || (*message).opcode == uvpp::ws::Opcode::kClose) co_return;
    }
  };
  server->OnWebSocket("/ws-multi", multi);
  server->OnWebSocket("/ws", echo);
  // Autobahn's fuzzing client connects to the base URL ("/") for /runCase.
  server->OnWebSocket("/", echo);

  std::printf("READY %d\n", static_cast<int>(server->local_endpoint().port()));
  std::fflush(stdout);
  co_await server->Serve();
}

}  // namespace uvpp_audit

int main(int argc, char** argv) {
#if defined(SIGPIPE)
  std::signal(SIGPIPE, SIG_IGN);
#endif
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
  auto loop = uvpp::Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create loop\n");
    return 1;
  }
  UVPP_GO(loop.get(), [](uvpp::Loop* l, std::vector<std::string> a) -> uvpp::Task<void> {
    (void)l;
    co_await uvpp_audit::Run(std::move(a));
  }(loop.get(), std::move(args)));
  loop->Run();
  return 0;
}