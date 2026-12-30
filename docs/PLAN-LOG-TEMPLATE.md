# PLAN-LOG-TEMPLATE：可定制日志输出模板、字段与多目的地

> 状态：**已实现（v5.3.0 核心落地；后续可选项见 §12）**。
> 输入需求：uvpp 的 log 模块要能定制 log 输出模板（时间戳、级别等以什么格式、输出到什么地方），并支持常见日志字段（如 trace id、span id、文件行号等）；配置方式要尽量简单。
> 定位：在现有 `log::Logger` / `log::Sink` / `log::Record` 之上，补齐**预编译模板、主流字段、自动上下文注入、内置目的地 Sink 与极简配置入口**；保持无 C++ 异常、纯错误码、热路径低开销、核心零第三方依赖。

---

## 1. 目标与边界

### 1.1 做什么

- **可定制行模板**：一条 `{placeholder}` 字符串即可决定输出长什么样，如
  `{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level:<5}] [{tag}] [{file}:{line}] [{trace_id}/{span_id}] {message}`；
  模板在配置时一次编译，热路径不解析字符串。
- **主流日志字段尽量齐全**：时间戳（UTC/本地、精度、偏移）、级别（全称/缩写/severity number）、logger/模块 tag、消息、源码位置（文件/行号/函数，可选开关）、线程 ID/线程名、进程 ID、协程 ID、trace_id/span_id/parent_span_id、request_id、node/instance、service/env、错误码、结构化 KV 与 MDC 式上下文。
- **多种输出目的地**：stdout/stderr 控制台（TTY 自动颜色）、文件（滚动/保留/flush 策略）、异步有界队列包装、多目的地扇出、平台原生日志（Android logcat / Apple os_log / Windows OutputDebugString，可选）、syslog（POSIX 可选）、自定义回调。
- **两种内置格式器**：`TextFormatter`（模板，适合控制台/人读）与 `JsonFormatter`（NDJSON，字段稳定、转义正确，适合采集/检索；可对齐 OpenTelemetry 字段名）。
- **配置尽可能简单**：
  - 一行 `log::Setup(log::Preset::kConsoleDetail)` 用内置模板开箱即用；
  - 一行 `log::SetPattern("...")` 换任意模板；
  - 一行 `log::AddFile("app.log", {.level=kDebug, .rotate_bytes=...})` 加目的地；
  - 只有复杂场景才需要写完整 `LoggerOptions` / 自定义 `Formatter` / `Sink`。
- **上下文自动注入**：`trace::Current()`/`SpanScope`/`LogContext` 自动填入 `trace_id`/`span_id`/`request_id` 等，调用点不改；协程跨线程调度后仍保持正确上下文。
- **兼容现有 API**：`Logger::Log/Info/Warn...`、`SetSink`、`MemorySink`、`MarsXlog`、`MmapSink` 行为不变；默认预设不配置时仍可正常输出。

### 1.2 不做什么

- 不把 spdlog/fmt/log4cxx/zap 等第三方日志库引入核心；不引入 OpenTelemetry SDK/OTLP 导出。
- 不做日志聚合、远程传输协议、服务端检索；由业务 `Sink` 或采集代理完成。
- 不在运行时执行任意格式代码；仅受控占位符 + 少量格式参数，未知占位符配置阶段报错。
- 不在日志热路径动态分配内存（常规路径）；超长消息/KV 按上限截断。
- 不默认打印敏感信息：按字段名脱敏（authorization/cookie/token/password/secret/api_key 等），默认开启。

---

## 2. 主流实践对照（借鉴什么、如何简化）

| 生态 | 常见模板/字段 | 借鉴到 uvpp |
|---|---|---|
| spdlog / fmt | `[{timestamp}] [{level}] [{thread_id}] [{file}:{line}] {message}` | 预编译模板、对齐/大小写/截断格式参数、TTY 颜色、极简 `SetPattern` |
| glog | `I1225 20:30:01.123456 12345 file.cc:42] msg` | 源码位置（文件名+行号）与线程 ID 默认可见于 Detail 预设；`line` 只在开启时采集 |
| log4j2 / logback | `%d{...} [%t] %-5level %logger{36} %X{traceId} %msg%n`；MDC | 每 Sink 独立模板/级别；MDC 式作用域 KV（`ScopedField`/`LogContext`） |
| Go zap / slog | JSON 行、`ts/level/caller/msg/trace_id/span_id` + attrs | JSON 预设、稳定字段顺序、低成本结构化属性 |
| OpenTelemetry Logs | time/observed_time、severity text/number、body、resource/scope、TraceId/SpanId、attributes | 字段命名可对齐 OTel（`severity_number`、`trace_id`、`span_id`、`attributes`）；trace/span 采用 32/16 位小写 hex |

