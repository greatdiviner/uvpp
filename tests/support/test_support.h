// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <uv.h>

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>

namespace uvpp_test {

/// 把 `log::Default()` 临时接到一个 MemorySink 上，析构时把原 sink 与原级别还回去。
///
/// 用法：在要断言的调用之前构造，之后 `Snapshot()` 拿记录。它只改 `Default()`，
/// 不动其它 Logger 实例，也不改 ClockSource —— 测试里别的线程若同时写 Default()，
/// 记录会一起落到这里，所以断言一律按 tag 过滤。
class LogCapture {
 public:
  explicit LogCapture(uvpp::log::Level level = uvpp::log::Level::kTrace) {
    auto& logger = uvpp::log::Default();
    previous_sink_ = logger.sink();
    previous_level_ = logger.level();
    logger.SetSink(&sink_);
    logger.SetLevel(level);
  }
  LogCapture(const LogCapture&) = delete;
  LogCapture& operator=(const LogCapture&) = delete;
  ~LogCapture() {
    auto& logger = uvpp::log::Default();
    logger.SetSink(previous_sink_);
    logger.SetLevel(previous_level_);
  }

  /// 快照拷贝（`MemorySink::records()` 返回拷贝，别在同一个表达式里取元素引用）。
  std::vector<uvpp::log::StoredRecord> Snapshot() const { return sink_.records(); }

  /// 按 tag 过滤后的条数。
  std::size_t CountTag(std::string_view tag) const {
    std::size_t n = 0;
    for (const auto& record : sink_.records()) {
      if (record.tag == tag) ++n;
    }
    return n;
  }

  /// 找到第一条 tag 匹配的记录；找不到返回 nullptr 指向的快照为空。
  std::optional<uvpp::log::StoredRecord> FirstTag(std::string_view tag) const {
    for (const auto& record : sink_.records()) {
      if (record.tag == tag) return record;
    }
    return std::nullopt;
  }

 private:
  uvpp::log::MemorySink sink_;
  uvpp::log::Sink* previous_sink_ = nullptr;
  uvpp::log::Level previous_level_ = uvpp::log::Level::kInfo;
};

/// A value written by a loop-thread callback and read by the test thread.
///
/// The pattern everywhere in these tests is "start the operation, poll until the
/// callback ran, then assert what it produced". A plain `int` there is a data
/// race by the letter of the standard even though the polling makes it work in
/// practice - and ThreadSanitizer rightly says so. Cell keeps the bodies
/// unchanged (`status = rc`, `status != kPending`, `CHECK_EQ(status, 0)`) while
/// making the handshake a real acquire/release pair.
/// A container written by a loop-thread callback and read by the test thread.
///
/// `Cell` only covers scalars. A payload that has to be built up (`std::set` of
/// echoed strings, `std::vector` of results) needs the whole object guarded:
/// `guarded.with([](const std::set<std::string>& seen) { return seen.size(); })`.
template <class T>
class Guarded {
 public:
  template <class F>
  auto with(F&& f) -> decltype(f(std::declval<T&>())) {
    std::lock_guard<std::mutex> lock(mutex_);
    return f(value_);
  }

  template <class F>
  auto with(F&& f) const -> decltype(f(std::declval<const T&>())) {
    std::lock_guard<std::mutex> lock(mutex_);
    return f(value_);
  }

 private:
  mutable std::mutex mutex_;
  T value_{};
};

template <class T>
class Cell {
 public:
  Cell() = default;
  explicit Cell(T value) : value_(value) {}

  Cell& operator=(T value) {
    value_.store(value, std::memory_order_release);
    return *this;
  }

  operator T() const { return value_.load(std::memory_order_acquire); }
  T get() const { return value_.load(std::memory_order_acquire); }

 private:
  std::atomic<T> value_{};
};

/// Same idea for the accumulated payloads: `received.append(...)` on the loop
/// thread, `CHECK_EQ(received, std::string("..."))` on the test thread.
class Text {
 public:
  void append(const char* data, std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    value_.append(data, size);
  }
  void append(const char* data) {
    std::lock_guard<std::mutex> lock(mutex_);
    value_.append(data);
  }
  void assign(const char* data, std::size_t size) {
    std::lock_guard<std::mutex> lock(mutex_);
    value_.assign(data, size);
  }
  void clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    value_.clear();
  }

  std::string str() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return value_;
  }
  std::size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return value_.size();
  }
  bool empty() const { return size() == 0; }

  operator std::string() const { return str(); }

 private:
  mutable std::mutex mutex_;
  std::string value_;
};

inline std::ostream& operator<<(std::ostream& stream, const Text& text) {
  return stream << text.str();
}

inline bool operator==(const Text& text, const std::string& other) { return text.str() == other; }
inline bool operator==(const Text& text, const char* other) { return text.str() == other; }
inline bool operator!=(const Text& text, const std::string& other) { return !(text == other); }
inline bool operator!=(const Text& text, const char* other) { return !(text == other); }

/// Polls |predicate| until it returns true or |timeout| elapsed.
bool WaitFor(const std::function<bool()>& predicate,
             std::chrono::milliseconds timeout = std::chrono::seconds(5));

/// A connected TCP socket pair on loopback, used to exercise Poll.
///
/// libuv can only poll sockets on Windows, so the tests stick to sockets
/// everywhere instead of pipe fds.
class SocketPair {
 public:
  SocketPair();
  ~SocketPair();

  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  bool valid() const;
  /// The end that the loop watches (non-blocking).
  uv_os_sock_t read_end() const { return read_end_; }
  /// The end the test writes to (blocking).
  uv_os_sock_t write_end() const { return write_end_; }

  bool WriteOneByte();

 private:
  void Close();

  uv_os_sock_t read_end_ = static_cast<uv_os_sock_t>(-1);
  uv_os_sock_t write_end_ = static_cast<uv_os_sock_t>(-1);
};

}  // namespace uvpp_test
