# 开发计划：对标 Go 的协程基础设施补齐

## 目标

以 Go 标准库的并发原语与 `context` 语义为基准，补齐 uvpp 协程层在「使用手感」和「行为语义」上的短板，
让最终用户写 uvpp 代码时不需要理解底层 libuv 回调、不需要手写状态机，行为和 Go 尽可能一致：
**开箱即用、可组合、默认安全、取消可传播、命名/参数形状统一**。

约束不变：C++23、`-fno-exceptions`、纯错误码 `Result<T>`、资源用 `defer`/RAII、不得引入裸指针所有权、
新增能力可编译裁剪，不破坏已发布的 `v3.x` API（旧入口保留薄适配或标注弃用）。

> **实施状态（v4.15.0）**：
> - **G1 已完成（v4.13.0）**：`Select`（`include/uvpp/select.h`）、`Context`（`include/uvpp/context.h`）、
>   `Channel::Range/Len/Cap`（`include/uvpp/go.h`）、启动 `Go/Detach/Join`（`include/uvpp/task.h`），
>   `tests/test_go_parity.cc` 9 项覆盖，默认构型 843/843 全绿。
> - **G2 已完成（v4.14.0）**：`RWMutex`（`include/uvpp/go.h`）、`Ticker::Reset/period`、`After`、
>   `AfterFunc`/`AfterFuncTimer`、`Stream::ReadAtMost`、`include/uvpp/combinators.h`（`Copy/CopyN`、
>   `Singleflight`、`FanIn/FanOut/Pipeline`）、`GoOn(loop, fn)`、`ErrGroupOptions{limit,aggregate_errors}`
>   与 `ErrGroup::errors()/SetLimit()`，`tests/test_go_g2.cc` 6 项覆盖；默认构型 849/849 全绿。
>   `Once`/广播沿用既有 `AsyncOnce`/`Event`；限速拷贝未内建独立 API（可用 `Semaphore`/`CancelToken`
>   在上层实现），其余 G2 项已落地。
> - **G3 已完成（v4.15.0）**：`SchedYield` 显式让出与 FIFO 公平性用例、`Loop::Options::long_task_warn_threshold`
>   长任务告警、统一 `ResumeCoroutine` 切片计时、`Loop::Metrics` 新增任务/park/取消/等待分位/长任务指标、
>   `docs/GO-COOKBOOK.md` + 5 个可运行示例（context/channel/select/errgroup/ticker）、`tests/test_go_g3.cc`
>   4 项语义与拆除用例；默认构型 853/853 全绿。详见 `docs/DESIGN.md` §17.87 与 `CHANGELOG.md`。

## 现状盘点（要补的短板）

| 领域 | Go 侧习惯 | uvpp 现状 / 缺口 | 优先级 |
| --- | --- | --- | --- |
| 启动语义 | `go f()` 立即调度，调用方无需保留 handle | `Task` 惰性，必须 `UVPP_GO`/`Spawn` 才跑；detach 与 join 的取舍不够顺手 | P0 |
| 多路等待 | `select` 同时等 channel/IO/timer/context | 只有 `Channel::Recv`、`WhenAny` 静态集合，缺 `select` 风格的动态可组合等待 | P0 |
| context | `WithCancel`/`WithTimeout`/`WithDeadline`/`WithValue` | 已有 `CancelSource`/`Deadline`，缺 `WithValue`/原因查询便捷封装/上下文透传约定 | P0 |
| channel | 有缓冲/无缓冲、range、close、select、len/cap | 已有基础 `Channel<T>`，缺 `Range`/`Select`/关闭广播便捷模式与一致性语义说明 | P0 |
| 同步原语 | `sync.WaitGroup`/`Mutex`/`RWMutex`/`Once`/`Cond`/`Semaphore` | 已有 `WaitGroup`/`Mutex`/`Semaphore`/`Event`，缺 `RWMutex`、`Once`、`Cond`/`Broadcast` 统一体验 | P1 |
| 错误组与监督 | `errgroup`、首错取消、并发限流 | 已有 `ErrGroup`/`TaskGroup`，缺限流/重试/任务监督组合模板与一致错误码 | P1 |
| 定时器 | `time.Sleep`/`After`/`AfterFunc`/`Ticker` | 已有 `SleepFor`/`Deadline`，缺 `After`/`AfterFunc`/`Ticker` 协程友好包装 | P1 |
| 数据搬运 | `io.Copy`/`io.CopyN`/`bufio.Reader` | 缺统一的流拷贝/限速拷贝/按行读取组合器（需接入统一 `Stream`） | P1 |
| 调度公平与可观测 | 抢占式调度、`GOMAXPROCS`、`runtime` 指标 | 协作式单 loop，缺任务让出预算/长任务告警/fairness 说明 | P2 |
| 跨线程 | Go 无感，channel 跨 goroutine | `UVPP_GO` 跨线程有约定但示例/约束分散，缺 `GoOn(loop, fn)` 一类显式入口 | P1 |

