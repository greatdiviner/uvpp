// uvpp - 内置日志目的地与极简配置入口实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_sinks.h>

#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_route.h>
#include "log_archive.h"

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
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <syslog.h>
#endif
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
#include <zlib.h>
#endif

namespace uvpp {
namespace log {
namespace {

// 文件写路径只保护内存缓冲追加（持锁时间极短），无竞争时自旋锁比 pthread mutex
// 少一次函数调用与类型检查；极端竞争/被抢占时让步让出 CPU，避免长时间空转。
class SpinMutex {
 public:
  void lock() noexcept {
    std::uint32_t spins = 0;
    while (flag_.test_and_set(std::memory_order_acquire)) {
      if (++spins < 256) {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
      } else {
        spins = 0;
        std::this_thread::yield();
      }
    }
  }
  void unlock() noexcept { flag_.clear(std::memory_order_release); }

 private:
  std::atomic_flag flag_ = ATOMIC_FLAG_INIT;
};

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
  Options options;
  FormattedCore core;
  std::FILE* stream = nullptr;
  Backend backend = Backend::kStdio;
  std::mutex mutex;

  Impl(Options o, FormattedCore c, std::FILE* s, Backend b)
      : options(std::move(o)), core(std::move(c)), stream(s), backend(b) {}
};

ConsoleSink::ConsoleSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
ConsoleSink::~ConsoleSink() = default;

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
                                options.timezone, options.precision, color,
                                options.redact_sensitive, options.escape_newlines,
                                options.include_empty, options.max_record_bytes);
  if (rc != 0) return uvpp::Error(rc);
  FormattedCore core(formatter, options.level, options.tag_prefixes, options.max_record_bytes);
  auto impl = std::make_unique<Impl>(std::move(options), std::move(core), stream, backend);
  return std::shared_ptr<ConsoleSink>(new ConsoleSink(std::move(impl)));
}

int ConsoleSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  if (impl_->backend == Impl::Backend::kStdio && impl_->stream == nullptr) return UV_EINVAL;
  if (impl_->core.Filtered(record)) return 0;
  std::lock_guard<std::mutex> lock(impl_->mutex);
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
  std::fflush(impl_->stream);
}

const ConsoleSink::Options& ConsoleSink::options() const noexcept { return impl_->options; }

// ---------------------------------------------------------------------------
// FileSink：统一持久化文件 Sink（mmap 环形 WAL + 归档 writer，绝不丢日志）
// ---------------------------------------------------------------------------
namespace {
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
    return ::FlushViewOfFile(address, static_cast<SIZE_T>(size)) ? 0 : UV_EIO;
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

struct FileSink::Impl {
  Options options;
  FormatterPtr formatter;
  bool message_only = false;
  std::size_t format_cap = 0;

  FileRingMapping mapping;
  std::uint64_t ring_size = 0;
  std::string mmap_path;
  FileRingHeader header;

  std::mutex ring_mutex;
  std::mutex flush_mutex;
  std::mutex archive_mutex;
  bool closed = false;

  std::shared_ptr<FlatFileSink> flat_sink;

  std::thread flusher;
  std::mutex cv_mutex;
  std::condition_variable cv;
  bool stop_requested = false;

  std::atomic<std::uint64_t> written{0};
  std::atomic<std::uint64_t> enqueued{0};
  std::atomic<std::uint64_t> flushed{0};
  std::atomic<std::uint64_t> recovered{0};
  std::atomic<std::uint64_t> failed{0};
  std::atomic<std::uint64_t> io_errors{0};
  std::atomic<std::uint64_t> rotations{0};
  std::atomic<std::uint64_t> archive_bytes{0};
  std::atomic<std::uint64_t> flushes{0};

  std::uint8_t* data() noexcept {
    return static_cast<std::uint8_t*>(mapping.address) + kFileRingHeaderBytes;
  }
  const std::uint8_t* data() const noexcept {
    return static_cast<const std::uint8_t*>(mapping.address) + kFileRingHeaderBytes;
  }

  void StoreHeader() { std::memcpy(mapping.address, &header, sizeof(header)); }

  void LoadHeader() {
    std::memcpy(&header, mapping.address, sizeof(header));
    const bool invalid = header.magic != kFileRingMagic || header.version != kFileRingVersion ||
                         header.ring_size != ring_size ||
                         header.flushed_pos > header.write_pos ||
                         header.write_pos - header.flushed_pos > ring_size;
    if (invalid) {
      header = FileRingHeader{};
      header.magic = kFileRingMagic;
      header.version = kFileRingVersion;
      header.ring_size = ring_size;
      StoreHeader();
    }
  }

