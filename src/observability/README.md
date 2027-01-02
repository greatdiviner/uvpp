# 日志模块（`uvpp::log`）

uvpp 的唯一日志出口。零第三方依赖（JSON 输出也是手写序列化），热路径零分配、零锁、零中间拷贝：
默认落盘是「每线程 mmap 环形 WAL + 批量 pwrite」，进程崩溃不丢已受理的行。

本文以 **v7.24.8** 的公开接口为准。设计取舍与实测数据见 `docs/LOG-*.md`（索引在文末）。

## 1. 三层结构

```
业务代码
  │  UVPP_LOG_INFO("net.kcp", "...")            ← 宏：级别/tag/编译期裁剪
  ▼
Logger            级别过滤、统计、快路径分发（TLS 缓存 sink 上下文）
  │  Sink::Write(Record)
  ▼
Sink              目的地：FileSink / ConsoleSink / RouterSink / MemorySink / 自定义
  │  Formatter::Format(Record, span, &written)
  ▼
Formatter         TextFormatter（模板）/ JsonFormatter（结构化）
```

- **Logger**：`Log(...)` / `Info(...)` 等；持有级别与统计。无上下文、无字段时走 `FastFileFormatAt`
  无锁路径，直接把格式化结果写进该线程的 WAL 窗口。
- **Sink**：唯一的写出口抽象；`FileSink` 负责 WAL、轮转、配额、压缩、恢复。
- **Formatter**：`TextFormatter`（模板，默认模板有内联快路径）与 `JsonFormatter`
  （`full` / `lean` / `minimal` 三档 + `otel_fields`）。

## 2. 快速开始

```cpp
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_sinks.h>
#include <uvpp/observability/log_route.h>   // 路由 / 进程×模块管线在这

// a) 最省事：默认 Logger + 控制台 + 平铺目录
uvpp::log::Setup(uvpp::log::Preset::kConsoleDetail, uvpp::log::Level::kInfo);
uvpp::log::AddFile("logs");                     // 落 logs/<module>.<process>.<date>.<seq>.log
UVPP_LOGF_INFO("net.kcp", "connected fd=%d", fd);   // 格式化串用 LOGF 家族

// b) 显式持有一个 FileSink（测试/多目的地/精细控制）
uvpp::log::FileSink::Options o;
o.directory = "logs";
o.module = "net";
o.process = "main";                              // 空 = 创建时的 ProcessName()
o.json = true;                                   // 结构化输出
auto made = uvpp::log::FileSink::Create(o);
auto sink = *made;
uvpp::log::Logger logger(uvpp::log::Level::kInfo, sink.get());
logger.Info("net.kcp", "connected", uvpp::log::Field("fd", fd), uvpp::log::Field("peer", ip));

// c) 进程 × 模块管线（一个 app 多进程、多模块各写各的文件）
uvpp::log::ProcessLoggerOptions po;
po.process_name = "main";
po.directory = "logs";
po.routes.push_back({.modules = {"net."}, .file = {.module = "net"}});
po.routes.push_back({.modules = {"ui."},  .file = {.module = "ui"}});
auto pipe = uvpp::log::SetupProcessLogger(po);   // 之后 UVPP_LOG_* 全部按 tag 前缀分流
```

## 3. 能力清单

