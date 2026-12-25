// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/async.h>

#include <mutex>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct AsyncCore : HandleCore {
  uv_async_t async{};
  std::function<void()> callback;
};

}  // namespace

std::shared_ptr<Async> Async::Create(Loop* loop, Callback callback, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Async> async(new Async(loop, std::move(callback), error));
  if (async->core() == nullptr) {
    return nullptr;
  }
  return async;
}

Async::Async(Loop* loop, Callback callback, int* error) noexcept
    : Handle(loop, HandleType::kAsync, new AsyncCore()) {
  auto* core = core_as<AsyncCore>();

  const int rc = uv_async_init(loop->raw(), &core->async, &Async::OnAsync);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->async));

  std::lock_guard<std::mutex> lock(core->mutex);
  core->callback = std::move(callback);
}

int Async::Send() {
  auto* core = core_as<AsyncCore>();
  if (core == nullptr || !core->IsOpen()) {
    return UV_EBADF;
  }
  // Documented as safe to call from any thread.
  return uv_async_send(&core->async);
}

void Async::SetCallback(Callback callback) {
  auto* core = core_as<AsyncCore>();
  if (core == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->callback = std::move(callback);
}

void Async::OnAsync(uv_async_t* handle) {
  auto* core = static_cast<AsyncCore*>(handle->data);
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
