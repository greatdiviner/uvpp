// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/stream.h>

#include <uvpp/core/detail/stream_state.h>
#include <uvpp/core/handle.h>
#include <uvpp/core/poll.h>
#include <uvpp/core/phases.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include <algorithm>
#include <cerrno>
#include <utility>

#if defined(__linux__)
#include <sys/sendfile.h>
#endif

namespace uvpp {

namespace {

/// `co_await` a half close. Same ownership rule as the other awaiters: the slot is
/// shared with the libuv callback, so a frame that dies first leaves a slot nobody
/// waits for instead of a callback resuming freed memory.
template <class HandleT>
class ShutdownAwaiter {
 public:
  ShutdownAwaiter(HandleT* handle, CancelToken token) noexcept
      : handle_(handle), token_(std::move(token)) {}

  ShutdownAwaiter(const ShutdownAwaiter&) = delete;
  ShutdownAwaiter& operator=(const ShutdownAwaiter&) = delete;

  ~ShutdownAwaiter() {
    hook_.Reset();
    if (slot_) {
      slot_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept { return handle_ == nullptr; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (handle_ == nullptr) {
      return false;
    }
    if (token_.cancelled()) {
      return false;
    }
    auto slot = std::make_shared<detail::StatusSlot>();
    slot->Arm(handle);
    const int rc = handle_->Shutdown([slot](int status) {
      if (slot->aborted) {
        return;  // the coroutine already observed UV_ECANCELED
      }
      slot->error = status;
      slot->Complete();
    });
    if (rc < 0) {
      slot->error = rc;
      return false;
    }
    slot_ = slot;
    if (token_.valid()) {
      hook_ = detail::HookRegistration(token_.state(), [slot]() { slot->Cancel(); });
    }
    return true;
  }

  Result<void> await_resume() const noexcept {
    if (!slot_) {
      return token_.cancelled() ? Result<void>(Error(UV_ECANCELED)) : Result<void>{};
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    return slot_->error < 0 ? Result<void>(Error(slot_->error)) : Result<void>{};
  }

 private:
  HandleT* handle_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

/// Registers "cancel the slot" as the token's hook. A plain function, because
/// GCC 11 refuses to build a `std::function` from a lambda that lives inside a
/// member function template ("declared using local type ... never defined").
detail::HookRegistration MakeSlotHook(const CancelToken& token,
                                      const std::shared_ptr<detail::StatusSlot>& slot) {
  if (!token.valid()) {
    return {};
  }
  return detail::HookRegistration(token.state(), [slot]() { slot->Cancel(); });
}

/// `co_await` any libuv call that takes a completion callback.
///
/// |submit| receives the callback and returns libuv's immediate status; it is
/// stored in the awaiter (a `std::function` in the coroutine frame), so the only
/// thing that has to outlive the suspension is the payload it captured - which is
/// the point: `WriteV`'s segments live in the caller's frame, and a coroutine
/// frame stays put while it is suspended.
template <class Submit>
class CallAwaiter {
 public:
  CallAwaiter(Submit submit, CancelToken token) : submit_(std::move(submit)), token_(std::move(token)) {}

  CallAwaiter(const CallAwaiter&) = delete;
  CallAwaiter& operator=(const CallAwaiter&) = delete;

  ~CallAwaiter() {
    hook_.Reset();
    if (slot_) {
      slot_->Abandon();
    }
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    auto slot = std::make_shared<detail::StatusSlot>();
    slot->Arm(handle);
    const int rc = submit_([slot](int status) {
      if (slot->aborted) {
        return;  // the coroutine already observed UV_ECANCELED
      }
      slot->error = status;
      slot->Complete();
    });
    if (rc < 0) {
      slot->error = rc;
      return false;  // complete inline through await_resume
    }
    slot_ = std::move(slot);
    if (token_.valid()) {
      hook_ = detail::HookRegistration(token_.state(), [slot = slot_]() { slot->Cancel(); });
    }
    return true;
  }

  Result<void> await_resume() const noexcept {
    if (!slot_) {
      return Result<void>{};
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    return slot_->error < 0 ? Result<void>(Error(slot_->error)) : Result<void>{};
  }

 private:
  Submit submit_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

/// `co_await` a wait for the write queue to fall to |low|.
///
/// Event driven, unlike `WaitForClose`: every write completion re-checks the queue
/// and wakes the eligible waiters (see `NotifyDrainWaiters`), so a busy connection
/// costs nothing while it waits. The handle closing fails the wait immediately
/// instead of leaving it parked until the loop stops.
template <class HandleT>
class DrainAwaiter {
 public:
  DrainAwaiter(HandleT* handle, std::size_t low, CancelToken token)
      : handle_(handle), low_(low), token_(std::move(token)) {}

  DrainAwaiter(const DrainAwaiter&) = delete;
  DrainAwaiter& operator=(const DrainAwaiter&) = delete;

  ~DrainAwaiter() {
    hook_.Reset();
    if (slot_) {
      if (core_ != nullptr) {
        detail::StreamRemoveDrain(core_, slot_.get());
      }
      slot_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept { return handle_ == nullptr || !handle_->IsOpen(); }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (handle_ == nullptr) {
      return false;
    }
    if (token_.cancelled()) {
      return false;
    }
    auto slot = std::make_shared<detail::StatusSlot>();
    slot->Arm(handle);
    core_ = detail::CoreOf(handle_);
    const int rc = detail::StreamAwaitDrain(core_, low_, slot);
    if (rc < 0) {
      slot->error = rc;
      return false;
    }
    if (rc == 0) {
      return false;  // already at or below the watermark
    }
    slot_ = std::move(slot);
    hook_ = MakeSlotHook(token_, slot_);
    return true;
  }

  Result<void> await_resume() const noexcept {
    if (!slot_) {
      if (handle_ != nullptr && (handle_->IsClosing() || !handle_->IsOpen())) {
        return Error(UV_ECANCELED);  // closed between await_ready and await_suspend
      }
      return token_.cancelled() ? Result<void>(Error(UV_ECANCELED)) : Result<void>{};
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    if (slot_->error < 0) {
      return Error(slot_->error);
    }
    // Woken by a write completion *or* by the handle closing: the latter must not
    // look like "the queue drained". Closing discards the queued bytes, so the
    // queue size also falls to zero - but the peer never received them. IsClosing
    // is the flag that is already set while uv_close is flushing, IsOpen only flips
    // once the close completed.
    if (handle_ != nullptr && (handle_->IsClosing() || !handle_->IsOpen())) {
      return Error(UV_ECANCELED);
    }
    return Result<void>{};
  }

 private:
  HandleT* handle_ = nullptr;
  std::size_t low_ = 0;
  Loop* loop_ = nullptr;
  HandleCore* core_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

/// Yields to the loop until the handle is closed.
///
/// libuv closes asynchronously, so "the close finished" is only observable after
/// its close callback ran - one or two loop iterations away. Yielding keeps the
/// loop responsive (a blocked `CloseAndWait()` would freeze every other
/// connection). The iteration cap is a safety valve: a handle that has no loop
/// driving it can never close, and spinning forever is worse than a timeout.
Task<Result<void>> WaitForClose(Handle* handle, CancelToken token) {
  constexpr int kMaxIterations = 4096;
  for (int i = 0; handle != nullptr && handle->IsOpen(); ++i) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (i >= kMaxIterations) {
      co_return Error(UV_ETIMEDOUT);
    }
    co_await SchedYield();
  }
  co_return Result<void>{};
}

}  // namespace

// --- framing helpers ----------------------------------------------------------

Task<Result<std::string>> Stream::Read(CancelToken token) {
  if (!pending_.empty()) {
    std::string out = std::move(pending_);
    pending_.clear();
    co_return out;
  }
  auto chunk = co_await ReadChunk(token);
  co_return chunk;
}

Task<Result<std::string_view>> Stream::ReadBorrowed(CancelToken token) {
  // Default: this transport has no view to lend, so take the chunk into the
  // per-stream scratch buffer and lend that. Still one copy, never an
  // allocation, and callers do not have to know which case they got.
  borrow_scratch_.clear();
  auto appended = co_await ReadInto(borrow_scratch_, std::move(token));
  if (!appended) co_return Error(appended.error());
  co_return std::string_view(borrow_scratch_.data(), *appended);
}

Task<Result<std::size_t>> Stream::ReadInto(std::string& dst, CancelToken token) {
  if (!pending_.empty()) {
    dst.append(pending_);
    const std::size_t n = pending_.size();
    pending_.clear();
    co_return n;
  }
  const std::size_t before = dst.size();
  auto chunk = co_await ReadChunk(token);
  if (!chunk) {
    co_return Error(chunk.error());
  }
  dst.append(*chunk);
  co_return dst.size() - before;
}

Task<Result<std::string>> Stream::ReadExactly(std::size_t bytes, CancelToken token) {
  std::string out;
  out.reserve(bytes);

  if (!pending_.empty()) {
    const std::size_t take = std::min(bytes, pending_.size());
    out.append(pending_, 0, take);
    pending_.erase(0, take);
  }

  while (out.size() < bytes) {
    auto chunk = co_await ReadChunk(token);
    if (!chunk) {
      co_return Error(chunk.error());  // UV_EOF: the peer closed mid-frame
    }
    const std::size_t need = bytes - out.size();
    if (chunk->size() <= need) {
      out.append(*chunk);
    } else {
      out.append(*chunk, 0, need);
      pending_.assign(*chunk, need, std::string::npos);  // keep the surplus
    }
  }
  co_return out;
}

Task<Result<std::string>> Stream::ReadAtMost(std::size_t max_bytes, CancelToken token) {
  if (max_bytes == 0) {
    co_return std::string{};
  }
  if (!pending_.empty()) {
    const std::size_t take = std::min(max_bytes, pending_.size());
    std::string out = pending_.substr(0, take);
    pending_.erase(0, take);
    co_return out;
  }
  auto chunk = co_await ReadChunk(token);
  if (!chunk) {
    co_return Error(chunk.error());
  }
  if (chunk->size() <= max_bytes) {
    co_return *chunk;
  }
  pending_.assign(*chunk, max_bytes, std::string::npos);
  co_return chunk->substr(0, max_bytes);
}

Task<Result<std::string>> Stream::ReadUntil(std::string_view delimiter, std::size_t limit,
                                            CancelToken token) {
  if (delimiter.empty()) {
    co_return Error(UV_EINVAL);
  }
  for (;;) {
    const std::size_t found = pending_.find(delimiter);
    if (found != std::string::npos) {
      const std::size_t end = found + delimiter.size();
      std::string line = pending_.substr(0, end);
      pending_.erase(0, end);
      co_return line;
    }
    if (pending_.size() > limit) {
      co_return Error(UV_EMSGSIZE);  // buffer kept: the caller decides what next
    }

    auto chunk = co_await ReadChunk(token);
    if (!chunk) {
      if (IsError(chunk, UV_EOF) && !pending_.empty()) {
        std::string tail = std::move(pending_);
        pending_.clear();
        co_return tail;  // last, unterminated message
      }
      co_return Error(chunk.error());
    }
    if (!chunk->empty()) {
      pending_.append(*chunk);
    }
  }
}

// --- base class ---------------------------------------------------------------

Task<Result<void>> Stream::AwaitWritable(CancelToken token) {
  if (write_high_watermark_ == 0 || !IsOpen() || WriteQueueSize() <= write_high_watermark_) {
    co_return Result<void>{};
  }
  // Resume well below the watermark: waking at the watermark itself would mean one
  // write, one wait, one write, one wait.
  auto awaited = co_await Drain(write_high_watermark_ / 4, std::move(token));
  co_return awaited;
}

Task<Result<void>> Stream::Drain(std::size_t low, CancelToken token) {
  // A transport that does not override Drain() has no queue to watch (a mock, a
  // future in-memory stream): yielding is enough, and it keeps the semantics
  // "returns once the queue is low" instead of "returns immediately".
  constexpr int kMaxIterations = 4096;
  for (int i = 0;; ++i) {
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    if (WriteQueueSize() <= low) {
      co_return Result<void>{};
    }
    if (!IsOpen()) {
      co_return Error(UV_ECANCELED);
    }
    if (i >= kMaxIterations) {
      co_return Error(UV_ETIMEDOUT);
    }
    co_await SchedYield();
  }
}

// --- TcpStream ----------------------------------------------------------------

TcpStream::TcpStream(std::shared_ptr<Tcp> tcp) noexcept : tcp_(std::move(tcp)) {}

std::shared_ptr<TcpStream> TcpStream::Create(std::shared_ptr<Tcp> tcp) {
  if (!tcp) {
    return nullptr;
  }
  return std::shared_ptr<TcpStream>(new TcpStream(std::move(tcp)));
}

std::shared_ptr<TcpStream> TcpStream::Adopt(Loop* loop, int fd, int* error) {
  if (loop == nullptr || fd < 0) {
    if (error != nullptr) *error = UV_EINVAL;
    return nullptr;
  }
  int create_error = 0;
  std::shared_ptr<Tcp> tcp = Tcp::Create(loop, &create_error);
  if (!tcp) {
    if (error != nullptr) *error = create_error;
    return nullptr;
  }
  const int rc = tcp->Adopt(fd);
  if (rc < 0) {
    if (error != nullptr) *error = rc;
    // `uv_tcp_open()` failed, so nothing owns |fd| yet and closing the handle
    // must not touch it: close the handle without a close callback doing IO.
    tcp->Close();
    return nullptr;
  }
  if (error != nullptr) *error = 0;
  return TcpStream::Create(std::move(tcp));
}

Loop* TcpStream::loop() const noexcept { return tcp_ ? tcp_->loop() : nullptr; }
#if defined(__linux__)
namespace {

/// Parks the coroutine until the socket is writable again. `sendfile(2)` on a
/// non-blocking socket stops with EAGAIN once the kernel send buffer is full, and
/// all it needs then is a wakeup - a poll handle is exactly that, without the
/// thread-pool round trip `uv_fs_sendfile` would cost.
struct WritableAwaiter {
  Poll* poll = nullptr;
  bool ready = false;
  int status = 0;

  bool await_ready() const noexcept { return ready; }

  bool await_suspend(std::coroutine_handle<> handle) {
    status = 0;
    const int rc = poll->Start(Poll::kWritable, [this, handle](int result, unsigned) {
      status = result;
      poll->Stop();
      detail::ResumeCoroutine(handle);
    });
    return rc == 0;
  }

  Result<void> await_resume() const {
    return status < 0 ? Result<void>(Error(status)) : Result<void>{};
  }
};

}  // namespace
#endif

Task<Result<std::size_t>> TcpStream::SendFile(int in_fd, std::int64_t offset,
                                              std::size_t length, CancelToken token) {
#if defined(__linux__)
  if (in_fd < 0) co_return Error(UV_EBADF);
  uv_os_sock_t sock = 0;
  if (tcp_ == nullptr || tcp_->NativeSocket(&sock) != 0) co_return Error(UV_EBADF);
  // sendfile(2) writes to the descriptor itself, so anything still held back
  // has to go out first or it would land after the file body.
  if (!out_buf_.empty()) {
    auto flushed = co_await FlushBufferedAsync(token);
    if (!flushed) co_return Error(flushed.error());
  }

  off_t cursor = static_cast<off_t>(offset);
  std::size_t sent = 0;
  std::shared_ptr<Poll> poll;
  while (sent < length) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    const ssize_t moved = ::sendfile(static_cast<int>(sock), in_fd, &cursor, length - sent);
    if (moved > 0) {
      sent += static_cast<std::size_t>(moved);
      continue;
    }
    if (moved == 0) break;  // the file ended before `length` bytes
    const int err = errno;
    if (err == EINTR) continue;
    if (err != EAGAIN && err != EWOULDBLOCK) co_return Error(-err);
    if (poll == nullptr) {
      int error = 0;
      poll = Poll::FromSocket(loop(), sock, &error);
      if (poll == nullptr) co_return Error(error);
    }
    auto writable = co_await WritableAwaiter{poll.get()};
    if (!writable) co_return Error(writable.error());
  }
  co_return sent;
#else
  (void)in_fd;
  (void)offset;
  (void)length;
  (void)token;
  co_return Error(UV_ENOSYS);
#endif
}

TcpStream::~TcpStream() {
  if (flush_check_ != nullptr) {
    flush_check_->Stop();
    flush_check_.reset();
  }
}

bool TcpStream::IsOpen() const noexcept { return tcp_ && tcp_->IsOpen(); }

int TcpStream::NativeFd() const noexcept {
  int sock = -1;
  if (tcp_ == nullptr || tcp_->NativeSocket(&sock) != 0) return -1;
  return sock;
}

std::string TcpStream::LocalName() const { return tcp_ ? tcp_->Local().ToString() : std::string(); }

std::string TcpStream::PeerName() const { return tcp_ ? tcp_->Remote().ToString() : std::string(); }

Endpoint TcpStream::local_endpoint() const { return tcp_ ? tcp_->Local() : Endpoint{}; }

Endpoint TcpStream::peer_endpoint() const { return tcp_ ? tcp_->Remote() : Endpoint{}; }

Task<Result<std::string>> TcpStream::ReadChunk(CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EOF);
  }
  auto awaited = co_await ReadFrom(tcp_.get(), std::move(token));
  co_return awaited;
}

Task<Result<std::size_t>> TcpStream::ReadInto(std::string& dst, CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EOF);
  }
  if (!pending_.empty()) {
    co_return co_await Stream::ReadInto(dst, std::move(token));
  }
  auto awaited = co_await ReadIntoFrom(tcp_.get(), dst, std::move(token));
  co_return awaited;
}

Task<Result<std::string_view>> TcpStream::ReadBorrowed(CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EOF);
  }
  if (!pending_.empty()) {
    // Framing helpers buffered bytes first: lend them from the scratch buffer.
    co_return co_await Stream::ReadBorrowed(std::move(token));
  }
  auto viewed = co_await ReadViewFrom(tcp_.get(), std::move(token));
  co_return viewed;
}

void TcpStream::ScheduleFlush() {
  if (flush_armed_) return;
  auto arm = [this] { OnFlushCheck(); };
  if (flush_check_ == nullptr) {
    int error = 0;
    auto created = Check::Create(loop(), arm, &error);
    if (created == nullptr) return;
    flush_check_ = std::move(created);
  }
  flush_armed_ = true;
  (void)flush_check_->Start(arm);
}

void TcpStream::OnFlushCheck() {
  flush_armed_ = false;
  if (flush_check_ != nullptr) flush_check_->Stop();
  // A full socket re-arms: the next loop turn tries again.
  if (!FlushBuffered()) ScheduleFlush();
}

bool TcpStream::FlushBuffered() {
  while (!out_buf_.empty()) {
    if (!tcp_ || !tcp_->IsOpen()) {
      out_buf_.clear();
      return true;
    }
    const int rc = tcp_->TryWrite(std::string_view(out_buf_));
    if (rc > 0) {
      const auto taken = static_cast<std::size_t>(rc);
      if (taken >= out_buf_.size()) {
        out_buf_.clear();
        return true;
      }
      out_buf_.erase(0, taken);
      continue;
    }
    if (rc == 0) return false;
    if (rc == UV_EAGAIN || rc == UV_ENOSPC) return false;
    out_buf_.clear();  // dead socket: the close path reports it
    return true;
  }
  return true;
}

Task<Result<void>> TcpStream::FlushBufferedAsync(CancelToken token) {
  if (out_buf_.empty()) co_return Result<void>{};
  std::string data = std::move(out_buf_);
  out_buf_.clear();
  const std::string_view one(data);
  const std::span<const std::string_view> parts(&one, 1);
  auto written = co_await WriteVUncorked(parts, std::move(token));
  if (!written) co_return Error(written.error());
  co_return Result<void>{};
}

Task<Result<std::size_t>> TcpStream::WriteV(std::span<const std::string_view> parts,
                                            CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  std::size_t total = 0;
  for (const std::string_view& part : parts) {
    total += part.size();
  }
  if (total == 0) {
    co_return std::size_t{0};
  }
  // Nothing held back and nothing to batch with: a large write goes straight to
  // the kernel instead of being copied into a buffer that would flush at once.
  if (out_buf_.empty() && total >= kEagerFlushBytes) {
    co_return co_await WriteVUncorked(parts, std::move(token));
  }
  for (const std::string_view& part : parts) {
    out_buf_.append(part.data(), part.size());
  }
  if (out_buf_.size() >= kEagerFlushBytes) {
    auto flushed = co_await FlushBufferedAsync(std::move(token));
    if (!flushed) co_return Error(flushed.error());
  } else {
    // Leave it in the buffer: the next read that would block, the loop turn,
    // an explicit `Drain`, `Shutdown` or `Close` takes it out.
    ScheduleFlush();
  }
  co_return total;
}

Task<Result<std::size_t>> TcpStream::WriteVUncorked(std::span<const std::string_view> parts,
                                                    CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  auto ready = co_await AwaitWritable(token);
  if (!ready) {
    co_return Error(ready.error());
  }
  std::size_t total = 0;
  for (const std::string_view& part : parts) {
    total += part.size();
  }
  if (total == 0) {
    co_return std::size_t{0};
  }

  // --- fast path: hand the iovecs straight to the kernel ---------------------
  //
  // A keep-alive response is usually two segments (head + body) that the socket
  // buffer can take whole, so the common case needs no request object, no pooled
  // buffer and no copy - which is exactly how nginx does it (writev first, buffer
  // only when it comes back short). `uv_try_write` never retains the pointers, so
  // the caller's lifetime is sufficient; on a short write the bytes already
  // accepted are removed and the rest goes through the buffering path.
  std::span<const std::string_view> pending = parts;
  if (parts.size() <= 16) {
    const int tried = tcp_->TryWriteV(parts);
    if (tried >= 0) {
      const std::size_t accepted = static_cast<std::size_t>(tried);
      if (accepted >= total) {
        co_return total;
      }
      if (accepted > 0) {
        std::string_view rest[16];
        std::size_t count = 0;
        std::size_t skip = accepted;
        for (const std::string_view& part : parts) {
          if (skip >= part.size()) {
            skip -= part.size();
            continue;
          }
          rest[count++] = part.substr(skip);
          skip = 0;
        }
        if (count == 0) {
          co_return total;
        }
        pending = std::span<const std::string_view>(rest, count);
      }
    } else if (tried != UV_EAGAIN && tried != UV_ENOSPC) {
      co_return Error(tried);
    }
  }

  Tcp* handle = tcp_.get();
  CallAwaiter<std::function<int(std::function<void(int)>)>> awaiter(
      [handle, pending](std::function<void(int)> done) {
        return handle->WriteV(pending, std::move(done));
      },
      std::move(token));
  auto written = co_await awaiter;
  if (!written) {
    co_return Error(written.error());
  }
  co_return total;
}

int TcpStream::TryAppendParts(std::span<const std::string_view> parts) {
  if (!tcp_ || !tcp_->IsOpen()) return UV_EPIPE;
  std::size_t total = 0;
  for (const std::string_view& part : parts) total += part.size();
  if (total == 0) return 0;
  // Past the ceiling the caller must take the suspending path: this one can only
  // grow the buffer, never flush it.
  if (out_buf_.size() + total >= kEagerFlushBytes) return UV_EAGAIN;
  for (const std::string_view& part : parts) {
    out_buf_.append(part.data(), part.size());
  }
  ScheduleFlush();
  return static_cast<int>(total);
}

bool TcpStream::FlushBatchNow() {
  if (out_buf_.empty()) return true;
  if (FlushBuffered()) {
    // Bytes are out: the deferred check has nothing left to do.
    if (flush_check_ != nullptr && flush_armed_) {
      flush_check_->Stop();
      flush_armed_ = false;
    }
    return true;
  }
  return false;
}

int TcpStream::TryWrite(std::string_view data) {
  if (!tcp_ || !tcp_->IsOpen()) return UV_EPIPE;
  // Held bytes would be passed by whatever this call writes; answer EAGAIN so
  // the caller takes the ordered `WriteV` path instead.
  if (!out_buf_.empty()) return UV_EAGAIN;
  return tcp_->TryWrite(data);
}

Task<Result<std::size_t>> TcpStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                 std::string_view slice, CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  if (!owner) {
    co_return Error(UV_EINVAL);
  }
  // Bytes already accepted by `WriteV` must reach the socket before these ones,
  // or a corked batch would jump the queue.
  if (!out_buf_.empty()) {
    auto flushed = co_await FlushBufferedAsync(token);
    if (!flushed) co_return Error(flushed.error());
  }
  auto ready = co_await AwaitWritable(token);
  if (!ready) {
    co_return Error(ready.error());
  }
  const std::size_t size = slice.empty() ? owner->Size() : slice.size();
  Tcp* handle = tcp_.get();
  std::shared_ptr<const ByteBuffer> keep = owner;
  CallAwaiter<std::function<int(std::function<void(int)>)>> awaiter(
      [handle, keep, slice](std::function<void(int)> done) {
        return handle->WriteShared(std::move(keep), slice, std::move(done));
      },
      std::move(token));
  auto written = co_await awaiter;
  if (!written) {
    co_return Error(written.error());
  }
  co_return size;
}

std::size_t TcpStream::WriteQueueSize() const noexcept {
  return (tcp_ ? tcp_->WriteQueueSize() : 0) + out_buf_.size();
}

Task<Result<void>> TcpStream::Drain(std::size_t low, CancelToken token) {
  if (!tcp_) {
    co_return Error(UV_EBADF);
  }
  if (!out_buf_.empty()) {
    auto flushed = co_await FlushBufferedAsync(token);
    if (!flushed) co_return Error(flushed.error());
  }
  DrainAwaiter<Tcp> awaiter(tcp_.get(), low, std::move(token));
  auto awaited = co_await awaiter;
  co_return awaited;
}

void TcpStream::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  if (tcp_) {
    tcp_->SetWritePool(std::move(pool));
  }
}

