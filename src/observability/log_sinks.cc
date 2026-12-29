// uvpp - 内置日志目的地与极简配置入口实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_sinks.h>

#include <uvpp/observability/log_format.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#endif
#if defined(__APPLE__)
#include <os/log.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <syslog.h>
#endif

namespace uvpp {
namespace log {
namespace {

bool TagMatches(std::string_view tag, const std::vector<std::string>& prefixes) noexcept {
  if (prefixes.empty()) return true;
  for (const std::string& prefix : prefixes) {
    if (tag.size() >= prefix.size() && tag.substr(0, prefix.size()) == prefix) return true;
  }
  return false;
}

bool IsTty(std::FILE* stream) noexcept {
  if (stream == nullptr) return false;
#if defined(_WIN32)
  return ::_isatty(::_fileno(stream)) != 0;
#else
  return ::isatty(::fileno(stream)) != 0;
#endif
}

int LastErrnoToUv() noexcept {
  const int err = errno;
  return err == 0 ? UV_EIO : uv_translate_sys_error(err);
}

int BuildFormatter(FormatterPtr* out, const std::string& pattern, bool json, bool otel_json,
                   TimeZone tz, TimestampPrecision precision, bool color, bool redact,
                   bool escape_newlines, bool include_empty, std::size_t max_bytes) {
  if (json || otel_json) {
    JsonFormatterOptions o;
    o.timezone = tz;
    o.precision = precision;
    o.include_empty = include_empty;
    o.redact_sensitive = redact;
    o.otel_fields = otel_json;
    o.max_output_bytes = max_bytes == 0 ? 8192 : std::max<std::size_t>(max_bytes, 256);
    auto created = JsonFormatter::Create(o);
    if (!created) return created.error();
    *out = *created;
    return 0;
  }
  TextFormatterOptions o;
  o.pattern = pattern.empty() ? PatternForPreset(Preset::kDefault) : pattern;
  o.timezone = tz;
  o.precision = precision;
  o.color = color;
  o.redact_sensitive = redact;
  o.escape_newlines = escape_newlines;
  o.max_output_bytes = max_bytes == 0 ? 4096 : max_bytes;
  auto created = TextFormatter::Create(std::move(o));
  if (!created) return created.error();
  *out = *created;
  return 0;
}

// 把 StoredRecord 还原为只读 Record 视图（views 必须比返回的 Record 活得久）。
Record ViewStored(const StoredRecord& stored, std::vector<FieldValue>* views) {
  Record rec;
  rec.level = stored.level;
  rec.timestamp_ns = stored.timestamp_ns;
  rec.thread_id = stored.thread_id;
  rec.tag = stored.tag.c_str();
  rec.message = stored.message;
  rec.process_id = stored.process_id;
  rec.process_name = stored.process_name;
  rec.coroutine_id = stored.coroutine_id;
  if (!stored.file.empty()) {
    rec.source.file = stored.file.c_str();
    rec.source.line = stored.line;
    rec.source.function = stored.function.empty() ? nullptr : stored.function.c_str();
  }
  rec.logger_name = stored.logger_name;
  rec.service_name = stored.service_name;
  rec.env = stored.env;
  rec.host = stored.host;
  rec.trace_id = stored.trace_id;
  rec.span_id = stored.span_id;
  rec.parent_span_id = stored.parent_span_id;
  rec.request_id = stored.request_id;
  rec.node_id = stored.node_id;
  rec.error_code = stored.error_code;
  views->reserve(stored.fields.size());
  for (const OwnedFieldValue& f : stored.fields) {
    FieldValue v;
    v.key = f.key;
    v.kind = f.kind;
    v.text = f.text;
    v.i64 = f.i64;
    v.u64 = f.u64;
    v.f64 = f.f64;
    v.b = f.b;
    views->push_back(v);
  }
  rec.fields = std::span<const FieldValue>(views->data(), views->size());
  return rec;
}

// 简单的格式化 Sink 基类辅助：持有一个 Formatter 与输出缓冲。
class FormattedCore {
 public:
  FormattedCore(FormatterPtr formatter, Level level, std::vector<std::string> prefixes,
                std::size_t max_record_bytes)
      : formatter_(std::move(formatter)), level_(level), prefixes_(std::move(prefixes)),
        buffer_(std::max<std::size_t>(max_record_bytes, 256) + 1024) {}