原则：**模板语法只保留一套清晰命名占位符（不引入多种 `%`/`${}` 方言），常用预设覆盖 90% 场景**；需要主流风格时用内置预设或示例模板直接复制。

---

## 3. 数据模型

### 3.1 `Record` 扩展（尾部追加字段，默认值兼容旧调用）

```cpp
namespace uvpp::log {

enum class ValueKind : std::uint8_t { kString, kInt, kUint, kDouble, kBool, kErrorCode, kTimeNs };

struct FieldValue {
  std::string_view key;
  ValueKind kind = ValueKind::kString;
  std::string_view text;
  std::int64_t i64 = 0;
  std::uint64_t u64 = 0;
  double f64 = 0.0;
  bool b = false;
};

struct SourceLocation {
  const char* file = nullptr;      ///< 默认只存文件名；{file:full} 需要完整路径时保留 __FILE__
  std::uint32_t line = 0;
  const char* function = nullptr;
};

struct Record {
  Level level = Level::kInfo;
  std::uint64_t timestamp_ns = 0;
  std::uint64_t thread_id = 0;
  const char* tag = nullptr;
  std::string_view message;

  // v5.3 追加字段，全部有默认值
  std::uint32_t process_id = 0;
  std::uint64_t coroutine_id = 0;       ///< 非协程上下文为 0
  SourceLocation source{};              ///< source_enabled=false 时不采集
  std::string_view logger_name;         ///< 默认 "uvpp"，业务可自定义
  std::string_view service_name;        ///< 如 "uvpp-node" / 业务服务名
  std::string_view env;                 ///< dev/staging/prod
  std::string_view host;                ///< 主机名，可关闭采集
  trace::TraceId trace_id{};            ///< 自动取自当前 trace/span 上下文
  std::string_view span_id;             ///< 16 位小写 hex；无则空
  std::string_view parent_span_id;      ///< 可选
  std::string_view request_id;          ///< 可选
  std::string_view node_id;             ///< 集群节点 ID，可选
  int error_code = 0;                   ///< 0 表示无错误
  std::span<const FieldValue> fields;   ///< 调用点显式 KV；同步有效
};

int SeverityNumber(Level level) noexcept;  ///< OTel 映射：TRACE=1..FATAL=21 区间

}  // namespace uvpp::log
```

约定：

- `Record` 内所有 view/span 仅在同步 `Sink::Write` 调用期间有效；异步 Sink 入队前拷贝（沿用现有约定）。
- 空字段用空 view / 0 表示；模板支持默认值语法 `{request_id:-}`。
- 不新增异常；`Record` 本身不分配堆内存。

### 3.2 源码位置采集

- 提供宏捕获 `SourceLocation`（编译期常量 `__FILE__` / `__LINE__` / `__func__`，或 `std::source_location`）：

```cpp
UVPP_LOG_INFO("net.kcp", "conv migrated");                  // 默认全局 logger，带源码位置
UVPP_LOG_DEBUG(my_logger, "net.kcp", "retransmit rto=10");   // 指定 Logger
```

- `Logger::LogAt(level, tag, message, SourceLocation)` 供宏/业务显式调用；旧的 `Log/Info/...` 不强制位置（`source` 为空）。
- `source_enabled=false` 时宏也不做字符串裁剪等开销；默认 `Preset::kConsole` 不显示 source，`kConsoleDetail`/glog 风格显示 `{file}:{line}`。
- 文件名默认 basename，`{file:full}` 输出完整路径；行号 `{line}`。

### 3.3 日志上下文与 trace/span