Task<Result<void>> TcpStream::Shutdown(CancelToken token) {
  if (!tcp_ || !tcp_->IsOpen()) {
    co_return Result<void>{};  // already gone: half close is a no-op
  }
  if (!out_buf_.empty()) {
    auto flushed = co_await FlushBufferedAsync(token);
    if (!flushed) co_return Error(flushed.error());
  }
  ShutdownAwaiter<Tcp> awaiter(tcp_.get(), std::move(token));
  auto awaited = co_await awaiter;
  co_return awaited;
}

Task<Result<void>> TcpStream::WaitClosed(CancelToken token) {
  auto awaited = co_await WaitForClose(tcp_.get(), std::move(token));
  co_return awaited;
}

void TcpStream::Close() noexcept {
  if (!out_buf_.empty()) FlushBuffered();  // cannot suspend here: best effort
  if (tcp_) {
    tcp_->Close();
  }
}

// --- TcpListener --------------------------------------------------------------

TcpListener::TcpListener(std::shared_ptr<Tcp> server) noexcept : server_(std::move(server)) {}

std::shared_ptr<TcpListener> TcpListener::Create(std::shared_ptr<Tcp> server) {
  if (!server) {
    return nullptr;
  }
  return std::shared_ptr<TcpListener>(new TcpListener(std::move(server)));
}