  bool Filtered(const Record& record) const noexcept {
    return static_cast<int>(record.level) < static_cast<int>(level_) ||
           !TagMatches(record.tag == nullptr ? std::string_view{} : std::string_view(record.tag),
                       prefixes_);
  }

  int FormatLocked(const Record& record, std::size_t* len) noexcept {
    if (formatter_ == nullptr) return UV_EINVAL;
    std::size_t written = 0;
    const int rc = formatter_->Format(record, std::span<char>(buffer_.data(), buffer_.size()),
                                      &written);
    if (rc != 0) return rc;
    if (written + 1 > buffer_.size()) return UV_EMSGSIZE;
    buffer_[written] = '\n';
    *len = written + 1;
    return 0;
  }

  std::vector<char>& buffer() noexcept { return buffer_; }
  const FormatterPtr& formatter() const noexcept { return formatter_; }

 private:
  FormatterPtr formatter_;
  Level level_;
  std::vector<std::string> prefixes_;
  std::vector<char> buffer_;
};

}  // namespace

// ---------------------------------------------------------------------------
// ConsoleSink
// ---------------------------------------------------------------------------
struct ConsoleSink::Impl {
  Options options;
  FormattedCore core;
  std::FILE* stream = nullptr;
  std::mutex mutex;

  Impl(Options o, FormattedCore c, std::FILE* s)
      : options(std::move(o)), core(std::move(c)), stream(s) {}
};

ConsoleSink::ConsoleSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
ConsoleSink::~ConsoleSink() = default;

Result<std::shared_ptr<ConsoleSink>> ConsoleSink::Create() { return Create(Options{}); }

Result<std::shared_ptr<ConsoleSink>> ConsoleSink::Create(Options options) {
  std::FILE* stream = options.stream_override;
  if (stream == nullptr) {
    stream = options.stream == ConsoleStream::kStderr ? stderr : stdout;
  }
  bool color = false;
  if (!options.json && !options.otel_json) {
    if (options.color == ColorMode::kAlways) color = true;
    else if (options.color == ColorMode::kAuto) color = IsTty(stream);
  }
  FormatterPtr formatter;
  const int rc = BuildFormatter(&formatter, options.pattern, options.json, options.otel_json,
                                options.timezone, options.precision, color,
                                options.redact_sensitive, options.escape_newlines,
                                options.include_empty, options.max_record_bytes);
  if (rc != 0) return uvpp::Error(rc);
  FormattedCore core(formatter, options.level, options.tag_prefixes, options.max_record_bytes);
  auto impl = std::make_unique<Impl>(std::move(options), std::move(core), stream);
  return std::shared_ptr<ConsoleSink>(new ConsoleSink(std::move(impl)));
}

int ConsoleSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr || impl_->stream == nullptr) return UV_EINVAL;
  if (impl_->core.Filtered(record)) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::size_t len = 0;
  const int rc = impl_->core.FormatLocked(record, &len);
  if (rc != 0) return rc;
  const std::size_t written =
      std::fwrite(impl_->core.buffer().data(), 1, len, impl_->stream);
  std::fflush(impl_->stream);
  return written == len ? 0 : LastErrnoToUv();
}

void ConsoleSink::Flush() noexcept {
  if (impl_ == nullptr || impl_->stream == nullptr) return;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::fflush(impl_->stream);
}

const ConsoleSink::Options& ConsoleSink::options() const noexcept { return impl_->options; }

// ---------------------------------------------------------------------------
// FileSink
// ---------------------------------------------------------------------------
namespace {
bool RenameReplace(const std::string& from, const std::string& to) noexcept {
#if defined(_WIN32)
  std::remove(to.c_str());
#endif
  return std::rename(from.c_str(), to.c_str()) == 0;
}
}  // namespace

struct FileSink::Impl {
  Options options;
  FormattedCore core;
  std::mutex mutex;
  std::FILE* file = nullptr;
  std::uint64_t size = 0;
  bool closed = false;

  Impl(Options o, FormattedCore c) : options(std::move(o)), core(std::move(c)) {}

  int OpenLocked() noexcept {
    file = std::fopen(options.path.c_str(), "ab");
    if (file == nullptr) return LastErrnoToUv();
    std::fseek(file, 0, SEEK_END);
    const long pos = std::ftell(file);
    size = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
    return 0;
  }

  void CloseFileLocked() noexcept {
    if (file != nullptr) {
      std::fflush(file);
      std::fclose(file);
      file = nullptr;
    }
  }

