// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/handle.h>

#include <atomic>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

#include <uvpp/core/loop.h>
#include <uvpp/pcdn/resource.h>

namespace uvpp {

namespace {

/// Rendezvous for CloseAndWait(). A condition variable instead of
/// std::promise/future on purpose: <future> drags MSVC's <ppltasks.h> into a
/// translation unit that is compiled with /EHs-c-, which warns about exception
/// machinery the library does not have.
struct CloseWait {
  // Only the waiter locks `mutex`; the closing thread just publishes the flag and
  // notifies. A bool payload does not need a cross-thread lock handoff.
  std::mutex mutex;
  std::condition_variable condition;
  std::atomic<bool> done{false};

  void Signal() {
    done.store(true, std::memory_order_release);
    condition.notify_all();
  }

  bool WaitFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return condition.wait_for(lock, timeout, [this]() {
      return done.load(std::memory_order_acquire);
    });
  }
};

}  // namespace

const char* HandleTypeName(HandleType type) noexcept {
  switch (type) {
    case HandleType::kAsync:
      return "async";
    case HandleType::kTimer:
      return "timer";
    case HandleType::kPoll:
      return "poll";
    case HandleType::kSignal:
      return "signal";
    case HandleType::kIdle:
      return "idle";
    case HandleType::kPrepare:
      return "prepare";
    case HandleType::kCheck:
      return "check";
    case HandleType::kWork:
      return "work";
    case HandleType::kTcp:
      return "tcp";
    case HandleType::kProcess:
      return "process";
    case HandleType::kPipe:
      return "pipe";
    case HandleType::kUdp:
      return "udp";
    case HandleType::kInternal:
      return "internal";
  }
  return "unknown";
}

HandleCore::~HandleCore() = default;

void HandleCore::Release() noexcept {
  if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    delete this;
  }
}

namespace detail {

HandleCore* CoreOf(const Handle* handle) noexcept { return handle != nullptr ? handle->core() : nullptr; }

void AttachNode(HandleCore* core, uv_handle_t* node) {
  node->data = core;
  core->node = node;
  core->AddRef();  // the reference libuv holds until the close callback ran
  RegisterHandleNode(core->loop, node);
}

void CloseCore(HandleCore* core) {
  uv_handle_t* node = core->node;
  if (node == nullptr || uv_is_closing(node) != 0) {
    return;
  }
  uv_close(node, &FinishClose);
}

void FinishClose(uv_handle_t* node) {
  auto* core = static_cast<HandleCore*>(node->data);
  if (core == nullptr) {
    return;
  }

  core->closed.store(true, std::memory_order_release);
  UnregisterHandleNode(core->loop, node);

  // Fail whatever is still parked on the handle while the core is still whole
  // and we are still on the loop thread.
  core->OnClosed();

  // Detach the wrapper first: after this point libuv must not reach into it and
  // the wrapper must not reach into the core.
  Handle* owner = core->owner.exchange(nullptr, std::memory_order_acq_rel);
  if (owner != nullptr) {
    owner->DetachCore();
  }

  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = std::move(core->on_close);
    core->on_close = nullptr;
  }
  if (callback) {
    callback();
  }

  core->Release();  // the libuv reference
}

void SetCurrentThreadName(const char* name) {
  if (name == nullptr || name[0] == '\0') {
    return;
  }
#if defined(UV_VERSION_HEX) && UV_VERSION_HEX >= 0x013200
  uv_thread_setname(name);
#else
  (void)name;
#endif
}

}  // namespace detail

Handle::Handle(Loop* loop, HandleType type, HandleCore* core) noexcept : core_(core) {
  core->loop = loop;
  core->type = type;
  core->owner.store(this, std::memory_order_relaxed);
  // 计数求准：真实存在的句柄必须被记上，超限与否不在这里管（准入在 resource::Reserve）。
  resource::Registry::Global().Acquire(resource::Kind::kHandle);
}

Handle::~Handle() {
  Close();
  DetachCore();
  resource::Registry::Global().Release(resource::Kind::kHandle);
}