Result<std::shared_ptr<TcpListener>> TcpListener::Listen(Loop* loop, const Endpoint& local,
                                                         ListenOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  int rc = 0;
  auto server = Tcp::Create(loop, &rc);
  if (!server) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  if (options.reuse_port) {
    rc = server->Bind(local, UV_TCP_REUSEPORT);
  } else {
    rc = server->Bind(local);
  }
  if (rc < 0) {
    return Error(rc);
  }
  rc = server->SetAcceptNoDelay(options.tcp_no_delay);
  if (rc < 0) {
    return Error(rc);
  }
  rc = server->Listen(options.backlog);
  if (rc < 0) {
    return Error(rc);
  }
  return Create(std::move(server));
}

Result<std::shared_ptr<TcpListener>> TcpListener::Listen(const Endpoint& local, int backlog) {
  Loop* loop = Loop::Current();
  if (loop == nullptr) {
    return Error(UV_EBADF);  // no loop thread: the caller must name one
  }
  ListenOptions options;
  options.backlog = backlog;
  return Listen(loop, local, options);
}

Loop* TcpListener::loop() const noexcept { return server_ ? server_->loop() : nullptr; }

bool TcpListener::IsOpen() const noexcept { return server_ && server_->IsOpen(); }

Endpoint TcpListener::local_endpoint() const { return server_ ? server_->Local() : Endpoint{}; }

