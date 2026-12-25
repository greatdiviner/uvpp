// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log.h>

#include <uv.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <type_traits>

#if defined(UVPP_HAS_MARS_XLOG) && UVPP_HAS_MARS_XLOG
#include <mars/xlog/xlogger_interface.h>
#endif

namespace uvpp {
namespace log {
namespace {

std::uint64_t UnixNanos() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

template <class ThreadId>
std::uint64_t ThreadIdToU64(ThreadId self) noexcept {
  // uv_thread_t is a HANDLE (pointer) on Windows, pthread_t on POSIX: an
  // unsigned long on Linux but an opaque pointer on macOS/iOS. Casting the
  // value of a pointer to uint64_t does not compile there, so branch on the
  // actual typedef instead of on the platform.
  if constexpr (std::is_pointer_v<ThreadId>) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(self));
  } else if constexpr (std::is_integral_v<ThreadId>) {
    return static_cast<std::uint64_t>(self);
  } else {
    static_assert(sizeof(self) <= sizeof(std::uint64_t), "unexpected uv_thread_t size");
    std::uint64_t id = 0;
    std::memcpy(&id, &self, sizeof(self));
    return id;
  }
}

std::uint64_t CurrentThreadId() noexcept { return ThreadIdToU64(uv_thread_self()); }

}  // namespace

const char* LevelName(Level level) noexcept {
  switch (level) {
    case Level::kTrace:
      return "TRACE";
    case Level::kDebug:
      return "DEBUG";
    case Level::kInfo:
      return "INFO";
    case Level::kWarn:
      return "WARN";
    case Level::kError:
      return "ERROR";
    case Level::kFatal:
      return "FATAL";
  }
  return "UNKNOWN";
}

Logger::Logger(Level min_level, Sink* sink) noexcept
    : level_(static_cast<int>(min_level)), sink_(sink) {}

void Logger::SetSink(Sink* sink) noexcept { sink_.store(sink, std::memory_order_release); }
Sink* Logger::sink() const noexcept { return sink_.load(std::memory_order_acquire); }

void Logger::SetLevel(Level min_level) noexcept {
  level_.store(static_cast<int>(min_level), std::memory_order_release);
}
Level Logger::level() const noexcept { return static_cast<Level>(level_.load(std::memory_order_acquire)); }

bool Logger::Enabled(Level level) const noexcept {
  return static_cast<int>(level) >= level_.load(std::memory_order_relaxed);
}

int Logger::Log(Level level, std::string_view tag, std::string_view message) noexcept {
  if (!Enabled(level)) {
    filtered_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  Sink* sink = sink_.load(std::memory_order_acquire);
  if (sink == nullptr) {
    no_sink_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  Record record;
  record.level = level;
  record.timestamp_ns = UnixNanos();
  record.thread_id = CurrentThreadId();
  record.tag = tag.data() == nullptr ? "" : tag.data();
  record.message = message;
  const int rc = sink->Write(record);
  if (rc == 0) {
    written_.fetch_add(1, std::memory_order_relaxed);
  } else {
    failed_.fetch_add(1, std::memory_order_relaxed);
  }
  return rc;
}

Stats Logger::stats() const noexcept {
  Stats out;
  out.written = written_.load(std::memory_order_relaxed);
  out.filtered = filtered_.load(std::memory_order_relaxed);
  out.no_sink = no_sink_.load(std::memory_order_relaxed);
  out.failed = failed_.load(std::memory_order_relaxed);
  return out;
}

void Logger::ResetStats() noexcept {
  written_.store(0, std::memory_order_relaxed);
  filtered_.store(0, std::memory_order_relaxed);
  no_sink_.store(0, std::memory_order_relaxed);
  failed_.store(0, std::memory_order_relaxed);
}

Logger& Default() noexcept {
  static Logger logger;
  return logger;
}

int MemorySink::Write(const Record& record) noexcept {
  StoredRecord stored;
  stored.level = record.level;
  stored.timestamp_ns = record.timestamp_ns;
  stored.thread_id = record.thread_id;
  stored.tag = record.tag == nullptr ? std::string() : std::string(record.tag);
  stored.message = std::string(record.message);
  std::lock_guard<std::mutex> lock(mutex_);
  records_.push_back(std::move(stored));
  return 0;
}

std::vector<StoredRecord> MemorySink::records() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return records_;
}

std::size_t MemorySink::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return records_.size();
}

void MemorySink::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  records_.clear();
}

