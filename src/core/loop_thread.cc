// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/loop_thread.h>

#include <utility>

#include <uvpp/core/detail/handle_core.h>
#include <uvpp/core/error.h>

namespace uvpp {

LoopThread::LoopThread(std::string name) : LoopThread(std::move(name), Loop::Options{}) {}

LoopThread::LoopThread(std::string name, Loop::Options options)
    : name_(std::move(name)), options_(std::move(options)) {}

LoopThread::~LoopThread() {
  Stop();
  Join();
}

int LoopThread::Start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (loop_ != nullptr || started_) {
    return UV_EALREADY;
  }

  int rc = 0;
  std::shared_ptr<Loop> loop = Loop::Create(options_, &rc);
  if (!loop) {
    return rc < 0 ? rc : UV_EINVAL;
  }

  loop_ = loop;
  loop_ptr_.store(loop.get(), std::memory_order_release);

  // uv_thread_create is plain C: it reports failure through its return value,
  // there is nothing to catch here.
  rc = uv_thread_create(&thread_, &LoopThread::ThreadEntry, this);
  if (rc < 0) {
    loop_ptr_.store(nullptr, std::memory_order_release);
    loop_.reset();
    return rc;
  }
  started_ = true;
  return 0;
}

void LoopThread::ThreadEntry(void* arg) {
  static_cast<LoopThread*>(arg)->ThreadMain();
}

void LoopThread::ThreadMain() {
  std::shared_ptr<Loop> loop;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    loop = loop_;
  }
  detail::SetCurrentThreadName(name_.c_str());
  if (loop) {
    loop->Run();
  }
}

void LoopThread::Stop() {
  std::shared_ptr<Loop> loop;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    loop = loop_;
  }
  if (loop != nullptr) {
    loop->Stop();
  }
}

void LoopThread::Join() {
  if (!started_) {
    return;
  }

  const uv_thread_t self = uv_thread_self();
  if (uv_thread_equal(&thread_, &self) != 0) {
    // Called from the loop thread itself (e.g. inside a task): joining ourselves
    // would dead-lock. The destructor path never hits this because it runs on the
    // owner thread.
    return;
  }

  uv_thread_join(&thread_);

  std::lock_guard<std::mutex> lock(mutex_);
  started_ = false;
  loop_ptr_.store(nullptr, std::memory_order_release);
  loop_.reset();  // destroyed here, after the loop thread finished
}

bool LoopThread::IsRunning() const noexcept {
  Loop* loop = loop_ptr_.load(std::memory_order_acquire);
  return loop != nullptr && loop->IsRunning();
}

bool LoopThread::Post(Loop::Task task) {
  Loop* loop = loop_ptr_.load(std::memory_order_acquire);
  if (loop == nullptr) {
    return false;
  }
  return loop->Post(std::move(task));
}

bool LoopThread::RunInLoopSync(Loop::Task task, std::chrono::milliseconds timeout) {
  Loop* loop = loop_ptr_.load(std::memory_order_acquire);
  if (loop == nullptr) {
    return false;
  }
  return loop->RunInLoopSync(std::move(task), timeout);
}

}  // namespace uvpp
