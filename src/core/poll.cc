// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/poll.h>

#include <mutex>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct PollCore : HandleCore {
  uv_poll_t poll{};
  std::function<void(int, unsigned)> callback;
};

}  // namespace

Poll::Poll(Loop* loop, intptr_t fd, bool is_socket, int* error) noexcept
    : Handle(loop, HandleType::kPoll, new PollCore()), fd_(fd), is_socket_(is_socket) {
  auto* core = core_as<PollCore>();

  const int result = is_socket_ ? uv_poll_init_socket(loop->raw(), &core->poll,
                                                      static_cast<uv_os_sock_t>(fd))
                                : uv_poll_init(loop->raw(), &core->poll, static_cast<int>(fd));
  if (result < 0) {
    detail::StoreError(error, result);
    AbortInit();
    return;
  }

  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->poll));
}

std::shared_ptr<Poll> Poll::FromFd(Loop* loop, int fd, int* error) {
  detail::StoreError(error, 0);
#if defined(_WIN32)
  (void)loop;
  (void)fd;
  // libuv on Windows can only poll sockets.
  detail::StoreError(error, UV_ENOSYS);
  return nullptr;
#else
  if (loop == nullptr || fd < 0) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Poll> poll(new Poll(loop, static_cast<intptr_t>(fd), false, error));
  if (poll->core() == nullptr) {
    return nullptr;
  }
  return poll;
#endif
}

std::shared_ptr<Poll> Poll::FromSocket(Loop* loop, uv_os_sock_t socket, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Poll> poll(new Poll(loop, static_cast<intptr_t>(socket), true, error));
  if (poll->core() == nullptr) {
    return nullptr;
  }
  return poll;
}

int Poll::Start(unsigned events, Callback callback) {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }

  return uv_poll_start(&core->poll, static_cast<int>(events), &Poll::OnPoll);
}

void Poll::Stop() {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return;
  }
  uv_poll_stop(&core->poll);
}

int Poll::SetEvents(unsigned events) {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  // uv_poll_start() with the same callback simply replaces the event mask.
  return uv_poll_start(&core->poll, static_cast<int>(events), &Poll::OnPoll);
}

void Poll::OnPoll(uv_poll_t* handle, int status, int events) {
  auto* core = static_cast<PollCore*>(handle->data);

  std::function<void(int, unsigned)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }

  if (callback) {
    callback(status, static_cast<unsigned>(events));
  }
}

}  // namespace uvpp
