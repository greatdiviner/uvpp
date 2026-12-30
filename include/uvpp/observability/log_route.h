// uvpp - 日志路由：按「稳定进程名 × 模块」把日志分流到不同文件 / 目录 / 目的地。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_mmap.h>
#include <uvpp/observability/log_sinks.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace log {

// ---------------------------------------------------------------------------
// 路径模板（跨平台：只拼路径字符串，建目录/建文件走 std::filesystem）
// ---------------------------------------------------------------------------

/// 展开日志路径模板：
///   {process}        当前进程稳定名称（`ProcessName()`，如 main / worker）
///   {pid}            当前进程 PID（仅排查用；不要用于需要跨重启稳定的文件名）
///   {date}           本地日期 yyyymmdd
///   {date:<fmt>}     本地日期按 strftime 格式展开，如 {date:%Y-%m}、{date:%Y/%m}
/// 未知的 `{token}` 与不成对的 `{` 原样保留。
UVPP_API std::string ExpandPathTemplate(std::string_view pattern);

// ---------------------------------------------------------------------------
// 路由器（Sink）
// ---------------------------------------------------------------------------

/// 一条路由规则：`process` 精确匹配（空 = 任意进程）且 tag 命中任一模块前缀
/// （空 = 任意模块）。规则按添加顺序排列，先加的优先级更高。
struct RouteRule {
  std::string process;
  std::vector<std::string> modules;
  std::shared_ptr<Sink> sink;
};

/// 按「进程 × 模块」首匹配的互斥路由器，本身是一个 `Sink`。
///
/// - **互斥**：第一条命中的规则接收记录并直接返回，不会再写后续规则或兜底，
///   因此不会出现 `MultiSink` 那种「专属文件 + 兜底文件各写一份」的重复。
/// - **兜底**：没有任何规则命中的记录交给 `Options::fallback`；未设置兜底时丢弃并计数。
/// - **无锁热路径**：`AddRule` 生成新的只读快照并原子替换，`Write` 只做一次原子读 +
///   线性前缀匹配。适合启动阶段装好规则，之后只写不读。
/// - 级别过滤由目的地自己的 `level`（`FileSink::Options::level` / `MmapSink::Options::level`）
///   完成，路由器只按进程与模块名匹配，语义单一。
class UVPP_API RouterSink final : public Sink {
 public:
  struct Options {
    std::shared_ptr<Sink> fallback;  ///< 未命中任何规则的记录写这里；空 = 丢弃并计入 unmatched
  };

  struct Stats {
    std::uint64_t routed = 0;     ///< 命中规则且写入成功
    std::uint64_t fallback = 0;   ///< 未命中规则、交给 fallback 且写入成功
    std::uint64_t unmatched = 0;  ///< 未命中规则且没有 fallback（丢弃）
    std::uint64_t failed = 0;     ///< 命中的 sink 返回非 0 的条数
  };

  static Result<std::shared_ptr<RouterSink>> Create();
  static Result<std::shared_ptr<RouterSink>> Create(Options options);
  ~RouterSink() override;

  /// 追加规则（优先级低于已添加的规则）。`sink` 为空、`process` 含非法字符或过长返回 UV_EINVAL。
  Result<void> AddRule(RouteRule rule);
  std::size_t rule_count() const noexcept;

  int Write(const Record& record) noexcept override;
  /// 刷新所有规则目的地与兜底目的地（File / Console / Async / Mmap / Multi / Router）。
  void Flush() noexcept;
  Stats stats() const noexcept;

