// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp_stream.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

namespace http {

// ---------------------------------------------------------------------------
// HTTP/1.1 as a message layer over any Stream
// ---------------------------------------------------------------------------
//
// The layer does exactly three things, because those three are where every
// hand-written HTTP implementation loses days:
//
//   * **head framing**: start line + header block, bounded by a byte budget and a
//     header count, validated before anything is allowed near a sink (a CR or LF
//     inside a name or value is rejected, not sanitised);
//   * **body framing**: `Content-Length`, `Transfer-Encoding: chunked`, or
//     close-delimited - picked from the head, with the RFC 9112 precedence
//     (chunked wins over a stray Content-Length) and no guessing;
//   * **reuse**: keep-alive is a property of the head (version plus the
//     `Connection` token list), so `keep_alive()` answers "may I read the next
//     request" without the caller re-deriving it.
//
// It does *not* do routing, cookies, content negotiation, compression, or
// connection pooling. Those are application policy or belong one layer up (the
// filter chain already compresses, `TlsStream` already encrypts).
//
// Bodies are streamed, never buffered wholesale: `ReadBodyChunk` / `WriteBody`
// hand you pieces, `ReadBody` is a bounded convenience for small ones. A request
// head without `Content-Length` has no body; a response head without either
// framing header is close-delimited (HTTP/1.0 style) and the connection is not
// reusable.

struct Header {
  std::string name;
  std::string value;
};

/// Ordered, case-insensitive-on-lookup header list. Order is preserved because
/// proxies and signatures care; duplicates are preserved because `Set-Cookie`
/// and friends are legitimately repeated.
class UVPP_API Headers {
 public:
  void Add(std::string name, std::string value);
  void Set(std::string_view name, std::string_view value);  // replaces all
  bool Has(std::string_view name) const;
  /// How many values `name` has. Compares only - unlike `GetAll`, it allocates
  /// nothing, which matters on the per-request path (the Host check runs for
  /// every message and only needs "exactly one?").
  std::size_t Count(std::string_view name) const;
  /// First value for `name`, or nullptr.
  const std::string* Get(std::string_view name) const;
  std::vector<std::string> GetAll(std::string_view name) const;
  /// All values for `name` joined with `separator` - the RFC 9110 §5.3 list
  /// merge rule for list-based fields. `Set-Cookie` is *not* a list field: keep
  /// using `GetAll("Set-Cookie")` so the values stay independent.
  std::string GetJoined(std::string_view name, std::string_view separator = ", ") const;
  void Remove(std::string_view name);
  const std::vector<Header>& entries() const { return entries_; }
  std::size_t size() const { return entries_.size(); }
  void Clear() { entries_.clear(); }
  /// Grows the entry vector once instead of on every `Add`. Callers that know an
  /// upper bound (the HTTP parser knows `max_headers`) avoid the 1-2-4-8 realloc
  /// ladder that otherwise runs for every message.
  void Reserve(std::size_t count) { entries_.reserve(count); }

 private:
  std::vector<Header> entries_;
};

std::string_view Trim(std::string_view text);                  // optional whitespace
bool IEquals(std::string_view a, std::string_view b);          // ASCII case-insensitive
bool ContainsToken(std::string_view list, std::string_view token);  // comma list

/// RFC 9110 §7.6.1 hop-by-hop fields: meaningful for one transport hop only and
/// never forwarded by a proxy.
bool IsHopByHopHeader(std::string_view name);
/// Same question with the RFC 9110 §7.6.1 second rule applied: any field name
/// listed in the `Connection` header is hop-by-hop for this message too
/// (`Connection: keep-alive, x-foo` makes `X-Foo` hop-by-hop).
bool IsHopByHopHeader(const Headers& headers, std::string_view name);

/// Decodes %XX escapes once. Returns UV_EPROTO for a malformed escape (a `%`
/// without two hex digits) or for `%00` (a NUL can only truncate a path or name
/// downstream), so callers get one strict, non-double-decoding behaviour:
/// `%252e` decodes to `%2e`, never to `.`.
UVPP_API Result<std::string> PercentDecode(std::string_view text);
/// True when every field name is a valid token and every value is a legal field
/// value (no CR/LF/NUL/other control bytes). Serializers call this before writing
/// so caller input can never split a response head.
bool IsValidHeaders(const Headers& headers);

enum class Method {
  kGet,
  kHead,
  kPost,
  kPut,
  kDelete,
  kConnect,
  kOptions,
  kTrace,
  kPatch,
  kOther,
};

const char* MethodText(Method method);
Method MethodFromString(std::string_view text);
const char* StatusText(int status);  // "" for an unknown code

struct Limits {
  /// Start line plus header block, in bytes.
  std::size_t max_head_bytes = 32 * 1024;
  std::size_t max_headers = 100;
  /// Whole-body convenience calls and `ReadBody` refuse past this; streaming
  /// calls are unaffected (the caller owns its own budget).
  std::size_t max_body_bytes = 64 * 1024 * 1024;
  /// One chunk (or one close-delimited read) may not exceed this.
  std::size_t max_chunk_bytes = 8 * 1024 * 1024;
};

struct Request {
  Method method = Method::kGet;
  std::string method_text;  ///< exact token (always set; `method` is kOther for extensions)
  std::string target;       ///< origin-form path, or absolute-form as sent
  int minor_version = 1;    ///< 0 for HTTP/1.0, 1 for HTTP/1.1
  Headers headers;

