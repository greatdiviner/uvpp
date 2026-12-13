// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signal.h>

#include <mutex>
#include <utility>

#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {
namespace {

struct SignalCore : HandleCore {
  uv_signal_t signal{};
  std::function<void(int)> callback;
};

// libuv's Windows backend accepts almost any in-range number, but the console
// control handler can only ever deliver SIGINT and SIGBREAK - anything else
// would register a watcher that never fires. Reject it up front instead of
// letting the user wait for an event that cannot happen.
void ValidateSignal(int signum) {
  if (signum <= 0) {
    detail::ThrowInvalid("uvpp: uv_signal_start", "signal number must be positive");
  }
#if defined(_WIN32)
  if (signum != SIGINT && signum != SIGBREAK) {
    detail::ThrowIfError(UV_ENOSYS, "uvpp: unsupported signal on Windows (SIGINT/SIGBREAK only)");
  }
#endif
  // On POSIX libuv validates the range itself and reports UV_EINVAL.
}

}  // namespace

Signal::Signal(Loop* loop, int signum, Callback callback, bool oneshot)
    : Handle(loop, HandleType::kSignal, new SignalCore()), signum_(signum) {
  auto* core = core_as<SignalCore>();
  detail::ThrowIfError(uv_signal_init(loop->raw(), &core->signal), "uv_signal_init");
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->signal));

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }

  if (oneshot) {
    StartOnce(signum);
  } else {
    Start(signum);
  }
}

void Signal::Start(int signum) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return;
  }
  ValidateSignal(signum);
  const int result = uv_signal_start(&core->signal, &Signal::OnSignal, signum);
  detail::ThrowIfError(result, "uv_signal_start");
  signum_ = signum;
}

void Signal::StartOnce(int signum) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return;
  }
  ValidateSignal(signum);
  const int result = uv_signal_start_oneshot(&core->signal, &Signal::OnSignal, signum);
  detail::ThrowIfError(result, "uv_signal_start_oneshot");
  signum_ = signum;
}

void Signal::Stop() {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return;
  }
  uv_signal_stop(&core->signal);
}

void Signal::OnSignal(uv_signal_t* handle, int signum) {
  auto* core = static_cast<SignalCore*>(handle->data);

  std::function<void(int)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }

  if (callback) {
    callback(signum);
  }
}

}  // namespace uvpp
