// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/poll.h>

#include <mutex>
#include <utility>

#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {
namespace {

struct PollCore : HandleCore {
  uv_poll_t poll{};
  std::function<void(int, unsigned)> callback;
};

}  // namespace

Poll::Poll(Loop* loop, intptr_t fd, bool is_socket)
    : Handle(loop, HandleType::kPoll, new PollCore()), fd_(fd), is_socket_(is_socket) {
  auto* core = core_as<PollCore>();

  const int result = is_socket_
                         ? uv_poll_init_socket(loop->raw(), &core->poll,
                                               static_cast<uv_os_sock_t>(fd))
                         : uv_poll_init(loop->raw(), &core->poll, static_cast<int>(fd));
  detail::ThrowIfError(result, is_socket_ ? "uv_poll_init_socket" : "uv_poll_init");

  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->poll));
}

std::shared_ptr<Poll> Poll::FromFd(Loop* loop, int fd) {
#if defined(_WIN32)
  (void)loop;
  (void)fd;
  detail::ThrowInvalid("uvpp::Poll::FromFd",
                       "libuv on Windows can only poll sockets, use FromSocket()");
#else
  if (fd < 0) {
    detail::ThrowInvalid("uvpp::Poll::FromFd", "invalid file descriptor");
  }
  return std::shared_ptr<Poll>(new Poll(loop, static_cast<intptr_t>(fd), false));
#endif
}

std::shared_ptr<Poll> Poll::FromSocket(Loop* loop, uv_os_sock_t socket) {
  return std::shared_ptr<Poll>(new Poll(loop, static_cast<intptr_t>(socket), true));
}

void Poll::Start(unsigned events, Callback callback) {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->callback = std::move(callback);
  }

  detail::ThrowIfError(uv_poll_start(&core->poll, static_cast<int>(events), &Poll::OnPoll),
                       "uv_poll_start");
}

void Poll::Stop() {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return;
  }
  uv_poll_stop(&core->poll);
}

void Poll::SetEvents(unsigned events) {
  auto* core = core_as<PollCore>();
  if (core == nullptr) {
    return;
  }
  // uv_poll_start() with the same callback simply replaces the event mask.
  detail::ThrowIfError(uv_poll_start(&core->poll, static_cast<int>(events), &Poll::OnPoll),
                       "uv_poll_start");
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
