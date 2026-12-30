// uvpp - 内置日志目的地与极简配置入口实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_sinks.h>

#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_mmap.h>
#include <uvpp/observability/log_route.h>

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
  SpinMutex mutex;
  std::FILE* file = nullptr;
  std::uint64_t size = 0;
  bool closed = false;
  std::vector<char> io_buffer;
  // 自管理的写缓冲：message-only 快路径按记录 memcpy，攒满再 fwrite，避免每条日志一次
  // stdio fwrite（FILE 锁 + 虚调用开销）。
  std::vector<char> write_buffer;
  std::size_t write_used = 0;
  // 批量写使用的格式化暂存区（只在持锁路径使用）。
  std::vector<char> batch_staging;

  Impl(Options o, FormattedCore c) : options(std::move(o)), core(std::move(c)) {}

  int FlushWriteLocked() noexcept {
    if (file == nullptr || write_used == 0) return 0;
    const std::size_t n = std::fwrite(write_buffer.data(), 1, write_used, file);
    if (n != write_used) {
      write_used = 0;
      return LastErrnoToUv();
    }
    write_used = 0;
    return 0;
  }

  int OpenLocked() noexcept {
    file = std::fopen(options.path.c_str(), "ab");
    if (file == nullptr) return LastErrnoToUv();
    write_used = 0;
    if (options.io_buffer_bytes > 0) {
      if (write_buffer.size() != options.io_buffer_bytes) write_buffer.resize(options.io_buffer_bytes);
      (void)std::setvbuf(file, nullptr, _IONBF, 0);
    }
    std::fseek(file, 0, SEEK_END);
    const long pos = std::ftell(file);
    size = pos > 0 ? static_cast<std::uint64_t>(pos) : 0;
    return 0;
  }

  void CloseFileLocked() noexcept {
    if (file != nullptr) {
      (void)FlushWriteLocked();
      std::fflush(file);
      std::fclose(file);
      file = nullptr;
    }
    write_used = 0;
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
  std::lock_guard<SpinMutex> lock(impl_->mutex);
  if (impl_->closed || impl_->file == nullptr) return UV_EBADF;
  // 高频快路径：模板就是 "{message}" 时跳过 Formatter 虚调用与模板遍历，
  // 直接写进自有缓冲；超过 max_record_bytes 的消息回退通用格式化以保持截断语义。
  if (impl_->core.message_only() && !impl_->write_buffer.empty() &&
      record.message.size() <= impl_->core.message_limit()) {
    const std::size_t msg_len = record.message.size();
    const std::size_t len = msg_len + 1;
    if (impl_->options.rotate_bytes > 0 && impl_->size > 0 &&
        impl_->size + len > impl_->options.rotate_bytes) {
      const int rot_rc = impl_->RotateLocked();
      if (rot_rc != 0) return rot_rc;
    }
    if (impl_->write_used + len > impl_->write_buffer.size()) {
      const int flush_rc = impl_->FlushWriteLocked();
      if (flush_rc != 0) return flush_rc;
    }
    if (len <= impl_->write_buffer.size()) {
      char* dst = impl_->write_buffer.data() + impl_->write_used;
      CopyBytesInline(dst, record.message.data(), msg_len);
      dst[msg_len] = '\n';
      impl_->write_used += len;
      impl_->size += len;
      if (impl_->options.flush_each) {
        const int flush_rc = impl_->FlushWriteLocked();
        if (flush_rc != 0) return flush_rc;
        std::fflush(impl_->file);
      }
      return 0;
    }
  }
  std::size_t len = 0;
  int rc = impl_->core.FormatLocked(record, &len);
  if (rc != 0) return rc;
  if (impl_->options.rotate_bytes > 0 && impl_->size > 0 &&
      impl_->size + len > impl_->options.rotate_bytes) {
    rc = impl_->RotateLocked();
    if (rc != 0) return rc;
  }
  if (!impl_->write_buffer.empty()) {
    if (impl_->write_used + len > impl_->write_buffer.size()) {
      rc = impl_->FlushWriteLocked();
      if (rc != 0) return rc;
    }
    if (len <= impl_->write_buffer.size()) {
      CopyBytesInline(impl_->write_buffer.data() + impl_->write_used,
                        impl_->core.buffer().data(), len);
      impl_->write_used += len;
      impl_->size += len;
      if (impl_->options.flush_each) {
        rc = impl_->FlushWriteLocked();
        if (rc != 0) return rc;
        std::fflush(impl_->file);
      }
      return 0;
    }
  }
  const std::size_t written =
      std::fwrite(impl_->core.buffer().data(), 1, len, impl_->file);
  if (written != len) return LastErrnoToUv();
  impl_->size += len;
  if (impl_->options.flush_each) std::fflush(impl_->file);
  return 0;
}

