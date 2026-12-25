// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

#include <uvpp/core/detail/handle_core.h>

namespace uvpp {

class Handle;
class Loop;

namespace detail {
/// The core behind a wrapper, for the stream helpers that need it (the write-queue
/// `Drain()` wait). Public on purpose: `Handle::core()` is protected, and the
/// transport adapters are not subclasses of the handle they wrap.
HandleCore* CoreOf(const Handle* handle) noexcept;
}  // namespace detail

/// Base class of every uvpp handle wrapper.
///
/// Threading contract
/// ------------------
/// A libuv handle is owned by one loop, and a loop is driven by one thread.
/// Therefore: construct, start, stop and destroy handles **on the loop thread**
/// (or before the loop starts running).
///
/// Close() is the single exception - it may be called from any thread. It is
/// idempotent and asynchronous: the actual uv_close() is marshalled onto the
/// loop thread, and the memory stays valid until libuv has run the close
/// callback. Use CloseAndWait() when you need to know that it really happened.
///
/// Lifetime
/// --------
/// Handles are meant to be owned by std::shared_ptr (see the Loop::Make*
/// factories). If the last reference is dropped, the destructor requests the
/// close for you; no uv_close() call is needed. Callbacks are never invoked
/// after Close() has been requested.
class UVPP_API Handle : public std::enable_shared_from_this<Handle> {
 public:
  using CloseCallback = std::function<void()>;

  virtual ~Handle();

  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  /// Requests the close. Safe from any thread, idempotent.
  void Close();

  /// Requests the close and blocks until libuv reported the handle closed.
  /// Returns false on timeout. Must not be called on the loop thread.
  bool CloseAndWait(std::chrono::milliseconds timeout = std::chrono::seconds(5));

  /// Invoked on the loop thread after the handle is fully closed.
  /// Must be set before Close().
  void SetCloseCallback(CloseCallback callback);

  /// True while the handle is attached to a loop and not yet closed.
  bool IsOpen() const noexcept;
  /// True while the handle is started (uv_is_active).
  bool IsActive() const noexcept;
  /// True once a close has been requested (from any thread).
  bool IsClosing() const noexcept;

  HandleType type() const noexcept;
  Loop* loop() const noexcept;

  /// The OS descriptor behind the handle (uv_fileno).
  ///
  /// Returns 0 and stores the descriptor, or a negative libuv code for handles
  /// that have none (uv_timer, uv_async, ...): UV_EBADF or UV_EINVAL depending on
  /// the platform, so test for ">= 0" rather than for a specific code. This is
  /// the escape hatch for everything libuv does not wrap: setsockopt(), ioctl(),
  /// a future io_uring bridge, ...
  ///
  /// |fd| is a HANDLE on Windows and an int elsewhere, so never compare or print
  /// it, only hand it to OS APIs. Sockets want uv_os_sock_t: use
  /// Tcp::NativeSocket() / Udp::NativeSocket(), because on Windows a socket is a
  /// SOCKET and not an HANDLE.
  int Fileno(uv_os_fd_t* fd) const noexcept;

  /// The libuv handle behind this wrapper: the escape hatch for uv_* calls uvpp
  /// does not wrap (handing a pipe to uv_spawn, uv_process_kill_signal, ...).
  /// Null once the wrapper has no core or after the close. The returned pointer
  /// is only valid while this object is alive and not closed.
  uv_handle_t* raw_handle() const noexcept {
    HandleCore* core_now = core();
    return core_now != nullptr ? core_now->node : nullptr;
  }

 protected:
  Handle(Loop* loop, HandleType type, HandleCore* core) noexcept;

  HandleCore* core() const noexcept { return core_.load(std::memory_order_acquire); }

  template <typename T>
  T* core_as() const noexcept {
    return static_cast<T*>(core());
  }

  /// Clears the wrapper -> core link and drops the owner reference.
  /// Called by detail::FinishClose() and by the loop teardown.
  void DetachCore() noexcept;

  /// Called by a derived constructor when the underlying uv_xxx_init() failed.
  /// Closes the (node-less or half-initialised) core and leaves the wrapper
  /// empty, so the object is inert and `core() == nullptr`. There are no
  /// exceptions in uvpp: every factory returns null plus an error code instead.
  void AbortInit() noexcept;

 private:
  friend void detail::FinishClose(uv_handle_t* node);
  friend HandleCore* detail::CoreOf(const Handle* handle) noexcept;
  friend class Loop;  // closes and detaches handles during loop teardown

  std::atomic<HandleCore*> core_{nullptr};
};

}  // namespace uvpp
