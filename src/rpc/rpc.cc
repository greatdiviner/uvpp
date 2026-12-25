// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/rpc/rpc.h>

#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC

#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace uvpp {
namespace rpc {

const char* MessageTypeName(MessageType type) noexcept {
  switch (type) {
    case MessageType::kRequest:
      return "request";
    case MessageType::kResponse:
      return "response";
    case MessageType::kNotify:
      return "notify";
    case MessageType::kCancel:
      return "cancel";
  }
  return "unknown";
}

namespace {

constexpr char kMagic[4] = {'U', 'V', 'R', '1'};

void PutBe32(std::uint32_t value, char* out) noexcept {
  out[0] = static_cast<char>((value >> 24) & 0xff);
  out[1] = static_cast<char>((value >> 16) & 0xff);
  out[2] = static_cast<char>((value >> 8) & 0xff);
  out[3] = static_cast<char>(value & 0xff);
}

void PutBe64(std::uint64_t value, char* out) noexcept {
  for (int i = 7; i >= 0; --i) {
    out[i] = static_cast<char>(value & 0xff);
    value >>= 8;
  }
}

std::uint32_t GetBe32(const char* in) noexcept {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(in[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(in[3]));
}

std::uint64_t GetBe64(const char* in) noexcept {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<unsigned char>(in[i]);
  }
  return value;
}

bool ValidType(std::uint8_t raw) noexcept { return raw >= 1 && raw <= 4; }

Result<void> ValidateFrame(const Frame& frame, std::size_t max_frame_bytes) {
  if (max_frame_bytes < kFrameHeaderBytes) {
    return Error(UV_EINVAL);
  }
  switch (frame.type) {
    case MessageType::kRequest:
    case MessageType::kNotify:
      if (frame.method.empty()) {
        return Error(UV_EINVAL);
      }
      break;
    case MessageType::kResponse:
      if (!frame.method.empty()) {
        return Error(UV_EINVAL);
      }
      break;
    case MessageType::kCancel:
      if (!frame.method.empty() || !frame.payload.empty()) {
        return Error(UV_EINVAL);
      }
      break;
    default:
      return Error(UV_EINVAL);
  }
  if (EncodedFrameSize(frame) > max_frame_bytes) {
    return Error(UV_EMSGSIZE);
  }
  return Result<void>{};
}

}  // namespace

std::size_t EncodedFrameSize(const Frame& frame) noexcept {
  const std::size_t body_extra = frame.type == MessageType::kResponse ? 4 : 0;
  return kFrameHeaderBytes + frame.method.size() + body_extra + frame.payload.size();
}

Result<void> EncodeFrame(const Frame& frame, std::string* out, std::size_t max_frame_bytes) {
  if (out == nullptr) {
    return Error(UV_EINVAL);
  }
  auto valid = ValidateFrame(frame, max_frame_bytes);
  if (!valid) {
    return valid;
  }
  const std::size_t body_len = frame.payload.size() + (frame.type == MessageType::kResponse ? 4 : 0);
  if (frame.method.size() > std::numeric_limits<std::uint32_t>::max() ||
      body_len > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EMSGSIZE);
  }
  const std::uint32_t method_len = static_cast<std::uint32_t>(frame.method.size());
  const std::uint32_t payload_len = static_cast<std::uint32_t>(body_len);
  const std::size_t total = EncodedFrameSize(frame);
  std::string encoded;
  encoded.resize(total);
  char* p = encoded.data();
  std::memcpy(p, kMagic, 4);
  p[4] = static_cast<char>(static_cast<std::uint8_t>(frame.type));
  p[5] = 0;
  p[6] = 0;
  p[7] = 0;
  PutBe64(frame.id, p + 8);
  PutBe32(method_len, p + 16);
  PutBe32(payload_len, p + 20);
  std::size_t offset = kFrameHeaderBytes;
  if (!frame.method.empty()) {
    std::memcpy(p + offset, frame.method.data(), frame.method.size());
    offset += frame.method.size();
  }
  if (frame.type == MessageType::kResponse) {
    PutBe32(static_cast<std::uint32_t>(frame.status), p + offset);
    offset += 4;
  }
  if (!frame.payload.empty()) {
    std::memcpy(p + offset, frame.payload.data(), frame.payload.size());
  }
  *out = std::move(encoded);
  return Result<void>{};
}