  void SetMethod(Method value);
};

struct Response {
  int status = 200;
  std::string reason;  ///< empty means `StatusText(status)`
  int minor_version = 1;
  Headers headers;
};

/// Internal to the layer: what the serializer has to add on top of the caller's
/// head. `Connection` frames a response by *reading* the caller's `Response` and
/// appending the lines this plan lists, instead of copying the response into a
/// mutable scratch first. That copy used to happen three times per request
/// (`RequestContext::Respond` -> `WriteResponse` -> `PrepareResponseHead`), one
/// vector plus two strings per field each time, and measured 1.5 us of user CPU
/// per request more than nginx on an identical client.
struct ResponseHeadPlan {
  int minor_version = 1;
  bool add_content_length = false;
  std::uint64_t content_length = 0;
  bool add_chunked = false;
  bool add_connection_close = false;
  bool add_connection_keep_alive = false;
  /// `Server:`, `Keep-Alive:`, `Content-Encoding:` and `Vary:` values the server
  /// layer wants appended. They live here so `RequestContext::Respond` never has
  /// to copy the head to insert them - the compressed path used to deep-copy the
  /// whole `Response` (a header vector plus two strings per field) for exactly
  /// these two lines.
  std::string_view extra_server;
  std::string_view extra_keep_alive;
  std::string_view extra_content_encoding;
  std::string_view extra_vary;
};

/// Lines that come from server options rather than from the response itself.
struct ResponseExtras {
  std::string_view server_header;
  std::string_view keep_alive;
  /// Codec actually applied to the body (`gzip` / `deflate`), emitted as
  /// `Content-Encoding`. Empty means the body went out as it was.
  std::string_view content_encoding;
  /// `Vary` value the server has to add because the body now depends on
  /// `Accept-Encoding`.
  std::string_view vary;
  /// Set when this is the last request the server will serve on the connection
  /// (`max_requests_per_connection` reached): the head gains `Connection: close`
  /// unless it already named a connection token.
  bool close_connection = false;
};

/// One endpoint of one HTTP/1.1 connection.
class UVPP_API Connection {
 public:
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection();

  /// 每条响应头写出后回调一次（服务端用于访问日志与状态码计数，客户端可留空）。
  /// 回调在 written head 落盘后同步触发，不得抛异常。
  using ResponseObserver = std::function<void(int status)>;

  static std::shared_ptr<Connection> Create(std::shared_ptr<Stream> stream, Limits limits = {},
                                           int* error = nullptr,
                                           ResponseObserver observer = {});

  std::shared_ptr<Stream> stream() const;
  const Limits& limits() const;

  // --- reading -----------------------------------------------------------------

  /// Reads one request head (and sets up its body framing).
  ///
  /// `UV_EOF` means the peer closed cleanly between requests: that is how a
  /// keep-alive connection ends, not an error.
  Task<Result<Request>> ReadRequest(CancelToken token = {});

  /// Reads one response head. `body_expected == false` for a `HEAD` request or a
  /// `101`/`204`/`304` response, where no body follows.
  Task<Result<Response>> ReadResponse(bool body_expected = true, CancelToken token = {});

  /// Next piece of the body; `0` means the body ended. Never blocks for a full
  /// message: whatever arrived is handed over.
  Task<Result<std::size_t>> ReadBodyChunk(std::string* out, CancelToken token = {});

  /// Whole body, bounded by `Limits::max_body_bytes`.
  Task<Result<std::string>> ReadBody(CancelToken token = {});

  // --- writing -----------------------------------------------------------------

  Task<Result<void>> WriteRequestHead(const Request& request, CancelToken token = {});
  // Same as the public WriteRequestHead, plus an implicit Content-Length that is
  // serialized straight to the wire instead of being inserted into a copied
  // header container. WriteRequest uses it to avoid deep-copying the Request on
  // every call (that copy was 12 allocations per request).
  Task<Result<void>> WriteRequestHeadWithLength(const Request& request, CancelToken token,
                                                std::optional<std::uint64_t> implicit_length);
  /// Adds `Transfer-Encoding: chunked` when the head has no `Content-Length`
  /// (and the status allows a body), so a streamed response needs no extra call.
  Task<Result<void>> WriteResponseHead(const Response& response, CancelToken token = {});

