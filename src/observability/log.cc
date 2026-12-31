// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/core/task.h>
#include "log_fast_path.h"

#include <uv.h>

#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <cstring>
#include <memory>
#include <new>
#include <mutex>
#include <utility>
#include <vector>
#include <string_view>
#include <unordered_map>

namespace uvpp {
namespace log {
namespace detail {
namespace {

struct FastSinkRegistry {
  std::mutex mutex;
  std::unordered_map<const Sink*, FastWriteEntry> map;
  std::atomic<std::uint64_t> generation{1};
};

inline __attribute__((always_inline)) FastSinkRegistry& SinkRegistry() {
  static FastSinkRegistry* r = new FastSinkRegistry();
  return *r;
}

struct FastStatRegistry {
  std::mutex mutex;
  std::vector<detail::FastStatSlot*> slots;
};

inline __attribute__((always_inline)) FastStatRegistry& StatRegistry() {
  static FastStatRegistry* r = new FastStatRegistry();
  return *r;
}

}  // namespace

void RegisterFastSinkHook(Sink* sink, void* ctx, unsigned char kind) noexcept {
  sink->fast_ctx_ = ctx;
  sink->fast_kind_ = kind;
}
void UnregisterFastSinkHook(Sink* sink) noexcept {
  sink->fast_ctx_ = nullptr;
  sink->fast_kind_ = 0;
}

void RegisterFastSink(const Sink* sink, void* ctx, FastKind kind) noexcept {
  FastSinkRegistry& reg = SinkRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  reg.map[sink] = FastWriteEntry{ctx, kind};
  reg.generation.fetch_add(1, std::memory_order_release);
  unsigned char k = 0;
  if (kind == FastKind::kFile) k = kFastFile;
  else if (kind == FastKind::kConsole) k = kFastConsole;
  RegisterFastSinkHook(const_cast<Sink*>(sink), ctx, k);
}

void UnregisterFastSink(const Sink* sink) noexcept {
  FastSinkRegistry& reg = SinkRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  reg.map.erase(sink);
  reg.generation.fetch_add(1, std::memory_order_release);
  UnregisterFastSinkHook(const_cast<Sink*>(sink));
}

FastWriteEntry LookupFastSink(Sink* sink) noexcept {
  FastSinkRegistry& reg = SinkRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto it = reg.map.find(sink);
  return it == reg.map.end() ? FastWriteEntry{} : it->second;
}

inline __attribute__((always_inline)) std::uint64_t FastSinkGeneration() noexcept {
  return SinkRegistry().generation.load(std::memory_order_acquire);
}

namespace {
FastStatSlot* AllocSlotForLogger(Logger* logger) noexcept {
  FastStatRegistry& reg = StatRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  FastStatSlot* slot = new FastStatSlot();
  slot->owner = logger;
  reg.slots.push_back(slot);
  for (int i = 0; i < 8; ++i) {
    FastStatSlot* s = detail::g_local_stats[i].slot;
    if (s == nullptr || !s->alive.load(std::memory_order_relaxed)) {
      detail::g_local_stats[i].logger = logger;
      detail::g_local_stats[i].slot = slot;
      return slot;
    }
  }
  return slot;
}
}  // namespace
}  // namespace detail

namespace detail {
FastStatSlot* AllocateFastStatSlot(Logger* logger) noexcept {
  return AllocSlotForLogger(logger);
}

namespace {
std::atomic<std::uint64_t>& ContextGenerationSlot() noexcept {
  static std::atomic<std::uint64_t>* slot = new std::atomic<std::uint64_t>(1);
  return *slot;
}
}  // namespace

std::uint64_t ContextGeneration() noexcept {
  return ContextGenerationSlot().load(std::memory_order_relaxed);
}

void BumpContextGeneration() noexcept {
  ContextGenerationSlot().fetch_add(1, std::memory_order_relaxed);
}
}  // namespace detail

namespace detail {

void FastStatCollect(Logger* logger, Stats* out) noexcept {
  FastStatRegistry& reg = StatRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  for (FastStatSlot* slot : reg.slots) {
    if (slot->owner != logger || !slot->alive.load(std::memory_order_relaxed)) continue;
    out->written += slot->written.load(std::memory_order_relaxed);
    out->failed += slot->failed.load(std::memory_order_relaxed);
  }
}

void FastStatReset(Logger* logger) noexcept {
  FastStatRegistry& reg = StatRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  for (FastStatSlot* slot : reg.slots) {
    if (slot->owner != logger || !slot->alive.load(std::memory_order_relaxed)) continue;
    slot->written.store(0, std::memory_order_relaxed);
    slot->failed.store(0, std::memory_order_relaxed);
  }
}

void FastStatDetach(Logger* logger) noexcept {
  FastStatRegistry& reg = StatRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  for (FastStatSlot* slot : reg.slots) {
    if (slot->owner != logger) continue;
    slot->alive.store(false, std::memory_order_relaxed);
    slot->owner = nullptr;
    slot->written.store(0, std::memory_order_relaxed);
    slot->failed.store(0, std::memory_order_relaxed);
  }
}

}  // namespace detail
namespace {

// 时间戳时钟源开关：kMillisecond（默认）走内核粗粒度时钟。
// 粗粒度时钟在部分虚拟化环境中比 CLOCK_REALTIME 快 200 倍以上
// （实测 1223 ns → 5.7 ns/次），且精度（一个 tick ≈ 1 ms）足够默认的毫秒级输出。
std::atomic<bool>& FineTimestamps() noexcept {
  static std::atomic<bool>* flag = new std::atomic<bool>(false);
  return *flag;
}

std::uint64_t UnixNanos() noexcept {
  if (!FineTimestamps().load(std::memory_order_relaxed)) {
#if !defined(_WIN32) && defined(CLOCK_REALTIME_COARSE)
    timespec ts;
    if (clock_gettime(CLOCK_REALTIME_COARSE, &ts) == 0) {
      return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
             static_cast<std::uint64_t>(ts.tv_nsec);
    }
#endif
  }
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

std::uint64_t CurrentThreadId() noexcept {
  thread_local const std::uint64_t cached = ThreadIdToU64(uv_thread_self());
  return cached;
}

// 进程 ID 在两次 fork 之间不变：缓存后每次日志只做一次 relaxed 原子读，
// 避免每条日志一次 getpid 系统调用（虚拟化环境下可达 ~200ns/次）。
// fork 出的子进程通过 pthread_atfork 回调清空缓存，保证子进程记录自己的 PID。
std::atomic<std::uint32_t> g_cached_pid{0};
#if !defined(_WIN32)
void ResetCachedPidAfterFork() noexcept { g_cached_pid.store(0, std::memory_order_relaxed); }
std::once_flag g_pid_atfork_once;
#endif
inline std::uint32_t CurrentProcessId() noexcept {
  std::uint32_t pid = g_cached_pid.load(std::memory_order_relaxed);
  if (pid != 0) return pid;
#if !defined(_WIN32)
  std::call_once(g_pid_atfork_once, [] {
    (void)pthread_atfork(nullptr, nullptr, ResetCachedPidAfterFork);
  });
#endif
  pid = static_cast<std::uint32_t>(uv_os_getpid());
  g_cached_pid.store(pid, std::memory_order_relaxed);
  return pid;
}

struct ContextFrame {
  LogContext context;
  std::uint64_t token = 0;
};
UVPP_LOG_TLS thread_local std::vector<ContextFrame> g_context_stack;
std::atomic<std::uint64_t> g_context_token_seq{0};

// Per-coroutine saved context stacks (type-erased through task.h hooks).
struct SavedCoroContext {
  std::vector<ContextFrame> frames;
};

inline void ClearCurrentContextStack() noexcept {
  if (!g_context_stack.empty()) g_context_stack.clear();
  detail::g_context_depth = 0;
}

void CaptureCoroContextHook(void*& slot) noexcept {
  if (detail::g_context_depth == 0 || slot != nullptr) return;
  auto* saved = new (std::nothrow) SavedCoroContext;
  if (saved == nullptr) return;
  saved->frames = g_context_stack;
  slot = saved;
}

void SaveAndClearCoroContextHook(void*& slot) noexcept {
  if (detail::g_context_depth != 0) {
    auto* saved = static_cast<SavedCoroContext*>(slot);
    if (saved == nullptr) {
      saved = new (std::nothrow) SavedCoroContext;
      slot = saved;
    }
    if (saved != nullptr) saved->frames = std::move(g_context_stack);
    ClearCurrentContextStack();
  }
}

void RestoreCoroContextHook(void*& slot) noexcept {
  auto* saved = static_cast<SavedCoroContext*>(slot);
  if (saved != nullptr) {
    g_context_stack = std::move(saved->frames);
    detail::g_context_depth = static_cast<std::uint32_t>(g_context_stack.size());
    delete saved;
    slot = nullptr;
  } else {
    ClearCurrentContextStack();
  }
}

void ClearCoroContextTlsHook() noexcept { ClearCurrentContextStack(); }

void DestroyCoroContextHook(void*& slot) noexcept {
  auto* saved = static_cast<SavedCoroContext*>(slot);
  delete saved;
  slot = nullptr;
}

const ::uvpp::detail::CoroutineContextHooks kLogCoroutineContextHooks = {
    &CaptureCoroContextHook,
    &SaveAndClearCoroContextHook,
    &RestoreCoroContextHook,
    &ClearCoroContextTlsHook,
    &DestroyCoroContextHook,
};

struct LogCoroutineContextRegistrar {
  LogCoroutineContextRegistrar() noexcept {
    ::uvpp::detail::RegisterCoroutineContextHooks(&kLogCoroutineContextHooks);
  }
};
const LogCoroutineContextRegistrar g_log_coroutine_context_registrar;

// Process identity: an atomic pointer to immutable storage.  Every SetProcessName
// allocates a fresh string and retires the previous one instead of deleting it,
// so concurrent readers in Logger::LogWithFieldsAt never observe a dangling view.
std::atomic<const std::string*>& ProcessNameSlot() noexcept {
  static std::atomic<const std::string*> slot{nullptr};
  return slot;
}
std::mutex& ProcessNameMutex() {
  static std::mutex mutex;
  return mutex;
}
std::vector<std::unique_ptr<std::string>>& RetiredProcessNames() {
  static std::vector<std::unique_ptr<std::string>> retired;
  return retired;
}

std::uint64_t PushContext(LogContext context) {
  const std::uint64_t token =
      g_context_token_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  g_context_stack.push_back(ContextFrame{std::move(context), token});
  detail::g_context_depth = static_cast<std::uint32_t>(g_context_stack.size());
  detail::BumpContextGeneration();
  return token;
}
void PopContext(std::uint64_t token) {
  if (!g_context_stack.empty() && g_context_stack.back().token == token) {
    g_context_stack.pop_back();
    detail::g_context_depth = static_cast<std::uint32_t>(g_context_stack.size());
    detail::BumpContextGeneration();
  }
}

std::string_view ViewOrEmpty(const std::string& s) noexcept { return std::string_view(s); }

/// 把 64 位值写成 16 位小写十六进制（span id 用），返回视图。
std::string_view Hex64Into(char* out, std::uint64_t v) noexcept {
  static constexpr char kHex[] = "0123456789abcdef";
  for (int i = 15; i >= 0; --i) {
    out[i] = kHex[v & 0xF];
    v >>= 4;
  }
  return std::string_view(out, 16);
}

/// 把 128 位 trace id 写成 32 位小写十六进制，返回视图。
std::string_view Hex128Into(char* out, trace::TraceId id) noexcept {
  Hex64Into(out, id.hi);
  Hex64Into(out + 16, id.lo);
  return std::string_view(out, 32);
}

}  // namespace

namespace detail {
std::uint64_t FastNowNanos() noexcept { return UnixNanos(); }
std::uint64_t FastCurrentThreadId() noexcept { return CurrentThreadId(); }
std::uint32_t FastCurrentProcessId() noexcept { return CurrentProcessId(); }
}  // namespace detail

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

const char* LevelShortName(Level level) noexcept {
  switch (level) {
    case Level::kTrace:
      return "T";
    case Level::kDebug:
      return "D";
    case Level::kInfo:
      return "I";
    case Level::kWarn:
      return "W";
    case Level::kError:
      return "E";
    case Level::kFatal:
      return "F";
  }
  return "?";
}

int SeverityNumber(Level level) noexcept {
  switch (level) {
    case Level::kTrace:
      return 1;
    case Level::kDebug:
      return 5;
    case Level::kInfo:
      return 9;
    case Level::kWarn:
      return 13;
    case Level::kError:
      return 17;
    case Level::kFatal:
      return 21;
  }
  return 9;
}

Result<void> SetProcessName(std::string_view name) {
  if (name.empty() || name.size() > 64) return uvpp::Error(UV_EINVAL);
  for (const char c : name) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-' || c == '.';
    if (!ok) return uvpp::Error(UV_EINVAL);
  }
  std::lock_guard<std::mutex> lock(ProcessNameMutex());
  auto fresh = std::make_unique<std::string>(name);
  const std::string* raw = fresh.get();
  RetiredProcessNames().push_back(std::move(fresh));
  ProcessNameSlot().store(raw, std::memory_order_release);
  return {};
}

std::string_view ProcessName() noexcept {
  static const std::string kDefault("main");
  const std::string* current = ProcessNameSlot().load(std::memory_order_acquire);
  return current == nullptr ? std::string_view(kDefault) : std::string_view(*current);
}

void SetClockSource(ClockSource source) noexcept {
  FineTimestamps().store(source == ClockSource::kPrecise,
                         std::memory_order_relaxed);
}

ClockSource GetClockSource() noexcept {
  return FineTimestamps().load(std::memory_order_relaxed) ? ClockSource::kPrecise
                                                          : ClockSource::kCoarse;
}

const LogContext& CurrentContext() noexcept {
  static const LogContext kEmpty{};
  if (g_context_stack.empty()) return kEmpty;
  return g_context_stack.back().context;
}

void SetCurrentContext(LogContext context) {
  if (g_context_stack.empty()) {
    PushContext(std::move(context));
  } else {
    g_context_stack.back().context = std::move(context);
    detail::BumpContextGeneration();
  }
}

ContextScope::ContextScope(LogContext context) { token_ = PushContext(std::move(context)); }

ContextScope::~ContextScope() {
  if (active_) PopContext(token_);
}

namespace {

OwnedFieldValue MakeOwnedStringField(std::string_view key, std::string_view value) {
  OwnedFieldValue f;
  f.key = std::string(key);
  f.kind = ValueKind::kString;
  f.text = std::string(value);
  return f;
}

std::uint64_t PushFieldScope(OwnedFieldValue field) {
  LogContext next = CurrentContext();
  next.fields.push_back(std::move(field));
  return PushContext(std::move(next));
}

}  // namespace

ScopedField::ScopedField(std::string_view key, std::string_view value) {
  token_ = PushFieldScope(MakeOwnedStringField(key, value));
}

ScopedField::ScopedField(std::string_view key, const char* value)
    : ScopedField(key, value == nullptr ? std::string_view{} : std::string_view(value)) {}

ScopedField::ScopedField(std::string_view key, std::int64_t value) {
  OwnedFieldValue f;
  f.key = std::string(key);
  f.kind = ValueKind::kInt;
  f.i64 = value;
  f.text = std::to_string(value);
  token_ = PushFieldScope(std::move(f));
}

ScopedField::ScopedField(std::string_view key, std::uint64_t value) {
  OwnedFieldValue f;
  f.key = std::string(key);
  f.kind = ValueKind::kUint;
  f.u64 = value;
  f.text = std::to_string(value);
  token_ = PushFieldScope(std::move(f));
}

ScopedField::ScopedField(std::string_view key, double value) {
  OwnedFieldValue f;
  f.key = std::string(key);
  f.kind = ValueKind::kDouble;
  f.f64 = value;
  f.text = std::to_string(value);
  token_ = PushFieldScope(std::move(f));
}

ScopedField::ScopedField(std::string_view key, bool value) {
  OwnedFieldValue f;
  f.key = std::string(key);
  f.kind = ValueKind::kBool;
  f.b = value;
  f.text = value ? "true" : "false";
  token_ = PushFieldScope(std::move(f));
}

ScopedField::~ScopedField() {
  if (active_) PopContext(token_);
}

Logger::Logger(Level min_level, Sink* sink) noexcept
    : level_(static_cast<int>(min_level)), sink_(sink), source_enabled_(true) {}

Logger::~Logger() { detail::FastStatDetach(this); }

void Logger::SetSink(Sink* sink) noexcept {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  owned_sink_.reset();
  sink_.store(sink, std::memory_order_release);
}

void Logger::SetSink(std::shared_ptr<Sink> sink) noexcept {
  std::lock_guard<std::mutex> lock(sink_mutex_);
  owned_sink_ = std::move(sink);
  sink_.store(owned_sink_.get(), std::memory_order_release);
}

Sink* Logger::sink() const noexcept { return sink_.load(std::memory_order_acquire); }

void Logger::SetLevel(Level min_level) noexcept {
  level_.store(static_cast<int>(min_level), std::memory_order_release);
}
Level Logger::level() const noexcept { return static_cast<Level>(level_.load(std::memory_order_acquire)); }

void Logger::SetSourceEnabled(bool enabled) noexcept {
  source_enabled_.store(enabled, std::memory_order_release);
}
bool Logger::source_enabled() const noexcept {
  return source_enabled_.load(std::memory_order_acquire);
}

int Logger::Log(Level level, std::string_view tag, std::string_view message) noexcept {
  return LogAt(level, tag, message, SourceLocation{});
}

int Logger::LogAt(Level level, std::string_view tag, std::string_view message,
                  SourceLocation source) noexcept {
  return LogWithFieldsAt(level, tag, message, {}, source);
}

int Logger::LogWithFields(Level level, std::string_view tag, std::string_view message,
                          std::span<const FieldValue> fields) noexcept {
  return LogWithFieldsAt(level, tag, message, fields, SourceLocation{});
}

void Logger::Flush() noexcept {
  Sink* sink = sink_.load(std::memory_order_acquire);
  if (sink != nullptr) sink->Flush();
}

LogMessage::LogMessage(Logger& logger, Level level, std::string_view tag,
                       SourceLocation source, bool condition) noexcept
    : logger_(&logger), level_(level), tag_(tag), source_(source) {
  if (!condition) return;
  if (!logger.Enabled(level, tag)) {
    // 保留与 LogAt 一致的 filtered 统计；不拼装、不写入。
    logger.LogAt(level, tag, std::string_view{}, source);
    return;
  }
  active_ = true;
}

LogMessage::~LogMessage() noexcept {
  if (active_ && logger_ != nullptr) {
    logger_->LogAt(level_, tag_, std::string_view(Data(), Size()), source_);
  }
}

const char* LogMessage::Data() const noexcept {
  return using_dynamic_ ? dynamic_.data() : inline_buf_;
}

void LogMessage::Append(std::string_view text) noexcept {
  if (!active_ || text.empty()) return;
  if (!using_dynamic_) {
    if (len_ + text.size() <= kInlineBytes) {
      std::memcpy(inline_buf_ + len_, text.data(), text.size());
      len_ += text.size();
      return;
    }
    using_dynamic_ = true;
    dynamic_.reserve(len_ + text.size() + 128);
    dynamic_.append(inline_buf_, len_);
  }
  dynamic_.append(text.data(), text.size());
  len_ += text.size();
}

void LogMessage::AppendDouble(double value) noexcept {
  if (value != value) {
    Append("nan");
    return;
  }
  char buf[64];
  const auto res = std::to_chars(buf, buf + sizeof(buf), value,
                                 std::chars_format::general, 6);
  if (res.ec == std::errc{}) {
    Append(std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
  }
}

LogMessage& LogMessage::operator<<(const void* pointer) noexcept {
  if (pointer == nullptr) {
    Append("(null)");
    return *this;
  }
  char buf[32];
  buf[0] = '0';
  buf[1] = 'x';
  const auto res = std::to_chars(buf + 2, buf + sizeof(buf),
                                 reinterpret_cast<std::uintptr_t>(pointer), 16);
  if (res.ec == std::errc{}) {
    Append(std::string_view(buf, static_cast<std::size_t>(res.ptr - buf)));
  }
  return *this;
}

bool Logger::Enabled(Level level) const noexcept {
  return static_cast<int>(level) >= level_.load(std::memory_order_relaxed);
}

bool Logger::Enabled(Level level, std::string_view tag) const noexcept {
  if (static_cast<int>(level) < level_.load(std::memory_order_relaxed)) return false;
  Sink* sink = sink_.load(std::memory_order_acquire);
  if (sink == nullptr) return false;
  return sink->Enabled(level, tag);
}

int Logger::LogSlow(Level level, std::string_view tag, std::string_view message,
                    std::span<const FieldValue> fields, SourceLocation source) noexcept {
  Sink* sink = sink_.load(std::memory_order_acquire);
  if (sink == nullptr) return 0;
  const LogContext& ctx = CurrentContext();
  // 无上下文字段的常见路径：复用 thread_local 的 Record 存储并只覆盖每条会变化的字段，
  // 避免每条日志在栈上默认构造/清零整个 Record（约 272 字节）。
  // Record 只在本次 Sink::Write 调用期间有效（与 API 约定一致）。
  // 有 `LogContext`/`ContextScope` 但没有活动 trace、也没有上下文字段时同样可以复用
  // TLS Record：只覆盖每条会变化的字段即可（trace 无效时不存在 span/parent 继承，
  // 语义与逐条构造完全一致），避免每条日志在栈上清零整个 Record。
  const bool reusable_record = fields.empty() && ctx.fields.empty();
  if (reusable_record) {
    struct FastRecordSlot {
      Record record;
      char trace_hex[32];
      char span_hex[16];
      char parent_hex[16];
      // 六个上下文字符串的版本号：相同则不必重复拷贝（每个 `Request` 只变一次）。
      std::uint64_t ctx_generation = ~std::uint64_t{0};
      FastRecordSlot() noexcept {
        record.logger_name = std::string_view("uvpp");
        record.thread_id = CurrentThreadId();
      }
    };
    UVPP_LOG_TLS thread_local FastRecordSlot slot;
    Record& cached = slot.record;
    {
      cached.level = level;
      cached.timestamp_ns = UnixNanos();
      cached.process_id = CurrentProcessId();
      cached.process_name = ProcessName();
      cached.tag = tag.data() == nullptr ? "" : tag.data();
      cached.message = message;
      cached.source = source_enabled_.load(std::memory_order_relaxed) ? source : SourceLocation{};
      // trace/span：`LogContext` 显式值优先，否则取当前 span 上下文；hex 走栈缓冲，
      // 不再为每条日志分配两个 `std::string`（`TraceId::ToHex`）。
      const trace::TraceId trace_id = ctx.trace_id.valid() ? ctx.trace_id : trace::Current();
      cached.trace_id = trace_id;
      cached.span_id = {};
      cached.parent_span_id = {};
      if (!ctx.span_id.empty()) {
        cached.span_id = ViewOrEmpty(ctx.span_id);
      } else if (trace_id.valid()) {
        const trace::SpanContext span_ctx = trace::CurrentSpanContext();
        if (span_ctx.span.valid() && span_ctx.trace == trace_id) {
          cached.span_id = Hex64Into(slot.span_hex, span_ctx.span.value);
        }
      }
      if (!ctx.parent_span_id.empty()) {
        cached.parent_span_id = ViewOrEmpty(ctx.parent_span_id);
      } else if (trace_id.valid()) {
        const trace::SpanContext span_ctx = trace::CurrentSpanContext();
        if (span_ctx.parent.valid() && span_ctx.trace == trace_id) {
          cached.parent_span_id = Hex64Into(slot.parent_hex, span_ctx.parent.value);
        }
      }
      const std::uint64_t ctx_generation = detail::ContextGeneration();
      if (__builtin_expect(slot.ctx_generation != ctx_generation, 0)) {
        cached.request_id = ViewOrEmpty(ctx.request_id);
        cached.node_id = ViewOrEmpty(ctx.node_id);
        cached.service_name = ViewOrEmpty(ctx.service_name);
        cached.env = ViewOrEmpty(ctx.env);
        cached.host = ViewOrEmpty(ctx.host);
        cached.logger_name =
            ctx.logger_name.empty() ? std::string_view("uvpp") : ViewOrEmpty(ctx.logger_name);
        slot.ctx_generation = ctx_generation;
      }
      cached.fields = {};
      const int rc = sink->Write(cached);
      // 走每线程统计槽：单条一次全局 atomic 在多线程下会因同一条缓存行来回失效，
      // 实测两个线程写同一 Logger 时反而比单线程慢一倍。
      detail::FastStatAdd(this, rc == 0);
      return rc;
    }
  }
  Record record;
  record.level = level;
  record.timestamp_ns = UnixNanos();
  record.thread_id = CurrentThreadId();
  record.process_id = CurrentProcessId();
  record.process_name = ProcessName();
  record.coroutine_id = 0;
  record.tag = tag.data() == nullptr ? "" : tag.data();
  record.message = message;
  record.logger_name = ctx.logger_name.empty() ? std::string_view("uvpp") : ViewOrEmpty(ctx.logger_name);
  record.service_name = ViewOrEmpty(ctx.service_name);
  record.env = ViewOrEmpty(ctx.env);
  record.host = ViewOrEmpty(ctx.host);
  record.request_id = ViewOrEmpty(ctx.request_id);
  record.node_id = ViewOrEmpty(ctx.node_id);
  record.error_code = 0;
  if (source_enabled_.load(std::memory_order_relaxed)) record.source = source;

  // trace/span: LogContext 显式值优先；否则取当前 trace::Current()/SpanContext。
  // 无 trace 上下文（绝大多数日志）时不读取 SpanContext 的 TLS 拷贝。
  const trace::TraceId trace_id = ctx.trace_id.valid() ? ctx.trace_id : trace::Current();
  record.trace_id = trace_id;
  std::string span_hex;
  std::string parent_hex;
  if (!ctx.span_id.empty()) {
    record.span_id = ViewOrEmpty(ctx.span_id);
  } else if (trace_id.valid()) {
    const trace::SpanContext span_ctx = trace::CurrentSpanContext();
    if (span_ctx.span.valid() && span_ctx.trace == trace_id) {
      span_hex = span_ctx.span.ToHex();
      record.span_id = span_hex;
    }
  }
  if (!ctx.parent_span_id.empty()) {
    record.parent_span_id = ViewOrEmpty(ctx.parent_span_id);
  } else if (trace_id.valid()) {
    const trace::SpanContext span_ctx = trace::CurrentSpanContext();
    if (span_ctx.parent.valid() && span_ctx.trace == trace_id) {
      parent_hex = span_ctx.parent.ToHex();
      record.parent_span_id = parent_hex;
    }
  }

  // 字段视图必须活到 sink->Write 返回；常见 ≤16 个字段时栈内联，避免每条日志分配。
  std::array<FieldValue, 16> inline_views;
  std::vector<FieldValue> heap_views;
  if (!ctx.fields.empty() || !fields.empty()) {
    const std::size_t total = ctx.fields.size() + fields.size();
    FieldValue* out = inline_views.data();
    if (total > inline_views.size()) {
      heap_views.resize(total);
      out = heap_views.data();
    }
    std::size_t index = 0;
    for (const OwnedFieldValue& f : ctx.fields) {
      FieldValue& v = out[index++];
      v.key = f.key;
      v.kind = f.kind;
      v.text = f.text;
      v.i64 = f.i64;
      v.u64 = f.u64;
      v.f64 = f.f64;
      v.b = f.b;
    }
    for (const FieldValue& f : fields) out[index++] = f;
    record.fields = std::span<const FieldValue>(out, index);
  }

  const int rc = sink->Write(record);
  detail::FastStatAdd(this, rc == 0);
  return rc;
}

Stats Logger::stats() const noexcept {
  Stats out;
  out.written = written_.load(std::memory_order_relaxed);
  out.filtered = filtered_.load(std::memory_order_relaxed);
  out.no_sink = no_sink_.load(std::memory_order_relaxed);
  out.failed = failed_.load(std::memory_order_relaxed);
  detail::FastStatCollect(const_cast<Logger*>(this), &out);
  return out;
}

void Logger::ResetStats() noexcept {
  written_.store(0, std::memory_order_relaxed);
  filtered_.store(0, std::memory_order_relaxed);
  no_sink_.store(0, std::memory_order_relaxed);
  failed_.store(0, std::memory_order_relaxed);
  detail::FastStatReset(this);
}

Logger& Default() noexcept {
  static Logger logger;
  return logger;
}

namespace {
inline void AssignOrClear(std::string& dst, std::string_view src) {
  if (!src.empty()) {
    dst.assign(src);
  } else if (!dst.empty()) {
    dst.clear();
  }
}
}  // namespace

void CopyRecordInto(const Record& record, StoredRecord& stored) {
  stored.level = record.level;
  stored.timestamp_ns = record.timestamp_ns;
  stored.thread_id = record.thread_id;
  AssignOrClear(stored.tag, record.tag == nullptr ? std::string_view{}
                                                  : std::string_view(record.tag));
  // message 是最常非空的字段，直接 assign 复用槽位已有容量（稳态零分配）。
  stored.message.assign(record.message);
  stored.process_id = record.process_id;
  AssignOrClear(stored.process_name, record.process_name);
  stored.coroutine_id = record.coroutine_id;
  if (record.source.file != nullptr) {
    AssignOrClear(stored.file, record.source.file);
    stored.line = record.source.line;
    AssignOrClear(stored.function,
                  record.source.function == nullptr ? std::string_view{}
                                                    : std::string_view(record.source.function));
  } else {
    if (!stored.file.empty()) stored.file.clear();
    stored.line = 0;
    if (!stored.function.empty()) stored.function.clear();
  }
  AssignOrClear(stored.logger_name, record.logger_name);
  AssignOrClear(stored.service_name, record.service_name);
  AssignOrClear(stored.env, record.env);
  AssignOrClear(stored.host, record.host);
  stored.trace_id = record.trace_id;
  AssignOrClear(stored.span_id, record.span_id);
  AssignOrClear(stored.parent_span_id, record.parent_span_id);
  AssignOrClear(stored.request_id, record.request_id);
  AssignOrClear(stored.node_id, record.node_id);
  stored.error_code = record.error_code;
  if (record.fields.empty()) {
    if (!stored.fields.empty()) stored.fields.clear();
    return;
  }
  stored.fields.clear();
  stored.fields.reserve(record.fields.size());
  for (const FieldValue& f : record.fields) {
    OwnedFieldValue owned;
    owned.key.assign(f.key);
    owned.kind = f.kind;
    owned.text.assign(f.text);
    owned.i64 = f.i64;
    owned.u64 = f.u64;
    owned.f64 = f.f64;
    owned.b = f.b;
    stored.fields.push_back(std::move(owned));
  }
}

StoredRecord CopyRecord(const Record& record) {
  StoredRecord stored;
  CopyRecordInto(record, stored);
  return stored;
}

int MemorySink::Write(const Record& record) noexcept {
  StoredRecord stored = CopyRecord(record);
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
}  // namespace log
}  // namespace uvpp