Task<Result<Frame>> ReadFrame(Stream& stream, std::size_t max_frame_bytes, CancelToken token) {
  if (max_frame_bytes < kFrameHeaderBytes) {
    co_return Error(UV_EINVAL);
  }
  auto header = co_await stream.ReadExactly(kFrameHeaderBytes, token);
  if (!header) {
    co_return Error(header.error());
  }
  const char* h = header->data();
  if (std::memcmp(h, kMagic, 4) != 0) {
    co_return Error(UV_EPROTO);
  }
  const auto raw_type = static_cast<std::uint8_t>(h[4]);
  if (!ValidType(raw_type)) {
    co_return Error(UV_EPROTO);
  }
  if (h[5] != 0 || h[6] != 0 || h[7] != 0) {
    co_return Error(UV_EPROTO);
  }
  Frame frame;
  frame.type = static_cast<MessageType>(raw_type);
  frame.id = GetBe64(h + 8);
  const std::uint32_t method_len = GetBe32(h + 16);
  const std::uint32_t payload_len = GetBe32(h + 20);
  const std::uint64_t total = static_cast<std::uint64_t>(kFrameHeaderBytes) + method_len + payload_len;
  if (total > max_frame_bytes) {
    co_return Error(UV_EMSGSIZE);
  }
  switch (frame.type) {
    case MessageType::kRequest:
    case MessageType::kNotify:
      if (method_len == 0 || frame.id == 0) {
        co_return Error(UV_EPROTO);
      }
      break;
    case MessageType::kResponse:
      if (method_len != 0 || payload_len < 4) {
        co_return Error(UV_EPROTO);
      }
      break;
    case MessageType::kCancel:
      if (method_len != 0 || payload_len != 0 || frame.id == 0) {
        co_return Error(UV_EPROTO);
      }
      break;
  }
  if (method_len > 0) {
    auto method = co_await stream.ReadExactly(method_len, token);
    if (!method) {
      co_return Error(method.error());
    }
    frame.method = std::move(*method);
  }
  if (payload_len > 0) {
    auto body = co_await stream.ReadExactly(payload_len, token);
    if (!body) {
      co_return Error(body.error());
    }
    if (frame.type == MessageType::kResponse) {
      frame.status = static_cast<std::int32_t>(GetBe32(body->data()));
      frame.payload = body->substr(4);
    } else {
      frame.payload = std::move(*body);
    }
  }
  co_return frame;
}

Task<Result<void>> WriteFrame(Stream& stream, const Frame& frame, std::size_t max_frame_bytes,
                              CancelToken token) {
  std::string encoded;
  auto ok = EncodeFrame(frame, &encoded, max_frame_bytes);
  if (!ok) {
    co_return ok;
  }
  auto written = co_await stream.Write(encoded, token);
  if (!written) {
    co_return Error(written.error());
  }
  if (*written != encoded.size()) {
    co_return Error(UV_EIO);
  }
  co_return Result<void>{};
}

// --- Client -------------------------------------------------------------------

Client::Client(std::shared_ptr<Stream> stream, Options options)
    : stream_(std::move(stream)),
      loop_(stream_ ? stream_->loop() : nullptr),
      options_(options),
      read_source_(loop_) {}

Result<std::shared_ptr<Client>> Client::Create(std::shared_ptr<Stream> stream, Options options) {
  if (!stream || stream->loop() == nullptr || options.max_frame_bytes < kFrameHeaderBytes) {
    return Error(UV_EINVAL);
  }
  auto client = std::shared_ptr<Client>(new Client(std::move(stream), options));
  client->StartReader();
  return client;
}

Task<void> Client::ReaderMain(std::shared_ptr<Client> self) { co_await self->RunReader(); }

void Client::StartReader() {
  // Keep a strong reference in the coroutine frame: the reader stays alive
  // until the stream finishes, and the client cannot be destroyed under it.
  UVPP_GO(loop_, ReaderMain(shared_from_this()));
}