#if defined(UVPP_HAS_MARS_XLOG) && UVPP_HAS_MARS_XLOG
namespace {

TLogLevel ToXlogLevel(Level level) noexcept {
  switch (level) {
    case Level::kTrace:
      return kLevelVerbose;
    case Level::kDebug:
      return kLevelDebug;
    case Level::kInfo:
      return kLevelInfo;
    case Level::kWarn:
      return kLevelWarn;
    case Level::kError:
      return kLevelError;
    case Level::kFatal:
      return kLevelFatal;
  }
  return kLevelInfo;
}

}  // namespace

struct MarsXlog::Impl {
  mars::comm::XloggerCategory* category = nullptr;
  std::string name_prefix;
  bool closed = false;
};

MarsXlog::MarsXlog(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Result<std::unique_ptr<MarsXlog>> MarsXlog::Create(const Options& options) {
  if (options.log_dir.empty() || options.cache_dir.empty() || options.name_prefix.empty()) {
    return uvpp::Error(UV_EINVAL);
  }
  {
    mars::xlog::XLogConfig config;
    config.mode_ = options.sync_mode ? mars::xlog::kAppenderSync : mars::xlog::kAppenderAsync;
    config.logdir_ = options.log_dir;
    config.nameprefix_ = options.name_prefix;
    config.pub_key_ = options.pub_key;
    config.compress_mode_ = options.compress ? mars::xlog::kZlib : mars::xlog::kZstd;
    config.compress_level_ = options.compress_level;
    config.cachedir_ = options.cache_dir;
    config.cache_days_ = options.cache_days;
    auto* category = mars::xlog::NewXloggerInstance(config, ToXlogLevel(options.min_level));
    if (category == nullptr) return uvpp::Error(UV_ENOMEM);
    mars::xlog::SetConsoleLogOpen(reinterpret_cast<uintptr_t>(category), options.console);
    if (options.max_file_size > 0) {
      mars::xlog::SetMaxFileSize(reinterpret_cast<uintptr_t>(category),
                                 static_cast<long>(options.max_file_size));
    }
    if (options.max_alive_seconds > 0) {
      mars::xlog::SetMaxAliveTime(reinterpret_cast<uintptr_t>(category), options.max_alive_seconds);
    }
    auto impl = std::make_unique<Impl>();
    impl->category = category;
    impl->name_prefix = options.name_prefix;
    return std::unique_ptr<MarsXlog>(new MarsXlog(std::move(impl)));
  }
}

MarsXlog::~MarsXlog() { Close(); }

int MarsXlog::Write(const Record& record) noexcept {
  if (impl_ == nullptr || impl_->category == nullptr || impl_->closed) return UV_EINVAL;
  {
    XLoggerInfo info{};
    info.level = ToXlogLevel(record.level);
    info.tag = record.tag == nullptr ? "" : record.tag;
    info.filename = "uvpp";
    info.func_name = "";
    info.line = 0;
    info.timeval.tv_sec = static_cast<long>(record.timestamp_ns / 1000000000ULL);
    info.timeval.tv_usec = static_cast<long>((record.timestamp_ns % 1000000000ULL) / 1000ULL);
    info.pid = xlogger_pid();
    info.tid = static_cast<intmax_t>(record.thread_id);
    info.maintid = xlogger_maintid();
    info.traceLog = 0;
    std::string payload(record.message);
    mars::xlog::XloggerWrite(reinterpret_cast<uintptr_t>(impl_->category), &info, payload.c_str());
    return 0;
  }
}

void MarsXlog::Flush() noexcept {
  if (impl_ == nullptr || impl_->closed) return;
  mars::xlog::Flush(reinterpret_cast<uintptr_t>(impl_->category), true);
}

void MarsXlog::Close() noexcept {
  if (impl_ == nullptr || impl_->closed) return;
  impl_->closed = true;
  mars::xlog::Flush(reinterpret_cast<uintptr_t>(impl_->category), true);
  mars::xlog::ReleaseXloggerInstance(impl_->name_prefix.c_str());
  impl_->category = nullptr;
}

bool MarsXlog::available() noexcept { return true; }

#else  // Mars xlog disabled

struct MarsXlog::Impl {};

MarsXlog::MarsXlog(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
MarsXlog::~MarsXlog() = default;

Result<std::unique_ptr<MarsXlog>> MarsXlog::Create(const Options&) {
  return uvpp::Error(UV_ENOTSUP);
}

int MarsXlog::Write(const Record&) noexcept { return UV_ENOTSUP; }
void MarsXlog::Flush() noexcept {}
void MarsXlog::Close() noexcept {}
bool MarsXlog::available() noexcept { return false; }

#endif

}  // namespace log
}  // namespace uvpp