| 能力 | 实现 | 契约要点 |
|---|---|---|
| 平铺命名 | `<module>.<process>.<yyyymmdd>.<seq>.log` 直接铺在目录里 | 不建子目录；`module`/`process` 必须是合法平铺段（不含路径分隔符） |
| 按大小轮转 | `file_bytes` 到顶即建下一片，`seq` 递增 | 文件级轮转，行不会被拆到两个文件 |
| 配额 | `quota_bytes` 到期先压缩归档、归档满 `max_archives` 再删最旧 | **按 sink 实例计**；0 = 不限制；绝不驱逐别的进程正在写的活跃文件 |
| 归档压缩 | `archive_format = kZip / kGzip`，`async_compress` 默认开 | 压缩走后台执行器，先写 `.part.<pid>.<n>` 再原子改名；临时文件不残留 |
| 崩溃不丢 | 每线程 mmap 环形 WAL + 崩溃后启动恢复 | `dropped` 恒为 0；恢复条数记在 `recovered` |
| 后台刷盘 | `flush_interval`（默认 500 ms）+ 显式 `Flush()` | `pending_bytes` 是背压水位，持续贴近 `file_bytes` 说明写入慢于产生 |
| 进程 × 模块路由 | `RouterSink` + `RouteRule`（进程名 + tag 前缀，首匹配互斥） | 命中一条即停，不会“专属文件 + 兜底文件各写一份”；未命中交 `fallback`，无量则计入 `unmatched` |
| 级别过滤 | `Logger` 级别 + `Sink::Options::level` + `tag_prefixes` | 三层叠加；`Enabled(level, tag)` 供宏在格式化前短路 |
| 结构化字段 | `Field(key, value)` 可传若干个；`Record.fields` | 文本模板用 `{kv}` 占位，JSON 进 `attributes` |
| JSON 输出 | `json` / `otel_json` + `json_lean` / `json_minimal` / `json_attributes_dedup` | 手写序列化，直写调用方缓冲；`minimal` 隐含 `lean` 与 `short_keys` |
| 时间 | `timezone`（本地/UTC）+ `precision`（秒~纳秒） | 时间戳取自 `ClockSource`：`kCoarse`（默认，约 6 ns/次，tick 精度）、`kPrecise` |
| 敏感信息 | `redact_sensitive` 默认开 | 命中敏感 key 的值被替换 |
| 超长行 | `max_record_bytes`（默认 4096） | 超限计入 `overlong_records`，不写半行；调大上限即恢复 |
| 紧凑键位 | `JsonFormatterOptions::short_keys`（`minimal` 隐含；sink 侧开 `json_minimal` 即可）：`t`/`l`/`g`/`m`/`a` + ISO 8601 basic 时间戳 | 每条 122 B → 90 B（UTC）/94 B（`+0800`），同二进制 A/B 1.24× |
| 多进程同目录 | `O_CREAT\|O_EXCL` 抢占分片 + WAL 名带 pid/槽位 | 两个进程写同一 module×process 目录不互相截断、不互删 WAL（v7.24.0 修） |
| 编译期裁剪 | 定义 `UVPP_LOG_COMPILE_LEVEL`（0..5） | 低于该级别的宏整段不生成代码 |
| 限流/去重 | `UVPP_LOG_EVERY_N_*`、`UVPP_LOG_ONCE_*` | 与级别族同构，参数在跳过时不求值 |
| 统计 | `Logger::stats()`、`FileSink::stats()`、`RouterSink::stats()` | 字段语义见 7 节末尾 |

## 4. 接口地图

### 4.1 基础类型（`log.h`）

| 名字 | 作用 |
|---|---|
| `enum class Level` | `kTrace/kDebug/kInfo/kWarn/kError/kFatal`；`LevelName` / `LevelShortName` / `SeverityNumber` |
| `FieldValue` / `Field(...)` / `OwnedFieldValue` | 一个 KV 视图；`Field()` 有 string / bool / 整数 / 浮点 / `error_code` / `pair` 重载 |
| `Record` | 一条待写记录：`level/timestamp_ns/thread_id/process_id/process_name/tag/message/fields/source/...` |
| `StoredRecord` | 自持副本（用于 `MemorySink` 与跨线程保存），字段全是 `std::string` |
| `SourceLocation` / `Logger::SetSourceEnabled` | 文件/行/函数；默认关闭以免热路径取 `__builtin_return_address` |
| `ClockSource` / `SetClockSource` | 记录时间戳的时钟源，进程级 |
| `ProcessName()` / `SetProcessName(name)` | 稳定进程名（Android 风格 `main`/`worker`），日志文件名与路由都用它 |
| `Default()` | 默认 Logger 引用 |

> `Record::message` / `Record::tag` 是 `std::string_view`：**赋值时必须保证字符串活到 `Write()` 返回之后**。
> 写 `r.message = "x" + std::to_string(i);` 能编译，但临时串在语句结束即析构（ASan 报 stack-use-after-scope）。

### 4.2 `Logger`

```cpp
explicit Logger(Level min_level = Level::kInfo, Sink* sink = nullptr);
void SetSink(Sink*); void SetSink(std::shared_ptr<Sink>);
void SetLevel(Level); bool Enabled(Level) const; bool Enabled(Level, std::string_view tag) const;
void SetSourceEnabled(bool);
int  Log(Level, std::string_view tag, std::string_view message) noexcept;
int  LogAt(Level, tag, message, SourceLocation) noexcept;
int  LogWithFields(Level, tag, message, std::span<const FieldValue>) noexcept;
int  Trace/Debug/Info/Warn/Error/Fatal(tag, message) noexcept;
template <class... Fields> int Info(tag, message, Fields&&...) noexcept;   // 同上其余级别
void Flush(); Stats stats() const; void ResetStats();
```