  int RotateLocked() noexcept {
    CloseFileLocked();
    const std::string& path = options.path;
    if (options.max_files == 0) {
      std::remove(path.c_str());
    } else {
      for (std::size_t i = options.max_files; i >= 2; --i) {
        const std::string from = path + "." + std::to_string(i - 1);
        const std::string to = path + "." + std::to_string(i);
        RenameReplace(from, to);
      }
      RenameReplace(path, path + ".1");
    }
    size = 0;
    return OpenLocked();
  }
};

FileSink::FileSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
FileSink::~FileSink() { Close(); }

Result<std::shared_ptr<FileSink>> FileSink::Create(Options options) {
  if (options.path.empty()) return uvpp::Error(UV_EINVAL);
  // 跨平台自动建父目录：路径里带子目录（例如 logs/{process}/app.log）时不需要调用方先 mkdir。
  const std::filesystem::path parent = std::filesystem::path(options.path).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) return uvpp::Error(UV_EIO);
  }
  FormatterPtr formatter;
  const int rc = BuildFormatter(&formatter, options.pattern, options.json, options.otel_json,
                                options.timezone, options.precision, false,
                                options.redact_sensitive, options.escape_newlines,
                                options.include_empty, options.max_record_bytes);
  if (rc != 0) return uvpp::Error(rc);
  FormattedCore core(formatter, options.level, options.tag_prefixes, options.max_record_bytes);
  auto impl = std::make_unique<Impl>(std::move(options), std::move(core));
  const int open_rc = impl->OpenLocked();
  if (open_rc != 0) return uvpp::Error(open_rc);
  return std::shared_ptr<FileSink>(new FileSink(std::move(impl)));
}

int FileSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  if (impl_->core.Filtered(record)) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->closed || impl_->file == nullptr) return UV_EBADF;
  std::size_t len = 0;
  int rc = impl_->core.FormatLocked(record, &len);
  if (rc != 0) return rc;
  if (impl_->options.rotate_bytes > 0 && impl_->size > 0 &&
      impl_->size + len > impl_->options.rotate_bytes) {
    rc = impl_->RotateLocked();
    if (rc != 0) return rc;
  }
  const std::size_t written =
      std::fwrite(impl_->core.buffer().data(), 1, len, impl_->file);
  if (written != len) return LastErrnoToUv();
  impl_->size += len;
  if (impl_->options.flush_each) std::fflush(impl_->file);
  return 0;
}

void FileSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->file != nullptr) std::fflush(impl_->file);
}

void FileSink::Close() noexcept {
  if (impl_ == nullptr) return;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->CloseFileLocked();
  impl_->closed = true;
}

// ---------------------------------------------------------------------------
// AsyncSink
// ---------------------------------------------------------------------------
struct AsyncSink::Impl {
  std::shared_ptr<Sink> inner;
  Options options;
  std::thread worker;
  mutable std::mutex mutex;
  std::condition_variable work_cv;
  std::condition_variable space_cv;
  std::condition_variable idle_cv;
  std::deque<StoredRecord> queue;
  std::uint64_t enqueued = 0;
  std::uint64_t dropped = 0;
  std::uint64_t written = 0;
  std::uint64_t failed = 0;
  bool closed = false;
  bool in_flight = false;

  Impl(std::shared_ptr<Sink> sink, Options o) : inner(std::move(sink)), options(o) {}

  void Run() noexcept {
    for (;;) {
      StoredRecord item;
      {
        std::unique_lock<std::mutex> lock(mutex);
        work_cv.wait(lock, [this] { return closed || !queue.empty(); });
        if (queue.empty() && closed) break;
        item = std::move(queue.front());
        queue.pop_front();
        in_flight = true;
        space_cv.notify_all();
      }
      std::vector<FieldValue> views;
      Record record = ViewStored(item, &views);
      const int rc = inner != nullptr ? inner->Write(record) : UV_EINVAL;
      {
        std::lock_guard<std::mutex> lock(mutex);
        in_flight = false;
        if (rc == 0) {
          ++written;
        } else {
          ++failed;
        }
        if (queue.empty()) idle_cv.notify_all();
      }
    }
  }
};

AsyncSink::AsyncSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AsyncSink::~AsyncSink() { Close(); }

Result<std::shared_ptr<AsyncSink>> AsyncSink::Create(std::shared_ptr<Sink> inner) {
  return Create(std::move(inner), Options{});
}