 private:
  struct Impl;
  explicit RouterSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// 目的地构造（模板展开 + 自动建目录 + 可选异步包装）
// ---------------------------------------------------------------------------

/// 展开 `options.path`（路径模板）后创建 `FileSink`；父目录不存在会自动逐级创建。
/// `async_` 为 true 时外层包一个 `AsyncSink`（业务线程只拷贝入队，后台线程格式化写盘）。
/// 目录创建与文件打开都走跨平台实现（POSIX / Windows / Android / iOS / macOS）。
UVPP_API Result<std::shared_ptr<Sink>> OpenFileDestination(
    FileSink::Options options, bool async_ = false, AsyncSink::Options async_options = {});

/// 平铺配额目的地：展开 `directory` 中的路径模板后创建 `FlatFileSink`
/// （`<module>.<process>.<yyyymmdd>.<seq>.log` 全部平铺，无子目录；按单文件上限切分、
/// 按 module×process 配额回收旧文件并压缩为 `.log.zip`）。`async_` 为 true 时外包 `AsyncSink`。
UVPP_API Result<std::shared_ptr<Sink>> OpenFlatFileDestination(
    FlatFileOptions options, bool async_ = false, AsyncSink::Options async_options = {});

/// 展开 `options.log_dir` / `cache_dir` / `name_prefix` 模板后创建 `MmapSink`。
/// 注意 mmap 文件是 `<cache_dir>/<name_prefix>.mmap`，同一目录下每个进程的 `name_prefix`
/// 必须唯一；把 `{process}` 放进 `log_dir` 或 `name_prefix` 即可天然隔离多进程。
/// 未启用 `UVPP_LOG_MMAP` 时返回 UV_ENOTSUP。
UVPP_API Result<std::shared_ptr<Sink>> OpenMmapDestination(
    MmapSink::Options options, bool async_ = false, AsyncSink::Options async_options = {});

// ---------------------------------------------------------------------------
// 声明式配置入口
// ---------------------------------------------------------------------------

enum class RouteKind : std::uint8_t { kFile = 0, kMmap, kFlat };

/// 一条声明式路由：模块前缀 → 目的地。
/// 复用 `FileSink::Options` / `MmapSink::Options`，其中的路径字段按模板展开
/// （`{process}` / `{date}` / `{date:<fmt>}` / `{pid}`），其余字段（格式、级别、滚动等）原样生效。
/// `kind == kFlat` 时走平铺配额布局：`<module>.<process>.<yyyymmdd>.<seq>.log` 全部直接写在
/// 同一个目录下（无子目录），由 `flat` 描述（其中未填的目录/模块/大小/配额继承
/// `ProcessLoggerOptions` 的默认值）。
struct RouteSpec {
  std::string process;               ///< 空 = 任意进程；非空需精确等于本进程的 ProcessName()
  std::vector<std::string> modules;  ///< tag 前缀；空 = 任意模块（可作兜底规则）
  /// kFlat 文件名里的模块段；空 = 取 modules 第一个前缀去掉尾部 `.`/`/`/`:` 并清洗非法字符。
  std::string module_name;
  RouteKind kind = RouteKind::kFile;
  FileSink::Options file;  ///< kind == kFile：`file.path` 支持路径模板
  MmapSink::Options mmap;  ///< kind == kMmap：`log_dir` / `cache_dir` / `name_prefix` 支持模板
  FlatFileOptions flat;    ///< kind == kFlat：平铺配额文件选项（格式字段用 flat.file）
};

/// 一步安装「进程 × 模块」日志管线的配置。
struct ProcessLoggerOptions {
  /// 本进程稳定名（Android 风格进程名，如 "main" / "worker"）；空 = 保持当前 ProcessName()。
  std::string process_name = "main";
  Level min_level = Level::kInfo;  ///< 默认 Logger 的最低级别
  /// true：本次创建的每个 File / Mmap 目的地都外包一层 AsyncSink（共用 async_options）。
  bool async = false;
  AsyncSink::Options async_options{};
  /// 所有平铺文件（routes 中 kFlat 与兜底）共用的统一输出目录：目录内直接平铺
  /// `<module>.<process>.<yyyymmdd>.<seq>.log` / `.log.zip`，不建子目录。支持路径模板。
  std::string directory = "logs";
  /// 未命中任何 routes 的记录写到 `<directory>/<default_module>.<process>.<date>.<seq>.log`；
  /// 空串 = 不设兜底（未命中记录丢弃并计入 RouterSink::stats().unmatched）。
  std::string default_module = "default";
  /// 兜底文件的平铺配额配置；`directory` / `module` / `process` 为空时分别取
  /// `ProcessLoggerOptions::directory` / `default_module` / 当前进程名；其余字段（file_bytes、
  /// quota_bytes、compress_old、max_archives、file 格式）按 `FlatFileOptions` 默认或显式配置。
  FlatFileOptions default_flat{};
  /// 按顺序首匹配。规则表可多进程共用：`process` 非空且不等于本进程名的规则在安装时直接跳过，
  /// 不会在本进程里提前建文件或打开别的进程的 mmap。
  std::vector<RouteSpec> routes;
};

/// 单个目的地的运行期统计快照。
struct ProcessLogDestinationStats {
  std::string process;   ///< 目的地对应的进程名
  std::string module;    ///< 模块名（平铺 module / 路由派生模块 / 兜底 default_module）
  RouteKind kind = RouteKind::kFile;
  bool has_flat = false;  ///< true：`flat` 有效（FlatFileSink 或平铺模式 MmapSink 底层）
  FlatFileSink::Stats flat{};
  bool has_mmap = false;  ///< true：`mmap` 有效
  MmapSinkStats mmap{};
};

/// `SetupProcessLogger` 返回的管线运行期统计快照类型。
struct ProcessLoggerStats {
  RouterSink::Stats router{};
  std::vector<ProcessLogDestinationStats> destinations;
};

/// `SetupProcessLogger` 返回的运行期日志统计句柄（线程安全，可随时读取）。
/// 句柄持有各目的地的共享指针，即使之后替换了默认 Logger 也能继续读取原管线统计。
class UVPP_API ProcessLoggerHandle {
 public:
  ProcessLoggerHandle() noexcept = default;
  bool valid() const noexcept { return impl_ != nullptr; }
  /// 读取当前 RouterSink 总统计 + 各 module×process 目的地统计（写入量、压缩数、
  /// 活跃/配额占用等）。
  ProcessLoggerStats stats() const;
  /// 刷新管线内全部目的地（含 AsyncSink 队列与 FlatFileSink 后台压缩队列）。
  void Flush() const noexcept;

 private:
  struct Impl;
  explicit ProcessLoggerHandle(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
  friend Result<ProcessLoggerHandle> SetupProcessLogger(const ProcessLoggerOptions&);
};

/// 安装默认 Logger 的进程级日志管线：
/// 设置进程名 → 按 routes 顺序建目的地并组成 `RouterSink` → 挂上平铺兜底文件 →
/// 设级别并替换 `Default()` 的 Sink（会替换掉之前 `Setup/AddFile/...` 装好的管线）。
/// 返回的句柄可用于运行期读取各 module×process 的写入/压缩/配额占用统计。
UVPP_API Result<ProcessLoggerHandle> SetupProcessLogger(const ProcessLoggerOptions& options);

}  // namespace log
}  // namespace uvpp
