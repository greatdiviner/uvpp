// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/phases.h>

#include <mutex>
#include <utility>

#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {

// ---------------------------------------------------------------------------
// Idle
// ---------------------------------------------------------------------------

namespace {

struct IdleCore : HandleCore {
  uv_idle_t idle{};
  std::function<void()> callback;
};

}  // namespace

Idle::Idle(Loop* loop, Callback callback) : Handle(loop, HandleType::kIdle, new IdleCore()) {
  auto* core = core_as<IdleCore>();
  detail::ThrowIfError(uv_idle_init(loop->raw(), &core->idle), "uv_idle_init");
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->idle));
  Start(std::move(callback));
}

void Idle::Start(Callback callback) {
  auto* core = core_as<IdleCore>();
  if (core == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  detail::ThrowIfError(uv_idle_start(&core->idle, &Idle::OnIdle), "uv_idle_start");
}

void Idle::Stop() {
  auto* core = core_as<IdleCore>();
  if (core != nullptr) {
    uv_idle_stop(&core->idle);
  }
}

void Idle::OnIdle(uv_idle_t* handle) {
  auto* core = static_cast<IdleCore*>(handle->data);
  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }
  if (callback) {
    callback();
  }
}

// ---------------------------------------------------------------------------
// Prepare
// ---------------------------------------------------------------------------

namespace {

struct PrepareCore : HandleCore {
  uv_prepare_t prepare{};
  std::function<void()> callback;
};

}  // namespace

Prepare::Prepare(Loop* loop, Callback callback) : Handle(loop, HandleType::kPrepare, new PrepareCore()) {
  auto* core = core_as<PrepareCore>();
  detail::ThrowIfError(uv_prepare_init(loop->raw(), &core->prepare), "uv_prepare_init");
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->prepare));
  Start(std::move(callback));
}

void Prepare::Start(Callback callback) {
  auto* core = core_as<PrepareCore>();
  if (core == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  detail::ThrowIfError(uv_prepare_start(&core->prepare, &Prepare::OnPrepare), "uv_prepare_start");
}

void Prepare::Stop() {
  auto* core = core_as<PrepareCore>();
  if (core != nullptr) {
    uv_prepare_stop(&core->prepare);
  }
}

void Prepare::OnPrepare(uv_prepare_t* handle) {
  auto* core = static_cast<PrepareCore*>(handle->data);
  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }
  if (callback) {
    callback();
  }
}

// ---------------------------------------------------------------------------
// Check
// ---------------------------------------------------------------------------

namespace {

struct CheckCore : HandleCore {
  uv_check_t check{};
  std::function<void()> callback;
};

}  // namespace

Check::Check(Loop* loop, Callback callback) : Handle(loop, HandleType::kCheck, new CheckCore()) {
  auto* core = core_as<CheckCore>();
  detail::ThrowIfError(uv_check_init(loop->raw(), &core->check), "uv_check_init");
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->check));
  Start(std::move(callback));
}

void Check::Start(Callback callback) {
  auto* core = core_as<CheckCore>();
  if (core == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  detail::ThrowIfError(uv_check_start(&core->check, &Check::OnCheck), "uv_check_start");
}

void Check::Stop() {
  auto* core = core_as<CheckCore>();
  if (core != nullptr) {
    uv_check_stop(&core->check);
  }
}

void Check::OnCheck(uv_check_t* handle) {
  auto* core = static_cast<CheckCore*>(handle->data);
  std::function<void()> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }
  if (callback) {
    callback();
  }
}

}  // namespace uvpp
