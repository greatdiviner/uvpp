// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <atomic>
#include <functional>
#include <mutex>

namespace uvpp {

class Handle;
class Loop;

namespace detail {
struct StreamState;
}  // namespace detail

enum class HandleType {
  kAsync,
  kTimer,
  kPoll,
  kSignal,
  kIdle,
  kPrepare,
  kCheck,
  kWork,
  kTcp,
  kPipe,
  kUdp,
  kProcess,
  kInternal,
};

/// "async", "timer", ... (never null).
const char* HandleTypeName(HandleType type) noexcept;

namespace detail {

/// Bookkeeping of "uv_handle_t owned by a uvpp core on |loop|".
///
/// Used by the loop destructor instead of uv_walk(): a handle uvpp does not own
/// has an arbitrary `data` pointer, so walking the loop and casting `data` to a
/// HandleCore crashes as soon as a third party shares the loop.
void RegisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;
void UnregisterHandleNode(Loop* loop, uv_handle_t* node) noexcept;

}  // namespace detail

/// Shared state of exactly one libuv handle.
///
/// Why a heap allocated, reference counted core instead of a plain member?
///
/// libuv frees nothing for you: a handle stays alive until uv_close() has been
/// called *and* the loop has run the close callback. A user of uvpp may drop the
/// last std::shared_ptr at any moment, while the loop keeps polling that handle
/// until the close request is processed. Keeping the state in a separate,
/// reference counted object lets the two lifetimes be independent:
///
///   * the C++ wrapper holds one reference ("owner" reference),
///   * libuv holds one reference while the handle is open ("node" reference).
///
/// Whoever releases last frees the memory. The wrapper never touches |node|
/// after it dropped its reference, and libuv never touches |owner| after the
/// close callback cleared it, so neither side can dereference freed memory.
struct UVPP_API HandleCore {
  HandleCore() = default;
  virtual ~HandleCore();

  HandleCore(const HandleCore&) = delete;
  HandleCore& operator=(const HandleCore&) = delete;

  /// The libuv handle; points at the first member of the concrete core.
  uv_handle_t* node = nullptr;
  /// Loop this handle belongs to; null only for detached cores.
  Loop* loop = nullptr;
  HandleType type = HandleType::kInternal;

  /// Non-null only for uv_stream_t based handles (Tcp, Pipe). It is what the
  /// shared read/write helpers in detail/stream_state.h operate on, so those
  /// helpers can stay free functions instead of templates.
  virtual detail::StreamState* stream_state() noexcept { return nullptr; }

  /// Called on the loop thread when libuv reports the handle closed, before the
  /// core loses its last reference.
  ///
  /// Derived cores override it to fail what is still parked on them - an accepted
  /// connection that never came, a read that will never happen. Without it those
  /// waiters would hang until the loop itself stops, which is a hang that is very
  /// hard to attribute from the outside.
  virtual void OnClosed() noexcept {}

  /// Wrapper currently owning this core. Cleared (atomically) when the wrapper
  /// dies or when libuv reports the handle closed, whichever happens first.
  std::atomic<Handle*> owner{nullptr};

  /// Guards |on_close|. It also serialises a foreign-thread teardown against a
  /// callback that is executing right now on the loop thread.
  std::mutex mutex;
  std::function<void()> on_close;

  std::atomic<int> refs{1};
  std::atomic<bool> close_requested{false};
  std::atomic<bool> closed{false};

  bool IsOpen() const noexcept {
    return node != nullptr && !closed.load(std::memory_order_acquire);
  }

  bool IsActive() const noexcept { return node != nullptr && uv_is_active(node) != 0; }

  void AddRef() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }

  /// Drops one reference and deletes the core when it was the last one.
  void Release() noexcept;
};

namespace detail {

/// Binds |node| to |core| and takes the libuv reference.
void AttachNode(HandleCore* core, uv_handle_t* node);

/// Requests uv_close() on |core|. Must run on the loop thread.
void CloseCore(HandleCore* core);

/// uv_close() callback shared by every handle type.
void FinishClose(uv_handle_t* node);

/// Sets the name of the calling thread; used by LoopThread, best effort.
void SetCurrentThreadName(const char* name);

}  // namespace detail
}  // namespace uvpp