Result<std::shared_ptr<AsyncSink>> AsyncSink::Create(std::shared_ptr<Sink> inner,
                                                     Options options) {
  if (inner == nullptr || options.capacity == 0) return uvpp::Error(UV_EINVAL);
  auto impl = std::make_unique<Impl>(std::move(inner), options);
  auto* raw = impl.get();
  std::shared_ptr<AsyncSink> sink(new AsyncSink(std::move(impl)));
  raw->worker = std::thread([raw] { raw->Run(); });
  return sink;
}

int AsyncSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  StoredRecord stored = CopyRecord(record);
  std::unique_lock<std::mutex> lock(impl_->mutex);
  if (impl_->closed) return UV_ECANCELED;
  if (impl_->queue.size() >= impl_->options.capacity) {
    switch (impl_->options.overflow) {
      case Overflow::kDropNewest:
        ++impl_->dropped;
        return 0;
      case Overflow::kDropOldest:
        impl_->queue.pop_front();
        ++impl_->dropped;
        break;
      case Overflow::kBlock: {
        if (impl_->options.block_timeout_ms == 0) {
          impl_->space_cv.wait(lock, [this] {
            return impl_->closed || impl_->queue.size() < impl_->options.capacity;
          });
        } else {
          impl_->space_cv.wait_for(lock, std::chrono::milliseconds(impl_->options.block_timeout_ms),
                                   [this] {
                                     return impl_->closed ||
                                            impl_->queue.size() < impl_->options.capacity;
                                   });
        }
        if (impl_->closed) return UV_ECANCELED;
        if (impl_->queue.size() >= impl_->options.capacity) {
          ++impl_->dropped;
          return 0;
        }
        break;
      }
    }
  }
  impl_->queue.push_back(std::move(stored));
  ++impl_->enqueued;
  impl_->work_cv.notify_one();
  return 0;
}

void AsyncSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  std::unique_lock<std::mutex> lock(impl_->mutex);
  impl_->idle_cv.wait(lock, [this] { return impl_->queue.empty() && !impl_->in_flight; });
}

void AsyncSink::Close() noexcept {
  if (impl_ == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->closed = true;
  }
  impl_->work_cv.notify_all();
  impl_->space_cv.notify_all();
  if (impl_->worker.joinable()) impl_->worker.join();
}

AsyncSink::AsyncStats AsyncSink::stats() const noexcept {
  AsyncStats out;
  if (impl_ == nullptr) return out;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  out.enqueued = impl_->enqueued;
  out.dropped = impl_->dropped;
  out.written = impl_->written;
  out.failed = impl_->failed;
  out.queue_depth = impl_->queue.size();
  return out;
}

// ---------------------------------------------------------------------------
// MultiSink / CallbackSink
// ---------------------------------------------------------------------------
MultiSink::MultiSink(std::vector<std::shared_ptr<Sink>> sinks) : sinks_(std::move(sinks)) {}

void MultiSink::Add(std::shared_ptr<Sink> sink) {
  if (sink == nullptr) return;
  std::lock_guard<std::mutex> lock(mutex_);
  sinks_.push_back(std::move(sink));
}

std::size_t MultiSink::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sinks_.size();
}

int MultiSink::Write(const Record& record) noexcept {
  std::vector<std::shared_ptr<Sink>> sinks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sinks = sinks_;
  }
  int first_error = 0;
  for (const auto& sink : sinks) {
    if (sink == nullptr) continue;
    const int rc = sink->Write(record);
    if (rc != 0 && first_error == 0) first_error = rc;
  }
  return first_error;
}

void MultiSink::Flush() noexcept {
  std::vector<std::shared_ptr<Sink>> sinks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    sinks = sinks_;
  }
  for (const auto& sink : sinks) {
    if (auto* file = dynamic_cast<FileSink*>(sink.get())) file->Flush();
    else if (auto* console = dynamic_cast<ConsoleSink*>(sink.get())) console->Flush();
    else if (auto* async = dynamic_cast<AsyncSink*>(sink.get())) async->Flush();
    else if (auto* multi = dynamic_cast<MultiSink*>(sink.get())) multi->Flush();
  }
}

CallbackSink::CallbackSink(RecordCallback callback) : callback_(std::move(callback)) {}
CallbackSink::CallbackSink(StoredRecordCallback callback)
    : stored_callback_(std::move(callback)) {}