- `LogContext` 提供作用域化上下文字段（类似 MDC）：
  - 标准：`trace_id` / `span_id` / `parent_span_id` / `request_id` / `node_id` / `service_name` / `env`
  - 自定义 KV（有界，默认最多 16 个）：`order_id`、`tenant`、`region` 等。
- 优先级：显式 API `LogWithFields` > 当前 `LogContext` > `trace::Current()`。

```cpp
struct LogContext {
  trace::TraceId trace_id{};      // 0 表示跟随 trace::Current()
  std::string span_id;
  std::string parent_span_id;
  std::string request_id;
  std::string node_id;
  std::vector<FieldValueOwned> fields;
};

class ContextScope { /* RAII 保存/恢复当前上下文 */ };
class ScopedField {  // 最常用的一行写法
 public:
  ScopedField(std::string_view key, std::string_view value) noexcept;
  ~ScopedField();
};
```

- **trace / span 打通**（补齐现有只支持 `trace::TraceId` 的缺口）：
  - 新增 `trace::SpanId`（64 位，16 位小写 hex，0 为无效）、`trace::SpanContext{trace_id, span_id, parent_span_id, flags}`、`trace::SpanScope`（RAII 设置 tracestate 并恢复父 span）；
  - 日志自动从当前 span 上下文读取 `trace_id`/`span_id`；无 span 时至少有 trace id；
  - 兼容 W3C Trace Context `traceparent`（`00-<32hex>-<16hex>-<2hex>`）解析/注入，保留现有 `x-uvpp-trace-id` 头与 TLV tag `0x7F` 的兼容行为；
  - `trace::Scope` 旧 API 保留，内部与 `SpanContext` 统一，避免两套上下文分裂。
- **协程传播**：`UVPP_GO`/Task 创建时捕获当前 `LogContext`/SpanContext 快照，协程挂起恢复与跨线程调度时恢复；不给跨线程日志丢 trace/request 字段。线程名通过 `log::SetThreadName` 或协程名登记，未登记为空。

---

## 4. 模板与格式器

### 4.1 模板语法（`Template` / `TextFormatter`）

命名占位符 `{name}` / `{name:spec}`，`{{`、`}}` 表示字面量花括号。配置时一次编译为线性指令表，渲染只顺序写入目标缓冲。

**规范名 + 常用别名**（别名只为少打字，文档以规范名为准）：

| 规范占位符 | 别名 | 含义 | 格式参数示例 |
|---|---|---|---|
| `{timestamp}` | `{time}` `{ts}` | 时间戳 | `{timestamp:%Y-%m-%dT%H:%M:%S.%3f%z}`；也接受 `rfc3339`/`rfc3339ms`/`unix`/`unix_ms` |
| `{level}` | `{lvl}` | 级别全称 `INFO` | `{level:<5}`、`{level:lower}`、`{level:short}`、`{level:color}` |
| `{level_short}` | | `I/W/E...` | |
| `{severity_number}` | | OTel severity number | |
| `{logger}` | | logger 名（默认 `uvpp`） | `{logger:.20}` 截断 |
| `{tag}` | `{module}` | 模块/分类 | `{tag:<16}` |
| `{message}` | `{msg}` | 正文 | `{message:json}`、`{message:.200}` |
| `{trace_id}` | `{trace}` `{traceId}` | 32 位 hex，无效输出 `-` | `{trace_id:short}` 取后 8 位 |
| `{span_id}` | `{span}` `{spanId}` | 16 位 hex | |
| `{parent_span_id}` | `{parentSpanId}` | 16 位 hex | |
| `{request_id}` | `{requestId}` | 请求 ID | |
| `{node_id}` / `{service}` / `{env}` / `{host}` | | 节点/服务/环境/主机 | |
| `{file}` | | 文件名（`{file:full}` 完整路径） | `{file:.24}` |
| `{line}` | | 行号 | |
| `{function}` | `{func}` | 函数名 | |
| `{source}` / `{caller}` | `{loc}` | `file:line` 快捷组合 | |
| `{thread}` / `{thread_name}` | | 线程名或 thread id | |
| `{tid}` / `{thread_id}` | | 线程 ID（十进制，`hex` 可十六进制） | |
| `{pid}` | | 进程 ID | |
| `{coroutine}` | | 协程 ID | |
| `{error}` | `{err}` | 错误码数值（0 输出空） | `{error:name}` 可选同名表 |
| `{kv}` | `{fields}` | 全部显式/上下文 KV | `{kv:json}`、`{kv:key}` 取单键 |
| 自定义 key | | 从 `LogContext.fields` 查 | `{tenant}`、`{order_id}` |