  void ReadRing(std::uint64_t pos, std::uint8_t* dst, std::size_t len) const noexcept {
    const std::uint8_t* ring = data();
    const std::uint64_t offset = pos % ring_size;
    const std::size_t first = static_cast<std::size_t>(
        std::min<std::uint64_t>(ring_size - offset, len));
    std::memcpy(dst, ring + offset, first);
    if (first < len) std::memcpy(dst + first, ring, len - first);
  }

  const std::uint8_t* RingSlice(std::uint64_t pos, std::size_t len,
                                std::vector<std::uint8_t>* scratch) const noexcept {
    const std::uint8_t* ring = data();
    const std::uint64_t offset = pos % ring_size;
    if (offset + len <= ring_size) return ring + offset;
    scratch->resize(len);
    ReadRing(pos, scratch->data(), len);
    return scratch->data();
  }

  int AppendArchive(std::string_view text, std::uint64_t frame_count) {
    if (text.empty()) return 0;
    std::lock_guard<std::mutex> lock(archive_mutex);
    if (flat_sink == nullptr) return UV_EINVAL;
    const FlatFileSink::Stats before = flat_sink->stats();
    const int rc = flat_sink->AppendText(text);
    const FlatFileSink::Stats after = flat_sink->stats();
    if (rc != 0) {
      io_errors.fetch_add(1, std::memory_order_relaxed);
      return rc;
    }
    archive_bytes.fetch_add(text.size(), std::memory_order_relaxed);
    flushed.fetch_add(frame_count, std::memory_order_relaxed);
    if (after.rotated > before.rotated) {
      rotations.fetch_add(after.rotated - before.rotated, std::memory_order_relaxed);
    }
    return 0;
  }

  // 调用方必须持有 flush_mutex。
  int DrainPending() noexcept {
    std::uint64_t snapshot = 0;
    std::uint64_t start = 0;
    {
      std::lock_guard<std::mutex> lock(ring_mutex);
      if (mapping.address == nullptr) return 0;
      snapshot = header.write_pos;
      start = header.flushed_pos;
    }
    if (snapshot <= start) return 0;
    const std::uint64_t pending = snapshot - start;
    std::string chunk;
    chunk.reserve(256 * 1024);
    std::uint64_t chunk_frames = 0;
    std::uint64_t consumed = 0;
    int rc = 0;
    std::vector<std::uint8_t> scratch;
    while (consumed + sizeof(FileFrameHeader) <= pending) {
      FileFrameHeader fh{};
      ReadRing(start + consumed, reinterpret_cast<std::uint8_t*>(&fh), sizeof(fh));
      if (fh.magic != kFileFrameMagic) break;
      const std::size_t payload_start = static_cast<std::size_t>(consumed + sizeof(FileFrameHeader));
      if (payload_start + fh.payload_len > pending) break;
      const std::uint8_t* payload = RingSlice(start + payload_start, fh.payload_len, &scratch);
      if (FileFnv32(payload, fh.payload_len) != fh.checksum) break;
      chunk.append(reinterpret_cast<const char*>(payload), fh.payload_len);
      ++chunk_frames;
      consumed = payload_start + fh.payload_len;
      if (chunk.size() >= 256 * 1024) {
        rc = AppendArchive(chunk, chunk_frames);
        if (rc != 0) break;
        chunk.clear();
        chunk_frames = 0;
      }
    }
    if (rc == 0 && !chunk.empty()) rc = AppendArchive(chunk, chunk_frames);
    if (rc != 0) {
      io_errors.fetch_add(1, std::memory_order_relaxed);
      return rc;
    }
    {
      std::lock_guard<std::mutex> lock(ring_mutex);
      if (header.flushed_pos < start + consumed) header.flushed_pos = start + consumed;
      // 注意：不截断 header.write_pos —— 其他生产者可能在本轮刷盘快照之后
      // 又写入了新帧，截断会静默丢失这些并发写入。撕裂尾帧的截断只在
      // 启动恢复路径 RecoverPending 中进行。
      StoreHeader();
    }
    if (options.sync_flush) {
      const int sync_rc = mapping.Sync();
      if (sync_rc != 0) {
        io_errors.fetch_add(1, std::memory_order_relaxed);
        return sync_rc;
      }
    }
    return 0;
  }

