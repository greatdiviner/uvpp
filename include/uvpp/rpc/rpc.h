// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file rpc.h
/// @brief Minimal request/response + notification RPC over any unified `Stream`
/// (v3.73, opt-in).
///
/// Wire format is a 24-byte big-endian header plus method and payload:
///
/// ```
///  0..3   magic "UVR1"
///  4      message type (1 request, 2 response, 3 notify, 4 cancel)
///  5      flags (must be 0)
///  6..7   reserved (must be 0)
///  8..15  request id (u64, nonzero for requests)
///  16..19 method length (u32, nonzero for request/notify, 0 otherwise)
///  20..23 payload length (u32; for response first 4 bytes are status i32)
///  24..   method bytes, then payload bytes (response payload starts with status)
/// ```
///
/// The payload is opaque bytes: no protobuf/gRPC/IDL dependency.  `Client` and
/// `Server` both operate on `Stream`, so the same code runs on TCP, WS adapters
/// and P2P mux streams.  Requests carry a cancellation token; when a call is
/// cancelled or times out the client sends a Cancel frame and the server cancels
/// the handler's token.

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
#include <uvpp/transport/metrics.h>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC

namespace uvpp {
namespace rpc {

inline constexpr std::size_t kFrameHeaderBytes = 24;
inline constexpr std::size_t kDefaultMaxFrameBytes = 8 * 1024 * 1024;

enum class MessageType : std::uint8_t {
  kRequest = 1,
  kResponse = 2,
  kNotify = 3,
  kCancel = 4,
};

UVPP_API const char* MessageTypeName(MessageType type) noexcept;

struct UVPP_API Frame {
  MessageType type = MessageType::kRequest;
  std::uint64_t id = 0;
  std::int32_t status = 0;  ///< response only: 0 ok, negative libuv error code
  std::string method;       ///< request/notify only
  std::string payload;      ///< opaque body (response body excludes status prefix)
};

struct UVPP_API Options {
  std::size_t max_frame_bytes = kDefaultMaxFrameBytes;
  /// Server only: requests handled concurrently before new ones get UV_EAGAIN.
  std::size_t max_concurrent_requests = 1024;
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
  /// 可选：把在途请求（Client）/ 活动请求（Server）计入带标签的 ScenarioMetrics。
  std::shared_ptr<transport::ScenarioMetrics> metrics;
  transport::ConnectionTag tag = transport::ConnectionTag::kClient;
  transport::Kind transport = transport::Kind::kTcp;
#endif
};

struct UVPP_API CallOptions {
  CancelToken token;
  /// 0 = no timeout; >0 cancels the call with UV_ETIMEDOUT.
  std::chrono::milliseconds timeout{0};
};

/// Total encoded size of |frame| (header + method + body); overflow-free for
/// reasonable inputs.  Does not validate the frame itself.
UVPP_API std::size_t EncodedFrameSize(const Frame& frame) noexcept;

/// Serialize one frame into |out| (cleared first).  Invalid frame fields return
/// UV_EINVAL; a frame exceeding |max_frame_bytes| returns UV_EMSGSIZE.
UVPP_API Result<void> EncodeFrame(const Frame& frame, std::string* out,
                                  std::size_t max_frame_bytes = kDefaultMaxFrameBytes);

/// Read exactly one frame from |stream|.  EOF -> UV_EOF, malformed header or
/// unknown type -> UV_EPROTO, oversized frame -> UV_EMSGSIZE.
UVPP_API Task<Result<Frame>> ReadFrame(Stream& stream,
                                       std::size_t max_frame_bytes = kDefaultMaxFrameBytes,
                                       CancelToken token = {});

/// Encode and write one whole frame.
UVPP_API Task<Result<void>> WriteFrame(Stream& stream, const Frame& frame,
                                       std::size_t max_frame_bytes = kDefaultMaxFrameBytes,
                                       CancelToken token = {});

struct UVPP_API ClientStats {
  std::uint64_t calls_started = 0;
  std::uint64_t calls_completed = 0;
  std::uint64_t calls_failed = 0;
  std::uint64_t calls_cancelled = 0;
  std::uint64_t notifications_sent = 0;
  std::uint64_t cancel_frames_sent = 0;
  std::uint64_t protocol_errors = 0;
  std::uint64_t bytes_read = 0;
  std::uint64_t bytes_written = 0;
};

/// RPC client bound to one full-duplex stream.  A background reader is started
/// by Create() and dispatches responses to pending calls by id.  All methods
/// and stats access are loop-affine (the stream's loop thread).
class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  static Result<std::shared_ptr<Client>> Create(std::shared_ptr<Stream> stream,
                                                Options options = {});

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  Task<Result<std::string>> Call(std::string_view method, std::string_view payload,
                                 CallOptions options = {});
  Task<Result<std::string>> Call(std::string_view method, std::string_view payload,
                                 CancelToken token) {
    CallOptions options;
    options.token = std::move(token);
    return Call(method, payload, std::move(options));
  }
  Task<Result<void>> Notify(std::string_view method, std::string_view payload,
                            CancelToken token = {});

