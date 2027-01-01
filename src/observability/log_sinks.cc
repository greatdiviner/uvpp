// uvpp - 内置日志目的地与极简配置入口实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_sinks.h>

#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_route.h>
#include "log_archive.h"
#include "log_fast_path.h"

#include <uv.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <map>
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
#include <TargetConditionals.h>
#include <os/log.h>
#endif
#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <syslog.h>
#endif
#if UVPP_HAS_FILTER_ZLIB
#include <zlib.h>
#endif

namespace uvpp {
namespace log {
namespace {
#if !defined(_WIN32) && UVPP_HAS_FILTER_ZLIB
void WarmGzipCompressionThread();
#endif

// 进程级共享异步压缩执行器：在进入 main 之前完成线程创建与 zlib 工作区预热，
// 避免每个 FileSink 创建时付出线程创建/首次缺页的延迟，也避免虚假唤醒延迟。
struct CompressionJob {
  void* owner = nullptr;
  void (*step)(void*) = nullptr;
  std::shared_ptr<void> keep_alive;
};
class CompressionExecutor {
 public:
  CompressionExecutor() {
#if defined(__linux__)
    owner_cpu_ = sched_getcpu();
#endif
#if defined(_WIN32)
    worker_ = std::thread([this] { Run(); });
    worker_.detach();
#else
    bool started = false;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
      // TLS 压缩缓冲约 768KB，栈需留足余量（glibc 把静态 TLS 放在线程栈区）。
      (void)pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
      if (pthread_create(&worker_, &attr,
                         +[](void* arg) -> void* {
                           static_cast<CompressionExecutor*>(arg)->Run();
                           return nullptr;
                         },
                         this) == 0) {
        pthread_detach(worker_);
        started = true;
      }
      pthread_attr_destroy(&attr);
    }
#endif
    std::unique_lock<std::mutex> lock(ready_mutex_);
#if defined(_WIN32)
    failed_ = false;
#else
    failed_ = !started;
#endif
    if (failed_) {
      ready_ = true;
    } else {
      ready_cv_.wait(lock, [this] { return ready_; });
    }
  }

  void Post(void* owner, void (*step)(void*),
            std::shared_ptr<void> keep_alive = nullptr) {
    if (failed_) {
      std::thread([owner, step, keep = std::move(keep_alive)] {
        step(owner);
      }).detach();
      return;
    }
    {
      std::lock_guard<std::mutex> lock(queue_mutex_);
      queue_.push_back(CompressionJob{owner, step, std::move(keep_alive)});
    }
    queue_cv_.notify_one();
  }

 private:
  void Run() {
#if defined(__linux__)
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
      int cpus[CPU_SETSIZE];
      int n = 0;
      for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (CPU_ISSET(i, &allowed) && n < CPU_SETSIZE) cpus[n++] = i;
      }
      if (n > 1) {
        int pick = 0;
        for (int i = 0; i < n; ++i) {
          if (cpus[i] != owner_cpu_) {
            pick = i;
            break;
          }
        }
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(cpus[pick], &one);
        (void)::pthread_setaffinity_np(pthread_self(), sizeof(one), &one);
      }
    }
#endif
#if !defined(_WIN32) && UVPP_HAS_FILTER_ZLIB
    WarmGzipCompressionThread();
#endif
    {
      std::lock_guard<std::mutex> lock(ready_mutex_);
      ready_ = true;
    }
    ready_cv_.notify_all();
    for (;;) {
      CompressionJob job;
      {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        queue_cv_.wait(lock, [this] { return !queue_.empty(); });
        job = queue_.front();
        queue_.pop_front();
      }
      if (job.owner != nullptr && job.step != nullptr) job.step(job.owner);
    }
  }

  std::mutex queue_mutex_;
  std::condition_variable queue_cv_;
  std::deque<CompressionJob> queue_;
  std::mutex ready_mutex_;
  std::condition_variable ready_cv_;
  bool ready_ = false;
  bool failed_ = false;
  int owner_cpu_ = -1;
#if defined(_WIN32)
  std::thread worker_;
#else
  pthread_t worker_{};
#endif
};

CompressionExecutor& GlobalCompressionExecutor() {
  static CompressionExecutor* executor = new CompressionExecutor();
  return *executor;
}
struct GlobalCompressionBoot {
  GlobalCompressionBoot() noexcept { (void)GlobalCompressionExecutor(); }
};
GlobalCompressionBoot g_global_compression_boot;

// 小段日志行内复制：避免运行期长度 memcpy 在部分平台/沙箱落到慢速 PLT 实现。
// 所有固定宽度访问均由编译器展开为未对齐标量/向量指令，不产生函数调用。
#if defined(__GNUC__) || defined(__clang__)
#define UVPP_LOG_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define UVPP_LOG_ALWAYS_INLINE inline
#endif
struct LogCopy8 {
  UVPP_LOG_ALWAYS_INLINE void operator()(char* d, const char* s) const noexcept {
    std::uint64_t v;
    std::memcpy(&v, s, 8);
    std::memcpy(d, &v, 8);
  }
};
struct LogCopy16 {
  UVPP_LOG_ALWAYS_INLINE void operator()(char* d, const char* s) const noexcept {
    LogCopy8{}(d, s);
    LogCopy8{}(d + 8, s + 8);
  }
};
struct LogCopy32 {
  UVPP_LOG_ALWAYS_INLINE void operator()(char* d, const char* s) const noexcept {
    LogCopy16{}(d, s);
    LogCopy16{}(d + 16, s + 16);
  }
};
UVPP_LOG_ALWAYS_INLINE void FastCopyLine(char* __restrict dst, const char* __restrict src,
                                         std::size_t n) noexcept {
  if (n >= 32) {
    if (n <= 32) { LogCopy16{}(dst, src); LogCopy16{}(dst + n - 16, src + n - 16); return; }
    if (n <= 64) { LogCopy32{}(dst, src); LogCopy32{}(dst + n - 32, src + n - 32); return; }
    std::size_t off = 0;
    for (; off + 64 <= n; off += 64) {
      LogCopy32{}(dst + off, src + off);
      LogCopy32{}(dst + off + 32, src + off + 32);
    }
    LogCopy32{}(dst + n - 64, src + n - 64);
    LogCopy32{}(dst + n - 32, src + n - 32);
    return;
  }
  if (n >= 16) { LogCopy16{}(dst, src); LogCopy16{}(dst + n - 16, src + n - 16); return; }
  if (n >= 8) { LogCopy8{}(dst, src); LogCopy8{}(dst + n - 8, src + n - 8); return; }
  if (n >= 4) {
    std::uint32_t v;
    std::memcpy(&v, src, 4); std::memcpy(dst, &v, 4);
    std::memcpy(&v, src + n - 4, 4); std::memcpy(dst + n - 4, &v, 4);
    return;
  }
  if (n >= 2) {
    std::uint16_t v;
    std::memcpy(&v, src, 2); std::memcpy(dst, &v, 2);
    std::memcpy(&v, src + n - 2, 2); std::memcpy(dst + n - 2, &v, 2);
    return;
  }
  if (n == 1) dst[0] = src[0];
}

// 文件写路径只保护内存缓冲追加（持锁时间极短），无竞争时自旋锁比 pthread mutex
// 少一次函数调用与类型检查；极端竞争/被抢占时让步让出 CPU，避免长时间空转。
using SpinMutex = detail::FastSpinMutex;

// 小长度拷贝内联展开，避免变长 memcpy 走 PLT 调用。
inline void CopyBytesInline(char* dst, const char* src, std::size_t n) noexcept {
  while (n >= 8) {
    std::uint64_t v;
    std::memcpy(&v, src, 8);
    std::memcpy(dst, &v, 8);
    dst += 8;
    src += 8;
    n -= 8;
  }
  if (n >= 4) {
    std::uint32_t v;
    std::memcpy(&v, src, 4);
    std::memcpy(dst, &v, 4);
    dst += 4;
    src += 4;
    n -= 4;
  }
  while (n > 0) {
    *dst++ = *src++;
    --n;
  }
}

UVPP_LOG_ALWAYS_INLINE bool TagMatches(std::string_view tag, const std::vector<std::string>& prefixes) noexcept {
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
                   bool json_lean, bool json_minimal, bool json_attributes_dedup,
                   TimeZone tz, TimestampPrecision precision, bool color,
                   bool redact, bool escape_newlines, bool include_empty,
                   std::size_t max_bytes) {
  if (json || otel_json) {
    JsonFormatterOptions o;
    o.timezone = tz;
    o.precision = precision;
    o.include_empty = include_empty;
    o.redact_sensitive = redact;
    o.otel_fields = otel_json;
    o.lean = json_lean;
    o.minimal = json_minimal;
    o.attributes_dedup = json_attributes_dedup;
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

// 简单的格式化 Sink 基类辅助：持有一个 Formatter 与输出缓冲。
class FormattedCore {
 public:
  FormattedCore(FormatterPtr formatter, Level level, std::vector<std::string> prefixes,
                std::size_t max_record_bytes)
      : formatter_(std::move(formatter)), level_(level), prefixes_(std::move(prefixes)),
        buffer_(std::max<std::size_t>(max_record_bytes, 256) + 1024),
        message_only_(formatter_ != nullptr && formatter_->IsMessageOnly()),
        message_limit_(max_record_bytes == 0 ? 4096 : max_record_bytes) {}

  bool Filtered(const Record& record) const noexcept {
    return static_cast<int>(record.level) < static_cast<int>(level_) ||
           !TagMatches(record.tag == nullptr ? std::string_view{} : std::string_view(record.tag),
                       prefixes_);
  }

  int FormatAtLocked(const Record& record, char* out, std::size_t cap,
                     std::size_t* len) noexcept {
    if (formatter_ == nullptr) return UV_EINVAL;
    std::size_t written = 0;
    const int rc = formatter_->Format(record, std::span<char>(out, cap), &written);
    if (rc != 0) return rc;
    if (written + 1 > cap) return UV_EMSGSIZE;
    out[written] = '\n';
    *len = written + 1;
    return 0;
  }

  int FormatLocked(const Record& record, std::size_t* len) noexcept {
    return FormatAtLocked(record, buffer_.data(), buffer_.size(), len);
  }

  std::vector<char>& buffer() noexcept { return buffer_; }
  std::size_t capacity() const noexcept { return buffer_.size(); }
  const FormatterPtr& formatter() const noexcept { return formatter_; }
  bool message_only() const noexcept { return message_only_; }
  std::size_t message_limit() const noexcept { return message_limit_; }

 private:
  FormatterPtr formatter_;
  Level level_;
  std::vector<std::string> prefixes_;
  std::vector<char> buffer_;
  bool message_only_ = false;
  std::size_t message_limit_ = 4096;
};

}  // namespace

// ---------------------------------------------------------------------------
// ConsoleSink
// ---------------------------------------------------------------------------
struct ConsoleSink::Impl {
  enum class Backend : std::uint8_t { kStdio = 0, kAndroid, kApple };
  static constexpr std::size_t kFastBufBytes = 16384;
  Options options;
  FormattedCore core;
  std::FILE* stream = nullptr;
  Backend backend = Backend::kStdio;
  std::mutex mutex;
  char fast_buf[kFastBufBytes];
  std::size_t fast_len = 0;

  Impl(Options o, FormattedCore c, std::FILE* s, Backend b)
      : options(std::move(o)), core(std::move(c)), stream(s), backend(b) {}

  void FlushFastLocked() noexcept {
    if (fast_len > 0 && stream != nullptr) {
      (void)std::fwrite(fast_buf, 1, fast_len, stream);
      (void)std::fflush(stream);
      fast_len = 0;
    }
  }
};

ConsoleSink::ConsoleSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
ConsoleSink::~ConsoleSink() {
  detail::UnregisterFastSink(this);
  if (impl_ != nullptr && impl_->backend == Impl::Backend::kStdio) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->FlushFastLocked();
  }
}

Result<std::shared_ptr<ConsoleSink>> ConsoleSink::Create() { return Create(Options{}); }

Result<std::shared_ptr<ConsoleSink>> ConsoleSink::Create(Options options) {
  bool native_android = false;
  bool native_apple = false;
#if defined(__ANDROID__)
  native_android = true;
#elif defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
  native_apple = true;
#endif
  Impl::Backend backend = Impl::Backend::kStdio;
  std::FILE* stream = options.stream_override;
  if (stream != nullptr) {
    backend = Impl::Backend::kStdio;
  } else if (options.target == ConsoleTarget::kStdio) {
    backend = Impl::Backend::kStdio;
  } else if (options.target == ConsoleTarget::kNative) {
    if (native_android) backend = Impl::Backend::kAndroid;
    else if (native_apple) backend = Impl::Backend::kApple;
    else return uvpp::Error(UV_ENOTSUP);
  } else {  // kAuto
    if (native_android) backend = Impl::Backend::kAndroid;
    else if (native_apple) backend = Impl::Backend::kApple;
  }
  if (backend == Impl::Backend::kStdio) {
    if (stream == nullptr) {
      stream = options.stream == ConsoleStream::kStderr ? stderr : stdout;
    }
  }
  bool color = false;
  if (backend == Impl::Backend::kStdio && !options.json && !options.otel_json) {
    if (options.color == ColorMode::kAlways) color = true;
    else if (options.color == ColorMode::kAuto) color = IsTty(stream);
  }
  FormatterPtr formatter;
  const int rc = BuildFormatter(&formatter, options.pattern, options.json, options.otel_json,
                                options.json_lean, options.json_minimal,
                                options.json_attributes_dedup, options.timezone,
                                options.precision, color,
                                options.redact_sensitive, options.escape_newlines,
                                options.include_empty, options.max_record_bytes);
  if (rc != 0) return uvpp::Error(rc);
  FormattedCore core(formatter, options.level, options.tag_prefixes, options.max_record_bytes);
  auto impl = std::make_unique<Impl>(std::move(options), std::move(core), stream, backend);
  std::shared_ptr<ConsoleSink> sink(new ConsoleSink(std::move(impl)));
  if (sink->impl_->backend == Impl::Backend::kStdio && sink->impl_->stream != nullptr &&
      sink->impl_->core.message_only()) {
    detail::RegisterFastSink(sink.get(), sink->impl_.get(), detail::FastKind::kConsole);
  }
  return sink;
}

bool ConsoleSink::Enabled(Level level, std::string_view tag) const noexcept {
  if (impl_ == nullptr) return false;
  if (static_cast<int>(level) < static_cast<int>(impl_->options.level)) return false;
  return TagMatches(tag, impl_->options.tag_prefixes);
}

int ConsoleSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  if (impl_->backend == Impl::Backend::kStdio && impl_->stream == nullptr) return UV_EINVAL;
  if (impl_->core.Filtered(record)) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->FlushFastLocked();
  std::size_t len = 0;
  const int rc = impl_->core.FormatLocked(record, &len);
  if (rc != 0) return rc;
  const char* data = impl_->core.buffer().data();
  if (impl_->backend == Impl::Backend::kStdio) {
    const std::size_t written = std::fwrite(data, 1, len, impl_->stream);
    std::fflush(impl_->stream);
    return written == len ? 0 : LastErrnoToUv();
  }
  const std::size_t line_len = len > 0 && data[len - 1] == '\n' ? len - 1 : len;
#if defined(__ANDROID__)
  if (impl_->backend == Impl::Backend::kAndroid) {
    int prio = ANDROID_LOG_INFO;
    switch (record.level) {
      case Level::kTrace: prio = ANDROID_LOG_VERBOSE; break;
      case Level::kDebug: prio = ANDROID_LOG_DEBUG; break;
      case Level::kInfo: prio = ANDROID_LOG_INFO; break;
      case Level::kWarn: prio = ANDROID_LOG_WARN; break;
      case Level::kError: prio = ANDROID_LOG_ERROR; break;
      case Level::kFatal: prio = ANDROID_LOG_FATAL; break;
    }
    const std::string line(data, line_len);
    (void)__android_log_print(prio, impl_->options.platform_tag.c_str(), "%s", line.c_str());
    return 0;
  }
#endif
#if defined(__APPLE__)
  if (impl_->backend == Impl::Backend::kApple) {
    os_log_type_t type = OS_LOG_TYPE_DEFAULT;
    switch (record.level) {
      case Level::kTrace:
      case Level::kDebug: type = OS_LOG_TYPE_DEBUG; break;
      case Level::kInfo: type = OS_LOG_TYPE_INFO; break;
      case Level::kWarn: type = OS_LOG_TYPE_DEFAULT; break;
      case Level::kError: type = OS_LOG_TYPE_ERROR; break;
      case Level::kFatal: type = OS_LOG_TYPE_FAULT; break;
    }
    os_log_with_type(OS_LOG_DEFAULT, type, "%{public}s: %{public}.*s",
                     impl_->options.platform_tag.c_str(), static_cast<int>(line_len), data);
    return 0;
  }