int FileSink::WriteBatch(std::span<const Record> records) noexcept {
  if (impl_ == nullptr) return UV_EINVAL;
  Impl& impl = *impl_;
  std::lock_guard<SpinMutex> lock(impl.mutex);
  if (impl.closed || impl.file == nullptr) return UV_EBADF;
  if (impl.core.message_only() && !impl.write_buffer.empty() &&
      impl.options.rotate_bytes == 0 && !impl.options.flush_each) {
    for (const Record& record : records) {
      if (impl.core.Filtered(record)) continue;
      const std::size_t msg_len = record.message.size();
      if (msg_len > impl.core.message_limit()) {
        const std::size_t len = impl.write_used;
        (void)len;
        // 超长记录回退到通用缓冲路径：先冲出已缓存内容，再单独格式化追加。
        const int flush_rc = impl.FlushWriteLocked();
        if (flush_rc != 0) return flush_rc;
        std::size_t fmt_len = 0;
        const int fmt_rc = impl.core.FormatLocked(record, &fmt_len);
        if (fmt_rc != 0) return fmt_rc;
        const std::size_t written = std::fwrite(impl.core.buffer().data(), 1, fmt_len, impl.file);
        if (written != fmt_len) return LastErrnoToUv();
        impl.size += fmt_len;
        continue;
      }
      const std::size_t len = msg_len + 1;
      if (impl.write_used + len > impl.write_buffer.size()) {
        const int flush_rc = impl.FlushWriteLocked();
        if (flush_rc != 0) return flush_rc;
      }
      if (len <= impl.write_buffer.size()) {
        char* dst = impl.write_buffer.data() + impl.write_used;
        CopyBytesInline(dst, record.message.data(), msg_len);
        dst[msg_len] = '\n';
        impl.write_used += len;
        impl.size += len;
      } else {
        const int flush_rc = impl.FlushWriteLocked();
        if (flush_rc != 0) return flush_rc;
        std::size_t fmt_len = 0;
        const int fmt_rc = impl.core.FormatLocked(record, &fmt_len);
        if (fmt_rc != 0) return fmt_rc;
        const std::size_t written = std::fwrite(impl.core.buffer().data(), 1, fmt_len, impl.file);
        if (written != fmt_len) return LastErrnoToUv();
        impl.size += fmt_len;
      }
    }
    return 0;
  }
  const std::size_t max_record = impl.core.capacity();
  if (impl.batch_staging.size() < max_record) impl.batch_staging.resize(max_record);
  std::size_t used = 0;
  bool wrote_any = false;
  auto flush_staged = [&impl, &used]() -> int {
    if (used == 0) return 0;
    const std::size_t n = std::fwrite(impl.batch_staging.data(), 1, used, impl.file);
    if (n != used) return LastErrnoToUv();
    impl.size += used;
    used = 0;
    return 0;
  };
  for (const Record& record : records) {
    if (impl.core.Filtered(record)) continue;
    if (impl.batch_staging.size() - used < max_record) {
      impl.batch_staging.resize(used + max_record);
    }
    const std::size_t offset = used;
    std::size_t len = 0;
    const int fmt_rc = impl.core.FormatAtLocked(record, impl.batch_staging.data() + offset,
                                                impl.batch_staging.size() - offset, &len);
    if (fmt_rc != 0) {
      const int flush_rc = flush_staged();
      return flush_rc != 0 ? flush_rc : fmt_rc;
    }
    if (impl.options.rotate_bytes > 0 && impl.size + offset > 0 &&
        impl.size + offset + len > impl.options.rotate_bytes) {
      const int flush_rc = flush_staged();
      if (flush_rc != 0) return flush_rc;
      const int rot_rc = impl.RotateLocked();
      if (rot_rc != 0) return rot_rc;
      if (offset > 0) std::memmove(impl.batch_staging.data(), impl.batch_staging.data() + offset, len);
      used = len;
    } else {
      used = offset + len;
    }
    wrote_any = true;
  }
  const int flush_rc = flush_staged();
  if (flush_rc != 0) return flush_rc;
  if (wrote_any && impl.options.flush_each) std::fflush(impl.file);
  return 0;
}

void FileSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  std::lock_guard<SpinMutex> lock(impl_->mutex);
  if (impl_->file != nullptr) {
    (void)impl_->FlushWriteLocked();
    std::fflush(impl_->file);
  }
}

void FileSink::Close() noexcept {
  if (impl_ == nullptr) return;
  std::lock_guard<SpinMutex> lock(impl_->mutex);
  impl_->CloseFileLocked();
  impl_->closed = true;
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
// AsyncSink
// ---------------------------------------------------------------------------
struct AsyncSink::Impl {
  static constexpr std::size_t kChunk = 32;
  static constexpr std::size_t kMaxFastProducers = 64;
  static constexpr std::size_t kFastRingMax = 4096;
  static constexpr std::size_t kFastBatch = 64;
  // 后台线程休眠后，累计到该数量的待处理记录才唤醒一次，摊销唤醒开销；
  // Flush/Close/慢路径/超时都会提前唤醒，避免稀疏日志长时间滞留。
  static constexpr std::size_t kWakeBatch = 256;
  struct Chunk {
    std::unique_ptr<StoredRecord[]> records{new StoredRecord[kChunk]};
    std::size_t begin = 0;
    std::size_t end = 0;
    std::size_t count() const noexcept { return end - begin; }
  };

  // 每个写入线程独占一个无锁 SPSC 环（生产者只写 tail/槽位，后台线程只写 head），
  // 消除所有生产者共享同一把互斥锁/worker 抢锁导致的缓存行往返；槽位跨轮复用，
  // 字符串容量在首轮后保留，稳态零堆分配。
  struct alignas(64) FastProducer {
    Impl* owner = nullptr;
    std::unique_ptr<StoredRecord[]> ring;
    std::size_t ring_capacity = 0;
    std::size_t mask = 0;
    alignas(64) std::atomic<std::uint64_t> tail{0};
    // 生产者线程独占的 head 缓存：热路径无需每写一条就读 worker 的 head，
    // 避免 worker 每批写 head 引起的缓存行往返；仅在按缓存值判定环满时才刷新。
    std::uint64_t cached_head = 0;
    alignas(64) std::atomic<std::uint64_t> head{0};
    std::atomic<std::uint64_t> dropped{0};
    std::uint64_t notified_head = 0;  // worker 独占：上一次唤醒空间等待者的 head

    FastProducer(Impl* o, std::size_t cap)
        : owner(o), ring(new StoredRecord[cap]), ring_capacity(cap), mask(cap - 1) {}
  };

  static std::uint64_t NextSinkId() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
  }

  std::shared_ptr<Sink> inner;
  Options options;
  std::thread worker;
  mutable std::mutex mutex;
  std::condition_variable work_cv;
  std::condition_variable space_cv;
  std::condition_variable idle_cv;
  // 分块队列（慢路径：小容量/丢弃策略/超线程数回退）。
  std::deque<std::unique_ptr<Chunk>> chunks;
  std::unique_ptr<Chunk> write_chunk;
  std::vector<std::unique_ptr<Chunk>> chunk_pool;
  std::size_t queued = 0;
  std::uint64_t enqueued = 0;
  std::uint64_t dropped = 0;
  std::uint64_t written = 0;
  std::uint64_t failed = 0;
  std::atomic<bool> closed{false};
  bool in_flight = false;
  bool worker_sleeping = false;
  std::atomic<std::uint64_t> pushed{0};
  std::atomic<std::uint64_t> slow_queued{0};
  std::uint32_t space_waiters = 0;
  std::atomic<std::uint32_t> idle_waiters{0};

  // 无锁快路径。
  bool fast_enabled = false;
  std::uint64_t id = 0;
  std::size_t fast_ring_cap = 0;
  std::mutex producers_mutex;
  std::array<FastProducer*, kMaxFastProducers> producers{};
  std::atomic<std::size_t> producer_count{0};
  std::vector<std::unique_ptr<FastProducer>> producer_storage;
  std::atomic<bool> fast_sleeping{false};
  std::atomic<std::uint32_t> fast_space_waiters{0};
  std::atomic<std::uint64_t> failed_fast{0};
  FileSink* inner_file = nullptr;
  FlatFileSink* inner_flat = nullptr;

  Impl(std::shared_ptr<Sink> sink, Options o)
      : inner(std::move(sink)), options(o), id(NextSinkId()) {
    inner_flat = dynamic_cast<FlatFileSink*>(inner.get());
    inner_file = inner_flat == nullptr ? dynamic_cast<FileSink*>(inner.get()) : nullptr;
    if (o.overflow == Overflow::kBlock && o.capacity >= 1024) {
      fast_enabled = true;
      std::size_t cap = 1;
      const std::size_t want = std::min<std::size_t>(o.capacity, kFastRingMax);
      while (cap * 2 <= want) cap *= 2;
      fast_ring_cap = cap;
    }
  }

  FastProducer* AcquireFastProducer() noexcept {
    if (!fast_enabled) return nullptr;
    std::lock_guard<std::mutex> lock(producers_mutex);
    if (producer_storage.size() >= kMaxFastProducers) return nullptr;
    auto p = std::make_unique<FastProducer>(this, fast_ring_cap);
    FastProducer* raw = p.get();
    producer_storage.push_back(std::move(p));
    const std::size_t idx = producer_storage.size() - 1;
    producers[idx] = raw;
    producer_count.store(idx + 1, std::memory_order_release);
    return raw;
  }

  bool FastPendingAtLeast(std::size_t threshold) const noexcept {
    std::size_t total = 0;
    const std::size_t n = producer_count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i) {
      FastProducer* p = producers[i];
      const std::uint64_t tail = p->tail.load(std::memory_order_acquire);
      const std::uint64_t head = p->head.load(std::memory_order_acquire);
      total += static_cast<std::size_t>(tail - head);
      if (total >= threshold) return true;
    }
    return total >= threshold;
  }

  bool FastHasData() const noexcept {
    const std::size_t n = producer_count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i) {
      FastProducer* p = producers[i];
      if (p->tail.load(std::memory_order_acquire) != p->head.load(std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  bool has_data_locked() const noexcept {
    return !chunks.empty() || (write_chunk != nullptr && write_chunk->count() > 0);
  }
  bool empty_locked() const noexcept { return !has_data_locked(); }

  static void ClearRecordForReuse(StoredRecord& r) noexcept {
    r.tag.clear();
    r.message.clear();
    r.process_name.clear();
    r.file.clear();
    r.function.clear();
    r.logger_name.clear();
    r.service_name.clear();
    r.env.clear();
    r.host.clear();
    r.span_id.clear();
    r.parent_span_id.clear();
    r.request_id.clear();
    r.node_id.clear();
    r.fields.clear();
  }

  void ReleaseChunk(Chunk& chunk) noexcept {
    for (std::size_t i = chunk.begin; i < chunk.end; ++i) {
      ClearRecordForReuse(chunk.records[i]);
    }
    chunk.begin = chunk.end = 0;
  }

  std::unique_ptr<Chunk> AcquireChunkLocked() {
    if (!chunk_pool.empty()) {
      auto chunk = std::move(chunk_pool.back());
      chunk_pool.pop_back();
      return chunk;
    }
    return std::make_unique<Chunk>();
  }

  std::size_t ProcessStoredBatch(StoredRecord* arr, std::size_t count,
                                 std::vector<Record>& records,
                                 std::vector<std::vector<FieldValue>>& views_store,
                                 std::vector<FieldValue>& single_views) noexcept {
    std::size_t fail_count = 0;
    if (inner_flat != nullptr || inner_file != nullptr) {
      records.clear();
      views_store.clear();
      views_store.resize(count);
      for (std::size_t i = 0; i < count; ++i) {
        records.push_back(ViewStored(arr[i], &views_store[i]));
      }
      const std::span<const Record> batch(records.data(), records.size());
      const int rc = inner_flat != nullptr ? inner_flat->WriteBatch(batch)
                                           : inner_file->WriteBatch(batch);
      if (rc != 0) fail_count = count;
    } else {
      for (std::size_t i = 0; i < count; ++i) {
        single_views.clear();
        const Record record = ViewStored(arr[i], &single_views);
        const int rc = inner != nullptr ? inner->Write(record) : UV_EINVAL;
        if (rc != 0) ++fail_count;
      }
    }
    return fail_count;
  }

  static inline void CpuRelax() noexcept {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
  }

  int FastPush(FastProducer* p, const Record& record) noexcept {
    const std::uint64_t tail = p->tail.load(std::memory_order_relaxed);
    if (tail - p->cached_head >= p->ring_capacity) {
      p->cached_head = p->head.load(std::memory_order_acquire);
      if (tail - p->cached_head >= p->ring_capacity) {
        const bool has_timeout = options.block_timeout_ms > 0;
        const auto deadline = has_timeout
                                  ? std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(options.block_timeout_ms)
                                  : std::chrono::steady_clock::time_point{};
        std::uint32_t spins = 0;
        while (tail - p->cached_head >= p->ring_capacity && spins < 64) {
          if (closed.load(std::memory_order_acquire)) return UV_ECANCELED;
          if (has_timeout && std::chrono::steady_clock::now() >= deadline) {
            p->dropped.fetch_add(1, std::memory_order_relaxed);
            return 0;
          }
          ++spins;
          CpuRelax();
          p->cached_head = p->head.load(std::memory_order_acquire);
        }
        if (tail - p->cached_head >= p->ring_capacity) {
          std::unique_lock<std::mutex> lock(mutex);
          fast_space_waiters.fetch_add(1, std::memory_order_relaxed);
          for (;;) {
            p->cached_head = p->head.load(std::memory_order_acquire);
            if (tail - p->cached_head < p->ring_capacity) break;
            if (closed.load(std::memory_order_acquire)) {
              fast_space_waiters.fetch_sub(1, std::memory_order_relaxed);
              return UV_ECANCELED;
            }
            if (has_timeout && std::chrono::steady_clock::now() >= deadline) {
              fast_space_waiters.fetch_sub(1, std::memory_order_relaxed);
              p->dropped.fetch_add(1, std::memory_order_relaxed);
              return 0;
            }
            space_cv.wait(lock);
          }
          fast_space_waiters.fetch_sub(1, std::memory_order_relaxed);
        }
      }
    }
    CopyRecordInto(record, p->ring[tail & p->mask]);
    p->tail.store(tail + 1, std::memory_order_release);
    if (fast_sleeping.load(std::memory_order_relaxed)) {
      // 后台线程休眠时累计到阈值再唤醒一次；休眠期间 head 不变，读取 head 是
      // 生产者本地的独占缓存行，成本极低。
      const std::uint64_t new_tail = tail + 1;
      if (new_tail - p->head.load(std::memory_order_acquire) >= kWakeBatch) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fast_sleeping.load(std::memory_order_relaxed)) {
          fast_sleeping.store(false, std::memory_order_relaxed);
          work_cv.notify_one();
        }
      }
    }
    return 0;
  }

  void Run() noexcept {
    std::vector<Record> records;
    records.reserve(kFastBatch);
    std::vector<std::vector<FieldValue>> views_store;
    views_store.reserve(kFastBatch);
    std::vector<FieldValue> single_views;
    single_views.reserve(16);
    std::uint64_t failed_fast_local = 0;
    for (;;) {
      bool did_work = false;
      std::size_t last_batch_items = 0;
      // 1) 排空所有快路径生产者的 SPSC 环（每轮每个生产者最多取 64 条）。
      const std::size_t pc = producer_count.load(std::memory_order_acquire);
      for (std::size_t i = 0; i < pc; ++i) {
        FastProducer* p = producers[i];
        const std::uint64_t head = p->head.load(std::memory_order_relaxed);
        const std::uint64_t tail = p->tail.load(std::memory_order_acquire);
        if (tail == head) continue;
        const std::size_t n = static_cast<std::size_t>(
            std::min<std::uint64_t>(tail - head, kFastBatch));
        const std::size_t start = static_cast<std::size_t>(head & p->mask);
        const std::size_t first = std::min(n, p->ring_capacity - start);
        std::size_t fails = 0;
        if (inner_flat != nullptr || inner_file != nullptr) {
          // 合并跨环尾的连续段，避免拆成两次 WriteBatch。
          records.clear();
          views_store.clear();
          views_store.resize(n);
          for (std::size_t k = 0; k < n; ++k) {
            records.push_back(ViewStored(p->ring[(start + k) & p->mask], &views_store[k]));
          }
          const std::span<const Record> batch(records.data(), records.size());
          const int rc = inner_flat != nullptr ? inner_flat->WriteBatch(batch)
                                               : inner_file->WriteBatch(batch);
          if (rc != 0) fails = n;
        } else {
          (void)first;
          for (std::size_t k = 0; k < n; ++k) {
            single_views.clear();
            const Record record = ViewStored(p->ring[(start + k) & p->mask], &single_views);
            const int rc = inner != nullptr ? inner->Write(record) : UV_EINVAL;
            if (rc != 0) ++fails;
          }
        }
        if (fails != 0) failed_fast_local += fails;
        last_batch_items += n;
        p->head.store(head + n, std::memory_order_release);
        if (fast_space_waiters.load(std::memory_order_acquire) > 0) {
          std::lock_guard<std::mutex> lock(mutex);
          if (fast_space_waiters.load(std::memory_order_relaxed) > 0 &&
              head + n - p->notified_head >= p->ring_capacity / 2) {
            p->notified_head = head + n;
            space_cv.notify_all();
          }
        }
        did_work = true;
      }
      // 2) 慢路径队列：只有存在待处理记录时才去碰互斥锁。
      if (slow_queued.load(std::memory_order_acquire) > 0) {
        std::unique_ptr<Chunk> work;
        std::size_t count = 0;
        {
          std::unique_lock<std::mutex> lock(mutex);
          if (!chunks.empty()) {
            work = std::move(chunks.front());
            chunks.pop_front();
          } else if (write_chunk != nullptr && write_chunk->count() > 0) {
            work = std::move(write_chunk);
          }
          if (work != nullptr) {
            count = work->count();
            queued -= count;
            slow_queued.store(queued, std::memory_order_release);
            in_flight = true;
            did_work = true;
          }
          if (space_waiters > 0) space_cv.notify_all();
        }
        if (work != nullptr) {
          const std::size_t ok_count = count;
          const std::size_t fail_count = ProcessStoredBatch(
              work->records.get() + work->begin, count, records, views_store, single_views);
          // 逐条处理时失败数可能少于 count；再按是否回退精确统计。
          ReleaseChunk(*work);
          bool recycle = false;
          {
            std::lock_guard<std::mutex> lock(mutex);
            in_flight = false;
            // ProcessStoredBatch 返回失败条数（File/Flat 批量失败时整批算失败）。
            written += (fail_count > ok_count ? 0 : ok_count - fail_count);
            failed += fail_count;
            if (chunk_pool.size() < 64) {
              chunk_pool.push_back(std::move(work));
              recycle = true;
            }
            if (empty_locked() && idle_waiters > 0) idle_cv.notify_all();
          }
          if (!recycle) work.reset();
        }
      }
      if (failed_fast_local != 0) {
        failed_fast.store(failed_fast_local, std::memory_order_relaxed);
      }
      if (did_work) {
        // Flush 等待者存在且此刻已经清空时通知（正常写入路径该原子为 0，几乎零开销）。
        if (idle_waiters.load(std::memory_order_relaxed) > 0 && slow_queued.load(std::memory_order_relaxed) == 0 &&
            !FastHasData()) {
          std::lock_guard<std::mutex> lock(mutex);
          if (idle_waiters.load(std::memory_order_relaxed) > 0 && empty_locked() && !in_flight && !FastHasData()) {
            idle_cv.notify_all();
          }
        }
        continue;
      }
      if (closed.load(std::memory_order_acquire)) {
        // 关闭前已通过上面的分支处理完所有快/慢队列数据。
        return;
      }
      // 3) 空闲等待：不做忙轮询/退避自旋；直接持锁休眠，累到 kWakeBatch 或
      // Flush/Close/慢路径/1ms 超时才被唤醒，避免与生产者争用缓存行。
      {
        std::unique_lock<std::mutex> lock(mutex);
        worker_sleeping = true;
        fast_sleeping.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        auto pred = [this] {
          return closed.load(std::memory_order_acquire) || has_data_locked() ||
                 slow_queued.load(std::memory_order_acquire) > 0 ||
                 idle_waiters.load(std::memory_order_acquire) > 0 ||
                 FastPendingAtLeast(kWakeBatch);
        };
        if (pred()) {
          worker_sleeping = false;
          fast_sleeping.store(false, std::memory_order_release);
          continue;
        }
        work_cv.wait_for(lock, std::chrono::milliseconds(1), pred);
        worker_sleeping = false;
        fast_sleeping.store(false, std::memory_order_release);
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
  Impl* impl = impl_.get();
  if (impl->closed.load(std::memory_order_acquire)) return UV_ECANCELED;
  if (impl->fast_enabled) {
    struct FastCache {
      const Impl* impl = nullptr;
      std::uint64_t id = 0;
      Impl::FastProducer* producer = nullptr;
    };
    thread_local FastCache cache;
    Impl::FastProducer* fp = nullptr;
    if (cache.impl == impl && cache.id == impl->id) {
      fp = cache.producer;
    } else {
      fp = impl->AcquireFastProducer();
      cache.impl = impl;
      cache.id = impl->id;
      cache.producer = fp;
    }
    if (fp != nullptr) {
      return impl->FastPush(fp, record);
    }
  }
  bool wake_worker = false;
  {
    std::unique_lock<std::mutex> lock(impl->mutex);
    if (impl->closed.load(std::memory_order_acquire)) return UV_ECANCELED;
    while (impl->queued >= impl->options.capacity) {
      switch (impl->options.overflow) {
        case Overflow::kDropNewest:
          ++impl->dropped;
          return 0;
        case Overflow::kDropOldest: {
          ++impl->dropped;
          bool dropped_one = false;
          while (!impl->chunks.empty()) {
            auto& front = impl->chunks.front();
            if (front->begin < front->end) {
              Impl::ClearRecordForReuse(front->records[front->begin]);
              ++front->begin;
              --impl->queued;
              dropped_one = true;
              if (front->begin == front->end) {
                impl->chunks.pop_front();
              }
              break;
            }
            impl->chunks.pop_front();
          }
          if (!dropped_one && impl->write_chunk != nullptr && impl->write_chunk->count() > 0) {
            Impl::ClearRecordForReuse(impl->write_chunk->records[impl->write_chunk->begin]);
            ++impl->write_chunk->begin;
            --impl->queued;
            dropped_one = true;
            if (impl->write_chunk->begin == impl->write_chunk->end) {
              impl->write_chunk->begin = impl->write_chunk->end = 0;
            }
          }
          (void)dropped_one;
          break;
        }
        case Overflow::kBlock: {
          ++impl->space_waiters;
          if (impl->options.block_timeout_ms == 0) {
            impl->space_cv.wait(lock, [this, impl] {
              return impl->closed.load(std::memory_order_acquire) ||
                     impl->queued < impl->options.capacity;
            });
          } else {
            impl->space_cv.wait_for(lock, std::chrono::milliseconds(impl->options.block_timeout_ms),
                                    [this, impl] {
                                      return impl->closed.load(std::memory_order_acquire) ||
                                             impl->queued < impl->options.capacity;
                                    });
          }
          --impl->space_waiters;
          if (impl->closed.load(std::memory_order_acquire)) return UV_ECANCELED;
          if (impl->queued >= impl->options.capacity) {
            ++impl->dropped;
            return 0;
          }
          break;
        }
      }
      if (impl->options.overflow != Overflow::kBlock ||
          impl->queued < impl->options.capacity) {
        break;
      }
    }
    if (impl->write_chunk == nullptr) {
      impl->write_chunk = impl->AcquireChunkLocked();
    } else if (impl->write_chunk->end == Impl::kChunk) {
      impl->chunks.push_back(std::move(impl->write_chunk));
      impl->write_chunk = impl->AcquireChunkLocked();
    }
    Impl::Chunk& chunk = *impl->write_chunk;
    CopyRecordInto(record, chunk.records[chunk.end]);
    ++chunk.end;
    ++impl->queued;
    ++impl->enqueued;
    impl->slow_queued.store(impl->queued, std::memory_order_release);
    impl->pushed.store(impl->enqueued, std::memory_order_release);
    wake_worker = impl->worker_sleeping;
    if (wake_worker) impl->worker_sleeping = false;
  }
  if (wake_worker) impl->work_cv.notify_one();
  return 0;
}

namespace {
void FlushWrappedSink(Sink* sink) noexcept {
  if (sink == nullptr) return;
  if (auto* file = dynamic_cast<FileSink*>(sink)) file->Flush();
  else if (auto* console = dynamic_cast<ConsoleSink*>(sink)) console->Flush();
  else if (auto* flat = dynamic_cast<FlatFileSink*>(sink)) flat->Flush();
  else if (auto* mmap = dynamic_cast<MmapSink*>(sink)) (void)mmap->Flush();
  else if (auto* multi = dynamic_cast<MultiSink*>(sink)) multi->Flush();
  else if (auto* async = dynamic_cast<AsyncSink*>(sink)) async->Flush();
  else if (auto* router = dynamic_cast<RouterSink*>(sink)) router->Flush();
}
}  // namespace

void AsyncSink::Flush() noexcept {
  if (impl_ == nullptr) return;
  Impl* impl = impl_.get();
  {
    std::unique_lock<std::mutex> lock(impl->mutex);
    ++impl->idle_waiters;
    impl->work_cv.notify_all();
    impl->idle_cv.wait(lock, [impl] {
      return impl->empty_locked() && !impl->in_flight && !impl->FastHasData();
    });
    --impl->idle_waiters;
  }
  FlushWrappedSink(impl->inner.get());
}

void AsyncSink::Close() noexcept {
  if (impl_ == nullptr) return;
  Impl* impl = impl_.get();
  {
    std::lock_guard<std::mutex> lock(impl->mutex);
    impl->closed.store(true, std::memory_order_release);
  }
  impl->fast_sleeping.store(false, std::memory_order_relaxed);
  impl->work_cv.notify_all();
  impl->space_cv.notify_all();
  if (impl->worker.joinable()) impl->worker.join();
}

AsyncSink::AsyncStats AsyncSink::stats() const noexcept {
  AsyncStats out;
  if (impl_ == nullptr) return out;
  Impl* impl = impl_.get();
  {
    std::lock_guard<std::mutex> lock(impl->mutex);
    out.enqueued = impl->enqueued;
    out.dropped = impl->dropped;
    out.written = impl->written;
    out.failed = impl->failed;
    out.queue_depth = impl->queued;
  }
  const std::size_t pc = impl->producer_count.load(std::memory_order_acquire);
  std::uint64_t fast_enqueued = 0;
  std::uint64_t fast_head = 0;
  std::uint64_t fast_dropped = 0;
  for (std::size_t i = 0; i < pc; ++i) {
    Impl::FastProducer* p = impl->producers[i];
    const std::uint64_t tail = p->tail.load(std::memory_order_acquire);
    const std::uint64_t head = p->head.load(std::memory_order_acquire);
    fast_enqueued += tail;
    fast_head += head;
    fast_dropped += p->dropped.load(std::memory_order_relaxed);
    out.queue_depth += static_cast<std::size_t>(tail - head);
  }
  const std::uint64_t fast_failed = impl->failed_fast.load(std::memory_order_relaxed);
  out.enqueued += fast_enqueued;
  out.dropped += fast_dropped;
  out.failed += fast_failed;
  out.written += fast_head >= fast_failed ? fast_head - fast_failed : 0;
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