**通用格式参数**：

- 对齐/宽度/截断：`{level:<5}`、`{tag:>12}`、`{file:.24}`、`{message:.200}`；截断保证 UTF-8 边界完整。
- 大小写：`:lower` / `:upper`。
- 时间：strftime 风格 `%Y %m %d %H %M %S %z %Z`，扩展 `%3f`/`%6f`/`%9f`（毫秒/微秒/纳秒）；时区与精度由配置默认值决定，模板可覆盖。
- 默认值：`{span_id:-}` 空值输出 `-`（默认空占位符也可配置为 `-`）。
- 颜色：`{level:color}` / `{level:color:red}`，最终由 ConsoleSink 颜色策略决定（非 TTY 自动去除 ANSI）。
- 字面量括号：`{{`、`}}`。
- 编译校验：未知占位符、未闭合花括号、非法格式参数返回 `UV_EINVAL`；模板/输出有上限（默认 4 KiB，可配置），超限截断并保留截断标记。

**内置预设**（一行搞定，避免用户背模板）：

| 预设 | 默认模板（示意） | 用途 |
|---|---|---|
| `kDefault` | `{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level}] [{tag}] {message}` | 兼容/默认 |
| `kConsole` | `{timestamp:%H:%M:%S.%3f} {level:<5} [{tag}] {message}` | 本地开发、颜色自动 |
| `kConsoleDetail` | `{timestamp:%H:%M:%S.%3f} {level:<5} [{tag}] {caller} [{thread}] [{trace_id}/{span_id}] {message}` | 本地排查，带文件:行号/线程/trace/span |
| `kGlog` | `{level_short}{timestamp:%m%d %H:%M:%S.%6f} {pid} {file}:{line}] {message}` | 仿 glog 风格 |
| `kLog4j` | `{timestamp:%Y-%m-%d %H:%M:%S.%3f} [%t]` 等价值：`{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{thread}] {level:<5} {logger} {trace_id} {message}` | 仿 log4j/logback 习惯 |
| `kJson` | JSON 字段：timestamp/level/severity_number/tag/logger/caller/trace_id/span_id/thread/message/attrs | 生产采集、NDJSON |
| `kOtelJson` | 对齐 OTel 字段名：timestamp/severity_text/severity_number/body/trace_id/span_id/caller/attributes | 对接 OTel 采集器（不依赖 OTel SDK） |

`kLog4j` 仅为等价示例，最终以命名占位符模板实现，**不新增 `%d/%t/%X` 第二套语法**，避免双语法维护成本。

### 4.2 JSON 格式器