Task<void> Client::RunReader() {
  auto self = shared_from_this();
  int error = 0;
  for (;;) {
    auto frame = co_await ReadFrame(*stream_, options_.max_frame_bytes, read_source_.Token());
    if (!frame) {
      error = frame.error();
      break;
    }
    stats_.bytes_read += EncodedFrameSize(*frame);
    if (frame->type == MessageType::kResponse) {
      CompletePending(frame->id, frame->status, std::move(frame->payload));
      continue;
    }
    // A client only expects responses.  Ignore unsolicited frames but keep a
    // counter so protocol mistakes are observable without killing the reader.
    ++stats_.protocol_errors;
  }
  if (!closed_) {
    // Peer EOF or transport failure: wake every waiter with a concrete code.
    FailPending(error != 0 ? error : UV_EOF);
  }
  reader_done_ = true;
  finished_.Set();
}

void Client::CompletePending(std::uint64_t id, std::int32_t status, std::string payload) {
  auto it = pending_.find(id);
  if (it == pending_.end()) {
    return;  // late response after cancel/close
  }
  auto pending = it->second;
  pending_.erase(it);
  if (status == 0) {
    pending->result = std::move(payload);
  } else {
    pending->result = Error(status);
  }
  pending->completed = true;
  pending->done.Set();
}

void Client::FailPending(int code) {
  auto pending = std::move(pending_);
  pending_.clear();
  for (auto& [id, entry] : pending) {
    (void)id;
    if (!entry->completed) {
      entry->result = Error(code);
      entry->completed = true;
      entry->done.Set();
    }
  }
}