#endif
  return UV_ENOTSUP;
}

void ConsoleSink::Flush() noexcept {
  if (impl_ == nullptr || impl_->backend != Impl::Backend::kStdio || impl_->stream == nullptr) return;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->FlushFastLocked();
  std::fflush(impl_->stream);
}

const ConsoleSink::Options& ConsoleSink::options() const noexcept { return impl_->options; }

// ---------------------------------------------------------------------------
// FileSink：统一持久化文件 Sink（mmap 环形 WAL + 归档 writer，绝不丢日志）
// ---------------------------------------------------------------------------
namespace {
/// 文件最后修改时间（wall clock 纳秒）。跨进程判"这个文件是不是别人正在写"只能靠它：
/// 我们自己持有的文件不需要判，别人的活文件一定比我们 Create 的时刻新。
std::int64_t FileMtimeNs(const std::string& path) noexcept {
#if defined(_WIN32)
  std::error_code ec;
  const auto t = std::filesystem::last_write_time(path, ec);
  if (ec) return 0;
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             t.time_since_epoch()).count();
#else
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return 0;
  return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000ll +
         static_cast<std::int64_t>(st.st_mtim.tv_nsec);
#endif
}

// 平台无关的"真正写到设备"。两处平台差异都在这里收口，别处不要再直接调 fsync/msync：
// - POSIX：fsync(fd) / msync(MS_SYNC) 都是同步语义，调用返回即已过电。
// - Windows：FlushViewOfFile 只把脏页交给文件系统缓存，MS 文档明确要求再调
//   FlushFileBuffers 才能真正落到设备；此前只调前者，等于 `sync_flush` 在 Windows 上
//   不覆盖掉电（与 POSIX 的承诺不一致），这版补上。
void SyncFdToDisk(int fd) noexcept {
  if (fd < 0) return;
#if defined(_WIN32)
  const intptr_t os_handle = ::_get_osfhandle(fd);
  if (os_handle == -1) return;
  (void)::FlushFileBuffers(reinterpret_cast<HANDLE>(os_handle));
#else
  (void)::fsync(fd);
#endif
}

/// `fd` 可以为 -1：只做区域同步（Windows 上会退化成只 FlushViewOfFile）。
void SyncMapRegionToDisk(char* addr, std::size_t len, int fd) noexcept {
  if (addr == nullptr || len == 0) return;
#if defined(_WIN32)
  (void)::FlushViewOfFile(addr, static_cast<SIZE_T>(len));
  SyncFdToDisk(fd);
#else
  (void)::msync(addr, len, MS_SYNC);
#endif
}

bool RenameReplace(const std::string& from, const std::string& to) noexcept {
#if defined(_WIN32)
  std::remove(to.c_str());
#endif
  return std::rename(from.c_str(), to.c_str()) == 0;
}

constexpr std::uint32_t kFileRingMagic = 0x55565452u;  // "UVTR" text ring
constexpr std::uint32_t kFileRingVersion = 2;
constexpr std::uint64_t kFileRingHeaderBytes = 4096;
constexpr std::uint32_t kFileFrameMagic = 0x55544652u;  // "UVFR" text frame
constexpr std::uint64_t kFileRingMinBytes = 1024;

struct FileRingHeader {
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  std::uint64_t ring_size = 0;
  std::uint64_t write_pos = 0;
  std::uint64_t flushed_pos = 0;
  std::uint64_t reserved = 0;
};

struct FileFrameHeader {
  std::uint32_t magic = 0;
  std::uint32_t payload_len = 0;
  std::uint32_t checksum = 0;
  std::uint32_t reserved = 0;
};

std::uint32_t FileFnv32(const std::uint8_t* data, std::size_t size) noexcept {
  std::uint64_t h = 1469598103934665603ULL;
  constexpr std::uint64_t kPrime = 1099511628211ULL;
  while (size >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    h ^= word;
    h *= kPrime;
    data += 8;
    size -= 8;
  }
  while (size-- > 0) {
    h ^= *data++;
    h *= kPrime;
  }
  return static_cast<std::uint32_t>(h ^ (h >> 32));
}

struct FileRingMapping {
  void* address = nullptr;
  std::uint64_t size = 0;
#ifdef _WIN32
  HANDLE file = INVALID_HANDLE_VALUE;
  HANDLE mapping = nullptr;
#else
  int fd = -1;
#endif

  int Open(const std::string& path, std::uint64_t total_size, bool* created) {
    std::error_code ec;
    *created = !std::filesystem::exists(path, ec);
#ifdef _WIN32
    const std::wstring wide(path.begin(), path.end());
    file = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return UV_EIO;
    LARGE_INTEGER sz;
    sz.QuadPart = static_cast<LONGLONG>(total_size);
    if (!::SetFilePointerEx(file, sz, nullptr, FILE_BEGIN) || !::SetEndOfFile(file)) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
    mapping = ::CreateFileMappingW(file, nullptr, PAGE_READWRITE,
                                   static_cast<DWORD>(total_size >> 32),
                                   static_cast<DWORD>(total_size & 0xFFFFFFFFu), nullptr);
    if (mapping == nullptr) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
    address = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total_size));
    if (address == nullptr) {
      ::CloseHandle(mapping);
      ::CloseHandle(file);
      mapping = nullptr;
      file = INVALID_HANDLE_VALUE;
      return UV_EIO;
    }
#else
    fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) return UV_EIO;
    if (::ftruncate(fd, static_cast<off_t>(total_size)) != 0) {
      ::close(fd);
      fd = -1;
      return UV_EIO;
    }
    address = ::mmap(nullptr, static_cast<std::size_t>(total_size), PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
      address = nullptr;
      ::close(fd);
      fd = -1;
      return UV_EIO;
    }
#endif
    size = total_size;
    return 0;
  }

  int Sync() noexcept {
    if (address == nullptr) return UV_EIO;
#ifdef _WIN32
    if (!::FlushViewOfFile(address, static_cast<SIZE_T>(size))) return UV_EIO;
    // 只刷视图不保证到设备，必须再刷文件句柄（MS 文档要求两者配合）。
    if (file == INVALID_HANDLE_VALUE) return UV_EIO;
    return ::FlushFileBuffers(file) ? 0 : UV_EIO;
#else
    return ::msync(address, static_cast<std::size_t>(size), MS_SYNC) == 0 ? 0 : UV_EIO;
#endif
  }

  void Close() noexcept {
    if (address != nullptr) {
#ifdef _WIN32
      ::UnmapViewOfFile(address);
#else
      ::munmap(address, static_cast<std::size_t>(size));
#endif
      address = nullptr;
    }
#ifdef _WIN32
    if (mapping != nullptr) {
      ::CloseHandle(mapping);
      mapping = nullptr;
    }
    if (file != INVALID_HANDLE_VALUE) {
      ::CloseHandle(file);
      file = INVALID_HANDLE_VALUE;
    }
#else
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
#endif
    size = 0;
  }
};

std::string FileSinkMmapPath(const FileSink::Options& options, const std::string& process) {
  namespace fs = std::filesystem;
  const std::string module = options.module.empty() ? "default" : options.module;
  const fs::path dir = options.cache_dir.empty() ? fs::path(options.directory)
                                                 : fs::path(options.cache_dir);
  return (dir / ("." + module + "." + process + ".mmap")).string();
}
}  // namespace

namespace {
bool WriteArchiveFile(ArchiveFormat format, const std::string& src_path,
                      const std::string& target_path) noexcept;
bool ValidFlatSegment(std::string_view s) noexcept;
bool ParseFlatFileName(std::string_view name, const std::string& prefix, std::string* date,
                       std::uint64_t* seq, bool* is_archive) noexcept;

std::uint64_t LogicalFileSize(const std::string& path) noexcept {
#if !defined(_WIN32)
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return 0;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
    ::close(fd);
    return 0;
  }
  std::uint64_t size = static_cast<std::uint64_t>(st.st_size);
  char buf[65536];
  while (size > 0) {
    const std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(buf), size));
    const off_t pos = static_cast<off_t>(size - want);
    const ssize_t n = ::pread(fd, buf, want, pos);
    if (n <= 0) break;
    for (ssize_t i = n - 1; i >= 0; --i) {
      if (buf[i] == '\n') {
        const std::uint64_t end = size - want + static_cast<std::uint64_t>(i) + 1;
        ::close(fd);
        return end;
      }
    }
    size -= want;
  }
  ::close(fd);
  return 0;
#else
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return 0;
  std::uint64_t size = 0;
  _fseeki64(f, 0, SEEK_END);
  size = static_cast<std::uint64_t>(_ftelli64(f));
  char buf[65536];
  while (size > 0) {
    std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(buf), size));
    _fseeki64(f, static_cast<__int64>(size - want), SEEK_SET);
    std::size_t n = std::fread(buf, 1, want, f);
    if (n == 0) break;
    for (std::size_t i = n; i > 0; --i) {
      if (buf[i - 1] == '\n') {
        std::fclose(f);
        return size - want + i;
      }
    }
    size -= want;
  }
  std::fclose(f);
  return 0;
#endif
}

std::uint64_t CountFileLines(const std::string& path) noexcept {
#if !defined(_WIN32)
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return 0;
  char buf[65536];
  std::uint64_t lines = 0;
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n <= 0) break;
    for (ssize_t i = 0; i < n; ++i) lines += buf[i] == '\n' ? 1 : 0;
  }
  ::close(fd);
  return lines;
#else
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return 0;
  char buf[65536];
  std::uint64_t lines = 0;
  for (;;) {
    const std::size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n == 0) break;
    for (std::size_t i = 0; i < n; ++i) lines += buf[i] == '\n' ? 1 : 0;
  }
  std::fclose(f);
  return lines;
#endif
}

std::size_t LastNewlineEnd(const char* data, std::uint64_t used) noexcept {
  if (data == nullptr || used == 0) return 0;
  for (std::uint64_t i = used; i > 0; --i) {
    if (data[i - 1] == '\n') return static_cast<std::size_t>(i);
  }
  return 0;
}

bool TruncateFd(int fd, std::uint64_t size) noexcept {
#if defined(_WIN32)
  return _chsize_s(_get_osfhandle(fd), static_cast<__int64>(size)) == 0;
#else
  return ::ftruncate(fd, static_cast<off_t>(size)) == 0;
#endif
}
}  // namespace

struct FileSink::Impl : std::enable_shared_from_this<FileSink::Impl> {
  struct ClosedFile {
    std::string path;
    std::uint64_t size = 0;
    std::string date;
    std::uint64_t seq = 0;
    /// true = 启动扫描时就已经在目录里（不是本次实例关掉的）。跨进程场景下它可能是**另一个
    /// 活进程正在写的文件**，所以它可以记账但绝不能被压缩/删除，也不能被 resume 续写。
    bool adopted = false;
    std::int64_t mtime_ns = 0;  ///< 采纳时的 mtime；配合 create_ns 判断"活文件"
  };
  struct ArchiveFile {
    std::string path;
    std::string date;
    std::uint64_t seq = 0;
  };
  // 每线程独占分片：热路径只做普通 load/store + memcpy，没有跨线程原子 RMW。
  struct alignas(64) ThreadSlot : detail::FastFileSlot {
    std::string path;
    std::string date;
    std::uint64_t seq = 0;
    std::atomic<bool> prefault_stop{false};
    std::thread prefault_worker;
    int wal_fd = -1;
    std::string wal_path;
  };
  static constexpr std::uint32_t kSlotCount = 256;
  static constexpr std::size_t kWalBytes = 65536;
  static constexpr std::uint64_t kWalHeaderMagic = 0x5556505057414C31ULL;

  static std::size_t WalUsable(const ThreadSlot& s) noexcept {
    return s.wal_cap > detail::kFastWalHeaderBytes
               ? s.wal_cap - detail::kFastWalHeaderBytes : 0;
  }
  static detail::FastWalHeader* WalHeaderOf(ThreadSlot& s) noexcept {
    if (s.wal == nullptr || s.wal_cap < detail::kFastWalHeaderBytes) return nullptr;
    return reinterpret_cast<detail::FastWalHeader*>(
        s.wal + s.wal_cap - detail::kFastWalHeaderBytes);
  }
  static void ResetWalHeaderLocked(ThreadSlot& s, std::uint64_t base) noexcept {
    auto* h = WalHeaderOf(s);
    if (h == nullptr) return;
    h->magic = kWalHeaderMagic;
    detail::FastWalStoreValidEnd(h, 0);
    h->base = base;
  }
  static void PublishWalHeaderLocked(ThreadSlot& s) noexcept {
    auto* h = WalHeaderOf(s);
    if (h == nullptr) return;
    h->magic = kWalHeaderMagic;
    h->base = s.wal_base;
    detail::FastWalStoreValidEnd(h, s.wal_len);
  }
  std::uint64_t PublishedWalPosLocked(ThreadSlot& s) noexcept {
    const std::uint64_t slot_pos = s.pos.load(std::memory_order_relaxed);
    auto* h = WalHeaderOf(s);
    if (h != nullptr && h->magic == kWalHeaderMagic && h->base == s.wal_base) {
      const std::uint64_t rel =
          std::atomic_ref<std::uint64_t>(h->valid_end).load(std::memory_order_acquire);
      const std::uint64_t hpos = s.wal_base + rel;
      return hpos > slot_pos ? hpos : slot_pos;
    }
    return slot_pos;
  }
  void SyncFastCursorLocked(ThreadSlot& s) noexcept {
    if (s.wal == nullptr) return;
    const std::uint64_t pos = PublishedWalPosLocked(s);
    s.pos.store(pos, std::memory_order_relaxed);
    std::uint64_t rel = pos >= s.wal_base ? pos - s.wal_base : 0;
    const std::size_t usable = WalUsable(s);
    if (rel > usable) rel = usable;
    s.wal_len = static_cast<std::size_t>(rel);
  }
  void ResetWalWindowLocked(ThreadSlot& s, std::uint64_t new_base) noexcept {
    s.wal_base = new_base;
    s.wal_flushed = new_base;
    s.committed.store(new_base, std::memory_order_relaxed);
    s.wal_len = 0;
    // 不再 memset 整个窗口：WAL 头里已经发布 `(base, valid_end)`，恢复侧按它判断有效区间，
    // 窗口尾部的陈旧字节永远不会被当成日志读回。省掉每次窗口重置（含每次轮转）的 64 KiB 清零。
    ResetWalHeaderLocked(s, new_base);
  }

  Options options;
  bool direct_mmap = false;
  FormatterPtr formatter;
  bool message_only = false;
  detail::FastFileCtx fast_ctx;
  std::size_t format_cap = 0;
  std::size_t file_bytes = 0;
  std::string module;
  std::string process;
  std::string mmap_path;
  // 预先拼好的路径前缀：轮转在热路径上，每转一次都要拼 2 条路径（分片名 + WAL 名），
  // 原先每次都用 `std::filesystem::path` + `std::to_string`，光是构造/析构就要好几微秒。
  std::string dir_prefix;    ///< "<directory>/"
  std::string shard_prefix;  ///< "<module>.<process>."
  std::string wal_prefix;    ///< "<directory>/.uvpp-wal.<module>.<process>."

  std::int64_t create_ns = 0;
  unsigned long pid_ = 0;  ///< 进程 id，仅用于隐藏 WAL 文件名（不参与对外文件名）  ///< 本实例创建时刻（wall clock），用于区分"别人的活文件"
  std::atomic<bool> closed_atomic_{false};
  std::array<std::atomic<detail::FastFileSlot*>, kSlotCount> slots_{};
  ThreadSlot overflow_slot_{};
  std::uint64_t written_overflow_ = 0;
  std::atomic<std::uint64_t> overlong_{0};  // failed 的子集：行超长导致写不进去
  std::atomic<std::uint64_t> failed_overflow_{0};

  mutable std::mutex control_mutex;
  bool closed_flag_ = false;
  bool has_candidate_ = false;
  ClosedFile resume_candidate_;
  std::vector<ClosedFile> closed_files_;
  std::uint64_t closed_bytes_ = 0;
  std::vector<ArchiveFile> archives_;
  std::map<std::string, std::uint64_t> max_seq_by_date_;
  Stats stats_;

  struct CompressionTask {
    ClosedFile file;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> done{false};
  };
  std::condition_variable compress_cv;
  std::deque<std::shared_ptr<CompressionTask>> compress_queue;
  std::vector<std::shared_ptr<CompressionTask>> compress_inflight;
  bool compress_scheduled = false;
  // 后台执行器正在压缩（含临时文件尚未清理的窗口）。Flush/Close 必须等它收尾，
  // 否则返回后目录里会残留 `<归档名>.part.<pid>.<n>` 临时文件。
  bool compress_executor_busy = false;

