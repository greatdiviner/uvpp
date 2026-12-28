// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/detail/stream_state.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#if defined(UVPP_HAS_FS)
#include <uvpp/platform/fs.h>
#endif
#include <uvpp/transport/pipe.h>
#include <uvpp/platform/resolve.h>
#include <uvpp/core/result.h>
#include <uvpp/core/signal.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>

#include <coroutine>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {

class Work;

namespace detail {

/// Shared result slot of one awaited libuv operation.
///
/// The callback owns a shared_ptr to it, the awaiter owns another one. That is
/// what makes abandoning an operation safe: if the frame goes away while the
/// request is still in flight (cancellation, loop teardown, a dropped task), the
/// late callback completes a slot nobody waits for instead of resuming freed
/// memory - the classic way coroutine wrappers crash.
///
/// |error| holds the libuv code, |result| the value, and |aborted| is set when
/// the await was cancelled: the operation may still finish inside libuv, but the
/// coroutine has to observe UV_ECANCELED.
template <class T>
struct IoSlot : Op {
  T result{};
  int error = 0;
  bool aborted = false;

  void Cancel() noexcept {
    aborted = true;
    Complete();
  }
};

using StatusSlot = IoSlot<int>;

}  // namespace detail

// --- connect ------------------------------------------------------------------

/// `co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:80"))`.
///
/// The first argument stays explicit (the Tcp owns the socket; the awaiter only
/// borrows it). Loop and cancellation token are injected by the promise.
class UVPP_API TcpConnectAwaiter {
 public:
  TcpConnectAwaiter(Tcp* tcp, Endpoint remote) noexcept;
  TcpConnectAwaiter(Tcp* tcp, Endpoint remote, CancelToken token) noexcept;
  ~TcpConnectAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return tcp_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

 private:
  Tcp* tcp_ = nullptr;
  Loop* loop_ = nullptr;
  Endpoint remote_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

inline TcpConnectAwaiter ConnectTo(Tcp* tcp, Endpoint remote) noexcept {
  return TcpConnectAwaiter(tcp, std::move(remote));
}

/// Same, with an explicit token: needed when one operation has to obey two sources
/// of cancellation (the caller's and a per-attempt deadline), which is what a
/// Happy Eyeballs race does. The promise only injects its own token when the
/// awaiter has none, so the explicit one wins.
inline TcpConnectAwaiter ConnectTo(Tcp* tcp, Endpoint remote, CancelToken token) noexcept {
  // A prvalue return: the awaiter is deliberately not copyable or movable.
  return TcpConnectAwaiter(tcp, std::move(remote), std::move(token));
}

/// Same for uvpp::Pipe (Unix domain socket / Windows named pipe).
class UVPP_API PipeConnectAwaiter {
 public:
  PipeConnectAwaiter(Pipe* pipe, std::string name);
  ~PipeConnectAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return pipe_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

 private:
  Pipe* pipe_ = nullptr;
  Loop* loop_ = nullptr;
  std::string name_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

inline PipeConnectAwaiter ConnectPipe(Pipe* pipe, std::string name) {
  return PipeConnectAwaiter(pipe, std::move(name));
}

// --- accept -------------------------------------------------------------------

/// `co_await Accept(server)` - the next connection of a Listen(backlog) server.
///
///     for (;;) {
///       auto accepted = co_await Accept(server.get());
///       if (!accepted) break;                 // UV_ECANCELED / UV_EOF
///       UVPP_GO(loop, Serve((*accepted).get()));
///     }
class UVPP_API AcceptAwaiter {
 public:
  explicit AcceptAwaiter(Tcp* server) noexcept : server_(server) {}
  ~AcceptAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept { return server_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::shared_ptr<Tcp>> await_resume() noexcept;

 private:
  Tcp* server_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::AcceptSlot> slot_;
  detail::HookRegistration hook_;
};

inline AcceptAwaiter Accept(Tcp* server) noexcept { return AcceptAwaiter(server); }

// --- signals ------------------------------------------------------------------

/// `co_await NextSignal(sig)` - one delivery of the watched signal, Go's
/// `sig := <-ch` after `signal.Notify(ch, syscall.SIGTERM)`.
///
/// Resolves with the signal number, or with an error:
///   * UV_ECANCELED - the token fired first (a Deadline is just a token);
///   * UV_EOF       - the Signal was closed, so no delivery can ever arrive.
/// The Signal keeps its callback: deliveries go to the oldest parked waiter, and
/// to the callback (if any) when nobody is waiting.
class UVPP_API SignalAwaiter {
 public:
  explicit SignalAwaiter(Signal* signal, CancelToken token = {}) noexcept
      : signal_(signal), token_(std::move(token)) {}
  ~SignalAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept { return signal_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<int> await_resume() noexcept;

 private:
  Signal* signal_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::SignalSlot> slot_;
  detail::HookRegistration hook_;
};

inline SignalAwaiter NextSignal(Signal* signal, CancelToken token = {}) noexcept {
  return SignalAwaiter(signal, std::move(token));
}

// --- write / read -------------------------------------------------------------

/// The callback transports (`Tcp`, `Pipe`) take a chunk and hand it to a callback;
/// the awaiters below need exactly that shape. Anything else that *is* a `Stream`
/// - KCP, a filter chain, a mock - does not have `ReadStart`/`Write`, so it is
/// excluded here and picked up by the `Stream*` overloads in `stream.h` instead.
/// Without this constraint a mistyped pointer deduces into the template and fails
/// deep inside `await_suspend` instead of resolving to the polymorphic overload.
template <class S>
concept CallbackTransport = requires(S* stream) {
  stream->ReadStop();
  stream->ReadStart([](int status, std::string_view data) { (void)status; (void)data; });
  stream->Write(std::string_view{}, [](int status) { (void)status; });
};

/// `co_await WriteTo(tcp, payload)` - the whole buffer, or an error.
///
/// |payload| only has to live until the co_await statement ends: Write() copies
/// it before returning. Works for Tcp and Pipe (same Write()/ReadStart() shape).
template <CallbackTransport Stream>
class StreamWriteAwaiter {
 public:
  StreamWriteAwaiter(Stream* stream, std::string_view payload) noexcept
      : stream_(stream), payload_(payload) {}

