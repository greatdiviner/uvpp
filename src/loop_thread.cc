// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/loop_thread.h>

#include <utility>

#include <uvpp/detail/handle_core.h>
#include <uvpp/error.h>

namespace uvpp {

LoopThread::LoopThread(std::string name, Loop::Options options)
    : name_(std::move(name)), options_(std::move(options)) {}

LoopThread::~LoopThread() {
  Stop();
  Join();
}

void LoopThread::Start() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (loop_ != nullptr) {
    return;
  }

  std::shared_ptr<Loop> loop = std::make_shared<Loop>(options_);
  loop_ = loop;
  loop_ptr_.store(loop.get(), std::memory_order_release);

  try {
    thread_ = std::thread([loop, name = name_]() { ThreadMain(loop, name); });
  } catch (...) {
    loop_ptr_.store(nullptr, std::memory_order_release);
    loop_.reset();
    throw;
  }
}

void LoopThread::ThreadMain(const std::shared_ptr<Loop>& loop, const std::string& name) {
  detail::SetCurrentThreadName(name.c_str());
  try {
    loop->Run();
  } catch (...) {
    // A loop thread must never take the process down; Run() only throws on
    // programming errors, and those are reported by the owning thread.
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
  if (!thread_.joinable()) {
    return;
  }
  if (thread_.get_id() == std::this_thread::get_id()) {
    // Called from the loop thread itself (e.g. inside a task): detach instead of
    // dead-locking on ourselves. The destructor path never hits this because it
    // runs on the owner thread.
    return;
  }

  thread_.join();

  std::lock_guard<std::mutex> lock(mutex_);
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