## 分波实施

### 波次 G1：核心语义补齐（P0，必须）— **已完成（v4.13.0）**

1. **启动与生命周期**：统一 `Go(loop, task)` / `Spawn` / detached 语义，补 `Go` 便捷入口并明确
   「Task 惰性、`UVPP_GO` 立即投递、handle 析构是否取消」的规则；提供 `Detach` 与 `Join` 两种清晰写法。
2. **Select / 动态等待**：`Select(...)` 支持任意数量 case（channel send/recv、`SleepFor`/timer、取消 token、
   任意 `Task<T>` 结果），返回命中索引与结果；必须支持取消传播与无泄漏。
3. **Context 值**：在 `CancelToken` 派生链上支持 `WithValue`（或独立 `Context` 视图），不侵入现有
   `CancelSource` 热路径；提供 `context.Value` 风格访问与取消原因/超时分类 helper。
4. **Channel 体验补齐**：`Range(fn)`/迭代器、`Close` 后广播语义确认、`Len/Cap`、`Select` 配合测试；
   文档明确与 Go channel 的差异边界（如 buffer 调度顺序不作强承诺）。
5. **取消一致性**：所有 I/O、Channel、`SleepFor`、`Lock`、DNS、Timer、RPC 操作统一观察注入 token，
   取消码统一：显式取消 `UV_ECANCELED`、超时 `UV_ETIMEDOUT`、上游关闭 `UV_EOF`/`UV_EPIPE`。

### 波次 G2：同步与组合原语（P1）— **已完成（v4.14.0）**

1. `RWMutex`（读共享/写独占、FIFO、新读者让等待写者防饿死）已落地；`Once` 由既有 `AsyncOnce`
   覆盖（真实失败粘住、取消可重试），广播由既有 `Event` 覆盖；独立 `Cond` 未新增。
2. 定时器：`After(delay, token)`、`AfterFunc(loop, delay, fn)`/`AfterFuncTimer`、`Ticker::Reset/period`
   已落地，均基于现有 `Timer` 并遵守 `CancelToken`（`Ticker/AfterFuncTimer` 操作在 loop 线程）。
3. 组合器：`FanIn`/`FanOut`/`Pipeline`、`Copy`/`CopyN`（`CopyResult.bytes` 统计、`ReadAtMost` 保留
   剩余字节）、`Singleflight<T>`、`ErrGroup` 并发上限门（`ErrGroupGate`）已落地；限速拷贝 API 未内建。
4. 跨线程入口：`GoOn(Loop*, fn)` 已落地并通过线程归属 + Join 测试。
5. `ErrGroup` 增强：`ErrGroupOptions{limit, aggregate_errors}`、`SetLimit`、`errors()` 已落地；
   首错取消兄弟与 token 透传保持既有语义。

### 波次 G3：行为一致性与体验打磨（P2）— **已完成（v4.15.0）**

1. 调度公平性：单个协程长计算不主动 `co_await` 时不让出 loop —— `SchedYield()` 显式让出约定与
   `Loop::Options::long_task_warn_threshold` / `Metrics::long_task_warnings` 长任务告警已落地，
   不引入抢占式线程，明确与 Go 运行时差异。
2. 惯用法层：`docs/GO-COOKBOOK.md` + `examples/go_context.cc` / `go_channel.cc` / `go_select.cc` /
   `go_errgroup.cc` / `go_ticker.cc` 五个可运行一页式示例已落地。
3. 观测：`Loop::Metrics` 新增 `tasks_spawned/tasks_completed`、`parks`、`cancels`、等待时长
   `wait_p50/p95/p99_ns`（直方图上界）、`max_wait_ns`、`max_task_duration_ns`、`long_task_warnings`。
4. 兼容性：`tests/test_go_g3.cc` 4 项覆盖成功/取消/超时/关闭/并发竞态/loop 拆除；Linux/Windows/
   Android/macOS 测试对象交叉编译检查（iOS 需 Xcode SDK/CI）。

## 验收标准

- 每个新增原语都有对应 Go 行为对照表（相同点/有意差异），并在 `README.md`/`DESIGN.md` 更新。
- `select`、`context`、`channel range`、`ticker`、`RWMutex/Once` 至少各一组真并发 + 取消传播用例。
- 默认构型全量测试全绿；不引入异常、不要求 RTTI；开启所有新原语后对外 API 仍保持 `Result`/`Task` 统一形状。