Task<Result<std::shared_ptr<Stream>>> TcpListener::Accept(CancelToken token) {
  if (!server_) {
    co_return Error(UV_EBADF);
  }
  AcceptAwaiter awaiter(server_.get());
  awaiter.OnToken(std::move(token));
  auto accepted = co_await awaiter;
  if (!accepted) {
    co_return Error(accepted.error());  // UV_EOF once the listener is closed
  }
  co_return std::static_pointer_cast<Stream>(TcpStream::Create(std::move(*accepted)));
}

void TcpListener::Close() noexcept {
  if (server_) {
    server_->Close();
  }
}

// --- PipeStream ---------------------------------------------------------------

PipeStream::PipeStream(std::shared_ptr<Pipe> pipe) noexcept : pipe_(std::move(pipe)) {}

std::shared_ptr<PipeStream> PipeStream::Create(std::shared_ptr<Pipe> pipe) {
  if (!pipe) {
    return nullptr;
  }
  return std::shared_ptr<PipeStream>(new PipeStream(std::move(pipe)));
}

Loop* PipeStream::loop() const noexcept { return pipe_ ? pipe_->loop() : nullptr; }

bool PipeStream::IsOpen() const noexcept { return pipe_ && pipe_->IsOpen(); }

std::string PipeStream::LocalName() const { return pipe_ ? pipe_->LocalName() : std::string(); }