返回值：`0` 成功或按级别过滤；负的 uv 错误码表示 sink 拒绝/失败。

### 4.3 Sink 家族（`log_sinks.h`）

| 类型 | 用途 | 关键接口 |
|---|---|---|
| `Sink` | 抽象基类 | `Write(const Record&)`、`Flush()`、`Enabled(level, tag)` |
| `FileSink` | 平铺目录 + WAL 落盘（唯一文件 Sink） | `Create(Options)`、`Write`、`WriteBatch`、`Flush`、`Close`、`stats()`、`mmap_path()` |
| `ConsoleSink` | 平台原生日志（Android logcat / 终端 / 系统日志），`ColorMode`、`ConsoleTarget` | `Create(Options)` |
| `MemorySink` | 内存快照，测试/断言用 | `records()`（**返回快照拷贝**）、`size()`、`Clear()` |
| `ByteSink` | 只要字节流的自定义目的地（回调式） | `Write(std::string_view)`、`Flush()` |
| `RouterSink` | 进程 × 模块分流 | `AddRule(RouteRule)`、`SetRuleLevel(idx, level)`、`SetFallbackLevel(level)`、`stats()` |

### 4.4 格式化（`log_format.h`）

| 名字 | 说明 |
|---|---|
| `Formatter` / `FormatterPtr` | 抽象格式化器：`Format(record, std::span<char> out, std::size_t* written)`，返回 `UV_ENOBUFS` 表示放不下 |
| `TextFormatter` + `TextFormatterOptions` | `pattern`（`{message}`、`{timestamp}`、`{level}`、`{tag}`、`{kv}`…）、`timezone`、`precision`、`color`、`redact_sensitive`、`escape_newlines`、`max_output_bytes` |
| `JsonFormatter` + `JsonFormatterOptions` | `otel_fields`、`lean`、`minimal`、`attributes_dedup`、`omit_empty_attributes`、`drop_deployment/caller/severity_number`、`include_empty`、`max_output_bytes` |
| `Preset` / `PatternForPreset` / `IsJsonPreset` | 现成模板：`kDefault/kConsole/kConsoleDetail/kGlog/kLog4j/kJson/kOtelJson` |

### 4.5 高层装配（`log_sinks.h` / `log_route.h`）

| 名字 | 说明 |
|---|---|
| `Setup(Preset, Level)` | 用预设重建默认 Logger 的控制台输出 |
| `SetPattern(pattern)` | 只换默认控制台模板 |
| `AddConsole(ConsoleSink::Options)` / `AddFile(dir, FileSink::Options)` | 给默认 Logger 追加目的地 |
| `ResetDefault()` | 恢复未安装 Sink 的干净状态 |
| `OpenFileDestination(FileSink::Options)` | 展开目录/模块/进程模板后建 `FileSink` |
| `SetupProcessLogger(ProcessLoggerOptions)` | 一步装好「进程 × 模块」管线，返回 `ProcessLoggerHandle` |
| `ProcessLoggerHandle` | `stats()`、`SetModuleLevel(module, level)`、`Flush()`；线程安全，替换默认 Logger 后仍可读 |
| `ProcessLoggerStats` / `ProcessLogDestinationStats` | 路由器总统计 + 每个 module×process 目的地的 `FileSink::Stats` |

## 5. 选项速查

### `FileSink::Options`（分组列默认值）

| 分组 | 字段（默认） |
|---|---|
| 标识与过滤 | `directory`（必填）、`module="default"`、`process=""`（空=当前进程名）、`level=kTrace`、`tag_prefixes={}` |
| 格式 | `pattern=""`、`json=false`、`otel_json=false`、`json_lean=false`、`json_minimal=false`、`json_attributes_dedup=true`、`timezone=kLocal`、`precision=kMilliseconds`、`redact_sensitive=true`、`escape_newlines=false`、`include_empty=false`、`max_record_bytes=4096` |
| 落盘 | `flush_each=false`、`io_buffer_bytes=64 KiB`、`ring_bytes=4 MiB`、`cache_dir=""`、`flush_interval=500 ms`、`sync_flush=false`、`zero_copy=false`、`prefault=true` |
| 配额与归档 | `file_bytes=1 MiB`、`quota_bytes=3 MiB`（0=不限）、`compress_old=true`、`archive_format=kZip`、`max_archives=0`、`async_compress=true` |