  /// Stops the reader, fails in-flight calls with UV_ECANCELED and closes the
  /// underlying stream.  Idempotent.
  void Close() noexcept;
  /// Waits until the background reader finished (after Close or peer EOF).
  Task<Result<void>> WaitClosed(CancelToken token = {});
  bool closed() const noexcept { return closed_; }

  const ClientStats& stats() const noexcept { return stats_; }
  const std::shared_ptr<Stream>& stream() const noexcept { return stream_; }
  Loop* loop() const noexcept { return loop_; }

 private:
  struct Pending {
    Event done;
    bool completed = false;
    Result<std::string> result = Error(UV_ECANCELED);
  };

  Client(std::shared_ptr<Stream> stream, Options options);
  void StartReader();
  Task<void> RunReader();
  static Task<void> ReaderMain(std::shared_ptr<Client> self);
  Task<Result<void>> SendFrame(const Frame& frame, CancelToken token);
  void CompletePending(std::uint64_t id, std::int32_t status, std::string payload);
  void FailPending(int code);

  std::shared_ptr<Stream> stream_;
  Loop* loop_ = nullptr;
  Options options_;
  ClientStats stats_;
  CancelSource read_source_;
  Event finished_;
  bool closed_ = false;
  bool reader_done_ = false;
  std::uint64_t next_id_ = 1;
  std::unordered_map<std::uint64_t, std::shared_ptr<Pending>> pending_;
  Mutex write_mu_;
};

struct UVPP_API ServerStats {
  std::uint64_t requests_received = 0;
  std::uint64_t responses_sent = 0;
  std::uint64_t notifications_received = 0;
  std::uint64_t cancels_received = 0;
  std::uint64_t handler_errors = 0;
  std::uint64_t rejected_requests = 0;
  std::uint64_t protocol_errors = 0;
  std::uint64_t bytes_read = 0;
  std::uint64_t bytes_written = 0;
  std::uint64_t active_requests = 0;
};

/// RPC server bound to one accepted (or dialed) stream.  Requests are handled
/// concurrently; each handler gets its own token that a peer Cancel frame
/// cancels.  Notifications are one-way and never produce a response.
class UVPP_API Server final : public std::enable_shared_from_this<Server> {
 public:
  using RequestHandler = std::function<Task<Result<std::string>>(
      std::string_view method, std::string_view payload, CancelToken token)>;
  using NotifyHandler =
      std::function<Task<Result<void>>(std::string_view method, std::string_view payload)>;

  static Result<std::shared_ptr<Server>> Create(std::shared_ptr<Stream> stream,
                                                Options options = {});

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  Result<void> On(std::string method, RequestHandler handler);
  Result<void> OnNotify(std::string method, NotifyHandler handler);

  /// Read and dispatch frames until the peer closes (normal success), the
  /// token fires (error), or Close() is called (normal success).  On exit all
  /// in-flight handler tokens are cancelled.
  Task<Result<void>> Run(CancelToken token = {});
  /// Cancels the read loop and all in-flight handlers, closes the stream.
  void Close() noexcept;

  const ServerStats& stats() const noexcept { return stats_; }
  const std::shared_ptr<Stream>& stream() const noexcept { return stream_; }
  Loop* loop() const noexcept { return loop_; }

 private:
  Server(std::shared_ptr<Stream> stream, Options options);
  Task<void> HandleRequest(Frame frame, std::shared_ptr<CancelSource> source,
                           std::shared_ptr<Server> keeper);
  Task<void> HandleNotify(Frame frame, std::shared_ptr<Server> keeper);
  Task<Result<void>> SendFrame(const Frame& frame, CancelToken token);
  void CancelActive(int reason, const char* text);

  std::shared_ptr<Stream> stream_;
  Loop* loop_ = nullptr;
  Options options_;
  ServerStats stats_;
  std::unordered_map<std::string, RequestHandler> handlers_;
  std::unordered_map<std::string, NotifyHandler> notify_handlers_;
  std::unordered_map<std::uint64_t, std::shared_ptr<CancelSource>> active_;
  std::shared_ptr<CancelSource> run_source_;
  Mutex write_mu_;
  bool running_ = false;
  bool closed_ = false;
};

}  // namespace rpc
}  // namespace uvpp

#endif  // UVPP_HAS_RPC
