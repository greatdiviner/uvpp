// uvpp - 内置日志目的地：控制台、文件滚动、异步队列、多路扇出、回调与平台原生日志。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/log_format.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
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
/// 控制台输出去向：默认自动选择平台原生日志（Android logcat / iOS os_log），
/// 其余平台（Windows/Linux/macOS）及 stream_override 使用标准输出/错误流。
enum class ConsoleTarget : std::uint8_t { kAuto = 0, kStdio, kNative };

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

/// 统一控制台 Sink：平台原生日志或标准终端输出，TTY 自动颜色，每行自动补换行并刷新。
/// 这是日志模块唯一支持的控制台输出 Sink。
namespace detail {
#if defined(__GNUC__) || defined(__clang__)
__attribute__((visibility("hidden")))
#endif
int FastWriteConsoleImpl(void*, Level, std::string_view, std::string_view) noexcept;
#if defined(__GNUC__) || defined(__clang__)
__attribute__((visibility("hidden")))
#endif
int FastWriteFileImpl(void*, Level, std::string_view, std::string_view,
                      SourceLocation, bool) noexcept;
}  // namespace detail

class UVPP_API ConsoleSink final : public Sink {
 public:
  struct Options {
    Level level = Level::kTrace;
    std::vector<std::string> tag_prefixes;
    std::string pattern;  ///< 空则使用默认模板
    bool json = false;
    bool otel_json = false;
    bool json_lean = false;
    bool json_minimal = false; ///< 见 JsonFormatterOptions::minimal（隐含 lean）
    bool json_attributes_dedup = true; ///< 见 JsonFormatterOptions::attributes_dedup（默认开启，设回 false 得到旧的重复形态）
    ConsoleStream stream = ConsoleStream::kStdout;
    ColorMode color = ColorMode::kAuto;
    ConsoleTarget target = ConsoleTarget::kAuto;  ///< 默认按平台自动选择
    std::string platform_tag = "uvpp";            ///< Android logcat tag / iOS subsystem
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
  bool Enabled(Level level, std::string_view tag) const noexcept override;

  const Options& options() const noexcept;

 private:
  friend int detail::FastWriteConsoleImpl(void*, Level, std::string_view, std::string_view) noexcept;
  struct Impl;
  explicit ConsoleSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

/// 日志归档格式：kZip → `<name>.log.zip`；kGzip → `<name>.log.gz`。
enum class ArchiveFormat : std::uint8_t { kZip = 0, kGzip };

/// 统一文件 Sink：所有落盘日志都先写入 mmap 环形 WAL，再由后台刷盘线程归档成文本。
///
/// 这是日志模块唯一支持的文件输出 Sink，只采用平铺配额布局：
/// `<directory>/<module>.<process>.<yyyymmdd>.<seq>.log`，目录下无子目录；
/// 单个文件写满 `file_bytes` 后滚动序号，超限旧文件压缩为 `.log.zip`/`.log.gz`
/// （或在关闭压缩时直接删除）。
///
/// `quota_bytes` 按 **sink 实例** 计（不是按 module×process 跨进程合计）：同一个
/// module×process 被多个进程写同一个目录时，每个进程各自算自己的环，且**绝不驱逐、绝不续写
/// 属于对端的活跃文件**（判据是文件 mtime 与本实例创建时刻）。需要跨进程控总量时，要么让
/// 所有写入收敛到同一个实例（推荐），要么由上层按进程数把 `quota_bytes` 均分。
///
/// 写路径只做格式化 + 写 mmap 环形 WAL，不丢日志：环满时同步刷盘腾出空间后重试，不会丢弃
/// 任何一条记录；进程崩溃后，下次 `Create` 会从 mmap 校验恢复已写未刷的帧到归档文件。
/// `sync_flush=true` 时额外 msync，覆盖掉电/OS 崩溃场景（默认只保证进程崩溃不丢）。
class UVPP_API FileSink final : public Sink {
 public:
  struct Stats {
    std::uint64_t written = 0;              ///< 成功写入 WAL 的记录数
    std::uint64_t enqueued = 0;             ///< 写入 mmap 环形缓冲的帧数
    std::uint64_t flushed = 0;              ///< 成功刷入归档文本的帧数
    std::uint64_t recovered = 0;            ///< 启动恢复的崩溃残留帧数
    std::uint64_t failed = 0;               ///< 记录写入失败数（格式/IO/超长）
    std::uint64_t io_errors = 0;            ///< 映射/归档 IO 错误次数
    std::uint64_t dropped = 0;              ///< 丢弃帧数（无丢失设计，恒为 0）
    /// `failed` 的子集：行本身写不进去的失败（格式化后超过 `max_record_bytes` 或超过单个分片
    /// 上限）。它和 IO/映射错误不同——调大上限就能立刻恢复，所以单独暴露。
    std::uint64_t overlong_records = 0;
    /// 背压水位：已受理但还没进最终 `.log` 的字节数（WAL 窗口里待 pwrite 的部分）。
    /// mapped 模式写入即可见，恒为 0。它持续等于 `file_bytes` 附近说明写入慢于产生速度。
    std::uint64_t pending_bytes = 0;
    std::uint64_t rotations = 0;            ///< 归档文件滚动/跨日切换次数
    std::uint64_t compressed = 0;           ///< 旧日志压缩次数
    std::uint64_t deleted = 0;              ///< 旧日志删除次数
    std::uint64_t archives_removed = 0;     ///< 因 max_archives 清理的归档数
    std::uint64_t compress_failed = 0;      ///< 压缩失败次数
    std::uint64_t pending_compressions = 0; ///< 排队中/进行中的后台压缩任务数
    std::uint64_t active_bytes = 0;         ///< 活跃 .log 总字节
    std::uint64_t active_files = 0;         ///< 活跃 .log 文件数
    std::uint64_t archived_files = 0;       ///< 归档文件数
    std::uint64_t quota_bytes = 0;          ///< 生效配额
    std::uint64_t archive_bytes = 0;        ///< 累计归档文本字节数
    std::uint64_t flushes = 0;              ///< Flush 调用次数
    std::string current_path;               ///< 当前归档/目标文件路径
  };