- `flush_each=true`：每条记录都提交到文件系统（不再是批量），适合审计/调试场景。
- `sync_flush=true`：每次刷盘后 `msync`，覆盖掉电与 OS 崩溃（默认只覆盖进程崩溃）。
- `zero_copy=true`：直接 mmap 最终 `.log` 就地写，跳过隐藏 WAL 的二次拷贝 —— 代价是缺页成本（实测比 WAL 慢约 3.7×），只在「要文件立刻可见」时用。

### `ConsoleSink::Options`

`level`、`tag_prefixes`、`pattern`、`json`/`otel_json`/`json_lean`/`json_minimal`/`json_attributes_dedup`、
`timezone`、`precision`、`redact_sensitive`、`escape_newlines`、`include_empty`、`max_record_bytes`、
`stream`（`ConsoleStream::kStdout/kStderr`）、`color`（`ColorMode::kAuto/kAlways/kNever`）、
`target`（`ConsoleTarget::kAuto/kStdio/kNative`）、`platform_tag`（Android logcat tag / iOS subsystem，
默认 `"uvpp"`）、`stream_override`（测试/嵌入用，直接替换输出文件）。

## 6. 宏

| 家族 | 形态 | 说明 |
|---|---|---|
| 基础 | `UVPP_LOG_INFO(tag, msg)` / `UVPP_LOG_INFO(tag, msg, Field(...), ...)` | 第三个参数起是**结构化字段**，不是 printf 参数；写 `"%d", fd` 会编译失败 |
| 指定 Logger | `UVPP_LOG_AT(logger, Level, tag, msg, ...)` | 写任意 `Logger` |
| printf | `UVPP_LOGF_INFO(tag, "fd=%d", fd)` 等六级别 | 带格式串就用这个；常见转换走无 locale 直写快路径 |
| 流式 | `UVPP_LOG_STREAM_INFO("net") << "fd=" << fd;` | 需要拼接时用 |
| 限流 | `UVPP_LOG_EVERY_N_INFO(n, tag, msg)`、`UVPP_LOG_ONCE_INFO(tag, msg)` | 跳过时参数不求值 |
| 编译期 | `#define UVPP_LOG_COMPILE_LEVEL 2`（信息级） | 低于该级别整段裁掉；`kLogCompiledOut` 为返回值 |

## 7. 运行时契约

1. **不丢行**：`FileSink::Stats::dropped` 在无丢失设计下恒为 0；任何丢弃都是 bug。
2. **崩溃恢复**：进程被杀后重启，隐藏 WAL 里的完整帧被重放，条数进 `recovered`；半截帧丢弃。
3. **可见性**：WAL 模式下写入后需 `Flush()`（或等 `flush_interval`）才进最终 `.log`；`zero_copy` 模式写入即可见。
4. **配额计量**：`quota_bytes` 按 **sink 实例** 计，不是跨进程合计；多进程共享同一目录时要么各自配额，要么上层收敛到单一 sink。
5. **归档可解不可读**：`.log.zip`/`.log.gz` 保证标准工具可解，模块不提供读取接口。
6. **路由互斥**：一条记录最多落一个 `RouterSink` 目的地（或兜底），不会重复。
7. **线程安全**：`Logger`/`FileSink`/`RouterSink` 写入接口可从多线程并发调用；每线程独立 WAL 窗口。
8. **多进程**：不同进程写同一 module×process 目录安全（分片 `O_EXCL` 抢占、WAL 名带 pid），但配额各自计算。
9. **`records()` 是快照**：`MemorySink::records()` 返回拷贝，别在同一表达式里取其中元素的引用。
10. **不合适就回退**：快路径不满足条件（超长、特殊模板、字段形态）会回落通用路径，行为一致、只影响速度。

### 统计字段

