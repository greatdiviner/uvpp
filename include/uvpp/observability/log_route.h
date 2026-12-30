// uvpp - 日志路由：按「稳定进程名 × 模块」把日志分流到不同文件（统一 mmap 持久化）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/log.h>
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
  /// 规则级最低级别（默认 kTrace = 不额外过滤）；可在运行期用 RouterSink::SetRuleLevel 调整。
  Level min_level = Level::kTrace;
};

/// 按「进程 × 模块」首匹配的互斥路由器，本身是一个 `Sink`。
///
/// - **互斥**：第一条命中的规则接收记录并直接返回，不会再写后续规则或兜底，
///   因此不会出现 `MultiSink` 那种「专属文件 + 兜底文件各写一份」的重复。
/// - **兜底**：没有任何规则命中的记录交给 `Options::fallback`；未设置兜底时丢弃并计数。
/// - **无锁热路径**：`AddRule` 生成新的只读快照并原子替换，`Write` 只做一次原子读 +
///   线性前缀匹配。适合启动阶段装好规则，之后只写不读。
/// - 级别过滤由目的地自己的 `FileSink::Options::level` 完成，路由器只按进程与模块名匹配。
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
  /// 运行期调整某条规则的最低级别（规则索引从 0 起，按 AddRule 顺序）；非法索引返回 UV_EINVAL。
  Result<void> SetRuleLevel(std::size_t rule_index, Level min_level);
  /// 运行期调整兜底目的地（fallback）的最低级别。
  Result<void> SetFallbackLevel(Level min_level);

  int Write(const Record& record) noexcept override;
  bool Enabled(Level level, std::string_view tag) const noexcept override;
  /// 刷新所有规则目的地与兜底目的地。
  void Flush() noexcept;
  Stats stats() const noexcept;

 private:
  struct Impl;
  friend int detail::FastRouterWriteImpl(void*, Level, std::string_view, std::string_view,
                                         SourceLocation, bool) noexcept;
  explicit RouterSink(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// 目的地构造：只创建统一的 FileSink（mmap 环形 WAL，永不丢日志）
// ---------------------------------------------------------------------------

/// 展开 `directory` / `cache_dir` / `module` / `process` 模板后创建统一 `FileSink`。
/// 固定使用平铺配额布局，目录自动逐级创建。
UVPP_API Result<std::shared_ptr<Sink>> OpenFileDestination(FileSink::Options options);

// ---------------------------------------------------------------------------
// 声明式配置入口
// ---------------------------------------------------------------------------

/// 一条声明式路由：模块前缀 → 文件目的地。
/// `file` 使用统一 `FileSink::Options`（按 `directory`/`module`/`process` 平铺配额布局）；
/// 未填写的目录/模块/进程/持久化参数继承 `ProcessLoggerOptions`。
struct RouteSpec {
  std::string process;               ///< 空 = 任意进程；非空需精确等于本进程的 ProcessName()
  std::vector<std::string> modules;  ///< tag 前缀；空 = 任意模块（可作兜底规则）
  /// 文件名模块段；空 = 取 modules 第一个前缀去掉尾部 `.`/`/`/`:` 并清洗非法字符。
  std::string module_name;
  FileSink::Options file;            ///< 统一文件 Sink 选项（自动 mmap 持久化）
};

/// 一步安装「进程 × 模块」文件日志管线的配置。
struct ProcessLoggerOptions {
  /// 本进程稳定名（Android 风格进程名，如 "main" / "worker"）；空 = 保持当前 ProcessName()。
  std::string process_name = "main";
  Level min_level = Level::kInfo;  ///< 默认 Logger 的最低级别
  /// 平铺文件统一输出目录：目录内直接平铺 `<module>.<process>.<yyyymmdd>.<seq>.log`，
  /// 不建子目录；隐藏的 `.<module>.<process>.mmap` 是 mmap 持久化 WAL。支持路径模板。
  std::string directory = "logs";
  /// 未命中任何 routes 的记录写到 `<directory>/<default_module>.<process>.<date>.<seq>.log`；
  /// 空串 = 不设兜底（未命中记录丢弃并计入 RouterSink::stats().unmatched）。
  std::string default_module = "default";
  /// 兜底文件选项；`directory` / `module` / `process` 为空时继承上面的默认值。
  FileSink::Options default_file{};
  /// 按顺序首匹配。规则表可多进程共用：`process` 非空且不等于本进程名的规则在安装时直接跳过，
  /// 不会在本进程里提前打开别的进程的 mmap 文件。
  std::vector<RouteSpec> routes;
};

/// 单个文件目的地的运行期统计快照。
struct ProcessLogDestinationStats {
  std::string process;   ///< 目的地对应的进程名
  std::string module;    ///< 模块名（路由派生模块 / 兜底 default_module）
  FileSink::Stats file{};    ///< 统一 FileSink 统计（写入/刷盘/恢复/配额/压缩）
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
  /// 读取当前 RouterSink 总统计 + 各 module×process 文件目的地统计。
  ProcessLoggerStats stats() const;
  /// 运行期按目的地模块名调整最低级别（无需重建管线）；module_name 不存在返回 UV_ENOENT。
  Result<void> SetModuleLevel(std::string_view module_name, Level min_level) const;
  /// 刷新管线内全部文件目的地（mmap WAL 刷盘 + 后台压缩队列排空）。
  void Flush() const noexcept;

 private:
  struct Impl;
  explicit ProcessLoggerHandle(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
  friend Result<ProcessLoggerHandle> SetupProcessLogger(const ProcessLoggerOptions&);
};

/// 安装默认 Logger 的进程级文件日志管线：
/// 设置进程名 → 按 routes 顺序建 FileSink 并组成 `RouterSink` → 挂上兜底文件 →
/// 设级别并替换 `Default()` 的 Sink。所有文件目的地自动启用 mmap WAL，进程崩溃不丢日志。
UVPP_API Result<ProcessLoggerHandle> SetupProcessLogger(const ProcessLoggerOptions& options);

}  // namespace log
}  // namespace uvpp
