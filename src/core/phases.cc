// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/phases.h>

#include <mutex>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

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

std::shared_ptr<Idle> Idle::Create(Loop* loop, Callback callback, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  int rc = 0;
  std::shared_ptr<Idle> idle(new Idle(loop, &rc));
  if (idle->core() == nullptr) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = idle->Start(std::move(callback));
  if (rc < 0) {
    idle->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  return idle;
}

Idle::Idle(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kIdle, new IdleCore()) {
  auto* core = core_as<IdleCore>();
  const int rc = uv_idle_init(loop->raw(), &core->idle);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->idle));
}

int Idle::Start(Callback callback) {
  auto* core = core_as<IdleCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  return uv_idle_start(&core->idle, &Idle::OnIdle);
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

std::shared_ptr<Prepare> Prepare::Create(Loop* loop, Callback callback, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  int rc = 0;
  std::shared_ptr<Prepare> prepare(new Prepare(loop, &rc));
  if (prepare->core() == nullptr) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = prepare->Start(std::move(callback));
  if (rc < 0) {
    prepare->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  return prepare;
}

Prepare::Prepare(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kPrepare, new PrepareCore()) {
  auto* core = core_as<PrepareCore>();
  const int rc = uv_prepare_init(loop->raw(), &core->prepare);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->prepare));
}

int Prepare::Start(Callback callback) {
  auto* core = core_as<PrepareCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  return uv_prepare_start(&core->prepare, &Prepare::OnPrepare);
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

std::shared_ptr<Check> Check::Create(Loop* loop, Callback callback, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  int rc = 0;
  std::shared_ptr<Check> check(new Check(loop, &rc));
  if (check->core() == nullptr) {
    detail::StoreError(error, rc);
    return nullptr;
  }
  rc = check->Start(std::move(callback));
  if (rc < 0) {
    check->Close();
    detail::StoreError(error, rc);
    return nullptr;
  }
  return check;
}

Check::Check(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kCheck, new CheckCore()) {
  auto* core = core_as<CheckCore>();
  const int rc = uv_check_init(loop->raw(), &core->check);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->check));
}

int Check::Start(Callback callback) {
  auto* core = core_as<CheckCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }
  return uv_check_start(&core->check, &Check::OnCheck);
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