| 来源 | 字段 |
|---|---|
| `Logger::Stats` | `written`（成功交给 sink）、`filtered`（低于级别）、`no_sink`、`failed` |
| `FileSink::Stats` | `written`、`enqueued`、`flushed`、`recovered`、`failed`、`io_errors`、`dropped`（恒 0）、`overlong_records`、`pending_bytes`（背压水位）、`rotations`、`compressed`、`deleted`、`archives_removed`、`compress_failed`、`pending_compressions`、`active_bytes`、`active_files`、`archived_files`、`quota_bytes`、`archive_bytes`、`flushes`、`current_path` |
| `RouterSink::Stats` | `routed`、`fallback`、`unmatched`、`failed` |

接监控时主要看 `dropped`（必须恒 0）、`pending_bytes`（持续贴近 `file_bytes` 说明写入跟不上）、
`overlong_records`（上限调小了）、`compress_failed`/`io_errors`（磁盘问题）。

## 8. 性能（v7.24.9 实测，6 个格子，逐格对比竞品）

200k 条 × 32 B，同进程配对、每轮重建 sink、每格跑 2 整轮取「每方最好一轮」；主机 `x86_64 Intel Xeon 6759P`、2 核、Linux。

### 8.1 取数口径：为什么这张表要在时钟垫片下采

本机 `clock_gettime(CLOCK_REALTIME)` 实测 **4 151–13 118 ns/次**（vDSO 存在，但细时钟仍需 trap 到宿主），而正常机器约 20 ns。
spdlog / quill 都是**每条记录取一次系统时间**，200k 条就凭空多出 0.8–2.6 s，三个数字完全不可比（同一台机器上曾量到 spdlog 590–971 ms，全是时钟开销）。

因此实测时用 `LD_PRELOAD` 垫片把 **`CLOCK_REALTIME` 映射到 `CLOCK_REALTIME_COARSE`（5–9 ns/次）**，`CLOCK_MONOTONIC` 不动（否则基准自己的 `steady_clock` 计时会被量化到 tick）。
垫片对三方一视同仁，只是**把本机的环境假慢解除**；uvpp 默认 `ClockSource::kCoarse`，语义不变。基准自带的节拍自检在垫片下报 `fine_clock=5–9 ns/call`，不再告警。

### 8.2 结果（按 total，含 flush；倍数 = 竞品最好一轮 ÷ uvpp 最好一轮）

| 格子 | 说明 | uvpp | spdlog 1.17 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---|---:|---:|---:|---:|---:|
| `file` | 单线程，只写消息 | **14.90 ms** (74 ns/条) | 37.60 ms | 21.37 ms（loop 19.06 + flush 2.31） | **2.52×** | **1.43×** |
| `file_2t` | 两线程共用同一 sink | **11.43 ms** (57 ns/条) | 49.67 ms | 47.42 ms | **4.35×** | **4.15×** |
| `json` | 最小 schema（时间+级别+正文） | **45.6–51.9 ms** (18.8 MB) | 83.7–88.1 ms (17.6 MB) | 27.9–55.5 ms（5 次） | **1.6–1.9×** | **不可判定（见 8.3）** |
| `flush_each` | 每条都提交到文件系统 | **22.75 ms** | 709.54 ms | n/a | **31.2×** | n/a |
| `console` | console 输出到 `/dev/null` | **3.80 ms** (19 ns/条) | 65.42 ms | 25.60 ms | **17.2×** | **6.7×** |
| `quota_gzip` | 256 KiB 分片 + 4 MiB 配额 + 归档 | **21.09 ms** (3.99 MB 落盘) | 43.83 ms | 21.59 ms | **2.08×** | **1.02×（平手）** |

离散度：uvpp 各格稳定（`file` 14.90/15.68 ms、`json` 连跑 5 次 45.6–51.9 ms、±7%）；spdlog 稳定（`flush_each` 每轮一次 `fsync`，709–712 ms）；**quill 波动最大**——`json` 五次 27.9–55.5 ms（±33%），取决于异步 flush 落在写回节流的哪一边，这一格的判据见 8.3。

### 8.3 `json` 与 `quota_gzip` 两格的归因（跑 5 次以后改的结论）

**`json`：字节数完全同级，且我们已压在这台机器的写盘地板上；quill 的数字不可复现。**

用写盘字节计数垫片（拦截 `open/openat` 记 fd→路径、`write/pwrite/pwrite64` 累加，按 `/tmp/cmp-<格子>-<实现>-*` 聚合）量到同一格 5 轮里：