Task<Result<void>> Client::SendFrame(const Frame& frame, CancelToken token) {
  auto locked = co_await write_mu_.Lock(token);
  if (!locked) {
    co_return Error(locked.error() != 0 ? locked.error() : UV_ECANCELED);
  }
  UVPP_DEFER(write_mu_.Unlock());
  if (closed_) {
    co_return Error(UV_ECANCELED);
  }
  if (!stream_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  auto written = co_await WriteFrame(*stream_, frame, options_.max_frame_bytes, token);
  if (!written) {
    co_return written;
  }
  stats_.bytes_written += EncodedFrameSize(frame);
  co_return Result<void>{};
}

Task<Result<std::string>> Client::Call(std::string_view method, std::string_view payload,
                                       CallOptions options) {
  if (method.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (closed_) {
    co_return Error(UV_ECANCELED);
  }
  if (options.token.cancelled()) {
    co_return Error(options.token.reason() != 0 ? options.token.reason() : UV_ECANCELED);
  }
  const std::uint64_t id = next_id_++;
  auto pending = std::make_shared<Pending>();
  pending_[id] = pending;
  ++stats_.calls_started;
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
  transport::ScenarioMetrics::PendingScope pending_metric(
      options_.metrics.get(), options_.tag, options_.transport);
#endif

  Frame frame;
  frame.type = MessageType::kRequest;
  frame.id = id;
  frame.method.assign(method.data(), method.size());
  frame.payload.assign(payload.data(), payload.size());
  auto wrote = co_await SendFrame(frame, options.token);
  if (!wrote) {
    pending_.erase(id);
    ++stats_.calls_failed;
    co_return Error(wrote.error());
  }

  std::unique_ptr<Deadline> deadline;
  CancelToken wait_token = options.token;
  if (options.timeout.count() > 0) {
    deadline = std::make_unique<Deadline>(loop_, options.timeout, options.token);
    wait_token = deadline->Token();
  }
  auto waited = co_await pending->done.Wait(wait_token);
  if (!waited) {
    const int reason = wait_token.reason() != 0 ? wait_token.reason() : UV_ECANCELED;
    auto it = pending_.find(id);
    if (it != pending_.end() && it->second == pending) {
      pending_.erase(it);
    }
    ++stats_.calls_cancelled;
    // Tell the peer to stop working on this request.  Best effort: a broken
    // connection or a closed client simply makes this write fail and it is
    // ignored, the caller still gets its cancellation/timeout result.
    if (!closed_ && stream_ && stream_->IsOpen()) {
      Frame cancel;
      cancel.type = MessageType::kCancel;
      cancel.id = id;
      auto sent = co_await SendFrame(cancel, CancelToken{});
      if (sent) {
        ++stats_.cancel_frames_sent;
      }
    }
    co_return Error(reason);
  }

  auto result = std::move(pending->result);
  if (result) {
    ++stats_.calls_completed;
  } else {
    ++stats_.calls_failed;
  }
  co_return result;
}

Task<Result<void>> Client::Notify(std::string_view method, std::string_view payload,
                                  CancelToken token) {
  if (method.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (closed_) {
    co_return Error(UV_ECANCELED);
  }
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  Frame frame;
  frame.type = MessageType::kNotify;
  frame.id = next_id_++;
  frame.method.assign(method.data(), method.size());
  frame.payload.assign(payload.data(), payload.size());
  auto sent = co_await SendFrame(frame, token);
  if (!sent) {
    co_return sent;
  }
  ++stats_.notifications_sent;
  co_return Result<void>{};
}

void Client::Close() noexcept {
  if (closed_) {
    return;
  }
  closed_ = true;
  read_source_.Cancel(UV_ECANCELED, "rpc client closed");
  FailPending(UV_ECANCELED);
  if (stream_) {
    stream_->Close();
  }
}

Task<Result<void>> Client::WaitClosed(CancelToken token) {
  auto waited = co_await finished_.Wait(token);
  if (!waited) {
    co_return Error(waited.error() != 0 ? waited.error() : UV_ECANCELED);
  }
  co_return Result<void>{};
}

// --- Server -------------------------------------------------------------------

Server::Server(std::shared_ptr<Stream> stream, Options options)
    : stream_(std::move(stream)),
      loop_(stream_ ? stream_->loop() : nullptr),
      options_(options) {}

Result<std::shared_ptr<Server>> Server::Create(std::shared_ptr<Stream> stream, Options options) {
  if (!stream || stream->loop() == nullptr || options.max_frame_bytes < kFrameHeaderBytes ||
      options.max_concurrent_requests == 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<Server>(new Server(std::move(stream), options));
}

Result<void> Server::On(std::string method, RequestHandler handler) {
  if (method.empty() || !handler) {
    return Error(UV_EINVAL);
  }
  if (handlers_.find(method) != handlers_.end()) {
    return Error(UV_EEXIST);
  }
  handlers_.emplace(std::move(method), std::move(handler));
  return Result<void>{};
}

Result<void> Server::OnNotify(std::string method, NotifyHandler handler) {
  if (method.empty() || !handler) {
    return Error(UV_EINVAL);
  }
  if (notify_handlers_.find(method) != notify_handlers_.end()) {
    return Error(UV_EEXIST);
  }
  notify_handlers_.emplace(std::move(method), std::move(handler));
  return Result<void>{};
}

Task<Result<void>> Server::SendFrame(const Frame& frame, CancelToken token) {
  auto locked = co_await write_mu_.Lock(token);
  if (!locked) {
    co_return Error(locked.error() != 0 ? locked.error() : UV_ECANCELED);
  }
  UVPP_DEFER(write_mu_.Unlock());
  if (closed_ || !stream_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  auto written = co_await WriteFrame(*stream_, frame, options_.max_frame_bytes, token);
  if (!written) {
    co_return written;
  }
  stats_.bytes_written += EncodedFrameSize(frame);
  co_return Result<void>{};
}

Task<void> Server::HandleRequest(Frame frame, std::shared_ptr<CancelSource> source,
                                 std::shared_ptr<Server> keeper) {
  (void)keeper;
  Result<std::string> result = Error(UV_ENOENT);
  auto it = handlers_.find(frame.method);
  if (it != handlers_.end()) {
    auto handler = it->second;  // copy: handlers_ may be mutated while we await
    result = co_await handler(frame.method, frame.payload, source->Token());
  }
  if (!result) {
    ++stats_.handler_errors;
  }
  auto active = active_.find(frame.id);
  if (active != active_.end() && active->second == source) {
    active_.erase(active);
    stats_.active_requests = active_.size();
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
    if (options_.metrics) options_.metrics->AddPendingRequests(options_.tag, options_.transport, -1);
#endif
  }
  if (!source->cancelled() && !closed_) {
    Frame response;
    response.type = MessageType::kResponse;
    response.id = frame.id;
    response.status = result ? 0 : result.error();
    if (result) {
      response.payload = std::move(*result);
    }
    auto sent = co_await SendFrame(response, source->Token());
    if (sent) {
      ++stats_.responses_sent;
    }
  }
}

Task<void> Server::HandleNotify(Frame frame, std::shared_ptr<Server> keeper) {
  (void)keeper;
  auto it = notify_handlers_.find(frame.method);
  if (it == notify_handlers_.end()) {
    ++stats_.handler_errors;
    co_return;
  }
  auto handler = it->second;
  auto handled = co_await handler(frame.method, frame.payload);
  if (!handled) {
    ++stats_.handler_errors;
  }
}

void Server::CancelActive(int reason, const char* text) {
  auto active = std::move(active_);
  active_.clear();
  stats_.active_requests = 0;
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
  if (options_.metrics && !active.empty()) {
    options_.metrics->AddPendingRequests(options_.tag, options_.transport,
                                         -static_cast<std::int64_t>(active.size()));
  }
#endif
  for (auto& [id, source] : active) {
    (void)id;
    source->Cancel(reason, text);
  }
}

Task<Result<void>> Server::Run(CancelToken token) {
  if (running_) {
    co_return Error(UV_EALREADY);
  }
  if (closed_) {
    co_return Error(UV_EOF);
  }
  running_ = true;
  auto self = shared_from_this();
  auto run_source = std::make_shared<CancelSource>(CancelSource::Derived(token, loop_));
  run_source_ = run_source;
  UVPP_DEFER({
    running_ = false;
    if (run_source_ == run_source) {
      run_source_.reset();
    }
  });

  int exit_code = 0;
  for (;;) {
    auto frame = co_await ReadFrame(*stream_, options_.max_frame_bytes, run_source->Token());
    if (!frame) {
      exit_code = frame.error();
      break;
    }
    stats_.bytes_read += EncodedFrameSize(*frame);
    if (frame->type == MessageType::kRequest) {
      ++stats_.requests_received;
      if (active_.size() >= options_.max_concurrent_requests) {
        ++stats_.rejected_requests;
        Frame response;
        response.type = MessageType::kResponse;
        response.id = frame->id;
        response.status = UV_EAGAIN;
        auto sent = co_await SendFrame(response, run_source->Token());
        if (sent) {
          ++stats_.responses_sent;
        }
        continue;
      }
      if (active_.find(frame->id) != active_.end()) {
        ++stats_.protocol_errors;
        continue;
      }
      auto source = std::make_shared<CancelSource>(CancelSource::Derived(run_source->Token(), loop_));
      active_.emplace(frame->id, source);
      stats_.active_requests = active_.size();
#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
      if (options_.metrics) options_.metrics->AddPendingRequests(options_.tag, options_.transport, 1);
#endif
      UVPP_GO(loop_, self->HandleRequest(std::move(*frame), std::move(source), self));
    } else if (frame->type == MessageType::kNotify) {
      ++stats_.notifications_received;
      UVPP_GO(loop_, self->HandleNotify(std::move(*frame), self));
    } else if (frame->type == MessageType::kCancel) {
      ++stats_.cancels_received;
      auto it = active_.find(frame->id);
      if (it != active_.end()) {
        it->second->Cancel(UV_ECANCELED, "rpc request canceled by peer");
      }
    } else {
      // A server does not accept responses; count and ignore.
      ++stats_.protocol_errors;
    }
  }
  CancelActive(UV_ECANCELED, "rpc server stopped");
  if (exit_code == UV_EOF || closed_) {
    co_return Result<void>{};
  }
  co_return Error(exit_code);
}

void Server::Close() noexcept {
  if (closed_) {
    return;
  }
  closed_ = true;
  if (run_source_) {
    run_source_->Cancel(UV_ECANCELED, "rpc server closed");
  }
  CancelActive(UV_ECANCELED, "rpc server closed");
  if (stream_) {
    stream_->Close();
  }
}

}  // namespace rpc
}  // namespace uvpp

#endif  // UVPP_HAS_RPC
