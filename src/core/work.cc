// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/work.h>

#include <atomic>
#include <utility>

#include <uvpp/core/error.h>

namespace uvpp {

/// Shared by the Work object and by the pending libuv request.
///
/// uv_queue_work() requests have no close callback, so the "closed" moment is
/// the after-work callback. Two references exist: one for the Work wrapper, one
/// for the request; whoever releases last frees the state.
struct Work::State {
  uv_work_t work{};
  std::atomic<int> refs{2};
  std::function<void()> fn;
  std::function<void(int)> after;
  std::atomic<bool> done{false};

  void Release() noexcept {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }
};

Work::Work(Loop* loop, WorkFn work, AfterFn after, int* error) noexcept {
  state_ = new State();
  state_->fn = std::move(work);
  state_->after = std::move(after);
  state_->work.data = state_;

  const int result = uv_queue_work(loop->raw(), &state_->work, &Work::OnWork, &Work::OnAfterWork);
  if (result < 0) {
    state_->Release();
    state_->Release();
    state_ = nullptr;
    detail::StoreError(error, result);
  }
}

Work::~Work() {
  if (state_ != nullptr) {
    state_->Release();
    state_ = nullptr;
  }
}

std::shared_ptr<Work> Work::Submit(Loop* loop, WorkFn work, AfterFn after, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Work> request(new Work(loop, std::move(work), std::move(after), error));
  if (request->state_ == nullptr) {
    return nullptr;
  }
  return request;
}

int Work::Cancel() {
  if (state_ == nullptr) {
    return UV_EBADF;
  }
  return uv_cancel(reinterpret_cast<uv_req_t*>(&state_->work));
}

bool Work::IsDone() const noexcept {
  return state_ != nullptr && state_->done.load(std::memory_order_acquire);
}

void Work::OnWork(uv_work_t* request) {
  auto* state = static_cast<State*>(request->data);
  if (state->fn) {
    state->fn();
  }
}

void Work::OnAfterWork(uv_work_t* request, int status) {
  auto* state = static_cast<State*>(request->data);
  state->done.store(true, std::memory_order_release);

  auto after = std::move(state->after);
  state->after = nullptr;
  if (after) {
    after(status);
  }

  state->Release();  // the request reference
}

}  // namespace uvpp