  Impl() = default;
  ~Impl() {
    for (auto& sp : slots_) {
      ThreadSlot* sl = static_cast<ThreadSlot*>(sp.load(std::memory_order_acquire));
      if (sl == nullptr) continue;
      if (sl->prefault_worker.joinable()) sl->prefault_worker.join();
      delete sl;
    }
    if (overflow_slot_.prefault_worker.joinable()) overflow_slot_.prefault_worker.join();
  }

  ThreadSlot& SlotFor(std::uint32_t tid) noexcept {
    detail::FastFileSlot* p = slots_[tid].load(std::memory_order_acquire);
    if (__builtin_expect(p == nullptr, 0)) {
      ThreadSlot* np = new ThreadSlot();
      p = np;
      slots_[tid].store(p, std::memory_order_release);
    }
    return *static_cast<ThreadSlot*>(p);
  }

  static inline std::uint32_t ThreadIndex() noexcept {
    return detail::FastThreadIndex();
  }

  // 失败统一从这里记账。`overlong` 是 `failed` 的子集，单独拿出来是因为它是唯一一类
  // "写不进去但日志本身没坏"的失败：行比一个分片还长（或格式化缓冲装不下）。
  // 用户看到 failed 涨了却不知道为什么，绝大多数时候就是这一类。
  void NoteFailure(int rc = 0) noexcept {
    const std::uint32_t tid = ThreadIndex();
    if (rc == UV_EMSGSIZE || rc == UV_ENOBUFS) {
      overlong_.fetch_add(1, std::memory_order_relaxed);
    }
    if (tid < kSlotCount) {
      ThreadSlot& s = SlotFor(tid);
      s.failed.store(s.failed.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    } else {
      failed_overflow_.fetch_add(1, std::memory_order_relaxed);
    }
  }

  std::string date_cache;
  std::time_t date_cache_expiry = 0;
  const std::string& TodayLocked() noexcept {
    const std::time_t now = std::time(nullptr);
    if (date_cache.empty() || now >= date_cache_expiry) {
      std::tm tm{};
#if defined(_WIN32)
      localtime_s(&tm, &now);
#else
      localtime_r(&now, &tm);
#endif
      char buf[16] = {};
      if (std::strftime(buf, sizeof(buf), "%Y%m%d", &tm) != 0) date_cache = buf;
      else date_cache = "00000000";
      const std::time_t day_seconds =
          static_cast<std::time_t>(tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
      date_cache_expiry = now + (86400 - day_seconds) + 1;
    }
    return date_cache;
  }

  void SortClosedLocked() {
    std::sort(closed_files_.begin(), closed_files_.end(), [](const ClosedFile& a, const ClosedFile& b) {
      if (a.date != b.date) return a.date < b.date;
      return a.seq < b.seq;
    });
  }
  void SortArchivesLocked() {
    std::sort(archives_.begin(), archives_.end(), [](const ArchiveFile& a, const ArchiveFile& b) {
      if (a.date != b.date) return a.date < b.date;
      return a.seq < b.seq;
    });
  }
  void AddClosedLocked(ClosedFile f) {
    if (f.size == 0) return;
    closed_bytes_ += f.size;
    closed_files_.push_back(std::move(f));
  }
  void PurgeArchivesLocked() noexcept {
    while (options.max_archives > 0 && archives_.size() > options.max_archives) {
      const ArchiveFile& oldest = archives_.front();
      if (std::remove(oldest.path.c_str()) == 0) ++stats_.archives_removed;
      archives_.erase(archives_.begin());
    }
  }

  // 所有活跃分片的逻辑字节数（含尚未被任何线程认领的续写候选文件）。
  std::uint64_t ActiveShardBytesLocked() const noexcept {
    std::uint64_t total = has_candidate_ ? resume_candidate_.size : 0;
    for (std::uint32_t i = 0; i < kSlotCount; ++i) {
      const detail::FastFileSlot* p = slots_[i].load(std::memory_order_acquire);
      if (p != nullptr && p->has_file) total += p->pos.load(std::memory_order_relaxed);
    }
    if (overflow_slot_.has_file) total += overflow_slot_.pos.load(std::memory_order_relaxed);
    return total;
  }
  std::uint64_t ActiveShardCountLocked() const noexcept {
    std::uint64_t total = has_candidate_ ? 1 : 0;
    for (std::uint32_t i = 0; i < kSlotCount; ++i) {
      const detail::FastFileSlot* p = slots_[i].load(std::memory_order_acquire);
      if (p != nullptr && p->has_file) ++total;
    }
    if (overflow_slot_.has_file) ++total;
    return total;
  }

  static void AppendUint(std::string& out, std::uint64_t v) {
    char buf[24];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v);
    out.append(buf, res.ptr);
  }

  std::string WalPathFor(const ThreadSlot& s) const {
    std::string out;
    out.reserve(wal_prefix.size() + s.date.size() + 32);
    out += wal_prefix;
    out += s.date;
    out += '.';
    AppendUint(out, s.seq);
    out += '.';
    // 槽位地址只在**进程内**唯一；同 module×process 的另一个进程可能拿到同一个地址
    // （相同堆布局），所以必须再带上 pid 才是进程间唯一的。恢复侧按前缀匹配、只解析
    // `<date>.<seq>`，尾部多一个字段不影响。
    AppendUint(out, static_cast<std::uint64_t>(pid_));
    out += '.';
    AppendUint(out, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&s)));
    return out;
  }

  void DestroyWalLocked(ThreadSlot& s) noexcept {
    if (s.wal != nullptr) {
#if defined(_WIN32)
      UnmapViewOfFile(s.wal);
#else
      ::munmap(s.wal, s.wal_cap);
#endif
      s.wal = nullptr;
      s.wal_cap = 0;
      s.wal_len = 0;
    }
    s.wal_base = 0;
    s.wal_flushed = 0;
    if (s.wal_fd >= 0) {
      ::close(s.wal_fd);
      s.wal_fd = -1;
    }
    if (!s.wal_path.empty()) {
      std::remove(s.wal_path.c_str());
      s.wal_path.clear();
    }
  }

  int CreateWalLocked(ThreadSlot& s) noexcept {
    if (s.wal != nullptr && s.wal_fd >= 0) {
      if (s.wal_len == 0) {
        const std::string new_path = WalPathFor(s);
        if (s.wal_path == new_path ||
            ::rename(s.wal_path.c_str(), new_path.c_str()) == 0) {
          s.wal_path = new_path;
          return 0;
        }
      }
      DestroyWalLocked(s);
    } else {
      DestroyWalLocked(s);
    }
    const std::string path = WalPathFor(s);
    std::remove(path.c_str());
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return LastErrnoToUv();
    if (!TruncateFd(fd, kWalBytes)) { ::close(fd); std::remove(path.c_str()); return UV_EIO; }
    void* m = ::mmap(nullptr, kWalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { ::close(fd); std::remove(path.c_str()); return UV_EIO; }
    char* base = static_cast<char*>(m);
    // 预驻留 WAL 页，避免热路径首次写入触发高成本页错误。
    for (std::size_t off = 0; off < kWalBytes; off += 4096) base[off] = 0;
    s.wal = base;
    s.wal_cap = kWalBytes;
    s.wal_len = 0;
    s.wal_base = 0;
    s.wal_flushed = 0;
    s.committed.store(0, std::memory_order_relaxed);
    ResetWalHeaderLocked(s, 0);
    s.wal_fd = fd;
    s.wal_path = path;
    return 0;
  }

  int FlushWalLocked(ThreadSlot& s) noexcept {
    if (s.wal == nullptr) return 0;
    const std::uint64_t base = s.wal_base;
    const std::uint64_t pos_snap = PublishedWalPosLocked(s);
    std::uint64_t start_file = s.wal_flushed;
    if (start_file < base) start_file = base;
    if (pos_snap <= start_file) return 0;
    const std::size_t usable = WalUsable(s);
    std::uint64_t start_rel = start_file - base;
    std::uint64_t end_rel = pos_snap - base;
    if (end_rel > usable) end_rel = usable;
    if (start_rel >= end_rel) return 0;
    const int fd = s.fd.load(std::memory_order_relaxed);
    if (fd < 0) return UV_EBADF;
    const std::size_t len = static_cast<std::size_t>(end_rel - start_rel);
    std::size_t off = 0;
    while (off < len) {
      const ssize_t n = ::pwrite(fd, s.wal + start_rel + off, len - off,
                                 static_cast<off_t>(start_file + off));
      if (n <= 0) {
        if (errno == EINTR) continue;
        ++stats_.io_errors;
        return LastErrnoToUv();
      }
      off += static_cast<std::size_t>(n);
    }
    s.wal_flushed = start_file + len;
    s.committed.store(s.wal_flushed, std::memory_order_relaxed);
    s.wal_len = 0;
    return 0;
  }

  /// 建一个**新的**分片。跨进程安全：`max_seq_by_date_` 是进程内计数器，两个同
  /// module×process 的进程会同时算出同一个序号，因此这里用 `O_EXCL` 抢占而不是 `O_TRUNC`
  /// 覆盖——抢不到就顺延到下一个序号。这条规则保证"一个 .log 文件永远只属于一个写入者"，
  /// 也正是"同一个文件不会被两个进程各写一半"的全部依赖。
  int OpenNewShardLocked(ThreadSlot& s, const std::string& date) noexcept {
    std::uint64_t& next = max_seq_by_date_[date];
    std::string path;
    path.reserve(dir_prefix.size() + shard_prefix.size() + date.size() + 32);
    int fd = -1;
    for (int attempt = 0; attempt < 1024; ++attempt) {
      ++next;
      path.clear();
      path += dir_prefix;
      path += shard_prefix;
      path += date;
      path += '.';
      AppendUint(path, next);
      path += ".log";
#if defined(_WIN32)
      fd = ::_open(path.c_str(), _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY,
                   _S_IREAD | _S_IWRITE);
      const int eexist = (fd < 0 && errno == EEXIST);
#else
      fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      const int eexist = (fd < 0 && errno == EEXIST);
#endif
      if (fd >= 0) break;
      if (!eexist) { --next; return LastErrnoToUv(); }
    }
    if (fd < 0) { --next; return UV_EEXIST; }
    if (!direct_mmap) {
      s.fd.store(fd, std::memory_order_relaxed);
      s.pos.store(0, std::memory_order_relaxed);
      s.path = path;
      s.date = date;
      s.seq = next;
      s.has_file = true;
      s.map.store(nullptr, std::memory_order_release);
      if (CreateWalLocked(s) != 0) {
        ::close(fd);
        s.fd.store(-1, std::memory_order_relaxed);
        s.has_file = false;
        --next;
        return UV_EIO;
      }
      ResetWalWindowLocked(s, 0);
      stats_.current_path = path;
      return 0;
    }
#if defined(_WIN32)
    if (fd < 0) { --next; return UV_EIO; }
    if (!TruncateFd(fd, file_bytes)) { ::_close(fd); --next; return UV_EIO; }
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    HANDLE mapping = CreateFileMappingA(h, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(file_bytes), nullptr);
    void* m = mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, file_bytes) : nullptr;
    if (mapping) CloseHandle(mapping);
    if (m == nullptr) { ::_close(fd); --next; return UV_EIO; }
#else
    if (!TruncateFd(fd, file_bytes)) { ::close(fd); --next; return UV_EIO; }
    void* m = ::mmap(nullptr, file_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { ::close(fd); --next; return UV_EIO; }
#endif
    s.fd.store(fd, std::memory_order_relaxed);
    s.pos.store(0, std::memory_order_relaxed);
    s.path = path;
    s.date = date;
    s.seq = next;
    s.has_file = true;
    s.map.store(static_cast<char*>(m), std::memory_order_release);
    stats_.current_path = path;
    return 0;
  }

  int ResumeCandidateLocked(ThreadSlot& s) noexcept {
    ClosedFile f = std::move(resume_candidate_);
    has_candidate_ = false;
    if (!direct_mmap) {
      const int fd = ::open(f.path.c_str(), O_WRONLY | O_APPEND);
      if (fd < 0) return LastErrnoToUv();
      s.fd.store(fd, std::memory_order_relaxed);
      s.path = f.path;
      s.date = f.date;
      s.seq = f.seq;
      s.pos.store(f.size, std::memory_order_relaxed);
      s.has_file = true;
      s.map.store(nullptr, std::memory_order_release);
      if (CreateWalLocked(s) != 0) {
        ::close(fd);
        s.fd.store(-1, std::memory_order_relaxed);
        s.has_file = false;
        return UV_EIO;
      }
      ResetWalWindowLocked(s, s.pos.load(std::memory_order_relaxed));
      stats_.current_path = f.path;
      return 0;
    }
#if defined(_WIN32)
    const int fd = ::_open(f.path.c_str(), _O_RDWR | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0) return UV_EIO;
    if (!TruncateFd(fd, file_bytes)) { ::_close(fd); return UV_EIO; }
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    HANDLE mapping = CreateFileMappingA(h, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(file_bytes), nullptr);
    void* m = mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, file_bytes) : nullptr;
    if (mapping) CloseHandle(mapping);
    if (m == nullptr) { ::_close(fd); return UV_EIO; }
#else
    const int fd = ::open(f.path.c_str(), O_RDWR);
    if (fd < 0) return LastErrnoToUv();
    if (!TruncateFd(fd, file_bytes)) { ::close(fd); return UV_EIO; }
    void* m = ::mmap(nullptr, file_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { ::close(fd); return UV_EIO; }
#endif
    s.fd.store(fd, std::memory_order_relaxed);
    s.path = f.path;
    s.date = f.date;
    s.seq = f.seq;
    s.pos.store(f.size, std::memory_order_relaxed);
    s.has_file = true;
    s.map.store(static_cast<char*>(m), std::memory_order_release);
    stats_.current_path = f.path;
    return 0;
  }

  void StartPrefaultLocked(ThreadSlot& s) noexcept {
#if defined(__linux__)
    if (s.prefault_worker.joinable()) {
      s.prefault_stop.store(true, std::memory_order_release);
      s.prefault_worker.join();
    }
    if (!options.prefault) return;
    char* map = s.map.load(std::memory_order_relaxed);
    // 小文件（<=1 MiB）写满仅几十个页，线程创建/销毁本身比页错误更贵，直接内联写触发即可。
    if (map == nullptr || file_bytes <= (1u << 20)) return;
    const std::size_t limit = std::min<std::size_t>(file_bytes, 8u << 20);
    s.prefault_stop.store(false, std::memory_order_relaxed);
    s.prefault_worker = std::thread([&s, map, limit]() {
#if defined(MADV_POPULATE_WRITE)
      constexpr int kPopulateWrite = MADV_POPULATE_WRITE;
#else
      constexpr int kPopulateWrite = 23;
#endif
      const std::size_t kStep = 1u << 20;
      std::size_t done = 0;
      while (!s.prefault_stop.load(std::memory_order_acquire) && done < limit) {
        const std::uint64_t pos = s.pos.load(std::memory_order_relaxed);
        if (done > pos + (2u << 20)) {
          struct timespec ts {0, 20000};
          ::nanosleep(&ts, nullptr);
          continue;
        }
        const std::size_t chunk = std::min(kStep, limit - done);
        (void)::madvise(map + done, chunk, kPopulateWrite);
        done += chunk;
      }
    });
#else
    (void)s;
#endif
  }

  void StopPrefaultLocked(ThreadSlot& s) noexcept {
    s.prefault_stop.store(true, std::memory_order_release);
    if (s.prefault_worker.joinable()) s.prefault_worker.join();
  }

  void ScheduleCompressionLocked() {
    if (compress_scheduled || compress_queue.empty()) return;
    compress_scheduled = true;
    std::shared_ptr<Impl> keep = weak_from_this().lock();
    GlobalCompressionExecutor().Post(this, +[](void* p) {
      static_cast<Impl*>(p)->ProcessCompressionJobs();
    }, std::static_pointer_cast<void>(keep));
  }

  void ProcessCompressionJobs() noexcept {
    std::unique_lock<std::mutex> lock(control_mutex);
    for (;;) {
      std::shared_ptr<CompressionTask> task;
      {
        if (!compress_queue.empty()) {
          task = std::move(compress_queue.front());
          compress_queue.pop_front();
        }
      }
      if (!task) {
        compress_scheduled = false;
        compress_cv.notify_all();
        return;
      }
      compress_inflight.push_back(task);
      compress_executor_busy = true;
      lock.unlock();
      RunCompressionTask(task, false);
      lock.lock();
      compress_executor_busy = false;
      compress_cv.notify_all();
    }
  }

  // 压缩可被 Flush/Close 抢占：取消者在本线程直接完成该任务；原后台线程即使被宿主
  // 延迟唤醒，也只会丢弃自己的临时文件，不再阻塞 Flush 尾延迟。
  void RunCompressionTask(const std::shared_ptr<CompressionTask>& task, bool force) noexcept {
    if ((!force && task->cancelled.load(std::memory_order_acquire)) ||
        task->done.load(std::memory_order_acquire)) {
      FinishTaskUnderLock(task);
      return;
    }
    const ArchiveFormat format = options.archive_format;
    static std::atomic<std::uint64_t> seq{0};
    const std::string target =
        task->file.path + (format == ArchiveFormat::kGzip ? ".gz" : ".zip");
    const std::string tmp =
        target + ".part." + std::to_string(static_cast<unsigned long>(::getpid())) + "." +
        std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    const bool compressed = WriteArchiveFile(format, task->file.path, tmp);
    if (!compressed) {
      std::remove(tmp.c_str());
      std::unique_lock<std::mutex> lock(control_mutex);
      if (!task->done.exchange(true, std::memory_order_acq_rel)) {
        ++stats_.compress_failed;
        closed_files_.push_back(task->file);
        closed_bytes_ += task->file.size;
        SortClosedLocked();
      }
      EraseInflightLocked(task);
      compress_cv.notify_all();
      return;
    }
    std::unique_lock<std::mutex> lock(control_mutex);
    if (!force && task->cancelled.load(std::memory_order_acquire)) {
      lock.unlock();
      std::remove(tmp.c_str());
      FinishTaskUnderLock(task);
      return;
    }
    if (task->done.exchange(true, std::memory_order_acq_rel)) {
      lock.unlock();
      std::remove(tmp.c_str());
      FinishTaskUnderLock(task);
      return;
    }
    bool published = false;
#if defined(_WIN32)
    (void)std::remove(target.c_str());
    published = (::MoveFileExA(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != 0);
#else
    published = (::rename(tmp.c_str(), target.c_str()) == 0);
#endif
    if (published) {
      std::remove(task->file.path.c_str());
      archives_.push_back(ArchiveFile{target, task->file.date, task->file.seq});
      SortArchivesLocked();
      ++stats_.compressed;
      stats_.archive_bytes += task->file.size;
      PurgeArchivesLocked();
    } else {
      std::remove(tmp.c_str());
      ++stats_.compress_failed;
      closed_files_.push_back(task->file);
      closed_bytes_ += task->file.size;
      SortClosedLocked();
    }
    EraseInflightLocked(task);
    compress_cv.notify_all();
  }

  void FinishTaskUnderLock(const std::shared_ptr<CompressionTask>& task) noexcept {
    std::unique_lock<std::mutex> lock(control_mutex);
    EraseInflightLocked(task);
    compress_cv.notify_all();
  }

  void EraseInflightLocked(const std::shared_ptr<CompressionTask>& task) noexcept {
    auto it = std::find(compress_inflight.begin(), compress_inflight.end(), task);
    if (it != compress_inflight.end()) compress_inflight.erase(it);
  }

  // Flush/Close：取消并亲自完成排队与在途任务（POSIX 下源文件可按打开 fd 安全读取）；
  // 后台线程若仍被抢占，恢复后只清理自身临时文件，不影响 Flush 返回与对象生命周期。
  void DrainCompressionLocked(std::unique_lock<std::mutex>& lock) noexcept {
#if defined(_WIN32)
    // Windows 不允许在读取方仍持有源文件时删除源文件，沿用等待后台线程排空。
    if (compress_scheduled || !compress_queue.empty() || !compress_inflight.empty()) {
      compress_cv.wait(lock, [this] {
        return !compress_scheduled && compress_queue.empty() && compress_inflight.empty();
      });
    }
#else
    // 先等后台执行器把手上的压缩连临时文件一起收尾，再亲自完成剩余任务：
    // 保证 Flush/Close 返回时目录里不存在半成品归档文件。
    if (compress_executor_busy) {
      compress_cv.wait(lock, [this] { return !compress_executor_busy; });
    }
    std::vector<std::shared_ptr<CompressionTask>> tasks;
    while (!compress_queue.empty()) {
      tasks.push_back(std::move(compress_queue.front()));
      compress_queue.pop_front();
    }
    for (auto& t : compress_inflight) {
      t->cancelled.store(true, std::memory_order_release);
      tasks.push_back(t);
    }
    compress_scheduled = false;
    lock.unlock();
    for (auto& t : tasks) {
      RunCompressionTask(t, true);
    }
    lock.lock();
    compress_cv.notify_all();
#endif
  }

  void EnforceQuotaLocked(std::uint64_t active_bytes) noexcept {
    if (options.quota_bytes == 0) return;
    while (closed_bytes_ + active_bytes > options.quota_bytes && !closed_files_.empty()) {
      // 跨进程保护：启动时采纳的文件如果比本实例新，说明另一个活进程正在写它。压缩它会把
      // 归档做成半截、删除它会让对方写进已 unlink 的 inode（数据静默消失）。所以整个配额
      // 执行在这里停下——配额是**按实例**计的，不能靠杀别人的文件来满足。
      if (closed_files_.front().adopted && closed_files_.front().mtime_ns >= create_ns) break;
      ClosedFile old = std::move(closed_files_.front());
      closed_files_.erase(closed_files_.begin());
      closed_bytes_ -= old.size;
      if (options.compress_old) {
        if (options.async_compress && compress_queue.size() < 64) {
          auto task = std::make_shared<CompressionTask>();
          task->file = std::move(old);
          compress_queue.push_back(std::move(task));
          ScheduleCompressionLocked();
          continue;
        }
        const std::string target =
            old.path + (options.archive_format == ArchiveFormat::kGzip ? ".gz" : ".zip");
        if (WriteArchiveFile(options.archive_format, old.path, target)) {
          std::remove(old.path.c_str());
          archives_.push_back(ArchiveFile{target, old.date, old.seq});
          SortArchivesLocked();
          ++stats_.compressed;
          stats_.archive_bytes += old.size;
          PurgeArchivesLocked();
        } else {
          ++stats_.compress_failed;
          closed_files_.insert(closed_files_.begin(), std::move(old));
          closed_bytes_ += closed_files_.front().size;
          break;
        }
      } else {
        if (std::remove(old.path.c_str()) == 0) {
          ++stats_.deleted;
        } else {
          closed_files_.insert(closed_files_.begin(), std::move(old));
          closed_bytes_ += closed_files_.front().size;
          break;
        }
      }
    }
  }

  void ScanExistingLocked() noexcept {
    const std::string prefix = module + "." + process + ".";
    const std::string wal_prefix = ".uvpp-wal." + prefix;
    std::vector<std::string> names;
#if !defined(_WIN32)
    DIR* d = ::opendir(options.directory.c_str());
    if (d != nullptr) {
      while (::dirent* e = ::readdir(d)) {
        const char* n = e->d_name;
        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'))) continue;
        names.emplace_back(n);
      }
      ::closedir(d);
    }
#else
    {
      std::error_code wec;
      std::filesystem::directory_iterator wit(options.directory, wec);
      if (!wec) {
        for (; wit != std::filesystem::directory_iterator(); wit.increment(wec)) {
          if (wec) break;
          names.push_back(wit->path().filename().string());
        }
      }
    }
#endif
    auto path_for = [this](const std::string& name) {
      return options.directory + "/" + name;
    };
    auto is_regular = [](const std::string& path) {
#if !defined(_WIN32)
      struct stat st {};
      return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#else
      std::error_code ec;
      return std::filesystem::is_regular_file(path, ec) && !ec;
#endif
    };

    // 先回放崩溃遗留的隐藏 WAL 文件：把完整行追加进对应的平铺 .log，再统一扫描统计。
    for (const std::string& name : names) {
      if (name.rfind(wal_prefix, 0) != 0) continue;
      const std::string path = path_for(name);
      if (!is_regular(path)) continue;
      const std::string rest = name.substr(wal_prefix.size());
      const std::size_t d1 = rest.find('.');
      if (d1 == std::string::npos) continue;
      const std::size_t d2 = rest.find('.', d1 + 1);
      if (d2 == std::string::npos) continue;
      const std::string date = rest.substr(0, d1);
      const std::string seq_s = rest.substr(d1 + 1, d2 - d1 - 1);
      if (date.size() != 8 ||
          seq_s.empty() || seq_s.find_first_not_of("0123456789") != std::string::npos) {
        continue;
      }
      const int wfd = ::open(path.c_str(), O_RDONLY);
      if (wfd < 0) continue;
      struct stat wst {};
      if (::fstat(wfd, &wst) != 0 || wst.st_size <= 0) {
        ::close(wfd);
        continue;
      }
      std::string payload(static_cast<std::size_t>(wst.st_size), '\0');
      std::size_t got = 0;
      while (got < payload.size()) {
        const ssize_t r = ::read(wfd, payload.data() + got, payload.size() - got);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
        got += static_cast<std::size_t>(r);
      }
      ::close(wfd);
      payload.resize(got);
      std::uint64_t valid_end = 0;
      std::uint64_t wal_base = 0;
      bool has_hdr = false;
      const std::size_t data_bytes =
          got >= detail::kFastWalHeaderBytes ? got - detail::kFastWalHeaderBytes : got;
      if (got >= detail::kFastWalHeaderBytes) {
        detail::FastWalHeader h{};
        std::memcpy(&h, payload.data() + data_bytes, sizeof(h));
        if (h.magic == kWalHeaderMagic) {
          has_hdr = true;
          valid_end = h.valid_end;
          wal_base = h.base;
        }
      }
      std::size_t logical = 0;
      if (has_hdr) {
        // 头里发布的 `valid_end`（相对 `base`）就是权威有效区间：写入方先落字节、再发布游标，
        // 所以它永远 ≤ 真正写完的字节数；窗口尾部残留的旧内容不会被当成日志读回。
        // 仍过一次 `LastNewlineEnd`，把崩溃瞬间可能撕裂的半行截掉。
        std::size_t scan_limit = valid_end < data_bytes ? static_cast<std::size_t>(valid_end) : data_bytes;
        logical = LastNewlineEnd(payload.data(), scan_limit);
      } else {
        logical = LastNewlineEnd(payload.data(), payload.size());
      }
      if (logical == 0) continue;
      const std::string log_path =
          path_for(module + "." + process + "." + date + "." + seq_s + ".log");
      std::size_t skip = 0;
      if (has_hdr) {
        struct stat lst {};
        if (::stat(log_path.c_str(), &lst) == 0 && S_ISREG(lst.st_mode) &&
            static_cast<std::uint64_t>(lst.st_size) > wal_base) {
          const std::uint64_t rel =
              static_cast<std::uint64_t>(lst.st_size) - wal_base;
          skip = rel < logical ? static_cast<std::size_t>(rel) : logical;
        }
      }
      if (skip < logical) {
        const int lfd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (lfd >= 0) {
          std::size_t off = skip;
          while (off < logical) {
            const ssize_t w = ::write(lfd, payload.data() + off, logical - off);
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
            off += static_cast<std::size_t>(w);
          }
          ::close(lfd);
        }
      }
      std::remove(path.c_str());
    }

    std::uint64_t recovered_lines = 0;
    for (const std::string& name : names) {
      if (name.rfind(prefix, 0) != 0) continue;
      std::string date;
      std::uint64_t seq = 0;
      bool is_archive = false;
      if (!ParseFlatFileName(name, prefix, &date, &seq, &is_archive)) continue;
      const std::string path = path_for(name);
      if (!is_regular(path)) continue;
      auto& max_seq = max_seq_by_date_[date];
      if (seq > max_seq) max_seq = seq;
      if (is_archive) {
        archives_.push_back(ArchiveFile{path, date, seq});
      } else {
        std::uint64_t logical = LogicalFileSize(path);
        if (logical > 0) {
          recovered_lines += CountFileLines(path);
#if !defined(_WIN32)
          struct stat st {};
          if (::stat(path.c_str(), &st) == 0 &&
              static_cast<std::uint64_t>(st.st_size) > logical) {
            (void)::truncate(path.c_str(), static_cast<off_t>(logical));
          }
#else
          std::error_code ec;
          const std::uintmax_t sz = std::filesystem::file_size(path, ec);
          if (!ec && sz > logical) {
            std::FILE* tf = std::fopen(path.c_str(), "rb+");
            if (tf != nullptr) {
              _chsize_s(_fileno(tf), static_cast<__int64>(logical));
              std::fclose(tf);
            }
          }
#endif
          closed_files_.push_back(
              ClosedFile{path, logical, date, seq, /*adopted*/ true, FileMtimeNs(path)});
        }
      }
    }
    SortClosedLocked();
    SortArchivesLocked();
    stats_.recovered = recovered_lines;

    const std::string& today = TodayLocked();
    const std::uint64_t today_max = max_seq_by_date_.count(today) ? max_seq_by_date_[today] : 0;
    if (today_max > 0 && file_bytes > 0) {
      for (auto rit = closed_files_.rbegin(); rit != closed_files_.rend(); ++rit) {
        if (rit->date != today || rit->seq != today_max) continue;
        // 只有停在这里的文件、且比本实例更老，才允许续写：同 module×process 的另一个进程
        // 可能正在这个文件里写，续写会覆盖它已经写好的字节。别人活着就别碰。
        if (rit->size < file_bytes && (!rit->adopted || rit->mtime_ns < create_ns)) {
          resume_candidate_ = *rit;
          has_candidate_ = true;
          const std::size_t idx = static_cast<std::size_t>(
              std::distance(closed_files_.begin(), rit.base()) - 1);
          closed_files_.erase(closed_files_.begin() + static_cast<std::ptrdiff_t>(idx));
          closed_bytes_ = 0;
          for (const ClosedFile& f : closed_files_) closed_bytes_ += f.size;
        }
        break;
      }
    }
  }

  int InitShardLocked(ThreadSlot& s) noexcept {
    if (s.has_file) return 0;
    int rc = 0;
    if (has_candidate_) rc = ResumeCandidateLocked(s);
    else rc = OpenNewShardLocked(s, TodayLocked());
    if (rc == 0 && direct_mmap) StartPrefaultLocked(s);
    return rc;
  }

  void RotateShardLocked(ThreadSlot& s) noexcept {
    if (!direct_mmap) {
      (void)FlushWalLocked(s);
      const std::uint64_t used = s.pos.load(std::memory_order_relaxed);
      const int fd = s.fd.load(std::memory_order_relaxed);
      if (fd >= 0) ::close(fd);
      s.fd.store(-1, std::memory_order_relaxed);
      s.pos.store(0, std::memory_order_relaxed);
      s.map.store(nullptr, std::memory_order_release);
      if (used > 0) {
        AddClosedLocked(ClosedFile{s.path, used, s.date, s.seq});
        ++stats_.rotations;
      }
      s.has_file = false;
      if (OpenNewShardLocked(s, TodayLocked()) != 0) s.has_file = false;
      EnforceQuotaLocked(ActiveShardBytesLocked());
      return;
    }
    StopPrefaultLocked(s);
    char* map = s.map.load(std::memory_order_relaxed);
    const std::uint64_t used = s.pos.load(std::memory_order_relaxed);
    int fd = s.fd.load(std::memory_order_relaxed);
    if (map != nullptr) {
      const std::size_t logical = LastNewlineEnd(map, used);
#if defined(_WIN32)
      UnmapViewOfFile(map);
      if (fd >= 0) {
        TruncateFd(fd, logical);
        ::_close(fd);
      }
#else
      ::munmap(map, file_bytes);
      if (fd >= 0) {
        TruncateFd(fd, logical);
        ::close(fd);
      }
#endif
      s.map.store(nullptr, std::memory_order_release);
      s.fd.store(-1, std::memory_order_relaxed);
      s.pos.store(0, std::memory_order_relaxed);
      if (logical > 0) {
        AddClosedLocked(ClosedFile{s.path, logical, s.date, s.seq});
        ++stats_.rotations;
      }
    }
    s.has_file = false;
    if (OpenNewShardLocked(s, TodayLocked()) == 0) {
      StartPrefaultLocked(s);
    }
    const std::uint64_t active = ActiveShardBytesLocked();
    EnforceQuotaLocked(active);
  }

  int SlowAppend(ThreadSlot& s, char*& map_out, std::uint64_t& pos_out) noexcept {
    std::lock_guard<std::mutex> lock(control_mutex);
    if (closed_flag_) return UV_EBADF;
    if (!s.has_file) {
      const int rc = InitShardLocked(s);
      if (rc != 0) return rc;
    } else if (s.pos.load(std::memory_order_relaxed) >= file_bytes) {
      RotateShardLocked(s);
    }
    map_out = s.map.load(std::memory_order_acquire);
    pos_out = s.pos.load(std::memory_order_relaxed);
    if (map_out == nullptr) return UV_EIO;
    return 0;
  }

  int SlowRotateForSlot(std::uint32_t tid) noexcept {
    std::lock_guard<std::mutex> lock(control_mutex);
    if (closed_flag_) return UV_EBADF;
    ThreadSlot& s = SlotFor(tid);
    if (!direct_mmap) {
      std::lock_guard<SpinMutex> sl(s.io_lock);
      if (s.has_file) {
        RotateShardLocked(s);
      } else {
        const int rc = InitShardLocked(s);
        if (rc != 0) return rc;
      }
      return s.has_file ? 0 : UV_EIO;
    }
    if (s.has_file) RotateShardLocked(s);
    else {
      const int rc = InitShardLocked(s);
      if (rc != 0) return rc;
    }
    return 0;
  }

  static constexpr int kDirectFormatFallback = -0x7fff0001;

  // 格式化输出直接写入最终存储区（默认模式的 WAL mmap 或 direct_mmap 的最终 .log 映射），
  // 省去“先写线程栈/TLS 临时缓冲再 memcpy 进环”的一次完整数据拷贝。
  // 当剩余容量不足（接近轮转/环满边界）时返回 fallback，由旧路径负责 Flush/轮转后重试。
  int TryFormatDirect(const Record& record) noexcept {
    if (closed_atomic_.load(std::memory_order_acquire)) return UV_EBADF;
    if (format_cap == 0 || format_cap > file_bytes) return kDirectFormatFallback;
    const std::uint32_t tid = ThreadIndex();
    if (tid >= kSlotCount) return kDirectFormatFallback;
    ThreadSlot& slot = SlotFor(tid);
    if (!direct_mmap) {
      std::lock_guard<SpinMutex> sl(slot.io_lock);
      if (!slot.has_file || slot.wal == nullptr) return kDirectFormatFallback;
      SyncFastCursorLocked(slot);
      const std::uint64_t pos = slot.pos.load(std::memory_order_relaxed);
      if (pos + format_cap > file_bytes) return kDirectFormatFallback;
      if (slot.wal_len + format_cap > WalUsable(slot)) return kDirectFormatFallback;
      char* dst = slot.wal + slot.wal_len;
      std::size_t written = 0;
      const int fmt_rc = formatter->Format(
          record, std::span<char>(dst, format_cap), &written);
      if (fmt_rc != 0) return fmt_rc;
      if (written + 1 > format_cap) return UV_EMSGSIZE;
      dst[written] = '\n';
      slot.wal_len += written + 1;
      const std::uint64_t npos = pos + written + 1;
      slot.pos.store(npos, std::memory_order_release);
      PublishWalHeaderLocked(slot);
      slot.written.store(slot.written.load(std::memory_order_relaxed) + 1,
                         std::memory_order_relaxed);
      detail::FastFileHotInvalidate();
      return 0;
    }
    char* map = slot.map.load(std::memory_order_acquire);
    if (map == nullptr) return kDirectFormatFallback;
    const std::uint64_t pos = slot.pos.load(std::memory_order_relaxed);
    if (pos + format_cap > file_bytes) return kDirectFormatFallback;
    std::size_t written = 0;
    const int fmt_rc = formatter->Format(
        record, std::span<char>(map + pos, format_cap), &written);
    if (fmt_rc != 0) return fmt_rc;
    if (written + 1 > format_cap) return UV_EMSGSIZE;
    map[pos + written] = '\n';
    slot.pos.store(pos + written + 1, std::memory_order_relaxed);
    slot.written.store(slot.written.load(std::memory_order_relaxed) + 1,
                       std::memory_order_relaxed);
    if (options.flush_each &&
        (options.sync_flush || options.compress_old ||
         (options.quota_bytes != 0 && options.quota_bytes <= (1u << 20)))) {
      std::unique_lock<std::mutex> lock(control_mutex);
      FlushLocked(lock);
    }
    return 0;
  }

  UVPP_LOG_ALWAYS_INLINE int AppendLineWal(const char* data, std::size_t len, bool add_newline,
                    std::uint32_t tid) noexcept {
    const std::size_t total = len + (add_newline ? 1 : 0);
    if (tid >= kSlotCount) {
      std::lock_guard<std::mutex> lock(control_mutex);
      if (closed_flag_) return UV_EBADF;
      ThreadSlot& s = overflow_slot_;
      std::lock_guard<SpinMutex> sl(s.io_lock);
      if (!s.has_file) {
        const int rc = InitShardLocked(s);
        if (rc != 0) return rc;
      }
      SyncFastCursorLocked(s);
      const std::uint64_t pos = s.pos.load(std::memory_order_relaxed);
      if (pos + total > file_bytes) {
        RotateShardLocked(s);
        if (!s.has_file) return UV_EIO;
      }
      ThreadSlot& slot = s;
      const std::uint64_t cur = slot.pos.load(std::memory_order_relaxed);
      const std::size_t usable = WalUsable(slot);
      if (total > usable || slot.wal == nullptr) {
        int rc = FlushWalLocked(slot);
        if (rc != 0) return rc;
        rc = WriteFdAtLocked(slot, cur, data, len, add_newline);
        if (rc != 0) return rc;
        slot.pos.store(cur + total, std::memory_order_relaxed);
        ResetWalWindowLocked(slot, cur + total);
      } else {
        if (slot.wal_len + total > usable) {
          int rc = FlushWalLocked(slot);
          if (rc != 0) return rc;
          ResetWalWindowLocked(slot, cur);
        }
        FastCopyLine(slot.wal + slot.wal_len, data, len);
        if (add_newline) slot.wal[slot.wal_len + len] = '\n';
        slot.wal_len += total;
        slot.pos.store(cur + total, std::memory_order_relaxed);
        PublishWalHeaderLocked(slot);
      }
      ++written_overflow_;
      return 0;
    }
    ThreadSlot& slot = SlotFor(tid);
    for (;;) {
      {
        std::lock_guard<SpinMutex> sl(slot.io_lock);
        if (slot.has_file && slot.wal != nullptr) {
          SyncFastCursorLocked(slot);
          const std::uint64_t pos = slot.pos.load(std::memory_order_relaxed);
          if (pos + total <= file_bytes) {
            const std::size_t usable = WalUsable(slot);
            if (slot.wal_len + total <= usable) {
              FastCopyLine(slot.wal + slot.wal_len, data, len);
              if (add_newline) slot.wal[slot.wal_len + len] = '\n';
              slot.wal_len += total;
              slot.pos.store(pos + total, std::memory_order_relaxed);
              PublishWalHeaderLocked(slot);
            } else if (total <= usable) {
              int rc = FlushWalLocked(slot);
              if (rc != 0) {
                slot.failed.store(slot.failed.load(std::memory_order_relaxed) + 1,
                                  std::memory_order_relaxed);
                return rc;
              }
              ResetWalWindowLocked(slot, pos);
              FastCopyLine(slot.wal + slot.wal_len, data, len);
              if (add_newline) slot.wal[slot.wal_len + len] = '\n';
              slot.wal_len += total;
              slot.pos.store(pos + total, std::memory_order_relaxed);
              PublishWalHeaderLocked(slot);
            } else {
              int rc = FlushWalLocked(slot);
              if (rc != 0) {
                slot.failed.store(slot.failed.load(std::memory_order_relaxed) + 1,
                                  std::memory_order_relaxed);
                return rc;
              }
              rc = WriteFdAtLocked(slot, pos, data, len, add_newline);
              if (rc != 0) {
                slot.failed.store(slot.failed.load(std::memory_order_relaxed) + 1,
                                  std::memory_order_relaxed);
                return rc;
              }
              slot.pos.store(pos + total, std::memory_order_relaxed);
              ResetWalWindowLocked(slot, pos + total);
            }
            slot.written.store(slot.written.load(std::memory_order_relaxed) + 1,
                               std::memory_order_relaxed);
            detail::FastFileHotInvalidate();
            return 0;
          }
        }
      }
      const int rc = SlowRotateForSlot(tid);
      if (rc != 0) return rc;
    }
  }

  int WriteFdAtLocked(ThreadSlot& s, std::uint64_t off, const char* data, std::size_t len,
                      bool add_newline) noexcept {
    const int fd = s.fd.load(std::memory_order_relaxed);
    if (fd < 0) return UV_EBADF;
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::pwrite(fd, data + done, len - done, static_cast<off_t>(off + done));
      if (n <= 0) { if (errno == EINTR) continue; ++stats_.io_errors; return LastErrnoToUv(); }
      done += static_cast<std::size_t>(n);
    }
    if (add_newline) {
      const char nl = '\n';
      for (;;) {
        const ssize_t n = ::pwrite(fd, &nl, 1, static_cast<off_t>(off + len));
        if (n == 1) break;
        if (n < 0 && errno == EINTR) continue;
        ++stats_.io_errors;
        return n < 0 ? LastErrnoToUv() : UV_EIO;
      }
    }
    return 0;
  }

  UVPP_LOG_ALWAYS_INLINE int AppendLine(const char* data, std::size_t len, bool add_newline) noexcept {
    detail::FastFileHotInvalidate();
    const std::size_t total = len + (add_newline ? 1 : 0);
    if (total == 0) return 0;
    if (closed_atomic_.load(std::memory_order_acquire)) return UV_EBADF;
    if (total > file_bytes) return UV_EMSGSIZE;
    const std::uint32_t tid = ThreadIndex();
    if (!direct_mmap) return AppendLineWal(data, len, add_newline, tid);
    if (tid >= kSlotCount) {
      std::lock_guard<std::mutex> lock(control_mutex);
      if (closed_flag_) return UV_EBADF;
      ThreadSlot& s = overflow_slot_;
      if (!s.has_file) {
        const int rc = InitShardLocked(s);
        if (rc != 0) return rc;
      }
      char* map = s.map.load(std::memory_order_relaxed);
      std::uint64_t pos = s.pos.load(std::memory_order_relaxed);
      if (pos + total > file_bytes) {
        RotateShardLocked(s);
        map = s.map.load(std::memory_order_relaxed);
        pos = s.pos.load(std::memory_order_relaxed);
      }
      FastCopyLine(map + pos, data, len);
      if (add_newline) map[pos + len] = '\n';
      s.pos.store(pos + total, std::memory_order_relaxed);
      ++written_overflow_;
      if (options.flush_each) {
        std::unique_lock<std::mutex> lk(control_mutex);
        FlushLocked(lk);
      }
      return 0;
    }
    ThreadSlot& slot = SlotFor(tid);
    for (;;) {
      char* map = slot.map.load(std::memory_order_acquire);
      if (map != nullptr) {
        const std::uint64_t pos = slot.pos.load(std::memory_order_relaxed);
        if (pos + total <= file_bytes) {
          FastCopyLine(map + pos, data, len);
          if (add_newline) map[pos + len] = '\n';
          slot.pos.store(pos + total, std::memory_order_relaxed);
          slot.written.store(slot.written.load(std::memory_order_relaxed) + 1,
                             std::memory_order_relaxed);
          if (options.flush_each &&
              (options.sync_flush || options.compress_old ||
               (options.quota_bytes != 0 && options.quota_bytes <= (1u << 20)))) {
            std::unique_lock<std::mutex> lock(control_mutex);
            FlushLocked(lock);
          }
          return 0;
        }
      }
      const int rc = SlowRotateForSlot(tid);
      if (rc != 0) return rc;
    }
  }

  void FlushLocked(std::unique_lock<std::mutex>& lock) noexcept {
    if (closed_flag_) return;
    ++stats_.flushes;
    if (!direct_mmap) {
      auto flush_slot = [this](ThreadSlot& s) {
        std::lock_guard<SpinMutex> sl(s.io_lock);
        (void)FlushWalLocked(s);
        if (options.sync_flush) SyncFdToDisk(s.fd.load(std::memory_order_relaxed));
      };
      for (std::uint32_t i = 0; i < kSlotCount; ++i) {
        ThreadSlot* p = static_cast<ThreadSlot*>(slots_[i].load(std::memory_order_acquire));
        if (p != nullptr) flush_slot(*p);
      }
      flush_slot(overflow_slot_);
    }
    const std::uint64_t active = ActiveShardBytesLocked();
    EnforceQuotaLocked(active);
    DrainCompressionLocked(lock);
    if (direct_mmap && options.sync_flush) {
      for (std::uint32_t i = 0; i < kSlotCount; ++i) {
        ThreadSlot* sp = static_cast<ThreadSlot*>(slots_[i].load(std::memory_order_acquire));
        if (sp == nullptr) continue;
        ThreadSlot& s = *sp;
        char* map = s.map.load(std::memory_order_relaxed);
        const std::uint64_t used = s.pos.load(std::memory_order_relaxed);
        if (map == nullptr || used == 0) continue;
        SyncMapRegionToDisk(map, static_cast<std::size_t>(used),
                            s.fd.load(std::memory_order_relaxed));
      }
    }
  }
};