std::string PipeStream::PeerName() const { return pipe_ ? pipe_->PeerName() : std::string(); }

Task<Result<std::string>> PipeStream::ReadChunk(CancelToken token) {
  if (!pipe_ || !pipe_->IsOpen()) {
    co_return Error(UV_EOF);
  }
  auto awaited = co_await ReadFrom(pipe_.get(), std::move(token));
  co_return awaited;
}

Task<Result<std::size_t>> PipeStream::WriteV(std::span<const std::string_view> parts,
                                             CancelToken token) {
  if (!pipe_ || !pipe_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  auto ready = co_await AwaitWritable(token);
  if (!ready) {
    co_return Error(ready.error());
  }
  std::size_t total = 0;
  for (const std::string_view& part : parts) {
    total += part.size();
  }
  Pipe* handle = pipe_.get();
  CallAwaiter<std::function<int(std::function<void(int)>)>> awaiter(
      [handle, parts](std::function<void(int)> done) { return handle->WriteV(parts, std::move(done)); },
      std::move(token));
  auto written = co_await awaiter;
  if (!written) {
    co_return Error(written.error());
  }
  co_return total;
}

Task<Result<std::size_t>> PipeStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                  std::string_view slice, CancelToken token) {
  if (!pipe_ || !pipe_->IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  if (!owner) {
    co_return Error(UV_EINVAL);
  }
  auto ready = co_await AwaitWritable(token);
  if (!ready) {
    co_return Error(ready.error());
  }
  const std::size_t size = slice.empty() ? owner->Size() : slice.size();
  Pipe* handle = pipe_.get();
  std::shared_ptr<const ByteBuffer> keep = owner;
  CallAwaiter<std::function<int(std::function<void(int)>)>> awaiter(
      [handle, keep, slice](std::function<void(int)> done) {
        return handle->WriteShared(std::move(keep), slice, std::move(done));
      },
      std::move(token));
  auto written = co_await awaiter;
  if (!written) {
    co_return Error(written.error());
  }
  co_return size;
}

std::size_t PipeStream::WriteQueueSize() const noexcept { return pipe_ ? pipe_->WriteQueueSize() : 0; }

Task<Result<void>> PipeStream::Drain(std::size_t low, CancelToken token) {
  if (!pipe_) {
    co_return Error(UV_EBADF);
  }
  DrainAwaiter<Pipe> awaiter(pipe_.get(), low, std::move(token));
  auto awaited = co_await awaiter;
  co_return awaited;
}

void PipeStream::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  if (pipe_) {
    pipe_->SetWritePool(std::move(pool));
  }
}

