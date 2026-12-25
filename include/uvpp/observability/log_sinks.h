// uvpp - 内置日志目的地：控制台、文件滚动、异步队列、多路扇出、回调与平台原生日志。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/log_format.h>

#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {
namespace log {

/// 已完成格式化字节块的目的地接口。
class UVPP_API ByteSink {
 public:
  virtual ~ByteSink() = default;
  /// 返回 0 成功，其他值为负的 uv 错误码。
  virtual int Write(std::string_view bytes) noexcept = 0;
  virtual void Flush() noexcept {}
};

enum class ConsoleStream : std::uint8_t { kStdout = 0, kStderr };
enum class ColorMode : std::uint8_t { kAuto = 0, kAlways, kNever };

namespace detail_sink {

struct CommonOptions {
  Level level = Level::kTrace;  ///< Sink 级最低级别（Logger 级别之外再加一层过滤）
  std::vector<std::string> tag_prefixes;  ///< 空 = 全部；否则 tag 命中任一前缀才输出
  TimeZone timezone = TimeZone::kLocal;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  bool redact_sensitive = true;
  bool escape_newlines = false;
  bool include_empty = false;
  std::size_t max_record_bytes = 4096;
};

}  // namespace detail_sink

/// 控制台 Sink：stdout/stderr，TTY 自动颜色，每行自动补换行并刷新。
class UVPP_API ConsoleSink final : public Sink {
 public:
  struct Options {
    Level level = Level::kTrace;
    std::vector<std::string> tag_prefixes;
    std::string pattern;  ///< 空则使用默认模板
    bool json = false;
    bool otel_json = false;
    ConsoleStream stream = ConsoleStream::kStdout;
    ColorMode color = ColorMode::kAuto;
    TimeZone timezone = TimeZone::kLocal;
    TimestampPrecision precision = TimestampPrecision::kMilliseconds;
    bool redact_sensitive = true;
    bool escape_newlines = false;
    bool include_empty = false;
    std::size_t max_record_bytes = 4096;
    /// 测试/嵌入用：非空则覆盖 stdout/stderr（仍按 color 策略决定颜色）。
    std::FILE* stream_override = nullptr;
  };

  static Result<std::shared_ptr<ConsoleSink>> Create();
  static Result<std::shared_ptr<ConsoleSink>> Create(Options options);
  ~ConsoleSink() override;

  int Write(const Record& record) noexcept override;
  void Flush() noexcept;

  const Options& options() const noexcept;

 private:
  struct Impl;
  explicit ConsoleSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// 文件 Sink：追加写，可选按大小滚动（.1/.2/...）与保留个数。
class UVPP_API FileSink final : public Sink {
 public:
  struct Options {
    std::string path;
    Level level = Level::kTrace;
    std::vector<std::string> tag_prefixes;
    std::string pattern;  ///< 空则使用默认模板
    bool json = false;
    bool otel_json = false;
    TimeZone timezone = TimeZone::kLocal;
    TimestampPrecision precision = TimestampPrecision::kMilliseconds;
    bool redact_sensitive = true;
    bool escape_newlines = false;
    bool include_empty = false;
    std::size_t max_record_bytes = 4096;
    std::uint64_t rotate_bytes = 0;  ///< 0 = 不滚动
    std::size_t max_files = 5;       ///< 保留的历史文件数
    bool flush_each = false;
  };

  static Result<std::shared_ptr<FileSink>> Create(Options options);
  ~FileSink() override;

  int Write(const Record& record) noexcept override;
  void Flush() noexcept;
  void Close() noexcept;

 private:
  struct Impl;
  explicit FileSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// 有界队列异步 Sink 包装：业务线程只做拷贝+入队，后台线程调用内层 Sink。
class UVPP_API AsyncSink final : public Sink {
 public:
  enum class Overflow : std::uint8_t { kDropOldest = 0, kDropNewest, kBlock };

  struct Options {
    std::size_t capacity = 4096;
    Overflow overflow = Overflow::kDropOldest;
    std::uint32_t block_timeout_ms = 100;  ///< kBlock 模式等待上限；0 = 不限时
  };

