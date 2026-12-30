// uvpp - minimal HTTP/1.1 request helper for LAN gateway control.
//
// SPDX-License-Identifier: MIT

#include "nat_http.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/tcp_stream.h>

#include <cctype>
#include <charconv>
#include <memory>

namespace uvpp::nat::detail {
namespace {

std::string Lower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
          text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

Result<std::size_t> ParseContentLength(std::string_view value) {
  std::size_t out = 0;
  const auto* first = value.data();
  const auto* last = value.data() + value.size();
  const auto parsed = std::from_chars(first, last, out);
  if (parsed.ec != std::errc() || parsed.ptr != last) {
    return Error(UV_EPROTO);
  }
  return out;
}

}  // namespace

Task<Result<http_reply>> HttpRequest(Loop* loop, const Url& url, std::string_view method,
                                     std::string_view extra_headers, std::string_view body,
                                     std::size_t max_bytes, CancelToken token) {
  if (loop == nullptr) {
    co_return Error(UV_EINVAL);
  }
  if (url.scheme != "http") {
    co_return Error(UV_ENOTSUP);
  }
  const std::string authority = url.host + ":" + std::to_string(url.EffectivePort());
  const Endpoint remote = Endpoint::FromString(authority.c_str(), 0);
  if (!remote.valid()) {
    co_return Error(UV_EINVAL);
  }
  int rc = 0;
  auto tcp = Tcp::Create(loop, &rc);
  if (!tcp) {
    co_return Error(rc);
  }
  auto done = std::make_shared<Channel<int>>(1);
  std::weak_ptr<Channel<int>> weak_done = done;
  rc = tcp->Connect(remote, [weak_done](int status) {
    if (auto channel = weak_done.lock()) {
      (void)channel->TrySend(status);
    }
  });
  if (rc < 0) {
    co_return Error(rc);
  }
  Result<int> status = co_await done->Recv(token);
  if (!status) {
    co_return Error(status.error());
  }
  if (*status != 0) {
    co_return Error(*status != 0 ? *status : UV_ECONNREFUSED);
  }
  auto stream = TcpStream::Create(tcp);
  std::string request;
  request.reserve(256 + extra_headers.size() + body.size());
  request += method.empty() ? "GET" : std::string(method);
  request += " ";
  request += url.Target();
  request += " HTTP/1.1\r\nHost: ";
  request += url.Authority();
  request += "\r\n";
  if (!extra_headers.empty()) {
    request += extra_headers;
    if (extra_headers.back() != '\n') {
      request += "\r\n";
    }
  }
  if (!body.empty() || method == "POST") {
    request += "Content-Length: ";
    request += std::to_string(body.size());
    request += "\r\n";
  }
  request += "Connection: close\r\nUser-Agent: uvpp-nat/1.0\r\n\r\n";
  if (!body.empty()) {
    request += body;
  }
  auto written = co_await stream->Write(request, token);
  if (!written) {
    co_return Error(written.error());
  }
  auto header = co_await stream->ReadUntil("\r\n\r\n", 16 * 1024, token);
  if (!header) {
    co_return Error(header.error());
  }
  const std::size_t line_end = (*header).find('\n');
  if (line_end == std::string::npos) {
    co_return Error(UV_EPROTO);
  }
  const std::string status_line = Trim(std::string_view(*header).substr(0, line_end));
  const std::size_t first_space = status_line.find(' ');
  if (first_space == std::string::npos || status_line.compare(0, 5, "HTTP/") != 0) {
    co_return Error(UV_EPROTO);
  }
  const std::string_view rest = std::string_view(status_line).substr(first_space + 1);
  if (rest.size() < 3 || std::isdigit(static_cast<unsigned char>(rest[0])) == 0 ||
      std::isdigit(static_cast<unsigned char>(rest[1])) == 0 ||
      std::isdigit(static_cast<unsigned char>(rest[2])) == 0) {
    co_return Error(UV_EPROTO);
  }
  http_reply reply;
  reply.status_code = (rest[0] - '0') * 100 + (rest[1] - '0') * 10 + (rest[2] - '0');

  std::size_t content_length = 0;
  bool have_length = false;
  bool chunked = false;
  std::size_t pos = line_end + 1;
  while (pos < header->size()) {
    const std::size_t next = header->find('\n', pos);
    if (next == std::string::npos) {
      break;
    }
    const std::string line = Trim(std::string_view(*header).substr(pos, next - pos));
    pos = next + 1;
    if (line.empty()) {
      break;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key = Lower(Trim(std::string_view(line).substr(0, colon)));
    const std::string value = Trim(std::string_view(line).substr(colon + 1));
    if (key == "content-length") {
      auto parsed = ParseContentLength(value);
      if (!parsed) {
        co_return Error(parsed.error());
      }
      content_length = *parsed;
      have_length = true;
    } else if (key == "transfer-encoding" && Lower(value).find("chunked") != std::string::npos) {
      chunked = true;
    }
  }
  if (chunked) {
    co_return Error(UV_ENOTSUP);
  }
  if (have_length) {
    if (content_length > max_bytes) {
      co_return Error(UV_EMSGSIZE);
    }
    if (content_length == 0) {
      co_return reply;
    }
    auto parsed_body = co_await stream->ReadExactly(content_length, token);
    if (!parsed_body) {
      co_return Error(parsed_body.error());
    }
    reply.body = std::move(*parsed_body);
    co_return reply;
  }
  std::string response_body;
  for (;;) {
    auto chunk = co_await stream->ReadAtMost(8192, token);
    if (!chunk) {
      if (chunk.error() == UV_EOF) {
        break;
      }
      co_return Error(chunk.error());
    }
    if (response_body.size() + chunk->size() > max_bytes) {
      co_return Error(UV_EMSGSIZE);
    }
    response_body.append(*chunk);
  }
  reply.body = std::move(response_body);
  co_return reply;
}

}  // namespace uvpp::nat::detail
