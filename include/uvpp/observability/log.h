// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/trace.h>

#include <atomic>
#include <charconv>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace uvpp {
namespace log {

/// 日志级别（与常见日志库的递增顺序一致）。
enum class Level : int {
  kTrace = 0,
  kDebug = 1,
  kInfo = 2,
  kWarn = 3,
  kError = 4,
  kFatal = 5,
};

UVPP_API const char* LevelName(Level level) noexcept;
/// 单字母级别（I/W/E/F...），用于 glog 风格模板。
UVPP_API const char* LevelShortName(Level level) noexcept;
/// OpenTelemetry SeverityNumber 映射（TRACE=1/DEBUG=5/INFO=9/WARN=13/ERROR=17/FATAL=21）。
UVPP_API int SeverityNumber(Level level) noexcept;
UVPP_API std::string_view ProcessName() noexcept;

/// 记录时间戳所用的时钟源（与输出格式的 `TimestampPrecision` 无关）。
///
/// `kCoarse`（默认）使用内核粗粒度时钟（POSIX 上 `CLOCK_REALTIME_COARSE`），
/// 实测约 6 ns/次，精度为一个内核 tick（通常 1 ms），与毫秒级时间戳输出匹配；
/// `kPrecise` 使用 `std::chrono::system_clock`（通常走 vDSO，约 20 ns/次，
/// 但在未启用 vDSO 的虚拟化环境中实测可达 1.2 µs/次）。
///
/// 进程级设置，对之后产生的记录生效；多线程调用安全。
enum class ClockSource : std::uint8_t {
  kCoarse = 0,  ///< 粗粒度时钟，成本最低。
  kPrecise = 1, ///< 精确时钟。
};

UVPP_API void SetClockSource(ClockSource source) noexcept;
UVPP_API ClockSource GetClockSource() noexcept;

/// 结构化字段值类型。
enum class ValueKind : std::uint8_t {
  kString = 0,
  kInt,
  kUint,
  kDouble,
  kBool,
  kErrorCode,
  kTimeNs,
};

/// 一条日志上的只读字段视图；`text` 在 `Sink::Write` 同步调用期间有效。
struct FieldValue {
  std::string_view key;
  ValueKind kind = ValueKind::kString;
  std::string_view text;
  std::int64_t i64 = 0;
  std::uint64_t u64 = 0;
  double f64 = 0.0;
  bool b = false;
};

/// 自持字段（用于 LogContext / StoredRecord）。
struct OwnedFieldValue {
  std::string key;
  ValueKind kind = ValueKind::kString;
  std::string text;
  std::int64_t i64 = 0;
  std::uint64_t u64 = 0;
  double f64 = 0.0;
  bool b = false;
};

/// 源码位置；由 `UVPP_LOG_*` 宏在调用点捕获。
struct SourceLocation {
  const char* file = nullptr;
  std::uint32_t line = 0;
  const char* function = nullptr;
};

/// 构造结构化字段的零样板入口：`logger.Info("net", "dial failed", Field("host", host),
/// Field("errno", err));`。字段只在下一次同步 `Sink::Write` 期间被引用，不分配内存。
inline FieldValue Field(std::string_view key, std::string_view value) noexcept {
  FieldValue f;
  f.key = key;
  f.kind = ValueKind::kString;
  f.text = value;
  return f;
}
inline FieldValue Field(std::string_view key, const char* value) noexcept {
  return Field(key, value == nullptr ? std::string_view{} : std::string_view(value));
}
inline FieldValue Field(std::string_view key, const std::string& value) noexcept {
  return Field(key, std::string_view(value));
}
inline FieldValue Field(std::string_view key, bool value) noexcept {
  FieldValue f;
  f.key = key;
  f.kind = ValueKind::kBool;
  f.b = value;
  return f;
}
template <class T, std::enable_if_t<std::is_integral_v<T> &&
                                        !std::is_same_v<std::remove_cv_t<T>, bool> &&
                                        !std::is_same_v<std::remove_cv_t<T>, char>, int> = 0>
inline FieldValue Field(std::string_view key, T value) noexcept {
  FieldValue f;
  f.key = key;
  if constexpr (std::is_signed_v<T>) {
    f.kind = ValueKind::kInt;
    f.i64 = static_cast<std::int64_t>(value);
  } else {
    f.kind = ValueKind::kUint;
    f.u64 = static_cast<std::uint64_t>(value);
  }
  return f;
}
template <class T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
inline FieldValue Field(std::string_view key, T value) noexcept {
  FieldValue f;
  f.key = key;
  f.kind = ValueKind::kDouble;
  f.f64 = static_cast<double>(value);
  return f;
}
inline FieldValue Field(std::string_view key, std::error_code ec) noexcept {
  FieldValue f;
  f.key = key;
  f.kind = ValueKind::kErrorCode;
  f.i64 = ec.value();
  f.text = std::string_view{};
  return f;
}
template <class K, class V>
inline FieldValue Field(const std::pair<K, V>& kv) noexcept {
  return Field(std::string_view(kv.first), kv.second);
}
namespace detail {
inline FieldValue ToField(const FieldValue& value) noexcept { return value; }
inline FieldValue ToField(FieldValue&& value) noexcept { return value; }
template <class K, class V>
inline FieldValue ToField(const std::pair<K, V>& kv) noexcept {
  return Field(std::string_view(kv.first), kv.second);
}
struct FieldTag {};
}  // namespace detail

/// 一条日志记录。`tag`/`message`/`fields` 只在 `Sink::Write` 同步调用期间有效，
/// Sink 若需异步保存必须自行拷贝（见 `CopyRecord`）。
struct Record {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;  ///< Unix epoch 纳秒
  std::uint64_t thread_id = 0;
  const char* tag = nullptr;
  std::string_view message;

