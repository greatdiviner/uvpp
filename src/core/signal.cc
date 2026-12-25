// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/signal.h>

#include <algorithm>
#include <mutex>
#include <utility>
#include <vector>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct SignalCore : HandleCore {
  uv_signal_t signal{};
  std::function<void(int)> callback;

  // Coroutines parked in NextSignal(), oldest first. Guarded by HandleCore::mutex.
  std::vector<std::shared_ptr<detail::SignalSlot>> waiters;

  /// The handle is closed: no delivery can ever arrive, so fail the waiters
  /// instead of leaving them parked until the loop itself stops.
  void OnClosed() noexcept override {
    std::vector<std::shared_ptr<detail::SignalSlot>> parked;
    {
      std::lock_guard<std::mutex> lock(mutex);
      callback = nullptr;
      parked.swap(waiters);
    }
    for (auto& slot : parked) {
      slot->Deliver(UV_EOF, 0);
    }
  }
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

int Signal::Park(const std::shared_ptr<detail::SignalSlot>& slot) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return UV_EOF;  // already closed and detached: no delivery can arrive
  }
  if (!slot) {
    return UV_EBADF;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  if (core->closed.load(std::memory_order_acquire)) {
    return UV_EOF;
  }
  core->waiters.push_back(slot);
  return 0;
}

void Signal::Unpark(const std::shared_ptr<detail::SignalSlot>& slot) {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->waiters.erase(std::remove(core->waiters.begin(), core->waiters.end(), slot),
                      core->waiters.end());
}

std::size_t Signal::PendingWaiters() const {
  auto* core = core_as<SignalCore>();
  if (core == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  return core->waiters.size();
}

void Signal::OnSignal(uv_signal_t* handle, int signum) {
  auto* core = static_cast<SignalCore*>(handle->data);

  std::shared_ptr<detail::SignalSlot> waiter;
  std::function<void(int)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);

    // A cancelled wait leaves its slot behind as a dead entry: it is cheap to
    // drop here, and the awaiter may already be gone.
    core->waiters.erase(
        std::remove_if(core->waiters.begin(), core->waiters.end(),
                       [](const std::shared_ptr<detail::SignalSlot>& parked) {
                         return parked->completed;
                       }),
        core->waiters.end());

    if (!core->waiters.empty()) {
      waiter = core->waiters.front();
      core->waiters.erase(core->waiters.begin());
    } else {
      callback = core->callback;
    }
  }

  if (waiter) {
    // One loop hop, for the same reason as Tcp::Accept(): a uniform delivery
    // contract, never resuming a coroutine from inside a libuv callback.
    Loop* loop = core->loop;
    if (loop == nullptr || !loop->Post([waiter, signum]() { waiter->Deliver(0, signum); })) {
      waiter->Deliver(0, signum);
    }
    return;
  }

  if (callback) {
    callback(signum);
  }
}

}  // namespace uvpp