void Handle::Close() {
  HandleCore* core = core_.load(std::memory_order_acquire);
  if (core == nullptr) {
    return;
  }
  if (core->close_requested.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  Loop* loop = core->loop;
  if (loop == nullptr) {
    detail::CloseCore(core);
    return;
  }

  // uv_close() is not thread-safe: marshal it onto the loop thread unless we are
  // already there (or the loop is idle, in which case nobody else can be inside
  // a callback).
  if (loop->IsLoopThread() || !loop->IsRunning()) {
    detail::CloseCore(core);
    return;
  }

  // If the post fails the loop is tearing down and will close this handle while
  // walking the loop, so nothing is lost.
  loop->Post([core]() { detail::CloseCore(core); });
}

bool Handle::CloseAndWait(std::chrono::milliseconds timeout) {
  HandleCore* core = core_.load(std::memory_order_acquire);
  if (core == nullptr || core->closed.load(std::memory_order_acquire)) {
    return true;
  }

  Loop* loop = core->loop;
  if (loop != nullptr && loop->IsLoopThread()) {
    // Cannot block here: the close callback would never run.
    Close();
    return false;
  }

  auto wait = std::make_shared<CloseWait>();
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->on_close = [wait]() { wait->Signal(); };
  }

  Close();
  return wait->WaitFor(timeout);
}

void Handle::SetCloseCallback(CloseCallback callback) {
  HandleCore* core = core_.load(std::memory_order_acquire);
  if (core == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->on_close = std::move(callback);
}

bool Handle::IsOpen() const noexcept {
  HandleCore* core = core_.load(std::memory_order_acquire);
  return core != nullptr && core->IsOpen();
}

bool Handle::IsActive() const noexcept {
  HandleCore* core = core_.load(std::memory_order_acquire);
  return core != nullptr && core->IsActive();
}

bool Handle::IsClosing() const noexcept {
  HandleCore* core = core_.load(std::memory_order_acquire);
  return core == nullptr || core->close_requested.load(std::memory_order_acquire);
}

HandleType Handle::type() const noexcept {
  HandleCore* core = core_.load(std::memory_order_acquire);
  return core != nullptr ? core->type : HandleType::kInternal;
}

Loop* Handle::loop() const noexcept {
  HandleCore* core = core_.load(std::memory_order_acquire);
  return core != nullptr ? core->loop : nullptr;
}

int Handle::Fileno(uv_os_fd_t* fd) const noexcept {
  if (fd == nullptr) {
    return UV_EINVAL;
  }
  HandleCore* core = core_.load(std::memory_order_acquire);
  if (core == nullptr || core->node == nullptr || core->closed.load(std::memory_order_acquire)) {
    return UV_EBADF;
  }
  uv_os_fd_t value = static_cast<uv_os_fd_t>(0);
  const int rc = uv_fileno(core->node, &value);
  if (rc < 0) {
    return rc;
  }
  *fd = value;
  return 0;
}

void Handle::DetachCore() noexcept {
  HandleCore* core = core_.exchange(nullptr, std::memory_order_acq_rel);
  if (core == nullptr) {
    return;
  }
  // Clear the core -> wrapper back pointer too. Without this the core could keep
  // a dangling wrapper pointer (e.g. when the wrapper dies before the loop ever
  // ran the close callback) and a later teardown would call DetachCore() through
  // freed memory.
  Handle* self = this;
  core->owner.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  core->Release();
}

void Handle::AbortInit() noexcept {
  HandleCore* core = core_.exchange(nullptr, std::memory_order_acq_rel);
  if (core == nullptr) {
    return;
  }
  Handle* self = this;
  core->owner.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);

  // Never published (a failed timer still returns UV_EINVAL before the handle is
  // registered), but be defensive: if the node got attached, close it properly
  // instead of leaking it.
  if (core->node != nullptr) {
    detail::CloseCore(core);
  }
  core->Release();
}

}  // namespace uvpp