  struct AsyncStats {
    std::uint64_t enqueued = 0;
    std::uint64_t dropped = 0;
    std::uint64_t written = 0;
    std::uint64_t failed = 0;
    std::size_t queue_depth = 0;
  };

  static Result<std::shared_ptr<AsyncSink>> Create(std::shared_ptr<Sink> inner);
  static Result<std::shared_ptr<AsyncSink>> Create(std::shared_ptr<Sink> inner,
                                                   Options options);
  ~AsyncSink() override;

  int Write(const Record& record) noexcept override;
  /// 等待已入队记录全部处理完成。
  void Flush() noexcept;
  /// 停止接收、排空队列并 join 后台线程；幂等。
  void Close() noexcept;
  AsyncStats stats() const noexcept;

 private:
  struct Impl;
  explicit AsyncSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// 多目的地扇出：同一记录分发给所有子 Sink，单个子项失败不影响其他子项。
class UVPP_API MultiSink final : public Sink {
 public:
  MultiSink() = default;
  explicit MultiSink(std::vector<std::shared_ptr<Sink>> sinks);

  void Add(std::shared_ptr<Sink> sink);
  std::size_t size() const;
  int Write(const Record& record) noexcept override;
  void Flush() noexcept;

 private:
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<Sink>> sinks_;
};

using RecordCallback = std::function<void(const Record&)>;
using StoredRecordCallback = std::function<void(const StoredRecord&)>;

/// 回调 Sink：方便把 uvpp 日志桥接到业务已有日志 SDK。
class UVPP_API CallbackSink final : public Sink {
 public:
  explicit CallbackSink(RecordCallback callback);
  explicit CallbackSink(StoredRecordCallback callback);
  int Write(const Record& record) noexcept override;

 private:
  RecordCallback callback_;
  StoredRecordCallback stored_callback_;
};

/// 平台原生日志 Sink（不支持的平台 `Write` 返回 `UV_ENOTSUP`）。
class UVPP_API AndroidLogSink final : public Sink {
 public:
  static Result<std::shared_ptr<AndroidLogSink>> Create(std::string tag = "uvpp");
  int Write(const Record& record) noexcept override;

 private:
  explicit AndroidLogSink(std::string tag) : tag_(std::move(tag)) {}
  std::string tag_;
};

class UVPP_API AppleLogSink final : public Sink {
 public:
  static Result<std::shared_ptr<AppleLogSink>> Create(std::string subsystem = "uvpp");
  int Write(const Record& record) noexcept override;

 private:
  explicit AppleLogSink(std::string subsystem) : subsystem_(std::move(subsystem)) {}
  std::string subsystem_;
};

class UVPP_API DebugOutputSink final : public Sink {
 public:
  static Result<std::shared_ptr<DebugOutputSink>> Create();
  int Write(const Record& record) noexcept override;
};

class UVPP_API SyslogSink final : public Sink {
 public:
  static Result<std::shared_ptr<SyslogSink>> Create(std::string ident = "uvpp");
  int Write(const Record& record) noexcept override;

 private:
  explicit SyslogSink(std::string ident) : ident_(std::move(ident)) {}
  std::string ident_;
};

// ---------------------------------------------------------------------------
// 极简默认 Logger 配置入口（内部维护一个默认 Sink 管线）
// ---------------------------------------------------------------------------

/// 用内置预设重建默认 Logger 的控制台输出，例如：
///   Setup(Preset::kConsoleDetail);
///   Setup(Preset::kJson, Level::kDebug);
UVPP_API Result<void> Setup(Preset preset, Level level = Level::kInfo);

/// 只替换当前默认控制台的文本模板（编译失败返回 UV_EINVAL）。
UVPP_API Result<void> SetPattern(std::string_view pattern);

/// 向默认输出追加控制台/文件/回调目的地（不改 Logger 级别）。
UVPP_API Result<void> AddConsole(ConsoleSink::Options options = {});
UVPP_API Result<void> AddFile(const std::string& path, FileSink::Options options = {});
UVPP_API Result<void> AddCallback(RecordCallback callback);

/// 把默认 Logger 恢复为未安装 Sink 的干净状态（测试/嵌入用）。
UVPP_API void ResetDefault();

}  // namespace log
}  // namespace uvpp
