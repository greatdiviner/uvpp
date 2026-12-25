// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/random.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace {

/// What the completion callback touches. It is refcounted because the request
/// outlives the coroutine whenever the await is cancelled: the worker thread is
/// already running and will still call back.
struct RandomState {
  std::shared_ptr<Event> event;
  std::atomic<int> status{0};
};

/// libuv's own request struct plus the refcounted state. Freed by the callback.
struct RandomRequest {
  uv_random_t req{};
  std::shared_ptr<RandomState> state;
};

void OnRandomDone(uv_random_t* request, int status, void* /*buffer*/, std::size_t /*size*/) {
  auto* self = static_cast<RandomRequest*>(request->data);
  if (self == nullptr) {
    return;
  }
  if (self->state) {
    self->state->status.store(status, std::memory_order_release);
    self->state->event->Set();
  }
  delete self;
}

}  // namespace

int RandomBytes(void* buffer, std::size_t size) {
  if (buffer == nullptr && size != 0) {
    return UV_EINVAL;
  }
  // A null loop and a null callback is libuv's blocking form: no request struct,
  // straight into getrandom()/BCryptGenRandom.
  return uv_random(nullptr, nullptr, buffer, size, 0, nullptr);
}

int RandomUInt64(std::uint64_t* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  return RandomBytes(out, sizeof(*out));
}

int RandomHex(std::string* out, std::size_t bytes) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();
  if (bytes == 0) {
    return 0;
  }

  // 32 KiB of entropy per call keeps the stack frame small; a single draw for the
  // whole output would need a heap buffer for large sizes.
  static constexpr std::size_t kChunk = 1024;
  static const char kDigits[] = "0123456789abcdef";
  unsigned char chunk[kChunk];

  out->reserve(bytes * 2);
  std::size_t remaining = bytes;
  while (remaining > 0) {
    const std::size_t take = remaining < kChunk ? remaining : kChunk;
    const int rc = RandomBytes(chunk, take);
    if (rc != 0) {
      out->clear();
      return rc;
    }
    for (std::size_t i = 0; i < take; ++i) {
      const unsigned char byte = chunk[i];
      out->push_back(kDigits[byte >> 4]);
      out->push_back(kDigits[byte & 0x0F]);
    }
    remaining -= take;
  }
  return 0;
}

Task<Result<void>> RandomFill(Loop* loop, void* buffer, std::size_t size) {
  if (loop == nullptr) {
    co_return Error(UV_EINVAL);
  }
  if (buffer == nullptr && size != 0) {
    co_return Error(UV_EINVAL);
  }

  std::shared_ptr<RandomState> state = std::make_shared<RandomState>();
  state->event = std::make_shared<Event>();

  auto* request = new RandomRequest();
  request->state = state;
  request->req.data = request;

  const int rc = uv_random(loop->raw(), &request->req, buffer, size, 0, &OnRandomDone);
  if (rc != 0) {
    delete request;
    co_return Error(rc);
  }

  // Hold the state by value: a cancelled await destroys the frame, and the
  // request's own reference is what keeps the callback's writes valid.
  Result<void> waited = co_await state->event->Wait();
  if (!waited) {
    co_return Error(waited.error());
  }
  const int status = state->status.load(std::memory_order_acquire);
  if (status != 0) {
    co_return Error(status);
  }
  co_return Result<void>();
}

}  // namespace uvpp