Task<Result<void>> PipeStream::Shutdown(CancelToken token) {
  if (!pipe_ || !pipe_->IsOpen()) {
    co_return Result<void>{};
  }
  ShutdownAwaiter<Pipe> awaiter(pipe_.get(), std::move(token));
  auto awaited = co_await awaiter;
  co_return awaited;
}

Task<Result<void>> PipeStream::WaitClosed(CancelToken token) {
  auto awaited = co_await WaitForClose(pipe_.get(), std::move(token));
  co_return awaited;
}

void PipeStream::Close() noexcept {
  if (pipe_) {
    pipe_->Close();
  }
}

// --- PipeListener -------------------------------------------------------------

PipeListener::PipeListener(std::shared_ptr<Pipe> server, int backlog)
    : server_(std::move(server)),
      queue_(std::make_shared<Channel<std::shared_ptr<Pipe>>>(backlog > 0 ? backlog : 1)) {}

Result<std::shared_ptr<PipeListener>> PipeListener::Listen(Loop* loop, const std::string& name,
                                                          ListenOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  const int backlog = options.backlog;
  int rc = 0;
  auto server = Pipe::Create(loop, &rc);
  if (!server) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  rc = server->Bind(name);
  if (rc < 0) {
    return Error(rc);
  }

  auto listener = std::shared_ptr<PipeListener>(new PipeListener(std::move(server), backlog));
  auto queue = listener->queue_;
  rc = listener->server_->Listen(backlog, [queue](int status, std::shared_ptr<Pipe> connection) {
    if (status < 0 || !connection) {
      return;
    }
    if (!queue->TrySend(std::move(connection))) {
      // Queue full (or the listener is closing): push back instead of growing -
      // the new connection is dropped here (its shared_ptr release requests the
      // close), and the ones already queued keep their place.
    }
  });
  if (rc < 0) {
    return Error(rc);
  }
  return listener;
}

