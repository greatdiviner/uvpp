// uvpp - 日志模板与格式化器（文本 / JSON）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/observability/log.h>

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace uvpp {
namespace log {

class ByteSink;

/// 内置输出预设；`PatternForPreset` 返回对应文本模板（JSON 预设由 `Preset::kJson`/`kOtelJson` 触发）。
enum class Preset : std::uint8_t {
  kDefault = 0,
  kConsole,
  kConsoleDetail,
  kGlog,
  kLog4j,
  kJson,
  kOtelJson,
};

UVPP_API const char* PatternForPreset(Preset preset) noexcept;
UVPP_API bool IsJsonPreset(Preset preset) noexcept;

enum class TimeZone : std::uint8_t { kLocal = 0, kUtc };
enum class TimestampPrecision : std::uint8_t {
  kSeconds = 0,
  kMilliseconds = 3,
  kMicroseconds = 6,
  kNanoseconds = 9,
};

/// 自定义格式器接口：返回 0 成功，缓冲区不足返回 `UV_ENOBUFS`；无异常。
class UVPP_API Formatter {
 public:
  virtual ~Formatter() = default;
  virtual int Format(const Record& record, std::span<char> out,
                     std::size_t* written) const noexcept = 0;
  /// 模板是否等价于只输出 `record.message`（Sink 可据此跳过虚调用直接写消息）。
  virtual bool IsMessageOnly() const noexcept { return false; }
  /// 是否支持不构造完整 Record 的默认模板直达快路径（timestamp/level/tag/message）。
  virtual bool HasDefaultFastFormat() const noexcept { return false; }
  virtual int FormatDefaultFast(Level level, std::uint64_t timestamp_ns,
                                std::string_view tag, std::string_view message,
                                std::span<char> out, std::size_t* written) const noexcept {
    (void)level;
    (void)timestamp_ns;
    (void)tag;
    (void)message;
    (void)out;
    (void)written;
    return -1;
  }
};

using FormatterPtr = std::shared_ptr<Formatter>;

struct TextFormatterOptions {
  std::string pattern;  ///< 空则使用 `Preset::kDefault`
  TimeZone timezone = TimeZone::kLocal;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  bool color = false;             ///< 是否输出 `{level:color}` ANSI 颜色
  bool redact_sensitive = true;
  bool escape_newlines = false;
  std::size_t max_output_bytes = 4096;
};

/// 预编译文本模板格式器。模板在 Create 时解析一次，Format 只线性渲染。
class UVPP_API TextFormatter final : public Formatter {
 public:
  static Result<std::shared_ptr<TextFormatter>> Create(TextFormatterOptions options);
  ~TextFormatter() override;

  int Format(const Record& record, std::span<char> out,
             std::size_t* written) const noexcept override;
  bool IsMessageOnly() const noexcept override;
  bool HasDefaultFastFormat() const noexcept override;
  int FormatDefaultFast(Level level, std::uint64_t timestamp_ns,
                        std::string_view tag, std::string_view message,
                        std::span<char> out, std::size_t* written) const noexcept override;
  const std::string& pattern() const;

 private:
  struct Impl;
  explicit TextFormatter(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
};

struct JsonFormatterOptions {
  TimeZone timezone = TimeZone::kUtc;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  bool include_empty = false;
  bool redact_sensitive = true;
  bool otel_fields = false;  ///< 使用 OTel 风格字段名（severity_text/body/attributes）
  /// 精简模式：省略同进程/同日志器恒定的 `pid`/`tid`/`process`/`logger` 四个字段
  /// （它们由文件维度与部署信息即可确定），用于压缩单行体积、降低落盘与采集带宽。
  /// `tag`/`service`/`env`/`host`/`request_id`/`node_id` 仍然保留。
  bool lean = false;
  /// 无结构化字段时不输出空 `"attributes":{}`（每条省 15 字节）。
  bool omit_empty_attributes = false;
  /// 省略部署期恒定的 `service`/`env`/`host`（它们由进程启动参数与主机事实即可确定）。
  bool drop_deployment = false;
  /// 省略调用点 `file`/`line`/`function`（高频写入时同一 tag 的调用点高度集中）。
  bool drop_caller = false;
  /// 省略 `severity_number`（保留可读的 `level`，OTel 消费者才需要数字级别）。
  bool drop_severity_number = false;
  /// `attributes` 只保留真正的结构化字段，不再重复外层已有的 `tag`/`process`/`logger`/
  /// `service`/`env`/`host`/`request_id`/`node_id`。
  ///
  /// 默认开启（v7.13.0）：外层已经逐字段输出这些值，`attributes` 里再重复一遍既让每条记录
  /// 多 150 字节左右，又让每条多 8 次转义与拼接（实测约 -21% 耗时）。需要旧的重复形态时
  /// 显式设回 `false`。
  bool attributes_dedup = true;
  /// 便捷预设：一次性打开 `lean` 与上述五项裁剪，并打开下方的 `short_keys`，得到最小的
  /// 可变字段集（`t`/`l`/`g`/`m`/`a` 与调用方自己带的结构化字段）。
  bool minimal = false;
  /// 把恒定出现的外层键压缩成单字母（`timestamp`→`t`、`level`→`l`、`tag`→`g`、
  /// `message`→`m`、`attributes`→`a`），时间戳改用 ISO 8601 basic 形式
  /// （`20270102T030405.678Z` / `...678+0800`），级别写单字母（T/D/I/W/E/F）。
  /// 200k×32 B 的实测里每条从 122 B 降到 94–98 B（-20%），时间戳与键名的拼接次数不变。
  /// 可选字段（`trace_id`/`request_id`/`error` 等）保持可读原名，便于排障。
  /// `minimal = true` 会把它一并打开。
  bool short_keys = false;
  std::size_t max_output_bytes = 8192;
};

/// 单行 NDJSON 格式器：字段顺序稳定、字符串与非法 UTF-8 正确转义。
class UVPP_API JsonFormatter final : public Formatter {
 public:
  static Result<std::shared_ptr<JsonFormatter>> Create(JsonFormatterOptions options = {});
  ~JsonFormatter() override;

  int Format(const Record& record, std::span<char> out,
             std::size_t* written) const noexcept override;

 private:
  struct Impl;
  explicit JsonFormatter(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
};

/// 一个 Logger 的完整配置（v5.3 新增；旧 `SetLevel/SetSink` 保持兼容）。
struct LoggerOptions {
  Level min_level = Level::kInfo;
  std::string pattern = "{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level}] [{tag}] {message}";
  TimeZone timezone = TimeZone::kLocal;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  bool source_enabled = true;
  bool redact_sensitive = true;
  bool escape_newlines = false;
  bool include_empty = false;
  std::size_t max_record_bytes = 4096;
  FormatterPtr formatter;                  ///< 为空时按 pattern 创建 TextFormatter
  std::shared_ptr<ByteSink> destination;   ///< 为空时输出到 stdout
  std::vector<std::string> tag_prefixes;   ///< 仅接收匹配前缀的 tag；空 = 全部
};


}  // namespace log
}  // namespace uvpp
