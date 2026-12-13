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
int ValidateSignal(int signum) {
  if (signum <= 0) {
    return UV_EINVAL;
  }
#if defined(_WIN32)
  if (signum != SIGINT && signum != SIGBREAK) {
    return UV_ENOSYS;
  }
#endif
  // On POSIX libuv validates the range itself and reports UV_EINVAL.
  return 0;
}

}  // namespace

std::shared_ptr<Signal> Signal::Create(Loop* loop, int signum, Callback callback, bool oneshot,
                                       int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  if (const int invalid = ValidateSignal(signum); invalid < 0) {
    detail::StoreError(error, invalid);
    return nullptr;
  }

  int rc = 0;
  std::shared_ptr<Signal> signal(new Signal(loop, signum, std::move(callback), &rc));
  if (signal->core() == nullptr) {
    detail::StoreError(error, rc);
    return nullptr;
  }

  rc = oneshot ? signal->StartOnce(signum) : signal->Start(signum);
  if (rc < 0) {
    signal->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }

  return signal;
}

Signal::Signal(Loop* loop, int signum, Callback callback, int* error) noexcept
    : Handle(loop, HandleType::kSignal, new SignalCore()), signum_(signum) {
  auto* core = core_as<SignalCore>();

  const int rc = uv_signal_init(loop->raw(), &core->signal);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->signal));

  std::lock_guard<std::mutex> lock(core->mutex);
  core->callback = std::move(callback);
}

int Signal::Start(int signum) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (const int invalid = ValidateSignal(signum); invalid < 0) {
    return invalid;
  }
  const int result = uv_signal_start(&core->signal, &Signal::OnSignal, signum);
  if (result == 0) {
    signum_ = signum;
  }
  return result;
}

int Signal::StartOnce(int signum) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (const int invalid = ValidateSignal(signum); invalid < 0) {
    return invalid;
  }
  const int result = uv_signal_start_oneshot(&core->signal, &Signal::OnSignal, signum);
  if (result == 0) {
    signum_ = signum;
  }
  return result;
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