int CallbackSink::Write(const Record& record) noexcept {
  if (callback_) {
    callback_(record);
    return 0;
  }
  if (stored_callback_) {
    StoredRecord stored = CopyRecord(record);
    stored_callback_(stored);
    return 0;
  }
  return 0;
}

// ---------------------------------------------------------------------------
// 平台 Sink
// ---------------------------------------------------------------------------
Result<std::shared_ptr<AndroidLogSink>> AndroidLogSink::Create(std::string tag) {
  if (tag.empty()) return uvpp::Error(UV_EINVAL);
  return std::shared_ptr<AndroidLogSink>(new AndroidLogSink(std::move(tag)));
}

int AndroidLogSink::Write(const Record& record) noexcept {
#if defined(__ANDROID__)
  int prio = ANDROID_LOG_INFO;
  switch (record.level) {
    case Level::kTrace:
      prio = ANDROID_LOG_VERBOSE;
      break;
    case Level::kDebug:
      prio = ANDROID_LOG_DEBUG;
      break;
    case Level::kInfo:
      prio = ANDROID_LOG_INFO;
      break;
    case Level::kWarn:
      prio = ANDROID_LOG_WARN;
      break;
    case Level::kError:
      prio = ANDROID_LOG_ERROR;
      break;
    case Level::kFatal:
      prio = ANDROID_LOG_FATAL;
      break;
  }
  const std::string msg(record.message);
  __android_log_write(prio, tag_.c_str(), msg.c_str());
  return 0;
#else
  (void)record;
  return UV_ENOTSUP;
#endif
}

Result<std::shared_ptr<AppleLogSink>> AppleLogSink::Create(std::string subsystem) {
  if (subsystem.empty()) return uvpp::Error(UV_EINVAL);
  return std::shared_ptr<AppleLogSink>(new AppleLogSink(std::move(subsystem)));
}

int AppleLogSink::Write(const Record& record) noexcept {
#if defined(__APPLE__)
  os_log_type_t type = OS_LOG_TYPE_DEFAULT;
  switch (record.level) {
    case Level::kTrace:
    case Level::kDebug:
      type = OS_LOG_TYPE_DEBUG;
      break;
    case Level::kInfo:
      type = OS_LOG_TYPE_INFO;
      break;
    case Level::kWarn:
    case Level::kError:
      type = OS_LOG_TYPE_ERROR;
      break;
    case Level::kFatal:
      type = OS_LOG_TYPE_FAULT;
      break;
  }
  os_log_with_type(OS_LOG_DEFAULT, type, "[%{public}s] %{public}.*s", record.tag == nullptr ? "" : record.tag,
                   static_cast<int>(record.message.size()), record.message.data());
  return 0;
#else
  (void)record;
  return UV_ENOTSUP;
#endif
}

Result<std::shared_ptr<DebugOutputSink>> DebugOutputSink::Create() {
  return std::shared_ptr<DebugOutputSink>(new DebugOutputSink());
}

int DebugOutputSink::Write(const Record& record) noexcept {
#if defined(_WIN32)
  std::string line = "[";
  line += record.tag == nullptr ? "" : record.tag;
  line += "] ";
  line.append(record.message.data(), record.message.size());
  line += "\n";
  OutputDebugStringA(line.c_str());
  return 0;
#else
  (void)record;
  return UV_ENOTSUP;
#endif
}

Result<std::shared_ptr<SyslogSink>> SyslogSink::Create(std::string ident) {
#if defined(__unix__) || defined(__APPLE__)
  if (ident.empty()) return uvpp::Error(UV_EINVAL);
  return std::shared_ptr<SyslogSink>(new SyslogSink(std::move(ident)));
#else
  (void)ident;
  return uvpp::Error(UV_ENOTSUP);
#endif
}

int SyslogSink::Write(const Record& record) noexcept {
#if defined(__unix__) || defined(__APPLE__)
  int prio = LOG_INFO;
  switch (record.level) {
    case Level::kTrace:
    case Level::kDebug:
      prio = LOG_DEBUG;
      break;
    case Level::kInfo:
      prio = LOG_INFO;
      break;
    case Level::kWarn:
      prio = LOG_WARNING;
      break;
    case Level::kError:
      prio = LOG_ERR;
      break;
    case Level::kFatal:
      prio = LOG_CRIT;
      break;
  }
  openlog(ident_.c_str(), LOG_PID | LOG_NDELAY, LOG_USER);
  std::string msg(record.message);
  syslog(prio, "%s", msg.c_str());
  return 0;
#else
  (void)record;
  return UV_ENOTSUP;
#endif
}