```
bytes json/uvpp   94000000 B   1440 writes
bytes json/quill  94000000 B    360 writes
```

每轮都是 **18 800 000 B**、都是 72 次 256 KiB 写——字节数与写次数同级，不存在「我们多写一份」。

把该格连跑 5 次（同二进制、垫片下）：

| 实现 | 5 次 total（ms） | 中位 | 离散 |
|---|---|---:|---|
| uvpp | 45.60 / 47.34 / 48.51 / 50.87 / 51.88 | 48.51 | ±7% |
| spdlog 1.17 同步 | 83.72 / 86.83 / 87.08 / 87.32 / 88.14 | 87.08 | ±2% |
| quill v15 | 27.88 / 35.38 / 39.90 / 50.19 / 55.48 | 39.90 | **±33%** |

再用两个独立探针钉地板（同一 18.8 MB 写 `/tmp` overlay）：

- **纯 `pwrite`**：64 KiB 块 37.72 / 44.34 / 47.98 ms；256 KiB 块 29–40 ms；4 KiB 块 70–78 ms。
- **WAL 的 mmap 脏化**（复用 4 MiB、`MAP_SHARED`，每 94 B memcpy 一次）：**0.75–0.90 ms** —— 不是瓶颈，脏页在测量窗口里不回写。
- **格式化**：`JsonFormatter::Format` 122 B 单条约 47.7 ns，200k 条约 8 ms（短键后更少）。

所以 uvpp 的 45.6–51.9 ms ≈ `pwrite` 地板（37.7–48.0）+ 格式化（~8 ms），**已经在地板上**；quill 的最低值 27.9 ms 低于同一地板探针的最好值，说明它的数字取决于「落盘时机落在节流窗口的哪一边」，±33% 的离散不足以判胜负。结论：这一格**本机不可判定**，不能写成领先，也不能写成落后；要真正分出高下得在裸盘/固定回写参数的机器上跑。

**`quota_gzip`：与 quill 平手（1.02×）。** 该格大头是 deflate + 归档，两方都在 20–22 ms，属「同类压缩库同档压缩级别」的物理下限。

JSON 写出没有引入第三方库：自研直接写 30.2 ns/条；同一份内容用 yyjson 0.13 每条新建 doc 115.8 ns、复用 doc 74.4 ns、接 bump arena 60.8 ns —— 写侧换库是退化，读侧（解析）才是 yyjson 的位置。

## 9. 在业务模块里接入

接入只有三步，**不要**为了打一行日志去 `std::string` 拼串（拼串本身就是这条路径上最大的一次分配）。

```cpp
if (log::Logger& lg = log::Default(); lg.Enabled(log::Level::kInfo, "signaling.register")) {
  const log::FieldValue fields[] = {
      log::Field("peer.id", peer_id),                    // std::string_view
      log::Field("register.replay", replay),             // bool
      log::Field("endpoint.count", static_cast<std::int64_t>(endpoints.size())),
  };
  lg.LogWithFields(log::Level::kInfo, "signaling.register", "register accepted", fields);
}
```

### 9.1 三条硬规则

1. **先 `Enabled(level, tag)` 再建字段数组。** 被过滤时这条路径只剩一次原子读；漏了这一步，字段构造（包括 `Field()` 里的整数转字符串）会白跑。
2. **`LogWithFields` 的 `fields` 是 `std::span<const FieldValue>`**，传栈上数组即可；它只在本调用内被消费，不会持有指针。要固定源码位置用 `LogWithFieldsAt`。
3. **`message` 用短句，变化的信息放字段。** `"register accepted"` 而不是 `"register accepted for peer 42 (replay=false)"` —— 前者在文本 sink 里是一段常量，后者每行都要重新格式化。

### 9.2 级别怎么定

| 级别 | 用在哪 | 判据 |
|---|---|---|
| `kDebug` | 每连接、每次请求级的高频事件 | 生产默认关；万级 QPS 的路径上 Info 会自己变成负载 |
| `kInfo` | 业务事件（注册成功、任务下发、状态迁移） | 一个业务动作一行，不与数据量成正比 |
| `kWarn` / `kError` | 可恢复的异常 / 需要人看懂的失败 | 必须带足以定位的字段（id、错误码） |
| `kFatal` | 进程即将退出 | 走同步落盘，不受 `flush_each` 影响 |

### 9.3 tag 与字段命名