FileSink::FileSink(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
FileSink::~FileSink() {
  detail::UnregisterFastSink(this);
  Close();
}

Result<std::shared_ptr<FileSink>> FileSink::Create(Options options) {
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  if (options.module.empty()) options.module = "default";
  if (options.process.empty()) options.process = std::string(ProcessName());
  if (options.ring_bytes < kFileRingMinBytes) return uvpp::Error(UV_EINVAL);
  if (options.max_record_bytes == 0) options.max_record_bytes = 4096;

  FormatterPtr formatter;
  const int fmt_rc = BuildFormatter(&formatter, options.pattern, options.json, options.otel_json,
                                    options.json_lean, options.json_minimal,
                                    options.json_attributes_dedup, options.timezone,
                                    options.precision, false,
                                    options.redact_sensitive, options.escape_newlines,
                                    options.include_empty, options.max_record_bytes);
  if (fmt_rc != 0) return uvpp::Error(fmt_rc);

  auto impl = std::make_shared<Impl>();
  impl->options = options;
  impl->direct_mmap = options.flush_each || options.sync_flush || options.zero_copy;
#if defined(_WIN32)
  impl->pid_ = static_cast<unsigned long>(::GetCurrentProcessId());
#else
  impl->pid_ = static_cast<unsigned long>(::getpid());
#endif
  impl->create_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
  impl->formatter = formatter;
  impl->message_only = formatter != nullptr && formatter->IsMessageOnly();
  impl->format_cap = std::max<std::size_t>(options.max_record_bytes, 256) + 1024;
  impl->file_bytes = static_cast<std::size_t>(options.file_bytes > 0 ? options.file_bytes : (1u << 20));
  impl->module = options.module;
  impl->process = options.process;
  impl->dir_prefix = options.directory;
  if (impl->dir_prefix.empty() || impl->dir_prefix.back() != '/') impl->dir_prefix += '/';
  impl->shard_prefix = impl->module + "." + impl->process + ".";
  impl->wal_prefix = impl->dir_prefix + ".uvpp-wal." + impl->module + "." + impl->process + ".";
  if (!ValidFlatSegment(impl->module) || !ValidFlatSegment(impl->process)) {
    return uvpp::Error(UV_EINVAL);
  }

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(impl->options.directory, ec);
  if (ec) return uvpp::Error(UV_EIO);
  if (!impl->options.cache_dir.empty() &&
      impl->options.cache_dir != impl->options.directory) {
    fs::create_directories(impl->options.cache_dir, ec);
    if (ec) return uvpp::Error(UV_EIO);
  }
  impl->mmap_path =
      FileSinkMmapPath(impl->options, impl->options.process);

  {
    std::unique_lock<std::mutex> lock(impl->control_mutex);
    impl->ScanExistingLocked();
    const std::uint64_t active = impl->ActiveShardBytesLocked();
    impl->EnforceQuotaLocked(active);
    if (!impl->compress_queue.empty()) impl->ScheduleCompressionLocked();
  }
  // 崩溃恢复标记文件：保留稳定隐藏路径，供路由/诊断识别 mmap 目的地。
#if defined(_WIN32)
  const int marker = ::_open(impl->mmap_path.c_str(), _O_RDWR | _O_CREAT | _O_BINARY,
                             _S_IREAD | _S_IWRITE);
  if (marker >= 0) ::_close(marker);
#else
  const int marker = ::open(impl->mmap_path.c_str(), O_RDWR | O_CREAT, 0644);
  if (marker >= 0) ::close(marker);
#endif
  {
    Impl* raw = impl.get();
    raw->fast_ctx.impl = raw;
    raw->fast_ctx.slots = &raw->slots_[0];
    raw->fast_ctx.file_bytes = raw->file_bytes;
    raw->fast_ctx.max_message = raw->options.max_record_bytes;
    raw->fast_ctx.format_cap = raw->format_cap;
    raw->fast_ctx.min_level = static_cast<int>(raw->options.level);
    raw->fast_ctx.tags_empty = raw->options.tag_prefixes.empty();
    raw->fast_ctx.message_only = raw->message_only;
    raw->fast_ctx.direct_mmap = raw->direct_mmap;
    raw->fast_ctx.inline_direct = raw->direct_mmap && !raw->options.flush_each;
    raw->fast_ctx.formatter = static_cast<void*>(formatter.get());
    raw->fast_ctx.format_record =
        [](void* fmt, const Record& rec, char* out, std::size_t cap,
           std::size_t* written) noexcept -> int {
      return static_cast<Formatter*>(fmt)->Format(rec, std::span<char>(out, cap), written);
    };
    if (formatter->HasDefaultFastFormat()) {
      raw->fast_ctx.inline_text = true;
      raw->fast_ctx.utc = raw->options.timezone == TimeZone::kUtc;
      raw->fast_ctx.format_default_fast =
          [](void* fmt, Level level, std::uint64_t timestamp_ns, std::string_view tag,
             std::string_view message, char* out, std::size_t cap,
             std::size_t* written) noexcept -> int {
        return static_cast<Formatter*>(fmt)->FormatDefaultFast(
            level, timestamp_ns, tag, message, std::span<char>(out, cap), written);
      };
    }
    static std::atomic<std::uint64_t> cookie_seq{0};
    raw->fast_ctx.cookie = cookie_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  std::shared_ptr<FileSink> sink(new FileSink(std::move(impl)));
  detail::RegisterFastSink(sink.get(), &sink->impl_->fast_ctx, detail::FastKind::kFile);
  return sink;
}

bool FileSink::Enabled(Level level, std::string_view tag) const noexcept {
  if (impl_ == nullptr) return false;
  if (static_cast<int>(level) < static_cast<int>(impl_->options.level)) return false;
  return TagMatches(tag, impl_->options.tag_prefixes);
}

int FileSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  detail::FastFileHotInvalidate();
  Impl& impl = *impl_;
  if (static_cast<int>(record.level) < static_cast<int>(impl.options.level)) return 0;
  const std::string_view tag = record.tag == nullptr ? std::string_view() : std::string_view(record.tag);
  if (!TagMatches(tag, impl.options.tag_prefixes)) return 0;
  if (impl.message_only && record.message.size() <= impl.options.max_record_bytes &&
      record.message.size() + 1 <= impl.format_cap) {
    const int rc = impl.AppendLine(record.message.data(), record.message.size(), true);
    if (rc != 0) impl.NoteFailure(rc);
    return rc;
  }
  const int direct_rc = impl.TryFormatDirect(record);
  if (direct_rc != Impl::kDirectFormatFallback) {
    if (direct_rc != 0) impl.NoteFailure(direct_rc);
    return direct_rc;
  }
  UVPP_LOG_TLS thread_local std::vector<char> format_buf;
  if (format_buf.size() < impl.format_cap) format_buf.resize(impl.format_cap);
  std::size_t written = 0;
  const int fmt_rc = impl.formatter->Format(
      record, std::span<char>(format_buf.data(), format_buf.size()), &written);
  if (fmt_rc != 0) {
    impl.NoteFailure(fmt_rc);
    return fmt_rc;
  }
  if (written + 1 > format_buf.size()) {
    impl.NoteFailure(UV_EMSGSIZE);
    return UV_EMSGSIZE;
  }
  const int rc = impl.AppendLine(format_buf.data(), written, true);
  if (rc != 0) impl.NoteFailure(rc);
  return rc;
}

int FileSink::WriteBatch(std::span<const Record> records) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  for (const Record& record : records) {
    const int rc = Write(record);
    if (rc != 0) return rc;
  }
  return 0;
}

void FileSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  std::unique_lock<std::mutex> lock(impl_->control_mutex);
  impl_->FlushLocked(lock);
}

void FileSink::Close() noexcept {
  if (impl_ == nullptr) return;
  detail::FastFileHotInvalidate();
  Impl& impl = *impl_;
  {
    std::unique_lock<std::mutex> lock(impl.control_mutex);
    if (impl.closed_flag_) return;
    impl.closed_flag_ = true;
    impl.closed_atomic_.store(true, std::memory_order_seq_cst);
    auto finalize_slot = [&impl](Impl::ThreadSlot& s) {
      if (!impl.direct_mmap) {
        std::lock_guard<SpinMutex> sl(s.io_lock);
        if (!s.has_file && s.wal == nullptr) return;
        (void)impl.FlushWalLocked(s);
        const std::uint64_t used = s.pos.load(std::memory_order_relaxed);
        const int fd = s.fd.load(std::memory_order_relaxed);
        if (fd >= 0) {
          if (impl.options.sync_flush) SyncFdToDisk(fd);
          ::close(fd);
        }
        impl.DestroyWalLocked(s);
        s.fd.store(-1, std::memory_order_relaxed);
        s.pos.store(0, std::memory_order_relaxed);
        s.map.store(nullptr, std::memory_order_release);
        if (used > 0) {
          impl.AddClosedLocked(Impl::ClosedFile{s.path, used, s.date, s.seq});
        }
        s.has_file = false;
        return;
      }
      impl.StopPrefaultLocked(s);
      char* map = s.map.load(std::memory_order_relaxed);
      if (map == nullptr) return;
      const std::uint64_t used = s.pos.load(std::memory_order_relaxed);
      const int fd = s.fd.load(std::memory_order_relaxed);
      const std::size_t logical = LastNewlineEnd(map, used);
#if defined(_WIN32)
      UnmapViewOfFile(map);
      if (fd >= 0) { TruncateFd(fd, logical); ::_close(fd); }
#else
      ::munmap(map, impl.file_bytes);
      if (fd >= 0) { TruncateFd(fd, logical); ::close(fd); }
#endif
      s.map.store(nullptr, std::memory_order_release);
      s.fd.store(-1, std::memory_order_relaxed);
      s.pos.store(0, std::memory_order_relaxed);
      if (logical > 0) {
        impl.AddClosedLocked(Impl::ClosedFile{s.path, logical, s.date, s.seq});
      }
      s.has_file = false;
    };
    for (std::uint32_t i = 0; i < Impl::kSlotCount; ++i) {
      Impl::ThreadSlot* p = static_cast<Impl::ThreadSlot*>(impl.slots_[i].load(std::memory_order_acquire));
      if (p != nullptr) finalize_slot(*p);
    }
    finalize_slot(impl.overflow_slot_);
    impl.DrainCompressionLocked(lock);
  }
}