  struct Options {
    /// 平铺输出目录（必填，自动创建）；所有日志文件直接平铺在此目录。
    std::string directory;
    std::string module = "default";
    std::string process;  ///< 空 = 创建时的 ProcessName()
    Level level = Level::kTrace;
    std::vector<std::string> tag_prefixes;
    std::string pattern;
    bool json = false;
    bool otel_json = false;
    bool json_lean = false;
    bool json_minimal = false; ///< 见 JsonFormatterOptions::minimal（隐含 lean）
    bool json_attributes_dedup = true; ///< 见 JsonFormatterOptions::attributes_dedup（默认开启，设回 false 得到旧的重复形态）
    TimeZone timezone = TimeZone::kLocal;
    TimestampPrecision precision = TimestampPrecision::kMilliseconds;
    bool redact_sensitive = true;
    bool escape_newlines = false;
    bool include_empty = false;
    std::size_t max_record_bytes = 4096;
    bool flush_each = false;         ///< true：每条记录写入后同步刷盘归档
    std::size_t io_buffer_bytes = 64 * 1024;
    // 平铺配额布局
    std::uint64_t file_bytes = 1u << 20;
    std::uint64_t quota_bytes = 3u << 20;  ///< 0 = 不限制
    bool compress_old = true;
    ArchiveFormat archive_format = ArchiveFormat::kZip;
    std::size_t max_archives = 0;
    bool async_compress = true;
    // mmap 环形 WAL
    std::uint64_t ring_bytes = 4u << 20;
    std::string cache_dir;  ///< mmap 文件目录；空 = 目标目录/文件所在目录
    std::chrono::milliseconds flush_interval{500};  ///< 后台刷盘间隔；0 = 仅按需/手动 Flush
    bool sync_flush = false;   ///< true：每次刷盘后 msync，覆盖掉电/OS 崩溃
    /// true：真正的单次拷贝落盘——直接 mmap 最终 .log 文件并就地写入，跳过隐藏 WAL 的
    /// 二次 pwrite 拷贝（崩溃时文件内容仍在 MAP_SHARED 页缓存中；配合 sync_flush 可落盘）。
    /// 默认 false 保持隐藏 WAL + 批量 pwrite 的既有语义。
    bool zero_copy = false;
    bool prefault = true;      ///< 新建 mmap 时预热环形区页表
  };

  static Result<std::shared_ptr<FileSink>> Create(Options options);
  ~FileSink() override;

  int Write(const Record& record) noexcept override;
  bool Enabled(Level level, std::string_view tag) const noexcept override;
  int WriteBatch(std::span<const Record> records) noexcept;
  void Flush() noexcept;
  void Close() noexcept;
  Stats stats() const noexcept;
  std::string mmap_path() const;

 private:
  friend int detail::FastWriteFileImpl(void*, Level, std::string_view, std::string_view,
                                       SourceLocation, bool) noexcept;
  struct Impl;
  explicit FileSink(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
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
/// 追加平铺目录文件目的地；`directory` 为空返回 UV_EINVAL。
UVPP_API Result<void> AddFile(const std::string& directory, FileSink::Options options = {});

/// 把默认 Logger 恢复为未安装 Sink 的干净状态（测试/嵌入用）。
UVPP_API void ResetDefault();

}  // namespace log
}  // namespace uvpp
