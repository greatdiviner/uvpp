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

## 8. 性能（v7.24.2 实测，6 个格子）

200k 条 × 32 B，同进程配对、每轮重建 sink、5 轮取最好；主机 `x86_64 Intel Xeon 6759P`、2 核。
复现见第 9 节。

| 格子 | uvpp | spdlog 1.17 同步 | quill v15 | 对 spdlog | 对 quill |
|---|---:|---:|---:|---:|---:|
| `file` 单线程只写消息 | 9.9–11.3 ms | 38.4–38.7 | 26.0–29.8 | 3.4–3.9× | 2.3–3.0× |
| `file_2t` 两线程共用 sink | 8.0–8.2 ms | 37.3–38.3 | 30.7–34.1 | 4.6× | 3.8–4.3× |
| `flush_each` 每条都提交 | 20.8 ms | 707–709 | n/a | 34× | n/a |
| `console` 输出到 /dev/null | 4.0–4.4 ms | 45.9–46.3 | 26.6–28.0 | 10.3–11.5× | 6.3–6.6× |
| `quota_gzip` 256 KiB 分片+4 MiB 配额+归档 | 14.7–18.4 ms | 43.3–43.8 | 37.7–41.0 | 2.4–2.9× | 2.2–2.6× |
| `json` 最小 schema（时间+级别+正文） | 37.8–40.0 ms | 81.5–83.6 | 31.2–43.0 | 2.1–2.2× | **0.8–1.1×（平手）** |

`json` 一格不领先的原因是量化过的：该格受**写带宽**限制（同 sink 下 32 B 纯文本 9.1 ms、125 B 纯文本 29.2 ms、
122 B JSON 36.9 ms），我们的每条比 quill 多 28 B，格式化只多占 38 ns/条。

JSON 写出没有引入第三方库：自研直接写 30.2 ns/条；同一份内容用 yyjson 0.13 实测每条新建 doc 115.8 ns、
复用 doc 74.4 ns、接 bump arena 60.8 ns —— 写侧换库是退化，读侧（解析）才是 yyjson 的合适位置。

## 9. 复现与门禁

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

## 10. 已知限制

- **平台**：Linux x86_64 有实测；Windows/macOS 只有 CI 采数作业（无预算行，只采不判）；Android/iOS 未在真机量过。
- **`mapped`/`zero_copy` 语义正确但更慢**（缺页），默认走 WAL。
- **掉电**：只有 `sync_flush=true` 才覆盖，且没有真实掉电测试手段。
- **API 未冻结**：不承诺向后兼容；公开面在收敛中。
- **归档无读取接口**：只保证压缩包可被标准工具解开。
- **`quota_bytes` 按实例计**：多进程共享目录需要上层自己收敛。

## 11. 相关文档

| 文档 | 内容 |
|---|---|
| `docs/LOG-BACKPRESSURE.md` | 背压水位、配额计量单位、异步压缩排空 |
| `docs/LOG-BENCHMARK.md` | 历史基线与逐格竞品数据、不可比之处 |
| `docs/LOG-PERF-GATE.md` | 门禁判据、标定采样与稳定性 |
| `docs/LOG-PLATFORM-MATRIX.md` | 跨平台行为矩阵与静态检查 |
| `docs/LOG-PRODUCTION-READINESS.md` | 性能/bug/上线三问的证据与缺口 |
| `docs/OPTIONS.md` | 编译期开关与全部选项（脚本重生成） |