- 单行 NDJSON；默认字段固定顺序：`timestamp`（RFC 3339 带偏移）、`level`、`severity_number`、`tag`、`logger`、`message`、`file`/`line`/`function`（有源码位置时）、`trace_id`、`span_id`、`parent_span_id`、`request_id`、`node_id`、`service`、`env`、`host`、`pid`、`tid`、`thread`、`coroutine`、`error`、`attributes`。
- 正确转义 `"`、`\`、控制字符、非法 UTF-8（替换为 ``）；空可选字段默认省略，可配置 `include_empty`；`attributes` 保留类型（数字/布尔/字符串），不全部字符串化。
- 业务自定义字段不允许手拼 JSON 注入，统一走 `fields`/`attributes`。
- 字段名和顺序可配（`JsonOptions::fields`），方便直接对齐公司采集规范。

### 4.3 自定义 Formatter

```cpp
class Formatter {
 public:
  virtual ~Formatter() = default;
  /// 返回 0 成功；缓冲区不足返回 UV_ENOBUFS；不抛异常。
  virtual int Format(const Record& record, std::span<char> out, std::size_t* written) const noexcept = 0;
};
using FormatterPtr = std::shared_ptr<Formatter>;
```

`TextFormatter`/`JsonFormatter` 均实现；同步与异步 Sink 共用。按需可提供 `Formatter` 回调包装（简单函数即可接入，无需继承）。

---

## 5. 输出目的地（Sink）

统一链路：`Record -> 级别/tag 过滤 -> 上下文注入 -> Formatter -> ByteSink`。现有自定义 `Sink`（直接收 `Record`）继续可用；内置格式化 Sink = `Formatter + ByteSink`。

```cpp
class ByteSink {
 public:
  virtual ~ByteSink() = default;
  virtual int Write(std::string_view bytes) noexcept = 0;
  virtual void Flush() noexcept {}
};
```

内置目的地（每个目的地可独立设置 level、tag 前缀过滤、pattern 或 JSON）：

1. **`ConsoleSink`**：stdout/stderr 可选；颜色 `kAuto/kAlways/kNever`，TTY 自动启用 ANSI；Windows 控制台启用 VT（失败退化无色）；每行自动补 `\n`；Flush 策略可选。
2. **`FileSink`**：追加写（POSIX `O_APPEND` / Windows 追加），支持按大小滚动（`rotate_bytes`）、按时间滚动（可选）、保留文件数（`max_files`）、可选 gzip 归档（默认关），UTF-8/二进制安全；写失败返回错误码并计数；多进程同文件不提供锁语义（文档说明）。
3. **`AsyncSink`**：包装任意 Sink/ByteSink，有界队列 + 后台线程；满队列策略 `kDropOldest`（默认）/`kDropNewest`/`kBlock`（带超时）；`Flush()` 排空已入队记录，`Close()` join 且幂等；不阻塞业务线程；指标 `enqueued/dropped/written/failed/queue_depth`。
4. **`MultiSink`**：同一日志分发给多个子 Sink，各子项独立格式/级别，子项失败互不影响、独立计数。
5. **`CallbackSink`**：函数回调（Record 或已格式化字节），方便桥接业务现有日志系统。
6. **平台原生 Sink（按平台编译）**：
   - `AndroidLogSink`：`__android_log_print` 输出到 logcat（按级别映射）；
   - `AppleLogSink`：macOS/iOS `os_log` 或 `NSLog`（优先 `os_log`）；
   - `DebugOutputSink`：Windows `OutputDebugStringA`（调试器输出）；
   - `SyslogSink`：POSIX `syslog`/`send`（可选，无则 `UV_ENOTSUP`）。
7. `MarsXlog` / `MmapSink` 保持原样，可直接作为 `Sink` 与上述目的地并列或经 `MultiSink` 组合。

约束：所有内置 Sink 线程安全、写失败不抛异常（返回 `UV_EIO/UV_ENOSPC/UV_EBADF` 等）、日志自身失败不递归写日志、`Flush` 不丢已成功入队数据。

---

## 6. 极简配置 API

### 6.1 常用写法（90% 场景，一行）

```cpp
using namespace uvpp;
using namespace uvpp::log;

// 1) 用预设开箱即用
Setup(Preset::kConsoleDetail);                 // 控制台，Info 级别，带 file:line/thread/trace/span
Setup(Preset::kJson, Level::kDebug);           // JSON 到 stdout

// 2) 只换模板
SetPattern("{timestamp:%H:%M:%S.%3f} {level:<5} [{tag}] [{caller}] [{trace_id}/{span_id}] {message}");

// 3) 加一个文件目的地（可选滚动）
AddFile("/var/log/uvpp/node.log", {.level = Level::kInfo, .rotate_bytes = 64 * 1024 * 1024, .max_files = 5});
// 4) 换/加目的地
SetConsole({.level = Level::kDebug, .color = ColorMode::kAuto});
AddCallback([](const StoredRecord& r) { /* 桥接到公司 SDK */ });
```

- `Setup` 重建默认输出配置并替换默认 Logger 的 Sink 组合；`SetPattern` 只改当前默认文本模板；`AddFile/AddConsole/AddCallback` 追加到默认 `MultiSink`。
- 所有 `Add*` 返回 `Result<void>` 或明确错误码（非法路径/参数返回 `UV_EINVAL`/`UV_EACCES`），不抛异常。
- 每类 Sink 的选项结构使用指定初始化器（C++23），常用项不超过 5 个；高级项用嵌套 `FileRotation`/`AsyncOptions`。

### 6.2 完整配置（多 logger / 精细路由）

```cpp
struct LoggerOptions {
  Level min_level = Level::kInfo;
  std::string format = "{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level}] [{tag}] {message}";
  TimeZone timezone = TimeZone::kLocal;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  bool source_enabled = false;
  bool redact_sensitive = true;
  bool escape_newlines = false;
  std::size_t max_record_bytes = 4096;
  FormatterPtr formatter;  // 为空则按 format 构造 TextFormatter
  std::shared_ptr<const ContextInfo> static_fields;  // service/env/node 等
};