  StreamWriteAwaiter(Stream* stream, std::string_view payload, CancelToken token) noexcept
      : stream_(stream), payload_(payload), token_(std::move(token)) {}

  ~StreamWriteAwaiter() {
    hook_.Reset();
    if (slot_) {
      slot_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return stream_ == nullptr; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr) {
      return false;
    }
    if (token_.cancelled()) {
      return false;
    }
    auto slot = std::make_shared<detail::StatusSlot>();
    slot->Arm(handle);
    const int rc = stream_->Write(payload_, [slot](int status) {
      if (slot->aborted) {
        return;  // the coroutine already observed UV_ECANCELED
      }
      slot->error = status;
      slot->Complete();
    });
    if (rc < 0) {
      slot->error = rc;
      slot->Abandon();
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
  Stream* stream_ = nullptr;
  Loop* loop_ = nullptr;
  std::string_view payload_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

template <CallbackTransport Stream>
inline StreamWriteAwaiter<Stream> WriteTo(Stream* stream, std::string_view payload) noexcept {
  return StreamWriteAwaiter<Stream>(stream, payload);
}

/// `co_await WriteTo(tcp, payload, token)` - the explicit token wins over the
/// frame's own, so a shared helper can bound a write the caller did not.
template <CallbackTransport Stream>
inline StreamWriteAwaiter<Stream> WriteTo(Stream* stream, std::string_view payload,
                                          CancelToken token) noexcept {
  return StreamWriteAwaiter<Stream>(stream, payload, std::move(token));
}

/// `co_await ReadFrom(tcp)` - one chunk, then ReadStop() and resume.
///
/// One chunk, not "until EOF": that is what the socket does and it keeps
/// backpressure in the caller's hands. EOF is an error code, like Go's io.EOF:
///
///     for (;;) {
///       Result<std::string> chunk = co_await ReadFrom(tcp);
///       if (IsError(chunk, UV_EOF)) break;
///       if (!chunk) co_return Error(chunk.error());
///       handle(*chunk);
///     }
template <CallbackTransport Stream>
class StreamReadAwaiter {
 public:
  explicit StreamReadAwaiter(Stream* stream) noexcept : stream_(stream) {}
  StreamReadAwaiter(Stream* stream, CancelToken token) noexcept
      : stream_(stream), token_(std::move(token)) {}

  ~StreamReadAwaiter() {
    hook_.Reset();
    if (slot_raw_ != nullptr) {
      slot_raw_->Abandon();
    }
    if (slot_) {
      slot_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() noexcept {
    if (stream_ == nullptr) return true;
    // A chunk that arrived while nobody was parked - or a terminal status - is
    // handed straight out, without suspending. This is what lets the read stay
    // registered across calls: a keep-alive loop would otherwise pay an
    // `epoll_ctl` DEL and ADD on every single request.
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      detail::ReadSlot* slot = stream_->ReadSlotPtr();
      if (slot != nullptr && slot->has_cached_chunk()) {
        slot_raw_ = slot;
        return true;
      }
    }
    return false;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr) {
      return false;
    }
    if (token_.cancelled()) {
      return false;
    }
    // A transport that owns a read slot (Tcp, Pipe) takes the allocation-free
    // path; anything else - a mock, a user transport, a stream adapter written
    // against the documented ReadStart() shape - keeps the old one.
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      return SuspendOnStreamSlot(handle);
    } else {
      return SuspendOnOwnSlot(handle);
    }
  }

  Result<std::string> await_resume() noexcept {
    if (slot_raw_ != nullptr) {
      detail::ReadSlot* slot = slot_raw_;
      slot_raw_ = nullptr;
      // Every exit path clears the slot. `Cancel()` completes the op, so
      // `completed` is set by the time we get here; leaving it (or `aborted`)
      // behind would make the next read on the same connection consume a stale
      // chunk and report the previous cancellation again.
      const bool aborted = slot->aborted;
      slot->aborted = false;
      slot->completed = false;
      if (aborted) {
        slot->ClearQueued();
        slot->status = 0;
        return Error(UV_ECANCELED);
      }
      // The read stays registered: one chunk per co_await is still the
      // contract, but the registration is not torn down and rebuilt around it.
      // Chunks that landed early are queued and handed out here, so nothing is
      // ever declined (and therefore lost) while the callback waits.
      if (slot->queued() != 0) {
        return Result<std::string>(slot->TakeFront());
      }
      if (slot->status < 0) {
        return Error(slot->status);
      }
      return Result<std::string>(slot->TakeFront());
    }
    if (!slot_) {
      return token_.cancelled() ? Result<std::string>(Error(UV_ECANCELED))
                                : Result<std::string>(Error(UV_EINVAL));
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    // One chunk per co_await: stop reading before handing the bytes out, so the
    // next ReadFrom() starts a fresh read exactly when the caller asks for one.
    stream_->ReadStop();
    if (slot_->error < 0) {
      return Error(slot_->error);
    }
    return std::move(slot_->result);
  }

 private:
  /// The chunk lands in the stream's own slot, so the callback captures a plain
  /// pointer: trivially copyable, inside std::function's inline buffer, no
  /// allocation - and no shared_ptr, no control block, per chunk.
  bool SuspendOnStreamSlot(std::coroutine_handle<> handle) {
    detail::ReadSlot* slot = stream_->ReadSlotPtr();
    if (slot == nullptr) {
      return false;  // handle already gone: await_resume reports UV_EINVAL
    }
    slot->Rearm(handle);
    slot_raw_ = slot;
    if (!slot->listening) {
      const int rc = stream_->ReadStart([slot](int status, std::string_view data) {
        if (slot->aborted) {
          return;  // cancelled: the hook stopped the read already
        }
        // Never decline a chunk: `data` points into libuv's read buffer, which
        // the next allocation reuses, so ignoring it would destroy bytes that
        // were already taken out of the kernel. Queue it, then apply
        // backpressure by stopping the read once the queue is deep enough.
        slot->status = status;
        if (status == 0) {
          if (slot->borrow && slot->queued() == 0) {
            // A borrow waiter is parked here: hand the bytes over as a view,
            // without touching the sink. Mode lives on the slot because the
            // callback is registered once and reused by every waiter.
            slot->borrowed = data;
          } else if (slot->sink != nullptr && slot->queued() == 0) {
            slot->sink->append(data.data(), data.size());
          } else {
            slot->chunks.emplace_back(data.data(), data.size());
          }
        } else {
          // libuv stops reading on EOF/error by itself.
          slot->listening = false;
        }
        slot->Complete();
        if (status == 0 && slot->queued() >= slot->depth) {
          // Stopping after the chunk is queued (not before) is the difference
          // between backpressure and data loss. When the awaiter resumes it
          // takes the front right here, so the queue is normally back under
          // the limit before this line runs.
          if (slot->uv_stream != nullptr) uv_read_stop(slot->uv_stream);
          slot->listening = false;
        }
      });
      if (rc < 0) {
        slot->Fail(rc);
        return false;
      }
      slot->listening = true;
    }
    if (token_.valid()) {
      // Same rule as the read callback: the hook resumes a coroutine, so it must be
      // gone before that frame can be destroyed - and while it is live the frame
      // owns the stream, which is why `stream` is safe to use here.
      hook_ = detail::HookRegistration(token_.state(), [slot, stream = stream_]() {
        stream->ReadStop();
        slot->Cancel();
      });
    }
    return true;
  }

  bool SuspendOnOwnSlot(std::coroutine_handle<> handle) {
    auto slot = std::make_shared<detail::IoSlot<std::string>>();
    slot->Arm(handle);
    // The callback captures the shared slot *and nothing else*. It must not touch
    // `stream_`: closing the handle runs StreamFailReadWaiters() -> this callback,
    // and that can happen after the coroutine frame (and the wrapper it points at)
    // is gone - so a raw stream pointer captured here is a heap-use-after-free
    // waiting for a loop teardown. ReadStop() therefore moved to await_resume(),
    // which by definition runs while the frame - and hence the stream it owns - is
    // alive.
    const int rc = stream_->ReadStart([slot](int status, std::string_view data) {
      if (slot->aborted || slot->abandoned()) {
        return;  // nobody is waiting any more (cancelled, or frame destroyed)
      }
      slot->error = status;
      if (status == 0) {
                 slot->result.assign(data.data(), data.size());
      }
      slot->Complete();
    });
    if (rc < 0) {
      slot->error = rc;
      return false;
    }
    slot_ = slot;
    if (token_.valid()) {
      // Same rule as the read callback: the hook resumes a coroutine, so it must be
      // gone before that frame can be destroyed - and while it is live the frame
      // owns the stream, which is why `stream` is safe to use here.
      hook_ = detail::HookRegistration(token_.state(), [slot, stream = stream_]() {
        stream->ReadStop();
        slot->Cancel();
      });
    }
    return true;
  }

  Stream* stream_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::IoSlot<std::string>> slot_;
  /// Set on the stream-owned path (SuspendOnStreamSlot), null otherwise.
  detail::ReadSlot* slot_raw_ = nullptr;
  detail::HookRegistration hook_;
};

template <CallbackTransport Stream>
inline StreamReadAwaiter<Stream> ReadFrom(Stream* stream) noexcept {
  return StreamReadAwaiter<Stream>(stream);
}

/// `co_await ReadIntoFrom(tcp, buffer)` - one chunk appended to |dst|.
///
/// Same contract as `ReadFrom()`, except the bytes never become a `std::string`
/// of their own: the read callback appends them straight into |dst|, so a chunk
/// costs one copy instead of a malloc plus two copies. `dst` must stay alive and
/// untouched until the co_await finishes, and must not be a buffer the stream
/// itself owns.
///
/// Returns the number of bytes appended (0 only when the peer sent nothing at
/// all, which does not happen on a successful read).
///
/// Cancellation is the one case where |dst| may already hold part of a chunk:
/// the bytes were handed over by libuv before the cancel landed, so they cannot
/// be un-taken. A cancelled reader is expected to drop the connection.
template <CallbackTransport Stream>
class StreamReadIntoAwaiter {
 public:
  StreamReadIntoAwaiter(Stream* stream, std::string* dst, CancelToken token) noexcept
      : stream_(stream), dst_(dst), before_(dst != nullptr ? dst->size() : 0), token_(std::move(token)) {}

  ~StreamReadIntoAwaiter() {
    hook_.Reset();
    if (slot_raw_ != nullptr) {
      slot_raw_->sink = nullptr;
      slot_raw_->Abandon();
    }
    if (slot_) {
      slot_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() noexcept {
    if (stream_ == nullptr || dst_ == nullptr) return true;
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      detail::ReadSlot* slot = stream_->ReadSlotPtr();
      if (slot != nullptr && slot->has_cached_chunk()) {
        slot_raw_ = slot;
        return true;
      }
    }
    return false;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr || dst_ == nullptr) {
      return false;
    }
    if (token_.cancelled()) {
      return false;
    }
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      return SuspendOnStreamSlot(handle);
    } else {
      // A transport without a read slot has no place to put a sink, so this
      // falls back to the owning-slot path (one extra copy, same semantics).
      return SuspendOnOwnSlot(handle);
    }
  }

  Result<std::size_t> await_resume() noexcept {
    // `before_` was taken when the co_await expression was built: a sink write
    // appends straight into |dst|, so the size can only be compared against a
    // value captured before the wait started.
    const std::size_t before = before_;
    if (slot_raw_ != nullptr) {
      detail::ReadSlot* slot = slot_raw_;
      slot_raw_ = nullptr;
      slot->sink = nullptr;
      const bool aborted = slot->aborted;
      slot->aborted = false;
      slot->completed = false;
      if (aborted) {
        slot->ClearQueued();
        slot->status = 0;
        return Error(UV_ECANCELED);
      }
      while (slot->queued() != 0) {
        dst_->append(slot->TakeFront());
      }
      if (slot->status < 0) {
        return Error(slot->status);
      }
      return dst_->size() - before;
    }
    if (!slot_) {
      return token_.cancelled() ? Result<std::size_t>(Error(UV_ECANCELED))
                                : Result<std::size_t>(Error(UV_EINVAL));
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    stream_->ReadStop();
    if (slot_->error < 0) {
      return Error(slot_->error);
    }
    dst_->append(slot_->result);
    return dst_->size() - before;
  }

 private:
  bool SuspendOnStreamSlot(std::coroutine_handle<> handle) {
    detail::ReadSlot* slot = stream_->ReadSlotPtr();
    if (slot == nullptr) {
      return false;
    }
    slot->Rearm(handle);
    slot->sink = dst_;
    slot_raw_ = slot;
    if (!slot->listening) {
      const int rc = stream_->ReadStart([slot](int status, std::string_view data) {
        if (slot->aborted) {
          return;
        }
        slot->status = status;
        if (status == 0) {
          if (slot->sink != nullptr && slot->queued() == 0) {
            if (slot->borrow && slot->queued() == 0) {
              // A borrow waiter is parked here: hand the bytes over as a view.
              slot->borrowed = data;
            } else {
                        slot->sink->append(data.data(), data.size());
            }
          } else {
            slot->chunks.emplace_back(data.data(), data.size());
          }
        } else {
          slot->listening = false;
        }
        slot->Complete();
        if (status == 0 && slot->queued() >= slot->depth) {
          if (slot->uv_stream != nullptr) uv_read_stop(slot->uv_stream);
          slot->listening = false;
        }
      });
      if (rc < 0) {
        slot->sink = nullptr;
        slot->Fail(rc);
        return false;
      }
      slot->listening = true;
    }
    if (token_.valid()) {
      hook_ = detail::HookRegistration(token_.state(), [slot, stream = stream_]() {
        stream->ReadStop();
        slot->sink = nullptr;
        slot->Cancel();
      });
    }
    return true;
  }

  bool SuspendOnOwnSlot(std::coroutine_handle<> handle) {
    auto slot = std::make_shared<detail::IoSlot<std::string>>();
    slot->Arm(handle);
    const int rc = stream_->ReadStart([slot](int status, std::string_view data) {
      if (slot->aborted || slot->abandoned()) {
        return;
      }
      slot->error = status;
      if (status == 0) {
                 slot->result.assign(data.data(), data.size());
      }
      slot->Complete();
    });
    if (rc < 0) {
      slot->error = rc;
      return false;
    }
    slot_ = slot;
    if (token_.valid()) {
      hook_ = detail::HookRegistration(token_.state(), [slot, stream = stream_]() {
        stream->ReadStop();
        slot->Cancel();
      });
    }
    return true;
  }

  Stream* stream_ = nullptr;
  std::string* dst_ = nullptr;
  /// |dst|'s size when the co_await expression was built.
  std::size_t before_ = 0;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::IoSlot<std::string>> slot_;
  detail::ReadSlot* slot_raw_ = nullptr;
  detail::HookRegistration hook_;
};

template <CallbackTransport Stream>
inline StreamReadIntoAwaiter<Stream> ReadIntoFrom(Stream* stream, std::string& dst,
                                                  CancelToken token = {}) noexcept {
  return StreamReadIntoAwaiter<Stream>(stream, &dst, std::move(token));
}

/// `co_await ReadViewFrom(tcp, token)` - one chunk handed over as a view.
///
/// The bytes are never copied: the view points into the read buffer libuv just
/// filled. It is valid until the transport reads again, which happens on the
/// next read call or when more data arrives - so the caller must consume it
/// before suspending. That is what makes a transport-to-transport hand-over
/// (TLS ciphertext into the record layer, plaintext into a frame parser) cost
/// nothing, where appending into a buffer cost one 4 KiB copy per message.
///
/// The read stays registered between calls on purpose: stopping and restarting
/// it would cost an `epoll_ctl` DEL and ADD per chunk.
template <CallbackTransport Stream>
class StreamBorrowAwaiter {
 public:
  StreamBorrowAwaiter(Stream* stream, CancelToken token) noexcept
      : stream_(stream), token_(std::move(token)) {}

  ~StreamBorrowAwaiter() {
    hook_.Reset();
    if (slot_raw_ != nullptr) {
      slot_raw_->borrow = false;
      slot_raw_->Abandon();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() noexcept {
    if (stream_ == nullptr) return true;
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      detail::ReadSlot* slot = stream_->ReadSlotPtr();
      // A terminal status (EOF, error) needs no suspension; a queued chunk
      // cannot be borrowed (its storage is a `std::string` this call does not
      // own), so it falls through to the copying path in await_resume.
      if (slot != nullptr && slot->status != 0 && slot->queued() == 0) {
        slot_raw_ = slot;
        return true;
      }
    }
    return false;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (stream_ == nullptr) return false;
    if (token_.cancelled()) return false;
    if constexpr (requires(Stream* s) { s->ReadSlotPtr(); }) {
      detail::ReadSlot* slot = stream_->ReadSlotPtr();
      if (slot == nullptr) return false;
      slot->Rearm(handle);
      slot->borrow = true;
      slot->borrowed = {};
      slot_raw_ = slot;
      if (!slot->listening) {
        const int rc = stream_->ReadStart([slot](int status, std::string_view data) {
          if (slot->aborted) return;
          slot->status = status;
          if (status == 0) {
            // No copy: the queue stays empty, so nothing is reordered and no
            // chunk is lost - the view is simply handed to whoever waits.
            if (slot->queued() == 0 && slot->borrow) {
              slot->borrowed = data;
            } else {
              slot->chunks.emplace_back(data.data(), data.size());
            }
          } else {
            slot->listening = false;
          }
          slot->Complete();
        });
        if (rc < 0) {
          slot->borrow = false;
          slot_raw_ = nullptr;
          slot->Fail(rc);
          return false;
        }
        slot->listening = true;
      }
      if (token_.valid()) {
        hook_ = detail::HookRegistration(token_.state(), [slot, s = stream_]() {
          s->ReadStop();
          slot->borrow = false;
          slot->Cancel();
        });
      }
      return true;
    }
    return false;
  }

  Result<std::string_view> await_resume() noexcept {
    if (slot_raw_ != nullptr) {
      detail::ReadSlot* slot = slot_raw_;
      slot_raw_ = nullptr;
      slot->borrow = false;
      const bool aborted = slot->aborted;
      slot->aborted = false;
      slot->completed = false;
      if (aborted) {
        slot->ClearQueued();
        slot->borrowed = {};
        slot->status = 0;
        return Error(UV_ECANCELED);
      }
      if (slot->status < 0) {
        slot->borrowed = {};
        return Error(slot->status);
      }
      std::string_view view = slot->borrowed;
      slot->borrowed = {};
      return view;
    }
    return token_.cancelled() ? Result<std::string_view>(Error(UV_ECANCELED))
                              : Result<std::string_view>(Error(UV_EINVAL));
  }

 private:
  Stream* stream_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  detail::ReadSlot* slot_raw_ = nullptr;
  detail::HookRegistration hook_;
};

/// `co_await ReadFrom(tcp, token)` - same, with an explicit token.
template <CallbackTransport Stream>
inline StreamReadAwaiter<Stream> ReadFrom(Stream* stream, CancelToken token) noexcept {
  return StreamReadAwaiter<Stream>(stream, std::move(token));
}

/// `co_await ReadViewFrom(tcp, token)` - one chunk as a view, no copy.
template <CallbackTransport Stream>
inline StreamBorrowAwaiter<Stream> ReadViewFrom(Stream* stream, CancelToken token = {}) noexcept {
  return StreamBorrowAwaiter<Stream>(stream, std::move(token));
}

#if defined(UVPP_HAS_DNS)
/// `co_await Lookup(resolver, "example.com", "443")`.
///
/// Forward lookups only; use ReverseLookup() for PTR, which always goes through
/// the thread pool (see resolve.h).
class UVPP_API ResolveAwaiter {
 public:
  ResolveAwaiter(Resolver* resolver, std::string host, std::string service);
  /// Same, with the full option set (family filter, numeric_host, timeout).
  ResolveAwaiter(Resolver* resolver, std::string host, ResolveOptions options);
  ~ResolveAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return resolver_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::vector<Address>> await_resume() noexcept;

 private:
  Resolver* resolver_ = nullptr;
  Loop* loop_ = nullptr;
  std::string host_;
  ResolveOptions options_;
  CancelToken token_;
  std::shared_ptr<detail::IoSlot<std::vector<Address>>> slot_;
  std::shared_ptr<ResolveRequest> request_;
  detail::HookRegistration hook_;
};

inline ResolveAwaiter Lookup(Resolver* resolver, std::string host, std::string service) {
  return ResolveAwaiter(resolver, std::move(host), std::move(service));
}

/// `ResolveOptions options{.service = "443", .family = AF_INET};
/// co_await Lookup(resolver, "example.com", options)` - when the family filter or
/// the numeric host matters. Named, never braced-inline: GCC 11 double-destroys
/// an aggregate temporary created inside a `co_await` full-expression
/// (docs/DESIGN.md, "GCC 11 coroutine caveats"). A *defaulted* argument such as
/// `const ResolveOptions& = {}` is the same trap - it is materialised in the
/// caller's frame - which is why the public API never defaults an owning
/// aggregate and offers a short overload instead.
inline ResolveAwaiter Lookup(Resolver* resolver, std::string host, ResolveOptions options) {
  return ResolveAwaiter(resolver, std::move(host), std::move(options));
}

/// `co_await ReverseLookup(resolver, "8.8.8.8")` -> the host name.
class UVPP_API ReverseAwaiter {
 public:
  ReverseAwaiter(Resolver* resolver, std::string ip);
  ~ReverseAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return resolver_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::string> await_resume() noexcept;

 private:
  Resolver* resolver_ = nullptr;
  Loop* loop_ = nullptr;
  std::string ip_;
  std::shared_ptr<detail::IoSlot<std::string>> slot_;
};

inline ReverseAwaiter ReverseLookup(Resolver* resolver, std::string ip) {
  return ReverseAwaiter(resolver, std::move(ip));
}
#endif  // UVPP_HAS_DNS

/// Runs |work| on the libuv thread pool and resumes on the loop thread.
///
/// The one escape hatch for blocking calls (a legacy library, a synchronous
/// database driver, a CPU heavy parse): never block the loop, park the coroutine
/// instead. |work| runs on a pool thread and must not touch uvpp objects.
class UVPP_API BlockingAwaiter {
 public:
  explicit BlockingAwaiter(std::function<int()> work) : work_(std::move(work)) {}
  ~BlockingAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return !work_ || loop_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<int> await_resume() const noexcept {
    if (!slot_) {
      return Result<int>(Error(UV_EINVAL));
    }
    if (slot_->aborted) {
      return Error(UV_ECANCELED);
    }
    return slot_->error < 0 ? Result<int>(Error(slot_->error)) : Result<int>(slot_->error);
  }

 private:
  Loop* loop_ = nullptr;
  std::function<int()> work_;
  std::shared_ptr<detail::StatusSlot> slot_;
  std::shared_ptr<Work> work_handle_;
};

inline BlockingAwaiter RunBlocking(std::function<int()> work) { return BlockingAwaiter(std::move(work)); }

#if defined(UVPP_HAS_FS)

// --- files --------------------------------------------------------------------

/// `co_await OpenFile(fs, "data.bin", O_RDONLY)` -> an RAII File.
class UVPP_API FsOpenAwaiter {
 public:
  FsOpenAwaiter(Fs* fs, std::string path, unsigned flags, int mode) noexcept
      : fs_(fs), path_(std::move(path)), flags_(flags), mode_(mode) {}
  ~FsOpenAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return fs_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::shared_ptr<File>> await_resume() noexcept;

 private:
  Fs* fs_ = nullptr;
  Loop* loop_ = nullptr;
  std::string path_;
  unsigned flags_ = 0;
  int mode_ = 0644;
  std::shared_ptr<detail::IoSlot<std::shared_ptr<File>>> slot_;
};

inline FsOpenAwaiter OpenFile(Fs* fs, std::string path, unsigned flags, int mode = 0644) {
  return FsOpenAwaiter(fs, std::move(path), flags, mode);
}

/// `co_await ReadSome(file, buffer, offset)` -> bytes read (0 at EOF).
class UVPP_API FsReadAwaiter {
 public:
  FsReadAwaiter(File* file, Buffer buffer, std::int64_t offset) noexcept
      : file_(file), buffer_(buffer), offset_(offset) {}
  ~FsReadAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return file_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::size_t> await_resume() noexcept;

 private:
  File* file_ = nullptr;
  Loop* loop_ = nullptr;
  Buffer buffer_;
  std::int64_t offset_ = 0;
  std::shared_ptr<detail::IoSlot<std::size_t>> slot_;
};

inline FsReadAwaiter ReadSome(File* file, Buffer buffer,
                              std::int64_t offset = fs::kCurrentOffset) noexcept {
  return FsReadAwaiter(file, buffer, offset);
}

/// `co_await WriteSome(file, buffer, offset)` -> bytes written.
class UVPP_API FsWriteAwaiter {
 public:
  FsWriteAwaiter(File* file, Buffer buffer, std::int64_t offset) noexcept
      : file_(file), buffer_(buffer), offset_(offset) {}
  ~FsWriteAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return file_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::size_t> await_resume() noexcept;

 private:
  File* file_ = nullptr;
  Loop* loop_ = nullptr;
  Buffer buffer_;
  std::int64_t offset_ = 0;
  std::shared_ptr<detail::IoSlot<std::size_t>> slot_;
};

inline FsWriteAwaiter WriteSome(File* file, Buffer buffer,
                                std::int64_t offset = fs::kCurrentOffset) noexcept {
  return FsWriteAwaiter(file, buffer, offset);
}

/// `co_await StatPath(fs, "x")`.
class UVPP_API FsStatAwaiter {
 public:
  FsStatAwaiter(Fs* fs, std::string path, bool follow) noexcept
      : fs_(fs), path_(std::move(path)), follow_(follow) {}
  ~FsStatAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return fs_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<FileStat> await_resume() noexcept;

 private:
  Fs* fs_ = nullptr;
  Loop* loop_ = nullptr;
  std::string path_;
  bool follow_ = true;
  std::shared_ptr<detail::IoSlot<FileStat>> slot_;
};

inline FsStatAwaiter StatPath(Fs* fs, std::string path, bool follow = true) {
  return FsStatAwaiter(fs, std::move(path), follow);
}

/// `co_await ListDir(fs, "dir")`.
class UVPP_API FsScandirAwaiter {
 public:
  FsScandirAwaiter(Fs* fs, std::string path) noexcept : fs_(fs), path_(std::move(path)) {}
  ~FsScandirAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return fs_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<std::vector<DirEntry>> await_resume() noexcept;

 private:
  Fs* fs_ = nullptr;
  Loop* loop_ = nullptr;
  std::string path_;
  std::shared_ptr<detail::IoSlot<std::vector<DirEntry>>> slot_;
};

inline FsScandirAwaiter ListDir(Fs* fs, std::string path) { return FsScandirAwaiter(fs, std::move(path)); }

/// `co_await Mkdir(fs, "dir", 0755)` / `Unlink` / `Rmdir` / `Rename` /
/// `CopyFile` / `Access`.
///
/// One awaiter for every fs call whose only output is a status code. The
/// operation and its arguments are stored as plain members, *not* as a
/// `std::function` that the caller has to fill in: type erasure is pointless
/// here (every call site knows the operation), it allocates, and a closure kept
/// inside a coroutine frame is exactly the construct that made GCC 11 release a
/// captured `shared_ptr` twice.
class UVPP_API FsStatusAwaiter {
 public:
  enum class Op { kMkdir, kUnlink, kRmdir, kRename, kCopyFile, kAccess };

  FsStatusAwaiter(Fs* fs, Op op, std::string first, std::string second = {}, int arg = 0,
                  unsigned flags = 0) noexcept
      : fs_(fs),
        op_(op),
        first_(std::move(first)),
        second_(std::move(second)),
        arg_(arg),
        flags_(flags) {}
  ~FsStatusAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }

  bool await_ready() const noexcept { return fs_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

 private:
  Fs* fs_ = nullptr;
  Op op_ = Op::kUnlink;
  std::string first_;
  std::string second_;
  int arg_ = 0;
  unsigned flags_ = 0;
  Loop* loop_ = nullptr;
  std::shared_ptr<detail::StatusSlot> slot_;
};

inline FsStatusAwaiter Mkdir(Fs* fs, std::string path, int mode = 0755) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kMkdir, std::move(path), {}, mode);
}

inline FsStatusAwaiter Unlink(Fs* fs, std::string path) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kUnlink, std::move(path));
}

inline FsStatusAwaiter Rmdir(Fs* fs, std::string path) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kRmdir, std::move(path));
}

inline FsStatusAwaiter Rename(Fs* fs, std::string from, std::string to) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kRename, std::move(from), std::move(to));
}

inline FsStatusAwaiter CopyFile(Fs* fs, std::string from, std::string to, unsigned flags = 0) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kCopyFile, std::move(from), std::move(to), 0, flags);
}

inline FsStatusAwaiter Access(Fs* fs, std::string path, int mode) {
  return FsStatusAwaiter(fs, FsStatusAwaiter::Op::kAccess, std::move(path), {}, mode);
}

// --- file helpers -------------------------------------------------------------

/// Whole-file helpers built on the awaiters above; each one is a coroutine, so it
/// needs a loop (Loop::Current() inside a Task). `WriteFile` truncates by default
/// and always opens for writing - pass `fs::kAppend` (plus `fs::kAppend`-style
/// flags) when appending instead.
Task<Result<std::string>> ReadFile(Fs* fs, std::string path);
Task<Result<void>> WriteFile(Fs* fs, std::string path, std::string data,
                             unsigned flags = fs::kWriteOnly);
/// mkdir -p: an existing directory is success, anything else is an error.
Task<Result<void>> EnsureDir(Fs* fs, std::string path, int mode = 0755);

#endif  // UVPP_HAS_FS

}  // namespace uvpp
