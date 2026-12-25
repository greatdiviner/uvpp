// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/timer.h>

#include <atomic>
#include <mutex>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct TimerCore : HandleCore {
  uv_timer_t timer{};
  std::function<void()> callback;
  std::atomic<bool> self_closing{false};
};

uint64_t ToMillis(std::chrono::milliseconds duration) {
  const auto count = duration.count();
  return count <= 0 ? 0 : static_cast<uint64_t>(count);
}

}  // namespace

std::shared_ptr<Timer> Timer::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Timer> timer(new Timer(loop, error));
  if (timer->core() == nullptr) {
    return nullptr;
  }
  return timer;
}

Timer::Timer(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kTimer, new TimerCore()) {
  auto* core = core_as<TimerCore>();

  const int rc = uv_timer_init(loop->raw(), &core->timer);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->timer));

  // uv_loop_init() zeroes the repeat value, but be explicit about it.
  uv_timer_set_repeat(&core->timer, 0);
}

int Timer::Start(std::chrono::milliseconds delay, Callback callback) {
  return Start(delay, std::chrono::milliseconds(0), std::move(callback));
}

int Timer::Start(std::chrono::milliseconds delay, std::chrono::milliseconds repeat_interval,
                 Callback callback) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }

  return uv_timer_start(&core->timer, &Timer::OnTimer, ToMillis(delay), ToMillis(repeat_interval));
}

void Timer::Stop() {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return;
  }
  uv_timer_stop(&core->timer);
}

int Timer::Again() {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_timer_again(&core->timer);
}

void Timer::SetRepeat(std::chrono::milliseconds repeat_interval) {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return;
  }
  uv_timer_set_repeat(&core->timer, ToMillis(repeat_interval));
}

std::chrono::milliseconds Timer::repeat() const {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return std::chrono::milliseconds(0);
  }
  return std::chrono::milliseconds(uv_timer_get_repeat(&core->timer));
}

std::chrono::milliseconds Timer::due_in() const {
  auto* core = core_as<TimerCore>();
  if (core == nullptr) {
    return std::chrono::milliseconds(0);
  }
  return std::chrono::milliseconds(uv_timer_get_due_in(&core->timer));
}

bool Timer::IsRepeating() const { return repeat().count() > 0; }

void Timer::SetSelfClosing(bool self_closing) noexcept {
  auto* core = core_as<TimerCore>();
  if (core != nullptr) {
    core->self_closing.store(self_closing, std::memory_order_release);
  }
}

void Timer::OnTimer(uv_timer_t* handle) {
  auto* core = static_cast<TimerCore*>(handle->data);

  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }

  // Resolve the self-closing decision *before* running the callback: the
  // callback may drop the last reference to this timer.
  const bool self_closing = core->self_closing.load(std::memory_order_acquire);
  std::weak_ptr<Handle> weak_self;
  if (self_closing) {
    if (Handle* owner = core->owner.load(std::memory_order_acquire)) {
      weak_self = owner->weak_from_this();
    }
  }

  if (callback) {
    callback();
  }

  if (self_closing) {
    if (auto self = weak_self.lock()) {
      self->Close();
    }
  }
}

}  // namespace uvpp