Result<void> Logger::Configure(const LoggerOptions& config);  // 启动期校验，非法模板返回 UV_EINVAL
LoggerOptions Logger::config() const;
```

- 配置以不可变快照原子替换（`shared_ptr<const Snapshot>`），支持运行期热更新模板/级别/目的地；热路径只读一次快照。
- 每个 Sink 独立 `level` + `tag_prefixes`（可选白/黑名单）；过滤在格式化前执行。
- 兼容旧 API：`SetLevel(level)`、`SetSink(ptr)` 等价更新默认配置对应项，行为不变。
- 可选 `Logger` 独立实例用于业务模块自建 logger（如 `Logger(Config)`），名称自动填 `logger_name`。

---

## 7. 安全、可靠性与性能

- **脱敏**：字段名（大小写不敏感、支持前后缀）命中 `authorization`、`cookie`、`set-cookie`、`token`、`password`、`passwd`、`secret`、`private_key`、`api_key`、`session` 时值替换为 `***`；默认开启；可关闭。错误信息中也不输出明文密钥。
- **防日志注入**：JSON 一律转义；文本模式可选 `escape_newlines` 把消息内 `\r`/`\n` 转义为 `\n`；截断按 UTF-8 字符边界。
- **性能目标**：
  - 未命中级别仅一次原子读（约 1–2 ns），不采集 source、不格式化、不分配；
  - 预编译模板渲染常规路径无堆分配（线程局部/栈复用缓冲），单条 < 1 µs（不含目的地 I/O）；
  - `AsyncSink` 满队列默认不阻塞业务；`Stats` 扩展 `dropped/truncated/formatted_bytes`；
  - `source_enabled=false` 时宏无源码位置处理开销。
- **错误隔离**：格式器/目的地失败计入 `failed`，降级为纯 message 或丢弃；不改变业务返回值/错误码；不递归记录日志失败。

---

## 8. 文件布局与构建

- 公共头：`include/uvpp/observability/log.h`（原 API + 追加类型/方法）、`log_format.h`（Template/TextFormatter/JsonFormatter/Preset）、`log_sinks.h`（Console/File/Async/Multi/Callback/平台 Sink）；`include/uvpp/observability/trace.h` 追加 `SpanId`/`SpanContext`/`SpanScope`/traceparent。
- 实现：`src/observability/log_format.cc`（模板/JSON/格式化与脱敏）、`src/observability/log_sinks.cc`（Console/File/Async/Multi/Callback 及各平台 `#if` Sink）、`src/observability/log.cc`（上下文注入与存储记录）与 `src/observability/trace.cc`（SpanId/SpanScope/traceparent），加入现有 observability 构建源清单；公共头不包含 `<uv.h>`、独立编译通过；不新增第三方依赖。
- 跨平台：Windows x86_64、Linux x86_64/aarch64、Android aarch64、macOS arm64、iOS arm64；ANSI/控制台、文件滚动、本地时间、平台 Sink 分别实现并测试。
- 兼容：保留现有符号与行为；`Record` 仅尾部追加字段；ABI 变化随 v5.3.0 版本与 CHANGELOG 标注。

---

## 9. 实施步骤与版本