  /// Frames the head into |out| and sets the write mode without touching the
  /// socket, so a buffered response can leave as a single writev().
  Result<void> PrepareResponseHead(const Response& response, std::string* out);

  /// One piece of the body. Framing follows the head written above.
  Task<Result<std::size_t>> WriteBody(std::string_view data, CancelToken token = {});
  /// Terminates a chunked body; checks a `Content-Length` body was complete.
  Task<Result<void>> EndBody(CancelToken token = {});

  /// Head + body + terminator in one call (sets `Content-Length` when the caller
  /// did not choose chunked framing).
  Task<Result<void>> WriteRequest(const Request& request, std::string_view body,
                                  CancelToken token = {});
  Task<Result<void>> WriteResponse(const Response& response, std::string_view body,
                                   CancelToken token = {});

  /// Same, plus the `Server` / `Keep-Alive` lines the server layer adds from its
  /// options. Provided as a separate overload so the common path stays free of
  /// bookkeeping, and so the server never copies the head just to append a field.
  Task<Result<void>> WriteResponse(const Response& response, std::string_view body,
                                   const ResponseExtras& extras, CancelToken token = {});

  /// Head plus a body that comes straight out of a file descriptor. Uses the
  /// transport's zero-copy path where it has one (`sendfile(2)` on a TcpStream)
  /// and falls back to read+write elsewhere (TLS, pipes). `length` must match the
  /// `Content-Length` the head advertises - the head is not rewritten here.
  Task<Result<void>> WriteResponseFile(const Response& response, int in_fd,
                                       std::int64_t offset, std::size_t length,
                                       const ResponseExtras& extras, CancelToken token = {});

  /// `HTTP/1.1 100 Continue\r\n\r\n`, for a server that inspects the head first.
  Task<Result<void>> WriteContinue(CancelToken token = {});

  /// 把已写字节真的送进 socket：返回后对端能读到此前所有响应，调用方可以安全释放/关闭流。
  ///
  /// `WriteResponse` 只保证字节进了传输层，而 `TcpStream` / `TlsStream` 会把小响应攒在
  /// cork 缓冲里等下一次读事件一起 `writev`（省 syscall，见 `kEagerFlushBytes`）。一个
  /// **手写**的服务循环在 `keep_alive()` 为假、或者读请求已 `UV_EOF` 时直接结束协程，
  /// 那条流随后被析构：cork 缓冲随流消失，最后一个响应（通常是 503 / 404 / 重定向这类
  /// 短 body）对端只看到空连接。`http::Server` 内部已经这么干（`ServeConnection` 收尾
  /// 处的 `stream->Drain(0)`），任何自己拿 `Connection` 写响应的调用方也必须补这一步。
  ///
  /// 幂等且可重复调用：缓冲空时只等写队列（`Drain(0)`）落完。
  Task<Result<void>> Finish(CancelToken token = {});

  // --- state -------------------------------------------------------------------

  /// May another message be exchanged on this connection *now*? Answers from the
  /// last head read or written (version plus the `Connection` token list) **and**
  /// from the body state: while a body is still pending the answer is `false`,
  /// because those bytes belong to the message in flight. Read the body to the
  /// end (`body_pending()` back to `false`) before reusing.
  bool keep_alive() const;
  /// Bytes read past the last head; a protocol that takes the connection over
  /// (WebSocket) must consume them before reading its own framing.
  std::string TakeBuffered();
  /// Body framing chosen from the current head.
  bool body_pending() const;
  /// Trailer fields parsed after the terminating zero chunk of the last body.
  /// Empty when the body was not chunked or carried no trailers.
  const Headers& trailers() const;
  /// Responses whose head this connection has written (server: requests answered).
  std::uint64_t responses_written() const noexcept;
  /// Status of the last response head written; 0 before the first one.
  int last_response_status() const noexcept;
  /// Response body bytes written on this connection (framing overhead excluded).
  std::uint64_t body_bytes_written() const noexcept;

 private:
  Connection();

  /// Frames `response` without copying it: fills `plan`, sets the write mode, and
  /// leaves the caller's head untouched. `body_size` is the length `WriteResponse`
  /// is about to write, or `nullopt` when the body is streamed. `extras` carries
  /// the option-derived lines, or `nullptr` when there are none.
  Result<void> PlanResponseHead(const Response& response, std::optional<std::size_t> body_size,
                                const ResponseExtras* extras, ResponseHeadPlan* plan);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace http

}  // namespace uvpp
