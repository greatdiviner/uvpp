// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/trace.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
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

/// uvpp 统一日志出口回调接口：外部业务实现它即可替换日志后端，调用点不变。
/// `Write` 返回 0 表示成功；其他值按错误码计数并降级，不向业务传播异常。
class UVPP_API Sink {
 public:
  virtual ~Sink() = default;
  virtual int Write(const Record& record) noexcept = 0;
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
};

struct LoggerConfig;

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
  Result<void> Configure(const LoggerConfig& config);
  LoggerConfig config() const;

  int Trace(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kTrace, tag, message);
  }
  int Debug(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kDebug, tag, message);
  }
  int Info(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kInfo, tag, message);
  }
  int Warn(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kWarn, tag, message);
  }
  int Error(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kError, tag, message);
  }
  int Fatal(std::string_view tag, std::string_view message) noexcept {
    return Log(Level::kFatal, tag, message);
  }

  Stats stats() const noexcept;
  void ResetStats() noexcept;

 private:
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
  std::shared_ptr<const LoggerConfig> config_;
};

/// 默认日志器（uvpp 内部统一使用 `log::Default()` / 便捷函数）。
UVPP_API Logger& Default() noexcept;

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

/// 线程安全的内存 Sink：拷贝保存所有记录，便于测试与本地诊断。
struct StoredRecord {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;
  std::uint64_t thread_id = 0;
  std::string tag;
  std::string message;

  // v5.3 追加字段
  std::uint32_t process_id = 0;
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

/// 可选 Mars xlog 适配组件。默认构型 `UVPP_HAS_MARS_XLOG=0`，核心不链接 xlog，
/// `Create` 返回 `UV_ENOTSUP`；以 `-DUVPP_LOG_MARS_XLOG=ON` 编译时复用 xlog 的
/// mmap 环形缓冲、zlib/zstd 压缩与崩溃保日志能力，覆盖 Windows/Linux/Android/iOS/macOS。
class UVPP_API MarsXlog : public Sink {
 public:
  struct Options {
    std::string log_dir;    ///< 必填：xlog 日志文件目录
    std::string cache_dir;  ///< 必填：xlog mmap 缓存目录（独立目录，防止 SIGBUS）
    std::string name_prefix = "uvpp";
    std::string pub_key;
    Level min_level = Level::kDebug;
    bool sync_mode = false;     ///< false=异步（默认，生产推荐），true=同步
    bool compress = true;       ///< true=zlib 压缩，false=zstd（取决于 xlog 构建）
    int compress_level = 6;
    int cache_days = 0;         ///< 0 表示使用 xlog 默认策略
    std::uint64_t max_file_size = 0;  ///< 0 表示不按大小切分
    long max_alive_seconds = 0;       ///< 0 表示使用 xlog 默认保留期
    bool console = false;
  };

  static Result<std::unique_ptr<MarsXlog>> Create(const Options& options);
  ~MarsXlog() override;

  MarsXlog(const MarsXlog&) = delete;
  MarsXlog& operator=(const MarsXlog&) = delete;

  int Write(const Record& record) noexcept override;
  void Flush() noexcept;
  void Close() noexcept;

  /// 当前二进制是否编译进了 Mars xlog 适配。
  static bool available() noexcept;

 private:
  struct Impl;
  explicit MarsXlog(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace log
}  // namespace uvpp

/// 捕获当前调用点源码位置，供 `Logger::LogAt` 使用。
#define UVPP_SOURCE_LOCATION() \
  ::uvpp::log::SourceLocation { __FILE__, static_cast<std::uint32_t>(__LINE__), __func__ }

#define UVPP_LOG_AT(logger, level, tag, message) \
  ((logger).LogAt((level), (tag), (message), UVPP_SOURCE_LOCATION()))

#define UVPP_LOG_TRACE(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kTrace, (tag), (message), UVPP_SOURCE_LOCATION()))
#define UVPP_LOG_DEBUG(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kDebug, (tag), (message), UVPP_SOURCE_LOCATION()))
#define UVPP_LOG_INFO(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kInfo, (tag), (message), UVPP_SOURCE_LOCATION()))
#define UVPP_LOG_WARN(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kWarn, (tag), (message), UVPP_SOURCE_LOCATION()))
#define UVPP_LOG_ERROR(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kError, (tag), (message), UVPP_SOURCE_LOCATION()))
#define UVPP_LOG_FATAL(tag, message) \
  (::uvpp::log::Default().LogAt(::uvpp::log::Level::kFatal, (tag), (message), UVPP_SOURCE_LOCATION()))