1. **v5.3.0 核心**：`Record` 扩字段、`SourceLocation` 宏、`SpanId`/`SpanContext`/`SpanScope` + `LogContext`/`ContextScope`/`ScopedField`；`Template` 预编译、`TextFormatter`/`JsonFormatter`、内置 `Preset`、`ConsoleSink`/`CallbackSink`/`MultiSink`、`Setup/SetPattern/AddConsole/AddCallback`、`Logger::Configure`；兼容旧 API；新增单元测试。
2. **v5.3.1 文件与异步**：`FileSink`（滚动/保留/gzip 可选）、`AsyncSink`（有界队列/三策略/Flush/Close/指标）、平台原生 Sink、`Redactor`/换行转义、热更新与统计扩展。
3. **v5.3.2 集成与观测**：协程上下文传播接入任务调度器；W3C `traceparent`/现有 `x-uvpp-trace-id` 互通；示例（控制台/文件/JSON/多目的地）；README/DESIGN/CHANGELOG/LAYOUT-MAP 更新；性能基准与全平台 CI。

---

## 10. 测试与验收

- **模板编译**：合法占位符与别名、`{{`/`}}` 转义、未知占位符、非法格式参数、未闭合花括号、过长模板/输出上限，错误码 `UV_EINVAL`。
- **文本渲染**：固定注入时钟下的 UTC/本地/精度/偏移逐字节断言；级别全称/缩写/对齐/大小写/颜色；`file:line`、`function`、`thread/tid/pid`、`coroutine`；`trace_id/span_id/parent_span_id/request_id/node/service/env`；KV 单键/全量/默认值/截断 UTF-8 完整。
- **JSON**：引号/反斜杠/控制字符/非 UTF-8/中文转义；字段顺序；空字段省略；attributes 类型保留；NDJSON 单行；`kOtelJson` 字段名。
- **预设**：`kConsole`/`kConsoleDetail`/`kGlog`/`kLog4j`/`kJson` 输出快照测试，确认无需手写配置即可获得主流格式。
- **源码位置**：宏传入 file/line/function，`source_enabled` 开关，basename/full 切换，旧 `Log/Info` 空 source。
- **上下文**：`ContextScope`/`ScopedField` 嵌套恢复；`trace::Scope`/`SpanScope` 自动带出 trace/span；协程跨线程恢复不串味；并发线程互不污染；无 trace 时输出 `-`。
- **Sink**：Console 重定向管道逐字节一致与 TTY 颜色策略；File 追加/大小滚动/保留个数/写失败错误码；Async 三队列满策略/Flush/Close 幂等/计数；Multi 子项独立级别与失败隔离；平台 Sink 在对应平台冒烟（无平台返回 `UV_ENOTSUP`）。
- **极简 API**：`Setup(Preset)`、`SetPattern`、`AddFile`、`AddConsole`、`AddCallback` 的默认行为与参数校验。
- **安全**：敏感字段脱敏、换行注入转义、消息/KV 上限；日志失败不影响业务。
- **既有回归**：`log` 既有测试全过；默认预设行为按版本说明；全量测试 0 failed、`scripts/ci/check_layers.py`、独立头编译、安装 consumer、性能基准满足 §7。


---

## 12. v5.3.0 落地记录与后续项

- **已落地**：`Record` 字段扩展、`SourceLocation`/宏、`LogContext`/`ContextScope`/`ScopedField`、
  `SpanId`/`SpanContext`/`SpanScope`/traceparent、`TextFormatter`/`JsonFormatter`/`Preset`、
  `ConsoleSink`/`FileSink`/`AsyncSink`/`MultiSink`/`CallbackSink`/平台 Sink、
  `Logger::Configure` 与 `Setup/SetPattern/AddConsole/AddFile/AddCallback/ResetDefault`；
  详见 `CHANGELOG.md` 5.3.0 与 `docs/DESIGN.md` §17.87。
- **测试**：`tests/unit/observability/test_log_template.cc` 15 项；全量 893 项 0 失败；
  `scripts/ci/check_layers.py` OK。
- **未纳入 v5.3.0（后续版本可选）**：
  1. `FileSink` 的 gzip 压缩归档；
  2. 运行期热更新配置/模板（当前重新调用 `Setup/SetPattern/Configure` 即可替换，未做文件监听热加载）；
  3. 协程调度器在跨线程恢复时自动传播 `LogContext`（当前 thread_local 上下文在跨线程协程切换时需业务
     显式 `ContextScope` 或捕获字段）；
  4. 完整零堆分配格式器优化与基准数据（当前 Writer/常规路径栈缓冲，部分字段渲染用 `std::string`）。
