// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http.h>

#include <uv.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>

namespace uvpp {

namespace http {

namespace {

bool IsTokenChar(unsigned char c) {
  if (std::isalnum(c) != 0) return true;
  switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
      return true;
    default:
      return false;
  }
}

bool IsToken(std::string_view text) {
  if (text.empty()) return false;
  for (char c : text) {
    if (!IsTokenChar(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

bool IsFieldValue(std::string_view text) {
  for (char c : text) {
    const auto value = static_cast<unsigned char>(c);
    if (value == '\r' || value == '\n' || value == 0) return false;
    if (value < 0x20 && value != '\t') return false;
    if (value == 0x7f) return false;
  }
  return true;
}

int ParseLength(std::string_view text, std::uint64_t* out) {
  text = Trim(text);
  if (text.empty()) return UV_EPROTO;
  std::uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return UV_EPROTO;
    const auto digit = static_cast<std::uint64_t>(c - '0');
    if (value > (UINT64_MAX - digit) / 10) return UV_EPROTO;
    value = value * 10 + digit;
  }
  *out = value;
  return 0;
}

std::string Hex(std::uint64_t value) {
  char buffer[17];
  std::snprintf(buffer, sizeof buffer, "%llx", static_cast<unsigned long long>(value));
  return std::string(buffer);
}

}  // namespace

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
  return text;
}

bool IEquals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ContainsToken(std::string_view list, std::string_view token) {
  std::size_t start = 0;
  while (start <= list.size()) {
    const std::size_t comma = list.find(',', start);
    const std::size_t end = comma == std::string_view::npos ? list.size() : comma;
    if (IEquals(Trim(list.substr(start, end - start)), token)) return true;
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return false;
}

void Headers::Add(std::string name, std::string value) {
  entries_.push_back(Header{std::move(name), std::move(value)});
}

void Headers::Set(std::string_view name, std::string_view value) {
  Remove(name);
  entries_.push_back(Header{std::string(name), std::string(value)});
}

bool Headers::Has(std::string_view name) const { return Get(name) != nullptr; }

std::size_t Headers::Count(std::string_view name) const {
  std::size_t count = 0;
  for (const Header& entry : entries_) {
    if (IEquals(entry.name, name)) ++count;
  }
  return count;
}

const std::string* Headers::Get(std::string_view name) const {
  for (const Header& entry : entries_) {
    if (IEquals(entry.name, name)) return &entry.value;
  }
  return nullptr;
}

std::vector<std::string> Headers::GetAll(std::string_view name) const {
  std::vector<std::string> values;
  for (const Header& entry : entries_) {
    if (IEquals(entry.name, name)) values.push_back(entry.value);
  }
  return values;
}

std::string Headers::GetJoined(std::string_view name, std::string_view separator) const {
  const std::vector<std::string> values = GetAll(name);
  std::string joined;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) joined += separator;
    joined += values[i];
  }
  return joined;
}

bool IsHopByHopHeader(std::string_view name) {
  static constexpr std::string_view kHopByHop[] = {
      "connection",        "keep-alive", "proxy-connection", "proxy-authenticate",
      "proxy-authorization", "te",       "trailer",          "transfer-encoding",
      "upgrade",
  };
  for (std::string_view candidate : kHopByHop) {
    if (IEquals(name, candidate)) return true;
  }
  return false;
}

bool IsHopByHopHeader(const Headers& headers, std::string_view name) {
  if (IsHopByHopHeader(name)) return true;
  return ContainsToken(headers.GetJoined("Connection"), name);
}

Result<std::string> PercentDecode(std::string_view text) {
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      out.push_back(text[i]);
      continue;
    }
    if (i + 2 >= text.size()) return Error(UV_EPROTO);
    const int hi = hex(text[i + 1]);
    const int lo = hex(text[i + 2]);
    if (hi < 0 || lo < 0) return Error(UV_EPROTO);
    const int value = (hi << 4) | lo;
    if (value == 0) return Error(UV_EPROTO);
    out.push_back(static_cast<char>(value));
    i += 2;
  }
  return out;
}

void Headers::Remove(std::string_view name) {
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [name](const Header& entry) { return IEquals(entry.name, name); }),
                 entries_.end());
}

const char* MethodText(Method method) {
  switch (method) {
    case Method::kGet: return "GET";
    case Method::kHead: return "HEAD";
    case Method::kPost: return "POST";
    case Method::kPut: return "PUT";
    case Method::kDelete: return "DELETE";
    case Method::kConnect: return "CONNECT";
    case Method::kOptions: return "OPTIONS";
    case Method::kTrace: return "TRACE";
    case Method::kPatch: return "PATCH";
    case Method::kOther: return "";
  }
  return "";
}

Method MethodFromString(std::string_view text) {
  if (text == "GET") return Method::kGet;
  if (text == "HEAD") return Method::kHead;
  if (text == "POST") return Method::kPost;
  if (text == "PUT") return Method::kPut;
  if (text == "DELETE") return Method::kDelete;
  if (text == "CONNECT") return Method::kConnect;
  if (text == "OPTIONS") return Method::kOptions;
  if (text == "TRACE") return Method::kTrace;
  if (text == "PATCH") return Method::kPatch;
  return Method::kOther;
}

const char* StatusText(int status) {
  switch (status) {
    case 100: return "Continue";
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 307: return "Temporary Redirect";
    case 308: return "Permanent Redirect";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 414: return "URI Too Long";
    case 415: return "Unsupported Media Type";
    case 416: return "Range Not Satisfiable";
    case 426: return "Upgrade Required";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    case 505: return "HTTP Version Not Supported";
    default: return "";
  }
}