Result<std::shared_ptr<PipeListener>> PipeListener::Listen(const std::string& name, int backlog) {
  Loop* loop = Loop::Current();
  if (loop == nullptr) {
    return Error(UV_EBADF);  // no loop thread: the caller must name one
  }
  ListenOptions options;
  options.backlog = backlog;
  return Listen(loop, name, options);
}

Loop* PipeListener::loop() const noexcept { return server_ ? server_->loop() : nullptr; }

bool PipeListener::IsOpen() const noexcept { return server_ && server_->IsOpen(); }

// A pipe is addressed by name, not by an address: `local_endpoint()` stays empty
// (the base default) and this is the accessor that answers.
std::string PipeListener::local_name() const { return server_ ? server_->LocalName() : std::string(); }

Task<Result<std::shared_ptr<Stream>>> PipeListener::Accept(CancelToken token) {
  if (!queue_) {
    co_return Error(UV_EBADF);
  }
  auto accepted = co_await queue_->Recv(std::move(token));
  if (!accepted) {
    co_return Error(accepted.error());  // UV_EOF once the listener is closed
  }
  co_return std::static_pointer_cast<Stream>(PipeStream::Create(std::move(*accepted)));
}

void PipeListener::Close() noexcept {
  if (server_) {
    server_->Close();
  }
  if (queue_) {
    queue_->Close();  // parked Accept() calls finish with UV_EOF
  }
}

}  // namespace uvpp