FileSink::Stats FileSink::stats() const noexcept {
  Stats out;
  if (impl_ == nullptr) return out;
  const Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.control_mutex);
  std::uint64_t written = 0;
  std::uint64_t failed = 0;
  for (const auto& sp : impl.slots_) {
    const detail::FastFileSlot* p = sp.load(std::memory_order_acquire);
    if (p == nullptr) continue;
    written += p->written.load(std::memory_order_relaxed);
    failed += p->failed.load(std::memory_order_relaxed);
  }
  written += impl.written_overflow_;
  out.written = written;
  out.enqueued = written;
  out.flushed = written;
  out.recovered = impl.stats_.recovered;
  failed += impl.failed_overflow_.load(std::memory_order_relaxed);
  out.failed = failed + impl.stats_.failed;
  out.io_errors = impl.stats_.io_errors;
  out.dropped = 0;
  out.overlong_records = impl.overlong_.load(std::memory_order_relaxed);
  // 背压水位：受理了但还没进最终 .log 的字节。mapped 模式下写入即可见，恒为 0。
  if (!impl.direct_mmap) {
    std::uint64_t pending = 0;
    for (std::uint32_t i = 0; i < Impl::kSlotCount; ++i) {
      detail::FastFileSlot* p = impl.slots_[i].load(std::memory_order_acquire);
      if (p == nullptr || !p->has_file) continue;
      const std::uint64_t pos = p->pos.load(std::memory_order_relaxed);
      const std::uint64_t committed = p->committed.load(std::memory_order_relaxed);
      if (pos > committed) pending += pos - committed;
    }
    if (impl.overflow_slot_.has_file) {
      const std::uint64_t pos = impl.overflow_slot_.pos.load(std::memory_order_relaxed);
      const std::uint64_t committed = impl.overflow_slot_.committed.load(std::memory_order_relaxed);
      if (pos > committed) pending += pos - committed;
    }
    out.pending_bytes = pending;
  }
  out.rotations = impl.stats_.rotations;
  out.compressed = impl.stats_.compressed;
  out.deleted = impl.stats_.deleted;
  out.archives_removed = impl.stats_.archives_removed;
  out.compress_failed = impl.stats_.compress_failed;
  out.pending_compressions = static_cast<std::uint64_t>(
      impl.compress_queue.size() + impl.compress_inflight.size());
  const std::uint64_t active_shards_bytes = impl.ActiveShardBytesLocked();
  out.active_bytes = impl.closed_bytes_ + active_shards_bytes;
  out.active_files = static_cast<std::uint64_t>(impl.closed_files_.size()) +
                     impl.ActiveShardCountLocked();
  out.archived_files = static_cast<std::uint64_t>(impl.archives_.size());
  out.quota_bytes = impl.options.quota_bytes;
  out.archive_bytes = impl.stats_.archive_bytes;
  out.flushes = impl.stats_.flushes;
  out.current_path = impl.stats_.current_path;
  return out;
}

std::string FileSink::mmap_path() const {
  return impl_ == nullptr ? std::string() : impl_->mmap_path;
}

// ---------------------------------------------------------------------------
// FlatFileSink：平铺目录配额文件（<module>.<process>.<yyyymmdd>.<seq>.log + 归档）
// ---------------------------------------------------------------------------
namespace {


void Put16(std::vector<unsigned char>* out, std::uint16_t v) {
  out->push_back(static_cast<unsigned char>(v & 0xffu));
  out->push_back(static_cast<unsigned char>((v >> 8) & 0xffu));
}

void Put32(std::vector<unsigned char>* out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<unsigned char>((v >> (8 * i)) & 0xffu));
}

std::uint32_t Crc32Update(std::uint32_t crc, const unsigned char* data, std::size_t len) noexcept {
#if UVPP_HAS_FILTER_ZLIB
  return static_cast<std::uint32_t>(::crc32(crc, data, static_cast<uInt>(len)));
#else
  std::uint32_t c = ~crc;
  for (std::size_t i = 0; i < len; ++i) {
    c ^= data[i];
    for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
  }
  return ~c;
#endif
}

void DosDateTime(std::uint16_t* dos_time, std::uint16_t* dos_date) noexcept {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#if defined(_WIN32)
  localtime_s(&tm, &now);
#else
  localtime_r(&now, &tm);
#endif
  *dos_time = static_cast<std::uint16_t>((tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
  *dos_date = static_cast<std::uint16_t>(((tm.tm_year > 80 ? tm.tm_year - 80 : 0) << 9) |
                                         ((tm.tm_mon + 1) << 5) | tm.tm_mday);
}

bool WriteZipArchive(const std::string& src_path, const std::string& zip_path) noexcept {
  namespace fs = std::filesystem;
  std::error_code ec;
  const std::uintmax_t src_size = fs::file_size(src_path, ec);
  if (ec || src_size > 0xFFFFFFFFull) return false;

  std::FILE* in = std::fopen(src_path.c_str(), "rb");
  if (in == nullptr) return false;
  const std::string tmp_path = zip_path + ".tmp";
  std::FILE* out = std::fopen(tmp_path.c_str(), "wb");
  if (out == nullptr) {
    std::fclose(in);
    return false;
  }

  const std::string entry_name = fs::path(src_path).filename().string();
  std::uint16_t dos_time = 0;
  std::uint16_t dos_date = 0;
  DosDateTime(&dos_time, &dos_date);
  const bool use_deflate =
#if UVPP_HAS_FILTER_ZLIB
      true;
#else
      false;
#endif
  const std::uint16_t method = use_deflate ? 8 : 0;

  // Local file header（CRC 与压缩后大小先占位，流式写完后回填）。
  std::vector<unsigned char> hdr;
  Put32(&hdr, 0x04034b50u);
  Put16(&hdr, 20);  // version needed
  Put16(&hdr, 0);   // flags
  Put16(&hdr, method);
  Put16(&hdr, dos_time);
  Put16(&hdr, dos_date);
  Put32(&hdr, 0);  // crc32 placeholder
  Put32(&hdr, 0);  // compressed size placeholder
  Put32(&hdr, 0);  // uncompressed size placeholder
  Put16(&hdr, static_cast<std::uint16_t>(entry_name.size()));
  Put16(&hdr, 0);  // extra len
  bool ok = std::fwrite(hdr.data(), 1, hdr.size(), out) == hdr.size() &&
            std::fwrite(entry_name.data(), 1, entry_name.size(), out) == entry_name.size();

  std::uint32_t crc = 0;
  std::uint64_t uncompressed = 0;
  std::uint64_t compressed = 0;
  const std::uint64_t local_offset = 0;

  if (ok && use_deflate) {
#if UVPP_HAS_FILTER_ZLIB
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) !=
        Z_OK) {
      ok = false;
    } else {
      unsigned char inbuf[65536];
      unsigned char outbuf[65536];
      for (;;) {
        const std::size_t n = std::fread(inbuf, 1, sizeof(inbuf), in);
        if (n == 0) break;
        crc = Crc32Update(crc, inbuf, n);
        uncompressed += n;
        zs.next_in = inbuf;
        zs.avail_in = static_cast<uInt>(n);
        do {
          zs.next_out = outbuf;
          zs.avail_out = sizeof(outbuf);
          const int rc = deflate(&zs, Z_NO_FLUSH);
          if (rc == Z_STREAM_ERROR) {
            ok = false;
            break;
          }
          const std::size_t have = sizeof(outbuf) - zs.avail_out;
          if (have > 0 && std::fwrite(outbuf, 1, have, out) != have) {
            ok = false;
            break;
          }
          compressed += have;
        } while (zs.avail_in > 0 && ok);
        if (!ok) break;
      }
      if (std::ferror(in)) ok = false;
      if (ok) {
        for (;;) {
          zs.next_out = outbuf;
          zs.avail_out = sizeof(outbuf);
          const int rc = deflate(&zs, Z_FINISH);
          if (rc == Z_STREAM_ERROR) {
            ok = false;
            break;
          }
          const std::size_t have = sizeof(outbuf) - zs.avail_out;
          if (have > 0 && std::fwrite(outbuf, 1, have, out) != have) {
            ok = false;
            break;
          }
          compressed += have;
          if (rc == Z_STREAM_END) break;
        }
      }
      deflateEnd(&zs);
    }
#endif
  } else if (ok) {
    unsigned char buf[65536];
    for (;;) {
      const std::size_t n = std::fread(buf, 1, sizeof(buf), in);
      if (n == 0) break;
      crc = Crc32Update(crc, buf, n);
      uncompressed += n;
      if (std::fwrite(buf, 1, n, out) != n) {
        ok = false;
        break;
      }
      compressed += n;
    }
    if (std::ferror(in)) ok = false;
  }

  std::uint64_t cd_offset = 0;
  if (ok) {
    // 回填 local header 的 crc/大小。
#if defined(_WIN32)
    ok = _fseeki64(out, 14, SEEK_SET) == 0;
#else
    ok = ::fseeko(out, 14, SEEK_SET) == 0;
#endif
    std::vector<unsigned char> patch;
    Put32(&patch, crc);
    Put32(&patch, static_cast<std::uint32_t>(compressed));
    Put32(&patch, static_cast<std::uint32_t>(uncompressed));
    ok = ok && std::fwrite(patch.data(), 1, patch.size(), out) == patch.size();
  }
  if (ok) {
    // 跳到末尾写 central directory。
#if defined(_WIN32)
    ok = _fseeki64(out, 0, SEEK_END) == 0;
#else
    ok = ::fseeko(out, 0, SEEK_END) == 0;
#endif
    if (ok) {
      long pos = std::ftell(out);
      cd_offset = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
    }
  }
  if (ok) {
    std::vector<unsigned char> cd;
    Put32(&cd, 0x02014b50u);
    Put16(&cd, 20);  // version made by
    Put16(&cd, 20);  // version needed
    Put16(&cd, 0);   // flags
    Put16(&cd, method);
    Put16(&cd, dos_time);
    Put16(&cd, dos_date);
    Put32(&cd, crc);
    Put32(&cd, static_cast<std::uint32_t>(compressed));
    Put32(&cd, static_cast<std::uint32_t>(uncompressed));
    Put16(&cd, static_cast<std::uint16_t>(entry_name.size()));
    Put16(&cd, 0);  // extra len
    Put16(&cd, 0);  // comment len
    Put16(&cd, 0);  // disk start
    Put16(&cd, 0);  // internal attrs
    Put32(&cd, 0);  // external attrs
    Put32(&cd, static_cast<std::uint32_t>(local_offset));
    ok = std::fwrite(cd.data(), 1, cd.size(), out) == cd.size() &&
         std::fwrite(entry_name.data(), 1, entry_name.size(), out) == entry_name.size();
    const std::uint32_t cd_size = static_cast<std::uint32_t>(cd.size() + entry_name.size());
    std::vector<unsigned char> eocd;
    Put32(&eocd, 0x06054b50u);
    Put16(&eocd, 0);  // disk
    Put16(&eocd, 0);  // cd start disk
    Put16(&eocd, 1);  // entries on disk
    Put16(&eocd, 1);  // entries total
    Put32(&eocd, cd_size);
    Put32(&eocd, static_cast<std::uint32_t>(cd_offset));
    Put16(&eocd, 0);  // comment len
    ok = ok && std::fwrite(eocd.data(), 1, eocd.size(), out) == eocd.size();
  }

  std::fclose(in);
  if (std::fclose(out) != 0) ok = false;
  if (!ok) {
    std::remove(tmp_path.c_str());
    return false;
  }
  if (!RenameReplace(tmp_path, zip_path)) {
    std::remove(tmp_path.c_str());
    return false;
  }
  return true;
}

