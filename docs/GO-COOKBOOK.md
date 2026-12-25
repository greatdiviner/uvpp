# uvpp Go 惯用法 Cookbook（一页版）

> 目标：把 Go 标准库里最常用的 `context` / `channel` / `select` / `errgroup` / `ticker`
> 直接映射成可运行的 uvpp 示例。每个示例都是独立可编译、可退出 0 的单文件，位于 `examples/go_*.cc`。
> 所有原语均为 **loop-affine**；在 loop 线程外启动协程用 `UVPP_GO(loop, ...)` / `Spawn`，
> 在 loop 线程内做同步初始化用 `LoopThread::RunInLoopSync`，跨线程同步调用投递用 `GoOn`。

## 1. Context：超时、值透传、取消原因

```cpp
Context root = Context::Background().WithValue("tenant", std::string("pcdn"));
Context request = root.WithTimeout(loop, 20ms);
auto waited = co_await SleepFor(100ms, request.Done());
if (!waited && request.IsTimeout()) {
  // request.reason() == UV_ETIMEDOUT, request.cause().text == "context deadline exceeded"
}
```

- 值不可变：`WithValue` / `WithCancel` / `WithTimeout` 返回子 Context，拷贝共享取消状态。
- 取消沿父子链单向传播；传给支持 `CancelToken` 的 awaiter 即可随时中断。
- 可运行示例：`examples/core/go_context.cc`（`./build/uvpp_example_go_context`）。

## 2. Channel：生产消费、缓冲、关闭/EOF

```cpp
Channel<int> jobs(4);
UVPP_GO(loop, [&]() -> Task<void> {
  for (int i = 1; i <= 5; ++i) co_await jobs.Send(i);
  jobs.Close();                       // 之后 Send 得 UV_EPIPE，Recv 排空后得 UV_EOF
}());
auto v = co_await jobs.Recv();
```

- `capacity == 0` 是无缓冲（直接握手）；读写均在 loop 线程；跨线程生产者先 `Post`。
- `Channel::Range(fn)` 读到关闭返回正常结束；`Len()/Cap()` 可观测。
- 可运行示例：`examples/core/go_channel.cc`（`./build/uvpp_example_go_channel`）。

## 3. Select：channel / timer / context 多路等待

```cpp
auto index = co_await Select(
    SelectRecv<std::string>(events, [](Result<std::string> v) { /* case 0 */ }),
    SelectSleep(500ms, []() { /* case 1 */ }));
// index 是 Result<size_t>：命中 case 下标；外层 token 取消时为 UV_ECANCELED / UV_ETIMEDOUT
```

- 非 default case 随机顺序尝试，最多执行一次 channel 操作；未命中分支持久化注册会被清理。
- 支持 `SelectRecv` / `SelectSend` / `SelectSleep` / `SelectCancel` / `SelectHandle` / `SelectDefault`。
- 显式 token 重载：`co_await Select(ctx.Done(), cases...)`。
- 可运行示例：`examples/core/go_select.cc`（`./build/uvpp_example_go_select`）。

## 4. ErrGroup：限流、首错取消兄弟、聚合错误

```cpp
ErrGroup group(loop, ErrGroupOptions{.limit = 2, .aggregate_errors = true});
group.Go([&](CancelToken token) { return Work(token); });     // 成员必须用 token 才能被取消
auto result = co_await group;   // 首个失败错误；兄弟被取消（UV_ECANCELED）
```

- `limit` 为 FIFO 并发上限；排队期间被组取消不记失败；`aggregate_errors` 时 `errors()` 记录全部非取消失败。
- 组必须在 loop 线程创建并等待（或作为 loop 上协程的局部对象）；先 `Go` 后 `co_await`。
- 可运行示例：`examples/core/go_errgroup.cc`（`./build/uvpp_example_go_errgroup`）。

## 5. Ticker：周期触发、Reset、Stop/EOF

```cpp
Ticker ticker(loop, 10ms);             // 构造/Reset/Stop 在 loop 线程
co_await ticker.Tick();                // 容量 1 channel；慢消费者合并 tick，dropped() 记丢失
ticker.Reset(5ms);
ticker.Stop();                         // 缓冲 tick 先交付，随后 Tick() 返回 UV_EOF
```

- 可运行示例：`examples/core/go_ticker.cc`（`./build/uvpp_example_go_ticker`）。
- 一次性等待用 `After(delay, token)`；回调定时器用 `AfterFunc(loop, delay, fn)`。

## 6. 公平性与观测约定

- uvpp 是**协作式**调度：单个协程连续执行不 `co_await` 会占住整个 loop。长循环请显式
  `co_await SchedYield()`（Go `runtime.Gosched()`），或在循环里塞 `co_await SleepFor(0ms)`。
- `Loop::Options::long_task_warn_threshold = 2ms` 开启长任务告警：单个 resume/task 切片超过阈值时
  `Loop::Metrics::long_task_warnings` 增加，`max_task_duration_ns` 记录最长切片。
- `Loop::GetMetrics(&m)`（loop 线程）还提供 `tasks_spawned/tasks_completed`、`parks`、`cancels`、
  `wait_p50_ns/p95_ns/p99_ns`（2x log2 直方图上界）与 `max_wait_ns`、`live_coroutines`。

### 编译/运行

```bash
cmake --build build --target uvpp_example_go_context uvpp_example_go_channel \
  uvpp_example_go_select uvpp_example_go_errgroup uvpp_example_go_ticker -j2
./build/uvpp_example_go_context   # 其余同理
```