// ---------------------------------------------------------------------------
// Logger::Configure / Logger::config 与内部 FormatterSink
// ---------------------------------------------------------------------------
namespace {

class StdioByteSink final : public ByteSink {
 public:
  explicit StdioByteSink(std::FILE* stream) : stream_(stream) {}
  int Write(std::string_view bytes) noexcept override {
    if (stream_ == nullptr) return UV_EINVAL;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t n = std::fwrite(bytes.data(), 1, bytes.size(), stream_);
    std::fflush(stream_);
    return n == bytes.size() ? 0 : LastErrnoToUv();
  }
  void Flush() noexcept override {
    if (stream_ == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    std::fflush(stream_);
  }

 private:
  std::FILE* stream_;
  std::mutex mutex_;
};

class FormatterSink final : public Sink {
 public:
  FormatterSink(FormatterPtr formatter, std::shared_ptr<ByteSink> destination, Level min_level,
                std::vector<std::string> tag_prefixes, std::size_t max_record_bytes)
      : formatter_(std::move(formatter)),
        destination_(std::move(destination)),
        min_level_(min_level),
        tag_prefixes_(std::move(tag_prefixes)),
        buffer_(std::max<std::size_t>(max_record_bytes, 256) + 1024) {}

  int Write(const Record& record) noexcept override {
    if (static_cast<int>(record.level) < static_cast<int>(min_level_)) return 0;
    if (!TagMatches(record.tag == nullptr ? std::string_view{} : std::string_view(record.tag),
                    tag_prefixes_)) {
      return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t written = 0;
    const int rc = formatter_->Format(record, std::span<char>(buffer_.data(), buffer_.size()),
                                      &written);
    if (rc != 0) return rc;
    if (written + 1 > buffer_.size()) return UV_EMSGSIZE;
    buffer_[written] = '\n';
    return destination_->Write(std::string_view(buffer_.data(), written + 1));
  }

 private:
  FormatterPtr formatter_;
  std::shared_ptr<ByteSink> destination_;
  Level min_level_;
  std::vector<std::string> tag_prefixes_;
  std::vector<char> buffer_;
  std::mutex mutex_;
};

}  // namespace

Result<void> Logger::Configure(const LoggerConfig& config) {
  FormatterPtr formatter = config.formatter;
  if (formatter == nullptr) {
    TextFormatterOptions opts;
    opts.pattern = config.pattern.empty() ? PatternForPreset(Preset::kDefault) : config.pattern;
    opts.timezone = config.timezone;
    opts.precision = config.precision;
    opts.redact_sensitive = config.redact_sensitive;
    opts.escape_newlines = config.escape_newlines;
    opts.max_output_bytes = config.max_record_bytes == 0 ? 4096 : config.max_record_bytes;
    auto created = TextFormatter::Create(std::move(opts));
    if (!created) return uvpp::Error(created.error());
    formatter = *created;
  }
  std::shared_ptr<ByteSink> destination = config.destination;
  if (destination == nullptr) destination = std::make_shared<StdioByteSink>(stdout);
  auto sink = std::make_shared<FormatterSink>(formatter, destination, config.min_level,
                                              config.tag_prefixes, config.max_record_bytes);
  auto snapshot = std::make_shared<LoggerConfig>(config);
  snapshot->formatter = formatter;
  snapshot->destination = destination;
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_ = snapshot;
  }
  SetLevel(config.min_level);
  SetSourceEnabled(config.source_enabled);
  SetSink(sink);
  return {};
}

LoggerConfig Logger::config() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  if (config_ != nullptr) return *config_;
  return LoggerConfig{};
}

// ---------------------------------------------------------------------------
// 极简默认 Logger 管线
// ---------------------------------------------------------------------------
namespace {

struct DefaultPipeline {
  std::mutex mutex;
  std::vector<std::shared_ptr<Sink>> children;
  std::shared_ptr<MultiSink> root;
  std::size_t console_index = static_cast<std::size_t>(-1);
  ConsoleSink::Options console_options;
  Level level = Level::kInfo;

  void ApplyLocked() {
    if (children.empty()) {
      root.reset();
      Default().SetSink(nullptr);
      return;
    }
    root = std::make_shared<MultiSink>(children);
    Default().SetSink(root);
  }
};

DefaultPipeline& Pipeline() {
  static DefaultPipeline* pipeline = new DefaultPipeline();
  return *pipeline;
}

}  // namespace