#if !defined(_WIN32) && UVPP_HAS_FILTER_ZLIB
constexpr std::size_t kGzipWholeCap = 1u << 20;
struct GzipThreadState {
  z_stream zs{};
  bool initialized = false;
  unsigned char inbuf[262144];
  unsigned char outbuf[524288];
  ~GzipThreadState() {
    if (initialized) deflateEnd(&zs);
  }
};
GzipThreadState& GzipTls() {
  thread_local GzipThreadState tls;
  return tls;
}
void WarmGzipCompressionThread() {
  GzipThreadState& tls = GzipTls();
  if (!tls.initialized) {
    if (deflateInit2(&tls.zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 1, Z_DEFAULT_STRATEGY) != Z_OK) {
      return;
    }
    tls.initialized = true;
  } else if (deflateReset(&tls.zs) != Z_OK) {
    return;
  }
  std::memset(tls.inbuf, 0, sizeof(tls.inbuf));
  std::memset(tls.outbuf, 0, sizeof(tls.outbuf));
  tls.zs.next_in = tls.inbuf;
  tls.zs.avail_in = sizeof(tls.inbuf);
  tls.zs.next_out = tls.outbuf;
  tls.zs.avail_out = sizeof(tls.outbuf);
  (void)deflate(&tls.zs, Z_FINISH);
  (void)deflateReset(&tls.zs);
}
bool WriteGzipArchive(const std::string& src_path, const std::string& gzip_path) noexcept {
  const int in = ::open(src_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (in < 0) return false;
  // 直接写最终归档路径，原 .log 仅在归档成功关闭后才删除；即使中途崩溃，
  // 源日志仍完整保留，不会丢行，同时省去临时文件创建与 rename 的目录锁开销。
  const int out = ::open(gzip_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (out < 0) {
    ::close(in);
    return false;
  }
  GzipThreadState& tls = GzipTls();
  bool ok = true;
  if (!tls.initialized) {
    if (deflateInit2(&tls.zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 1, Z_DEFAULT_STRATEGY) != Z_OK) {
      ok = false;
    } else {
      tls.initialized = true;
    }
  } else if (deflateReset(&tls.zs) != Z_OK) {
    ok = false;
  }
  auto write_all = [out](const unsigned char* p, std::size_t n) noexcept {
    while (n > 0) {
      const ssize_t w = ::write(out, p, n);
      if (w > 0) {
        p += w;
        n -= static_cast<std::size_t>(w);
      } else if (w < 0 && errno == EINTR) {
        continue;
      } else {
        return false;
      }
    }
    return true;
  };
  if (ok) {
    std::size_t out_used = 0;
    auto flush_out = [&]() noexcept {
      if (out_used == 0) return true;
      const bool w = write_all(tls.outbuf, out_used);
      out_used = 0;
      return w;
    };
    for (;;) {
      ssize_t n = ::read(in, tls.inbuf, sizeof(tls.inbuf));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        if (n < 0) ok = false;
        break;
      }
      tls.zs.next_in = tls.inbuf;
      tls.zs.avail_in = static_cast<uInt>(n);
      while (tls.zs.avail_in > 0 && ok) {
        tls.zs.next_out = tls.outbuf + out_used;
        tls.zs.avail_out = static_cast<uInt>(sizeof(tls.outbuf) - out_used);
        const int rc = deflate(&tls.zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_ERROR) {
          ok = false;
          break;
        }
        out_used = sizeof(tls.outbuf) - tls.zs.avail_out;
        if (tls.zs.avail_out == 0) {
          if (!flush_out()) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) break;
    }
    if (ok) {
      for (;;) {
        tls.zs.next_out = tls.outbuf + out_used;
        tls.zs.avail_out = static_cast<uInt>(sizeof(tls.outbuf) - out_used);
        const int rc = deflate(&tls.zs, Z_FINISH);
        if (rc == Z_STREAM_ERROR) {
          ok = false;
          break;
        }
        out_used = sizeof(tls.outbuf) - tls.zs.avail_out;
        if (rc == Z_STREAM_END) break;
        if (tls.zs.avail_out == 0) {
          if (!flush_out()) {
            ok = false;
            break;
          }
        }
      }
    }
    if (ok && !flush_out()) ok = false;
  }
  ::close(in);
  if (::close(out) != 0) ok = false;
  if (!ok) {
    ::unlink(gzip_path.c_str());
    return false;
  }
  return true;
}
#else
bool WriteGzipArchive(const std::string& src_path, const std::string& gzip_path) noexcept {
  namespace fs = std::filesystem;
  std::error_code ec;
  const std::uintmax_t src_size = fs::file_size(src_path, ec);
  if (ec || src_size > 0xFFFFFFFFull) return false;
  std::FILE* in = std::fopen(src_path.c_str(), "rb");
  if (in == nullptr) return false;
  const std::string tmp_path = gzip_path + ".tmp";
  std::FILE* out = std::fopen(tmp_path.c_str(), "wb");
  if (out == nullptr) {
    std::fclose(in);
    return false;
  }
  bool ok = true;
#if UVPP_HAS_FILTER_ZLIB
  z_stream zs{};
  if (deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 1, Z_DEFAULT_STRATEGY) != Z_OK) {
    ok = false;
  } else {
    unsigned char inbuf[65536];
    unsigned char outbuf[65536];
    for (;;) {
      const std::size_t n = std::fread(inbuf, 1, sizeof(inbuf), in);
      if (n == 0) break;
      zs.next_in = inbuf;
      zs.avail_in = static_cast<uInt>(n);
      while (zs.avail_in > 0 && ok) {
        zs.next_out = outbuf;
        zs.avail_out = sizeof(outbuf);
        const int rc = deflate(&zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_ERROR) {
          ok = false;
          break;
        }
        const std::size_t have = sizeof(outbuf) - zs.avail_out;
        if (have > 0 && std::fwrite(outbuf, 1, have, out) != have) {
          ok = false;
          break;
        }
      }
      if (!ok) break;
    }
    if (std::ferror(in)) ok = false;
    if (ok) {
      for (;;) {
        zs.next_out = outbuf;
        zs.avail_out = sizeof(outbuf);
        const int rc = deflate(&zs, Z_FINISH);
        if (rc == Z_STREAM_ERROR) {
          ok = false;
          break;
        }
        const std::size_t have = sizeof(outbuf) - zs.avail_out;
        if (have > 0 && std::fwrite(outbuf, 1, have, out) != have) {
          ok = false;
          break;
        }
        if (rc == Z_STREAM_END) break;
      }
    }
    deflateEnd(&zs);
  }
#else
  // 没有 zlib 时输出标准 gzip 容器 + 存储式 deflate 块（gzip 工具可解压）。
  const unsigned char header[10] = {0x1f, 0x8b, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0xff};
  ok = std::fwrite(header, 1, sizeof(header), out) == sizeof(header);
  std::uint32_t crc = 0;
  std::uint64_t total = 0;
  if (ok && src_size == 0) {
    const unsigned char block[5] = {0x01, 0x00, 0x00, 0xff, 0xff};
    ok = std::fwrite(block, 1, sizeof(block), out) == sizeof(block);
  }
  while (ok && total < src_size) {
    unsigned char buf[65535];
    const std::size_t want =
        (src_size - total) > sizeof(buf) ? sizeof(buf) : static_cast<std::size_t>(src_size - total);
    const std::size_t n = std::fread(buf, 1, want, in);
    if (n == 0) {
      ok = false;
      break;
    }
    crc = Crc32Update(crc, buf, n);
    total += n;
    const bool final_block = (total == src_size);
    const std::uint16_t len = static_cast<std::uint16_t>(n & 0xffffu);
    const std::uint16_t nlen = static_cast<std::uint16_t>(~len);
    const unsigned char block_hdr[5] = {static_cast<unsigned char>(final_block ? 0x01 : 0x00),
                                        static_cast<unsigned char>(len & 0xffu),
                                        static_cast<unsigned char>((len >> 8) & 0xffu),
                                        static_cast<unsigned char>(nlen & 0xffu),
                                        static_cast<unsigned char>((nlen >> 8) & 0xffu)};
    if (std::fwrite(block_hdr, 1, sizeof(block_hdr), out) != sizeof(block_hdr) ||
        std::fwrite(buf, 1, n, out) != n) {
      ok = false;
      break;
    }
  }
  if (ok) {
    const std::uint32_t isize = static_cast<std::uint32_t>(src_size & 0xffffffffu);
    unsigned char trailer[8];
    for (int i = 0; i < 4; ++i) {
      trailer[i] = static_cast<unsigned char>((crc >> (8 * i)) & 0xffu);
      trailer[4 + i] = static_cast<unsigned char>((isize >> (8 * i)) & 0xffu);
    }
    ok = std::fwrite(trailer, 1, sizeof(trailer), out) == sizeof(trailer);
  }
#endif
  std::fclose(in);
  if (std::fclose(out) != 0) ok = false;
  if (!ok) {
    std::remove(tmp_path.c_str());
    return false;
  }
  if (!RenameReplace(tmp_path, gzip_path)) {
    std::remove(tmp_path.c_str());
    return false;
  }
  return true;
}
#endif

std::string ArchiveTargetPath(ArchiveFormat format, const std::string& log_path) {
  return log_path + (format == ArchiveFormat::kGzip ? ".gz" : ".zip");
}

bool WriteArchiveFile(ArchiveFormat format, const std::string& src_path,
                      const std::string& target_path) noexcept {
  return format == ArchiveFormat::kGzip ? WriteGzipArchive(src_path, target_path)
                                        : WriteZipArchive(src_path, target_path);
}

bool ValidFlatSegment(std::string_view s) noexcept {
  if (s.empty() || s == "." || s == ".." || s.size() > 96) return false;
  for (const char c : s) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-' || c == '.';
    if (!ok) return false;
  }
  return true;
}

bool ParseFlatFileName(std::string_view name, const std::string& prefix, std::string* date,
                       std::uint64_t* seq, bool* is_archive) noexcept {
  if (name.size() <= prefix.size() || name.substr(0, prefix.size()) != prefix) return false;
  std::string_view rest = name.substr(prefix.size());
  if (rest.size() > 8 && rest.substr(rest.size() - 8) == ".log.zip") {
    *is_archive = true;
    rest.remove_suffix(8);
  } else if (rest.size() > 7 && rest.substr(rest.size() - 7) == ".log.gz") {
    *is_archive = true;
    rest.remove_suffix(7);
  } else if (rest.size() > 4 && rest.substr(rest.size() - 4) == ".log") {
    *is_archive = false;
    rest.remove_suffix(4);
  } else {
    return false;
  }
  const std::size_t dot = rest.rfind('.');
  if (dot == std::string_view::npos || dot == 0 || dot + 1 >= rest.size()) return false;
  const std::string_view seq_text = rest.substr(dot + 1);
  if (seq_text.empty() || seq_text.size() > 12) return false;
  std::uint64_t value = 0;
  for (const char c : seq_text) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + static_cast<std::uint64_t>(c - '0');
  }
  if (value == 0) return false;
  *date = std::string(rest.substr(0, dot));
  *seq = value;
  return true;
}

}  // namespace

struct FlatFileSink::Impl {
  struct ActiveFile {
    std::string path;
    std::uint64_t size = 0;
    std::string date;
    std::uint64_t seq = 0;
  };
  struct ArchiveFile {
    std::string path;
    std::string date;
    std::uint64_t seq = 0;
  };

  static constexpr std::size_t kMaxCompressQueue = 64;

  Options options;
  std::string module;
  std::string process;
  FormattedCore core;
  mutable std::mutex mutex;
  std::vector<char> io_buffer;
  std::FILE* file = nullptr;
  std::uint64_t size = 0;
  std::string current_date;
  std::uint64_t current_seq = 0;
  std::string current_path;
  bool closed = false;
  std::vector<ActiveFile> closed_files;  // 最旧在前
  std::uint64_t closed_bytes = 0;
  std::vector<ArchiveFile> archives;  // 最旧在前
  std::map<std::string, std::uint64_t> max_seq_by_date;
  Stats stats;
  // 异步压缩：后台线程从队列取已关闭的 .log 压缩成归档。
  std::thread compressor;
  std::condition_variable compress_cv;
  std::deque<ActiveFile> compress_queue;
  bool async_compress_enabled = false;
  bool compressor_started = false;
  bool stop_compressor = false;
  std::uint64_t compress_in_flight = 0;

  Impl(Options o, FormattedCore c) : options(std::move(o)), core(std::move(c)) {}

  void SortActiveLocked() {
    std::sort(closed_files.begin(), closed_files.end(), [](const ActiveFile& a, const ActiveFile& b) {
      if (a.date != b.date) return a.date < b.date;
      return a.seq < b.seq;
    });
  }

  std::string date_cache;
  std::time_t date_cache_expiry = 0;

