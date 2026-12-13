// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/async.h>

#include <mutex>
#include <utility>

#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {
namespace {

struct AsyncCore : HandleCore {
  uv_async_t async{};
  std::function<void()> callback;
};

}  // namespace

Async::Async(Loop* loop, Callback callback) : Handle(loop, HandleType::kAsync, new AsyncCore()) {
  auto* core = core_as<AsyncCore>();
  detail::ThrowIfError(uv_async_init(loop->raw(), &core->async, &Async::OnAsync), "uv_async_init");
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->async));

  std::lock_guard<std::mutex> lock(core->mutex);
  core->callback = std::move(callback);
}

bool Async::Send() {
  auto* core = core_as<AsyncCore>();
  if (core == nullptr || !core->IsOpen()) {
    return false;
  }
  // Documented as safe to call from any thread.
  return uv_async_send(&core->async) == 0;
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