- **tag 用 `子系统.事件`**，点分、全小写、不超过两级：`signaling.conn`、`signaling.register`、`pcdn.dispatch`。tag 会被 Logger 的路由表匹配，`RouterSink` 按它分流文件。
- **字段名有 OTel 语义就照 OTel 写**：`network.transport`、`server.connection.id`、`peer.id`、`session.id`、`error.type`。自有的再自己起名（`pcdn.node`、`register.replay`）。
- **不要把 id 塞进 tag**（否则路由表爆炸、文件句柄也跟着爆）；id 是字段。

### 9.4 怎么测

用 `tests/support/test_support.h` 的 `LogCapture`：它把 `Default()` 临时接到 `MemorySink`，析构时还原原 sink 与级别，断言直接读快照。

```cpp
uvpp_test::LogCapture logs(uvpp::log::Level::kInfo);
// ... 触发一次注册
CHECK_TRUE(uvpp_test::WaitFor([&]() { return logs.CountTag("signaling.register") == 1; }));
const auto line = logs.FirstTag("signaling.register");
CHECK_TRUE(line.has_value() && line->message == "register accepted");
```

断言要落在**真实调用点**（真实握手、真实下发），不要为了打日志而新建测试专用的调用路径；高频路径上的用例记得先等 `stats().active == 0` 再读日志，否则读循环收尾的先后顺序会让断言偶发失败。

### 9.5 已在哪些地方落地

| 位置 | tag | 级别 |
|---|---|---|
| `src/signaling/access.cc`（连接建立 / 收尾） | `signaling.conn` | `kDebug` |
| `src/signaling/access_session.cc`（注册成功 / 幂等回放） | `signaling.register` | `kInfo` |
| `src/pcdn/deploy_dispatcher.cc`（首次下发 / 幂等命中） | `pcdn.dispatch` | `kInfo` |

逐包路径（转发、编解码）**还没有接**：那里的约束是先有采样开关与零分配字段，再谈打点，否则日志会盖过被观测的路径本身。

## 10. 复现与门禁

```sh
# 单元测试（四个分组）
./build/uvpp_tests version log log_route log_template

# 性能门禁（--budget 必须给绝对路径，否则机器类对不上会 no baseline）
./build/uvpp_bench_log --gate --rounds=5 --budget=$PWD/benchmarks/log_budgets.tsv

# 四小时浸泡：硬判定 dropped==0 / pending==0 / 无 .part. 残留
./build/uvpp_bench_log --soak-seconds=14400 --soak-threads=4

# 竞品六格（竞品只作 -I 路径，不进 submodule）
cmake -DUVPP_BUILD_BENCHMARKS=ON -DUVPP_BENCH_COMPETITORS_DIR=/path/to/dir ..
./build/uvpp_bench_log_compare            # 或 --file / --file_2t / --json / --flush_each / --console / --quota_gzip

# ASAN + UBSAN
cmake -DUVPP_SANITIZE=address,undefined -DUVPP_BUILD_TESTS=ON .. && make uvpp_tests -j1
```

## 11. 已知限制

- **平台**：Linux x86_64 有实测；Windows/macOS 只有 CI 采数作业（无预算行，只采不判）；Android/iOS 未在真机量过。
- **`mapped`/`zero_copy` 语义正确但更慢**（缺页），默认走 WAL。
- **掉电**：只有 `sync_flush=true` 才覆盖，且没有真实掉电测试手段。
- **API 未冻结**：不承诺向后兼容；公开面在收敛中。
- **归档无读取接口**：只保证压缩包可被标准工具解开。
- **`quota_bytes` 按实例计**：多进程共享目录需要上层自己收敛。

## 12. 相关文档

| 文档 | 内容 |
|---|---|
| `docs/LOG-BACKPRESSURE.md` | 背压水位、配额计量单位、异步压缩排空 |
| `docs/LOG-BENCHMARK.md` | 历史基线与逐格竞品数据、不可比之处 |
| `docs/LOG-PERF-GATE.md` | 门禁判据、标定采样与稳定性 |
| `docs/LOG-PLATFORM-MATRIX.md` | 跨平台行为矩阵与静态检查 |
| `docs/LOG-PRODUCTION-READINESS.md` | 性能/bug/上线三问的证据与缺口 |
| `docs/OPTIONS.md` | 编译期开关与全部选项（脚本重生成） |