void Request::SetMethod(Method value) {
  method = value;
  method_text = MethodText(value);
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

struct Connection::Impl {
  Connection::ResponseObserver observer;
  std::uint64_t responses_written = 0;
  std::uint64_t body_bytes_written = 0;
  int last_status = 0;
  enum class Body { kNone, kLength, kChunked, kClose, kDone };
  enum class Write { kNone, kLength, kChunked, kClose };

  std::shared_ptr<Stream> stream;
  Limits limits;
  std::string buffer;
  /// Serialization target for the response head, reused across responses so that
  /// writing a head costs no allocation once the connection has warmed up.
  std::string head_buf;
  /// Reused for the request line. `std::string line;` inside `ReadRequest`
  /// allocated once per request: a request line is longer than the 15-byte SSO
  /// buffer, so "GET /path HTTP/1.1" meant a malloc and a free on every
  /// request, forever, to hold a hundred bytes that the parse immediately
  /// turned into views.
  std::string line_buf;
  Body body = Body::kNone;
  std::uint64_t remaining = 0;        // kLength
  std::uint64_t chunk_remaining = 0;  // kChunked
  Write write = Write::kNone;
  std::uint64_t write_remaining = 0;  // kLength
  std::uint64_t written = 0;
  bool keep_alive = true;
  bool body_pending = false;
  bool drain_poisoned = false;
  bool request_keep_alive = true;
  int request_minor_version = 1;
  Headers trailers;

  /// Pulls one more piece from the transport. `false` means the peer closed.
  Task<Result<bool>> Fill(CancelToken token) {
    auto chunk = co_await stream->Read(std::move(token));
    if (!chunk) {
      if (chunk.error() == UV_EOF) co_return false;
      co_return Error(chunk.error());
    }
    buffer.append(*chunk);
    co_return true;
  }

  /// Non-suspending line extraction: takes one complete line out of `buffer` if
  /// one is there and returns true. `false` means the caller has to `Fill` first.
  /// `rc` receives 0, or UV_EMSGSIZE when the line pushed the head past budget.
  ///
  /// This exists because `ReadLine` below is a coroutine, and a coroutine frame
  /// per header line was measurable (8-10 frames per request, most of them
  /// these). The header block wants the same behaviour without the frame.
  bool TryTakeLine(std::string* line, std::size_t budget, std::size_t* spent, int* rc) {
    const std::size_t newline = buffer.find('\n');
    if (newline == std::string::npos) return false;
    std::string_view text(buffer.data(), newline);
    if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
    line->assign(text.data(), text.size());
    *spent += newline + 1;
    if (*spent > budget) {
      *rc = UV_EMSGSIZE;
      return true;
    }
    buffer.erase(0, newline + 1);
    *rc = 0;
    return true;
  }

  /// One CRLF (or LF) terminated line out of the buffer, spending `budget`.
  Task<Result<void>> ReadLine(std::string* line, std::size_t budget, std::size_t* spent,
                              CancelToken token) {
    for (;;) {
      const std::size_t newline = buffer.find('\n');
      if (newline != std::string::npos) {
        std::string_view text(buffer.data(), newline);
        if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
        // `assign` reuses the string's existing buffer instead of building a
        // temporary and moving it in: no constructor churn per line, and no growth
        // once the first line has sized it.
        line->assign(text.data(), text.size());
        *spent += newline + 1;
        if (*spent > budget) co_return Error(UV_EMSGSIZE);
        buffer.erase(0, newline + 1);
        co_return Result<void>();
      }
      if (buffer.size() + *spent > budget) co_return Error(UV_EMSGSIZE);
      auto filled = co_await Fill(token);
      if (!filled) co_return Error(filled.error());
      if (!*filled) co_return Error(UV_EPROTO);  // head truncated
    }
  }

  int ParseRequestLine(const std::string& line, Request* request) {
    const std::size_t first = line.find(' ');
    if (first == std::string::npos) return UV_EPROTO;
    const std::size_t second = line.find(' ', first + 1);
    if (second == std::string::npos) return UV_EPROTO;

    const std::string_view method(line.data(), first);
    const std::string_view target(line.data() + first + 1, second - first - 1);
    const std::string_view version(line.data() + second + 1, line.size() - second - 1);

    if (!IsToken(method)) return UV_EPROTO;
    if (target.empty() || !IsFieldValue(target)) return UV_EPROTO;
    if (version.size() != 8 || version.substr(0, 7) != "HTTP/1.") return UV_EPROTO;
    if (version[7] != '0' && version[7] != '1') return UV_EPROTO;

    request->method_text = std::string(method);
    request->method = MethodFromString(method);
    request->target = std::string(target);
    request->minor_version = version[7] == '1' ? 1 : 0;
    return 0;
  }

  int ParseStatusLine(const std::string& line, Response* response) {
    const std::size_t first = line.find(' ');
    if (first == std::string::npos) return UV_EPROTO;
    const std::string_view version(line.data(), first);
    if (version.size() != 8 || version.substr(0, 7) != "HTTP/1.") return UV_EPROTO;
    if (version[7] != '0' && version[7] != '1') return UV_EPROTO;
    response->minor_version = version[7] == '1' ? 1 : 0;

    std::size_t code_begin = first + 1;
    while (code_begin < line.size() && line[code_begin] == ' ') ++code_begin;
    std::size_t code_end = code_begin;
    while (code_end < line.size() && line[code_end] >= '0' && line[code_end] <= '9') ++code_end;
    if (code_end - code_begin != 3) return UV_EPROTO;
    response->status = std::atoi(line.substr(code_begin, 3).c_str());
    if (response->status < 100 || response->status > 999) return UV_EPROTO;

    if (code_end < line.size()) {
      if (line[code_end] != ' ') return UV_EPROTO;
      response->reason = line.substr(code_end + 1);
    } else {
      response->reason.clear();
    }
    return 0;
  }

  Task<Result<void>> ReadHeaderBlock(Headers* headers, std::size_t* spent, CancelToken token) {
    // One line buffer for the whole block (it used to be a fresh string per
    // header, which allocated on the first `assign`), and one reservation for
    // the entry vector. A typical 1 KB request carries 4-6 fields, so this turns
    // ~10 allocations into 2.
    std::string line;
    headers->Reserve(limits.max_headers < 8 ? limits.max_headers : 8);
    for (;;) {
      int rc = 0;
      while (!TryTakeLine(&line, limits.max_head_bytes, spent, &rc)) {
        if (buffer.size() + *spent > limits.max_head_bytes) co_return Error(UV_EMSGSIZE);
        auto filled = co_await Fill(token);
        if (!filled) co_return Error(filled.error());
        if (!*filled) co_return Error(UV_EPROTO);  // head truncated
      }
      if (rc != 0) co_return Error(rc);
      if (line.empty()) co_return Result<void>();

      if (line[0] == ' ' || line[0] == '\t') co_return Error(UV_EPROTO);  // obs-fold

      const std::size_t colon = line.find(':');
      if (colon == std::string::npos) co_return Error(UV_EPROTO);
      const std::string_view name(line.data(), colon);
      if (!IsToken(name)) co_return Error(UV_EPROTO);
      const std::string_view value = Trim(std::string_view(line).substr(colon + 1));
      if (!IsFieldValue(value)) co_return Error(UV_EPROTO);

      headers->Add(std::string(name), std::string(value));
      if (headers->size() > limits.max_headers) co_return Error(UV_EMSGSIZE);
    }
  }

  /// RFC 9112 §6.3 with the smuggling defenses the audit task book requires:
  /// conflicting CL+TE is rejected in both directions, Transfer-Encoding must be
  /// exactly `chunked`, and a request without either has no body while a response
  /// without either is close-delimited.
  int SetupBody(const Headers& headers, bool is_request, int minor_version, int status,
                bool body_expected) {
    body = Body::kNone;
    body_pending = false;
    remaining = 0;
    chunk_remaining = 0;

    if (!body_expected) return 0;
    if ((status >= 100 && status < 200) || status == 204 || status == 304) return 0;

    const std::vector<std::string> transfers = headers.GetAll("Transfer-Encoding");
    const std::vector<std::string> lengths = headers.GetAll("Content-Length");
    if (!transfers.empty()) {
      if (!lengths.empty()) return UV_EPROTO;  // CL.TE / TE.CL smuggling
      if (transfers.size() != 1 || !IEquals(Trim(transfers[0]), "chunked")) return UV_EPROTO;
      if (minor_version == 0) return UV_EPROTO;  // chunked needs HTTP/1.1
      body = Body::kChunked;
      body_pending = true;
      return 0;
    }
    (void)is_request;
    if (!lengths.empty()) {
      std::uint64_t value = 0;
      for (const std::string& text : lengths) {
        std::uint64_t parsed = 0;
        const int rc = ParseLength(text, &parsed);
        if (rc != 0) return rc;
        if (value == 0) {
          value = parsed;
        } else if (value != parsed) {
          return UV_EPROTO;  // conflicting lengths
        }
      }
      if (value > 0) {
        body = Body::kLength;
        body_pending = true;
        remaining = value;
      }
      return 0;
    }

    if (is_request) return 0;
    body = Body::kClose;
    body_pending = true;
    return 0;
  }

  /// Reuse is a property of both heads and of the state between them: a head that
  /// asked for `close`, a close-delimited side, or a body we had to throw away all
  /// mean "no second message".
  void ApplyKeepAlive(const Headers& headers, int minor_version, bool from_write) {
    const std::string* connection = headers.Get("Connection");
    const bool close_token = connection != nullptr && ContainsToken(*connection, "close");
    const bool keep_token = connection != nullptr && ContainsToken(*connection, "keep-alive");
    bool reusable = minor_version == 0 ? (keep_token && !close_token) : !close_token;
    if (!from_write && body == Body::kClose) reusable = false;
    if (from_write && write == Write::kClose) reusable = false;
    if (drain_poisoned) reusable = false;
    keep_alive = reusable;
  }

  /// A head is only readable once the previous body is gone; leftovers are
  /// drained up to a bound, and a connection that had to be drained is not
  /// reused (the peer's framing is no longer trustworthy).
  Task<Result<void>> DrainBody(CancelToken token) {
    if (body == Body::kNone || body == Body::kDone) co_return Result<void>();
    std::string sink;
    std::size_t total = 0;
    // A drain that could not finish leaves the stream at an unknown offset: mark
    // it unusable *before* returning, so a caller that only looks at
    // `keep_alive()` cannot put a desynchronised connection back into a pool.
    auto poison = [this]() {
      drain_poisoned = true;
      keep_alive = false;
    };
    for (;;) {
      auto piece = co_await ReadBodyChunkImpl(&sink, token);
      if (!piece) {
        poison();
        co_return Error(piece.error());
      }
      if (*piece == 0) break;
      total += *piece;
      if (total > 64 * 1024) {
        poison();
        co_return Error(UV_EPROTO);
      }
    }
    poison();
    co_return Result<void>();
  }

  Task<Result<std::size_t>> ReadBodyChunkImpl(std::string* out, CancelToken token) {
    for (;;) {
      switch (body) {
        case Body::kNone:
        case Body::kDone:
          co_return std::size_t{0};

        case Body::kLength: {
          if (remaining == 0) {
            body = Body::kDone;
            body_pending = false;
            co_return std::size_t{0};
          }
          if (buffer.empty()) {
            auto filled = co_await Fill(token);
            if (!filled) co_return Error(filled.error());
            if (!*filled) co_return Error(UV_EPROTO);  // truncated body
            continue;
          }
          const auto take = static_cast<std::size_t>(
              std::min<std::uint64_t>({buffer.size(), remaining, limits.max_chunk_bytes}));
          out->assign(buffer.data(), take);
          buffer.erase(0, take);
          remaining -= take;
          if (remaining == 0) {
            body = Body::kDone;
            body_pending = false;
          }
          co_return take;
        }

        case Body::kClose: {
          if (buffer.empty()) {
            auto filled = co_await Fill(token);
            if (!filled) co_return Error(filled.error());
            if (!*filled) {
              body = Body::kDone;
              body_pending = false;
              keep_alive = false;
              co_return std::size_t{0};
            }
          }
          const auto take = std::min(buffer.size(), limits.max_chunk_bytes);
          out->assign(buffer.data(), take);
          buffer.erase(0, take);
          co_return take;
        }

        case Body::kChunked: {
          if (chunk_remaining == 0) {
            std::string line;
            std::size_t spent = 0;
            auto read = co_await ReadLine(&line, limits.max_head_bytes, &spent, token);
            if (!read) co_return Error(read.error());
            const std::size_t semicolon = line.find(';');  // chunk extensions are ignored
            const std::string_view size_text =
                std::string_view(line).substr(0, semicolon);
            std::uint64_t size = 0;
            if (size_text.empty() || size_text.size() > 16) co_return Error(UV_EPROTO);
            for (char c : size_text) {
              int digit = 0;
              if (c >= '0' && c <= '9') {
                digit = c - '0';
              } else if (c >= 'a' && c <= 'f') {
                digit = c - 'a' + 10;
              } else if (c >= 'A' && c <= 'F') {
                digit = c - 'A' + 10;
              } else {
                co_return Error(UV_EPROTO);
              }
              size = size * 16 + static_cast<std::uint64_t>(digit);
            }
            if (size > limits.max_chunk_bytes) co_return Error(UV_EMSGSIZE);  // H-56: 413
            if (size == 0) {
              // Trailer section: header lines until an empty one, then done.
              for (;;) {
                std::string trailer;
                std::size_t trailer_spent = 0;
                auto more = co_await ReadLine(&trailer, limits.max_head_bytes, &trailer_spent,
                                              token);
                if (!more) co_return Error(more.error());
                if (trailer.empty()) break;
                if (!trailer.empty() && (trailer[0] == ' ' || trailer[0] == '\t')) {
                  co_return Error(UV_EPROTO);  // obs-fold in trailers
                }
                const std::size_t colon = trailer.find(':');
                if (colon == std::string::npos) co_return Error(UV_EPROTO);
                const std::string_view name(trailer.data(), colon);
                if (!IsToken(name)) co_return Error(UV_EPROTO);
                const std::string_view value = Trim(std::string_view(trailer).substr(colon + 1));
                if (!IsFieldValue(value)) co_return Error(UV_EPROTO);
                trailers.Add(std::string(name), std::string(value));
                if (trailers.size() > limits.max_headers) co_return Error(UV_EMSGSIZE);
              }
              body = Body::kDone;
              body_pending = false;
              co_return std::size_t{0};
            }
            chunk_remaining = size;
          }

          if (buffer.empty()) {
            auto filled = co_await Fill(token);
            if (!filled) co_return Error(filled.error());
            if (!*filled) co_return Error(UV_EPROTO);
            continue;
          }

          const auto take = static_cast<std::size_t>(
              std::min<std::uint64_t>({buffer.size(), chunk_remaining, limits.max_chunk_bytes}));
          out->assign(buffer.data(), take);
          buffer.erase(0, take);
          chunk_remaining -= take;

          if (chunk_remaining == 0) {
            // Trailing CRLF of this chunk.
            while (buffer.size() < 2) {
              auto filled = co_await Fill(token);
              if (!filled) co_return Error(filled.error());
              if (!*filled) co_return Error(UV_EPROTO);
            }
            const std::size_t skip = buffer.compare(0, 2, "\r\n") == 0 ? 2 : 1;
            buffer.erase(0, skip);
          }
          co_return take;
        }
      }
      co_return Error(UV_EPROTO);
    }
  }
};

namespace {

std::string SerializeRequestHead(const Request& request,
                                 std::optional<std::uint64_t> implicit_length = std::nullopt) {
  std::string out;
  out.reserve(implicit_length ? 160 : 128);
  if (!request.method_text.empty()) {
    out += request.method_text;
  } else {
    out += MethodText(request.method);
  }
  out += ' ';
  out += request.target;
  out += " HTTP/1.";
  out += request.minor_version >= 1 ? '1' : '0';
  out += "\r\n";
  for (const Header& header : request.headers.entries()) {
    out += header.name;
    out += ": ";
    out += header.value;
    out += "\r\n";
  }
  if (implicit_length) {
    out += "Content-Length: ";
    out += std::to_string(*implicit_length);
    out += "\r\n";
  }
  out += "\r\n";
  return out;
}

std::string SerializeResponseHead(const Response& response) {
  std::string out;
  out.reserve(128);
  out += "HTTP/1.";
  out += response.minor_version >= 1 ? '1' : '0';
  out += ' ';
  out += std::to_string(response.status);
  const std::string reason =
      response.reason.empty() ? std::string(StatusText(response.status)) : response.reason;
  if (!reason.empty()) {
    out += ' ';
    out += reason;
  }
  out += "\r\n";
  for (const Header& header : response.headers.entries()) {
    out += header.name;
    out += ": ";
    out += header.value;
    out += "\r\n";
  }
  out += "\r\n";
  return out;
}

/// Decimal into `out` without allocating (`std::to_string` returns a fresh
/// string, and on the response path that allocation is per request).
void AppendDecimal(std::string& out, std::uint64_t value) {
  char buffer[20];
  int index = 20;
  do {
    buffer[--index] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0);
  out.append(buffer + index, static_cast<std::size_t>(20 - index));
}

/// Serializes `response` with `plan` applied, appending the lines the plan lists
/// after the caller's own headers. `out` keeps its capacity across calls, so a
/// steady-state server allocates nothing for the head at all.
void SerializeResponseHeadInto(const Response& response, const ResponseHeadPlan& plan,
                               std::string& out) {
  out.clear();
  // A four-line head fits comfortably in 128; a caller with a long header block
  // pays one growth instead of every response reserving too much.
  if (out.capacity() < 128) out.reserve(128);
  out += "HTTP/1.";
  out += plan.minor_version >= 1 ? '1' : '0';
  out += ' ';
  AppendDecimal(out, static_cast<std::uint64_t>(response.status));
  if (response.reason.empty()) {
    const std::string_view text = StatusText(response.status);
    if (!text.empty()) {
      out += ' ';
      out += text;
    }
  } else {
    out += ' ';
    out += response.reason;
  }
  out += "\r\n";
  for (const Header& header : response.headers.entries()) {
    out += header.name;
    out += ": ";
    out += header.value;
    out += "\r\n";
  }
  if (plan.add_content_length) {
    out += "Content-Length: ";
    AppendDecimal(out, plan.content_length);
    out += "\r\n";
  }
  if (plan.add_chunked) {
    out += "Transfer-Encoding: chunked\r\n";
  }
  if (plan.add_connection_close) {
    out += "Connection: close\r\n";
  } else if (plan.add_connection_keep_alive) {
    out += "Connection: keep-alive\r\n";
  }
  if (!plan.extra_server.empty()) {
    out += "Server: ";
    out += plan.extra_server;
    out += "\r\n";
  }
  if (!plan.extra_keep_alive.empty()) {
    out += "Keep-Alive: ";
    out += plan.extra_keep_alive;
    out += "\r\n";
  }
  if (!plan.extra_content_encoding.empty()) {
    out += "Content-Encoding: ";
    out += plan.extra_content_encoding;
    out += "\r\n";
  }
  if (!plan.extra_vary.empty()) {
    out += "Vary: ";
    out += plan.extra_vary;
    out += "\r\n";
  }
  out += "\r\n";
}

int ValidateHead(const Headers& headers) {
  for (const Header& header : headers.entries()) {
    if (!IsToken(header.name)) return UV_EINVAL;
    if (!IsFieldValue(header.value)) return UV_EINVAL;
  }
  return 0;
}

bool StatusAllowsBody(int status) {
  if (status < 200) return false;
  if (status == 204 || status == 304) return false;
  return true;
}

}  // namespace

bool IsValidHeaders(const Headers& headers) { return ValidateHead(headers) == 0; }

Connection::Connection() : impl_(std::make_unique<Impl>()) {}
Connection::~Connection() = default;

std::shared_ptr<Connection> Connection::Create(std::shared_ptr<Stream> stream, Limits limits,
                                              int* error, ResponseObserver observer) {
  if (stream == nullptr) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  // A start line plus one header must fit; anything smaller is a caller bug, not a
  // policy, so it is refused here instead of failing every parse.
  if (limits.max_head_bytes < 64 || limits.max_headers < 1 || limits.max_chunk_bytes < 1) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  auto connection = std::shared_ptr<Connection>(new Connection());
  connection->impl_->stream = std::move(stream);
  connection->impl_->limits = limits;
  connection->impl_->observer = std::move(observer);
  if (error != nullptr) *error = 0;
  return connection;
}

std::shared_ptr<Stream> Connection::stream() const { return impl_->stream; }

std::uint64_t Connection::responses_written() const noexcept { return impl_->responses_written; }
std::uint64_t Connection::body_bytes_written() const noexcept {
  return impl_->body_bytes_written;
}
int Connection::last_response_status() const noexcept { return impl_->last_status; }

const Limits& Connection::limits() const { return impl_->limits; }

Task<Result<Request>> Connection::ReadRequest(CancelToken token) {
  UVPP_TRY_VOID(co_await impl_->DrainBody(token));
  impl_->trailers.Clear();

  Request request;
  std::size_t spent = 0;

  // A clean close between requests is the normal end of a keep-alive connection.
  while (impl_->buffer.empty()) {
    auto filled = co_await impl_->Fill(token);
    if (!filled) co_return Error(filled.error());
    if (!*filled) co_return Error(UV_EOF);
  }

  // Same inlining as the header block: the request line used to cost a Fill
  // coroutine, a ReadLine coroutine, and a fresh string, on every request.
  std::string& line = impl_->line_buf;
  for (;;) {
    int rc = 0;
    for (;;) {
      if (impl_->TryTakeLine(&line, impl_->limits.max_head_bytes, &spent, &rc)) break;
      if (impl_->buffer.size() + spent > impl_->limits.max_head_bytes)
        co_return Error(UV_ENAMETOOLONG);
      // A close on a socket that has not even started a line is the normal end
      // of keep-alive; a close with half a line in hand is a truncated head.
      const bool was_empty = impl_->buffer.empty();
      auto filled = co_await impl_->Fill(token);
      if (!filled) co_return Error(filled.error());
      if (!*filled) co_return Error(was_empty ? UV_EOF : UV_EPROTO);
    }
    if (rc != 0) {
      // A start line over the head budget is 414 URI Too Long, not 431: the
      // client is told which part of the head was too large (H-66).
      if (rc == UV_EMSGSIZE) co_return Error(UV_ENAMETOOLONG);
      co_return Error(rc);
    }
    // Tolerate a few empty lines before the request line (RFC 9112 §2.2).
    if (!line.empty()) break;
  }

  const int line_rc = impl_->ParseRequestLine(line, &request);
  if (line_rc != 0) co_return Error(line_rc);

  auto headers = co_await impl_->ReadHeaderBlock(&request.headers, &spent, token);
  if (!headers) co_return Error(headers.error());

  const int body_rc = impl_->SetupBody(request.headers, true, request.minor_version, 0, true);
  if (body_rc != 0) co_return Error(body_rc);

  impl_->ApplyKeepAlive(request.headers, request.minor_version, false);
  impl_->request_keep_alive = impl_->keep_alive;
  impl_->request_minor_version = request.minor_version;
  co_return request;
}

Task<Result<Response>> Connection::ReadResponse(bool body_expected, CancelToken token) {
  UVPP_TRY_VOID(co_await impl_->DrainBody(token));
  impl_->trailers.Clear();

  Response response;
  std::size_t spent = 0;

  std::string line;
  for (;;) {
    auto start = co_await impl_->ReadLine(&line, impl_->limits.max_head_bytes, &spent, token);
    if (!start) co_return Error(start.error());
    if (!line.empty()) break;
  }

  const int line_rc = impl_->ParseStatusLine(line, &response);
  if (line_rc != 0) co_return Error(line_rc);

  auto headers = co_await impl_->ReadHeaderBlock(&response.headers, &spent, token);
  if (!headers) co_return Error(headers.error());

  const bool expects_body = body_expected && !(response.status >= 100 && response.status < 200) &&
                            response.status != 204 && response.status != 304;
  const int body_rc =
      impl_->SetupBody(response.headers, false, response.minor_version, response.status,
                       expects_body);
  if (body_rc != 0) co_return Error(body_rc);

  impl_->ApplyKeepAlive(response.headers, response.minor_version, false);
  co_return response;
}

Task<Result<std::size_t>> Connection::ReadBodyChunk(std::string* out, CancelToken token) {
  if (out == nullptr) co_return Error(UV_EINVAL);
  out->clear();
  auto awaited = co_await impl_->ReadBodyChunkImpl(out, std::move(token));
  co_return awaited;
}

Task<Result<std::string>> Connection::ReadBody(CancelToken token) {
  std::string body;
  for (;;) {
    std::string piece;
    auto read = co_await impl_->ReadBodyChunkImpl(&piece, token);
    if (!read) co_return Error(read.error());
    if (*read == 0) break;
    if (body.size() + piece.size() > impl_->limits.max_body_bytes) {
      co_return Error(UV_EMSGSIZE);
    }
    body += piece;
  }
  co_return body;
}

Task<Result<void>> Connection::WriteRequestHead(const Request& request, CancelToken token) {
  co_return co_await WriteRequestHeadWithLength(request, token, std::nullopt);
}

Task<Result<void>> Connection::WriteRequestHeadWithLength(
    const Request& request, CancelToken token, std::optional<std::uint64_t> implicit_length) {
  if (!IsToken(request.method_text.empty() ? std::string_view(MethodText(request.method))
                                          : std::string_view(request.method_text))) {
    co_return Error(UV_EINVAL);
  }
  if (request.target.empty() || !IsFieldValue(request.target)) co_return Error(UV_EINVAL);
  {
    const int rc = ValidateHead(request.headers);
    if (rc != 0) co_return Error(rc);
  }

  const std::string* transfer = request.headers.Get("Transfer-Encoding");
  const std::string* length = request.headers.Get("Content-Length");
  impl_->written = 0;
  impl_->write_remaining = 0;
  if (transfer != nullptr && ContainsToken(*transfer, "chunked")) {
    impl_->write = Impl::Write::kChunked;
  } else if (length != nullptr) {
    std::uint64_t value = 0;
    const int rc = ParseLength(*length, &value);
    if (rc != 0) co_return Error(rc);
    impl_->write = Impl::Write::kLength;
    impl_->write_remaining = value;
  } else if (implicit_length) {
    impl_->write = Impl::Write::kLength;
    impl_->write_remaining = *implicit_length;
  } else {
    impl_->write = Impl::Write::kNone;
  }

  impl_->ApplyKeepAlive(request.headers, request.minor_version, true);
  // The serialized head is bound to a local: a temporary `std::string` converted to
  // a view inside a `co_await` expression is destroyed at the wrong point by GCC 11.
  const std::string bytes = SerializeRequestHead(request, implicit_length);
  UVPP_TRY_VOID(co_await impl_->stream->Write(bytes, token));
  co_return Result<void>();
}

Result<void> Connection::PlanResponseHead(const Response& response,
                                          std::optional<std::size_t> body_size,
                                          const ResponseExtras* extras,
                                          ResponseHeadPlan* plan) {
  const int rc = ValidateHead(response.headers);
  if (rc != 0) return Error(rc);

  plan->minor_version = impl_->request_minor_version == 0 ? 0 : response.minor_version;
  const bool allows_body = StatusAllowsBody(response.status);
  const bool has_transfer = response.headers.Has("Transfer-Encoding");
  const bool has_length = response.headers.Has("Content-Length");
  const bool chunked_token =
      has_transfer && ContainsToken(*response.headers.Get("Transfer-Encoding"), "chunked");

  // `WriteResponse` hands us the body it is about to write, so the length is framed
  // here instead of being inserted into a copied head.
  if (allows_body && body_size.has_value() && !has_transfer && !has_length) {
    plan->add_content_length = true;
    plan->content_length = *body_size;
  }
  const bool framed_length = has_length || plan->add_content_length;

  impl_->written = 0;
  impl_->write_remaining = 0;
  if (!allows_body) {
    impl_->write = Impl::Write::kNone;
  } else if (chunked_token) {
    impl_->write = Impl::Write::kChunked;
  } else if (framed_length) {
    std::uint64_t value = 0;
    if (has_length) {
      const int prc = ParseLength(*response.headers.Get("Content-Length"), &value);
      if (prc != 0) return Error(prc);
    } else {
      value = *body_size;
    }
    impl_->write = Impl::Write::kLength;
    impl_->write_remaining = value;
  } else if (!has_transfer && plan->minor_version >= 1) {
    // Streaming without a known length: chunked is the only framing that keeps
    // the connection reusable.
    impl_->write = Impl::Write::kChunked;
    plan->add_chunked = true;
  } else {
    // HTTP/1.0 has no chunked, or the head names a transfer coding we do not
    // frame: the body ends when the connection does.
    impl_->write = Impl::Write::kClose;
  }

  const std::string* response_connection = response.headers.Get("Connection");
  const bool response_close =
      response_connection != nullptr && ContainsToken(*response_connection, "close");
  const bool close_conn = !impl_->request_keep_alive || response_close ||
                          response.status >= 400 || impl_->write == Impl::Write::kClose;
  if (close_conn) {
    if (!response_close) plan->add_connection_close = true;
  } else if (plan->minor_version == 0 && response_connection == nullptr) {
    plan->add_connection_keep_alive = true;
  }

  // `ApplyKeepAlive` over the head as it will appear on the wire: the plan adds
  // exactly the tokens that function would have inserted.
  const bool wire_close = response_close || plan->add_connection_close;
  const bool wire_keep =
      (response_connection != nullptr && ContainsToken(*response_connection, "keep-alive")) ||
      plan->add_connection_keep_alive;
  bool reusable = plan->minor_version == 0 ? (wire_keep && !wire_close) : !wire_close;
  if (impl_->write == Impl::Write::kClose) reusable = false;
  if (impl_->drain_poisoned) reusable = false;
  impl_->keep_alive = reusable;

  if (extras != nullptr) {
    if (!extras->server_header.empty() && !response.headers.Has("Server")) {
      plan->extra_server = extras->server_header;
    }
    if (!extras->keep_alive.empty() && !response.headers.Has("Keep-Alive")) {
      plan->extra_keep_alive = extras->keep_alive;
    }
    if (!extras->content_encoding.empty() && !response.headers.Has("Content-Encoding")) {
      plan->extra_content_encoding = extras->content_encoding;
    }
    if (!extras->vary.empty() && !response.headers.Has("Vary")) {
      plan->extra_vary = extras->vary;
    }
  }

  impl_->last_status = response.status;
  return Result<void>();
}

Result<void> Connection::PrepareResponseHead(const Response& response, std::string* out) {
  ResponseHeadPlan plan;
  const Result<void> planned = PlanResponseHead(response, std::nullopt, nullptr, &plan);
  if (!planned) return Error(planned.error());
  SerializeResponseHeadInto(response, plan, *out);
  return Result<void>();
}

Task<Result<void>> Connection::WriteResponseHead(const Response& response, CancelToken token) {
  std::string& bytes = impl_->head_buf;
  UVPP_TRY_VOID(PrepareResponseHead(response, &bytes));
  UVPP_TRY_VOID(co_await impl_->stream->Write(bytes, token));
  ++impl_->responses_written;
  if (impl_->observer) impl_->observer(impl_->last_status);
  co_return Result<void>();
}

Task<Result<std::size_t>> Connection::WriteBody(std::string_view data, CancelToken token) {
  switch (impl_->write) {
    case Impl::Write::kNone:
      if (data.empty()) co_return std::size_t{0};
      co_return Error(UV_EPROTO);  // the head announced no body

    case Impl::Write::kLength: {
      if (impl_->written + data.size() > impl_->write_remaining) co_return Error(UV_EINVAL);
      auto written = co_await impl_->stream->Write(data, token);
      if (!written) co_return Error(written.error());
      impl_->written += *written;
      impl_->body_bytes_written += *written;
      co_return *written;
    }

    case Impl::Write::kChunked: {
      if (data.empty()) co_return std::size_t{0};
      const std::string prefix = Hex(data.size()) + "\r\n";
      const std::string_view parts[3] = {prefix, data, std::string_view("\r\n", 2)};
      auto written =
          co_await impl_->stream->WriteV(std::span<const std::string_view>(parts, 3), token);
      if (!written) co_return Error(written.error());
      impl_->written += data.size();
      impl_->body_bytes_written += data.size();
      co_return data.size();
    }

    case Impl::Write::kClose: {
      auto written = co_await impl_->stream->Write(data, token);
      if (!written) co_return Error(written.error());
      impl_->written += *written;
      co_return *written;
    }
  }
  co_return Error(UV_EPROTO);
}

Task<Result<void>> Connection::EndBody(CancelToken token) {
  switch (impl_->write) {
    case Impl::Write::kNone:
    case Impl::Write::kClose:
      impl_->write = Impl::Write::kNone;
      co_return Result<void>();

    case Impl::Write::kLength:
      if (impl_->written != impl_->write_remaining) co_return Error(UV_EPROTO);
      impl_->write = Impl::Write::kNone;
      co_return Result<void>();

    case Impl::Write::kChunked:
      impl_->write = Impl::Write::kNone;
      UVPP_TRY_VOID(co_await impl_->stream->Write(std::string_view("0\r\n\r\n", 5), token));
      co_return Result<void>();
  }
  co_return Error(UV_EPROTO);
}

Task<Result<void>> Connection::WriteRequest(const Request& request, std::string_view body,
                                            CancelToken token) {
  // No `Request head = request` here: that deep copy reallocated the header
  // vector and copied every name/value string, then Set("Content-Length")
  // reallocated again. The length goes straight to the serializer instead.
  const bool chunked = request.headers.Has("Transfer-Encoding");
  const bool has_length = request.headers.Has("Content-Length");
  std::optional<std::uint64_t> implicit_length;
  if (!chunked && !has_length) implicit_length = static_cast<std::uint64_t>(body.size());
  UVPP_TRY_VOID(co_await WriteRequestHeadWithLength(request, token, implicit_length));
  if (!body.empty()) UVPP_TRY_VOID(co_await WriteBody(body, token));
  UVPP_TRY_VOID(co_await EndBody(token));
  co_return Result<void>();
}

Task<Result<void>> Connection::WriteResponse(const Response& response, std::string_view body,
                                             CancelToken token) {
  co_return co_await WriteResponse(response, body, ResponseExtras{}, std::move(token));
}

Task<Result<void>> Connection::WriteResponse(const Response& response, std::string_view body,
                                             const ResponseExtras& extras, CancelToken token) {
  ResponseHeadPlan plan;
  UVPP_TRY_VOID(PlanResponseHead(response, body.size(), &extras, &plan));
  std::string& bytes = impl_->head_buf;
  SerializeResponseHeadInto(response, plan, bytes);

  if (impl_->write == Impl::Write::kLength) {
    // Buffered case: head and body are both known, so they leave as one segment.
    // Writing them separately doubles the packet count and used to add 40 ms of
    // Nagle + delayed-ACK latency to every small response.
    const std::string_view parts[2] = {bytes, body};
    const std::size_t count = body.empty() ? std::size_t{1} : std::size_t{2};
    auto wrote =
        co_await impl_->stream->WriteV(std::span<const std::string_view>(parts, count), token);
    if (!wrote) co_return Error(wrote.error());
    impl_->written += body.size();
    impl_->body_bytes_written += body.size();
    ++impl_->responses_written;
    if (impl_->observer) impl_->observer(impl_->last_status);
    // `EndBody`'s kLength arm inlined: it is a length check plus a state reset,
    // and the coroutine frame it used to cost is pure overhead on the path every
    // buffered response takes.
    if (impl_->written != impl_->write_remaining) co_return Error(UV_EPROTO);
    impl_->write = Impl::Write::kNone;
    co_return Result<void>();
  }

  UVPP_TRY_VOID(co_await impl_->stream->Write(bytes, token));
  ++impl_->responses_written;
  if (impl_->observer) impl_->observer(impl_->last_status);
  if (!body.empty()) {
    UVPP_TRY_VOID(co_await WriteBody(body, token));
  }
  co_return co_await EndBody(token);
}

Task<Result<void>> Connection::WriteResponseFile(const Response& response, int in_fd,
                                                std::int64_t offset, std::size_t length,
                                                const ResponseExtras& extras,
                                                CancelToken token) {
  ResponseHeadPlan plan;
  UVPP_TRY_VOID(PlanResponseHead(response, length, &extras, &plan));
  std::string& bytes = impl_->head_buf;
  SerializeResponseHeadInto(response, plan, bytes);

  UVPP_TRY_VOID(co_await impl_->stream->Write(bytes, token));
  ++impl_->responses_written;
  if (impl_->observer) impl_->observer(impl_->last_status);

  if (length != 0) {
    auto sent = co_await impl_->stream->SendFile(in_fd, offset, length, token);
    if (!sent) co_return Error(sent.error());
    impl_->written += *sent;
    impl_->body_bytes_written += *sent;
  }

  // The kLength terminator, inlined: the plan promised `length` bytes and the
  // transport either moved them or reported why it could not.
  if (impl_->write != Impl::Write::kLength || impl_->written != impl_->write_remaining) {
    co_return Error(UV_EPROTO);
  }
  impl_->write = Impl::Write::kNone;
  co_return Result<void>();
}

Task<Result<void>> Connection::WriteContinue(CancelToken token) {
  auto written = co_await impl_->stream->Write(
      std::string_view("HTTP/1.1 100 Continue\r\n\r\n", 25), std::move(token));
  if (!written) co_return Error(written.error());
  co_return Result<void>();
}

std::string Connection::TakeBuffered() {
  std::string buffered = std::move(impl_->buffer);
  impl_->buffer.clear();
  impl_->body = Impl::Body::kDone;
  impl_->body_pending = false;
  return buffered;
}

bool Connection::body_pending() const { return impl_->body_pending; }

// `keep_alive()` answers "may another message be exchanged *now*": a response body
// that the caller has not finished consumes the wire, so a pending body makes the
// answer no even when the head itself allowed reuse (RFC 9112, message length).
bool Connection::keep_alive() const { return impl_->keep_alive && !impl_->body_pending; }

Task<Result<void>> Connection::Finish(CancelToken token) {
  if (impl_ == nullptr || impl_->stream == nullptr) co_return Error(UV_EBADF);
  co_return co_await impl_->stream->Drain(0, std::move(token));
}

const Headers& Connection::trailers() const { return impl_->trailers; }

}  // namespace http

}  // namespace uvpp