  int FlushInternal() noexcept {
    std::lock_guard<std::mutex> lock(flush_mutex);
    {
      std::lock_guard<std::mutex> ring_lock(ring_mutex);
      if (mapping.address == nullptr) return 0;
      if (closed) return UV_EBADF;
    }
    flushes.fetch_add(1, std::memory_order_relaxed);
    const int rc = DrainPending();
    if (rc == 0 && flat_sink != nullptr) flat_sink->Flush();
    return rc;
  }

  int RecoverPending() {
    std::uint64_t start = 0;
    std::uint64_t snapshot = 0;
    {
      std::lock_guard<std::mutex> lock(ring_mutex);
      start = header.flushed_pos;
      snapshot = header.write_pos;
    }
    if (snapshot <= start) return 0;
    const std::uint64_t pending = snapshot - start;
    std::string text;
    std::uint64_t frames = 0;
    std::uint64_t consumed = 0;
    std::vector<std::uint8_t> scratch;
    while (consumed + sizeof(FileFrameHeader) <= pending) {
      FileFrameHeader fh{};
      ReadRing(start + consumed, reinterpret_cast<std::uint8_t*>(&fh), sizeof(fh));
      if (fh.magic != kFileFrameMagic) break;
      const std::size_t payload_start = static_cast<std::size_t>(consumed + sizeof(FileFrameHeader));
      if (payload_start + fh.payload_len > pending) break;
      const std::uint8_t* payload = RingSlice(start + payload_start, fh.payload_len, &scratch);
      if (FileFnv32(payload, fh.payload_len) != fh.checksum) break;
      text.append(reinterpret_cast<const char*>(payload), fh.payload_len);
      ++frames;
      consumed = payload_start + fh.payload_len;
    }
    if (!text.empty()) {
      const int rc = AppendArchive(text, frames);
      if (rc != 0) return rc;
    }
    {
      std::lock_guard<std::mutex> lock(ring_mutex);
      header.flushed_pos = start + consumed;
      header.write_pos = header.flushed_pos;  // 丢弃不完整尾帧
      StoreHeader();
    }
    recovered.fetch_add(frames, std::memory_order_relaxed);
    return 0;
  }

  void FlushLoop() {
    std::unique_lock<std::mutex> lock(cv_mutex);
    while (!stop_requested) {
      if (cv.wait_for(lock, options.flush_interval, [this]() { return stop_requested; })) break;
      lock.unlock();
      (void)FlushInternal();
      lock.lock();
    }
  }