Result<void> Setup(Preset preset, Level level) {
  ConsoleSink::Options options;
  options.level = Level::kTrace;
  options.stream = ConsoleStream::kStdout;
  options.color = ColorMode::kAuto;
  options.json = IsJsonPreset(preset);
  options.otel_json = preset == Preset::kOtelJson;
  options.pattern = IsJsonPreset(preset) ? std::string() : std::string(PatternForPreset(preset));
  auto sink = ConsoleSink::Create(options);
  if (!sink) return uvpp::Error(sink.error());
  auto& pipeline = Pipeline();
  {
    std::lock_guard<std::mutex> lock(pipeline.mutex);
    pipeline.children.clear();
    pipeline.children.push_back(*sink);
    pipeline.console_index = 0;
    pipeline.console_options = options;
    pipeline.level = level;
    Default().SetLevel(level);
    Default().SetSourceEnabled(true);
    pipeline.ApplyLocked();
  }
  return {};
}

Result<void> SetPattern(std::string_view pattern) {
  if (pattern.empty()) return uvpp::Error(UV_EINVAL);
  {
    TextFormatterOptions probe;
    probe.pattern = std::string(pattern);
    auto compiled = TextFormatter::Create(std::move(probe));
    if (!compiled) return uvpp::Error(compiled.error());
  }
  auto& pipeline = Pipeline();
  std::lock_guard<std::mutex> lock(pipeline.mutex);
  if (pipeline.console_index >= pipeline.children.size()) {
    ConsoleSink::Options options;
    options.pattern = std::string(pattern);
    options.level = Level::kTrace;
    auto sink = ConsoleSink::Create(options);
    if (!sink) return uvpp::Error(sink.error());
    pipeline.console_options = options;
    pipeline.console_index = pipeline.children.size();
    pipeline.children.push_back(*sink);
  } else {
    pipeline.console_options.pattern = std::string(pattern);
    pipeline.console_options.json = false;
    pipeline.console_options.otel_json = false;
    auto sink = ConsoleSink::Create(pipeline.console_options);
    if (!sink) return uvpp::Error(sink.error());
    pipeline.children[pipeline.console_index] = *sink;
  }
  pipeline.ApplyLocked();
  return {};
}

Result<void> AddConsole(ConsoleSink::Options options) {
  if (options.pattern.empty() && !options.json && !options.otel_json) {
    options.pattern = PatternForPreset(Preset::kDefault);
  }
  auto sink = ConsoleSink::Create(options);
  if (!sink) return uvpp::Error(sink.error());
  auto& pipeline = Pipeline();
  std::lock_guard<std::mutex> lock(pipeline.mutex);
  if (pipeline.console_index >= pipeline.children.size()) {
    pipeline.console_index = pipeline.children.size();
    pipeline.console_options = options;
  }
  pipeline.children.push_back(*sink);
  pipeline.ApplyLocked();
  return {};
}

Result<void> AddFile(const std::string& path, FileSink::Options options) {
  options.path = path;
  if (options.pattern.empty() && !options.json && !options.otel_json) {
    options.pattern = PatternForPreset(Preset::kDefault);
  }
  auto sink = FileSink::Create(options);
  if (!sink) return uvpp::Error(sink.error());
  auto& pipeline = Pipeline();
  std::lock_guard<std::mutex> lock(pipeline.mutex);
  pipeline.children.push_back(*sink);
  pipeline.ApplyLocked();
  return {};
}

Result<void> AddCallback(RecordCallback callback) {
  if (!callback) return uvpp::Error(UV_EINVAL);
  auto sink = std::make_shared<CallbackSink>(std::move(callback));
  auto& pipeline = Pipeline();
  std::lock_guard<std::mutex> lock(pipeline.mutex);
  pipeline.children.push_back(sink);
  pipeline.ApplyLocked();
  return {};
}

void ResetDefault() {
  auto& pipeline = Pipeline();
  std::lock_guard<std::mutex> lock(pipeline.mutex);
  pipeline.children.clear();
  pipeline.root.reset();
  pipeline.console_index = static_cast<std::size_t>(-1);
  Default().SetSink(nullptr);
  Default().SetLevel(Level::kInfo);
  Default().SetSourceEnabled(true);
}

}  // namespace log
}  // namespace uvpp