  // v5.3 追加字段（全部有默认值，不破坏旧调用）
  std::uint32_t process_id = 0;
  /// 进程级稳定身份（如 "main" / "worker"），跨重启不变；与 PID 不同，可安全用于文件名/路由。
  std::string_view process_name;
  std::uint64_t coroutine_id = 0;
  SourceLocation source{};
  std::string_view logger_name;
  std::string_view service_name;
  std::string_view env;
  std::string_view host;
  trace::TraceId trace_id{};
  std::string_view span_id;
  std::string_view parent_span_id;
  std::string_view request_id;
  std::string_view node_id;
  int error_code = 0;
  std::span<const FieldValue> fields;
};

class Logger;
class Sink;

namespace detail {
#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
#define UVPP_LOG_TLS __attribute__((tls_model("initial-exec")))
#else
#define UVPP_LOG_TLS
#endif
#if defined(__GNUC__) || defined(__clang__)
#define UVPP_LOG_HIDDEN __attribute__((visibility("hidden")))
#else
#define UVPP_LOG_HIDDEN
#endif
inline constexpr int kFastFallback = -2147483647;
inline constexpr int kLogCompiledOut = 0;
inline constexpr unsigned char kFastNone = 0;
inline constexpr unsigned char kFastFile = 1;
inline constexpr unsigned char kFastConsole = 2;
inline constexpr unsigned char kFastRouter = 3;

inline UVPP_LOG_TLS thread_local std::uint32_t g_fast_thread_id = 0xffffffffu;
inline std::atomic<std::uint32_t> g_fast_thread_seq{0};
inline std::uint32_t FastThreadIndex() noexcept {
  std::uint32_t id = g_fast_thread_id;
  if (__builtin_expect(id == 0xffffffffu, 0)) {
    id = g_fast_thread_seq.fetch_add(1, std::memory_order_relaxed);
    g_fast_thread_id = id;
  }
  return id;
}

struct FastSpinMutex {
  std::atomic_flag flag = ATOMIC_FLAG_INIT;
  inline bool try_lock() noexcept { return !flag.test_and_set(std::memory_order_acquire); }
  inline void lock() noexcept {
    std::uint32_t spins = 0;
    while (flag.test_and_set(std::memory_order_acquire)) {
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
  inline void unlock() noexcept { flag.clear(std::memory_order_release); }
};

struct FastFileSlot {
  std::atomic<char*> map{nullptr};
  std::atomic<std::uint64_t> pos{0};
  /// 已确认落到最终 .log 的逻辑位置（WAL 模式下 = 已 pwrite 出去的那一段起点+长度）。
  /// `pos - committed` 就是"受理了但还没进文件"的字节数，即 Stats::pending_bytes 的来源。
  std::atomic<std::uint64_t> committed{0};
  std::atomic<std::uint64_t> written{0};
  std::atomic<std::uint64_t> failed{0};
  std::atomic<int> fd{-1};
  FastSpinMutex io_lock;
  char* wal = nullptr;
  std::size_t wal_cap = 0;
  std::size_t wal_len = 0;
  std::uint64_t wal_base = 0;
  std::uint64_t wal_flushed = 0;
  bool has_file = false;
};
static constexpr std::size_t kFastWalHeaderBytes = 32;
struct FastWalHeader {
  std::uint64_t magic;
  std::uint64_t base;
  std::uint64_t valid_end;
};

struct FastRouterCtx {
  void* impl = nullptr;
};

struct FastFileCtx {
  void* impl = nullptr;
  std::atomic<FastFileSlot*>* slots = nullptr;
  std::uint64_t file_bytes = 0;
  std::size_t max_message = 0;
  std::size_t format_cap = 0;
  int min_level = 0;
  bool tags_empty = true;
  bool message_only = false;
  /// 默认文本模板（`{timestamp} [{level}] [{tag}] {message}`）可以在头文件里内联渲染，
  /// 省掉每条一次跨 TU 的函数指针调用与 `Writer` 的多段容量检查。
  bool inline_text = false;
  bool utc = false;
  bool direct_mmap = false;
  bool inline_direct = false;
  std::uint64_t cookie = 0;
  void* formatter = nullptr;
  int (*format_record)(void* formatter, const Record& record, char* out,
                       std::size_t cap, std::size_t* written) noexcept = nullptr;
  int (*format_default_fast)(void* formatter, Level level, std::uint64_t timestamp_ns,
                             std::string_view tag, std::string_view message,
                             char* out, std::size_t cap,
                             std::size_t* written) noexcept = nullptr;
};

struct alignas(64) FastStatSlot {
  Logger* owner = nullptr;
  std::atomic<bool> alive{true};
  std::atomic<std::uint64_t> written{0};
  std::atomic<std::uint64_t> failed{0};
};
struct LocalStatEntry {
  Logger* logger = nullptr;
  FastStatSlot* slot = nullptr;
};
inline UVPP_LOG_TLS thread_local LocalStatEntry g_local_stats[8];
UVPP_LOG_HIDDEN FastStatSlot* AllocateFastStatSlot(Logger* logger) noexcept;
inline FastStatSlot* SlotFor(Logger* logger) noexcept {
  FastStatSlot* first = g_local_stats[0].slot;
  if (__builtin_expect(first != nullptr && g_local_stats[0].logger == logger &&
                       first->alive.load(std::memory_order_relaxed), 1)) {
    return first;
  }
  for (int i = 1; i < 8; ++i) {
    FastStatSlot* s = g_local_stats[i].slot;
    if (s != nullptr && g_local_stats[i].logger == logger &&
        s->alive.load(std::memory_order_relaxed)) return s;
  }
  return AllocateFastStatSlot(logger);
}
inline void FastStatAdd(Logger* logger, bool ok) noexcept {
  FastStatSlot* slot = SlotFor(logger);
  if (ok) {
    slot->written.store(slot->written.load(std::memory_order_relaxed) + 1,
                        std::memory_order_relaxed);
  } else {
    slot->failed.store(slot->failed.load(std::memory_order_relaxed) + 1,
                       std::memory_order_relaxed);
  }
}
struct FastFileHotCache {
  std::uint64_t cookie = 0;
  const FastFileCtx* ctx = nullptr;
  FastFileSlot* fs = nullptr;
  FastStatSlot* stat = nullptr;
  Logger* logger = nullptr;
  char* wal = nullptr;
  char* map = nullptr;
  FastWalHeader* header = nullptr;
  std::uint64_t pos = 0;
  std::uint64_t base = 0;
  std::uint64_t limit = 0;
  Sink* sink = nullptr;
  int logger_level = 0;
  int file_min_level = 0;
  std::size_t max_size = 0;
  /// 下次写入的预留字节数：等于最近一次成功写入的实际长度（含换行），
  /// 让“剩余空间够不够”按真实记录长度判断，而不是固定按 `format_cap`。
  std::size_t reserve = 0;
  bool ready = false;
};
inline UVPP_LOG_TLS thread_local FastFileHotCache g_fast_hot;
inline void FastFileHotInvalidate() noexcept { g_fast_hot.ctx = nullptr; g_fast_hot.ready = false; }

inline void FastWalStoreValidEnd(FastWalHeader* h, std::uint64_t v) noexcept {
#if defined(_MSC_VER)
  std::atomic_ref<std::uint64_t>(h->valid_end).store(v, std::memory_order_release);
#else
  __atomic_store_n(&h->valid_end, v, __ATOMIC_RELEASE);
#endif
}
inline UVPP_LOG_TLS thread_local std::uint32_t g_context_depth = 0;

/// 默认文本模板的秒级前缀缓存：`YYYY-MM-DD HH:MM:SS`（19 字节），跨秒或换时区时重算。
struct FastTextClock {
  std::uint64_t secs = ~std::uint64_t{0};
  bool utc = false;
  char prefix[24] = {};
  std::size_t len = 0;
};
inline UVPP_LOG_TLS thread_local FastTextClock g_fast_text_clock;

inline void FastPutTwo(char* d, unsigned v) noexcept {
  d[0] = static_cast<char>('0' + v / 10 % 10);
  d[1] = static_cast<char>('0' + v % 10);
}

inline void FastPutFour(char* d, unsigned v) noexcept {
  d[0] = static_cast<char>('0' + v / 1000 % 10);
  d[1] = static_cast<char>('0' + v / 100 % 10);
  d[2] = static_cast<char>('0' + v / 10 % 10);
  d[3] = static_cast<char>('0' + v % 10);
}

/// 渲染并缓存 "YYYY-MM-DD HH:MM:SS"；返回 0 表示取时间失败（调用方回落通用路径）。
inline std::size_t FastRefreshTextClock(std::uint64_t timestamp_ns, bool utc) noexcept {
  const std::uint64_t secs = timestamp_ns / 1000000000ULL;
  const std::time_t t = static_cast<std::time_t>(secs);
  std::tm tm{};
#if defined(_WIN32)
  const errno_t rc = utc ? ::gmtime_s(&tm, &t) : ::localtime_s(&tm, &t);
  if (rc != 0) return 0;
#else
  if ((utc ? ::gmtime_r(&t, &tm) : ::localtime_r(&t, &tm)) == nullptr) return 0;
#endif
  char b[24];
  std::size_t n = 0;
  FastPutFour(b + n, static_cast<unsigned>(tm.tm_year + 1900));
  n += 4;
  b[n++] = '-';
  FastPutTwo(b + n, static_cast<unsigned>(tm.tm_mon + 1));
  n += 2;
  b[n++] = '-';
  FastPutTwo(b + n, static_cast<unsigned>(tm.tm_mday));
  n += 2;
  b[n++] = ' ';
  FastPutTwo(b + n, static_cast<unsigned>(tm.tm_hour));
  n += 2;
  b[n++] = ':';
  FastPutTwo(b + n, static_cast<unsigned>(tm.tm_min));
  n += 2;
  b[n++] = ':';
  FastPutTwo(b + n, static_cast<unsigned>(tm.tm_sec));
  n += 2;
  FastTextClock& c = g_fast_text_clock;
  std::memcpy(c.prefix, b, n);
  c.len = n;
  c.secs = secs;
  c.utc = utc;
  return n;
}

/// 内联渲染默认文本记录（不含换行）：`YYYY-MM-DD HH:MM:SS.mmm [LEVEL] [tag] message`。
/// 返回写入字节数；0 表示放不下或取时间失败，调用方必须回落通用路径。
inline std::size_t FastInlineDefaultText(char* __restrict dst, std::size_t cap, Level level,
                                         std::uint64_t timestamp_ns, std::string_view tag,
                                         std::string_view message, bool utc) noexcept {
  static constexpr const char* kLevels[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"};
  static constexpr unsigned char kLevelLens[] = {5, 5, 4, 4, 5, 5};
  const int lv = static_cast<int>(level);
  if (__builtin_expect(lv < 0 || lv > 5, 0)) return 0;
  const unsigned lv_len = kLevelLens[lv];
  const std::size_t total = 23 + 2 + lv_len + 3 + tag.size() + 3 + message.size();
  if (__builtin_expect(total > cap, 0)) return 0;
  FastTextClock& c = g_fast_text_clock;
  if (__builtin_expect(c.secs != timestamp_ns / 1000000000ULL || c.utc != utc, 0)) {
    if (__builtin_expect(FastRefreshTextClock(timestamp_ns, utc) != 19, 0)) return 0;
  }
  char* p = dst;
  std::memcpy(p, c.prefix, 19);
  p += 19;
  *p++ = '.';
  const unsigned ms = static_cast<unsigned>(timestamp_ns % 1000000000ULL / 1000000ULL);
  *p++ = static_cast<char>('0' + ms / 100);
  *p++ = static_cast<char>('0' + ms / 10 % 10);
  *p++ = static_cast<char>('0' + ms % 10);
  *p++ = ' ';
  *p++ = '[';
  std::memcpy(p, kLevels[lv], lv_len);
  p += lv_len;
  *p++ = ']';
  *p++ = ' ';
  *p++ = '[';
  if (!tag.empty()) {
    std::memcpy(p, tag.data(), tag.size());
    p += tag.size();
  }
  *p++ = ']';
  *p++ = ' ';
  if (!message.empty()) {
    std::memcpy(p, message.data(), message.size());
    p += message.size();
  }
  return static_cast<std::size_t>(p - dst);
}

inline void FastCopyLine(char* __restrict dst, const char* __restrict src,
                         std::size_t n) noexcept {
  if (n >= 32) {
    if (n <= 32) {
      std::memcpy(dst, src, 16);
      std::memcpy(dst + 16, src + 16, 16);
      return;
    }
    if (n <= 64) {
      std::memcpy(dst, src, 32);
      std::memcpy(dst + n - 32, src + n - 32, 32);
      return;
    }
    std::size_t off = 0;
    for (; off + 64 <= n; off += 64) {
      std::memcpy(dst + off, src + off, 32);
      std::memcpy(dst + off + 32, src + off + 32, 32);
    }
    std::memcpy(dst + n - 64, src + n - 64, 32);
    std::memcpy(dst + n - 32, src + n - 32, 32);
    return;
  }
  if (n >= 16) {
    std::memcpy(dst, src, 16);
    std::memcpy(dst + n - 16, src + n - 16, 16);
    return;
  }
  if (n >= 8) {
    std::memcpy(dst, src, 8);
    std::memcpy(dst + n - 8, src + n - 8, 8);
    return;
  }
  if (n >= 4) {
    std::uint32_t a;
    std::memcpy(&a, src, 4); std::memcpy(dst, &a, 4);
    std::memcpy(&a, src + n - 4, 4); std::memcpy(dst + n - 4, &a, 4);
    return;
  }
  if (n >= 2) {
    std::uint16_t a;
    std::memcpy(&a, src, 2); std::memcpy(dst, &a, 2);
    std::memcpy(&a, src + n - 2, 2); std::memcpy(dst + n - 2, &a, 2);
    return;
  }
  if (n == 1) dst[0] = src[0];
}

UVPP_LOG_HIDDEN int FastWriteFileImpl(void*, Level, std::string_view, std::string_view,
                                    SourceLocation, bool) noexcept;
UVPP_LOG_HIDDEN int FastWriteConsoleImpl(void*, Level, std::string_view, std::string_view) noexcept;
UVPP_LOG_HIDDEN int FastRouterWriteImpl(void*, Level, std::string_view, std::string_view,
                                       SourceLocation, bool) noexcept;
UVPP_LOG_HIDDEN std::uint64_t FastNowNanos() noexcept;
UVPP_LOG_HIDDEN std::uint64_t FastCurrentThreadId() noexcept;
UVPP_LOG_HIDDEN std::uint32_t FastCurrentProcessId() noexcept;
UVPP_LOG_HIDDEN void RegisterFastSinkHook(Sink* sink, void* ctx, unsigned char kind) noexcept;
UVPP_LOG_HIDDEN void UnregisterFastSinkHook(Sink* sink) noexcept;

/// 上下文里的六个字符串（`LogContext` 定义在下方，这里先用视图结构避免前向依赖）。
struct FastContextRefs {
  std::string_view service;
  std::string_view env;
  std::string_view host;
  std::string_view request_id;
  std::string_view node_id;
  std::string_view logger_name;
};

/// 上下文版本号：`SetCurrentContext` / `ContextScope` 每次变更都会递增，
/// 供热路径判断"六个上下文字符串是否还是同一份"，避免每条日志重复拷贝 96 字节。
UVPP_LOG_HIDDEN std::uint64_t ContextGeneration() noexcept;

/// 每线程缓存的上下文视图：只有版本号变化时才重新填充。
struct FastContextRefsCache {
  FastContextRefs refs;
  std::uint64_t generation = ~std::uint64_t{0};
};

inline FastContextRefsCache& TlsContextRefsCache() noexcept {
  thread_local FastContextRefsCache cache;
  return cache;
}

/// 把一条日志直接格式化并写入目标 FileSink 的每线程 WAL/最终 mmap（无锁热路径）。
/// 由 Logger 直连与 RouterSink 分发共用：`slot` 是调用方私有的 TLS 缓存条目，
/// `stat` 为所属 Logger 的统计槽（路由分发时可传 nullptr）。
/// 返回 0 表示已写入或按级别过滤；`kFastFallback` 表示需回落通用路径（不改动任何状态）。
inline int FastFileFormatAt(
    FastFileHotCache* slot, const FastFileCtx* ctx, FastStatSlot* stat, Level level,
    std::string_view tag, std::string_view message, std::span<const FieldValue> fields,
    SourceLocation source, bool source_enabled,
    const FastContextRefs* log_ctx = nullptr) noexcept {
  if (__builtin_expect(ctx == nullptr || !ctx->tags_empty, 0)) return kFastFallback;
  if (static_cast<int>(level) < ctx->min_level) return 0;
  if (ctx->format_cap == 0) return kFastFallback;
  FastFileHotCache& hot = *slot;
  if (__builtin_expect(hot.ctx != ctx || hot.cookie != ctx->cookie || hot.fs == nullptr ||
                           hot.stat != stat || !hot.ready,
                       0)) {
    hot.ctx = nullptr;
    hot.ready = false;
    const std::uint32_t tid = FastThreadIndex();
    FastFileSlot* fs = tid < 256 ? ctx->slots[tid].load(std::memory_order_acquire) : nullptr;
    if (__builtin_expect(fs == nullptr, 0)) return kFastFallback;
    if (ctx->direct_mmap ? (fs->map.load(std::memory_order_relaxed) == nullptr ||
                            !ctx->inline_direct)
                         : (!fs->has_file || fs->wal == nullptr)) {
      return kFastFallback;
    }
    hot.cookie = ctx->cookie;
    hot.ctx = ctx;
    hot.fs = fs;
    hot.stat = stat;
    hot.wal = fs->wal;
    hot.map = fs->map.load(std::memory_order_relaxed);
    hot.base = fs->wal_base;
    hot.pos = fs->pos.load(std::memory_order_acquire);
    hot.header = fs->wal != nullptr
        ? reinterpret_cast<FastWalHeader*>(fs->wal + fs->wal_cap - kFastWalHeaderBytes)
        : nullptr;
    hot.file_min_level = ctx->min_level;
    hot.max_size = ctx->max_message < ctx->format_cap ? ctx->max_message
        : (ctx->format_cap > 0 ? ctx->format_cap - 1 : 0);
    std::uint64_t lim = ctx->file_bytes;
    if (!ctx->direct_mmap && fs->wal != nullptr) {
      const std::uint64_t wal_lim = hot.base + fs->wal_cap - kFastWalHeaderBytes;
      if (wal_lim < lim) lim = wal_lim;
    }
    hot.limit = lim;
    hot.reserve = ctx->format_cap;
    hot.ready = true;
  }
  auto publish = [&](std::uint64_t npos) noexcept {
    hot.pos = npos;
    hot.fs->pos.store(npos, std::memory_order_release);
    // 单条一次 `fetch_add` 代替 `load + add + store`（x86 上是一条 lock xadd，
    // 省掉一次额外的 load 与一次独立 store）。
    hot.fs->written.store(hot.fs->written.load(std::memory_order_relaxed) + 1,
                          std::memory_order_relaxed);
    if (hot.stat != nullptr) {
      hot.stat->written.store(hot.stat->written.load(std::memory_order_relaxed) + 1,
                              std::memory_order_relaxed);
    }
  };
  if (ctx->message_only && fields.empty()) {
    if (__builtin_expect(message.size() > hot.max_size, 0)) return kFastFallback;
    const std::size_t total = message.size() + 1;
    if (__builtin_expect(hot.pos + total <= hot.limit, 1)) {
      char* dst = ctx->direct_mmap ? (hot.map + hot.pos) : (hot.wal + (hot.pos - hot.base));
      FastCopyLine(dst, message.data(), message.size());
      dst[message.size()] = '\n';
      publish(hot.pos + total);
      return 0;
    }
    return kFastFallback;
  }
  // 预留量自适应：按“最近一次实际写入长度”而不是固定 `format_cap` 判断剩余空间。
  // 固定预留会让小记录也按 4 KB 占配额，WAL 尾部回落频率随记录变小而暴涨
  // （这正是此前“JSON 直写 WAL”实测 +45% 的原因）；改为自适应后回落频率与记录大小脱钩。
  if (__builtin_expect(hot.pos + hot.reserve > hot.limit, 0)) return kFastFallback;
  // 渲染容量夹到真实剩余空间：预留变小后 `format_cap` 可能超出 WAL 剩余，
  // 必须夹住，否则 formatter 会写过 WAL 头的边界。
  const std::uint64_t room = hot.limit - hot.pos;
  const std::size_t cap = room < ctx->format_cap ? static_cast<std::size_t>(room)
                                                 : ctx->format_cap;
  // `direct_mmap`（单次拷贝落盘）：直接格式化进最终 `.log` 的映射，`limit` 就是 `file_bytes`，
  // 既不碰 WAL 头、也不再有第 2 次 `pwrite` 把整块数据搬进目标文件。
  char* dst = ctx->direct_mmap ? (hot.map + hot.pos) : (hot.wal + (hot.pos - hot.base));
  std::size_t written = 0;
  int fmt_rc;
  // 默认模板不含结构化字段位（{kv}/{fields}），因此即使带字段也可直接快格式化，
  // 与通用路径输出一致（字段本来就不会出现在该模板里）。
  if (__builtin_expect(ctx->inline_text, 1)) {
    // 默认文本模板在头文件里内联渲染：省掉每条的跨 TU 函数指针调用与 `Writer` 的多段
    // 容量检查；渲染长度超过剩余配额时返回 0，按回落处理（保持“不写半行”）。
    const std::size_t n = FastInlineDefaultText(dst, cap, level, FastNowNanos(), tag, message,
                                                ctx->utc);
    if (__builtin_expect(n == 0, 0)) return kFastFallback;
    written = n;
    fmt_rc = 0;
  } else if (ctx->format_default_fast != nullptr) {
    fmt_rc = ctx->format_default_fast(ctx->formatter, level, FastNowNanos(), tag, message, dst,
                                      cap, &written);
  } else {
    if (ctx->format_record == nullptr) return kFastFallback;
    if (log_ctx == nullptr && trace::Current().valid()) return kFastFallback;
    Record rec;
    rec.level = level;
    rec.timestamp_ns = FastNowNanos();
    rec.thread_id = FastCurrentThreadId();
    rec.process_id = FastCurrentProcessId();
    rec.process_name = ProcessName();
    rec.tag = tag.data() == nullptr ? "" : tag.data();
    rec.message = message;
    rec.logger_name = std::string_view("uvpp");
    rec.fields = fields;
    if (source_enabled) rec.source = source;
    if (log_ctx != nullptr) {
      // 调用方已保证 trace 无效且上下文字段为空表：只覆盖上下文里的六个字符串。
      rec.service_name = log_ctx->service;
      rec.env = log_ctx->env;
      rec.host = log_ctx->host;
      rec.request_id = log_ctx->request_id;
      rec.node_id = log_ctx->node_id;
      if (!log_ctx->logger_name.empty()) rec.logger_name = log_ctx->logger_name;
    }
    fmt_rc = ctx->format_record(ctx->formatter, rec, dst, cap, &written);
  }
  if (__builtin_expect(fmt_rc == 0 && written + 1 <= cap, 1)) {
    dst[written] = '\n';
    hot.reserve = written + 1;
    publish(hot.pos + written + 1);
    return 0;
  }
  return kFastFallback;
}
}  // namespace detail

/// uvpp 统一日志出口回调接口：外部业务实现它即可替换日志后端，调用点不变。
/// `Write` 返回 0 表示成功；其他值按错误码计数并降级，不向业务传播异常。
class UVPP_API Sink {
 public:
  virtual ~Sink() = default;
  virtual int Write(const Record& record) noexcept = 0;
  /// 可选：刷出缓冲（文件/控制台/路由器等内置 Sink 已实现）；默认空操作。
  virtual void Flush() noexcept {}
  /// 模块/路由感知的级别预检查：默认只看 Sink 自身是否接受；内置 File/Console/Router
  /// 会结合自身 level、tag 前缀或模块路由最低级别判断，供宏在格式化/构造字段前跳过。
  virtual bool Enabled(Level level, std::string_view tag) const noexcept {
    (void)level;
    (void)tag;
    return true;
  }

 private:
  friend class Logger;
  friend void detail::RegisterFastSinkHook(Sink*, void*, unsigned char) noexcept;
  friend void detail::UnregisterFastSinkHook(Sink*) noexcept;
  friend int detail::FastRouterWriteImpl(void*, Level, std::string_view, std::string_view,
                                         SourceLocation, bool) noexcept;
  void* fast_ctx_ = nullptr;
  unsigned char fast_kind_ = 0;
};

struct Stats {
  std::uint64_t written = 0;   ///< 成功交给 Sink 的条数
  std::uint64_t filtered = 0;  ///< 低于级别被过滤的条数
  std::uint64_t no_sink = 0;   ///< 未安装 Sink 的条数
  std::uint64_t failed = 0;    ///< Sink 返回非 0 的条数
};

/// 作用域化日志上下文（MDC 风格）：trace/span/request/node 与自定义 KV。
/// `trace_id` 无效时自动跟随 `trace::Current()`；`span_id` 为空时跟随当前 SpanContext。
struct LogContext {
  trace::TraceId trace_id{};
  std::string span_id;
  std::string parent_span_id;
  std::string request_id;
  std::string node_id;
  std::string service_name;
  std::string env;
  std::string host;
  std::string logger_name;
  std::vector<OwnedFieldValue> fields;
};

/// 当前线程/协程上下文；未设置时返回空的静态上下文。
UVPP_API const LogContext& CurrentContext() noexcept;
/// 替换当前线程/协程的顶层上下文（不销毁已有外层 ContextScope 的保存值）。
UVPP_API void SetCurrentContext(LogContext context);
/// 推入一个上下文作用域，析构时恢复前一个上下文。支持嵌套。
class UVPP_API ContextScope {
 public:
  explicit ContextScope(LogContext context);
  ~ContextScope();
  ContextScope(const ContextScope&) = delete;
  ContextScope& operator=(const ContextScope&) = delete;

 private:
  bool active_ = true;
  std::uint64_t token_ = 0;
};

/// 最常用的一行式上下文字段：作用域内所有日志自动带上该 KV，析构恢复。
class UVPP_API ScopedField {
 public:
  ScopedField(std::string_view key, std::string_view value);
  ScopedField(std::string_view key, const char* value);
  ScopedField(std::string_view key, std::int64_t value);
  ScopedField(std::string_view key, std::uint64_t value);
  ScopedField(std::string_view key, double value);
  ScopedField(std::string_view key, bool value);
  ~ScopedField();
  ScopedField(const ScopedField&) = delete;
  ScopedField& operator=(const ScopedField&) = delete;

 private:
  bool active_ = true;
  std::uint64_t token_ = 0;
};

struct LoggerOptions;

/// 进程内日志器：持有可替换 Sink + 最低级别 + 统计。热路径仅原子读，不加锁。
class UVPP_API Logger {
 public:
  explicit Logger(Level min_level = Level::kInfo, Sink* sink = nullptr) noexcept;
  ~Logger();

  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;

  /// 替换后端（传 nullptr 表示静默丢弃）；线程安全，不接管裸指针所有权。
  void SetSink(Sink* sink) noexcept;
  /// 替换后端并共享所有权，保证 Sink 在 Logger 使用期间存活。
  void SetSink(std::shared_ptr<Sink> sink) noexcept;
  Sink* sink() const noexcept;
  void SetLevel(Level min_level) noexcept;
  Level level() const noexcept;
  bool Enabled(Level level) const noexcept;
  /// 同时考虑 Sink/模块路由的最低级别与模块前缀；未安装 Sink 时返回 false。
  bool Enabled(Level level, std::string_view tag) const noexcept;

  /// 是否保留宏传入的源码位置；默认 true，可在配置中关闭。
  void SetSourceEnabled(bool enabled) noexcept;
  bool source_enabled() const noexcept;

  /// 写入一条日志；返回 0 表示已写入或按策略过滤/无 Sink，Sink 失败返回其错误码。
  int Log(Level level, std::string_view tag, std::string_view message) noexcept;
  /// 带源码位置的写入（宏/业务显式调用）。
  int LogAt(Level level, std::string_view tag, std::string_view message,
            SourceLocation source) noexcept;
  /// 带显式结构化字段的写入（会与当前 LogContext 字段合并）。
  int LogWithFields(Level level, std::string_view tag, std::string_view message,
                    std::span<const FieldValue> fields) noexcept;
  int LogWithFieldsAt(Level level, std::string_view tag, std::string_view message,
                      std::span<const FieldValue> fields, SourceLocation source) noexcept;

  /// 应用完整配置（编译模板、重建格式化目的地的默认控制台管线）。非法模板返回 UV_EINVAL。
  Result<void> Configure(const LoggerOptions& config);
  LoggerOptions config() const;

  int Trace(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kTrace, tag, message, {}, SourceLocation{});
  }
  int Debug(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kDebug, tag, message, {}, SourceLocation{});
  }
  int Info(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kInfo, tag, message, {}, SourceLocation{});
  }
  int Warn(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kWarn, tag, message, {}, SourceLocation{});
  }
  int Error(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kError, tag, message, {}, SourceLocation{});
  }
  int Fatal(std::string_view tag, std::string_view message) noexcept {
    return LogWithFieldsAt(Level::kFatal, tag, message, {}, SourceLocation{});
  }

  /// 带结构化字段的便捷重载：`logger.Info("net", "dial failed", Field("host", host))`。
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Trace(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Debug(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Info(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Warn(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Error(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;
  template <class... Fields>
    requires (sizeof...(Fields) > 0)
  int Fatal(std::string_view tag, std::string_view message, Fields&&... fields) noexcept;

  /// 刷出当前 Sink 的缓冲（若 Sink 支持）。
  void Flush() noexcept;

  Stats stats() const noexcept;
  void ResetStats() noexcept;

 private:
  int LogSlow(Level level, std::string_view tag, std::string_view message,
              std::span<const FieldValue> fields, SourceLocation source) noexcept;
  std::atomic<int> level_;
  std::atomic<Sink*> sink_;
  std::atomic<bool> source_enabled_;
  std::atomic<std::uint64_t> written_{0};
  std::atomic<std::uint64_t> filtered_{0};
  std::atomic<std::uint64_t> no_sink_{0};
  std::atomic<std::uint64_t> failed_{0};

  mutable std::mutex sink_mutex_;
  std::shared_ptr<Sink> owned_sink_;
  mutable std::mutex config_mutex_;
  std::shared_ptr<const LoggerOptions> config_;
};

inline int Logger::LogWithFieldsAt(Level level, std::string_view tag, std::string_view message,
                                    std::span<const FieldValue> fields,
                                    SourceLocation source) noexcept {
  if (__builtin_expect(level == Level::kFatal, 0)) {
    Sink* fatal_sink = sink_.load(std::memory_order_acquire);
    if (fatal_sink != nullptr && !fatal_sink->Enabled(level, tag)) {
      filtered_.fetch_add(1, std::memory_order_relaxed);
      return 0;
    }
  }
  if (static_cast<int>(level) < level_.load(std::memory_order_relaxed)) {
    filtered_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  Sink* sink = sink_.load(std::memory_order_acquire);
  if (__builtin_expect(sink == nullptr, 0)) {
    no_sink_.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  // 无上下文时走各内置 Sink 的无锁/O(1) 快路径；命中 trace 上下文或有结构化字段时保守回落。
  const detail::FastContextRefs* fast_ctx_fields = nullptr;
  bool fast_ctx_trace_active = false;
  const bool no_context = detail::g_context_depth == 0;
  if (__builtin_expect(!no_context, 0)) {
    // 有上下文、没有上下文字段时，快路径可以等价接管：只需把六个上下文字符串填进记录。
    const LogContext& current = CurrentContext();
    if (current.fields.empty()) {
      fast_ctx_trace_active = current.trace_id.valid() || trace::Current().valid();
      // 六个视图只在上下文版本变化时重新填充：同一份上下文下每条日志省掉
      // 6 次 `string_view` 构造与 96 字节拷贝。
      detail::FastContextRefsCache& cache = detail::TlsContextRefsCache();
      const std::uint64_t generation = detail::ContextGeneration();
      if (__builtin_expect(cache.generation != generation, 0)) {
        cache.refs.service = current.service_name;
        cache.refs.env = current.env;
        cache.refs.host = current.host;
        cache.refs.request_id = current.request_id;
        cache.refs.node_id = current.node_id;
        cache.refs.logger_name = current.logger_name;
        cache.generation = generation;
      }
      fast_ctx_fields = &cache.refs;
    }
  }
  if (__builtin_expect(no_context || fast_ctx_fields != nullptr, 1)) {
    const unsigned char kind = sink->fast_kind_;
    if (fast_ctx_fields != nullptr) {
      if (kind != detail::kFastFile) {
        // console / router 的快路径不带 trace/span 字段：有活动 trace 时必须回落，否则输出会丢字段。
        if (fast_ctx_trace_active) fast_ctx_fields = nullptr;
      } else {
        // 默认文本模板不含 trace/span 位，所以有活动 trace 时输出与无 trace 完全一致，
        // 可以继续走快路径（省掉 Record 构造、通用 formatter 与一次中间缓冲拷贝）。
        const auto* file_ctx = static_cast<const detail::FastFileCtx*>(sink->fast_ctx_);
        if (file_ctx == nullptr || file_ctx->format_default_fast == nullptr) {
          fast_ctx_fields = nullptr;
        }
      }
    }
    if (__builtin_expect(kind != detail::kFastNone, 1)) {
      int fast_rc;
      if (kind == detail::kFastFile) {
        fast_rc = detail::FastFileFormatAt(
            &detail::g_fast_hot, static_cast<const detail::FastFileCtx*>(sink->fast_ctx_),
            detail::SlotFor(this), level, tag, message, fields, source,
            source_enabled_.load(std::memory_order_relaxed), fast_ctx_fields);
      } else if (kind == detail::kFastConsole && fields.empty()) {
        fast_rc = detail::FastWriteConsoleImpl(sink->fast_ctx_, level, tag, message);
      } else if (kind == detail::kFastRouter && fields.empty()) {
        fast_rc = detail::FastRouterWriteImpl(
            sink->fast_ctx_, level, tag, message, source,
            source_enabled_.load(std::memory_order_relaxed));
      } else {
        fast_rc = detail::kFastFallback;
      }
      if (__builtin_expect(fast_rc != detail::kFastFallback, 1)) {
        // FileSink 成功写入已在快路径内计入所属 Logger 的统计槽，避免重复 +1。
        if (kind != detail::kFastFile || fast_rc != 0) {
          detail::FastStatAdd(this, fast_rc == 0);
        }
        if (__builtin_expect(level == Level::kFatal && fast_rc == 0, 0)) Flush();
        return fast_rc;
      }
    }
  }
  const int slow_rc = LogSlow(level, tag, message, fields, source);
  if (__builtin_expect(level == Level::kFatal && slow_rc == 0, 0)) Flush();
  return slow_rc;
}

namespace detail {
inline bool EveryNMatch(std::uint64_t seq, std::uint64_t every) noexcept {
  if (every <= 1) return true;
  if ((every & (every - 1)) == 0) return (seq & (every - 1)) == 0;
  return seq % every == 0;
}
template <class... Fields>
inline int LogAtMacro(Logger& logger, Level level, std::string_view tag,
                      SourceLocation source, std::string_view message,
                      Fields&&... fields) noexcept {
  if constexpr (sizeof...(Fields) == 0) {
    return logger.LogWithFieldsAt(level, tag, message, std::span<const FieldValue>{}, source);
  } else {
    FieldValue values[] = {ToField(std::forward<Fields>(fields))...};
    return logger.LogWithFieldsAt(level, tag, message,
                                  std::span<const FieldValue>(values, sizeof...(Fields)),
                                  source);
  }
}
}  // namespace detail

template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Trace(std::string_view tag, std::string_view message,
                         Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kTrace, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Debug(std::string_view tag, std::string_view message,
                         Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kDebug, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Info(std::string_view tag, std::string_view message,
                        Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kInfo, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Warn(std::string_view tag, std::string_view message,
                        Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kWarn, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Error(std::string_view tag, std::string_view message,
                         Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kError, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Logger::Fatal(std::string_view tag, std::string_view message,
                         Fields&&... fields) noexcept {
  return detail::LogAtMacro(*this, Level::kFatal, tag, SourceLocation{}, message,
                            std::forward<Fields>(fields)...);
}

/// 默认日志器（uvpp 内部统一使用 `log::Default()` / 便捷函数）。
UVPP_API Logger& Default() noexcept;

// ---------------------------------------------------------------------------
// 进程级稳定身份
// ---------------------------------------------------------------------------

/// 进程名允许的字符：`[A-Za-z0-9._-]`，长度 1..64；它会被用于日志模板与路径模板，
/// 所以拒绝路径分隔符、控制字符与空白，保证在 Windows / POSIX / Android / iOS 上都是合法文件名。
/// 未设置时进程名为 `"main"`。
///
/// 约定：每个进程在启动早期、开始打日志前调用一次（如 Android 主进程 "main"、
/// 长连接进程 "worker"）。同一进程名在每次启动后保持不变，日志文件名/目录因此跨重启稳定。
UVPP_API Result<void> SetProcessName(std::string_view name);
/// 当前进程的稳定名称（默认 `"main"`）；返回值指向进程生命周期内稳定的存储，线程安全。
inline void SetSink(Sink* sink) noexcept { Default().SetSink(sink); }
inline void SetSink(std::shared_ptr<Sink> sink) noexcept { Default().SetSink(std::move(sink)); }
inline void SetLevel(Level level) noexcept { Default().SetLevel(level); }
inline int Log(Level level, std::string_view tag, std::string_view message) noexcept {
  return Default().Log(level, tag, message);
}
inline int Trace(std::string_view tag, std::string_view message) noexcept {
  return Default().Trace(tag, message);
}
inline int Debug(std::string_view tag, std::string_view message) noexcept {
  return Default().Debug(tag, message);
}
inline int Info(std::string_view tag, std::string_view message) noexcept {
  return Default().Info(tag, message);
}
inline int Warn(std::string_view tag, std::string_view message) noexcept {
  return Default().Warn(tag, message);
}
inline int Error(std::string_view tag, std::string_view message) noexcept {
  return Default().Error(tag, message);
}
inline int Fatal(std::string_view tag, std::string_view message) noexcept {
  return Default().Fatal(tag, message);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Trace(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Trace(tag, message, std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Debug(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Debug(tag, message, std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Info(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Info(tag, message, std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Warn(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Warn(tag, message, std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Error(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Error(tag, message, std::forward<Fields>(fields)...);
}
template <class... Fields>
  requires (sizeof...(Fields) > 0)
inline int Fatal(std::string_view tag, std::string_view message, Fields&&... fields) noexcept {
  return Default().Fatal(tag, message, std::forward<Fields>(fields)...);
}
inline bool Enabled(Level level) noexcept { return Default().Enabled(level); }
inline bool Enabled(Level level, std::string_view tag) noexcept {
  return Default().Enabled(level, tag);
}
inline void Flush() noexcept { Default().Flush(); }

/// 线程安全的内存 Sink：拷贝保存所有记录，便于测试与本地诊断。
struct StoredRecord {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;
  std::uint64_t thread_id = 0;
  std::string tag;
  std::string message;

  // v5.3 追加字段
  std::uint32_t process_id = 0;
  std::string process_name;
  std::uint64_t coroutine_id = 0;
  std::string file;
  std::uint32_t line = 0;
  std::string function;
  std::string logger_name;
  std::string service_name;
  std::string env;
  std::string host;
  trace::TraceId trace_id{};
  std::string span_id;
  std::string parent_span_id;
  std::string request_id;
  std::string node_id;
  int error_code = 0;
  std::vector<OwnedFieldValue> fields;
};

/// 拷贝一条记录（含全部字段与上下文字符串）为自持形式；异步 Sink/回调使用。
UVPP_API StoredRecord CopyRecord(const Record& record);
/// 把记录复制进已存在的 StoredRecord（复用其字符串容量与字段缓冲）；
/// CopyRecordInto 先覆盖全部字段，不依赖输入 out 的旧值。
UVPP_API void CopyRecordInto(const Record& record, StoredRecord& out);

#if defined(__GNUC__) || defined(__clang__)
#define UVPP_LOG_PRINTF_FORMAT_(fmt_index, arg_index) \
  __attribute__((format(printf, fmt_index, arg_index)))
#else
#define UVPP_LOG_PRINTF_FORMAT_(fmt_index, arg_index)
#endif

namespace detail {
inline bool AppendFastFmtRaw(char* buf, std::size_t cap, std::size_t* len,
                             const char* data, std::size_t n) noexcept {
  if (*len + n > cap) return false;
  if (n != 0) std::memcpy(buf + *len, data, n);
  *len += n;
  return true;
}

inline bool FastFormatV(char* buf, std::size_t cap, const char* fmt, va_list ap,
                        std::size_t* out_len) noexcept {
  std::size_t len = 0;
  const char* p = fmt;
  const char* literal = p;
  while (*p != '\0') {
    if (*p != '%') {
      ++p;
      continue;
    }
    if (!AppendFastFmtRaw(buf, cap, &len, literal, static_cast<std::size_t>(p - literal))) {
      return false;
    }
    ++p;
    if (*p == '%') {
      if (!AppendFastFmtRaw(buf, cap, &len, "%", 1)) return false;
      ++p;
      literal = p;
      continue;
    }
    int long_count = 0;
    bool is_size = false;
    if (*p == 'l') {
      long_count = 1;
      ++p;
      if (*p == 'l') {
        long_count = 2;
        ++p;
      }
    } else if (*p == 'z') {
      is_size = true;
      ++p;
    }
    char conv = *p;
    if (conv == '\0') return false;
    ++p;
    char num[64];
    std::string_view text;
    if (conv == 'd' || conv == 'i') {
      int n = 0;
      long long value = 0;
      if (long_count == 2) {
        value = va_arg(ap, long long);
      } else if (long_count == 1) {
        value = va_arg(ap, long);
      } else if (is_size) {
        value = static_cast<long long>(va_arg(ap, std::ptrdiff_t));
      } else {
        value = va_arg(ap, int);
      }
      const auto r = std::to_chars(num, num + sizeof(num), value);
      if (r.ec != std::errc{}) return false;
      n = static_cast<int>(r.ptr - num);
      text = std::string_view(num, static_cast<std::size_t>(n));
    } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
      unsigned long long value = 0;
      if (long_count == 2) {
        value = va_arg(ap, unsigned long long);
      } else if (long_count == 1) {
        value = va_arg(ap, unsigned long);
      } else if (is_size) {
        value = static_cast<unsigned long long>(va_arg(ap, std::size_t));
      } else {
        value = va_arg(ap, unsigned int);
      }
      const int base = conv == 'o' ? 8 : (conv == 'u' ? 10 : 16);
      const auto r = std::to_chars(num, num + sizeof(num), value, base);
      if (r.ec != std::errc{}) return false;
      if (conv == 'X') {
        for (char* q = num; q < r.ptr; ++q) {
          if (*q >= 'a' && *q <= 'f') *q = static_cast<char>(*q - 'a' + 'A');
        }
      }
      text = std::string_view(num, static_cast<std::size_t>(r.ptr - num));
    } else if (conv == 's') {
      const char* str = va_arg(ap, const char*);
      if (str == nullptr) str = "(null)";
      const std::size_t n = std::strlen(str);
      if (!AppendFastFmtRaw(buf, cap, &len, str, n)) return false;
      literal = p;
      continue;
    } else if (conv == 'c') {
      const char c = static_cast<char>(va_arg(ap, int));
      if (!AppendFastFmtRaw(buf, cap, &len, &c, 1)) return false;
      literal = p;
      continue;
    } else {
      return false;
    }
    if (!AppendFastFmtRaw(buf, cap, &len, text.data(), text.size())) return false;
    literal = p;
  }
  if (!AppendFastFmtRaw(buf, cap, &len, literal, static_cast<std::size_t>(p - literal))) {
    return false;
  }
  *out_len = len;
  return true;
}

/// printf 风格格式化并写入；先检查级别，级别关闭时不格式化参数；常规行长走栈缓冲零分配。
/// 常见 `%s/%d/%u/%x/%o` 走无 locale 的 to_chars 快路径，其余格式回退 vsnprintf。
UVPP_LOG_PRINTF_FORMAT_(5, 6)
inline int LogfAt(Logger& logger, Level level, std::string_view tag, SourceLocation source,
                  const char* fmt, ...) noexcept {
  if (fmt == nullptr) fmt = "";
  if (!logger.Enabled(level, tag)) {
    return logger.LogAt(level, tag, std::string_view{}, source);
  }
  char stack_buf[1024];
  va_list ap;
  va_start(ap, fmt);
  va_list probe;
  va_copy(probe, ap);
  std::size_t fast_len = 0;
  if (FastFormatV(stack_buf, sizeof(stack_buf), fmt, probe, &fast_len)) {
    va_end(probe);
    va_end(ap);
    return logger.LogAt(level, tag, std::string_view(stack_buf, fast_len), source);
  }
  va_end(probe);
  const int n = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
  va_end(ap);
  if (n < 0) return logger.LogAt(level, tag, std::string_view{}, source);
  if (static_cast<std::size_t>(n) < sizeof(stack_buf)) {
    return logger.LogAt(level, tag, std::string_view(stack_buf, static_cast<std::size_t>(n)),
                        source);
  }
  std::string heap(static_cast<std::size_t>(n) + 1, '\0');
  va_start(ap, fmt);
  std::vsnprintf(heap.data(), heap.size(), fmt, ap);
  va_end(ap);
  return logger.LogAt(level, tag, std::string_view(heap.data(), static_cast<std::size_t>(n)),
                      source);
}
}  // namespace detail

/// 流式日志拼装器：`UVPP_LOG_STREAM_INFO("net") << "fd=" << fd << " ok";`
/// 缓冲区在对象内联，小行不分配内存；析构时一次写入。级别关闭时只跳过拼装与写入。
class UVPP_API LogMessage {
 public:
  LogMessage(Logger& logger, Level level, std::string_view tag, SourceLocation source,
             bool condition = true) noexcept;
  ~LogMessage() noexcept;
  LogMessage(const LogMessage&) = delete;
  LogMessage& operator=(const LogMessage&) = delete;
  LogMessage(LogMessage&&) = delete;
  LogMessage& operator=(LogMessage&&) = delete;

  void Append(std::string_view text) noexcept;
  LogMessage& operator<<(std::string_view text) noexcept {
    Append(text);
    return *this;
  }
  LogMessage& operator<<(const std::string& text) noexcept {
    Append(text);
    return *this;
  }
  LogMessage& operator<<(const char* text) noexcept {
    if (text != nullptr) Append(text);
    return *this;
  }
  LogMessage& operator<<(char c) noexcept {
    Append(std::string_view(&c, 1));
    return *this;
  }
  LogMessage& operator<<(bool value) noexcept {
    Append(value ? std::string_view("true") : std::string_view("false"));
    return *this;
  }
  template <class T, std::enable_if_t<std::is_integral_v<T> &&
                                          !std::is_same_v<std::remove_cv_t<T>, bool> &&
                                          !std::is_same_v<std::remove_cv_t<T>, char>, int> = 0>
  LogMessage& operator<<(T value) noexcept {
    char buf[32];
    const auto r = std::to_chars(buf, buf + sizeof(buf), value);
    if (r.ec == std::errc{}) Append(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)));
    return *this;
  }
  template <class T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
  LogMessage& operator<<(T value) noexcept {
    AppendDouble(static_cast<double>(value));
    return *this;
  }
  LogMessage& operator<<(const void* pointer) noexcept;
  LogMessage& operator<<(std::nullptr_t) noexcept {
    Append("(null)");
    return *this;
  }

 private:
  static constexpr std::size_t kInlineBytes = 512;
  void AppendDouble(double value) noexcept;
  char* MutableData() noexcept;
  std::size_t Size() const noexcept { return len_; }
  const char* Data() const noexcept;

  Logger* logger_ = nullptr;
  Level level_ = Level::kInfo;
  std::string_view tag_;
  SourceLocation source_{};
  char inline_buf_[kInlineBytes];
  std::string dynamic_;
  std::size_t len_ = 0;
  bool using_dynamic_ = false;
  bool active_ = false;
};

class UVPP_API MemorySink : public Sink {
 public:
  int Write(const Record& record) noexcept override;
  std::vector<StoredRecord> records() const;
  std::size_t size() const;
  void Clear();

 private:
  mutable std::mutex mutex_;
  std::vector<StoredRecord> records_;
};

}  // namespace log
}  // namespace uvpp

/// 编译期日志级别裁剪：0=TRACE ... 5=FATAL，默认 0 全开。
/// 可在包含本头文件前定义（例如 `#define UVPP_LOG_COMPILE_LEVEL 2` 只保留 INFO 及以上）；
/// 低于该级别的宏会被常量折叠成 0，不执行参数格式化与写入。
#ifndef UVPP_LOG_COMPILE_LEVEL
#define UVPP_LOG_COMPILE_LEVEL 0
#endif

/// 捕获当前调用点源码位置，供 `Logger::LogAt` 使用。
#define UVPP_SOURCE_LOCATION() \
  ::uvpp::log::SourceLocation { __FILE__, static_cast<std::uint32_t>(__LINE__), __func__ }

#define UVPP_LOG_DETAIL_AT_(logger, level, tag, ...) \
  ([&](::uvpp::log::SourceLocation uvpp_src_) -> int { \
    const auto uvpp_level_ = (level); \
    if (static_cast<int>(uvpp_level_) < UVPP_LOG_COMPILE_LEVEL) \
      return ::uvpp::log::detail::kLogCompiledOut; \
    auto& uvpp_logger_ = (logger); \
    const std::string_view uvpp_tag_ = (tag); \
    if (!uvpp_logger_.Enabled(uvpp_level_, uvpp_tag_)) \
      return uvpp_logger_.LogWithFieldsAt(uvpp_level_, uvpp_tag_, std::string_view{}, \
                                          std::span<const ::uvpp::log::FieldValue>{}, uvpp_src_); \
    return ::uvpp::log::detail::LogAtMacro(uvpp_logger_, uvpp_level_, uvpp_tag_, uvpp_src_, \
                                           __VA_ARGS__); \
  }(UVPP_SOURCE_LOCATION()))

#define UVPP_LOG_AT(logger, level, tag, ...) \
  UVPP_LOG_DETAIL_AT_((logger), (level), (tag), __VA_ARGS__)

#define UVPP_LOG_TRACE(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kTrace, (tag), __VA_ARGS__)
#define UVPP_LOG_DEBUG(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kDebug, (tag), __VA_ARGS__)
#define UVPP_LOG_INFO(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kInfo, (tag), __VA_ARGS__)
#define UVPP_LOG_WARN(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kWarn, (tag), __VA_ARGS__)
#define UVPP_LOG_ERROR(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kError, (tag), __VA_ARGS__)
#define UVPP_LOG_FATAL(tag, ...) \
  UVPP_LOG_DETAIL_AT_(::uvpp::log::Default(), ::uvpp::log::Level::kFatal, (tag), __VA_ARGS__)

// printf 风格格式化：级别关闭时不执行 vsnprintf；格式串由编译器做 printf 类型检查。
// 用法：UVPP_LOGF_INFO("net", "fd=%d errno=%d", fd, err);
#define UVPP_LOG_DETAIL_LOGF_(level, tag, ...) \
  ([&](::uvpp::log::SourceLocation uvpp_src_) -> int { \
    const auto uvpp_level_ = (level); \
    if (static_cast<int>(uvpp_level_) < UVPP_LOG_COMPILE_LEVEL) \
      return ::uvpp::log::detail::kLogCompiledOut; \
    auto& uvpp_logger_ = ::uvpp::log::Default(); \
    const std::string_view uvpp_tag_ = (tag); \
    if (!uvpp_logger_.Enabled(uvpp_level_, uvpp_tag_)) \
      return uvpp_logger_.LogWithFieldsAt(uvpp_level_, uvpp_tag_, std::string_view{}, \
                                          std::span<const ::uvpp::log::FieldValue>{}, uvpp_src_); \
    return ::uvpp::log::detail::LogfAt(uvpp_logger_, uvpp_level_, uvpp_tag_, uvpp_src_, \
                                       __VA_ARGS__); \
  }(UVPP_SOURCE_LOCATION()))

#define UVPP_LOGF_TRACE(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kTrace, (tag), __VA_ARGS__)
#define UVPP_LOGF_DEBUG(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kDebug, (tag), __VA_ARGS__)
#define UVPP_LOGF_INFO(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kInfo, (tag), __VA_ARGS__)
#define UVPP_LOGF_WARN(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kWarn, (tag), __VA_ARGS__)
#define UVPP_LOGF_ERROR(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kError, (tag), __VA_ARGS__)
#define UVPP_LOGF_FATAL(tag, ...) \
  UVPP_LOG_DETAIL_LOGF_(::uvpp::log::Level::kFatal, (tag), __VA_ARGS__)

// 流式写法：UVPP_LOG_STREAM_INFO("net") << "fd=" << fd << " ok";
#define UVPP_LOG_DETAIL_STREAM_(level, tag) \
  ::uvpp::log::LogMessage(::uvpp::log::Default(), (level), (tag), UVPP_SOURCE_LOCATION(), \
                          (static_cast<int>(level) >= UVPP_LOG_COMPILE_LEVEL))

#define UVPP_LOG_STREAM_TRACE(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kTrace, (tag))
#define UVPP_LOG_STREAM_DEBUG(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kDebug, (tag))
#define UVPP_LOG_STREAM_INFO(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kInfo, (tag))
#define UVPP_LOG_STREAM_WARN(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kWarn, (tag))
#define UVPP_LOG_STREAM_ERROR(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kError, (tag))
#define UVPP_LOG_STREAM_FATAL(tag) \
  UVPP_LOG_DETAIL_STREAM_(::uvpp::log::Level::kFatal, (tag))

// 每个调用点只打一次：UVPP_LOG_ONCE_WARN("boot", "fallback mode enabled");
#define UVPP_LOG_DETAIL_ONCE_(level, tag, ...) \
  ([&](::uvpp::log::SourceLocation uvpp_src_) -> int { \
    const auto uvpp_level_ = (level); \
    if (static_cast<int>(uvpp_level_) < UVPP_LOG_COMPILE_LEVEL) \
      return ::uvpp::log::detail::kLogCompiledOut; \
    static std::atomic_flag uvpp_once_flag_ = ATOMIC_FLAG_INIT; \
    auto& uvpp_logger_ = ::uvpp::log::Default(); \
    const std::string_view uvpp_tag_ = (tag); \
    if (!uvpp_logger_.Enabled(uvpp_level_, uvpp_tag_)) \
      return uvpp_logger_.LogAt(uvpp_level_, uvpp_tag_, {}, uvpp_src_); \
    if (uvpp_once_flag_.test_and_set(std::memory_order_relaxed)) return 0; \
    return ::uvpp::log::detail::LogAtMacro(uvpp_logger_, uvpp_level_, uvpp_tag_, uvpp_src_, \
                                           __VA_ARGS__); \
  }(UVPP_SOURCE_LOCATION()))

#define UVPP_LOG_ONCE_TRACE(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kTrace, (tag), __VA_ARGS__)
#define UVPP_LOG_ONCE_DEBUG(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kDebug, (tag), __VA_ARGS__)
#define UVPP_LOG_ONCE_INFO(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kInfo, (tag), __VA_ARGS__)
#define UVPP_LOG_ONCE_WARN(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kWarn, (tag), __VA_ARGS__)
#define UVPP_LOG_ONCE_ERROR(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kError, (tag), __VA_ARGS__)
#define UVPP_LOG_ONCE_FATAL(tag, ...) \
  UVPP_LOG_DETAIL_ONCE_(::uvpp::log::Level::kFatal, (tag), __VA_ARGS__)

// 每 N 条输出一次（高频循环降噪）：UVPP_LOG_EVERY_N_INFO(100, "net", "tick", Field("n", n));
#define UVPP_LOG_DETAIL_EVERY_N_(level, tag, n, ...) \
  ([&](::uvpp::log::SourceLocation uvpp_src_) -> int { \
    const auto uvpp_level_ = (level); \
    if (static_cast<int>(uvpp_level_) < UVPP_LOG_COMPILE_LEVEL) \
      return ::uvpp::log::detail::kLogCompiledOut; \
    const std::uint64_t uvpp_every_ = static_cast<std::uint64_t>(n); \
    if (uvpp_every_ == 0) return 0; \
    static std::atomic<std::uint64_t> uvpp_counter_{0}; \
    auto& uvpp_logger_ = ::uvpp::log::Default(); \
    const std::string_view uvpp_tag_ = (tag); \
    if (!uvpp_logger_.Enabled(uvpp_level_, uvpp_tag_)) \
      return uvpp_logger_.LogAt(uvpp_level_, uvpp_tag_, {}, uvpp_src_); \
    const std::uint64_t uvpp_seq_ = \
        uvpp_counter_.fetch_add(1, std::memory_order_relaxed); \
    if (!::uvpp::log::detail::EveryNMatch(uvpp_seq_, uvpp_every_)) return 0; \
    return ::uvpp::log::detail::LogAtMacro(uvpp_logger_, uvpp_level_, uvpp_tag_, uvpp_src_, \
                                           __VA_ARGS__); \
  }(UVPP_SOURCE_LOCATION()))

#define UVPP_LOG_EVERY_N_TRACE(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kTrace, (tag), (n), __VA_ARGS__)
#define UVPP_LOG_EVERY_N_DEBUG(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kDebug, (tag), (n), __VA_ARGS__)
#define UVPP_LOG_EVERY_N_INFO(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kInfo, (tag), (n), __VA_ARGS__)
#define UVPP_LOG_EVERY_N_WARN(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kWarn, (tag), (n), __VA_ARGS__)
#define UVPP_LOG_EVERY_N_ERROR(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kError, (tag), (n), __VA_ARGS__)
#define UVPP_LOG_EVERY_N_FATAL(n, tag, ...) \
  UVPP_LOG_DETAIL_EVERY_N_(::uvpp::log::Level::kFatal, (tag), (n), __VA_ARGS__)