  void StopThread() {
    {
      std::lock_guard<std::mutex> lock(cv_mutex);
      stop_requested = true;
    }
    cv.notify_all();
    if (flusher.joinable()) flusher.join();
  }
};

FileSink::FileSink(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
FileSink::~FileSink() { Close(); }

Result<std::shared_ptr<FileSink>> FileSink::Create(Options options) {
  if (options.directory.empty()) return uvpp::Error(UV_EINVAL);
  if (options.module.empty()) options.module = "default";
  if (options.process.empty()) options.process = std::string(ProcessName());
  if (options.ring_bytes < kFileRingMinBytes) return uvpp::Error(UV_EINVAL);
  if (options.max_record_bytes == 0) options.max_record_bytes = 4096;

  FormatterPtr formatter;
  const int fmt_rc = BuildFormatter(&formatter, options.pattern, options.json, options.otel_json,
                                    options.timezone, options.precision, false,
                                    options.redact_sensitive, options.escape_newlines,
                                    options.include_empty, options.max_record_bytes);
  if (fmt_rc != 0) return uvpp::Error(fmt_rc);

  auto impl = std::make_unique<Impl>();
  impl->options = options;
  impl->formatter = formatter;
  impl->message_only = formatter != nullptr && formatter->IsMessageOnly();
  impl->format_cap = std::max<std::size_t>(options.max_record_bytes, 256) + 1024;

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::create_directories(impl->options.directory, ec);
  if (ec) return uvpp::Error(UV_EIO);
  const fs::path cache = impl->options.cache_dir.empty() ? fs::path(impl->options.directory)
                                                         : fs::path(impl->options.cache_dir);
  fs::create_directories(cache, ec);
  if (ec) return uvpp::Error(UV_EIO);

  // 归档后端先打开，再恢复 WAL 残留帧。
  FlatFileOptions fo;
  fo.directory = impl->options.directory;
  fo.module = impl->options.module;
  fo.process = impl->options.process;
  fo.file_bytes = impl->options.file_bytes > 0 ? impl->options.file_bytes : (1u << 20);
  fo.quota_bytes = impl->options.quota_bytes;
  fo.compress_old = impl->options.compress_old;
  fo.archive_format = impl->options.archive_format;
  fo.max_archives = impl->options.max_archives;
  fo.async_compress = impl->options.async_compress;
  fo.file.level = impl->options.level;
  fo.file.tag_prefixes = impl->options.tag_prefixes;
  fo.file.pattern = impl->options.pattern;
  fo.file.json = impl->options.json;
  fo.file.otel_json = impl->options.otel_json;
  fo.file.timezone = impl->options.timezone;
  fo.file.precision = impl->options.precision;
  fo.file.redact_sensitive = impl->options.redact_sensitive;
  fo.file.escape_newlines = impl->options.escape_newlines;
  fo.file.include_empty = impl->options.include_empty;
  fo.file.max_record_bytes = impl->options.max_record_bytes;
  fo.file.io_buffer_bytes = impl->options.io_buffer_bytes;
  fo.file.flush_each = impl->options.flush_each;
  auto created_flat = FlatFileSink::Create(std::move(fo));
  if (!created_flat) return uvpp::Error(created_flat.error());
  impl->flat_sink = *created_flat;

  impl->ring_size = impl->options.ring_bytes;
  impl->mmap_path = FileSinkMmapPath(impl->options, impl->options.process);
  const std::uint64_t total = kFileRingHeaderBytes + impl->ring_size;
  bool created = false;
  const int map_rc = impl->mapping.Open(impl->mmap_path, total, &created);
  if (map_rc != 0) return uvpp::Error(map_rc);
  if (impl->options.prefault && created) {
    std::memset(impl->data(), 0, static_cast<std::size_t>(impl->ring_size));
  }
  impl->LoadHeader();
  const int rec_rc = impl->RecoverPending();
  if (rec_rc != 0) {
    impl->mapping.Close();
    return uvpp::Error(rec_rc);
  }
  if (impl->flat_sink != nullptr) impl->flat_sink->Flush();
  if (impl->options.sync_flush) (void)impl->mapping.Sync();
  if (impl->options.flush_interval.count() > 0) {
    impl->flusher = std::thread([raw = impl.get()]() { raw->FlushLoop(); });
  }
  return std::shared_ptr<FileSink>(new FileSink(std::move(impl)));
}

int FileSink::Write(const Record& record) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  Impl& impl = *impl_;
  if (static_cast<int>(record.level) < static_cast<int>(impl.options.level)) return 0;
  const std::string_view tag = record.tag == nullptr ? std::string_view() : std::string_view(record.tag);
  if (!TagMatches(tag, impl.options.tag_prefixes)) return 0;

  thread_local std::vector<char> format_buf;
  if (format_buf.size() < impl.format_cap) format_buf.resize(impl.format_cap);
  std::size_t len = 0;
  if (impl.message_only && record.message.size() + 1 <= impl.format_cap &&
      record.message.size() <= impl.options.max_record_bytes) {
    if (!record.message.empty()) {
      CopyBytesInline(format_buf.data(), record.message.data(), record.message.size());
    }
    format_buf[record.message.size()] = '\n';
    len = record.message.size() + 1;
  } else {
    std::size_t written = 0;
    const int rc = impl.formatter->Format(
        record, std::span<char>(format_buf.data(), format_buf.size()), &written);
    if (rc != 0) {
      impl.failed.fetch_add(1, std::memory_order_relaxed);
      return rc;
    }
    if (written + 1 > format_buf.size()) {
      impl.failed.fetch_add(1, std::memory_order_relaxed);
      return UV_EMSGSIZE;
    }
    format_buf[written] = '\n';
    len = written + 1;
  }

  const std::size_t payload_size = static_cast<std::size_t>(len);
  const std::size_t frame_size = sizeof(FileFrameHeader) + payload_size;
  if (frame_size > impl.ring_size) {
    impl.failed.fetch_add(1, std::memory_order_relaxed);
    return UV_EMSGSIZE;
  }
  std::uint8_t stack_frame[1024];
  thread_local std::vector<std::uint8_t> heap_frame;
  std::uint8_t* frame = stack_frame;
  if (frame_size > sizeof(stack_frame)) {
    heap_frame.resize(frame_size);
    frame = heap_frame.data();
  }
  FileFrameHeader fh;
  fh.magic = kFileFrameMagic;
  fh.payload_len = static_cast<std::uint32_t>(payload_size);
  fh.checksum = FileFnv32(reinterpret_cast<const std::uint8_t*>(format_buf.data()), payload_size);
  fh.reserved = 0;
  std::memcpy(frame, &fh, sizeof(fh));
  std::memcpy(frame + sizeof(FileFrameHeader), format_buf.data(), payload_size);

  for (;;) {
    {
      std::lock_guard<std::mutex> lock(impl.ring_mutex);
      if (impl.closed || impl.mapping.address == nullptr) {
        impl.failed.fetch_add(1, std::memory_order_relaxed);
        return UV_EBADF;
      }
      const std::uint64_t pending = impl.header.write_pos - impl.header.flushed_pos;
      const std::uint64_t free_bytes = impl.ring_size > pending ? impl.ring_size - pending : 0;
      if (frame_size <= free_bytes) {
        const std::uint64_t offset = impl.header.write_pos % impl.ring_size;
        const std::size_t first = static_cast<std::size_t>(
            std::min<std::uint64_t>(impl.ring_size - offset, frame_size));
        std::uint8_t* const ring = impl.data();
        std::memcpy(ring + offset, frame, first);
        if (first < frame_size) std::memcpy(ring, frame + first, frame_size - first);
        std::atomic_thread_fence(std::memory_order_release);
        impl.header.write_pos += frame_size;
        impl.StoreHeader();
        impl.enqueued.fetch_add(1, std::memory_order_relaxed);
        impl.written.fetch_add(1, std::memory_order_relaxed);
        break;
      }
    }
    // 环满：同步刷盘腾降空间；绝不丢弃日志。
    const int flush_rc = impl.FlushInternal();
    if (flush_rc != 0) {
      {
        std::lock_guard<std::mutex> lock(impl.ring_mutex);
        if (!impl.closed && impl.mapping.address != nullptr) {
          const std::uint64_t pending = impl.header.write_pos - impl.header.flushed_pos;
          const std::uint64_t free_bytes = impl.ring_size > pending ? impl.ring_size - pending : 0;
          if (frame_size <= free_bytes) continue;  // 其他线程可能已腾出空间
        }
      }
      impl.failed.fetch_add(1, std::memory_order_relaxed);
      return flush_rc;
    }
  }
  if (impl.options.flush_each) {
    const int flush_rc = impl.FlushInternal();
    if (flush_rc != 0 && flush_rc != UV_EBADF) return flush_rc;
  }
  return 0;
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
  (void)impl_->FlushInternal();
}

void FileSink::Close() noexcept {
  if (impl_ == nullptr) return;
  Impl& impl = *impl_;
  impl.StopThread();
  std::lock_guard<std::mutex> flush_lock(impl.flush_mutex);
  {
    std::lock_guard<std::mutex> ring_lock(impl.ring_mutex);
    if (impl.closed) return;
    impl.closed = true;
  }
  (void)impl.DrainPending();
  {
    std::lock_guard<std::mutex> ring_lock(impl.ring_mutex);
    (void)impl.mapping.Sync();
    impl.mapping.Close();
  }
  if (impl.flat_sink != nullptr) impl.flat_sink->Close();
}

FileSink::Stats FileSink::stats() const noexcept {
  Stats out;
  if (impl_ == nullptr) return out;
  const Impl& impl = *impl_;
  out.written = impl.written.load(std::memory_order_relaxed);
  out.enqueued = impl.enqueued.load(std::memory_order_relaxed);
  out.flushed = impl.flushed.load(std::memory_order_relaxed);
  out.recovered = impl.recovered.load(std::memory_order_relaxed);
  out.failed = impl.failed.load(std::memory_order_relaxed);
  out.io_errors = impl.io_errors.load(std::memory_order_relaxed);
  out.dropped = 0;
  out.rotations = impl.rotations.load(std::memory_order_relaxed);
  out.archive_bytes = impl.archive_bytes.load(std::memory_order_relaxed);
  out.flushes = impl.flushes.load(std::memory_order_relaxed);
  if (impl.flat_sink != nullptr) {
    const FlatFileSink::Stats fs = impl.flat_sink->stats();
    out.compressed = fs.compressed;
    out.deleted = fs.deleted;
    out.archives_removed = fs.archives_removed;
    out.compress_failed = fs.compress_failed;
    out.pending_compressions = fs.pending_compressions;
    out.active_bytes = fs.active_bytes;
    out.active_files = fs.active_files;
    out.archived_files = fs.archived_files;
    out.quota_bytes = fs.quota_bytes;
    out.current_path = fs.current_path;
  }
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
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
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
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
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
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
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
#if defined(UVPP_HAS_ZLIB) && UVPP_HAS_ZLIB
  z_stream zs{};
  if (deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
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
  const int rc = BuildFormatter(&formatter, fo.pattern, fo.json, fo.otel_json, fo.timezone,
                                fo.precision, false, fo.redact_sensitive, fo.escape_newlines,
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

}  // namespace log
}  // namespace uvpp