  const std::string& TodayLocked() noexcept {
    const std::time_t now = std::time(nullptr);
    if (date_cache.empty() || now >= date_cache_expiry) {
      std::tm tm{};
#if defined(_WIN32)
      localtime_s(&tm, &now);
#else
      localtime_r(&now, &tm);
#endif
      char buf[16] = {};
      if (std::strftime(buf, sizeof(buf), "%Y%m%d", &tm) != 0) date_cache = buf;
      else date_cache = "00000000";
      const std::time_t day_seconds =
          static_cast<std::time_t>(tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
      date_cache_expiry = now + (86400 - day_seconds) + 1;
    }
    return date_cache;
  }

  void SortArchivesLocked() {
    std::sort(archives.begin(), archives.end(), [](const ArchiveFile& a, const ArchiveFile& b) {
      if (a.date != b.date) return a.date < b.date;
      return a.seq < b.seq;
    });
  }

  void BindBuffer(FILE* stream) noexcept {
    if (stream == nullptr || options.file.io_buffer_bytes == 0) return;
    if (io_buffer.size() != options.file.io_buffer_bytes) {
      io_buffer.resize(options.file.io_buffer_bytes);
    }
    (void)std::setvbuf(stream, io_buffer.data(), _IOFBF, io_buffer.size());
  }

  void CloseFileLocked() noexcept {
    if (file != nullptr) {
      std::fflush(file);
      std::fclose(file);
      file = nullptr;
    }
  }

  void AddClosedLocked(ActiveFile entry) {
    if (entry.size == 0) return;
    closed_bytes += entry.size;
    closed_files.push_back(std::move(entry));
    SortActiveLocked();
  }

  void PurgeArchivesLocked() noexcept {
    while (options.max_archives > 0 && archives.size() > options.max_archives) {
      const ArchiveFile& oldest = archives.front();
      if (std::remove(oldest.path.c_str()) == 0) ++stats.archives_removed;
      archives.erase(archives.begin());
    }
  }

  bool CompressTask(const ActiveFile& task, std::string* target_out) noexcept {
    const std::string target = ArchiveTargetPath(options.archive_format, task.path);
    if (!WriteArchiveFile(options.archive_format, task.path, target)) return false;
    std::remove(task.path.c_str());
    if (target_out != nullptr) *target_out = target;
    return true;
  }

  void StartCompressorLocked() {
    if (!async_compress_enabled || compressor_started) return;
    compressor_started = true;
    compressor = std::thread([this] { CompressionLoop(); });
  }

  void CompressionLoop() {
    for (;;) {
      ActiveFile task;
      {
        std::unique_lock<std::mutex> lock(mutex);
        compress_cv.wait(lock, [this] { return stop_compressor || !compress_queue.empty(); });
        if (compress_queue.empty() && stop_compressor) break;
        task = std::move(compress_queue.front());
        compress_queue.pop_front();
        ++compress_in_flight;
      }
      std::string target;
      const bool ok = CompressTask(task, &target);
      {
        std::lock_guard<std::mutex> lock(mutex);
        --compress_in_flight;
        if (ok) {
          archives.push_back(ArchiveFile{target, task.date, task.seq});
          SortArchivesLocked();
          ++stats.compressed;
          PurgeArchivesLocked();
        } else {
          ++stats.compress_failed;
          closed_files.push_back(task);
          closed_bytes += task.size;
          SortActiveLocked();
        }
        compress_cv.notify_all();
      }
    }
  }

  void ScanExistingLocked() noexcept {
    namespace fs = std::filesystem;
    const std::string prefix = module + "." + process + ".";
    std::error_code ec;
    fs::directory_iterator it(options.directory, ec);
    if (ec) return;
    for (; it != fs::directory_iterator(); it.increment(ec)) {
      if (ec) break;
      const fs::directory_entry& entry = *it;
      if (!entry.is_regular_file(ec)) continue;
      const std::string name = entry.path().filename().string();
      std::string date;
      std::uint64_t seq = 0;
      bool is_archive = false;
      if (!ParseFlatFileName(name, prefix, &date, &seq, &is_archive)) continue;
      auto& max_seq = max_seq_by_date[date];
      if (seq > max_seq) max_seq = seq;
      if (is_archive) {
        archives.push_back(ArchiveFile{entry.path().string(), date, seq});
      } else {
        const std::uintmax_t sz = entry.file_size(ec);
        if (!ec && sz > 0) closed_files.push_back(ActiveFile{entry.path().string(), sz, date, seq});
      }
    }
    SortActiveLocked();
    SortArchivesLocked();
    // 同日最新活跃文件：继续追加（若未写满）；否则留给首次 Write 开新序号。
    const std::string& today = TodayLocked();
    for (auto rit = closed_files.rbegin(); rit != closed_files.rend(); ++rit) {
      if (rit->date != today) break;
      if (rit->seq != max_seq_by_date[today]) continue;
      // 打开最新文件续写；已写满的文件留在 closed_files，等配额压缩/删除。
      if (options.file_bytes > 0 && rit->size >= options.file_bytes) break;
      file = std::fopen(rit->path.c_str(), "ab");
      if (file != nullptr) {
        BindBuffer(file);
        size = rit->size;
        current_date = rit->date;
        current_seq = rit->seq;
        current_path = rit->path;
        stats.current_path = current_path;
        size_t idx = static_cast<size_t>(std::distance(closed_files.begin(), rit.base()) - 1);
        closed_files.erase(closed_files.begin() + static_cast<std::ptrdiff_t>(idx));
      }
      break;
    }
    closed_bytes = 0;
    for (const ActiveFile& f : closed_files) closed_bytes += f.size;
    // 启动时立即按当前配额回收一次：上次异常退出/配额调小后，残留的旧 .log
    // 不必等到下一次 Write 才被压缩或删除。
    EnforceQuotaLocked(0);
    PurgeArchivesLocked();
  }

  bool OpenNewLocked(const std::string& date) noexcept {
    namespace fs = std::filesystem;
    std::uint64_t& next = max_seq_by_date[date];
    ++next;
    const std::string name = module + "." + process + "." + date + "." +
                             std::to_string(next) + ".log";
    const std::string path = (fs::path(options.directory) / name).string();
    file = std::fopen(path.c_str(), "ab");
    if (file == nullptr) {
      --next;
      return false;
    }
    BindBuffer(file);
    size = 0;
    current_date = date;
    current_seq = next;
    current_path = path;
    stats.current_path = path;
    return true;
  }

  void EnforceQuotaLocked(std::size_t pending_len) noexcept {
    if (options.quota_bytes == 0) return;
    while (closed_bytes + size + pending_len > options.quota_bytes && !closed_files.empty()) {
      ActiveFile old = closed_files.front();
      closed_files.erase(closed_files.begin());
      closed_bytes -= old.size;
      if (options.compress_old) {
        if (async_compress_enabled && compress_queue.size() < kMaxCompressQueue) {
          compress_queue.push_back(std::move(old));
          continue;
        }
        std::string target;
        if (CompressTask(old, &target)) {
          archives.push_back(ArchiveFile{target, old.date, old.seq});
          SortArchivesLocked();
          ++stats.compressed;
          PurgeArchivesLocked();
        } else {
          ++stats.compress_failed;
          closed_files.push_back(std::move(old));
          closed_bytes += closed_files.back().size;
          SortActiveLocked();
          break;
        }
      } else {
        if (std::remove(old.path.c_str()) == 0) {
          ++stats.deleted;
        } else {
          closed_files.push_back(std::move(old));
          closed_bytes += closed_files.back().size;
          SortActiveLocked();
          break;
        }
      }
    }
  }

  int AppendBufferLocked(const char* data, std::size_t len, bool defer_flush = false,
                         const std::string* today_override = nullptr) noexcept {
    const std::string& today = today_override != nullptr ? *today_override : TodayLocked();
    bool need_new = file == nullptr || current_date != today;
    if (!need_new && size > 0 && size + len > options.file_bytes) need_new = true;
    if (need_new) {
      if (file != nullptr) {
        CloseFileLocked();
        AddClosedLocked(ActiveFile{current_path, size, current_date, current_seq});
        ++stats.rotated;
      }
      if (!OpenNewLocked(today)) return LastErrnoToUv();
    }
    EnforceQuotaLocked(len);
    if (!compress_queue.empty()) {
      StartCompressorLocked();
      compress_cv.notify_one();
    }
    const std::size_t written = std::fwrite(data, 1, len, file);
    if (written != len) return LastErrnoToUv();
    size += len;
    if (options.file.flush_each && !defer_flush) std::fflush(file);
    return 0;
  }
};

FlatFileSink::FlatFileSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
FlatFileSink::~FlatFileSink() { Close(); }

Result<std::shared_ptr<FlatFileSink>> FlatFileSink::Create(Options options) {
  namespace fs = std::filesystem;
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  if (options.module.empty()) options.module = "default";
  if (options.process.empty()) options.process = std::string(ProcessName());
  if (!ValidFlatSegment(options.module) || !ValidFlatSegment(options.process)) {
    return uvpp::Error(UV_EINVAL);
  }
  if (options.file_bytes == 0) options.file_bytes = 1u << 20;
  std::error_code ec;
  fs::create_directories(options.directory, ec);
  if (ec) return uvpp::Error(UV_EIO);

  FormatterPtr formatter;
  const FileSink::Options& fo = options.file;
  const int rc = BuildFormatter(&formatter, fo.pattern, fo.json, fo.otel_json, fo.json_lean,
                                fo.json_minimal, fo.json_attributes_dedup, fo.timezone,
                                fo.precision, false, fo.redact_sensitive,
                                fo.escape_newlines,
                                fo.include_empty, fo.max_record_bytes);
  if (rc != 0) return uvpp::Error(rc);
  FormattedCore core(formatter, fo.level, fo.tag_prefixes, fo.max_record_bytes);
  auto impl = std::make_unique<Impl>(std::move(options), std::move(core));
  impl->module = impl->options.module;
  impl->process = impl->options.process;
  impl->async_compress_enabled = impl->options.async_compress;
  {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->ScanExistingLocked();
  }
  auto raw = impl.get();
  std::shared_ptr<FlatFileSink> sink(new FlatFileSink(std::move(impl)));
  if (raw->async_compress_enabled) {
    // 懒启动：只有配额回收真正产生压缩任务时才创建后台线程，
    // 不命中配额的 Sink 不占用额外线程资源；启动扫描可能已入队旧文件任务。
    std::lock_guard<std::mutex> lock(raw->mutex);
    if (!raw->compress_queue.empty()) {
      raw->StartCompressorLocked();
      raw->compress_cv.notify_one();
    }
  }
  return sink;
}

int FlatFileSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  if (impl_->core.Filtered(record)) return 0;
  Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (impl.closed) return UV_EBADF;
  int rc = 0;
  if (impl.core.message_only() && record.message.size() <= impl.core.message_limit() &&
      record.message.size() <= 256) {
    std::size_t len = record.message.size();
    CopyBytesInline(impl.core.buffer().data(), record.message.data(), len);
    impl.core.buffer()[len++] = '\n';
    rc = impl.AppendBufferLocked(impl.core.buffer().data(), len);
  } else {
    std::size_t len = 0;
    rc = impl.core.FormatLocked(record, &len);
    if (rc == 0) rc = impl.AppendBufferLocked(impl.core.buffer().data(), len);
  }
  if (rc != 0) {
    ++impl.stats.failed;
    return rc;
  }
  ++impl.stats.written;
  return 0;
}

int FlatFileSink::WriteBatch(std::span<const Record> records) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (impl.closed) return UV_EBADF;
  bool wrote_any = false;
  const bool message_only = impl.core.message_only();
  const std::string* today_ptr = nullptr;
  std::string today_cache;
  if (message_only) {
    today_cache = impl.TodayLocked();
    today_ptr = &today_cache;
  }
  char line[513];
  for (const Record& record : records) {
    if (impl.core.Filtered(record)) continue;
    int rc = 0;
    if (message_only && record.message.size() <= impl.core.message_limit() &&
        record.message.size() < sizeof(line)) {
      const std::size_t msg_len = record.message.size();
      CopyBytesInline(line, record.message.data(), msg_len);
      line[msg_len] = '\n';
      rc = impl.AppendBufferLocked(line, msg_len + 1, /*defer_flush=*/true, today_ptr);
    } else {
      std::size_t len = 0;
      const int fmt_rc = impl.core.FormatLocked(record, &len);
      if (fmt_rc != 0) {
        if (wrote_any && impl.options.file.flush_each && impl.file != nullptr) std::fflush(impl.file);
        ++impl.stats.failed;
        return fmt_rc;
      }
      rc = impl.AppendBufferLocked(impl.core.buffer().data(), len, /*defer_flush=*/true, today_ptr);
    }
    if (rc != 0) {
      if (wrote_any && impl.options.file.flush_each && impl.file != nullptr) std::fflush(impl.file);
      ++impl.stats.failed;
      return rc;
    }
    ++impl.stats.written;
    wrote_any = true;
  }
  if (wrote_any && impl.options.file.flush_each && impl.file != nullptr) std::fflush(impl.file);
  return 0;
}

int FlatFileSink::AppendText(std::string_view text) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  if (text.empty()) return 0;
  Impl& impl = *impl_;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (impl.closed) return UV_EBADF;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const std::size_t newline = text.find('\n', offset);
    const std::size_t end = newline == std::string_view::npos ? text.size() : newline + 1;
    const std::size_t len = end - offset;
    const int rc = impl.AppendBufferLocked(text.data() + offset, len, /*defer_flush=*/true);
    if (rc != 0) {
      if (impl.options.file.flush_each && impl.file != nullptr) std::fflush(impl.file);
      ++impl.stats.failed;
      return rc;
    }
    ++impl.stats.written;
    offset = end;
  }
  if (impl.options.file.flush_each && impl.file != nullptr) std::fflush(impl.file);
  return 0;
}

void FlatFileSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  Impl& impl = *impl_;
  std::unique_lock<std::mutex> lock(impl.mutex);
  if (impl.file != nullptr) std::fflush(impl.file);
  if (impl.async_compress_enabled) {
    impl.compress_cv.wait(lock, [&impl] {
      return impl.compress_queue.empty() && impl.compress_in_flight == 0;
    });
  }
}

void FlatFileSink::Close() noexcept {
  if (impl_ == nullptr) return;
  Impl& impl = *impl_;
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lock(impl.mutex);
    if (impl.closed) return;
    impl.closed = true;
    impl.CloseFileLocked();
    if (impl.async_compress_enabled && impl.compressor_started) {
      impl.stop_compressor = true;
      impl.compress_cv.notify_all();
      should_join = true;
    }
  }
  if (should_join && impl.compressor.joinable()) impl.compressor.join();
}

FlatFileSink::Stats FlatFileSink::stats() const noexcept {
  Stats out;
  if (impl_ == nullptr) return out;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  out = impl_->stats;
  out.pending_compressions =
      static_cast<std::uint64_t>(impl_->compress_queue.size() + impl_->compress_in_flight);
  out.active_bytes = impl_->closed_bytes + impl_->size;
  out.active_files = static_cast<std::uint64_t>(impl_->closed_files.size()) +
                     (impl_->file != nullptr ? 1u : 0u);
  out.archived_files = static_cast<std::uint64_t>(impl_->archives.size());
  out.quota_bytes = impl_->options.quota_bytes;
  return out;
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

Result<void> Logger::Configure(const LoggerOptions& config) {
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
  auto snapshot = std::make_shared<LoggerOptions>(config);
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

LoggerOptions Logger::config() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  if (config_ != nullptr) return *config_;
  return LoggerOptions{};
}

// ---------------------------------------------------------------------------
// 极简默认 Logger 管线
// ---------------------------------------------------------------------------
namespace {

class FanoutSink final : public Sink {
 public:
  explicit FanoutSink(std::vector<std::shared_ptr<Sink>> sinks) : sinks_(std::move(sinks)) {}
  int Write(const Record& record) noexcept override {
    int first_error = 0;
    for (const auto& sink : sinks_) {
      if (sink == nullptr) continue;
      const int rc = sink->Write(record);
      if (rc != 0 && first_error == 0) first_error = rc;
    }
    return first_error;
  }
  void Flush() noexcept {
    for (const auto& sink : sinks_) {
      if (auto* file = dynamic_cast<FileSink*>(sink.get())) file->Flush();
      else if (auto* console = dynamic_cast<ConsoleSink*>(sink.get())) console->Flush();
    }
  }

 private:
  std::vector<std::shared_ptr<Sink>> sinks_;
};

struct DefaultPipeline {
  std::mutex mutex;
  std::vector<std::shared_ptr<Sink>> children;
  std::shared_ptr<FanoutSink> root;
  std::size_t console_index = static_cast<std::size_t>(-1);
  ConsoleSink::Options console_options;
  Level level = Level::kInfo;

  void ApplyLocked() {
    if (children.empty()) {
      root.reset();
      Default().SetSink(nullptr);
      return;
    }
    root = std::make_shared<FanoutSink>(children);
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

Result<void> AddFile(const std::string& directory, FileSink::Options options) {
  options.directory = directory;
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


namespace detail {
#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_stack_protector))
#endif
int FastWriteConsoleImpl(void* ctx, Level level, std::string_view tag,
                         std::string_view message) noexcept {
  ConsoleSink::Impl& impl = *static_cast<ConsoleSink::Impl*>(ctx);
  if (static_cast<int>(level) < static_cast<int>(impl.options.level)) return 0;
  if (!TagMatches(tag, impl.options.tag_prefixes)) return 0;
  if (message.size() > impl.options.max_record_bytes) return kFastFallback;
  const std::size_t need = message.size() + 1;
  if (need > ConsoleSink::Impl::kFastBufBytes) return kFastFallback;
  std::lock_guard<std::mutex> lock(impl.mutex);
  if (impl.fast_len + need > ConsoleSink::Impl::kFastBufBytes) {
    impl.FlushFastLocked();
  }
  FastCopyLine(impl.fast_buf + impl.fast_len, message.data(), message.size());
  impl.fast_len += message.size();
  impl.fast_buf[impl.fast_len++] = '\n';
  return 0;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((no_stack_protector))
#endif
int FastWriteFileImpl(void* ctx, Level level, std::string_view tag,
                      std::string_view message, SourceLocation source,
                      bool source_enabled) noexcept {
  FileSink::Impl& impl = *static_cast<FileSink::Impl*>(
      static_cast<FastFileCtx*>(ctx)->impl);
  if (static_cast<int>(level) < static_cast<int>(impl.options.level)) return 0;
  if (!TagMatches(tag, impl.options.tag_prefixes)) return 0;
  if (impl.message_only) {
    detail::FastFileHotInvalidate();
    if (message.size() > impl.options.max_record_bytes ||
        message.size() + 1 > impl.format_cap) {
      return kFastFallback;
    }
    const int rc = impl.AppendLine(message.data(), message.size(), true);
    if (rc != 0) impl.NoteFailure(rc);
    return rc;
  }
  // 非 message-only（默认文本/JSON 模板）：在快路径内直接构造最小 Record 并格式化进
  // WAL，避免落回 Logger::LogSlow 的上下文/追踪/统计工作；有活动 trace 时保守回落。
  if (trace::Current().valid()) return kFastFallback;
  Record record;
  record.level = level;
  record.timestamp_ns = detail::FastNowNanos();
  record.thread_id = detail::FastCurrentThreadId();
  record.process_id = detail::FastCurrentProcessId();
  record.process_name = ProcessName();
  record.tag = tag.data() == nullptr ? "" : tag.data();
  record.message = message;
  record.logger_name = std::string_view("uvpp");
  if (source_enabled) record.source = source;
  const int rc = impl.TryFormatDirect(record);
  detail::FastFileHotInvalidate();
  if (rc == FileSink::Impl::kDirectFormatFallback) return kFastFallback;
  if (rc != 0) impl.NoteFailure(rc);
  return rc;
}
}  // namespace detail

}  // namespace log
}  // namespace uvpp
