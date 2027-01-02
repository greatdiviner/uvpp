# uvpp 设计说明

本文回答三个问题：为什么不用"每个类里塞一个 heap Context"的写法、uvpp 如何保证关闭期的内存安全、以及哪些地方是被有意限制的。

> HTTP/1.1 · HTTPS · WebSocket · WSS 的生产可用结论、性能数据与遗留项见
> [HTTP-WS-TLS-AUDIT-FINAL.md](HTTP-WS-TLS-AUDIT-FINAL.md)（v5.5.5，L1 有条件通过，仅 Linux x86_64）。

## 1. 目标与不变量

设计目标只有三条：**接口是 C++ 的**（RAII + `shared_ptr`，不需要用户记住 `uv_close` 和 `h->data`），**错误是 C 的**（只有 `int` 错误码，库内不用 C++ 异常），**语义是 libuv 的**（不重新发明调度，不掩盖线程规则）。

由此推出四条不变量，代码里所有看似绕的地方都在维护它们：

1. **一个 loop 只被一个线程驱动**。`Loop` 记录"驱动线程"id，未运行前为空（无人是 loop 线程），首次 `Run()/RunOnce()/RunNoWait()` 时登记。
2. **句柄内存的生命周期 ≥ libuv 句柄的生命周期**。`uv_close()` 之后 libuv 仍可能在后续迭代里访问 `h->data`，所以不能"关掉就 delete"。
3. **`uv_close` / `uv_timer_start` / `uv_stop` 只在 loop 线程调用**。跨线程请求一律经任务队列 marshalling。
4. **回调永远在 loop 线程，且只在句柄活着时触发**。`Close()` 之后不再有回调。

## 2. 为什么不是"每个类一个 Context"

参考实现（`red-vod-sdk/src/uv_wrapper`）的模式是：每个 wrapper 里放一个 `heap Context`，`uv_xxx_t` 作成员，`h->data = context`，关闭时

```cpp
uv_close(h, [](uv_handle_t* h) { delete static_cast<Context*>(h->data); });
context_ = nullptr;   // 立刻置空
```

这个模式能跑，但有三个结构性问题，无论怎么补都会漏：

- **所有权二元化**：wrapper 和 libuv 都想决定 Context 何时死亡。置空 `context_` 只是让 wrapper "假装"放手，close 回调没跑就永远泄漏；反过来 close 回调先跑，wrapper 再访问就是 UAF。
- **无状态可查**：close 是否已请求、是否已完成，只体现在"指针是不是 nullptr"，于是"幂等 Close"和"关闭中再次 Close"都无法表达。
- **类型擦除靠 `void*`**：`h->data` 指向的 Context 具体类型只有回调自己知道，一旦通道复用（timer vs poll）就没有编译期约束。

uvpp 换成：**`uv_xxx_t` 放在派生 core 里，core 独立堆分配 + 侵入式引用计数**。

```
Handle (shared_ptr)  ──core_──▶  TimerCore : HandleCore
                                     │ node ─▶ uv_timer_t （core 的第一个成员）
uv_timer_t.data ─────────────────────┘
```

`HandleCore` 提供：`node`（libuv 句柄指针）、`loop`、`type`、`owner`（回指 wrapper）、`mutex` + `on_close`、`refs`、`close_requested`、`closed`。引用计数协议：

- 构造时 `refs = 1`（**wrapper 持有的那一份**）。
- `detail::AttachNode()` 成功后 `AddRef()` → `refs = 2`（**libuv 持有的那一份**，直到 close 回调跑完）。
- wrapper 析构 / 关闭完成时谁先放手谁 `Release()`，**最后一个 `Release()` 负责 `delete this`**。

于是两种极端顺序都安全：wrapper 先死（libuv 还持有 → 内存活着 → close 回调里 `Release()` 归零释放）；close 回调先跑（libuv 释放 → wrapper 还持有 → 之后析构时安全访问 `closed` 等字段）。

一个容易踩的细节：**`Handle::~Handle()` 必须同时清掉 core 里的回指 `owner`**。只清 wrapper 侧的 `core_` 的话，core 会在 `owner` 里留下悬垂指针，等到 loop teardown 通过 `owner->DetachCore()` 回调时就写到了已释放对象上。这条是实测抓出来的（见 §8 第 3 条）。

## 3. 关闭路径

```
Handle::Close()                         （任意线程，幂等）
  ├─ close_requested.exchange(true) 已为 true → 直接返回
  ├─ core->loop == nullptr          → CloseCore(core)
  ├─ 当前线程 == loop 线程 或 loop 未运行 → CloseCore(core)      // 立即关
  └─ 否则 loop->Post([core]{ CloseCore(core); })                // 排队关
        └─ Post 失败（loop 正在 teardown）→ 由 ~Loop 的 uv_walk 兜底

detail::CloseCore(core)
  └─ uv_is_closing(node) ? 返回 : uv_close(node, &detail::FinishClose)

detail::FinishClose(node)
  ├─ closed = true
  ├─ owner = exchange(nullptr) → owner->DetachCore()   // 清 wrapper 侧指针 + 释放 wrapper 引用
  ├─ 锁内取出 on_close，锁外调用                        // 用户回调里可以安全析构
  └─ Release()                                        // 释放 libuv 引用，可能 delete core
```

"loop 未运行就直接关"这条分支不是优化，而是必需：一个还没 `Run()` 的 loop 上不存在并发回调，此时跨线程投递任务反而会让句柄永远关不掉。

`FinishClose` 里先取 `owner` 再取 `on_close`、两者都在锁外执行，是为了让用户能在 close 回调里安全地再操作其它句柄甚至析构自己。

## 4. Loop 的任务队列：一个 async + 一把锁 + 一个 CAS

`Loop::Post()` 的核心不是"创建一个 async 发一次"，而是：

- **一个常驻 `uv_async_t wakeup`**，整个 loop 只有一个（`uv_async` 的语义本来就是"合并通知"）。
- `std::mutex` + `std::deque<Task>` 保护任务队列。
- `std::atomic<bool> wakeup_armed`：只有 CAS 成功（从 false 到 true）的那个线程真正 `uv_async_send()`，避免每次 Post 都陷进内核。

`OnWakeup`（loop 线程）先 `wakeup_armed = false`，再按预算 drain：

```cpp
max_tasks_per_tick = 256;   // 一次唤醒最多跑 256 个任务
max_pending_tasks  = 1<<20; // 队列上限，超过就让 Post 返回 false（背压）
```

预算用尽且队列非空时重新 arm，下一个迭代继续——这是防止"生产者疯狂 Post 把定时器和 I/O 饿死"的关键。`max_pending_tasks` 则是给上游一个明确的失败信号，而不是无限吃内存。

`RunInLoopSync()` 用 `promise/future` + `cv.wait_for(timeout)`；**在 loop 线程内被调用时改为就地执行**（否则等自己，必自锁）。超时返回 `false`，任务不会因为等待方离开而被取消——所以任务不得捕获等待方的栈变量。

## 5. Stop：唯一不能直接跨线程的"停止"

`uv_stop()` 明确不是线程安全的。uvpp 的 `Stop()`：

1. CAS `state → kStopping`；
2. 若当前线程就是 loop 线程 → 直接 `uv_stop()`；
3. 否则只 `uv_async_send(&wakeup)`，由 `OnWakeup` 在 loop 线程里发现 `state != kRunning` 再 `uv_stop()`。

这就是为什么 `Loop::Run()` 循环写的是

```cpp
while (state == kRunning) { uv_run(UV_RUN_DEFAULT); if (!uv_loop_alive) break; }
```

而不是只调一次 `uv_run`：`Stop()` 可能发生在 `uv_run` 返回之后、循环条件判断之前，需要再检查一次状态。状态机是 `kCreated → kRunning → kStopping → kStopped → kClosed`，`Run()` 用 CAS 保证一个 loop 只能跑一次。

## 6. Loop 与线程解耦

`Loop` 不持有 `std::thread`，因为"loop"和"跑 loop 的线程"是两个正交概念（测试里需要手动 `RunNoWait()` 逐帧驱动，服务里需要后台线程，嵌入端可能要挂到已有线程）。`LoopThread` 负责后者：

- 构造时在**调用线程**创建 `Loop`（`uv_loop_init` 允许），`Start()` 才 spawn 线程跑 `Run()`；
- `Loop*` 通过 `std::atomic<Loop*> loop_ptr_` 暴露，`Join()` 时先 `join()` 再 `loop_.reset()`。

这个顺序保证 `~Loop` 永远在 loop 线程退出之后执行——于是 teardown 天然没有并发，不需要为"析构时另一个线程正在回调"设计复杂协议。`MakeOnLoop<T>(args...)` 用 `RunInLoopSync` 把"构造句柄"搬到 loop 线程，解决"句柄必须在 loop 线程创建"的样板代码。

## 7. `~Loop` 的 teardown 顺序（每一步都有原因）

```
0. 注册的子对象 OnLoopShutdown()              // DNS resolver 先停泵
1. state = kClosed；tearing_down = true        // Post 从此失败，不再接受新任务
2. DiscardTasks()                              // 丢弃，不执行
3. uv_walk 收集句柄到 vector                    // 不在 walk 回调里改队列
4. uv_close(wakeup)                            // 内部 async 先关掉
5. 逐个 detach + CloseCore(用户句柄)
6. 有界 drain：while (uv_loop_alive && spins < 1000) uv_run(NOWAIT)
7. uv_loop_close()
```

- **第 0 步是给"不是句柄的东西"留的**：DNS resolver 自带泵线程并会往 loop 里 `Post`，但它不是 `uv_handle_t`，`uv_walk` 看不见它。如果等第 2 步之后才发现它，它会继续往已关闭的队列里投递、并在 loop 死后回调。所以 `Loop` 维护一个 `std::vector<detail::LoopChild*>`（`AddChild`/`RemoveChild`），析构时先快照再逐个 `OnLoopShutdown()`。
- **第 2 步丢弃而不是执行**：队列里的任务常常捕获了调用方的栈变量（`RunInLoopSync` 超时后尤其如此），loop 销毁时这些栈帧早已不在，执行它们就是 UAF。真正需要"跑完再退"的语义由 `Stop()` + 正常 `Run()` 退出提供，而不是靠析构兜底。
- **第 3 步先收集**：`uv_walk` 的回调里调用 `uv_close` 会改动 libuv 的 handle 队列，边遍历边改是未定义行为。
- **第 4 步必须早于第 6 步**：`uv_async_t` 一旦 init 就是 active handle，只要它还开着，`uv_loop_alive()` 永远为真，drain 必然跑满全部预算。早期版本把它放在 drain 之后，`stop_returns_promptly` 用例实测多花 2 秒，就是这个原因。
- **第 6 步必须有界**：close 回调理论上一定来，但用户可能自己 `uv_ref` 了别的 handle，或者 work 请求还在池子里。析构函数不能无限等，预算耗尽后 `uv_loop_close()` 失败也无所谓——loop 的内存随 `Impl` 一起释放，只是残留句柄会泄漏，属于"用户违约"。

## 8. 参考实现的缺陷对照

以下 8 条都在 `red-vod-sdk/src/uv_wrapper` 里实际存在，uvpp 逐条改了；括号里是对应用例。

| # | 缺陷 | 后果 | uvpp 的做法 |
| --- | --- | --- | --- |
| 1 | `UvLoop::Start` 用 `UV_RUN_NOWAIT` 死循环 | 空转占满一个 CPU 核 | `Run()` 用 `UV_RUN_DEFAULT`，靠 `uv_async` 唤醒与 `Stop()` 退出（`loop.*`） |
| 2 | `PostTask` 每次 `make_shared<UvAsync>` 新建句柄 | 一个任务一个 `uv_async_t`，句柄泄漏 + 唤醒风暴 | 单例 `wakeup` + 队列 + `wakeup_armed` CAS（`loop.executes_posted_tasks_in_order`） |
| 3 | 跨线程直接 `uv_timer_start` / `uv_close` | 数据竞争、句柄表损坏 | 只允许 loop 线程操作；`Close()` 跨线程自动 marshal（`lifetime.close_from_foreign_thread_completes`） |
| 4 | `Close()` 里 `uv_close` 后立刻置空 `context_` | close 回调里的 `delete` 永不执行（泄漏），或访问已析构的 `this`（UAF） | `HandleCore` 双引用计数，最后一个 `Release()` 才 `delete`（`lifetime.*` 全部） |
| 5 | `DispatchTask` 在 loop 线程调用会自锁；超时后任务仍持有已销毁的栈上 `CV_PREPARE` | 死锁 / 悬垂引用 | loop 线程内就地执行；超时即返回且任务不得捕获等待方栈变量（`loop.sync_from_loop_thread_runs_inline` / `sync_times_out_while_loop_is_busy`） |
| 6 | `uv_loop_close` 失败只空转 100 次就放弃 | 残留 handle 全部泄漏，且无任何提示 | 有界 drain + `uv_walk` 统一关闭；失败只发生在"用户自己的裸句柄"场景 |
| 7 | `Loop()` 返回裸指针时锁已释放 | 竞态：拿到的 loop 可能正在被销毁 | `LoopThread::loop()` 用 `std::atomic<Loop*>`，`Join()` 后置空（`loop.cross_thread_post_after_stop_is_rejected`） |
| 8 | `uv_poll.test.cc` 用 `1024` 当 fd、`Start(1)` 用字面量 | 测试本身无效，测不出任何东西 | `tests/test_support.h` 用真实 loopback socket pair，事件掩码用枚举（`poll.*`） |

调试过程中还发现两个 uvpp 自身的设计错误（不是参考实现的），一并记在这里，因为都属于"只有真跑起来才会暴露"的类型：

1. **loop 线程归属误判**：`Loop` 构造函数把 `thread` 设成创建线程 id，于是主线程调 `RunInLoopSync` 时被误判为 loop 线程、任务就地执行，绕过了队列（顺序断言失败）。修正：构造时 thread id 为空（"未运行前无人是 loop 线程"），另设 `AdoptDriverThread()` 供手动驱动场景登记。
2. **析构期执行残留任务**：断言抛异常后栈展开，`~Loop` 又去 `DrainAll()` 执行队列里 200 个捕获了已销毁栈变量的 lambda，直接 AV（`0xC0000005`）。修正：改为 `DiscardTasks()`，语义写进注释和本文 §7。

## 9. 异步 DNS：为什么不能只用 `uv_getaddrinfo`

需求原话是"尽量不要包装系统同步 api 为异步，而是直接基于系统异步解析接口"，而 `uv_getaddrinfo()` 恰好是前者：它是 `getaddrinfo()` + libuv 线程池。所以这里做了三层结构，而不是一行包装。

**结构**：`detail::ResolverBackend`（`Start / Submit / Stop / kind`）抽象出"后端"，每个平台一个 TU（`resolve_windows.cc` / `resolve_apple.cc` / `resolve_threadpool.cc`），由 `CreateResolverBackend()` 工厂选一个；`uvpp::Resolver` 只管 pending 计数、loop 归属和回调派发，不关心底下是谁。线程池后端始终一起编译，既做 Linux/Android 的实现，也做原生后端 `Start()` 失败时的兜底。

**Windows：`GetAddrInfoExW()` + OVERLAPPED + 完成例程**

- 为什么必须有泵线程：完成例程是 APC，只投递给**发起调用的线程**，而且要在 alertable wait 里才会执行。libuv 的 loop 线程永远不进 alertable wait，所以"发起"和"等待"都得放在一个我们自己的线程上。
- 本机探针实测（`build/probe_async_dns.cc`）：`GetAddrInfoExW("localhost")` 返回 **997 `WSA_IO_PENDING`**，完成例程在 **另一个线程**（池线程 14984，发起线程 10388）里执行。也就是说 Windows 的实现既可能把完成例程当 APC 投给发起线程，也可能用池线程回调。
- 两个直接结论：① 泵线程不能用 `SleepEx(INFINITE, TRUE)` 傻等（探针这样写就挂死了），必须 `WaitForMultipleObjectsEx(..., TRUE)` 轮询 alertable 等待；② `Finish()` 必须假定"回调可能在任何线程"，因此全锁保护 + `finished.exchange()` 抢占。
- 同步完成路径（缓存命中时返回 0）也必须处理：此时不会有 APC，直接 `Finish()`。
- 取消：`GetAddrInfoExCancel(&cancel_handle)`，完成例程随后回报 `ERROR_CANCELLED` → `UV_ECANCELED`；还在排队没发出去的请求直接就地完成，不必等泵。

**Apple：`CFHost`（mDNSResponder）**

- 它是系统解析器本体，所以 `/etc/hosts`、scoped resolver、`.local` 语义全都保留——这不是"另一个 DNS 客户端"。
- `CFHost` 不是线程安全的：发起、取消、释放全部只在泵线程；其它线程只置标志 + 唤醒。
- 回调只在 run loop 跑着时到达，所以泵线程用 `CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true)` 推进。
- `CFHost` 没有 port/family 入参：端口只能来自数字型 service，family 只能解析后过滤，二者都写进了 README 的限制清单。

**Linux / Android：诚实标注，不假装**

内核没有异步 NSS 解析器（glibc `getaddrinfo_a` 内部也是线程），要"彻底无线程"只能自己发 UDP DNS 报文，但那会绕过 `/etc/hosts`、`nsswitch.conf`、systemd-resolved、mDNS 和搜索域——语义变了，不该由封装层偷偷替换。所以这里保留线程池后端，并通过 `Resolver::kind()` 让调用方在运行时能看出拿到的是哪一种。

**生命周期上的四个坑**

1. `ResolveJob` 必须 `shared_ptr` 双持有（用户手里的 `ResolveRequest` + 后端记录）：用户丢掉 request 不代表查询结束，OS 还会回调。
2. 取消需要"反向指针"：`SetCancelHook` 装一个后端回调，**后端销毁前必须清空**，否则用户线程调 `Cancel()` 时会回调到已死的后端。
3. `Resolver` 不是 handle，`uv_walk` 找不到它 → 就是 §7 第 0 步的 `LoopChild`。另外 pending 计数要在 `Submit()` **之前** +1，因为后端可能同步完成（空 host、数字 IP、已取消）。
4. 泵线程退出后仍可能有一两个请求没等到系统回调。此时选择**故意泄漏**那条后端记录（`GetAddrInfoExW` 还要往里写 OVERLAPPED），把 job 标成 cancelled 后不再触碰——"泄漏 100 字节"远好于 UAF。

## 10. 平台差异与取舍

- **`uv_poll`**：Windows 只支持 socket，所以 `Poll::FromFd()` 在 Windows 直接返回 `nullptr` + `UV_ENOSYS`，`FromSocket()` 全平台可用。想统一体验就永远用 socket。
- **`uv_signal`**：Windows 只有 `SIGINT`/`SIGBREAK` 会真正投递。libuv 对 `SIGUSR1`（=10）这类非法值只做 `signum <= 0 || >= NSIG` 的范围检查，会"注册成功但永不触发"——uvpp 在 Windows 上主动返回 `UV_ENOSYS`，避免用户等一个不会来的事件。
- **`uv_work_t` 不是 handle**：没有 close 回调、不能 `uv_close`。`Work` 因此不继承 `Handle`，改用独立的 `Work::State`（`refs = 2`：wrapper + 请求），after 回调里释放请求侧引用。这也让"Work 对象先死、任务后完成"成为合法用法（`work.survives_work_object_destruction`）。
- **iOS/Android**：都是"库能编，运行要贴平台"，所以 uvpp 不做 `ALooper`/`BGTaskScheduler` 集成，只在文档里说明 loop 必须跑在自己拥有的线程上。
- **DNS 后端**：Windows 走 `GetAddrInfoExW`、Apple 走 `CFHost`、Linux/Android 只能是线程池（§9）。这条差异不像 `uv_poll` 那样能在编译期报错，所以用 `Resolver::kind()` 暴露出来，让调用方自己决定要不要在 Linux 上换方案。

## 11. 能力边界与可扩展方向

已封装的：`uv_loop`、`uv_async`、`uv_timer`、`uv_poll`、`uv_signal`、`uv_idle`/`prepare`/`check`、`uv_queue_work`、`uv_tcp`、`uv_pipe_t`（见 §15）、`uv_udp`、`uv_fs_*`（见 §14）、`uv_getaddrinfo`（Windows/Apple 上是系统异步解析）、`uv_getnameinfo`（见 §15）、`uv_fileno`/`uv_send_buffer_size`/`uv_recv_buffer_size`/写队列计量。

libuv 还有一批原语 uvpp 没有包：`uv_spawn`（子进程 + 管道 stdio）、`uv_tty`（终端）、`uv_fs_event`/`uv_fs_poll`（文件变更）、`uv_udp` 组播加入/退出、`uv_random`、`uv_os_*`（环境变量/主机名/网卡/cgroup 内存上限）、`uv_thread`/`uv_rwlock`/`uv_sem`（跨线程同步原语）、`uv_key_t`（线程局部）、`uv_metrics`（loop 计量）、`uv_loop_fork`、`uv_dlopen`。

按收益/成本排序，后续扩展的建议是：

1. **`uv_spawn`**：`Pipe` 已在 2.2 落地，stdio 三件套的前置条件就齐了；剩下的坑是父进程必须立刻关掉自己那份写端（否则子进程读不到 EOF），以及 Windows 的命令行引号必须交给 libuv 处理、不要自己拼字符串。
2. **`uv_udp` 组播加入/退出 + `uv_random`**：组播要 `uv_udp_set_membership`，IPv6 链路本地还需要 scope id（`Endpoint` 目前没有这个字段，得先补）。
3. **`uv_os_*` 薄封装**：`ExePath/TmpDir/HomeDir/Pid/Cwd/InterfaceAddresses/ConstrainedMemory`，都是同步取值套 `int* error`。其中 `uv_get_constrained_memory` 是容器里唯一正确的内存上限口径。
4. **`uv_metrics`**：`event_count` 直接可用，`idle_time` 需先 `uv_loop_configure(UV_METRICS_IDLE_TIME)`；这是判断"loop 是否饱和"的唯一量化依据。
5. **Promises/coroutine 外观**（`co_await loop->Await(...)`）：纯增值，等上面几项稳定后再做，否则会锁死 API 形状。
6. **代价高、收益低的**：`uv_fs_event`（平台差异极大：inotify/FSEvents/RDCW，且语义不一致）、`uv_tty`（终端能力弱，Windows 上更弱）、`uv_thread` 系列（C++ 标准库已经够用，包了只是增加不一致）、`uv_backend_fd`/`uv_backend_timeout`（只有要把 loop 嵌进 Qt/glib 才需要）、`uv_replace_allocator`（全局副作用）。

## 12. 没有异常：错误码契约怎么落到 API 形状上

"不用 C++ 异常"不是把 `throw` 换成 `return -1`，它改变了三件事：

1. **构造函数不能失败**。`uv_timer_init` / `uv_loop_init` 都会返回错误码，而构造函数无法把它们交出去。uvpp 的做法是：所有句柄的构造函数改成私有的 `T(Loop*, int* error) noexcept`，对外只留 `static std::shared_ptr<T> Create(Loop*, ..., int* error = nullptr)`。构造失败时构造函数调用 `Handle::AbortInit()`——把 core 的 wrapper 引用放掉、必要时 `uv_close`，于是对象退化成"空壳"（`core() == nullptr`），`Create` 看到空壳就返回 `nullptr` 并把错误码留在 `error` 里。工厂里用 `new T(...)` 而不是 `std::make_shared`，因为 `make_shared` 无法访问私有构造函数。
2. **返回值要能同时表达"成功"和"结果"**。规则很简单：`0` 成功、负值 = libuv 错误码；需要返回对象的地方返回 `shared_ptr`/`int`（如 `Tcp::TryWrite` 返回已写字节数，`UV_EAGAIN` 表示写不动），需要返回多个值的地方用出参（`Endpoint*`、`int* error`）。
3. **回调签名不许抛**。用户回调一旦抛异常，异常会穿过 libuv 的 C 栈（`uv_run` 的帧）——那是未定义行为，不是"能兜住"。uvpp 的选择是**不去 catch**：库内没有 `try/catch`（`LoopThread` 改用 `uv_thread_create`，连 `std::thread` 的 `system_error` 都不给它机会），并且把这条约束写进每个回调类型的注释。库目标默认加 `-fno-exceptions` / `/EHs-c-`（`UVPP_NO_EXCEPTIONS=ON`），让"偷偷 `throw`"直接编译失败。

顺带的好处：`LoopThread` 不再需要 `std::thread`（`uv_thread_create`/`uv_thread_join`/`uv_thread_equal` 是纯 C，失败只返回错误码），`Loop::Create`、`Resolver::Create` 也能如实报告 `uv_loop_init` 的失败，而不是在构造期把程序打断。

## 13. TCP / UDP：两个角色、两套 request 生命周期

**角色划分**直接映射 libuv：

| 角色 | TCP | UDP |
| --- | --- | --- |
| 服务端 | `Bind` → `Listen(backlog, cb)`，`uv_accept` 出来的连接以 `shared_ptr<Tcp>` 交给回调 | `Bind` → `RecvStart(cb)`，用 `SendTo(from)` 回到对端 |
| 客户端 | `Create` → `Connect(endpoint, cb)` → `ReadStart` / `Write` | `Connect(endpoint)` → `Send` / `RecvStart`（首个 `Send` 自动分配本地端口） |

**accept 的语义**：libuv 要求 `uv_accept` 必须在 `uv_connection_cb` 里对一个新的 client handle 调用，所以 uvpp 在回调内部 `Tcp::Create` 一个新句柄再 accept，成功才把 `shared_ptr` 交给用户；失败则 `Close()` 掉并回调 `(status, nullptr)`。**回调不是最后一个 owner**：把 `connection` 捕获进它自己的回调会形成环（core → `on_read` → `shared_ptr<Tcp>` → …），正确做法是服务端自己用容器持有会话（示例和测试都这么写）。

**请求的生命周期**：`uv_write_t` / `uv_shutdown_t` / `uv_udp_send_t` 都不是 handle，不能 `uv_close`，而且 libuv 只保证"buffers 在回调前有效"。因此每次写都 `new` 一个请求结构（`uv_xxx_t` 必须是第一个成员，回调里用 `reinterpret_cast` 还原），里面放 `std::string` 拷贝 + 回调；`uv_write` 返回错误时立刻 `delete`，否则等回调里释放。关闭句柄时 libuv 会以 `UV_ECANCELED` 回调未完成的请求，所以这条路径不会泄漏。

**读缓冲**：每个连接/套接字持有一块 `std::vector<char>`（TCP 默认 16 KiB，UDP 默认 64 KiB），在 `alloc_cb` 里复用，并把 `string_view` 交给回调——只在本次回调内有效。省掉了"每次 read 都 malloc/free"，代价是"回调里不能保存 `string_view`"，这一点写在 `ReadCallback` / `RecvCallback` 的注释里。UDP 的 `UV_UDP_PARTIAL` 映射成 `UV_EMSGSIZE`，让"数据被截断"和"完整收到"在错误码上可区分。

## 14. uv_fs：请求型 API、offset 化，以及线程池的天花板

**它不是句柄。** `uv_fs_t` 和 `uv_work_t` 一样不能 `uv_close`、不能取消，libuv 只保证"回调会来，或者进程没了"。所以形状是"提交返回 int，结果在回调里"，请求必须堆分配：`FsRequest` 里 `uv_fs_t` 是第一个成员，回调里 `reinterpret_cast` 还原成结构体，调完用户回调再 `uv_fs_req_cleanup()`，最后析构释放。

cleanup **必须**放在用户回调之后：`uv_fs_stat()` 的 `statbuf`、`uv_fs_scandir()` 的 `dirents`、`uv_fs_readlink()`/`realpath()` 的 `ptr` 都挂在 `req` 上，cleanup 会把它们 free 掉。顺序反了就是 UAF。

**`req->result` 是"结果"，不是"状态"。** `open` 返回 fd、`read`/`write`/`sendfile` 返回字节数、`scandir` 返回条目数、其余返回 0，出错才是负值。如果把它直接当 status 交出去，调用方拿到的 `status == 5` 既不是成功也不是失败。uvpp 在 `CompleteRequest()` 里统一归一成 `status = result < 0 ? result : 0`，真实结果从 `raw->result` 取——一次归一，而不是 25 个回调各写一遍（第一版就是各写一遍，测出来 `open_status == 5`，全组用例红）。

**为什么把 offset 做成必填参数。** 只提供"读当前文件位置"的话，同一个描述符上的多个读必须串行，否则 seek 竞争；要并行就得 `dup()` 一堆 fd。`pread`/`pwrite` 把位置放进参数，于是**一个 fd 就能承载任意多个并行分块**，uvpp 内部也不需要为 fd 加锁。`fs::kCurrentOffset`（-1）保留顺序语义给"追加写""流式读"这类场景。

**零拷贝与缓冲复用。** `Buffer` 就是 `{char*, size}`，uvpp 只存指针；请求结构体是唯一分配。单缓冲区路径（最常见）不碰 `std::vector`，只有 `ReadV/WriteV` 才把 `uv_buf_t` 数组放进请求。`ReadV/WriteV` 一次系统调用处理多段（scatter/gather），`SendFile` 在内核里拷，用户态不出缓冲区。

**4 GiB 上限来自 libuv，不是 uvpp。** `uv_buf_init()` 收 `unsigned int`，Windows 上 `uv_buf_t::len` 是 `ULONG`。所以超限的 `Buffer` 直接返回 `UV_EINVAL`，不静默截断。

**在飞计数用 `shared_ptr<detail::FsState>` 而不是裸成员。** 这样请求比 `Fs` 活得久也不 UAF：回调只碰 `state`，不碰 `Fs`。代价是每个请求一次 `shared_ptr` 拷贝。`Pending()` 读到的是真实在飞数。

**`~Loop` 与在飞请求。** 有未完成请求时 `uv_loop_close()` 返回 `UV_EBUSY`，§7 的 teardown 走的是"宁可泄漏内存也不 UAF"的分支。所以规则写在 `Fs` 的类注释里：销毁 loop 前等 `Pending() == 0`。

**`File` 的析构为什么同步 `close(2)`。** 关闭不需要 loop：`close` 是一次系统调用（微秒级），任意线程都安全。如果改成 post 给 loop，loop 已经停了就永远关不掉，fd 泄漏；而"等 loop 下一次迭代"还会让析构的语义依赖 loop 状态。代价是析构里可能有一次系统调用——对 RAII 来说这是正确取舍。`File::Close()` 则先把 `fd_` 置 -1（之后的调用立刻 `UV_EBADF`），再把关闭投给线程池。

**实测：64 MiB 复制（Windows 10 x64、Release、页缓存热、`UV_THREADPOOL_SIZE` 默认 4）**

| 在飞块数 | 1 | 2 | 4 | 8 | 16 |
| --- | --- | --- | --- | --- | --- |
| 吞吐 GiB/s | 1.02–1.36 | 1.37–1.39 | 1.39–1.42 | 1.42–1.44 | 1.07–1.09 |

单流已经接近页缓存带宽，2–8 流再多挤出 ~35%，16 流反而退化。原因不是 uvpp 的开销，而是**线程池只有 4 个线程**：每个 1 MiB 块要一次 read + 一次 write，两个系统调用都要抢线程；在飞请求超过池容量后只是排队，而且 16 个块交替写同一个文件会打乱内核的写合并。

结论要说得直白：**`uv_fs` 能保证的是"不阻塞 loop"，吞吐上限是线程池**。真要吃满 NVMe 得上 `io_uring`（Linux）、`kqueue`+`aio`、或 IOCP 的 overlapped 文件句柄——那是另一套绑定，不该伪装成 uvpp 的默认路径。`ReadV/WriteV`+offset 已经把"在池子里能拿到的并行度"拿满了。

**没封装的 fs 能力，以及为什么**：`uv_fs_opendir/readdir/closedir`（流式遍历，`Scandir` 一次性读全目录已经覆盖 99% 场景）、`statfs`（Windows 上语义和字段都不齐）、`futime`/`lutime`/`fchmod`/`chown`（低频，且 Windows 基本是空操作）、`mkstemp`/`mkdtemp`（`Open` + `EXCL` 能拼出来）、`uv_fs_event`/`uv_fs_poll`（平台差异极大，见 §11）。

## 15. Pipe 与 stream 骨架：一份读写状态机，两条创建路径

`uv_tcp_t` 和 `uv_pipe_t` 在 libuv 里是同一个类型族：都是 `uv_stream_t`。`uv_read_start`、`uv_write`、`uv_shutdown`、`uv_accept` 收的都是 `uv_stream_t*`，差别只在创建（`uv_tcp_init` / `uv_pipe_init`）、绑定/监听（`uv_tcp_bind` / `uv_pipe_bind2`）和连接（`uv_tcp_connect` / `uv_pipe_connect2`）。

所以 uvpp 把读写这部分抽成 `detail::StreamState` + 一组自由函数（`src/stream.cc`）：一个复用读缓冲、一堆 `uv_write_t` 请求、一个 `uv_connect_t`。`TcpCore` 和 `PipeCore` 各自内嵌一个 `StreamState`，通过 `HandleCore::stream_state()` 暴露；回调里 `static_cast<HandleCore*>(handle->data)` 之后就能拿到它。每次读写回调多一次虚调用，相对于一次 `read(2)` 是噪声。

没有用模板，也没有为复用去重构 `Tcp` 的公开类型：一个库的公开类型是资产，为了内部省 200 行去改它，代价（ABI、使用方代码、已有用例）远高于收益。也没有让 `Pipe` 继承 `Tcp`：继承会把 `Bind(Endpoint)` 之类毫无意义的方法带到管道上。

**`Adopt()` 的参数是 `uv_file`，不是 `uv_os_fd_t`。** 这两个在 Windows 上不是一回事：`uv_file` 是 `int`（CRT 描述符），`uv_os_fd_t` 是 `HANDLE`，libuv 的 `uv_pipe_open()` 内部会 `_get_osfhandle()`。强行统一成 `uv_os_fd_t` 会让 Windows 调用方传进一个 HANDLE 然后拿到晦涩的失败。POSIX 上两者都是 `int`，没有这个问题。

**名字差异不隐藏。** Windows 的 `\\.\pipe\x` 前缀是 `CreateNamedPipe` 名字的一部分，POSIX 是文件路径（关闭不自动 unlink），Linux/Android 的 abstract namespace 靠首字节 `\0`。`Pipe::Name()` 只做前缀拼装，其余原样透传；用 `uv_pipe_bind2/connect2` 是为了让 embedded NUL 不被 `strlen` 截断——老接口做不到这件事，所以 `UV_VERSION_HEX < 1.41` 时直接拒绝带 NUL 的名字，而不是悄悄绑到一个空名字上。

**逃生口为什么有两只。** `Handle::Fileno(uv_os_fd_t*)` 返回 HANDLE（Windows）或 int（POSIX）；`Tcp/Udp::NativeSocket(uv_os_sock_t*)` 返回 SOCKET（Windows）或 int（POSIX）。在 Windows 上 `HANDLE` 和 `SOCKET` 不能互换，一个返回 `int` 的"通用 fd"接口会在 `setsockopt` 里静默出错。两只函数、两个类型，调用方必须明确自己要的是哪一个。

`Fileno()` 失败时返回什么也不统一：`uv_timer`/`uv_async` 没有描述符，libuv 在 Windows 上给 `UV_EINVAL`、在 POSIX 上给 `UV_EBADF`。文档里写的是"`>= 0` 才算成功"，测试也是这么断言的——依赖具体错误码迟早会在另一个平台上失败。

**内核缓冲和用户态缓冲是两件事，名字必须能区分。** `SetKernelSendBufferSize/SetKernelRecvBufferSize` 动 `SO_SNDBUF/SO_RCVBUF`（`0` 表示交还系统默认，OS 常把它翻倍），`SetReadBufferSize` / `SetRecvBufferSize` 动 uvpp 自己复用给 `uv_read_start` 的那块内存。名字里带 `Kernel` 就是为了不让调用方以为"把 uvpp 的缓冲调大就能防丢包"——UDP 丢包由内核缓冲决定。

**`uv_getnameinfo` 只能走线程池。** 三平台都没有异步的 `getnameinfo()`，Windows 的 `GetNameInfoW` 是同步的，Apple 的 `CFHost` 只做正向。所以 `Resolver::Reverse()` 和 `uv_getaddrinfo` 的线程池路径一样：占一个池线程直到返回。它和 `Fs`、`uv_queue_work` 抢的是同一批线程，文档里写明了，不假装它是"原生异步"。请求结构体自己带 `shared_ptr<pending>`，所以 Resolver 先死、请求后回调也不会碰到悬垂计数。

## 16. 协程层（v3）：Task、取消、join 与 Go 原语

**这一版改了什么，为什么。** v2 只有 `Task` + `go`/`defer` + 几个 `co_await` 版 I/O：没有取消、没有 join、没有 Go 的同步原语，`co_await` 还得手工把 `loop` 传进每个 awaiter。v3 把这四件事补齐，并且把"帧什么时候被销毁"从"靠注释约定"变成"由引用计数保证"。

### 16.1 帧的所有权：显式引用计数，而不是 `shared_ptr<自己>`

一句话：**帧不能持有指向自己的 `shared_ptr`**。那是一个环，`use_count` 永远不会归零，帧永远不释放——这正是 v2 detached 协程在 loop 关停时泄漏的根因。

v3 的做法是 `TaskPromiseBase` 里一个 `std::atomic<int> refs` 加一个 `bool self_owned`：

| 时机 | 动作 |
| --- | --- |
| promise 构造 | `refs = 1`（这个"1"属于 `Task` 对象） |
| `Spawn()` | `refs += 1`（给 `JoinHandle`），同时 `self_owned = true`，`Task` 把自己的那份交给帧 |
| `final_suspend` | `self_owned` 为真时 `refs -= 1`；减到 0 就 `handle.destroy()` |
| `JoinHandle` 析构 / `WhenAll` 释放 | `refs -= 1`；减到 0 就 `destroy()` |

于是"谁最后放手谁销毁帧"这条规则只有一处实现（`FrameOpsFor<P>::Release`），四条路径全部收口：

| 归宿 | 谁 destroy | 什么时候 |
| --- | --- | --- |
| `co_await task`（父子协程） | 持有它的 `Task` | 子协程 `final_suspend` 之后，对称转移到父 |
| `Spawn()` / `UVPP_GO` | 最后一个放手的人（通常是帧自己） | `final_suspend` 里，所有局部对象析构完之后 |
| 从未启动就析构 | `~Task()` | 立即，body 一行没跑，`defer` 随之登记又随之执行 |
| 停在 awaiter 上被丢弃 | `~Task()` / `~JoinHandle()` / loop 拆除 | 立即，帧内局部对象按逆序销毁，`defer` 在这里跑 |

`JoinHandle` 不是模板：它持有一个类型擦除的 `detail::FrameRef`（`{coroutine_handle, const FrameOps*}`），`FrameOps` 是一张 7 个函数指针的 vtable（`release/done/cancelled/set_waiter/set_on_done/cancel/token`），由 `FrameOpsFor<TaskPromise<T>>` 特化生成。这样 `std::vector<JoinHandle>`（`TaskGroup`、`WhenAll`、`WhenAny` 都要它）里可以放任意 `Task<T>`。

### 16.2 loop 与 token 的注入：`await_transform` + `requires`

v2 的写法是 `co_await Sleep(loop, 50ms)`、`co_await ConnectTo(loop, sock, addr)`——每个 awaiter 都要 loop，因为它们要从 loop 拿定时器/句柄。v3 让 promise 自己填：

```cpp
template <class Awaiter>
void Inject(Awaiter& awaiter) noexcept {
  if constexpr (requires { awaiter.OnLoop(static_cast<Loop*>(nullptr)); }) awaiter.OnLoop(loop);
  if constexpr (requires { awaiter.OnToken(CancelToken{}); }) awaiter.OnToken(MakeToken());
}

template <class Awaiter>
decltype(auto) await_transform(Awaiter&& awaiter) noexcept {
  using Type = std::remove_cvref_t<Awaiter>;
  if constexpr (requires(Type& a) { a.operator co_await(); }) {
    using Inner = std::remove_cvref_t<decltype(awaiter.operator co_await())>;
    Inner inner = awaiter.operator co_await();
    Inject(inner);
    return Inner(std::move(inner));      // 操作数自带 operator co_await：返回 awaiter 本身
  } else {
    Inject(awaiter);
    return std::forward<Awaiter>(awaiter);   // 普通 awaiter：按引用转发，不拷贝、不移动
  }
}
```

两条分支对应两种写法：

- 普通 awaiter（`SleepFor`、`Accept`、`WriteTo`…）返回**引用**，所以不可拷贝不可移动的 awaiter 也能用，且不产生额外对象。
- 自带 `operator co_await()` 的**操作数**（`Channel::Recv()`、`WaitGroup`、`Event`、`Mutex::Lock()`）返回 `Inner` 的 prvalue：注入必须落在 `operator co_await()` 产出的那个 awaiter 上，而不是操作数上。这条路径要求这些 awaiter 可移动——它们全都显式写了 move 构造函数。

`MakeToken()` 在第一次被需要时创建该协程自己的 `CancelState`，所以**每个协程自带一个取消令牌**，`JoinHandle::Cancel()` 不需要调用方传任何东西就能生效。

### 16.3 `await_suspend` 的同步完成门闩，与 `detail::Op`

libuv 允许某些调用**同步**触发回调（`uv_write` 在内核缓冲够大时直接完成）。如果 awaiter 在 `await_suspend` 里就 `resume()` 自己，那是未定义行为；如果它假定一定挂起，就会永远停住。v3 把这个协议收进一个共享小对象 `detail::Op`：

```cpp
struct Op {
  std::coroutine_handle<> handle;
  bool completed = false;
  void Complete() noexcept;   // 已挂起才 resume，且只 resume 一次
  void Abandon() noexcept;    // 帧要死了：把 handle 清掉，之后的回调什么也不做
};
```

awaiter 与 libuv 回调各持一个 `std::shared_ptr<Op>`（派生出的 `IoSlot<T>` 还带结果与错误码）。这解决两个经典问题：

1. **同步完成**：回调先跑、`await_suspend` 后返回时，`completed` 已经是 `true`，于是 `await_suspend` 返回 `false`，不挂起，直接进 `await_resume()`。
2. **晚到的回调**：帧被取消或 loop 关停后，`Abandon()` 把 `handle` 清空；libuv 之后照样回调，但只是把结果写进一个没人等待的 slot，**不会 resume 已释放的帧**。v2 里"协程比请求先死"的窗口就是靠注释规避的，v3 靠这个对象关掉。

`await_suspend` 返回 `bool` 也是这一层错误契约的核心：**返回 false = 不挂起**，错误码由 `await_resume()` 以值的形式交出去。

### 16.4 协作取消：`CancelState` + hook + `UV_ECANCELED`

取消需要三件事：一个"已取消"的旗标、一批"取消时该怎么办"的回调、以及**在正确的线程上**执行它们。

- `detail::CancelState`：`atomic<bool> cancelled` + `vector<shared_ptr<CancelHook>>` + 创建它的 loop。`Cancel()` 若不在 loop 线程，则 `Loop::Post` 过去执行 hook，保证 awaiter 的状态变更都在 loop 线程发生。
- `HookRegistration`：awaiter 在 `await_suspend` 里登记一个 hook（"取消我时调 `slot->Cancel()`"），析构即注销。**RAII 保证**：awaiter 一旦离开作用域，hook 不会残留，也不会有"取消回调打到已销毁的对象"。
- `CancelSource` / `CancelToken`：用户侧的一对，语义与 `context.WithCancel` 相同；`Deadline` 就是"带 `Timer` 的 `CancelSource`"。
- 被取消的 `co_await` 返回 `uvpp::Error(UV_ECANCELED)`，协程体按普通错误路径展开，`defer` 照常执行。**没有异常**，也不需要"取消时抛一个特殊类型"。

**取消是协作式的**：只在"可中断的 `co_await` 点"生效。纯 CPU 循环里没有取消点——这与 Go 的 goroutine 一样（Go 也要求你检查 `ctx.Done()`）。`Channel::Send/Recv`、`WaitGroup::Wait`、`Event::Wait`、`Mutex::Lock` 都接受 `CancelToken`；不传则用协程自己的 token，所以 `JoinHandle::Cancel()` 能唤醒它们。

### 16.5 错误是值：`Result<T>` 与 `UVPP_TRY`（为什么不用 `std::expected`）

`std::expected` 是 C++23 的东西，但 GCC 的 `<expected>` 直到 GCC 12 才有，而 uvpp 的地板是 Ubuntu 22.04 自带的 GCC 11.4。两条路：把地板抬到 GCC 12（等于放弃 22.04），或者自己写一个最小子集。选了后者：`uvpp::Result<T>` 用 `std::optional<T> + int error_` 实现，`Result<void>` 特化，API 形状与 `std::expected` 对齐（`has_value` / `operator bool` / `value` / `error` / `operator*` / `operator->` / `value_or`），将来换回 `std::expected` 只需要改这一个头。

```cpp
uvpp::Result<int> Parse();
uvpp::Task<uvpp::Result<void>> Body() {
  UVPP_TRY(value, co_await Something());     // 失败：co_return Error(value.error())
  UVPP_TRY_VOID(co_await SomethingElse());   // 失败：co_return Error(...)
  co_return uvpp::Result<void>{};
}
```

两个宏展开成 `co_return ::uvpp::Error(...)`，所以**只能用在返回 `Task<Result<...>>` 的协程里**；在 `Task<void>` 里用会编译失败（比运行期"错误被吞掉"好）。`co_return Error(rc);` 依赖 `Error(int) -> detail::ErrorTag` 的隐式转换，与 `Result<T>` 的构造函数配合，写起来和 `std::expected` 的 `unexpected` 一样短。

### 16.6 Go 原语：`Channel` / `WaitGroup` / `Event` / `Mutex` / `Semaphore` / `AsyncOnce` / `Ticker` / `ErrGroup`

它们的共同难点是**挂起状态放在哪**。不能放在 awaiter 里：

- awaiter 会被移动（`await_transform` 的返回、`co_await` 的临时量），成员的地址不稳定；
- 挂起之后，owner（channel 里的等待队列）持有它，而 awaiter 本身可能已经被销毁（被取消、帧被丢弃）。

所以每个挂起请求是**堆上的一个节点**（`detail::ParkNode` / `SendNode` / `RecvNode`，用 `std::shared_ptr` 在 awaiter 与 owner 之间共享），里面放 `CoroWaiter{handle, loop, parked}`。取消 hook 只捕获 `owner 指针 + shared_ptr<node>`，**绝不捕获 `this`**（awaiter 的地址会变）。

唤醒一律走 `Loop::Post`（`detail::CoroWaiter::Unpark()`）：

```cpp
void Unpark() noexcept {
  if (!parked()) return;
  auto h = std::exchange(handle, {});
  if (loop != nullptr && loop->Post([h]() { h.resume(); })) return;
  h.resume();     // 没有 loop，或 loop 已关停：那就就地恢复
}
```

`Post` 而不是直接 `resume`，是为了让 send/recv 的乒乓不递归：A 唤醒 B 的瞬间，B 只被放进队列，等当前 tick 结束再跑，栈深度保持平坦。否则 N 个协程互相唤醒能把栈打穿。

| 原语 | 语义要点 |
| --- | --- |
| `Channel<T> Channel(cap)` | `cap == 0` 无缓冲（发送方挂起到有人接）；`cap > 0` 先缓冲再挂起。`Close()` 后：缓冲里的值还能读完，然后 `Recv` 返回 `UV_EOF`；`Send` 返回 `UV_EPIPE`。`TrySend/TryRecv` 不挂起。`ParkedSenders/ParkedReceivers` 是诊断用 |
| `WaitGroup` | `Add(n)` / `Done()` / `Count()` / `Wait(token)`；`Count() == 0` 时 `co_await` 立即返回（`await_suspend` 返回 false）；`co_await wg` 是 `wg.Wait()` 的糖 |
| `Event` | `Set()` 一次性广播 = Go 的 `close(done)`：幂等，唤醒"当前"和"之后"的所有等待者；`Reset()` 只允许在没有等待者时用（否则语义变成"广播撤回"，没有意义） |
| `Mutex` | FIFO 公平；`Unlock()` 直接把所有权交给队首等待者（不做"释放→再抢"的窗口）；`TryLock()` 不阻塞 |

`Semaphore` / `AsyncOnce` / `Ticker` 是同一套 `ParkNode` 机制的复用，各自的取舍值得单独记：

| 原语 | 决策 | 理由 |
| --- | --- | --- |
| `Semaphore` | 许可不绑定持有者；`Release(n)` 直接把 n 个许可交给队首 n 个等待者 | 限流总是"谁来释放都行"（`defer Release()` 在成员协程里），绑持有者会逼出一个 owner 表 |
| `Semaphore` | `Acquire` 先试计数、再试 token、最后挂起 | 与 `Mutex::Lock` 同一顺序：能立刻拿到许可时不该因为"token 已取消"而失败——取消只表示"别等" |
| `AsyncOnce` | 用 `Mutex` 当队列：持有锁的那次调用就是"执行者" | 复用已验证的公平挂起；`UVPP_DEFER(Unlock)` 保证帧被销毁时也能解锁，否则一次被取消的初始化会把 Once 永久卡死 |
| `AsyncOnce` | 真实失败记为终态，`UV_ECANCELED` 不记 | Go 的 `sync.Once` 不重试；但"启动过程中被关停"不是初始化的结论，允许下一次重试更符合关停语义 |
| `AsyncOnce` | `State` 由 `shared_ptr` 共享给执行中的帧 | 初始化还在飞时 `AsyncOnce` 对象可以先销毁，帧不会踩空 |
| `Ticker` | 底层是容量 1 的 `Channel<uint64_t>` + `RunEvery` | 与 Go 完全同构：读得慢时 tick 被丢弃而不是堆积；`dropped()` 把"丢了多少"变成可观测 |
| `Ticker` | 定时器回调持 `weak_ptr<State>` | `State` 持 `Timer`，回调再强持 `State` 就是环 |
| `Ticker` | `Stop()` = 停表 + `Close()` | 缓冲先读完再 `UV_EOF`，和 `Channel` 的关闭语义一致，等待者不会永久挂起 |

`ErrGroup` 不能包 `TaskGroup`：`JoinHandle` 是类型擦除的，组拿不到成员的 `Result`。所以每个成员外面套一层**包装协程**：

```cpp
template <class Fn>                       // 还是协程，但只关心成功/失败
Task<void> RunInGroup(Fn fn, std::shared_ptr<ErrGroupState> state) {
  auto task = fn(state->source->Token());   // 或 fn()
  auto result = co_await task;
  if (!result) state->Fail(result.error());
}
```

三个语义细节：

- **首个失败胜出**：`error` 是 `std::atomic<int>`，`compare_exchange` 只有第一次成功，之后的失败既不覆盖也不重复取消。
- **自己发的取消不算失败**：`Fail()` 看到 `UV_ECANCELED` 且 `source->cancelled()` 就丢弃——兄弟失败连带的取消、外部 `Cancel()` 的取消，都不该变成组的错误（否则 `co_await group` 恒定失败）。
- **组只等成员收尾**：`await_suspend` 用 `SetOnDone` 计数，最后一个成员唤醒等待者；唤醒走 `Post`（见下），组不内联销毁成员帧。

`CancelSource::Derived` 是取消树的唯一一处环形风险：父持有 hook，hook 必须能触达子。用 `weak_ptr<CancelState>` 捕获 + `~CancelState()` 主动 `parent->Remove(hook)`，父→子单向可达，子不会拖着父不放。`Derived` 不传 loop 时取父的 loop：`CancelState::Cancel()` 在没有 loop 时**不跑 hook**（它没法跨线程调度），空 loop 的子会变成一个永远不关闭的取消源。

**信号也是 Go 原语。** Go 的写法是 `signal.Notify(ch, os.Interrupt)` 然后 `<-ch`，也就是"把信号变成一个可以等待的值"。uvpp 的对应物是 `co_await NextSignal(sig)`：

| 决策 | 理由 |
| --- | --- |
| 投递给**最老的**等待者（FIFO），没人等时才回落到回调 | 一个 `Signal` 同时只能有一个"下一次投递"；FIFO 让多个等待者的行为可预测，而保留回调意味着新旧写法能共存 |
| 等待者是堆上的 `detail::SignalSlot`（`Op` 派生） | 与 `AcceptSlot` 同一套理由：帧可能先死，晚到的投递只能落进没人等的 slot |
| 句柄关闭时把等待者全部以 `UV_EOF` 失败 | 否则 `co_await NextSignal(sig)` 在 `sig->Close()` 之后永久挂起——和 accept 的 `OnClosed()` 是同一个缺陷 |
| 已完成（被取消）的 slot 在投递路径上顺手剔除 | awaiter 可能已经析构，清理必须发生在 owner 这一侧 |
| 投递经 `Loop::Post` | 与 accept 相同：不在 libuv 回调里 inline resume |

`UVPP_TEST(coro, signal_wait_cancels_with_a_deadline)` 覆盖"先超时、再被关闭"，`signal_wait_fails_fast_on_a_closed_handle` 覆盖"句柄已关时立即失败"。

**为什么没有 `select`。** C++ 里 select 的每个分支是不同类型（`Channel<int>` 与 `Channel<string>`），要统一就得类型擦除 + 每分支注册/反注册 + 抢占仲裁（两个分支同时就绪时选谁、取消时怎么回收未选中的节点）。这三件事加起来的出错面，比它解决的问题大。等价写法：

```cpp
uvpp::Deadline deadline(loop, 1s);
auto value = co_await ch.Recv(deadline.Token());   // 超时 -> UV_ECANCELED
auto first = co_await uvpp::WhenAny({h1, h2});     // "任意一个先完成"
```

### 16.7 宏而不是 `go` / `defer` 关键字

用户最初要的是 `go XXX`、`defer XXX`。三个候选都验证过：

| 方案 | 结论 |
| --- | --- |
| 小写函数式宏 `#define go(...)` | **否决**。`go` 是极普通的变量名/成员名，一旦在公共头里定义成宏，包含它的每个 TU 里所有叫 `go` 的标识符都会被改写，报错点离原因很远 |
| 函数形式 `uvpp::Defer([&]{ ... })` | **可行但啰嗦**：每个清理点都要多一层 lambda、一层括号 |
| 大写前缀宏 `UVPP_GO(loop, expr)` / `UVPP_DEFER(stmt)` | **采用**。前缀零冲突；`__VA_ARGS__` 让语句里的逗号不用加括号；`__COUNTER__` 生成唯一变量名，同一行两个 `defer` 不撞名；`[[maybe_unused]]` 压掉 MSVC C4189 |

`UVPP_DEFER` 展开成一个局部 `DeferScope` 对象，`[&]` 捕获当前作用域。协程里这个作用域就是帧，所以"帧被销毁"和"作用域退出"是同一件事——这正是 Go `defer` 的语义，也是唯一能覆盖"协程被取消/被丢弃"的写法。

**`defer` 不允许 `co_await`**：它是普通 lambda。执行时机之一是"帧正在销毁"，此时挂起没有任何人能恢复它，允许 `co_await` 只会制造必然死锁的形状。

### 16.8 accept：队列模式 + `AcceptAwaiter`（v2 的"不做"被推翻了）

v2 说"accept 是事件流，不包成 `co_await`"，理由是：硬包只有两个结果——返回后剩余连接被丢弃，或者自己再实现一个 accept 队列。v3 选了后者，并且把它做对：

- `Tcp::Listen(backlog)`（不带回调）进入**队列模式**：libuv 的 connection 回调把连接推进 `TcpCore::accepted` 队列，同时唤醒一个挂起的 `Accept()`。
- `co_await Accept(server)` 取一个连接；队列为空则挂起，`detail::AcceptSlot`（派生自 `Op`）记录是哪个协程在等。
- `TryAccept()` 不挂起（队列空返回 `UV_EAGAIN`），`DropAccept()` 丢弃一个排队的连接，`PendingAccepts()` 是队列长度。
- **交付统一经 `Loop::Post`，绝不在 `Accept()` 里 inline resume**：那等于在 `await_suspend` 里恢复自己（未定义行为）。
- `Tcp::OnClosed()`（新增的 `HandleCore` 虚函数，在 `FinishClose()` 里、detach owner 之前调用）会把排队中的连接全部 `Close()`、把挂起的 `Accept()` 全部以 `UV_EOF` 失败掉。**服务端关掉之后，accept 协程不会永久挂起**。

带回调的 `Listen(backlog, cb)` 仍然保留，两种风格共存；但"一个连接一个协程 + accept 循环"才是协程层的主推写法。

### 16.9 Sleep / SchedYield 的实现细节

`SleepFor(ms)` 用一次性定时器，回调里先**复制**一份 `shared_ptr<Timer>` 再 `resume()`：

```cpp
timer_ = loop_->RunAfter(delay_, [this]() {
  auto keep_alive = timer_;   // resume 之后帧可能立刻销毁，Timer 不能在自己的回调里释放
  handle_.resume();
});
```

少了这一行，`co_await SleepFor(1ms)` 后面紧跟 `co_return` 时，帧析构会放掉 `timer_` 的最后一个引用，`Timer` 就在自己的回调栈上被析构。同时 `SleepFor` 也接受 `CancelToken`：取消时定时器关掉、协程以 `UV_ECANCELED` 继续，`defer` 照跑。

`SchedYield()` 就是 `loop->Post([h]{ h.resume(); })`，等价 `runtime.Gosched()`；`Post` 失败（loop 正在关停）就直接继续，不把协程永久挂起。

**名字是 `SchedYield` 不是 `Yield`**：`winnt.h` 里有一个函数式宏 `Yield()`，`Yield(loop)` 在包含 Windows 头的 TU 里会被改写成宏调用。库的公共名字不能和平台头文件抢。

### 16.10 关停：`DestroyCoroutines()` 与 `defer`

`Loop` 里维护一个"挂起中的协程帧"集合（析构函数进来时仍在跑的都算），`Loop::LiveCoroutines()` 是它的规模。`~Loop` 的顺序是：

1. 停掉 loop 绑定的非句柄对象（DNS resolver 及其泵线程）；
2. **`DestroyCoroutines()`**：销毁仍挂起的帧——不是 `resume()`。此时句柄正要关闭，跑用户代码比丢弃更危险；`destroy()` 只跑析构函数，也就是 `defer`。**顺序由 owner 计数决定**（下面单独说）；
3. 丢弃队列里残余的任务（它们捕获的栈变量可能已经失效）；
4. 关闭 uvpp 拥有的所有句柄（**注册表**，不是 `uv_walk`：loop 被第三方共享时，别人的 `uv_handle_t::data` 是任意值，强转成 uvpp 内部结构会崩）；
5. 有界预算内 drain close 回调，最后 `uv_loop_close()`。

第 2 步放在第 4 步之前，是为了让 `defer` 里的 `Close()` / `Post()` 仍然有效——否则"协程被销毁"和"loop 已经不能用了"同时发生，`defer` 只能做纯内存操作。

**为什么不能按注册顺序随手 `destroy()`。** 协程帧之间是有所有权关系的：父帧里的 `Task<T>` 局部变量持有子帧的一个引用（`promise.refs`），父帧析构时会对子帧做 `refs--`，减到 0 才 `destroy()`。于是两种顺序都错：

- 先销毁子帧：父帧析构时对**已释放**的 `refs` 做减法（实测就是 `heap-use-after-free ... FrameOpsFor::Release`）；
- 先销毁父帧：子帧的引用被减到 1（只剩帧自己那一个），没人再销毁它，泄漏。

所以注册表除了地址，还存一个 `unsigned (*)(void*)` 的计数 thunk（`Loop::RegisterCoroutine(frame, refcount)`，thunk 由 promise 在 `get_return_object` / `Spawn` 里给出）。拆除时按"`refs == 1`（只有帧自己）才销毁"反复扫描，直到不动点：销毁父帧会把子帧的引用减到 1，下一轮子帧就满足条件。剩下的（被外部 `JoinHandle` 持有着）兜底销毁——句柄比 loop 活得久本来就不被支持。这套逻辑与注册表的遍历顺序无关，也和"父帧先注册、子帧后注册"这个实现细节解耦。

### 16.11 与句柄生命周期的配合

协程的参数是**按值**存进帧的。把 `std::shared_ptr<Tcp>` 传进 `Session()`，句柄寿命就自动延长到"协程结束或帧被销毁"，不需要外部 session 容器；再配一行 `UVPP_DEFER(connection->Close())`，关闭时机就落在协程退出点上——**句柄的寿命和逻辑的作用域重合了**。

反过来，协程里持有裸 `Tcp*` 时，调用方必须保证它活到协程结束。所有 awaiter 都接受裸指针（不强制所有权），示例与测试统一用 `shared_ptr` + `Spawn`。

### 16.12 一个 GCC 11 的坑：临时 awaiter 会被释放两次

v3 落地时 `coro.file_helpers_round_trip` 在 ASan 下报 `attempting free on address which was not malloc()-ed`，栈顶是 `~std::string` ← `~<lambda>` ← `~FsStatusAwaiter` ← `Corn` 的帧析构。逐个变量做减法之后定位到两个独立问题：

1. `WriteFile` 少了 `fs::kWriteOnly`：libuv 用只读描述符 open + truncate，写入必然是 `UV_EINVAL`。
2. **GCC 11 在 `co_await` 表达式里会多释放一次临时 awaiter 的成员**：`co_await FsStatusAwaiter([...] { ... })` 这种"临时 awaiter + 闭包捕获 `shared_ptr`/`std::string`"的写法，`use_count` 会在语句结束时少 1，帧销毁时再释放一次就是 UAF。同一段代码把 awaiter 绑到具名局部变量，计数就正确。

结论不是"别用协程"，而是**库不应该把用户状态塞进闭包再塞进 awaiter**：v3 删掉了 `FsStatusAwaiter` 的 `std::function<int(std::function<void(int)>)>` 参数，改成类型化的 `Op` 枚举 + 参数成员（`Mkdir`/`Unlink`/`Rmdir`/`Rename`/`CopyFile`/`Access`），库内自己的协程也统一把 awaiter 绑到具名局部变量（`FsOpenAwaiter open_awaiter(...); auto opened = co_await open_awaiter;`）。整库在 ASan + UBSan + LeakSan 下 102 个用例全绿，这个坑就是这么关掉的。

顺带一个反面证据：`std::function` 类型的 awaiter 参数除了这个坑，还带来一次堆分配和一次类型擦除——它本来就没有存在的理由。

## 17. Loop 的两种退出语义：`Run()` 与 `RunUntilIdle()`

libuv 的 `uv_run(UV_RUN_DEFAULT)` 在"没有 active handle / active request"时返回。uvpp 的 loop 有一个**常驻的 async wakeup**（跨线程 `Post` 靠它），它一直是 active 的，于是 `Run()` 永远不返回，只有 `Stop()` 能让它退出——这正是 worker 线程想要的语义（`LoopThread` 就是这么用的），但**不是**"跑完我的程序就回来"想要的。

所以有两个入口，语义写死在名字里：

| 方法 | 退出条件 | 适用 |
| --- | --- | --- |
| `Run()` | `Stop()` / `uv_stop()` | 常驻 worker loop（`LoopThread` 内部就是它） |
| `RunUntilIdle()` | 没有排队任务、没有 armed 句柄、没有挂起协程（或 `Stop()`） | `main()` 里的"跑完就退出" |

一句话区分：**`Run()` 是守护进程，`RunUntilIdle()` 是一次性程序**。后者有个必须知道的推论——一个"永不结束"的 watcher（还开着的 `Signal`、`RunEvery` 的重复定时器、`uv_idle`）本身就是 armed 句柄，`RunUntilIdle()` 会一直跑下去；关停路径要显式 `Close()`/`Stop()` 它们。`examples/coro_signal.cc` 把这一行写在 `UVPP_DEFER` 里。

`RunUntilIdle()` 的实现要点：

1. 进入时 `uv_unref(wakeup)`——wakeup 不再把 loop 撑活，`uv_run` 才能在空闲时返回；退出时 `uv_ref` 还原。ref/unref 只能在 loop 线程做，而这里就是 loop 线程。
2. 每轮先自己 `Drain()` 一次队列：进入前 `Post` 过任务时，wakeup 还没被 poll 到，不 drain 就会空转。
3. `uv_run` 返回后复查：还有排队任务就继续（并发 `Post` 抢在退出前落地的窗口）；还有 active handle 就继续。
4. 若"没有 armed 句柄但还有挂起协程"（一个 `Channel` / `WaitGroup` / `Event` 上的等待），则 `uv_ref(wakeup)` 后 `uv_run` **阻塞**——只有别的线程能唤醒它们，空转没有意义。

## 17.5 传输抽象：`Stream` / `Listener`

`Tcp` 与 `Pipe` 在 libuv 里是同一个 `uv_stream_t`，C++ 层却是两个类。这不是疏忽——创建、bind/listen、connect 的签名确实不同（`uv_tcp_bind` vs `uv_pipe_bind`，`Endpoint` vs 字符串名）。但**读写/shutdown 这一半是完全同构的**，而所有上层协议只需要这一半。所以：

| 决策 | 理由 |
| --- | --- |
| 抽象不是模板，是**虚函数**（`virtual Task<Result<std::string>> Read(...)`） | 协议代码要能以 `Stream&` 为非模板参数传下去（`Task<Result<void>> Serve(Stream&)`），并且能塞进 `shared_ptr<Stream>` 的容器。模板化会把"统一"变成"每个协议再实例化一遍"，编译期和二进制都膨胀 |
| 虚函数返回**协程**（`Task`），而不是回调或 `awaitable` 接口 | 协程对象可以直接 `co_await`，虚分派发生在调用点，不需要虚 `await_suspend`（C++ 做不到，`coroutine_handle` 类型擦除后拿不回 promise） |
| `Read()` 一次一块，`UV_EOF` 是错误码 | 一次读到 EOF 会让缓冲无上界，背压失去落点；错误码而不是 `optional` 是为了与库内其它 I/O 一致（Go 的 `io.EOF` 同理） |
| `Write()` 吃整块 | 部分写在 `uv_write` 层是常态，把这个循环留给每个调用方是重复缺陷来源 |
| `ReadExactly` / `ReadUntil` 放基类，用 `pending_` 保存多读的字节 | 分帧是"所有协议都要"的能力，但它的正确性只在"残留字节不丢"这一点上。放在基类意味着一次实现、两条传输共享，`MemoryStream` 也能测。`limit` 是硬约束：对端不发分隔符时必须能失败（`UV_EMSGSIZE`），否则就是内存放大攻击面 |
| `WaitClosed()` 让出 loop 轮询 `IsOpen()`，而不是 `CloseAndWait()` | `CloseAndWait()` 在 loop 线程上会冻住整条 loop（它自己就是靠跑 loop 来等回调的）。协程里唯一正确的写法是让出。次数上限是安全阀：没有 loop 驱动的句柄永远不会关，无限空转比超时更糟 |
| `PipeListener` 用 `Channel` 当 accept 队列 | `Pipe` 只有回调式 `Listen`。通道容量 = backlog，满了直接把新连接关掉（和 `Tcp` 的队列模式同一语义：拒绝而不是堆积）；`Close()` 关通道，挂起的 `Accept()` 自动以 `UV_EOF` 结束——不需要再造一套 slot 机制 |
| v3.1 时不做 `Buffer` / `std::pmr` / 背压水位 | 当时是"先有正确的接口，再换实现"；v3.2 已按这个顺序落地（见 §17.6），`Write()` 的签名确实没变：新的 `WriteV`/`WriteShared` 是**增量**，`Write` 退化成它的单段封装。`std::pmr` arena 仍待做 |

这套抽象的验收标准很具体：`tests/test_stream.cc` 里同一份 `ServeLines` 跑在 `MemoryStream`、TCP、Unix domain socket 上，一行不改。

## 17.6 写路径：`ByteBuffer`、`WriteV`、水位与 `Drain`

`Write()` 在 v3.2 时只承诺"这段字节都交给内核了"，它有三个不够用的地方：一个协议帧常常是"头 + 体"两段（两次 `uv_write` 就是两次系统调用、两次 request）；大 body 反复 `Write` 会反复拷贝；多个协程写同一个流时，队列没有任何上界。

### 17.6.1 为什么是"合并成一块"而不是把 N 个 `uv_buf_t` 一起交给 `uv_write`

libuv 的 `uv_write(handle, bufs, nbufs, cb)` 支持 iovec，但它的契约是**每个 buf 的内存必须活到完成回调**。N 段就是 N 份所有权要跟着请求走：取消时逐个收回、关停时逐个失效、`WriteShared` 时还要能验证"这段 view 落在那个 buffer 里"。合并成一块之后，请求只持有一个 `shared_ptr<const ByteBuffer>`，取消/关停路径只有一个所有权要管，代价是一次 `memcpy`。

对 4 KiB~64 KiB 的协议帧，一次 `memcpy` 远便宜于 N 份生命周期的管理成本和 N 次 `uv_write`。这也解释了为什么 `WriteV` 的名字是 "vectored" 而实现是 "coalesce"：**语义上**是向量写，**实现上**故意收成一个请求。

### 17.6.2 owner 用 `shared_ptr` 而不是"调用方保证活着"

`WriteShared(buffer, slice)` 的请求持有 `shared_ptr<const ByteBuffer>`。这条选择换来两个性质：

- 取消/超时/关停时，libuv 可能还在写那块内存——只要请求还在，内存就还在，不需要"等待所有在飞写的完成"这种收尾协议；
- `slice` 必须是 `owner` 的一段（否则 `UV_EINVAL`）：零拷贝不等于无检查，指针加长度越界是这类 API 的头号事故。

代价是每字节一个 `shared_ptr` 的原子操作（`Acquire`/`Release` 各一次），相对一次 `uv_write` 的系统调用可以忽略。

### 17.6.3 水位为什么默认 1 MiB、恢复阈值为什么是 1/4

`SetWriteHighWatermark(n)` 之后，`Write` 在**提交前**检查 `WriteQueueSize() > n`，是则先 `Drain(n/4)` 再提交。两个数字分别对应两件事：

- **1 MiB 上界**：一个 TCP 连接的写队列在正常 BDP 下最多几百 KiB；到 1 MiB 说明对端明显跟不上或者根本不读。这个量级既能吸收突发，又不至于让一个慢客户端吃掉几十 MB。
- **1/4 恢复阈值**：如果"降到 n 就立刻继续写"，会退化成"每次写都刚好越过水位再停下"，也就是每个 write 都触发一次 drain 等待；降到 n/4 让一次等待换来大约 3/4 水位的连续写窗口。

**它拦的是并发写**。单协程顺序 `co_await Write` 时队列本来就是空的（`Write` 返回即已交给内核），水位不会触发——这一点在 `tests/test_stream.cc` 的 `high_watermark_bounds_the_write_queue_against_a_slow_peer` 里是用一个"写满整个 backlog 的协程 + 慢读者"来验证的，而 `examples/stream_backpressure.cc` 用 4 个并发生产者把峰值压在水位以下（实测 192 KiB / 256 KiB 水位）。

### 17.6.4 `Drain` 为什么是事件驱动，而不是轮询

`Drain(low)` 的朴素实现是 `while (WriteQueueSize() > low) co_await SchedYield();`——能工作，但每个等待者每 tick 都要问一次，N 个等待者就是 N 次轮询，且和"谁真的写完了"没有因果关系。

v3.2 的实现在 `HandleCore` 的流状态里挂一个 waiter 链表：`Drain` 把 `Op` 槽位挂上去（若队列已经 ≤ `low` 立即返回 0），写完成回调在**跑完自己的回调之后**检查队列并唤醒所有满足条件的等待者。两个顺序细节都有原因：

- **回调先跑，再判队列**：被唤醒的应用协程可能在恢复后立刻再写一笔（典型：生产者循环），这一笔必须在"队列是否降到水位"的判断之前进入队列，否则判断的是过时状态。
- **收集时持锁、恢复在锁外**：恢复协程会跑任意代码（包括再次 `Drain`，而 `Drain` 要拿同一把锁）。

### 17.6.5 "队列归零"不等于"写成功"：关停时的 `UV_ECANCELED`

`uv_close` 会丢弃队列里还没发出去的写请求，于是 `uv_stream_get_write_queue_size()` 也会归零。如果 `Drain` 只看队列大小，它会在流被关掉的瞬间"成功返回"，让应用以为对端收到了数据。

所以判定顺序是：槽位被取消 → `UV_ECANCELED`；槽位带错误 → 该错误；**`IsClosing() || !IsOpen()` → `UV_ECANCELED`**；否则成功。`IsClosing()`（`close_requested` 标志，`uv_close` 一调用就置位）是关键——`IsOpen()` 要到 close 回调跑完才翻，那时队列已经归零、waiters 已经被唤醒过了。

同时 `OnWrite` 在发现 handle 正在 closing 时走 `StreamFailDrainWaiters()` 而不是 `NotifyDrainWaiters()`：一条"正在被丢弃"的写不该把等待者唤醒成一个成功。

### 17.6.6 池：为什么 5 档、为什么默认每档 32 个、为什么 deleter 持 `weak_ptr`

- **5 档（1/4/16/64/256 KiB）**：协议帧、TLS 记录、HTTP chunk 的常见尺寸都落在这几档；超过 256 KiB 的 buffer 直接按精确容量分配、不进池——大块进池会把池变成内存黑洞。
- **每档上限 32**：池是"减少抖动"，不是"缓存一切"。32 × 256 KiB = 8 MiB 上界，足够吸收突发，`Trim()` 可以手动收。
- **deleter capture `weak_ptr<pool>`**：`Acquire` 返回的 `shared_ptr` 可能比池活得久（测试 `buffer.buffers_outlive_their_pool` 锁的正是这件事）。池先死则直接 `delete`，不触碰已销毁的池。

### 17.6.7 破坏性变更：`Stream::Write` 从纯虚变成非虚

v3.2 之前，子类实现 `Write`；现在 `Write` 是基类的非虚函数（单段 → `WriteV`），子类必须实现 `WriteV`（和可选的 `WriteShared`）。这让"所有写路径都走同一段合并/水位/池化逻辑"成为结构上的保证，而不是每个实现的自觉。对使用者唯一的可见变化是：自己写的 `Stream` 子类要改名实现 `WriteV`。

## 17.7 一个和 uvpp 无关的编译器坑（GCC 11）

`co_await f(cond ? A() : B())` 中，如果 `A()/B()` 产出**类类型临时量**，GCC 11.4 会在判断 `cond` 之前就求值第一个分支：

```cpp
std::shared_ptr<Src> p;                       // empty
Tok t = co_await sub(0, p ? p->Token() : Tok());   // GCC 11: calls p->Token() on nullptr
```

- `-O0` 与 `-O2` 都复现，与 `-fno-exceptions` 无关，20 行不依赖任何库即可复现；
- 同样的表达式在**非协程**函数里行为正确，所以不是 `?:` 的语义问题，而是协程体里条件临时量的 lowering 问题；
- 规避方式：先落到一个具名局部再传进去（`uvpp::CancelToken tok = cond ? a->Token() : CancelToken();`）。

uvpp 自己的测试与示例都按这个写法来（`tests/test_stream.cc` 的 `DrainAfterQueuing` 里有注释说明），因为**API 不应该让使用者踩到编译器坑却无从查起**。

## 17.8 服务外壳：会话登记与优雅关停

`GracefulStop` 的形状直接抄 `http.Server.Shutdown`：不再接新连接 → 让现有连接自己结束 → 到点强制收尾 → 报告发生了什么。三句话对应三个必须分开的动作：

```cpp
uvpp::SessionSet sessions;
uvpp::Spawn(loop, uvpp::Serve(listener, sessions, handler));   // 接、登记、派发

auto report = co_await uvpp::GracefulStop(listener, sessions, 2s, token);
// report.sessions 停止前的连接数；report.forced 被强关的数量；report.graceful() == forced == 0
```

### 17.8.1 为什么关停要"先 `Shutdown` 再等，而不是直接 `Close`"

`Close()` 立刻拆掉 fd，在途的读会被打断、对端看到的是 `ECONNRESET` 而不是干净的 EOF。`Shutdown()` 是半关闭：flush 完队列、发 FIN，对端读到一个**正常的 EOF**——这正是每个写好的 handler 已经在处理的"对端结束"信号。于是"让 handler 自然退出"不需要任何新机制：它本来就会在 `Read()` 返回 `UV_EOF` 时收尾。

也正因为如此，`ShutdownAll()` 用 `Spawn(loop, session->Shutdown())` **广播**而不是 `for (… ) co_await Shutdown()` 串行等待：串行会让关停时间等于 N 个连接的 RTT 之和。

### 17.8.2 会话集合统计的是 handler，不是 socket

`SessionSet` 里的条目在 `Session::Run` 的末尾才移除（先 `Remove` 再 `Close`），所以"集合为空"的含义是**所有 handler 都返回了**，而不是"所有 fd 都关掉了"。这两件事在强制关停时正好分离：`CloseAll()` 之后 socket 已经全部关闭，但一个只 `co_await SleepFor` 的 handler 仍然占着自己的槽位。

这一点是刻意的：

- C++ 没有安全的手段去杀掉一个挂起的协程帧（不存在 `StopIteration`，硬销毁会让栈上的对象不析构）。假装"强制关停 = 全清"会让 `WaitEmpty()` 变成一句谎话，也会让仍在运行的 handler 对已销毁的状态继续操作。
- 真实的收尾保证由**进程**提供：`~Loop` 会按树序销毁仍未完成的帧（§16.10），强关之后仍然挂着的 handler 在 loop 退出时被拆除。
- 这就是 `GracefulStop` 报告 `forced` 的原因：它告诉调用方"这些连接不是优雅结束的，它们的 handler 可能还在跑"，而不是静默地把它们从账上划掉。

### 17.8.3 `WaitEmpty` 的等待者用成员函数里的局部类

`WaitEmpty` 需要 park 当前协程并支持取消，这要碰 `waiters_`——一个不该出现在公开接口里的成员。用成员函数内的局部类实现 `awaiter` 是这里最省的写法：局部类与成员函数有相同的访问权限（C++11 起），既不需要 `friend`，也不需要把等待者暴露成 `public` 类型。

取消钩子走 `detail::HookRegistration(token.state(), fn)`：token 触发时从 `waiters_` 摘掉自己并 `Finish(UV_ECANCELED)`，唤醒后 `await_resume` 只读槽位里的结果——**不在钩子里直接恢复协程**（钩子可能在任意栈帧上执行）。

### 17.8.4 强制阶段为什么要 `WaitAllClosed`

`CloseAll()` 只是投递 `uv_close` 请求；fd 真正回收在 close 回调里。事件循环的下一轮才跑回调，所以在返回前 `co_await SessionSet::WaitAllClosed(snapshot)`：它逐个 `WaitClosed()`（让出 loop 等 close 回调），避免"函数返回了，fd 还在，端口还没释放"。

这一步用的是**快照**而不是 `sessions_`：强制阶段的 handler 可能还在 `Remove` 自己，边遍历边改容器是自找的。

### 17.8.5 `Serve` 的失败策略

- `Accept` 任何失败都结束循环。`UV_EOF` 是"监听器被关了"（正常关停），其余是错误——两种情况重试都没有意义，继续循环只会空转。
- `sessions.Add` 返回 false 表示已经开始停止：这条连接直接 `Close`，不派发。已经连接的会话不受影响。
- handler 为空时仍然 `Remove` + `Close`：登记与释放是外壳的责任，不是 handler 的责任。

## 17.9 拨号：缓存 + Happy Eyeballs

`Dial` 是"解析 + 连接"两个阶段的组合，而这两个阶段各自都藏着一个常见错误。

### 17.9.1 为什么串行试地址是错的

朴素实现是：解析，拿地址列表，按顺序 `co_await ConnectTo(...)`，失败换下一个。

在"IPv6 地址存在但路由不通"的网络里（企业网、云上双栈机器的常见状态），对 `::1`/`2001:` 的 `connect()` 不是立刻失败，而是**挂到超时为止**——于是第二个候选地址要等满整个 connect 预算才开始试。用户看到的是"打开网页要 10 秒"。

RFC 8305（Happy Eyeballs v2）的答案不是"并行全发"，也不是"串行重试"，而是**错开发起 + 先到先得**：

```
attempt i 出发时间 = 竞速开始 + i * Connection Attempt Delay   (默认 250 ms)
第一个成功者 → 取消其余
```

- 全并行的问题：双栈机器上每个 dial 都会向两个地址族各建一条连接，一半立即被丢弃，服务器侧日志全是"连上就断"。
- 串行的问题：如上，一个坏地址吃掉全部预算。
- 错开 250 ms 是一个经验上界：足够让"第一个地址能用"的常见情况只发生一次连接，又足够短，不至于让用户感到等待。

uvpp 的实现里，第 i 个 attempt 先 `co_await SleepFor(i * delay, race_token)`，睡醒后检查 `race->winner`——与 Go `dialParallel` 同构，不需要 select。

### 17.9.2 一个 attempt 为什么需要两份取消

attempt 有两种"该放弃"的理由：

1. 别人已经赢了（或调用方取消了）——必须**立刻**放手，否则落败的连接会活到自己的超时；
2. 自己的 `connect_timeout` 到了——connect 黑洞不会自己报错。

如果给这两件事各配一个定时器和一个协程，每个 attempt 就多两个对象、多一条取消路径。uvpp 用 `Deadline(loop, connect_timeout, race_token)` 把"超时"和"父取消"合成一个 token：deadline 是一个挂在竞速 token 上的子 source，父取消时子跟着取消，定时到了子自己取消。于是 attempt 里只有一句话：

```cpp
Deadline deadline(loop, options.connect_timeout, race_token);
TcpConnectAwaiter awaiter = ConnectTo(socket.get(), endpoint, deadline.Token());
auto connected = co_await awaiter;
```

这也是把 `Deadline` 加上"父 token"参数、给 `ConnectTo` 加上"显式 token"重载的原因——不是为 dialer 特设，而是这两个能力本来就该有（Go 里就是 `context.WithTimeout(parent)`）。

### 17.9.3 落败者自己关 socket

竞速里最容易漏的是资源：赢家的 `stream` 返回给调用方，落败的 attempt 手里的 socket 必须当场关掉，不能"等协程自然结束"。所以 attempt 的每条退出路径都显式 `stream->Close()`（连接失败、`race->winner` 已存在、取消）。`AttemptScope` 只负责计数与唤醒，不负责 fd——把两件事混在一起，正是泄漏的来源。

### 17.9.4 协调者用 ParkNode，不用轮询

`ConnectAny` 是协程，它等待的是"有事发生"：赢家出现，或最后一个 attempt 放弃。这个"或"用轮询实现（每 20ms 醒一次看标志位）会给每个 dial 加上最多 20ms 的额外延迟，且与"到底有没有事"无关。

uvpp 直接复用协程层已有的 `detail::ParkNode`：协调者 park 自己的 handle，attempt 结束时 `Finish + Wake`。三个细节：

- **先判后挂**：`await_ready()` 在 `winner != nullptr || pending == 0` 时为真，避免"attempt 已经在 `Spawn` 里同步跑完"时白挂一次（在 loop 线程上，`Spawn` 会立刻执行到第一个挂起点）。
- **析构时摘 handle**：协调者的帧可能在 parked 状态下被 loop 拆除（`~Loop`），所以 `~RaceAwaiter` 把 node 的 handle 清空并置 `done`——否则一个迟到的 attempt 会去 resume 已经释放的帧。这是 §16.10 的同一类问题，Channel 的 `Abandon()` 也是同一个手法。
- **取消钩子只标记不恢复**：钩子里只 `Finish(UV_ECANCELED) + Wake()`，绝不在钩子栈上直接 resume（钩子可能在任何栈帧里跑）。

### 17.9.5 失败怎么聚合

全部候选都失败时，`ConnectAny` 返回**最后一个真正完成的 attempt 的错误**，`UV_ECANCELED` 不参与覆盖：被取消的落败者是"别人赢了"的副产品，把它当最终错误会把"连接被拒绝"报成"操作被取消"。这条规则在 `tests/test_dialer.cc` 的 `connect_any_reports_the_last_error_when_every_candidate_fails` 里锁死（两个死端口 → `UV_ECONNREFUSED`）。

### 17.9.6 缓存为什么只存值

`DnsCache` 里没有 `Resolver`，只有 `(host, service, family) → 地址表` 和过期时间。三个后果都是想要的：

- 缓存能比 loop 活得久（进程级 `Default()` 就是给这种用法）；
- 多个 loop、多个 `Dialer` 能共享同一份结果，不需要跨线程调 resolver；
- 缓存不会把"解析失败"变成"解析器坏了"——它只是个表。

TTL 的选择有依据：

- **正向 60s**：`getaddrinfo` 的可移植接口拿不到记录的真实 TTL（`GetAddrInfoExW`/`CFHost` 也不给统一口径），所以取一个"比一次 dial 风暴长、比真实 TTL 短"的值。想要更准就只能自己实现 DNS 报文，那已经超出"libuv 的 C++ 外壳"。
- **负向 5s**：目的只有一个——打断"失败即重试"的循环，不让它把解析器打穿。5s 足够覆盖一次 UI 重试，又不至于把刚上线的记录藏起来。
- **瞬时错误不缓存**：`UV_EAI_AGAIN` 是"现在解析不了"，缓存它等于把网络恢复也一起缓存了。

容量上限 256 + "先淘汰最早过期的"：这是个 TTL 表，不是 LRU——过期时间最早的那个本来就最没用，且不需要维护链表。

### 17.9.7 数值地址为什么要短路

`Dial("10.0.0.7", 80)` 完全没必要进解析器：在 Linux/macOS 上它要走 libuv 线程池（一次 `getaddrinfo`），在 Windows 上要走 `GetAddrInfoExW` 的完成例程线程。`AI_NUMERICHOST` 语义上是"别解析"，但 libuv 的实现仍是一次后端调用。

uvpp 的 `Dial` 先试 `Endpoint::ParseIpv4/ParseIpv6`，命中就直接 `ConnectAny({literal})`——`attempts == 1`，缓存 `misses` 不增加（有测试盯着这两点）。这也是 `net.Dial` 的行为。

### 17.9.8 为什么排序要交错而不是"先全部 v6 再全部 v4"

RFC 8305 要求两个地址族**交错**排列，而不是分组。原因是错开机制：如果前 4 个候选都是 v6 而 v6 全坏，用户要等 4×250ms 才开始试 v4；交错之后，第二个候选就是另一个地址族，一个 delay 就能覆盖到。

实现里 `OrderForHappyEyeballs()` 保留解析器返回的顺序（那是系统按 RFC 3484/6724 排过优先级的），只是把它们按族拆开后交错，起点族由 `DialOptions::ipv6/ipv4` 决定；单族时原样返回。

## 17.10 TLS：`TlsStream` 是 `Stream` 的装饰器，不是新传输

### 17.10.1 为什么不用 `uv_poll`

几乎所有"C++ 封装 TLS"的实现都是同一个形状：拿 raw fd，`uv_poll_start(UV_READABLE)`，等可读了再 `SSL_read`。这个形状是被"底层只有 fd"逼出来的，而 uvpp 的底层不是 fd——`Stream::Read()` 本身就是"等到有字节"这一件事的可等待表达式。于是 TLS 层可以完全不持有描述符：

- 不注册第二个 `uv_poll`：一条连接在 loop 里只有一个就绪源，不会出现"poll 说可读、`SSL_read` 说 WANT_WRITE"这种双向等待还要额外注册事件的情况（要注册的话得在 READABLE/WRITABLE 之间来回切换 `uv_poll_start`）。
- 能装饰任何 `Stream`：TCP、`PipeStream`、测试里的 `MemoryStream`、另一个 `TlsStream`。fd 绑定的话这条全部作废。
- 少一层"谁在 poll 什么时候停"的生命周期问题：`TlsStream` 的 `Close()` 就是把内层关掉，没有自己的句柄要关。

### 17.10.2 memory BIO + 显式泵：状态机只有三个分支

每个 `TlsStream` 有一对 memory BIO（`BIO_s_mem`）交给 `SSL_set_bio` 拥有。密文进（`BIO_write` 到 rbio）密文出（`BIO_read` 从 wbio）都由我们自己做，于是 OpenSSL 永远不会碰 socket，也就不存在"阻塞的 SSL 调用"：

| `SSL_*` 返回 | 含义 | 动作 |
| --- | --- | --- |
| `WANT_READ` | 需要更多密文 | 先 `FlushPending()`，再 `PumpCiphertext()`（`co_await inner->Read()` → `BIO_write`） |
| `WANT_WRITE` | wbio 里攒了要发的记录 | `FlushPending()`，不读 socket |
| 其他 | 结束或错误 | `SSL_ERROR_ZERO_RETURN → UV_EOF`、`SSL_ERROR_SSL → UV_EPROTO`、`SSL_ERROR_SYSCALL → UV_ECONNRESET` |

一个细节：`WANT_READ` 时先看 `BIO_ctrl_pending(rbio)`，只有 rbio 空了才去读 socket。握手报文常常一个 TCP 段里来了两条记录，多读一次 socket 就会把多余的密文留在内层 `Stream` 的 `pending_` 里——虽然不会丢，但会平白多一次唤醒和一次拷贝。

`BIO_set_mem_eof_return(rbio, -1)` 是必须的：空的 memory BIO 默认返回 0，也就是"EOF"，那会让 OpenSSL 把"还没读到东西"当成"对端关了"。

### 17.10.3 证书走 PEM 字符串，不走文件

`UseCertificatePem` / `AddTrustedCertificatePem` 收 PEM 文本。理由不是"少一个函数"，而是：

- 嵌入式/移动端（Android assets、iOS bundle、密钥在 KMS 里）本来就没有一个"文件路径"。
- 测试与示例可以内嵌证书，不写临时文件、不依赖 `openssl` 命令行。
- 解析失败是返回值（`UV_EINVAL`），不是"打了一行日志然后继续用空证书"。

`TlsContext` 是 `shared_ptr` 且一份 context 服务所有连接：`SSL_CTX_new` + `UseDefaultTrustStore()` 会读整个系统信任库（Linux 上是几百个文件），每连接做一次是纯粹的浪费。

### 17.10.4 主机名校验放在握手里

客户端 `server_name` 同时用于两件事：SNI（`SSL_set_tlsext_host_name`）和证书里的名字校验（`SSL_set1_host`，走 `X509_VERIFY_PARAM`）。后者让主机名不匹配**中断握手**，而不是"握手成功，返回一个 `verify_result` 让调用方记得检查"——后者是这个 API 里最经典的安全漏洞来源。

`verify_peer` 默认 `true`：默认能连上自签证书的 TLS 封装，等于默认不安全。示例里连自签证书的那条路径显式写了 `verify_peer=false`。

握手之后再查一次 `SSL_get_verify_result`，是因为 `SSL_VERIFY_NONE` 下 OpenSSL 不中断握手但仍会记录结果；两道检查让"我关了校验又以为开了"这种状态无处藏身。

### 17.10.5 ALPN：服务端偏好胜出

`SSL_CTX_set_alpn_select_cb` 的回调是"由服务端挑"，所以遍历顺序必须先服务端偏好、再在客户端列表里找：

```
for (pref : server_prefs)      // 外层是服务端的偏好
  if (client_offers(pref)) return pref
```

反过来的写法（外层客户端列表）看起来也能跑，测试里也能过——直到客户端把 `h2` 放在第一位、而服务端只实现了 HTTP/1.1：那时协商出 `h2`，服务端拿到一个自己不认识的协议。这个 bug 在 uvpp 的第一版实现里真实出现过，被 `tls.alpn_settles_on_the_server_preference` 抓住。回调返回的指针必须指向 OpenSSL 传进来的客户端缓冲（它不复制），所以 `*out` 指向 `in` 里的那一段，不能指向自己的 `std::string`。

### 17.10.6 写路径：一块缓冲 + 部分写 + 水位转发

`WriteV` 先把 N 段合并进一块 `std::string` 再一次 `SSL_write`（理由同 §17.6.1：TLS 只有一条记录流，分散的 `uv_buf_t` 在加密后本来也会拼成一条记录）。`SSL_MODE_ENABLE_PARTIAL_WRITE` 让 `SSL_write` 可以只写一部分就返回，于是循环推进 offset；`SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER` 允许两次调用之间缓冲地址变化（我们传的是同一块的偏移，但开了这条就不依赖"实现没动过"这件事）。

`WriteShared` 直接在 owner 指针上 `SSL_write`：多一次 memcpy 才能把它变成"合并缓冲"，而这块缓冲本来就是池化的大块。slice 的范围检查在**任何字节发出之前**做（越界 slice 返回 `UV_EINVAL`），否则会出现"发了一半才发现参数错了"。

`WriteQueueSize()` / `Drain()` 原样转发给内层：TLS 自己不留队列（wbio 每次操作后都冲干净），真正的背压在 socket 的 `uv_write` 队列上，所以 1 MiB 水位对 TLS 连接同样生效。

### 17.10.7 关停：`close_notify` 是 best-effort

`Shutdown()` 做一次 `SSL_shutdown`（发 `close_notify`）、把 wbio 冲干净、然后内层 `Shutdown()`（发 FIN）。不做"等对端也发 `close_notify`"的完整双向关闭，因为：

- 那会把半关闭变成"必须等对端配合"的操作，一个不发 `close_notify` 的对端就能把调用方挂住（很多 TLS 实现对截断攻击就是这么处理的）。
- 想要优雅关停语义的调用方本来就用 `GracefulStop`，它先半关闭所有会话、再等 handler 收尾。

对端已经消失（`SSL_ERROR_SYSCALL`）、或者已经发过 `close_notify`（`ZERO_RETURN`）时，`SSL_shutdown` 的失败不算错误——FIN 才是调用方要的东西。

### 17.10.8 边界：TLS 层不做什么

| 不做 | 理由 |
| --- | --- |
| 0-RTT / early data | 重放语义要业务层决定，库不该默认开一个可重放的写路径 |
| `SSL_SESSION` 复用 API | OpenSSL 的 session ticket 默认生效；显式做还要一个跨连接的缓存（那是 `DnsCache` 形状的东西，等有需求再加） |
| Fountain / RaptorQ（无码率 FEC） | 见 §17.13.3：几千行加专利史，块码 + 自适应 `r` 覆盖绝大多数场景；无码率是另一个模块的规模 |
| QUIC / HTTP3 | 不是"`Stream` 上的装饰器"：多路复用、连接迁移、0-RTT 都在 `Stream` 的语义之外；libuv 只提供 UDP 数据报 |
| OCSP / CRL 拉取 | 属于信任策略与网络请求的组合，交给调用方在启动时准备信任根 |
| 自己实现 TLS 栈 | 密码学实现不该由"事件循环封装库"提供 |

### 17.10.9 构建：默认 OFF，且依赖只有一个

`-DUVPP_TLS=ON`（默认 OFF）才编译 `src/tls.cc`、才 `#define UVPP_HAS_TLS=1`。核心库因此保持"零第三方依赖"，裁剪场景（Android 小包、嵌入式）不必为一个用不到的模块付 OpenSSL 的体积。

公开头 `uvpp/tls.h` 里 **不 include 任何 OpenSSL 头**（`SSL*`/`SSL_CTX*` 都在 pimpl 里）：接入方的编译单元不需要 OpenSSL 的 include 路径，ABI 也不随 OpenSSL 小版本变化。代价是链接依赖——静态库把 `OpenSSL::SSL`/`OpenSSL::Crypto` 以 `$<LINK_ONLY:...>` 传给接入方，并在 `uvpp-config.cmake` 里带上 `find_dependency(OpenSSL 3.0 COMPONENTS SSL Crypto)`，所以接入方仍然只写 `target_link_libraries(app PRIVATE uvpp::uvpp)`。

## 17.11 消息层：`Codec` 与 `MockStream`

分帧不是"再包一层 socket"，而是把"字节流 → 消息"这件事的**边界语义**固化下来。它和 `Stream` 的契约、写路径的原子性、以及测试的形态是同一个问题的三面。

### 17.11.1 为什么 `Codec` 持有 `shared_ptr<Stream>` 而不是 `Stream&`

`Codec` 的生命周期必须能比创建它的那个作用域长：一个 `Serve` 的 handler 拿到 stream，建 codec，然后在一个循环里处理消息，中间可能 `co_await` 很久。如果持引用，"codec 比 stream 活得久"就变成纯粹的调用方纪律；持 `shared_ptr` 则把 `Tcp`/`Pipe`/`TlsStream` 已有的所有权一路延伸过来，`Serve` 的会话集合回收时才真正关闭。代价是一个引用计数的原子操作，与 `TlsStream` 的做法一致。

`MockStream::CreatePair` 返回 `Pair{client, server}` 也是这个道理：两端各自持有对方 `weak_ptr`，谁先死谁就先让另一端的读结束。

### 17.11.2 为什么 `ReadMessage` 内部是 `ReadExactly` 循环

`Stream::Read` 的语义是"有多少给多少"（和 `recv(2)` 一致），这是对的：它是唯一不会替调用方做缓冲决策的形态。但"读到 4 字节头部"和"读到 4 字节头部还要再读 N 字节体"如果散落在每个协议里，每个协议都会自己写一遍 `while (got < want)` 并各自漏掉一两处 EOF 边界。

`Codec` 把它们收进库，于是只有三种失败：`UV_EOF`（在**消息边界**上的正常关闭）、`UV_EMSGSIZE`（超长）、以及传输层原样透传的错误码。半条消息 + EOF 不会变成一个"看起来正常"的短消息——这是协议实现最常见的静默错误。

### 17.11.3 超长报文为什么在读前缀时就拒绝

先分配再截断（"读满 N 字节，超过就丢"）在对端恶意时等于把内存交给对端：一个 u32 前缀就能要求 4 GiB。`max_message` 在前缀解析完之后、任何 payload 分配之前检查，所以拒绝的代价是常数级内存。`FramePrefix::kVarint` 还有一个上限：LEB128 超过 10 字节就不是 u64，直接 `UV_EINVAL`。

### 17.11.4 写为什么是一条原子消息

`WriteMessage` 把 header 与 payload 合成一次 `WriteV`（写路径会合并成一次 `uv_write`），于是"两个协程各写半条"这种交错在库层面不可能发生。这里依赖的仍是 `Stream` 的老约定：**一个 stream 一个写者**（多个协程并发 `Write` 时，`uv_write` 自身的顺序保证的是"请求顺序"，不是"消息顺序"；要并发写就得自己串行化）。`Codec` 不引入锁，也不假装自己是线程安全的。

### 17.11.5 varint 前缀为什么值得做

u32 前缀对 20 字节的 RPC 报文是 20% 的恒定开销，对高频小消息就是纯浪费。LEB128 让小消息只花 1 字节（< 128）、中消息 2 字节（< 16384），代价是前缀长度可变、必须逐字节读——而逐字节读在协程里就是十次 `ReadExactly(1)`，在 socket 已经缓冲的情况下几乎全部命中内存。默认仍用 u32 大端：它是"别想太多"的选择，`kVarint` 是给明确知道自己在优化什么的协议。

### 17.11.6 `kNone` 存在的理由

"读到对端关闭为止算一条消息"看起来是退化情况，但它是 HTTP/1.0 响应体、`gRPC-Web` 尾段、以及一堆"发完就 shutdown 写端"的私有协议的形态。有了它，这些协议不用自己写"循环 Read 直到 EOF 再拼起来"。

### 17.11.7 `MockStream`：把"分片位置"变成可控输入

真 socket 上的分片取决于内核：同一份代码在本机能过、在对端 MTU 不同的链路上挂掉，是分帧 bug 的典型症状。`MockStream` 把这件事变成显式参数：

- `SetReadChunk(n)`：每次 `Read()` 最多返回 n 字节。设成 1，任何"假设一次读能拿到整个头部"的实现立刻暴露。
- `FailNextRead(code)` / `FailNextWrite(code)`：一次性错误。它们**即使有缓冲也会触发**——这一点是有意为之：真实的 `read(2)` 可以带着在飞数据返回 `EINTR`/`EAGAIN`，这正是"错误处理写对了没"最容易被漏掉的路径。测试用"先失败一次、再成功"证明重试逻辑真的存在。
- `written()` / `TakeWritten()`：断言"线上到底发了什么字节"，而不是断言"我们调用了写函数"。

它实现的是 `Stream` 的**全部**接口（含 `WriteV`/`WriteShared`/水位/`Drain`/`Shutdown`/`WaitClosed`），所以 `TcpStream` 上跑得通的用例换到它上面不需要改一行；反过来也一样（`test_codec.cc` 里同一份 handler 在 `CreatePair()` 和真 TCP 上各跑一遍）。

### 17.11.8 边界：消息层不做什么

不做压缩、不做序列化、不做多路复用、不做流控。前两者要选型（zstd? protobuf? 自有 TLV?），第三个是 HTTP/2 与 QUIC 的语义（一个连接上多个逻辑流，`Stream` 表达不了），第四个已经由写水位解决。`Codec` 只负责"消息边界"这一件事，因为只有它和 `Stream` 的契约强耦合。

## 17.12 过滤器：字节级与消息级两层

`Codec` 定边界，`filter` 变形内容。这一节记的是"为什么是两层、为什么顺序不可调、为什么 base64 不是配置项"。

### 17.12.1 为什么必须分两层

一个过滤器要回答两个问题：变换的输入是**字节**还是**消息**，以及"计数器"由谁维护。这两件事不是风格问题，是能否正确的问题：

- AEAD 的 nonce 必须绑定一个双方**都能独立计数**的单元。字节级装饰器只见到任意切分的 chunk，同一个明文在不同分片下会算出不同 nonce，收发两侧永远对不上；即使凑巧对上，也没有完整性边界——攻击者可以静默截断尾部。所以 `MakeCipher` 挂在 `MessageFilter` 上：一条消息一个 nonce、一个 tag。
- 记录分帧（SOCKS5 风格的长度+地址头）、混淆、字节计数这类变换天然以字节为单位，而且**必须**在分帧之下，因为帧头本身也要被变换。它们只能是 `StreamFilter`。

于是两个基类，都实现完整接口，上层无感：

- `filter::StreamFilter : Stream`：`Encode(src, out)` / `Decode(src, out)` / `Finish(out)`（尾部收尾，例如排空一个块密码的缓冲）。`Read` 把内层拿到的字节喂给 `Decode`，`Write`/`WriteV`/`WriteShared` 先 `Encode` 再转发；`Drain`/水位/`Shutdown`/`WaitClosed`/`Close` 全部转发。
- `filter::MessageFilter : Codec`：`Encode(std::string_view) -> Result<std::string>` / `Decode(...)`，`ReadMessage` 从内层取一条、`Decode` 一次、最多交出一条；`WriteMessage` 先 `Encode` 再写内层。`max_wire_size()` 可覆写，用来把"解出来最多能有多大"告诉上层。

### 17.12.2 装饰器顺序是线序的**相反**

`MessageFilter::WriteMessageV` 的实现是"先 `Encode`、再交给 `inner_`"。也就是说：**装饰器越靠内（越贴近分帧），编码越晚发生**。想在线上先压缩再加密，链就得写成 `Compressor(Cipher(frame))`。

第一版 `Build()` 写反了（先套 compressor 再套 cipher，得到 `Cipher(Compressor(frame))`，即"加密后压缩"），示例立刻把它暴露出来：2018 字节明文上线变成 **2080** 字节——压的是密文，不但没压小，还多了 tag 与帧头。改对之后同一份输入是 **90** 字节。这条教训现在有两个去处：`src/filter.cc` 的 `Build()` 里有注释，示例的字节数也被写进了测试断言（`< 500`，原来写 `< 2200`，宽松到能放过错误顺序）。

顺序不可调的理由是攻击面，不是偏好：压缩密文零收益；加密"混了秘密与攻击者可控输入的压缩流"就是 CRIME/BREACH。所以 `Stack` 里没有 `order` 字段。

### 17.12.3 逐消息压缩，而不是压缩流

`MakeCompressor` 对**每条消息**独立 `deflate` 到 `Z_FINISH`。理由：

- 没有 flush 策略要调（整套 `Z_SYNC_FLUSH`/`Z_PARTIAL_FLUSH` 的调参地狱消失），也没有"上一条消息卡在压缩器缓冲里"的队头延迟；
- 有天然的、可执行的上限：`max_expansion`（默认 64 MiB）在 inflate 循环里边解边查，压缩炸弹不会先分配再判断；
- 每条消息独立 → 丢一条不影响后面（对消息层来说本来就是独立单元）。

代价是每条消息重发一次 zlib 头（2–6 字节）与被截断的字典，跨消息重复率高的协议（例如大量同构 JSON）压缩率不如流式。这是有意识的取舍：**正确性与可控性优先于压缩率**，需要跨消息字典时应该换算法（zstd 的 `ZSTD_CCtx` 复用），而不是把流式 deflate 塞进消息层。

`window_bits` 直接暴露算法选择：`-15` raw deflate、`15` zlib、`31` gzip。三者线格式不同，选错了对方解不开——所以用枚举 `Compressor{kNone,kDeflate,kGzip,kZlib}` 而不是让用户传魔数。

### 17.12.4 AEAD 的线格式：nonce 不上线路

线格式就是 `ciphertext || tag(16)`，**不传 nonce**。nonce 由双方各自算：`nonce_prefix(4) || sequence(8, big-endian)`，`sequence` 是本地计数器，每成功加/解一条消息 +1。

这么做的依据是：消息层跑在有序、可靠、连接内唯一的传输上（TCP/管道/TLS 之上），所以"第 n 条消息"这个概念收发两侧天然一致，12 字节 nonce 不必重复传输。代价是**顺序即状态**：一旦丢消息，计数器就会失步——这在本层语境下不成立（有序可靠），但把它挪到 UDP 上就不成立，所以 `MakeCipher` 只承诺消息级。

失败即**中毒**：`EVP_DecryptFinal_ex` 失败时置 `poisoned_`，之后每次 `ReadMessage`/`WriteMessage` 直接返回 `UV_EPROTO`。并且 `AeadFilter::ReadMessage` 被重写成"中毒判定在读取之前"——否则"检测到攻击"会退化成"挂到超时"（这是第一版实现里的真 bug，测试用 5s 超时抓到）。

### 17.12.5 base64 为什么不是 `Stack` 的字段

base64 编码的是**载荷**，帧头仍然是二进制的。要端到端纯文本，必须同时换文本分帧（`MakeBase64(LineCodec::Create(stream))`）。把 base64 放成 `Stack.base64 = true` 就制造了一个"只在某些组合下才正确"的配置项——那是最坏的一种开关。所以它是一个工厂函数，位置由调用方在装饰顺序里显式表达。

### 17.12.6 序列化的挂载点：`EncodeFilterFns`

`MakeEncodeFilter(codec, {encode, decode}, &error)` 收一对 `std::function<Result<std::string>(std::string_view)>`。protobuf、JSON、TLV 都靠这一对函数接进来，库本身不引入任何序列化依赖、也不替用户选。这就是"库提供插槽、应用提供实现"的边界。

### 17.12.7 模块化：默认 OFF，缺失是错误码

`UVPP_FILTER_ZLIB` / `UVPP_FILTER_CRYPTO` 默认 OFF，因为它们是**可选依赖**：一个只做 TCP 服务端的项目不该被迫装 OpenSSL。`filter_deflate.cc` / `filter_crypto.cc` 都是单文件内 `#if` 实现 / `#else` 桩，永远参与编译，所以"没编译进来"表现为工厂返回 `UV_ENOTSUP`，而不是链接错误——业务代码可以用 `UVPP_HAS_FILTER_ZLIB` / `UVPP_HAS_FILTER_CRYPTO`（`PUBLIC` 定义）在编译期决定配置，`filter_pipeline` 示例的 `Pipeline()` 就是这么写的：模块全关时自动退化成空栈，同一个示例照跑。

### 17.12.8 FEC 为什么不在这里

前向纠错（FEC）经常被念成"再加一个过滤器"，但它的作用单位**不是消息，是块与数据报**：

- 编码器要吃掉 `k` 个符号才产出 `k+r` 个，输出条数与输入条数不是 1:1；解码器收到 1 个符号时可能产出 0 条消息，也可能一次吐出 `k` 条。`MessageFilter` 的"一条进、至多一条出"契约表达不了 N:M。
- FEC 只在**会丢包的传输**上有意义。跑在 TCP/管道上时，下面的重传已经保证不丢，FEC 只是纯开销。
- 恢复需要"块号 + 块内下标 + 本块的 k/r"这些信息，也就是一个**数据报头**；而 `Codec` 的头是给流用的。

所以 FEC 属于数据报层（见 §17.13），不进 `filter` 链；两者可以并存，但不能互相嵌套。

## 17.13 前向纠错：块码、擦除解码与自适应参数

FEC 常被念成"再加一个过滤器"，但它的作用单位是**数据报块**，不是消息。这一节记的是形状为什么长成这样。

### 17.13.1 为什么不是 `MessageFilter`

三条硬理由：

1. **进/出不等**。编码器吃 `k` 个源符号吐 `k+r` 个；解码器可能吃一个符号什么都不吐，也可能吃最后一个符号吐出一整块。`MessageFilter` 的契约是"一条进、至多一条出"。
2. **头是数据报头**。恢复需要"块号 + 块内下标 + 本块的 k/r/symbol_size"，这是每个数据报自描述的信息；`Codec` 的头是给字节流找边界的。
3. **只在会丢的传输上有意义**。TCP/管道下面已经重传，FEC 是纯开销。

所以 `uvpp/fec.h` 是独立模块（`UVPP_FEC`，默认 ON，因为零依赖），不进 `filter` 链，也不能和链互相嵌套。

### 17.13.2 擦除解码，而不是纠错

每个符号都带 `(block, index)`，所以接收端**知道缺的是哪个下标**。这直接把 Reed-Solomon 从"纠错码"降级成"线性方程组"：把手里这 `k` 行（源符号是单位行，校验符号是 Cauchy 行）组成的 `k × k` 矩阵求逆，再乘回去。

省掉的是整个纠错机器：Berlekamp-Massey、Forney、错误定位多项式，以及"最多纠 `r/2` 个错"的限制。代价是必须能区分"丢"和"坏"——这对数据报成立（丢就是不出现，坏了有校验/上层丢弃），对流上的比特翻转不成立。**这也是把 FEC 放在数据报层的第二个理由。**

### 17.13.3 码字：系统 Cauchy，`kXor` 是它的退化特例

校验行的系数是 `C[i][j] = 1/(x_i ^ y_j)`，其中 `x_i = i + 1`（`i` 是校验行号）、`y_j = r + 1 + j`（`j` 是源符号号），两个取值区间不重叠。Cauchy 矩阵的**任意方子矩阵都非奇异**，所以"任意 `k` 行"必可解——这正是擦除解码要的性质，也是不用写"矩阵可逆性证明"的原因。

`kXor` 就是所有系数取 1（即 `r = 1` 的和校验）：一个 XOR、几乎零 CPU，能救一个丢包。它是"80% 收益、5% 成本"的选项，`Scheme` 里保留它是因为很多场景（一路音频）真的只需要救一个。

没有做 RaptorQ/喷泉码：无码率码字是几千行代码加一段专利史，而"块码 + 自适应 `r`"已经覆盖了绝大多数真实丢包场景；真需要无码率时那是另一个模块的规模。

### 17.13.4 线格式：16 字节自描述头

```
0 'U' | 1 'F' | 2 version | 3 scheme | 4 k | 5 r | 6 index | 7 flags
8..11  block id (u32 BE) | 12..13 symbol_size (u16 BE) | 14..15 payload_length (u16 BE)
```

- **每个符号都带 k/r/scheme/symbol_size**：这是"参数可中途改"的全部秘密。`Sender::SetConfig` 从下一块生效，接收端不需要带外通知，混合配置的流天然可解（`test_fec.cc` 里就有一条用例专门跑这个）。
- **`payload_length` 是整块的载荷长度**，不是本符号的有效长度。一个块的所有符号都声明同一个值，接收端按它裁剪——半块（`Flush`）时尾部补的零不会漏进字节流。
- **`index` 用 u8**：`k + r <= 64 + 32 = 96`，够。
- 校验不通过（magic/version/scheme/长度/id 越界）返回 `UV_EPROTO`，超大的数据报返回 `UV_EMSGSIZE`：**"不是我们的包"是错误码，不是异常，也不是静默丢弃**。

### 17.13.5 一个块何时才发出：延迟换一致性

`payload_length` 是整块的属性，而源符号在块填满之前就已经存在——如果边填边发，先发出去的源符号只能声明"整块满"的长度，而块可能被 `Flush` 提前截短，那个声明就是错的。

所以 `Sender` **等一块齐了再一次性发出**（填满时自动发，或应用调 `Flush`）。代价是块级延迟：`k` 个符号的字节要攒够才上线。这不是隐藏的取舍，而是写在 README 里的使用前提：**实时流用小的 `k`，或在帧边界 `Flush`**。真实实现（ULPFEC 之类）用掩码绕开这个问题，但那是按包保护的协议，本模块是按块保护的库。

### 17.13.6 交付语义：只交付连续字节，洞要报出来

`Receiver::Put` 的返回值永远是"流里的下一段连续字节"，不是"刚解出来的那一块"。理由：字节流中间有一个洞就是坏数据，静默拼接等于把错误藏进 payload。

洞的来源只有两种，处理方式不同：

- **应用按抖动预算放弃**：`SkipTo(block)`。库不发明超时——一个"多久算太晚"的常量在语音、文件传输、遥测里差三个数量级，只有应用知道。
- **内存上限挤掉**：`max_buffered_blocks` 同时约束"还没解出来的块"和"解出来但前面有洞的块"。计数必须包括两者，否则一个永远填不上的洞会让 `ready` 无界增长（这是第一版实现的真 bug，测试用 `k=1` 的场景抓到）。

被放弃的块数、涉及符号数都会出现在下一个 `Output` 的 `lost_blocks` / `lost_symbols` 里，同时进 `ReceiverStats`。

### 17.13.7 `Expect`：起点不能靠猜

数据报会乱序，所以"收到的第一个块的编号"通常不是流的起点。若以它为起点，先到的后续块会被当成"迟到的重复"全部丢掉——示例里这一条表现为 24 块只交付 11 块。

`Receiver::Expect(block)` 让应用显式钉住起点（`Expect(1)`，或重同步时的位置）。不调用时退回"第一个符号定义起点"的行为，这对"首包就是第一块"的会话仍然正确，但乱序链路上必须显式声明。

### 17.13.8 自适应：纯函数，闭环在应用

库看不见网络——发送端看不到丢包，接收端看不到对方发了什么。所以自适应只能是应用闭环，库提供三样东西：

- `LossEstimator`：对"每块发了多少个、丢了多少个"做 EWMA。按块计数而不是按块打布尔，因为"整块全丢"和"丢一个"对估计的意义不同。
- `BlockLossProbability(k, r, p)`：二项尾 `P(X > r)`，从 pmf 递推累加（不碰阶乘）。整个策略都建在这个数上，所以它被导出，测试直接断言它。
- `Recommend(policy, current, feedback)`：对每个 `k` 求满足 `P(X > r) ≤ target_residual` 的最小 `r`，选 `(k+r)/k` 最小的一对；当前参数以"迟滞折扣"参与竞争（`score = overhead - hysteresis * current_overhead`），所以小幅抖动不会让参数来回跳。

迟滞写成"给在位者打折"而不是"判断变化是否够大"，是因为前者只需一次比较、天然单调，也不会出现"上一步刚改、这一步又想改回去"的振荡。`feedback.idle` 是"没有流量、别乱动"的显式出口——静默期把参数改掉是最常见的自伤。

自杀式陷阱写在这里：**不要把 `Recommend` 放到每个数据报回调里**。它是一个 O(max_k × max_repair) 的穷举，按块或按秒调用就够。

### 17.14 HTTP/1.1：只做报文边界，不做框架

#### 17.14.1 为什么一个"统一基础设施库"必须有这层

`Stream` 给了字节，`Codec` 给了长度前缀与行分隔，但真实世界的服务端第一句话几乎总是 HTTP：健康检查、网关到后端、WebSocket 握手、gRPC-Web 的前置层。自己写这层的代价不在正常路径，而在四个角落里：`Transfer-Encoding: chunked` 的收尾、`Content-Length` 与 chunked 同时出现、`Connection: close` 之后还能不能读、以及"应用没读体就返回了"该怎么办。这四个角落每一个都出过真实漏洞，所以把它做成库的一件事，而不是每个项目各自再赌一次。

反过来，**不是** web 框架：没有路由、没有中间件、没有 cookie/会话、没有内容协商。那些是应用策略，进了库就变成"要么全用、要么绕过"的耦合。

#### 17.14.2 报文头：先验证，再落地

解析器只接受三种东西：RFC 7230 的 token 作为字段名、不含 CR/LF/控制字符的字段值、以及 `CRLF` 结尾的行（单独 `
` 容忍，因为大量测试工具这么发；但绝不容忍行内的 CR）。任何 obs-fold（以空格/Tab 续行）直接 `UV_EPROTO`：折叠是历史包袱，现代代理对它的处理各不相同，容忍它等于把解析差异变成安全边界。

预算分三个独立上限（`Limits`）：头字节数、字段个数、单块大小。三者缺一，攻击者就能用"一个 100 MB 的头字段"或"十万个空字段"把内存吃光；而它们又必须分开，因为"头很短但字段极多"和"只有一个字段但值极长"是不同的攻击形状。

`Headers` 保留大小写与顺序，查找时大小写不敏感，重复字段不合并（`Set-Cookie`、`Warning`、`Link` 都可能合法重复）。`Get()` 返回第一个、`GetAll()` 返回全部——需要 `Set-Cookie` 的应用不该被一个 `map<string,string>` 骗过去。

#### 17.14.3 报文体分帧：唯一真相在报文头

判定顺序严格按 RFC 9112 §6.3：

1. `Transfer-Encoding` 存在且最后一段是 `chunked` → chunked。（`chunked` 必须是最后一段；请求里出现非 chunked 的 TE 直接 `UV_EPROTO`——我们对它没有实现，装作读过是更坏的选择。）
2. 否则 `Content-Length` 存在 → 定长，多个值必须都对且相等，否则 `UV_EPROTO`。
3. 否则：请求**没有体**；响应**读到 EOF 为止**（close-delimited）。

第 1 条优先于第 2 条不是风格问题：两者同时出现时的不同解读就是 HTTP 请求走私（前端按 CL、后端按 TE，中间那条"隐藏请求"穿过网关）。所以这里既按 RFC 取 chunked，又把这种情况记成"连接仍可复用但要警惕"——库不做安全日志，但语义必须只有一个。

chunked 的细节全部落地：`size[;ext]` 的扩展被跳过但不参与计数、块尾 CRLF 容忍单独 `LF`、`0` 块之后读掉 trailer 直到空行（不解析，因为没人用，但必须吃掉）。关闭定长体时读到 EOF 提前 → `UV_EPROTO`（截断是错误，不是结束），并且 `keep_alive()` 归 false。

#### 17.14.4 写侧：没有长度就 chunked

`WriteResponseHead` 看到一个"允许有体"的状态码（非 1xx/204/304）却没有 `Content-Length` 也没有 `Transfer-Encoding` 时，**自动补 `Transfer-Encoding: chunked`**（HTTP/1.1）或 **补 `Connection: close` 并退化为 close-delimited**（HTTP/1.0 没有 chunked）。这样"边算边发"不需要调用方先知道总长，而连接仍然可复用——这是把"流式响应"从"必须自己算长度"里解放出来的关键一步。

`WriteRequest` / `WriteResponse`（整条消息的便捷版）在调用方没有指定 chunked 时补 `Content-Length`。长度校验是双向的：多写一个字节 `UV_EINVAL`（不能悄悄截断，那会破坏对端的定长读），少写就 `EndBody` 时 `UV_EPROTO`（不能悄悄补零，那会把"写漏了"变成"发了个不同的载荷"）。

头序列化前再做一次注入检查：字段名/值里出现 CR/LF 就 `UV_EINVAL`。解析侧已经拒收这种值，写侧也拒收，才不会出现"内部拼出来的响应头把下一个响应吞掉"。

#### 17.14.5 复用：`keep_alive()` 是三个来源的与

一次"还能不能在这条连接上再来一回"由三件事共同决定，缺一就会算错：

1. **版本 + `Connection` 字段**：HTTP/1.1 默认复用、`close` 关闭；HTTP/1.0 默认关闭、`keep-alive` 打开（`close` 仍优先）。这是 Go `net/http` 与 RFC 7230 §6.3 的共同结论。
2. **本侧分帧是否 close-delimited**：读到 EOF 才知道体结束的连接，物理上已经没有"下一次"。
3. **是否发生过"排空"**（见 17.14.6）：排空意味着对端的长度声明不再可信。

把三者合成一个 `ApplyKeepAlive(headers, version, from_write)`，读写两侧共用，并且**排空标记是粘性的**——它一旦置位，后续无论读多少个头都保持"不可复用"。第一版就是漏了这个粘性：`ReadRequest` 末尾重新计算时把 `DrainBody` 刚置的 false 又覆盖回 true，测试 `an_unread_body_is_drained_before_the_next_head` 直接抓住。

#### 17.14.5.1 调用方契约：`keep_alive()` 是事实，重连是策略

`keep_alive()` 只回答"这条连接现在还能不能再发一条消息"，它**不重连、不重放、不重试**。把这三件事留在消息层会做错：重试多少次、退避多久、是否幂等，取决于请求语义，消息层看不见。

所以约定是分层的：

- **`http::Connection`（消息层）**：调用方每读完一次响应，检查 `keep_alive()`；为 false 就关掉这条连接、自己建一条新的，再继续。不做这件事的代码在真实服务端上必错——nginx 默认每 `keepalive_requests`（100）个请求就关闭连接，任何缩容的连接池也会。把它当成"错误"统计，测出来的就不是服务端性能，而是关闭次数。
- **`http::Client`（高层）**：连接池、死连接重放、重定向、截止时间都在这一层，调用方不需要看 `keep_alive()`。

`benchmarks/io_path.cc` 的 HTTP 客户端走的是消息层（要测的就是报文层开销），所以它自己实现重连——这段代码可以直接当"低层怎么用"的参照。

#### 17.14.6 未读的报文体：排空，但不再信任

应用读到头就决定"这个体我不要了"（413、401、路由不匹配）是常态。此时直接读下一个头会把残留体当成请求行，最轻的症状是 400，最重的是"把一个体的内容当成下一条请求"——这正是请求走私的另一半。

所以下一次 `ReadRequest` / `ReadResponse` 会先调用 `DrainBody`：最多丢 64 KiB，超过就 `UV_EPROTO`（一个 1 GB 的体不该由一个"顺手排空"来承担）。排空成功也**不恢复复用**：长度声明已经被绕过一次，这条连接上再出现第二个头的可信度不足，关掉它比赌一次便宜。

#### 17.14.7 一个缓冲区，两种协议

WebSocket 的握手是 HTTP，而 HTTP 层可能已经把帧字节读进自己的缓冲区（客户端乐观发送、服务端同一次 `read(2)` 拿到头和帧）。所以 `Connection::TakeBuffered()` 把剩余字节交出去，`ws::Connection::Create(..., leftover)` 把它当成帧流的开头。没有这个交接口，实现者只有两个坏选择：丢掉已读字节（偶发丢帧）或重新从 socket 读（帧被切断）。

同一个理由让 `http::Connection::Create` 的校验下限设在 64 字节而不是 256：那是"能装下一行起始行"的最小值，是断言调用方没写错，不是策略。

#### 17.14.8 有意不做

不做路由/中间件/cookie/会话（应用策略）；不做 HTTP/2 与 HTTP/3（多路复用、流控、连接迁移都不是 `Stream` 装饰器能表达的语义，见 §17.10.8）；不做 `Expect: 100-continue` 的自动应答（`WriteContinue()` 交给应用：要不要收这个体是业务判断，例如先看 `Content-Length` 再决定）；不做压缩（`filter::MakeCompressor` 已经存在，且压缩属于"消息变换"而不是"报文边界"）；不做连接池（池化策略取决于目标、TLS、超时，属于 `Dialer` 之上的应用层）。

### 17.15 WebSocket：帧、掩码方向与控制帧

#### 17.15.1 握手复用 HTTP，不复制一遍

`ws::Accept` 接收一个已经解析好的 `http::Request` 和它所属的 `http::Connection`，检查四件事（`GET`、`Upgrade: websocket`、`Connection` 含 `upgrade`、`Sec-WebSocket-Version: 13`、`Sec-WebSocket-Key` 是 16 字节的 base64），失败就写一个 400 并返回 `UV_EPROTO`，成功就写 101 并 `TakeBuffered()` 交棒。`ws::Dial` 是镜像：随机 16 字节 key、写请求、读响应、校验 `Sec-WebSocket-Accept`。

握手校验放在"写 101 之前"而不是"读完就信"，因为 101 一旦发出，对端就开始发帧了；此后再拒绝只能靠关闭帧，语义上已经晚了一步。

#### 17.15.2 为什么自带 SHA-1 与 base64

`Sec-WebSocket-Accept` 是 `base64(SHA1(key + magic))`，一共 20 字节输出。为此依赖 OpenSSL 会让 `-DUVPP_TLS=OFF` 的构建也拖着 crypto 走，而 `UVPP_TLS=ON` 的用户本来就已经有 OpenSSL 了。一个 40 行的 SHA-1 与 30 行的 base64 换来"WebSocket 零依赖"，值得。base64 解码器只在校验 key 时用（必须解出 16 字节），`'='` 出现在中间或长度不是 4 的倍数一律拒绝。

#### 17.15.3 帧头：每个字段都有拒绝条件

- `RSV1..3` 任一置位 → `UV_EPROTO`。没有协商扩展，置位只可能是对端实现错误或攻击。
- opcode 不在 0/1/2/8/9/A → `UV_EPROTO`。
- **掩码方向**：`masked == is_client` 即错误。客户端必须掩码（防止代理缓存投毒），服务端必须不掩码。这条规则实现成一个等式，比两个 if 更难写错。
- 长度必须用**最小编码**：`126` 后面跟的值 < 126、`127` 后面跟的值 ≤ 0xFFFF、或最高位为 1 → `UV_EPROTO`。允许非最小编码等于允许"同一个帧有多种字节表示"，那正是任何基于签名的中间设备最怕的东西。
- 控制帧：`FIN` 必须为 1、长度 ≤ 125。

#### 17.15.4 控制帧在层内，应用只看数据与关闭

`Ping` 自动回 `Pong`（`Options::auto_pong`），`Pong` 直接吸收，两者都不进入 `ReadMessage` 的返回值；只有 `Close` 会作为一条消息浮上来，状态码保留在 payload 里。理由：读循环只有一种形状，应用的 `for(;;)` 不需要处理"这条是不是控制帧、要不要自己回"。

代价是应用测不了自己的 RTT——标准做法本来就是"发一个应用层心跳消息并计时"，而不是依赖库把 `Pong` 交出来。需要自己回 ping 的场景（例如要先记审计日志）把 `auto_pong` 关掉即可，此时 ping 会被丢弃而不是交给应用，因为 RFC 只要求"尽快回"，并不要求"交给上层"。

分片重组在层内完成：`kText`/`kBinary` 起一条消息，`kContinuation` 续，`FIN` 收尾；控制帧可以插在中间（这是 RFC 明确允许的唯一打断方式）。上限 `max_message_bytes` 在**读载荷之前**检查，所以一个声称 4 GB 的帧不会先分配 4 GB 再拒绝。

#### 17.15.5 关闭：只发状态码，不发理由

协议错误的分支（1002/1007/1009）只发 2 字节状态码，不带理由字符串。理由字符串是给人看的，对端要么有日志要么没有；而我们自己的实现字符串（"invalid utf-8"）会永久冻结在线格式里。应用主动关闭仍可带理由（`WriteClose(code, reason)`），那是应用的决定。

关闭握手是"收到就回显"：进 `Close` 帧时若本侧还没发过，就用同一个状态码回一个，然后 `closed() == true`，后续 `ReadMessage` 直接 `UV_EOF`、`WriteMessage` 直接 `UV_EPIPE`。`WriteCloseQuiet` 是给错误路径用的：写失败不算新错误，因为此刻正在报告的错误更重要。

#### 17.15.6 UTF-8：在层内校验，回 1007

文本消息必须是合法 UTF-8（RFC 6455 §8.1），校验器拒绝 overlong、代理对区间、超过 U+10FFFF 的序列。分片消息在**重组之后**校验（一个多字节字符可以跨帧，逐帧校验会把合法消息判死）。关闭帧的理由字段同样校验。

#### 17.15.7 有意不做

不做扩展协商（`permessage-deflate` 需要跨消息保持压缩上下文，是"状态机套状态机"；要压缩就在握手之后套 `filter::MakeCompressor`）；不做客户端 ping 超时/重连策略（那是会话管理，属于应用或更上层的 `ws` 客户端封装）；不做 subprotocol 协商的服务端选择（`HandshakeOptions::subprotocol` 只在请求里声明；选哪个是业务）；不做 HTTP/2 的 WebSocket 引导（RFC 8441，依赖 H2）。

## 17.16 多 loop：池化、内核分发与可观测性

单线程事件循环的性能上限是"一个核"。要吃掉多核，唯一合法的做法是多个 loop —— libuv 的句柄、回调和 `uv_run` 都不是线程安全的，没有第二条路。

### 17.16.3 池只负责分配，不负责调度

`LoopPool` 是 `LoopThread × N` 加一个原子游标：`Next()` 轮转、`Post()` 落到 `Next()`、`RunInLoopSync(i, ...)`/`MakeOn<T>(i, ...)` 指到具体 worker。没有"最小负载 worker"这类选择——池子不知道一个 task 要跑多久，假装知道只会把一把锁塞进热路径，然后做出一个比轮转更差的决定。

### 17.16.3 两种拓扑，库不替你选

- **零共享**（默认，配 TCP）：每个 worker 自己 `Bind(UV_TCP_REUSEPORT)` + `Listen` + `Serve`。连接从内核进来就已经在某个 worker 的 loop 上，句柄永不跨 loop，会话表、缓冲、metrics 全部按 worker 独立，所以没有锁也没有原子竞争。
- **卸载**：一个接收 loop，把阻塞或 CPU 活 `Post()` 给其他 worker。数据只有值语义的拷贝，同样零共享。

"把这条连接迁到空闲 worker"不在选项里：`uv_tcp_t` 属于创建它的 loop，迁移等于重造 socket（`uv_tcp_open` 接管 fd），那是"接收线程 + 传递 fd"的架构，不是池的属性。硬把它做成 API 会得到一个到处是隐藏边界的池。

### 17.16.3 为什么是 `SO_REUSEPORT` 而不是用户态分发

用户态分发（一个 accept 线程 + 队列）要额外一次唤醒、一次跨线程交接，还要自己实现负载判断与队列上限；`SO_REUSEPORT` 让内核在 `bind` 时就把 socket 编成一组，新连接按 4 元组哈希落到其中一个，全程没有用户态队列。代价是**不能挑**：落在哪个 worker 由哈希决定，某个 worker 稍忙也换不过去。对"连接生命周期长、每连接成本相近"的服务，这个代价可以忽略；对"请求极短且耗时差异大"的形态，就该换成分片（按 key 路由）而不是指望池子。

平台差异必须在返回值里体现：Windows 没有 `SO_REUSEPORT`，libuv 直接拒绝带 `UV_TCP_REUSEPORT` 的 `uv_tcp_bind`；Linux 上"没带 flag 的 socket 想挤进这个组"的报错点可能落在 `bind` 也可能落在 `listen`（本机实测是 `listen`）。所以文档和用例都只保证一件事：**三处返回里必有一处说不**，调用方据此退回单 loop 接收。

### 17.16.4 观测：`uv_metrics_info` 的正确读法

`Loop::GetMetrics()` 暴露 `loop_count`（迭代次数）、`events`（累计回调数）、`events_waiting`（此刻待处理）、`idle_time_ns`（阻塞在 backend 的时间，需 `Options::metrics_idle_time` 打开 `UV_METRICS_IDLE_TIME`，代价是每次迭代多一次取时）。

判定方式：

- `loop_count` 涨、`events` 不涨 → 空转（有人在 `RunNoWait()` 轮询，或有句柄一直就绪但回调什么都不做）。
- `events_waiting` 大涨而 `events` 停滞 → 单个回调把 loop 拖住了，任务在排队而不是内核没数据。
- `idle_time_ns` 占比高 → loop 在等 I/O，瓶颈在网络或对端，不在 CPU。

`GetMetrics()` 从别的线程读会与 libuv 自身更新计数竞争，所以 `LoopPool::Metrics()` 是**在每个 worker 自己的线程上**读的（`RunInLoopSync`），这也是它比直接遍历 `uv_loop_t` 更可靠的原因。

### 17.16.5 `IsRunning()` 的语义陷阱

"这个 loop 正在 `uv_run()` 里"是一个**调度状态**，`Start()` 返回后立刻查询必然时真时假。池的 `IsRunning()` 因此定义为"worker 已启动且尚未 Join"，`Loop::IsRunning()` 保留原语义（它本来就用于"从回调里判断自己是否在跑"）。把这两件事混成一个 API，测试会变成碰运气，用户会在生产里看到一个会自己变的值。

## 17.17 Socket 选项：把平台差异收进返回值

`setsockopt` 是最容易被"封装"成一段到处 `#ifdef` 的库内死代码的东西。uvpp 的做法是：一套值语义的输入（`SocketOptions`，全 `optional`）、一份逐项记账的输出（`SocketOptionsReport`），平台差异只出现在"某一项的状态"里。

### 17.17.1 为什么不复用 libuv 的那几个封装

libuv 已经提供了 `uv_tcp_nodelay`、`uv_tcp_keepalive`、`uv_send_buffer_size`、`uv_udp_set_broadcast` 等，但它们有三个问题：只覆盖最浅的一层（keep-alive 只有一个布尔 + 一个粗粒度延时）；绑定在 `uv_tcp_t`/`uv_udp_t` 上，拿不到纯 fd 的场合（例如 `uv_tcp_open` 之前、`uv_pipe_t` 转出来的 socket）就用不了；每加一个选项就要多一个句柄方法。fd 级工具反过来：一套函数覆盖 TCP/UDP/未来任何 socket，句柄层只留一个 `SetOptions()` 转发。

### 17.17.2 批量语义：继续应用，逐项报告

一个选项"这台机器做不到"和"你给的值不合法"是两件事。批量应用因此不会在第一个 `UV_ENOTSUP` 处停下：每个请求项都会被执行或明确标记，`SocketOptionsReport` 记录 `{option, status}`，返回值只报**第一个**非零状态。调用方想看全局就看报告（`applied()/unsupported()/failed()` + `Summary()`），想严格失败就检查返回值。

这条规则是为真实场景定的：一个跨平台服务同时想设 `SO_LINGER` 和 `TCP_USER_TIMEOUT`，在 Windows 上前者可行、后者不存在——如果批量"遇错即停"，它会在 Windows 上连 linger 都丢掉。

### 17.17.3 编译期能力表，而不是运行期试错

每个选项的可用性在编译期就由宏决定（`SO_REUSEPORT`/`TCP_USER_TIMEOUT`/`SO_NOSIGPIPE`/`TCP_FASTOPEN*`/`SO_EXCLUSIVEADDRUSE`/`SO_SNDLOWAT`）。不存在的直接记 `UV_ENOTSUP` 而不去调 `setsockopt`：既省一次系统调用，也避免"调用成功但毫无效果"的假象（macOS 上 `SO_SNDLOWAT` 就是会返回 `ENOPROTOOPT`，而某些平台对 `SO_REUSEADDR` 是静默接受）。

例外是 keep-alive 调优：Windows 在 10 1709 之前没有 `TCP_KEEPIDLE`/`TCP_KEEPINTVL`，只有一个 `WSAIoctl(SIO_KEEPALIVE_VALS)`，而它**同时**设置 idle 与 interval。所以那条路径只在两个值都给了时才用，否则退回逐项设置并诚实报 `UV_ENOTSUP`——宁可少设，也不静默覆盖用户没提的那个值。

### 17.17.4 "绑定期"和"任意时刻"必须分开说

`reuse_address`、`reuse_port`、`ipv6_only` 由内核在 `bind()` 时读取。对 uvpp 句柄来说，`Bind()` 之前根本还没有 fd（`uv_tcp_init` 不建 socket），所以"先设选项再绑定"这条路在句柄 API 上不存在。结论有两半：

- 绑定期选项的正确入口是 `Tcp::Bind(ep, flags)` / `Udp::Bind(ep, flags)`，libuv 在那里把 flag 变成 `SO_REUSEPORT`/`IPV6_V6ONLY`；`SO_REUSEADDR` 由 libuv 在 bind 内部统一设置。
- fd 级的 `reuse_*`/`ipv6_only` 字段依然保留：自己创建 socket、或查询当前状态时需要它们。文档明确写"绑定之后再设会被接受但不生效"，而不是假装它生效。

### 17.17.5 监听 socket 上的继承是省事的正确做法

在监听 socket 上设置 `no_delay`、keep-alive 调优、缓冲区，accept 出来的连接会继承——这是内核行为，不是 uvpp 的魔法。它把"每条连接都配一遍"降成"监听时配一次"，也就顺带避免了"某条路径忘了设 `TCP_NODELAY`"这类只在压测时才会暴露的问题。

## 17.18 组播与接口枚举：路由在谁手里

组播的失败几乎从不发生在"发不出去"，而是发生在"发到了一条不该走的网卡上"。一台机器有两块网卡（有线 + Wi-Fi，或物理网卡 + VPN 隧道）时，`IP_MULTICAST_IF` 和 `IP_ADD_MEMBERSHIP` 的默认选择是内核按路由表猜的，而内核的猜测在 VPN 场景下经常是错的。所以这一层不提供"一个方法搞定组播"，而是先让调用方能看见接口表。

### 17.18.1 为什么按地址而不是按接口名

`uv_udp_set_membership` 的第三个参数在 libuv 里是 `const char* interface_addr`：Linux 上它被解析成 `ip_mreq.imr_interface`（一个 IPv4 地址），也能接受接口名由内核再解析；Windows 上要求的是地址。接口名是"可变的命名"（`en0` → `en1`、`eth0` → `enp3s0`、Wi-Fi 从"Wi-Fi 2"变成"Wi-Fi 3"），地址是"稳定的标识"。因此 `InterfaceList` 的主键是地址，`NameFor()` 只是把地址翻译成名字的便利函数——给需要名字的 API（比如按名字绑定的 `SetMulticastInterface` 某些平台实现）用。

### 17.18.2 快照，而不是监听

`uv_interface_addresses` 没有对应的变更通知（`uv_fs_event` 都不覆盖，更不用说接口表）。假装"活视图"会诱使调用方缓存一个永远不刷新的选择：VPN 断开后往隧道地址发组播，全部静默丢弃。所以 API 的形状是明确的 `Refresh()`，且失败时**保留旧快照**——一次 `ENOMEM` 不该让调用方突然失去所有接口信息。

`FindFor(peer)` 只做"地址 + 掩码"的前缀匹配，不查路由表：路由表能回答"下一跳是谁"，而这里要回答"这块网卡是否与对端同网段"，前缀匹配就是正确答案，且不需要打开 netlink/`GetIpForwardTable` 这些平台专用接口。

### 17.18.3 入组与出方向是两套旋钮

`JoinMulticastGroup` 控制**收**（内核把该组的报文交给这个 socket），`SetMulticastInterface` 控制**发**（报文从哪个网卡的源地址出去），`SetMulticastLoop` 控制**同机回环**（默认关闭，同机收发的自测必须打开）。三者独立，缺一个就会得到"发了收不到"或"只在本机通、跨机不通"。头注释把这三条写成了使用顺序（先 `Bind()` 再入组），因为成员关系挂在已绑定的 socket 上——绑完再改端口，入组的还是旧 socket。

### 17.18.4 端口在 Endpoint 里但组播不用它

`uv_udp_set_membership` 只接受地址，`Endpoint` 带端口。两种处理方式：拒绝带端口的输入（不友好，因为调用方通常手里就是一个 `Endpoint`），或者忽略端口（`239.255.0.1:9000` 入组，端口交给后面的 `Bind()`/`SendTo()`）。选后者，并在文档里说明——组播的"组"是地址，端口是会话。

## 17.19 主机事实与 sanitizer 开关

### 17.19.1 为什么这部分是自由函数而不是 `Os` 对象

`uv_os_*` 没有生命周期，也没有事件：进程的 hostname、home、tmpdir、cwd、环境变量、CPU 计数都是"读一次就完"的查询。做成单例会引入不必要的全局状态与析构顺序问题（尤其 `Chdir` 会改进程状态）；做成 `Loop` 的成员则错误地暗示它们属于某个事件循环。自由函数 + 出参，答案最直白。

出参只在成功时写：调用方可以放心把"上一次的好值"留在变量里，`if (GetEnv("REGION", &region) == UV_ENOENT) region = "default";` 这种写法才成立。

### 17.19.2 `(buffer, size)` 家族的统一重试

`uv_os_gethostname` / `homedir` / `tmpdir` / `exepath` / `cwd` / `getenv` 六个 API 形状相同、返回 `UV_ENOBUFS` 时把所需容量写回 `size`。与其抄六遍增长循环（每遍都可能忘记 `+1` 放 NUL），不如一个模板 `GetString(fn, out)`：起 256 字节，`UV_ENOBUFS` 时按报告值重分配，成功后按 `strlen` 截断——因为平台对"size 是否含 NUL"的约定并不一致，只信终止符。

### 17.19.3 `AvailableParallelism` 与 `CpuInfo().size()` 不是一回事

容器里两者会给出不同答案：`uv_cpu_info` 报宿主机的逐核信息（96 个），`uv_available_parallelism` 按 cgroup 配额与亲和性收敛（2 个）。前者适合写日志（"我在什么机器上"），后者适合做决策（"开几个 loop"）。库不能替调用方选，但必须把两者都摆出来，并在文档里指认哪个用于容量规划——否则默认会用错那个更好拿的。

### 17.19.4 sanitizer 必须是全局编译选项

`UVPP_SANITIZE` 在 `add_subdirectory(libuv)` 与任何 `add_library` 之前设置 `add_compile_options`/`add_link_options`。理由：ASan 的 interceptor 只有在链接期同样带 `-fsanitize=address` 时才生效，而 malloc/free 的配对检查依赖"每一处分配都在插桩代码里发起"。只给 uvpp 加、漏掉 libuv 或测试主程序，会得到"跑得起来、什么也不报"的假绿。

MSVC 只支持 ASan 且需要 `/Zi`，`UVPP_SANITIZE` 因此对 MSVC 只接受 `address`，其他取值在 configure 期直接失败——比生成一个静默失效的构建好。

## 17.20 子进程：`uv_spawn` 的四个坑

### 17.20.1 `UV_*_PIPE` 描述的是子进程那一端

libuv 的 `uv_stdio_container_t.flags` 里 `UV_READABLE_PIPE` 的意思是"**子进程**能读这一端"，`UV_WRITABLE_PIPE` 是"**子进程**能写这一端"。父进程 `uv__process_open_stream` 拿到的是反面：子端可写 → 父端 `UV_HANDLE_READABLE`。

按"父进程读 stdout 所以给 READABLE"的直觉写，会得到一个**能写不能读**的管道：`ReadStart` 永远不回调，也没有 EOF，因为父进程手里是写端、而另一端的子进程已经退出。这类 bug 不会报错，只会"静默不触发"，所以 uvpp 把这个方向写进头注释。

### 17.20.2 失败也要关句柄，但只能用 `AbortInit` 关

libuv 的 `uv_spawn` 在 exec 失败时**不**走它自己的 `error:` 标签（那段被 `#if 0` 掉了，见注释里指向的 nodejs issue），而是直接返回 `exec_errorno`。此时 `uv_process_t` 已经被 `uv__handle_init` 挂进 `loop->handle_queue`，却没有进入 `process_handles`、也没有 active 位。

后果：不关 → `uv_loop_close()` 永远 `UV_EBUSY`；关 → `uv__process_close()` 会对 `handle->queue` 做 `uv__queue_remove()`，而那个节点在 `uv_spawn` 里已经被 `uv__queue_init()` 成自环，插删是安全的空操作。所以正确做法是：**先 `AttachNode`（让 uvpp 的记账完整，`AbortInit` 才有 node 可关），再 `AbortInit()`**，而不是"失败就直接丢掉 core"。

### 17.20.3 取消信号 ≠ 进程结束

`uv_process_kill` 只负责把信号送出去，`pid` 的回收点仍然是 `exit_cb`。因此 `Process::Kill()` 返回 0 只说明信号送达，`status()` 在 `HasExited()` 之前一直是零值。想在协程里"杀完就安全地往下走"，要写 `co_await child->Wait()` 而不是 `child->Kill(); child->Close();` —— 后者会在子进程还活着时先把句柄关掉（libuv 允许，但那意味着放弃回收，POSIX 上留下僵尸）。

### 17.20.4 `Wait()` 必须自己保活

`Process::Wait()` 拿 `shared_from_this()` 存成局部量再 `co_await`。理由：调用方常常是 `UVPP_GO(loop, Task(child.get()))` 这种"只借指针"的形状，如果协程在恢复前外部最后一个 `shared_ptr` 被丢掉，wrapper（和它的 core）会先死，挂起中的协程恢复时就是 UAF。库内的 I/O 协程用同样的手法（见 §17.6），这不是 `Process` 的特例。

## 17.21 随机数：为什么默认阻塞

### 17.21.1 这不是 `std::random_device`

`std::random_device` 只承诺"非确定性来源"，实现允许在拿不到熵时退化成确定性 PRNG（老 MinGW 就是 `rand()`）；`mt19937` 连这个承诺都没有。`uv_random` 走的是 OS 的 CSPRNG 接口，拿不到就返回负错误码，不存在"悄悄给你可预测的数"这条路径。库里的随机数只有一个用途假设：**这个值会进 session id、nonce、盐、幂等键**，所以接口形状必须是"要么真熵，要么失败"。

### 17.21.2 阻塞形式才是常用形式

`uv_random` 的阻塞分支是 `read(/dev/urandom)` / `getrandom(2)` / `BCryptGenRandom`：微秒级的内存拷贝，且内核保证不会因为"熵不够"而卡住（Linux 5.6 之后 `getrandom` 的阻塞语义也已收敛）。给它套一层回调 + 请求对象的代价，是让 `GenerateToken()` 这种一行的函数变成"创建句柄 → 启动 → 回调里拼字符串"，而且调用方要处理"回调还没来"的中间态。

所以 uvpp 的默认形状是同步函数，`RandomFill()` 只服务"一次几十 MB、真的不想占着 loop"的场景。

### 17.21.3 请求状态必须引用计数

异步请求有一个和 §17.20.4 同源的坑：`co_await` 期间被取消（帧销毁）时，worker 线程还在跑，回调一定会到达。如果回调要写"协程帧里的局部 amount"，那就是 UAF。

解法是两层：`RandomRequest`（libuv 的 `uv_random_t` + `shared_ptr<RandomState>`）由回调 `delete`；`RandomState`（`Event` + `status`）由协程与请求各持一份引用。于是"帧先死、请求后死"和"请求先死、帧后死"都安全，剩下的只是 `Event::Set()` 对一个没有等待者的 Event 做一次空唤醒。

## 17.22 跨线程握手为什么是"单向锁 + 原子标志"

### 17.22.1 对称加锁只换来一次锁交接

`RunInLoopSync` 的载荷是"任务跑完了没有"，一个 bool。最初的写法是教科书式的双向加锁：回调线程 `lock; done = true; unlock; notify`，等待线程 `lock; wait; unlock`。功能正确，但每次同步都是**一次跨线程的锁所有权交接**，而 TSan 对"同一把锁先由 A 持有、再由 B 持有、A 又在同一帧里加锁"的模式会同时报 `double lock` 和 `data race` 两条，噪声比它抓到的真问题还多。

现在的形状：`std::atomic<bool> done`（release/acquire）+ `notify_all()`（不持锁）。丢失唤醒是不可能的——等待方在进入 `wait` 前会先重查谓词，而谓词的读与 `done.store` 之间有 acquire/release 配对。`Handle::CloseAndWait` 的 `CloseWait` 同理。

### 17.22.2 TSan 必须是全量插桩，不能只插库

试过"只插库、不插测试驱动"（为了让 harness 的轮询噪声消失）：结果反而出现**自相矛盾**的报告——同一个 `SyncState` 被主线程 `~SyncState`（`pthread_cond_destroy`）和被 loop 线程 `~<lambda>`（`operator delete`）分别析构。两条报告不可能同时为真，它们来自"一半代码没有插桩，TSan 的 happens-before 图缺边"。这正是 `UVPP_SANITIZE` 一开始就选择全局 `add_compile_options` 的原因（§17.19.4），TSan 上也一样。

### 17.22.3 测试驱动的握手：`Cell` / `Text` / `Guarded`，以及"flag 最后写"

测试里的写法几乎都是"先发起操作，再轮询到回调跑了，然后断言回调产出的东西"。直接把回调的结果写进一个普通局部量，主线程再去读——按标准的字面意义就是 data race，哪怕轮询让它事实上能跑通。

- `uvpp_test::Cell<T>`：回调写、主线程轮询读的标量，store 是 release、load 是 acquire。
- `uvpp_test::Text`：同一用途的字符串（带锁）。
- `uvpp_test::Guarded<T>`：同一用途的容器或结构体，`with(fn)` 里访问，读侧写侧都持锁。
- 线程池填充的缓冲区（`uv_read`/`uv_fs_read` 的目标、`uv_fs_readv` 的片段）不进这三者，而是在一个 `RunInLoopSync` 里比较——回调就在那个线程上跑，同一线程天然没有竞争。

**flag 最后写**。`WaitFor` 轮询的那个格子是"完成标志"，其它格子是载荷。回调里必须先存载荷、后存 flag：

```cpp
read_bytes = count;      // payload
read_status = status;    // flag: whoever sees this also sees payload
```

反过来写（先 flag 后载荷）在单线程上看不出问题，在 TSan 构型下会变成 `read_bytes == 0 但 read_status == 0` 的偶发失败——主线程看到了"完成"，却还没看到数据。这不是竞态而是顺序错误，编译器与 CPU 都允许。

同一类问题的另一半是"在测试线程读 loop 所属的状态"：`timer->IsActive()`、`signal->IsActive()`、`fs->Pending()`、`Channel::ParkedReceivers()`、甚至 `File` 句柄本身。头文件写得很清楚——句柄状态归 loop 线程——所以测试改用 `RunInLoopSync` 去问，或者干脆把断言整套搬进那个闭包。

### 17.22.4 门只有两种状态才有意义

上一版的门是"报告栈顶帧不出现在 `src/` 或 `include/uvpp/` 就算过"，基线 34 条。这个设计的坏处不是不严格，而是**让人习惯忽略日志**：真正的第 35 条会淹没在已知噪声里。所以这一版把 34 条全部清掉，门改成"报告数必须为 0"，`linux-x64-gcc-tsan` 只要出现一条就红。全量插桩、286 个用例，实测 0 条 0 失败（3.17.0 与 3.18.0 两次全量重跑都是 0 条）。

## 17.23 时间、校验和与观测：为什么这几块要"零依赖 + 显式时间"

### 17.23.1 两种时钟不能混用，所以给两个名字

`uv_timer`、`uv_now`、`uv_hrtime` 用的是单调时钟（Linux `CLOCK_MONOTONIC`、Windows `QPC`、Apple `mach_absolute_time`），而日志、证书、文件名要的是墙上时间。混用一次就是"NTP 拨了一秒，算出 −800 ms 的 RTT"，而负 RTT 会一路传进拥塞窗口和重传定时器。

uvpp 的 API 用**名字**而不是注释来区分：`MonotonicNanos()` 只用于间隔与超时，`UnixMillis()` 只用于展示。`Stopwatch` 只记单调时间。`FormatRfc3339` 接的是 `int64_t` 墙上毫秒——它不知道也不关心这个值从哪来，但它不会自己去读时钟，于是"用哪个时钟"永远由调用方显式决定。

RFC 3339 自己算（civil-from-days），不调 `strftime`/`gmtime_r`：前者受 locale 影响，后者在 Windows 上是另一个名字另一个签名。纯整数算术还让边界（`9999-12-31T23:59:59.999Z` 可以，year 10000 返回 `UV_EINVAL`）成为可测的事实而不是"看平台"。

解析只接受 `Z` 是有意的：接受 `+08:00` 就要带时区数据库并处理夏令时，那是另一个库。宁可对一个"看起来能解析"的字符串返回 `UV_EINVAL`，也不要悄悄错一小时。

### 17.23.2 `util.h` 只放校验和，不放密码学

`Crc32`/`Crc64` 是"传输出错了吗"的答案，几纳秒一次、无密钥、无状态；SHA-256/BLAKE3/HKDF 是"有人改过吗"的答案，需要一份经过审计的实现与它的授权。把后者塞进 `util.h`，这个头文件就从"零依赖、任何平台都能编"变成"要么内置一份 crypto 源码，要么强制消费者引 OpenSSL"。

所以边界是：`util.h` 提供编码（hex/base64/percent）与非密码学校验（CRC32/CRC64/dump），AEAD 与摘要走可选的 `filter::MakeCipher`（OpenSSL 3）或调用方自己的 crypto 栈。DESIGN §18 里 MD5/SHA/BLAKE3/HKDF 因此仍标"不做"。

`HexDump` 对齐 `hexdump -C` 的列位置不是审美：排查线上问题时，同一份字节流在 `hexdump -C` 的输出和应用日志里列位置一致，才能用肉眼逐行对照。

### 17.23.3 环形滑窗里"当前槽"不是"最老槽"

goodput 的第一版实现把写入位置 `bucket_next_` 同时当成"最老的槽"，于是滑窗推进时**清掉的正是刚写满的那个槽**：60 Hz、每 tick 1100 B 的模拟下，速率每 7 个 tick 归零一次（100 ms 的桶被自己的推进清掉）。单测当时用的期望值也是错的（把 1000 B/100 ms 算成了 8 000 bps，实际是 80 000 bps），于是"错的实现 + 错的期望"互相印证通过了。

正确形状：`bucket_next_` 是**当前**区间，推进 `steps` 步时清的是前方 `steps` 个"上一圈遗留"的槽，当前槽那不足一桶的流量必须留着：

```text
for step in 1..steps:          // 注意从 1 开始，当前槽不动
    slot = (bucket_next_ + step) % buckets
    window_bytes_ -= buckets_[slot]; buckets_[slot] = 0
bucket_next_ = (bucket_next_ + steps) % buckets
```

这条写进文档是因为它是所有"定长环做滑窗"的通用陷阱：写入索引与最老索引在环里只差一步，把两者当成同一个，功能看起来正常，只是数字周期性归零。

同一次排查还修掉两个哨兵错误：`window_start_ == 0` 不能表示"还没开始"（0 是合法时间戳，测试全程用显式时间，于是每个 `Snapshot` 都把窗口当成新的清空），改用独立的 `window_started_`；`NanosUntil` 的无条件 `+1.0` 取整把精确的 100 ms 变成 100 000 001 ns，改成先减亚飞秒 epsilon 再 `ceil`。

### 17.23.4 限速器不该自己读时钟

`TokenBucket` 的每个方法都收 `now_nanos`。三个好处：限速决策变成纯函数（同一段输入重放出同一个结论，不需要 sleep 的测试）；调用方可以让多个 shaper 共用**一次** `MonotonicNanos()` 读数，避免它们在同一帧里看到互相矛盾的时间；时间倒退时（时基错误、读数被复用）按 0 处理，绝不会凭空铸出一桶令牌。

`NanosUntil` 而不是 `Wait`：库不知道调用方想怎么等——挂定时器、降码率、丢帧都可能正确，把"还差多少纳秒"返回出去，选择权留给策略层。请求量超过 burst 或 `rate == 0` 时返回 `UINT64_MAX`，明确表示"等多久都没用"，避免调用方把它塞进定时器变成一个永不过期的任务。

## 17.24 KCP：为什么 ARQ 不带 socket，为什么 FIN 是 8 字节

### 17.24.1 ARQ 与 socket 分开，测试才有办法

`KcpConn` 的构造参数里没有 fd、没有 `Udp`、没有 loop，只有一个 `OutputFn`。这不是为了"抽象得漂亮"，是为了**它可测**：KCP 的行为全在时间与丢包上（RTO、`fast_resend`、`dead_link`、窗口），而公网链路不能重现。`test_kcp.cc` 的 `SimulatedLink` 用虚拟时钟推进 `Update(now_ms)`，让时间以 50ms 为单位前进，可以精确地验证"`dead_link=20` 的段在 120 轮之后判死"，整个过程 0 秒真实时间、0 个端口。

代价是 `KcpStream` 这一层要自己把三件事接起来：`Udp` 的收（`RecvStart` → `Feed`）、`Timer` 的推（每 tick 调 `Update`）、以及"数据报该从哪来"（listener 按 conv 分用，dialer 单会话直连）。这三件事都是 socket 层的知识，不该泄漏进 ARQ。

### 17.24.2 FIN 必须是非法数据报

KCP 本身没有关闭语义：ikcp 只会一直重传，直到 `dead_link` 判死，中间没有任何"对端走了"的信号。要让 `Stream` 的 `Read` 能返回 `UV_EOF`，就必须自己造一个结束标记。第一版设计成 24 字节、`cmd=0x52`，理由是"和 ikcp 头一样大，好解析"。**这个理由本身就是 bug**：`IKCP_CMD_ACK` 是 82，也就是 0x52，而一个只带 ACK 的 ikcp 数据报正好 24 字节——所有纯 ACK 都被识别成 FIN，连接在第一个 ACK 就 EOF。实测时表现为"小包能通，一旦有大量数据就提前断"。

正确做法是**长度上不可混淆**：FIN 是 8 字节（conv + `"uvpp"`），最小合法 ikcp 数据报是 24 字节，两者不可能互看。判据从"看第 24 字节"变成"看长度"，这个判据不依赖 ikcp 的任何字段，所以 ikcp 升级也不会破。

FIN 还要重发：UDP 不保证送达，loopback 在高负载下也会丢。`fin_sends`/`fin_last_at` 让它每 200ms 重发、最多 20 次；并且**收到对端 FIN 不停止重发**——`fin_received` 只说明对方半关闭了，我方的 FIN 该不该到、到没到，跟它无关。这个门曾经写在 `SendFin()` 里，导致"双方都半关闭就都卡住"，是 200KB echo 用例最后一个卡点。

### 17.24.3 为什么沿用 kcptun 的档位名

因为运维的词汇表里已经有这些名字。`nodelay`/`interval`/`fast_resend`/`nc` 四个数字的组合有几十种，每一种在某个场景下都"有道理"，结果就是每个项目自己拍一套、互相不兼容。kcptun 的 `normal/fast/fast2/fast3` 是事实标准：`fast2` 意味着 `nodelay=1, interval=20ms, resend=2`，`fast3` 是 `interval=10ms`。uvpp 直接继承这套名字与数值（`KcpOptions::Preset`），只在 `kManual` 时读用户字段。四个档位全部默认 `no_congestion_control = true`——这不是疏忽，KCP 在丢包链路上胜过 TCP 的原因就是它不把丢包当拥塞。

`nodelay` 的具体含义值得写下来，因为名字很误导：它不等于"不发 ACK 延迟"这么简单，而是三件事一起发生——ACK 立即发、RTO 不退避（不翻倍）、最小 RTO 降到 30ms。再加上 `fast_resend=2`（两个后续段被 ACK 就重传，不等超时），这才是"激进重传"的完整含义。

### 17.24.4 为什么改 ikcp 的 wire codec

上游的 `ikcp_encode32u` 是 `*(IUINT32*)p = l`，靠 `IWORDS_BIG_ENDIAN || IWORDS_MUST_ALIGN` 这个编译期宏躲避未对齐问题。问题在于这个宏描述的是"CPU 类型"，而 UB 取决于"指针值"：一个 2 字节偏移的 `char*` 在 x86 上"能跑"，在 aarch64 上不保证，UBSan 一定会报。KCP 头正好从 IP 头之后开始，偏移不受控制。

patch 0001 把四个函数换成 `uvpp_store_le16/load_le16/store_le32/load_le32`（`memcpy` + 显式小端），线上字节一个不变（仍然与 stock ikcp / kcptun 互通），但把"KCP 头长什么样"收敛到 `detail/endian.h` 一处。副作用是 `ikcp.c` 需要 include 一个 uvpp 头文件，因此这个 vendored 文件不再是"可以整体替换的上游原文"——所以 `third_party/kcp/README.md` 记了出处、日期、两个 hash 和补丁的完整说明，升级时照单重打。

### 17.24.5 单读者槽：park 节点为什么会消失

`Read` 第一版把等待者 push 进 `std::vector<std::shared_ptr<ParkNode>>`，唤醒时遍历。实测在"第二次挂起"之后节点从列表里消失（打印确证 `readers.size() == 0`，但协程仍然挂着，`rx` 涨到 128KB 没人取）。同一个形状在 `WriteV` 上也复现过。这类 bug 的根因通常是"列表的拥有者与节点的拥有者不是同一个人"，但**修法不该是继续调试所有权，而是去掉那个列表**：

- `Stream` 只有一个读者。单槽（`std::shared_ptr<ParkNode> reader`）比列表更诚实：不需要公平策略，不需要 prun，唤醒就是一次 compare-and-reset。
- 写者不再 park：KCP 只在 tick 上推进，所以 `Send` 返回 0 时 `co_await SleepFor(tick)` 再试，语义完全等价（一个 tick 之内 ARQ 状态不会变），代码少一半，也没有"唤醒丢失"的窗口。
- 真正需要多等待者的只有 `Accept` 与 `WaitClosed`，它们继续用列表 + prun，因为那里"多个人等"是合法需求。

结论写进文档，是因为它是协程 + 回调混合编程的通用教训：**能用单槽/轮询表达的状态，不要用"谁在等"的集合来表达**；集合一旦需要跨两个拥有者维护，节点丢失只是时间问题。

### 17.24.6 `Close()` 必须先排空，否则就是静默丢数据

第一版 `Close()` 的形状很自然：发 FIN、关 socket、`WakeReaders(UV_EOF)`。它是错的，而且错得没有任何征兆——`Write()` 的契约是"字节进了 ARQ"，不是"已经送达"，所以"写 200KB → `Close()`"在回环上只到了 107016 字节，客户端拿到的是**截断的流 + 一个干净的 EOF**：没有错误码、没有异常、没有任何东西提示调用方数据丢了。同样的写法搬到业务里，就是"上传完成、服务端少了半截"这类最难查的故障。

正确的模型是 TCP 的 close 语义：**`close()` 之后内核仍然把发送缓冲传完**。KCP 的发送缓冲在我们自己手里，所以必须自己排空：

- `Close()` 时若 `Waitsnd() > 0`，进入 lingering 状态：读者立刻拿 `UV_EOF`（不再有用户可见的数据）、写者拿 `UV_EPIPE`、tick 继续跑（这是唯一能推进 ARQ 的东西）、新到达的载荷直接丢弃（没人会读，留着只会无界增长），但 ACK 照常喂进 ikcp。
- `Waitsnd() == 0` 才发 FIN，然后重复 3 次（间隔 200ms）再拆 socket：FIN 不是 KCP 控制段、不会重传，丢一个就让对端等到 `dead_link`。
- 整个过程由 `SetLingerTimeout()`（默认 5s）封顶，`dead_link` 或超时立即收尾——lingering 的边界是"有界"，否则一个消失的对端能把会话永久钉住。
- 队列为空时（绝大多数用例、所有空闲会话）行为与旧版完全一致：立即拆。**这是刻意设计**，否则每个 `Close()` 都多出至少 600ms 的 FIN 重发等待。
- lingering 期间对象必须活着，所以 `Impl` 持一份 `weak_from_this().lock()`；`FinishNow()` 最后一步释放它，并因此可能销毁自己——那一行之后不再碰 `Impl`。用 `weak_from_this()` 而不是 `shared_from_this()`，是因为 `Close()` 是 `noexcept`，`bad_weak_ptr` 会直接 terminate。
- lingering 会让会话自持一份 `shared_ptr`，所以 `~Loop` 必须能把它收掉：`~Loop` 在销毁协程、关闭句柄**之前**先跑所有 `detail::LoopChild::OnLoopShutdown()`，lingering 会话就挂在那个点上（`StartClose` 注册 `Linger` 子对象，`FinishNow` 摘掉）。那时关掉自己的 timer/socket、丢掉自持引用即可，**不唤醒**等待者——紧接着这些挂起的帧就会被 `~Loop` 销毁，在一条正在死掉的 loop 上恢复用户协程比丢弃更危险。
- `Abort()` 是硬关（丢队列、best-effort FIN），给"脚下的 socket 就要关了"的场合用：`KcpListener::Close()`（共享 socket）、`dead_link`、`SetIdleTimeout` 超时。listener 的 `Reap()`/`SessionCount()` 也把 lingering 会话算作"还活着"，否则会话被从 map 摘掉之后就再也拿不到 ACK。

这条的通用教训：**封装一个"可靠"的传输，凡是自己缓冲了用户字节的地方，关闭路径都必须回答"这些字节怎么办"**。默认答案只能是"排空"，不能是"丢掉"，更不能用"发个 FIN 就算通知过了"。

## 17.25 HTTP/1.1 与 WebSocket：分层的接缝在哪

`http::Connection` 只做"一条 TCP（或 TLS）连接上的 HTTP 报文"，不碰路由、不碰池、不碰连接生命周期。这条线画得很硬，理由是它决定了后面所有东西能不能被复用：

- **报文层只认 `Stream`**。`http::Connection::Create(std::shared_ptr<Stream>)` 接受任意传输：`TcpStream`、`TlsStream`、`PipeStream`、`MockStream`。所以同一份 HTTP 代码既能在真 socket 上跑，也能在内存线上跑单测，还能套在 KCP 上（一个可靠有序的 `Stream` 就够了）。
- **高层（`http::Server` / `http::Client`）只认报文层**。路由、keep-alive 循环、连接池、重定向、超时都在这一层，因为它们都是"策略"：池大小是策略、重定向上限是策略、`Server:` 头是策略。策略出错不会污染报文层的正确性。
- **升级（101）是一条单向交接**。`http::Connection::TakeBuffered()` 把"已经读进缓冲区、但属于下一个协议"的字节交出去，然后 `ws::Connection` 从这些字节开始解析帧。WebSocket 因此不需要"嗅探"：调用方决定这条连接升级，库不猜。这也是为什么**一个端口不能同时服务 HTTP 和 HTTPS**：TLS 是传输层，嗅探 TLS 握手还是 HTTP 请求行属于"猜协议"，而错误猜测的代价是安全边界。
- **`HEAD` 与 `Content-Length`**：`HEAD` 落到 `GET` 路由，头和长度照发、体不发（RFC 9110 §9.3.2）。这条看似细节，但它是缓存与 CDN 正确性的基础，也让"压缩后的 HEAD"有一个明确的答案（长度按压缩后算）。
- **handler 不响应就是 500**。keep-alive 连接上的沉默和挂死对客户端是同一件事；把它变成一个响应，既不泄漏 bug，也让连接可继续复用。

## 17.26 内容编码：为什么是两层，以及压缩炸掉过什么

压缩在协议栈里有两个完全不同的位置，混在一起就会做错：

- **传输过滤器链**（`filter.h`）：两端的私有约定，peer 之间不协商。适合"我知道对端也跑 uvpp"的场景（PCDN 分片、私有信令）。
- **应用层内容编码**（`compress.h`）：HTTP `Content-Encoding` / WS `permessage-deflate`，必须**按 peer 协商**，而且要能被 CDN、代理、浏览器正确解释。

所以 `compress.h` 只提供编码器和策略值（`CompressionOptions`），把"什么时候用"留给 client/server 钩子。几个必须写死的规则：

- **`Vary: Accept-Encoding`**。协商出来的响应对缓存来说是另一个变体，漏了这个头等于让 CDN 把 gzip 版本发给不支持它的客户端。
- **`Content-Length` 必须是压缩后的长度**，`HEAD` 只改头不写体但长度必须与 `GET` 一致（`test_compress.cc` 的 HEAD 用例就是为了钉住这一条）。
- **不碰已压缩的 media type**（`image/*`、`video/*`、`zip`、`woff2`、`7z`…）：再压一遍只会更大更慢。`application/wasm` **不在**这个名单里——它是二进制编码，不是压缩格式，gzip 它通常还能省 20% 以上。
- **小报文不压**（`min_bytes`，默认 1 KiB；WS 默认 128 B）：deflate 的固定开销在小报文上必然亏。
- **解压必须独立设上限**（`max_decoded_bytes`，默认 16 MiB）。线上 1 KB 能解出 4 GB，`Content-Length` 管不了这件事；WS 侧同理，`max_message_bytes` 在解压之后还要再检查一次（`test_ws_deflate.cc` 的 `an_inflated_message_is_still_bounded_by_max_message_bytes`）。
- **未知/不支持的 coding 直接失败**，不要"尽力而为"地把压缩字节当明文交给应用。客户端在 `Attempt` 里解码，失败返回 `UV_ENOTSUP`/`UV_EIO`。
- **BREACH/CRIME 是使用者的决策**：压缩 + 攻击者可控输入 + 机密内容 = 可恢复明文。所以 `enabled` 默认 false，文档里明写。

`permessage-deflate`（RFC 7692）的四个实现决定：

1. **只做 15 位窗口**。客户端 offer 里不带 `client_max_window_bits`；服务端如果收到 `server_max_window_bits=10` 这类无法满足的请求，就**不接受扩展**（而不是假装接受后用 15 位）——对端有权因为被违约而断连。
2. **默认双向 `no_context_takeover`**，与浏览器一致：每消息一个全新 deflate 上下文，省内存、免疫"跨消息窗口投毒"。`no_context_takeover = false` 时才保留上下文（省 CPU，代价是窗口可被对端塑形）。
3. **RSV1 的合法性由状态决定**：只有"已协商 + 数据消息首帧"能带 RSV1，控制帧、续帧、未协商一律 1002。帧头解析只记录 bit，语义判断在 `ReadMessage` 里做——一处判断，一处失败。
4. **压不动就不压**。`EncodeMessage` 在压缩结果不小于原文时返回原文并且不置 RSV1：扩展是机会，不是义务。

## 17.27 GCC 11 的协程临时量：一个必须写进规范的 bug

GCC 11.4 对 `co_await` 完整表达式里创建的**聚合初始化临时量**会在错误位置/错误次数析构。最小复现（`/home/user/vm/probe/p10`，一个含 `std::string` + `vector` 的聚合体 `Opt`）：

| 写法 | 结果 |
| --- | --- |
| `co_await ByValue(Opt{})` / `ByRef(Opt{})` | 崩（ASan：double-free / free 非 malloc 地址） |
| `co_await ByValue(local)` / `ByRef(local)` | 通过 |
| `co_await ByShared(std::make_shared<Opt>(...))` | 通过 |
| `PlainReturningTask(Opt{})`（普通函数转 Task） | 崩 |
| `TakeView(std::string临时)`、`CancelToken{}`（有构造函数，非聚合） | 通过 |

结论写成了库内规范：**非平凡的聚合临时量不得直接写在 `co_await` 表达式里，先具名**。落地方式：

- 库内的 Op 对象模式：`ws::Accept`/`ws::Dial`/`ws::DialUrl` 的公开函数都是普通函数，把 owning 输入拷进堆上的 `AcceptOp`/`DialOp`/`DialUrlOp`，协程只收 `std::shared_ptr<Op>`。
- 测试与示例里的 `{}` 一律先具名（`HandshakeOptions handshake;`、`std::vector<std::pair<std::string,std::string>> no_headers;`）。
- `http_server.cc` 的 `idle ? idle->Token() : CancelToken{}` 改成无条件局部 `CancelToken idle_token;`。
- **默认实参也算调用点**：`const HandshakeOptions& handshake = {}` 里的 `{}` 会在**调用者**的帧里物化一个聚合临时量，写进 `co_await` 就掉进同一个坑（`examples/http_client.cc` 实测 `free(): invalid pointer`，ASan 栈顶落在 `~HandshakeOptions`）。所以公开 API 不再给 owning 聚合体做默认实参，改为少参数重载：`ws::DialUrl(loop, url)` 在函数体内部构造 `HandshakeOptions`/`Options`（函数体内不是 `co_await` 完整表达式，安全），另一个重载要求显式传 `handshake`。判定标准很简单——**只要类型的析构会释放内存，就不能在调用点凭空造**。

第三次实例出现在 3.25 的 `nat::`：`co_await session.RoundTrip(wire, token, [gateway, nonce, local](...){...})` 里捕获了 `std::string nonce`，ASan 报 `free(): invalid size`，栈顶是 lambda 的析构。修法写在 §17.33 末尾（谓词具名 + 捕获只留平凡可复制类型），但根因是同一件事：**带拥有的临时量不能直接写在 `co_await` 操作数里**。

同一族问题还有一条：**协程参数按值传递后又被 move/copy 进别的协程**，GCC 11 会把参数副本析构两次（`docs/DESIGN.md` §16.12 是同一族的早期形态）。规范是"协程参数只收指针/`shared_ptr`，owning 数据放进堆对象"。

## 17.28 入口点契约：一个库只该有一种"拿到 client / server"的形状

把所有层的入口点并排写出来，接缝立刻显形（3.20.0 之前）：

| 想要 | 3.20.0 之前 | 问题 |
| --- | --- | --- |
| TCP 服务端 | `TcpListener::Listen(local, backlog)` | loop 取自 `Loop::Current()`，在别的线程调用直接 `UV_EBADF` |
| 管道服务端 | `PipeListener::Listen(name, backlog)` | 同上 |
| KCP 服务端 | `KcpListener::Listen(loop, local, config, socket_options, backlog)` | loop 显式，但尾巴是裸 `size_t` |
| HTTP 服务端 | `http::Server::Listen(loop, local, ServerOptions)` | 已是 `Result` |
| HTTP 客户端 | `http::Client::Create(loop, ClientOptions, int* error)` | 唯一用 `int*` 出参的"客户端入口" |
| WS 客户端 | `ws::DialUrl(loop, url, handshake, tls, options, token)` | 已是 `Result` |

六个入口，三种"怎么报错"、两种"loop 从哪来"。这不是风格问题：调用方为了写一段"起服务"的代码，得对每个传输记住不同的签名，写错了也只是编译错误以外的运行期 `EBADF`。

**契约**（`tests/test_api_surface.cc` 钉住，防止回退）：

1. **动词**：客户端 `Dial`（要等 → `Task<Result<...>>`，构造即同步 → `Result<...>`），服务端 `Listen`，accept `co_await listener->Accept(token)`，优雅停 `GracefulStop`/`Shutdown(grace)`。`Connect`/`Bind` 是 libuv 保真层的原动词，只在 `Tcp`/`Udp`/`Pipe` 这类句柄包装上出现。
2. **参数顺序**：`(loop, 目标, 自己的 Options, 通用 ListenOptions, CancelToken)`。loop 永远是显式第一个参数——它决定句柄属于哪个线程，让 API 去猜 `Loop::Current()` 只会把跨线程误用推迟到运行期。
3. **报错**：入口点返回 `Result<T>`，不返回 `int* error`、不抛异常。`Result` 里带的是 libuv 错误码（`UV_EINVAL` 之类），与 `StrError` 配合。低层工厂 `Tcp::Create(loop, int* error)`、`TlsStream::Create(..., int* error)` 保留 `int*` 形态：它们是"给 libuv 句柄套一层壳"，与 libuv 的调用风格一致，且不承担"这层是面向用户的入口"的责任。
4. **命名**：旋钮结构体一律 `XxxOptions`（`ClientOptions`/`ServerOptions`/`KcpOptions`/`TlsOptions`/`SocketOptions`/`ListenOptions`/`CompressionOptions`/`DeflateOptions`/`ResolveOptions`），默认值写在结构体里，入口点只接一个 `const XxxOptions& = {}`。7.0.0 起不存在任何旧名别名：`KcpOptions` 一类的过渡名字已删除，结构和入口只保留一个规范名。
5. **`nullptr` 不是"随便挑一个 loop"**：`Listen(nullptr, ...)`、`Client::Create(nullptr)` 一律 `UV_EINVAL`。

由此带来的两个具体改动：

- `TcpListener::Listen(loop, local, ListenOptions)` 与 `PipeListener::Listen(loop, name, ListenOptions)` 成为规范形式；旧的 `(local, backlog)` 保留，内部转发到新形式，`Loop::Current()` 为空时仍然是 `UV_EBADF`（语义不变，只是不再是唯一的路）。
- `http::Client::Create` 从 `shared_ptr + int*` 改成 `Result<shared_ptr<Client>>`。这一条是破坏性变化，改在 3.21.0 并写进 CHANGELOG：客户端入口不该是全库唯一一个用出参报错的地方。

### 类型后缀就是层号：为什么不统一成 `XxxClient` / `XxxServer` / `XxxStream`

"每个传输都叫 `XxxClient` / `XxxServer`"看起来很整齐，但那会把三种语义完全不同的东西压成同一个词。uvpp 的规则是**后缀说明它承担的责任**，而不是说明它属于哪个传输：

| 后缀 | 语义 | 判据（能做什么 / 不做什么） | 现有类型 |
| --- | --- | --- | --- |
| 无后缀 | libuv 句柄的 1:1 包装 | 名字与 `uv_*` 类型一一对应；同步动词 + 回调 | `Tcp`、`Udp`、`Pipe`、`Timer`、`Poll`、`Signal`、`Process`、`Fs`、`Work` |
| `Stream` | **一条已建立的连接** | 只有 `Read`/`WriteV`/`WriteShared`/`Drain`/`Shutdown`/`WaitClosed`/`Close`；没有任何策略 | `TcpStream`、`PipeStream`、`KcpStream`、`TlsStream`、`StreamFilter`、`MockStream` |
| `Listener` | **传输层 acceptor** | 唯一产出是 `Accept()` 返回 `Stream`；不持有会话、不懂协议、不做优雅停 | `TcpListener`、`PipeListener`、`KcpListener` |
| `Client` / `Server` | **端点层**：客户端拥有 1..N 个 `Stream`，服务端拥有 listener + 会话集合 | 拥有策略：竞速/重试/连接池/截止时间，或上限/会话/优雅停 | `StreamClient`、`StreamServer`、`DatagramClient`、`DatagramServer`、`http::Client`、`http::Server`、`ws::Client` |
| `Service` | **业务层**：路由、请求响应、协议编解码 | 不碰 socket 生命周期；输入是已经建立好的连接或一条请求 | `http::Service` |
| `Connection` | 一次协议会话（两端同型） | 握手完成后不再区分发起方 | `http::Connection`、`ws::Connection` |

四个具体的"不"：

- **不叫 `TcpClient`**：`TcpStream` 是"已经连上的连接"。叫 `TcpClient` 会让人期待池、重连、重试——这些它没有，也不该有；需要那套的是 `Dialer`（DNS 缓存 + Happy Eyeballs 竞速）。
- **不叫 `TcpServer`**：`TcpListener` 不持有会话、不懂协议、不做优雅停。会话管理与停机策略在 `service.h`（`Serve` + `SessionSet` + `GracefulStop`）。把它叫 Server，"为什么这个 Server 不会路由"就会变成 FAQ。
- **不造 `ws::Server`**：WebSocket 没有独立的服务端对象——升级发生在 `http::Server::OnWebSocket` 里，101 之后两端都只是 `ws::Connection`。硬造 `ws::Server` 等于把 HTTP 那一半藏起来。（`ws::Client` 在 3.22.0 补上了，因为它确实有一件 `DialUrl` 没有的职责：持有"每次拨号都该带的默认值"，见 §17.29。）
- **`http::Client` 不能叫 `HttpConnection`**：那就丢了"池 + 重定向 + 截止时间"这一整层策略。

唯一被记下的观察项：`KcpConn`（无 socket 的 ARQ 引擎）与 `KcpStream`（`Stream` 胶合层）的命名不提示层次，`KcpSession` 会更准。3.x 里改名的破坏面大于收益，先保留。

`ListenOptions` 只装"每个监听 socket 都有"的东西（目前是 `backlog`，同时也是 accept 队列上限）；传输自己的旋钮（`KcpOptions`、`SocketOptions`）不进它，否则它会变成第二个"什么都往里塞"的垃圾场。

## 17.29 三层：谁拥有会话、谁拥有策略、谁写业务

3.21.0 统一了入口点的**形状**，但没回答"这段代码该住在哪个类里"。把现有类型按"谁拥有什么"摆开，三个缺位立刻显形：`TcpListener` 有 accept 但没有会话集合，`SessionSet` + `GracefulStop` 是自由函数，`http::Server` 既管 socket 又管路由表。结果是每个新传输都要把这三件事重新拼一遍，而且拼法各不相同。

用户给出的模型是唯一自洽的切法，3.22.0 按它落地：

```
   Client                       Server                         Service
   ──────                       ──────                         ───────
   Dial(...)                    Listen(...)                    OnGet("/x", h)
     ├─ Stream 1 (racing)         ├─ Listener                   Resolve(method, path)
     ├─ Stream 2 (pool)           ├─ SessionSet (cap)             └─ Match{handler, 404, 405}
     └─ retry / backoff           └─ Shutdown(grace)               业务逻辑全在这里
```

**判据**：一个类型要知道"socket 现在开到哪一步"吗？

- 知道，并且要决定开几条、什么时候重开 → `Client`（`StreamClient`、`DatagramClient`、`http::Client`、`ws::Client`）。
- 知道，并且要决定同时存在几条、怎么收场 → `Server`（`StreamServer`、`DatagramServer`、`http::Server`）。
- 不知道，只关心"这条连接上收发了什么" → `Service`（`http::Service`）。

### 连接型 vs 报文型：为什么是两对而不是一对

`StreamServer` 的 `Handler` 收一个 `std::shared_ptr<Stream>`，它假设"这条连接活多久、会话就是多久"。UDP 没有这个前提：一个 socket、无数发送方、没有会话可以收场。把 `Udp` 塞进 `StreamServer` 有两种做法，两种都是说谎——要么为每个对端伪造一个 `Stream`（那就等于在库内部实现了一套自造的连接管理，而它的语义还没人定义过），要么让 `Handler` 收 `(from, payload)`（那 `StreamServer` 的名字就开始骗人）。

所以分成两对，后缀含义不变、前缀说明传输的形状：

| | 连接型（字节流，有会话） | 报文型（数据报，无会话） |
| --- | --- | --- |
| 客户端 | `StreamClient`（重试/退避/竞速） | `DatagramClient`（请求/应答/超时） |
| 服务端 | `StreamServer`（上限/会话/优雅停） | `DatagramServer`（在途上限/丢弃计数） |

同一个 `StreamServer` 覆盖 TCP / pipe / KCP（`Listen`、`ListenPipe`、`ListenKcp`）：传输换了，层号没换，这正是"统一"该带来的东西。协议层再往上（`http::Server`）不是第四种 server，而是"在 `StreamServer` 之上按 HTTP 语义解释字节"。

### `DatagramServer` 的两个决定

1. **过载就丢，不排队**。`max_inflight` 之外的报文直接丢弃并计数（`dropped()`）。在已经过载的 handler 前面排队，只会让注定过期的活儿再加一段延迟；DNS/NTP 这类交互里，"这次没答"本来就是协议要处理的情况。要有队列就在 `Channel` 里自己做，因为只有调用方知道该丢哪一条。
2. **`Serve()` 是电平触发的**。停止之后再调用 `Serve` 立刻返回 `UV_EOF`，而不是在一个已经没人会发的信号上永久挂起；同时只允许一个 `Serve`（第二个 `UV_EALREADY`），否则两个协程会抢同一个接收槽。这条是 3.22.0 开发中真实踩到的：第一版用"一次性信号 + 允许重复 Serve"，第二个 `Serve` 永久挂住，用例 `datagram.serve_returns_when_shutdown` 抓住了它。

### `ws::Client` 与 `http::Service` 为什么值得单独存在

- **`ws::Client`**：`ws::DialUrl` 是"一次调用拿到连接"，但每次调用都要重复 `HandshakeOptions`（Origin、Cookie、子协议）和 `Options`（帧上限、deflate）。把默认值放成员里不是重复，是"这一类连接都这么建"的声明；顺便解决 `co_await ws::DialUrl(loop, url, {})` 会在调用点物化聚合临时量的问题（§17.27）。
- **`http::Service`**：路由表 + 匹配结果（`Match` 里已经有 404/405 判定与 `HEAD → GET` 回退）是纯业务对象，抽出来之后两件事同时成立——`http::Server` 只剩"accept、收请求、调 handler、写响应"；同一份路由可以挂到多个 server（HTTP 与 HTTPS 两个端口、测试里的假 server）。

### 这一层的边界

- `Service` 不知道 socket、不知道 `Loop`、不知道 `CancelToken`；给它传这些东西就等于把业务层重新绑回事件循环。
- `Server` 不做协议编解码，`Client` 不做重定向之类的协议语义——那些属于 `http::Client`/`http::Server` 这一层，而不是 `StreamClient`/`StreamServer`。
- `Adopt(listener, ...)` 是"我已经有一个别人给的 listener"的出口（测试、`reuse_port` 多进程共享、从别处接管）：`StreamServer` 因此不必知道每一种 listener 的构造方式。

## 17.30 命名对齐：地址、Options、Dial 的最后一公里

3.22.0 把三层立起来之后，把六个传输的类名和接口名并排放，剩下的不一致只有五处——它们都不是"好不好看"，而是"同一件事有两个名字"或"同一件事某一层没答案"。3.23.0 一次收掉，原则是：**能只加不改的就只加，必须改的留旧名，行为一律不变**。

### 1. 地址：三层给同一个答案

| 层 | 访问器 | 谁需要它 |
| --- | --- | --- |
| `Listener` | `local_endpoint()` / `local_name()` | 手里只有一个 `Listener` 的人（`Adopt` 进来的、自己写 accept 循环的）不该为了报一句"监听在 8080"去 `dynamic_cast` 到 `TcpListener` |
| `Stream` | `local_endpoint()` / `peer_endpoint()` | 协议层只在 `Stream&` 上工作，却经常要记日志、做 ACL、按四元组分流 |
| `Client` / `Server` | `local_endpoint()` | 已经存在，现在与上面两层同名同义 |

三个决定：

- **成对**：`local_endpoint()` 与 `local_name()` 都返回**值**，默认空。socket 有地址、pipe 有名字，所以"哪个是空的"由传输决定，调用方不必先问类型。返回 `Endpoint` 而不是 `const Endpoint&`：`Endpoint` 是 136 字节的值类型，而一个指向句柄内部缓冲的引用在句柄关闭后就是悬垂引用——这类 bug 不值 136 字节。
- **非纯虚 + 默认空**：`Stream` 是给协议层用的接口，给它加纯虚函数等于让每个实现（含测试里的 `MockStream`、用户自己的装饰器）都改一遍。默认实现返回空，`TcpStream`/`KcpStream` 覆盖，`TlsStream`/`StreamFilter` 把问题转给内层——所以"TLS 之上的 protocol code 看到的是同一对地址"是构造出来的，不是碰巧。
- **`KcpStream::peer_endpoint()` 从 `const Endpoint&` 改成 `Endpoint`**：同一个名字在基类里返回值、在派生类里返回引用，会导致**名字隐藏**——通过 `Stream*` 调用拿到的是基类的空实现，而不是 KCP 的真实地址，编译期一声不响。这是必须改的那一类。

### 2. `Policy` → `Options`：一个词

3.22.0 引入了 `StreamServerOptions`/`StreamClientOptions`/`DatagramServerOptions`/`DatagramClientOptions`，而库里其他每一种旋钮集合都叫 `XxxOptions`（`KcpOptions`、`SocketOptions`、`ListenOptions`、`ClientOptions`、`ServerOptions`、`TlsOptions`…）。同一个角色两个词，只说明它是分两次写的。

3.23.0 统一成 `XxxOptions`，旧的三个名字保留为 `using`：

```cpp
struct StreamServerOptions { ListenOptions listen; std::size_t max_connections = 1024;
                             std::chrono::milliseconds shutdown_grace{5000}; };
using StreamServerOptions = StreamServerOptions;   // 3.22 名字，保留到 4.0
```

访问器同理：`options()` / `SetOptions()` 是规范形式，`policy()` / `SetPolicy()` 作为一行的转发保留。

`fec::Policy` **不改**：它描述的是"冗余怎么算"的算法策略（自适应参数、冗余比），不是"这个对象怎么构造"的旋钮，而且它会真的在运行期被 FEC 引擎按链路质量重算。同名不同义的两个东西，不该为了字面整齐合并。

### 3. `Dial`：三个传输，一个动词，但不假装语义相同

`StreamClient` 现在覆盖全部连接型传输：

| 方法 | 目标 | 会不会重试 | 为什么 |
| --- | --- | --- | --- |
| `Dial(host, port)` | TCP | 会（`attempts`/`backoff`） | 解析、竞速、连接都可能失败且可恢复 |
| `DialEndpoint(endpoint)` | TCP（已解析） | 会 | 同上，只是省掉 DNS |
| `DialPipe(name)` | Unix socket / 命名管道 | 会 | 对端还没起来时是 `ENOENT`/`ECONNREFUSED`，正是重试的典型场景 |
| `DialKcp(endpoint)` | KCP over UDP | **不会**（一次） | KCP 的 connect 是本地动作：bind + 记下对端，没有握手可失败，也就没有"再试一次"可言 |

三条落地细节：

- `DialPipe` 每次尝试都新建 `Pipe` 句柄。`uv_pipe_connect` 失败后句柄不能复用，复用会把"重试"变成"失败两次"。
- `DialKcp` 返回 `Task<Result<...>>` 但仍然同步完成：统一的是**调用形状**（`co_await client->DialXxx(...)`），不是执行方式。写文档比写一个假的异步更有价值。
- 保真层原样保留：`KcpStream::Dial`、`co_await ConnectPipe(pipe, name)`、`TcpStream::Create(tcp)`、`Tcp::Connect`。它们是"我就要这一个句柄，别替我重试"的出口，也是 `StreamClient` 内部的实现。

### 4. 一个计数，一个名字

`SessionCount()`（`KcpListener`）、`ConnectionCount()`（`StreamServer`、`http::Server`）、`sessions().size()` 说的是同一件事。规范名 `connection_count()`；`ConnectionCount()` / `SessionCount()` 保留为一行转发。`SessionSet::size()` 不动——它是容器的 `size()`，跟 STL 一致。

### 5. 大小写：为什么不趁机全改成 snake_case

库里两种风格都有来源：`IsOpen()`/`ReadStart()`/`WriteQueueSize()` 是 `uv_is_active`/`uv_read_start` 的逐条直译，出现在句柄层与 `Stream` 的传输契约上；`local_endpoint()`/`serving()`/`dial_count()` 是 3.20 之后新写的，贴 C++ 标准库。

3.23.0 的决定是：**新接口一律 snake_case，已有名字不动**。理由不是"改不动"，而是"改了不值"——`IsOpen → is_open` 要动 9 个头文件、11 个源文件、11 个测试文件，换来的只是审美一致，却把这一版的 diff 埋进噪音里，还让"哪些是真语义变化"变得难审。统一大小写留给 4.0（配合删掉所有 3.x 别名），那时它是一次纯粹的机械重命名，可以单独一个提交、单独验证。

### 别名清单（4.0 删除）

```cpp
using StreamServerOptions   = StreamServerOptions;    using StreamClientOptions   = StreamClientOptions;
using DatagramServerOptions = DatagramServerOptions;  using DatagramClientOptions = DatagramClientOptions;
Xxx::policy() / SetPolicy()        -> options() / SetOptions()
ConnectionCount() / SessionCount() -> connection_count()
LocalName() / PeerName()           -> local_name() / peer_name()（Stream 上两者都在，转发）
```

## 17.31 六个传输，六个命名空间：`tcp::` / `udp::` / `pipe::` / `kcp::` / `http::` / `ws::`

§17.28 解释了为什么后缀说明**责任**而不是传输（`Stream` 是连接、`Listener` 是 acceptor）。但那张表只回答了"这是个什么东西"，没有回答"我要做 TCP 的时候写哪三个名字"。把六个传输按同一句式写出来，差集就露出来了：

| 想要 | 3.22 的写法 | 3.23 的写法 |
| --- | --- | --- |
| TCP 客户端 / 服务端 / 连接 | `StreamClient` / `StreamServer` / `TcpStream` | `tcp::Client` / `tcp::Server` / `tcp::Session` |
| 管道 | 同一个 `StreamClient`（`DialPipe`）/ `StreamServer`（`ListenPipe`）/ `PipeStream` | `pipe::Client` / `pipe::Server` / `pipe::Session` |
| KCP | 同上（`DialKcp`/`ListenKcp`）/ `KcpStream` | `kcp::Client` / `kcp::Server` / `kcp::Session` |
| UDP | `DatagramClient` / `DatagramServer` / — | `udp::Client` / `udp::Server` / **没有** `Session` |
| HTTP | `http::Client` / `http::Server` / `http::Connection` | `http::Client` / `http::Server` / `http::Session` |
| WebSocket | `ws::Client` / `http::Server` / `ws::Connection` | `ws::Client` / `ws::Server` / `ws::Session` |

### 门面，不是第二套实现

`transports.h` 里没有新的 I/O。`tcp::Client` 持一个 `uvpp::StreamClient`，`tcp::Server` 持一个 `uvpp::StreamServer`，每个门面 8~12 行转发。这一条很重要：**两套实现会分叉，两层名字不会**。`engine()` 在每个门面上都开着，需要 `DialResult::from_cache`、需要在同一个客户端上拨两种传输、需要 `Adopt` 一个别人给的 listener 时，回到引擎即可。

三个后果，都是想要的：

1. **门面比引擎窄**：`tcp::Client` 没有 `DialPipe`，`pipe::Server` 没有 `ListenKcp`，`kcp::Server` 没有 `local_name()`。以前"`StreamServer` 能听 KCP"这件事靠文档说明，现在靠类型说不了谎。
2. **返回值统一成 `Session`**：`tcp::Client::Dial` 返回 `Result<shared_ptr<tcp::Session>>`，不是 `DialResult`。重试次数、`from_cache` 这类信息留在 `engine()->dial_count()` 上——门面回答"连上了吗、连到的是什么"，引擎回答"过程花了多少"。
3. **`udp` 没有 `Session`**。报文没有身份：一次交换的全部状态就是 `from` + `payload`，两者都在 `udp::Server::Handler` 的签名里。造一个 `struct Session {}` 只会让表格好看，然后每个使用者都要问"它到底代表什么"。

### `ws::Server` 是 `http::Server`，这是结论不是偷懒

§17.28 写过"不造 `ws::Server`"，理由仍然成立：升级发生在 `http::Server::OnWebSocket` 里，101 之后两端都是 `ws::Connection`。所以 3.23 给的是**别名**：

```cpp
namespace ws { using Server = http::Server; using Session = Connection; }
```

也就是说 `ws::Server` 确实存在、确实是那个能收 WebSocket 的东西，而它同时还能收普通 HTTP——因为那本来就是它。硬包一层"只暴露 WS 相关方法"的类，会让"HTTP 与 WS 共享一个 listener"这件事从类型层面消失，而那正是这个库想要的形状。

### 处理函数的签名跟着"有没有会话"走

统一命名的收益到 handler 这一步会遇到一个真实差异：流式服务端的 handler 拿到的是 session（`std::shared_ptr<Stream>`，读它的请求、写它的响应），报文的 handler 没有 session 可拿——一次交换的全部信息是"谁发的 + 发了什么"。

`DatagramServer` 原本只有 `(from, payload)` 这一种签名，于是"收到什么就回什么"必须先把 server 存到一个全局变量里才能在 handler 里调 `socket()->SendTo(...)`：`Server` 明明就在那儿，却拿不到。3.23 加了第二种签名：

```cpp
using Handler        = std::function<Task<void>(const Endpoint& from, std::string_view payload)>;
using ContextHandler = std::function<Task<void>(DatagramServer& self, const Endpoint& from,
                                                std::string_view payload)>;
```

两个 `Listen` 重载，同一个 server。旧签名保留：只统计、只打日志、只做校验的 handler 确实不需要 server。需要回复就写 `ContextHandler`，`self.socket()->SendTo(from, payload)`——没有全局变量，也没有"这个指针会不会在 handler 跑之前死掉"的问题（`self` 是引用，生命周期由 `Serve` 保证）。

因此三层的 handler 形状是一致的，差异只在**被回复的载体**：

| | handler 收到的 | 怎么回 |
| --- | --- | --- |
| `StreamServer`（tcp/pipe/kcp） | `std::shared_ptr<Stream>` | `co_await session->Write(...)` |
| `http::Server` | `Connection&`（引用，活在调用期间） | `co_await conn.Respond(...)` |
| `DatagramServer` | `(self, from, payload)` | `self.socket()->SendTo(from, ...)` |

三者的共同点：**能回的东西都在参数里**，库里没有一个需要 handler 去全局找的隐式上下文。

### 什么时候用门面，什么时候用引擎

- 只涉及一种传输：用门面。这是推荐写法，也 `examples/transport_namespaces.cc` 演示的写法。
- 一份代码要在 TCP / 管道 / KCP 之间切换：用引擎（`StreamServer` + `Listener`、`Stream` 回调），或者干脆模板化在 `Stream` 上——门面的价值是"说清是哪种传输"，不是"抹平传输差异"。
- 需要 `Adopt`、`SessionSet::Snapshot`、`DialResult` 的细节、或一个客户端拨多种传输：用引擎，`engine()` 就在门面上。

## 17.32 `stun::`：NAT 行为探测，以及为什么库里带一个服务端

### 为什么这件事属于这个库

§18 拒绝 `ping`/`tracert` 的理由是"要原始套接字，等于把平台权限问题塞给使用者"。STUN 正好相反：binding 报文是**普通 UDP**，不需要任何额外权限，也不需要动 `Stream` 抽象——它就是"在 `Udp` 之上问一句话、读一句回答"。而 NAT 后面的进程有两件事只能问外面：

1. 我的公网地址是什么（`MAPPED-ADDRESS` / `XOR-MAPPED-ADDRESS`）；
2. 别人从第三地发来的包会不会被丢掉（过滤行为）。

这两件事决定打洞值不值得试。把它们留在业务层，等于每个项目各写一遍 XOR 编解码和三段探测；放进库里，它和 `kcp::`、`fec::` 是同一层的东西——**求一条能走的路**，而 FEC/ARQ 是**在这条路上跑得好**。

### 只做 binding

- 没有 TURN 分配（那是"租一个中继端口"，要鉴权、要分配状态机、要服务端）。
- 没有 MESSAGE-INTEGRITY：应答一个 binding 请求不需要鉴权，公网 STUN 服务也不要求。
- 没有 SDP / trickle-ICE / DTLS-SRTP：那是 WebRTC 的栈，信令格式属于业务。
- 没有 STUN over TCP/TLS：`Stream` 上的 STUN 没有实践价值（TCP 已经告诉你对端地址）。

### 报文：20 字节头 + 4 字节对齐 + 属性透传

`Message` 只解析它认识的属性，其余原样保留在 `std::vector<Attr>` 里，`Encode()` 原样写回——**编解码不是白名单**。这条很重要：STUN 的扩展属性全是注册制的，一个"只认自己知道的那几个"的解码器会在遇到 `PRIORITY`、`USE-CANDIDATE`（都是 ICE 的）时把消息弄坏。

XOR 编码两套：IPv4 只 XOR `0x2112A442`；IPv6 的地址还要再 XOR 12 字节 transaction id（因为 IPv6 地址 16 字节，cookie 只有 4 字节）。端口一律 XOR `0x2112`。`XOR-MAPPED-ADDRESS` 缺失时 `xor_mapped_address()` 返回 `UV_EPROTO` 而不是空 `Endpoint`——一个没有映射地址的 binding 成功应答是不能用的。

`Message::Decode` 的拒绝清单很短但每条都是攻击面：短于 20 字节、cookie 不对、声明长度超出数据报、属性长度超出声明长度。全部 `UV_EINVAL`。

### 为什么必须有 `Responder`

RFC 5780 的探测要**两个 IP、两个端口**：

| 探测 | 发往 | 看什么 |
| --- | --- | --- |
| I | `A:P1` | 映射 X1 |
| II | `A2:P1` | 映射 X2（换 IP，同端口） |
| III | `A2:P2` | 映射 X3（换 IP，换端口） |

X1=X2=X3 → 端点无关映射；X1≠X2 且 X2=X3 → 地址相关；X1≠X2 且 X2≠X3 → 地址端口相关。

公网 STUN 服务只有单地址单端口，做不了分类。所以要么让用户自己搭一台（那就得给工具），要么这半功能永远是 `kUnknown`。加上"服务端让客户端那一半可以在进程内被真 socket 测到"——`tests/test_stun.cc` 里的 `Discover` 用例就是本机起 `Responder`、本机探测，断言"平坦主机 = 端点无关/端点无关"，不需要外网，也不会 flake。

`Responder` 没有会话状态：每个应答都从"请求 + 它落在哪个 socket 上"算出来。所以它在 `Listen` 之后直接开始收——没有状态机需要 `Serve()` 去驱动，硬加一个 `Serve()` 只是让调用方多写一行。

四个属性它必须回对：

- `XOR-MAPPED-ADDRESS`（也回 `MAPPED-ADDRESS`，照顾 RFC 3489 的老客户端）；
- `RESPONSE-ORIGIN`：**这条应答是从哪个地址发出的**，客户端靠它验证"换源应答真的换了源"；
- `OTHER-ADDRESS`：这台服务的另一对坐标（`A2:P2`）；
- `CHANGE-REQUEST` 的处理：换 IP 就从 `A2:P1` 那一把 socket 发，换 IP+端口就从 `A2:P2` 发。

`change-port` 单独出现时不处理：经典 2x2 里没有 `A:P2` 这个坐标，硬答等于说谎；答不出来的属性就不假装能答，客户端那边的判定（"来源必须不同"）自然把它算成未应答。

### 客户端：一个端口，三到五次探测

```cpp
auto client = stun::Client::Create(loop);
auto mapped = co_await (*client)->Bind(server);        // 公网地址
auto shape  = co_await (*client)->Discover(server);    // 映射 + 过滤
```

- **每个地址族一个 socket，三次探测共用**：这才是"一个映射"的定义——三个目标看到的必须是同一个 socket。`Client::local_endpoint()` 因此返回 `0.0.0.0:P`（socket 绑在通配地址上，内核只在发包时按路由选源地址），这是诚实的答案，不是 bug；想核对"哪个 IP"就看 `Bind` 回来的映射地址。
- **回包按 transaction id 关联，不按源地址**：过滤探测的整个要点就是"应答从另一个地址回来"，按源地址匹配会把唯一有意义的那个包丢掉。`Exchange` 因此返回 `Reply{from, message}`，让调用方自己看来源。
- **每个探测独立超时 + 重试**：`ClientOptions{timeout, attempts}`，`Discover` 是三到五次探测（映射三次，过滤再一次或两次）。UDP 会丢，一次探测就是一个数据报，`attempts=2` 是公网 STUN 的现实值。
- **不完整就报 `kUnknown`**：缺坐标、探测超时，都不猜。`ClassifyMapping`/`ClassifyFiltering` 是纯函数，`MappingProbe` 里空 `Endpoint` 就是"没测到"，这条规则让"报告"和"测量"永远对得上。

RFC 5780 的三条分类规则严格照抄，只有一处补充：`X1=X2` 但 `X2≠X3`（只跟端口相关、不跟 IP 相关）不在它的三行表里，这种"离经 NAT"被归到**最严的那一档**（地址端口相关），因为它至少要求对端知道用哪个端口。

### 顺手修掉的一个真 bug

`StreamServer::Shutdown` 原本只在 `Serve` 协程恢复之后才清 `serving_`。也就是说 `co_await server->Shutdown(1s)` 已经返回 graceful 了，`serving()` 还可能读成 `true`——两个协程谁先被调度决定答案。这在 3.24 的测试负载下暴露出来了（`stream_server.serves_echo_and_tracks_sessions` 偶发失败）。修法：`Shutdown` 里在 `co_return` 之前清标志。**一次操作完成后，它的状态查询必须只有一个答案**，不能靠调用方轮询等另一个协程。

## 17.33 `nat::`：向网关要一个端口，以及为什么"没有映射地址"要说清楚

### 为什么这条协议也属于这个库

`stun::`（§17.32）回答的是"我在 NAT 后面长什么样"，代价是**只能观察，不能改变**：CGNAT 后面、酒店 Wi-Fi 后面，你永远只能打洞。NAT-PMP / PCP 是同一枚硬币的另一面——**问自己的网关开一个洞**：

| 手段 | 前提 | 拿到什么 | 稳定性 |
| --- | --- | --- | --- |
| STUN | 任何能发 UDP 的地方 | 公网地址 + 过滤行为 | 每次启动都要重新观察 |
| NAT-PMP/PCP `MAP` | 网关自己支持（家庭路由、部分 CPE、少数 VPS） | 一条**入向可达**的固定端口映射 | 能续期，能跨重启（网关允许时） |
| 打洞 | 两头都能出网，且 NAT 形状配合 | 一条会话级通路 | 需要信令，需要保活，形状不配合就白试 |

映射成功时它比打洞好得多：对端不需要配合，端口不会变，第三方（比如一个 tracker、一条 RTMP 拉流）可以直接来连。所以这条能力和 `kcp::`/`fec::` 是同一层的——**求一条能走的路**，只是这次求的是"网关替我开一条"。

这里只做 `MAP`：

- 没有 UPnP/IGD：SSDP 组播发现 + SOAP 是另一套栈（要一个最小 XML 抽取器、要处理设备描述树），它是"尽力而为的加速项"而不是"基础设施"，排在后面。
- 没有 PCP `PEER` / `ANNOUNCE` / `THIRD_PARTY` / `FILTER`：PEER 是"给两个客户端牵线"，那是 `ice::`（下一版）的活；ANNOUNCE 要求客户端定期向网关汇报存活，语义更像 daemon 而不是一次 RPC。
- 没有 IPv6 pinhole：见下面 `Pcp::Create` 的 `UV_ENOTSUP`。

### 两个协议的报文都是"定长头 + 定长体"，但布局不共享

| | NAT-PMP (RFC 6886) | PCP (RFC 6887) |
| --- | --- | --- |
| 版本 | `0` | `2` |
| 地址查询 | 2 字节 `[0,0]`，应答 12 字节（IP 在 offset 8） | **没有这个 opcode** |
| 映射请求 | 12 字节：`ver(1) op(1) rsv(2) internal(2) suggested(2) lifetime(4)` | 60 字节：24 字节头 + nonce(12) + proto(1) + rsv(3) + internal(2) + external(2) + suggested IP(16) |
| 应答标志 | `opcode | 0x80` | `R` 位 + opcode 低 7 位 |
| 结果码 | 头 offset 2（16 位） | 头 **byte 3**（8 位），lifetime 在 4..7 |
| 请求与应答的绑定 | 只有 opcode + 源地址 | nonce(96 位) + 回显的 client IP |

两套编解码没有共用代码，因为**能共用的只有"定长读取"那几个 helper**，硬抽象成一张表反而让"哪个字段在哪个偏移"变得不可读。校验清单才是真内容：

- NAT-PMP：版本、`opcode|0x80`、长度，以及**成功应答里回显的 internal port**；
- PCP：版本、`R` 位与 opcode、**回显的 client IP**（IPv4-mapped IPv6 形式）、**nonce** 必须逐字节相同。

### "不是我的应答"不等于"协议错误"

这是 3.25 里唯一一处必须写进规范的语义：

- 一个回显了**别的 internal port** 的 NAT-PMP 成功应答，或者一个 **nonce 对不上**的 PCP 应答，都不该变成 `UV_EPROTO` 直接失败——它们是"别人（或上一次请求）的包"，正确反应是**当成没收到，继续等**，重传计划不因此多走一步。
- 所以这类校验放在 accept 谓词里（`RoundTrip` 的第三个参数），而不是放在拿到应答之后。只有**已经确定是给我的**应答，才轮到 `UV_EPROTO`：长度不够、字段自相矛盾。
- 这条和 STUN 的 transaction id（§17.32）是同一个契约：**关联靠请求自带的标识，不靠源地址**。

`Pmp::Map` 的复用点在于同一个 socket 上可能同时有 `ExternalAddress` 和多个 `Map`（不同协议、不同端口），它们靠 opcode + internal port 区分；`Pcp::Map` 靠 nonce 区分。两个协程并发调用是安全的，这也是为什么 `Session` 里只有一个 `Udp` + 一个 `Channel<Inbox>`。

### 为什么 `Pcp` 没有 `ExternalAddress()`

PCP 没有"我的地址是什么"这个 opcode——`MAP` 的应答本身就带着分配到的外部地址（offset 44..59），所以 `Mapping::external_address` 是填好的。给 `Pcp` 补一个永远只会失败的 `ExternalAddress()` 是负资产：**使用者会调用它，然后困惑**。同样的理由，`Pmp::Map` 的 `Mapping::external_address` 是空的——NAT-PMP 的映射应答真的不带地址，想要地址就再问一次 `ExternalAddress()`，文档写清楚比编一个值出来诚实。

### IPv6 网关：`UV_ENOTSUP`，不是"以后再实现"

PCP 是唯一能让 IPv6 pinhole 成立的协议，但一个 pinhole 需要"要放的 IPv6 地址 + 内部端口"，而本库此刻还没有 IPv6 路由发现（`FindDefaultGatewayIpv4` 只读 v4 表）。在网关是 IPv6 的情况下继续发 IPv4-mapped 的 client IP，得到的应答必然对不上——那不如在 `Create` 就明确拒绝。`UV_ENOTSUP` + 文档 = 使用者知道该换路径（STUN 或打洞），而不是等一个 30 秒的 `UV_ETIMEDOUT`。

### 网关发现：三个平台，三种"默认路由"

| 平台 | 来源 | 备注 |
| --- | --- | --- |
| Linux / Android | `/proc/net/route` | 第二列是 destination，全 0 的那一行就是默认路由；网关是十六进制小端 |
| macOS / iOS | `PF_ROUTE` 的 sysctl 表 | 遍历 `RTF_GATEWAY` 的 `AF_INET` 项 |
| Windows | `GetBestRoute2(nullptr, ..., 0.0.0.0)` | 返回 `MIB_IPFORWARD_ROW2`，`NextHop` 即网关 |

`interface_name` 在 Windows 上是空的：那需要 `ConvertInterfaceLuidToNameA`，而它为一条**能用**的路由失败时并不代表路由不能用。这个字段只是信息性的，库里没有任何判定依赖它。

### 重传：照抄 RFC 的翻倍，但封顶 30 秒

RFC 6886 §3.1 / RFC 6887 §8.1.1 的调度是"初始 250ms，每次翻倍，共 9 次"。照抄会让一条"网关根本不说话"的路径耗时两分钟——那是 RFC 的意图（它假设网关很忙）。两处调整：

- **窗口封顶 30 秒**：第 7 次之后不再翻倍，`attempts` 再大也不会变成"睡一小时"；
- **`initial_timeout` / `attempts` 可调**：测试要 5ms、示例要 200ms，真实网关要默认值。可调不等于要调。

超时回 `UV_ETIMEDOUT`，取消回 `UV_ECANCELED`，两个都要能和"网关拒绝"（`UV_EACCES`）区分开——这三种情况的处理方式完全不同：重试、放弃、换路径。

### `gateway_port` 只在地址不带端口时生效

一个很实际的坑：网关自己也可能在端口转发后面（云的 NAT 网关、容器里的 miniupnpd），所以 `TransportOptions::gateway` 允许带端口。最初的实现无条件用 `gateway_port` 覆盖它，结果是"我明明指定了 `192.168.1.1:50605`，包却打到 `:5351`"——测试里一个应答都收不到。现在的规则：**显式端口优先，`gateway_port` 只是"没写端口时"的默认值**。`set_options` 同理。

### 又一次踩到 GCC 11 的临时量

第一版把 accept 谓词写成 `co_await session.RoundTrip(wire, token, [gateway, nonce, local](...){...})`，其中 `nonce` 是 `std::string`。ASan 立刻报 `free(): invalid size`，栈顶落在 lambda 的析构——§17.27 那族 bug 的第三次实例。修法是**两手都上**：谓词先具名成局部变量（`auto accept = ...`），捕获只留平凡可复制的类型（`Endpoint`、`std::string_view`、整数），owning 的 `std::string` 留在协程帧里、用视图引用它。

## 17.34 `tlv::`：字段编号、未知字段透传，以及为什么不是 protobuf

`tlv::` 是 `signaling::` 的 body 格式（`docs/PLAN-SIGNALING.md` §3），也是任何"消息由编号字段组成"的
协议的现成底座：

```
tag(varint) len(varint) value
```

### 为什么字段要编号

三种可选形状，代价各不同：

| 形状 | 加一个字段的代价 | 老解析器看到新消息 |
| --- | --- | --- |
| 固定结构体（按偏移读） | 全部端同步重编 | **错位**：偏移全变，读出来的全是垃圾 |
| 字段名 + 文本（JSON 类） | 无需重编 | 忽略未知键，但每条消息带字段名、数字要转文本 |
| 字段编号 + 长度 | 新 tag，无需重编 | 未知 tag 按字节透传 |

第三条是唯一同时满足"老代码继续能跑"和"线上不多花字节"的形状。它在网络协议里是常态
（STUN 属性、KCP 的自定义头、QUIC 的 transport parameter 都是这个思路），`tlv::` 只是把它做成
一个与具体协议无关的小组件。

### 未知字段透传：`Field::raw` 是唯一入口

一个 handler 通常只懂自己那十几个 tag，但它可能要把消息**再发出去**（跨节点转发、审计落库、缓存）。
白名单解码器在这种地方只有两个结局：拒绝整条消息，或者静默丢掉不认识的字段。后者更坏——它把
"新版本发的策略"降级成"没有策略"，而且没有任何日志会显示这件事发生过。

所以 `Field::raw` 保存的是**这条字段在线上出现的原始字节**（tag + len + value，包括它用的 varint
长度——重编码时不必是同一形状），`Writer::WriteRaw` / `CopyUnknown` 原样追加。这就是需求里
"新增功能不破坏现有解析"的落地方式，也是 §17.32 里 STUN 属性透传的同一个契约。

`WriteRaw` 自己会先按"恰好一个合法字段"把字节过一遍解析器，然后再追加。透传路径不该成为注入
畸形数据的后门：一个只会字节拷贝的 `WriteRaw` 迟早会被用来把越界的 `string_view` 送进网络。

### 严格性：三处拒绝，各有各的原因

**非规范 varint 拒绝（`0x80 0x00` 不等于 `0x00`）**。LEB128 允许把 0 写成两个字节，protobuf 的解码器
接受它（宽容），但这里必须拒绝：两种写法意味着同一个 tag 可以有两份"看起来不同"的字节，
重复 tag 检测被绕过；"解码再编码逐字节相同"这条可测的性质也不成立（你不能用一个测试钉住一个
不唯一的编码）。判据很便宜——多字节编码的最简形式恰好是"最后一字节非 0"。

**tag 0 拒绝**。清零的缓冲、没写完的字段、上一轮复用没清干净的偏移，都会读成 tag 0。让它非法，
这类 bug 在第一次解析就变成 `UV_EPROTO`，而不是一条"字段 0、值为空"的合法消息继续往下走。

**重复 tag 默认拒绝**。默认严格是因为重复几乎总是编码端的 bug（写了两遍同一个字段），在单测里
发现比在转发环里发现便宜得多。真正的重复需求（地址列表、候选列表）在消息层用"一个字段装多份
定长块"或显式 `allow_repeated=true` 表达——后者把决定权交给知道语义的那一层。

### 三个上限，各管一件事

| 上限 | 默认 | 超限 | 防的是什么 |
| --- | --- | --- | --- |
| `max_field_bytes` | 1 MiB | `UV_EMSGSIZE` | 长度字节被当成一个长度（流失步）。给它一个上限，等于给"这个长度可信吗"一个否定的答案 |
| `max_fields` | 1024 | `UV_E2BIG` | 重复检测是 O(n²)：没有上限时一个几 KB 的包能变成一个 CPU 炸弹 |
| `max_bytes`（写端） | 4 MiB | `UV_EMSGSIZE` | builder 在框架层看到超限之前就把内存吃光 |

`max_fields` 那一条值得说清楚：之所以不换成哈希集合，是因为结构体很小、字段数通常个位数到十几个，
线性扫描比建表快（无分配、无哈希、cache 友好）；代价是二次复杂度，所以用上限把它钉住。真到需要
上千字段的协议，那是"不该用 TLV"的信号，而不是"TLV 该加哈希表"的信号。

### 写端：粘滞失败 + 不留残片

两个性质是配套的：

- **需要多少字节先算，再 `append`**。所以任何一次失败都不会留下"半条字段"——输出串永远停在字段
  边界上。一个允许半条字段的 builder，会让调用方在错误路径上发出一条能被对端解析成别的东西的
  消息，比不发更糟。
- **失败粘滞**。第一次失败后所有写入都是 no-op，`ok()` 永远是 false。这不是洁癖：`Writer` 的调用点
  通常是一长串 `WriteXxx`（一条消息十几个字段），逐个检查错误码会让代码变成噪声；一个 sticky 的
  `ok()` 让"最后检查一次"成为正确用法，也堵住"某一步失败了，后面继续写"的错。

### 为什么不是 protobuf

protobuf 买了同样的前向兼容，代价是一个代码生成环节（要维护 `.proto`、构建里多一个 protoc、生成的
代码要跟着工具链走）和一套运行时（反射、arena、未知字段的容器）。对一个"库"来说这两样都是负担：
使用者想发一个内部消息，不应该先装 protoc。`tlv::` 的定位是**最小可用**：两条 varint、一个 view 表、
一条透传路径，一个头文件 + 一个源文件就完事。

需要 schema 校验、跨语言、JSON 互转的场景，protobuf/FlatBuffers 仍然是正确选择——那时应该用生态里的
库，而不是让 uvpp 长出一套生成器。`signaling::Message` 的字段表就是"schema"的位置：它是普通的
C++ 结构体 + 手写的 `Decode`/`Encode`，没有生成步骤，字段语义和校验（哪个 tag 必填、长度多少）写在
懂那个消息的代码里，而不是写在通用编解码器里。

### 没有做的事

- **没有定宽整数访问器**。`GetUint` 只接受"值恰好是一个规范 varint"，长度不够或有多余字节都是
  `UV_EPROTO`。定宽（u32/u64 大端）是消息层的约定：知道自己是 u32 的那一方负责解码，通用层不猜。
- **没有 schema、没有必填标记、没有默认值表**。理由同上——"必填"只对某个消息类型成立，通用层加一个
  无法正确执行的标志是负资产。
- **没有压缩/加密/校验**。那是 `filter::` 的环节，加载消息 body 里会让"我到底解了几层"变成谜。
- **没有 `Map` 的原地修改**。解码得到的是视图，改字段 = 重新编码。允许原地改会引出"改后的长度变了
  怎么办"，而答案永远是"重新编码"，那不如不给这个 API。

## 17.35 `ice::`：一个 socket 就是一台 agent

ICE 不是"更多 STUN 消息"，它回答的是另一个问题：**手里有 N 个本地地址和 M 个对端地址，哪一对能通，
通了之后数据走哪条路。** 这个问题只有一个正确答案的形状，所以它进库；凭据和候选怎么交换则是业务决定，
所以它不进库（`signaling::` 的事，见 `docs/PLAN-SIGNALING.md` §3）。

### 为什么一台 agent 独占一个 UDP socket

候选的语义就是"某个传输地址上能收到包"。STUN 请求必须从**将来要发数据的那个端口**发出，否则映射到的
是另一个端口，拿回来的 srflx 候选没有任何用。反过来，收到的数据报也必须能区分"这是检查/答复"还是
"这是对端的数据"——两者共用同一个 5 元组，只能靠报文内容区分。

于是 `Agent` 从一开始就拥有 socket，而不是"先有一个 socket 再挂一个 agent"：

```
             ┌──────────── Agent ────────────┐
   socket ──▶│ OnDatagram                     │
             │   ├─ LooksLikeStun → HandleStun │→ 检查/答复/重传/角色/提名
             │   └─ 其它        → 数据队列     │→ Receive()（仅选中对端）
             └────────────────────────────────┘
```

这条链上只有一个不变量：**非 STUN 报文只有在"已连接且源地址等于选中对端的地址"时才入队**，其余全部计入
`data_dropped`。没有这个判断，agent 就变成"把任意人发来的包转给业务的端口放大器"。

`bind` 的 family 决定这台 agent 采哪一族地址，一个 `Agent` 只管一族、一个 component。做成双栈的理由不足：
真正的双栈 ICE 是两台 agent + 一次角色协调，硬塞进一个对象只会让"候选属于哪一半"变成隐式状态。

### 候选算术：三个公式，一个都不能错

三条公式都在公共头里，是自由函数，不需要 socket 就能测（`ice.priority_arithmetic_matches_rfc_8445`）：

- `CandidatePriority = (type<<24) | (local<<8) | (256-component)`：type preference 直接决定**直连优先于映射**
  （host 126 > prflx 110 > srflx 100 > relay 0）。顺序反了，同一台机器上的 agent 会挑一条绕 NAT 的路。
- `Foundation`：type + base + related + component 的 FNV-1a，8 位小写 hex。它刻意**不含候选自己的地址**——
  foundation 的语义是"这些候选会产生同一个检查"，同一 base 上采到的两个 srflx 地址共享 foundation。
- `PairPriority = min<<32 | max<<1 | (g>d)`：`g`/`d` 由**自己是哪一侧**决定，所以两台 agent 对同一 pair
  算出同一个数，排序才一致。写反了不会立刻出错，只会在"双方都以为对方该先发起"时表现为偶发连不上。

### MESSAGE-INTEGRITY / FINGERPRINT 必须在编码之后追加

这是本次唯一新写的密码学代码（`src/ice.cc` 的 `EncodeProtected` / `VerifyProtected`），原因是两者都覆盖
**已编码报文的前缀**，而且长度字段要按"已经包含自己"来修补：

1. `MESSAGE-INTEGRITY`：把长度字段改成含 MI 的长度 → 对到 MI 之前的字节做 HMAC-SHA1 → 追加 MI。
2. `FINGERPRINT`：长度字段改成含 FP 的长度 → CRC32 前 20 字节前缀 → XOR `0x5354554E` → 追加 FP。

所以 `stun::Message::Encode()` 给不出带这两个属性的报文：它不知道"后面还要加什么"。校验侧对称——先扫一遍
属性表记住 MI/FP 的**字节偏移**，再各自修补长度、计算前缀（`ScanAttributes`）。顺序上也刻意先验 FP 再验 MI：
FP 便宜，而且它能第一时间抓住截断或错投。

SHA-1 从 `src/websocket.cc` 抽到 `src/sha1_internal.h`（`detail::Sha1` + 新增 `detail::HmacSha1`），
WebSocket 的握手和 ICE 的 MI 共用一份实现，不再各写一遍。

### 一个 `stun::Message::Set` 的坑：零长度属性会被吞掉

第一次跑通双 agent 对连时，受控侧的 `connected()` 永远是 false，而控制侧一切正常：检查通了、答复也回来了，
就是提名没生效。根因在 `stun::Message::Set(type, value)`——它约定"空值 = 删除该属性"，于是
`USE-CANDIDATE`（按 RFC 8445 就是零长度属性）在编码时被静默丢掉，受控侧压根看不到提名。

修法是把这个语义拆开：**具名 setter 保留"空即删除"**（`SetSoftware("")` 的含义是"别带这个属性"），
新增 `Message::SetRawAttribute(type, value)` 原样追加，**包括空值**。这类"编码器有自己的小规则，而协议恰好
用到规则边界"的 bug 用类型系统抓不到，只能靠"两台真 agent 对连"的用例抓——这也是为什么 §17.32 之后
`stun::` 必须有一个能跑在真 socket 上的端到端用例。

### 固定到单个地址的 socket 只采一个候选

`uv_interface_addresses` 给出的是整机的地址表，但 socket 绑在 `127.0.0.1:P` 上时它**只能**从那个地址发包。
把这台机器的其它地址也变成候选，等于往检查列表里塞必然失败项，白花 Ta 节奏和 RTO。所以
`GatherHostCandidates()` 先看 `bind` 是不是通配（`0.0.0.0` / `::`）：通配才采全集，否则只留与 bind 同地址
的那一个。`include_loopback` 单独一个开关也是同一个理由——回环候选在跨机部署里是错的路径，而且它的
priority 最高，会赢掉排序。

### 节奏、退避、角色、提名、存活

- **Ta 节奏**：每对检查之间 `SleepFor(ta)`（默认 20ms）。把 20 对候选一次性砸出去，在 NAT 眼里和攻击没有区别。
- **RTO 退避**：每次超时把等待翻倍，上限 3s。上限是必须的——`attempts(6) × RTO(250ms)` 若不封顶，一对坏候选
  能耗掉半分钟，而候选表可能有十几对。
- **角色冲突**（RFC 8445 §7.3.1.1）：双方都是 controlling 时比 64 位 tiebreaker，大的那个保持 controlling，
  另一个翻成 controlled 并计 `role_conflicts`。翻完之后不再发提名，改为等对方提名——这条分支不写，表现为
  "两台都以为自己提名成功，但对端不认"。
- **提名**：控制侧对第一个成功的 pair 再发一次带 `USE-CANDIDATE` 的检查，收到答复才算选定；受控侧只在收到
  `USE-CANDIDATE` 时选定，并通过 `Channel<SelectedPair> nominated` 交给 `Connect()`。受控侧的 `Connect()`
  因此是"等提名"，而不是"自己发检查"。
- **peer-reflexive**：控制侧收到答复时比较 `XOR-MAPPED-ADDRESS` 与预期地址，不一致计 `peer_reflexive`；
  受控侧从入站检查的**源地址**学习候选（`EnsureRemoteCandidate`），所以"对端候选表还没同步过来"也能通。
- **consent freshness**（§11）：连上之后每 5s 带 MI 发一次检查，连续 3 次无答复就 `Disconnect()`：`connected`
  变 false、`selected_pair()` 清空、数据队列关闭（挂着的 `Receive()` 拿 `UV_EOF`）。一次丢包是正常的，
  连着三次（且每次都重传过）就是路径没了——这个判断必须由库做，业务层没有足够信息区分"安静"和"断了"。
  `Disconnect()` 关掉的队列在下次 `Select()` 时重建，所以 consent 失败之后重新 `Connect()` 不会永久失聪。

### 没有做的事

- **不做信令**：ufrag/password/候选怎么送到对端是业务（`signaling::`）。`Agent` 只保证
  "`local_candidates()` + 两个凭据"是一份完整的、可以原样传出去的描述。
- **不做 TURN**：`kRelay` 只是给未来的 `turn::` 留了位置，现在没有任何代码会产出它。对称 NAT 的兜底
  必须靠中继，但那是"租端口"的服务，不是传输装饰器（§18 同条）。
- **不做 trickle / ICE restart / SDP**：增量候选 = 再调一次 `AddRemoteCandidate()`（本来就支持），
  restart = 换凭据重建 agent；SDP 的 `candidate:` 行是文本格式，属于信令层。
- **不做双栈单 agent**：见上文，两台 agent 才对。

## 17.36 `signaling::`：先把"哪一条"说清楚，再谈业务

`stun::`/`ice::` 回答"路在哪"，但两端在能说话之前还得先解决三件事：**我是谁**、**我上一条收到了第几条**、
**这条指令是不是刚才那条的重发**。这三件事的形状是固定的（帧、序号、确认、去重、补发、迁移、关停），所以
它们进库；身份怎么签发、目录里有什么、P2P 允不允许，是业务，所以只留接口（`docs/PLAN-SIGNALING.md`）。

### 帧头里的 `body_len` 不是冗余

```
 varint(总长) │ ver 1B │ type 1B │ flags 1B │ rsvd 1B │ seq u32 │ ack u32 │ request_id u32 │ body_len u32 │ body
              └──────────────────────────── 20 字节固定头 ─────────────────────────────────────────────┘
```

`varint(总长)` 与 `body_len` 描述的是同一个数（`varint == 20 + body_len`），看上去冗余，但它把
"长度前缀"从**信任输入**变成**可校验输入**：解一侧先读 varint 我们知道整帧多长，读到头再核对
`body_len`，一个字节的偏差立刻是 `UV_EPROTO`。少了这一步，错位之后 TLV 会把随机字节读成"看起来合理"
的 tag/len/value，最后表现为"偶发的业务错误"而不是"协议错误"——这正是最难查的那类问题。

同一层还有两个决定：`max_message_bytes`（默认 64 KiB）在**收全之前**就判断（先看长度前缀），超限即
`UV_EMSGSIZE` 并关连接，不给对端一个"先让我把 4 MiB 灌进来"的机会；`DecodeFrame` 返回 `UV_EAGAIN` 表示
"还没收全"而不是错误，所以 `FrameReader` 能把半帧留在缓冲里等下一块。

### `seq`/`ack` 不是重传，服务端方向也不是 per-connection

这一条是整个设计的地基，写在头文件注释里，因为它一旦理解错，后面每个决定都会跟着错：

- 底下是 TCP（或 TLS、或 KCP），**丢包和重排不是这一层的问题**；
- `seq` 的用处只有三个：重连续传的基线、去重的锚点、目录增量的位点；
- 因此服务端方向的 `seq` 必须是 **per-`ClientId` 一条流**。按连接编号的话，重连一次 `last_server_seq`
  就永远对不上：要么整条队列重发（客户端看到重复），要么整条丢掉（消息丢了）。`ClientSlot` 挂在
  `std::map<ClientId, ClientSlot>` 上、永不自动删除，就是为了这个"跨连接连续"。

`SeqAfter(a, b) = int32_t(a - b) > 0`：u32 会回绕，`a > b` 在回绕点上是错的，而两个 seq 的差距永远远小于
2^31，所以差值的符号位就是答案。

**节点名是 seq 空间的名字。** `hello` 与 `hello_ok` 都带 `node`：客户端发现节点变了就把 `last_server_seq`
归零，服务端看到 `hello.node != 自己的 node` 就忽略 `last_server_seq`、从队列头补。没有这一条，迁移之后
两边对"第几条"的理解会永久错位——而错位比丢一条消息难查得多。

**补发基线要夹。** `after = min(last_server_seq, next_seq - 1)`：客户端说"我收到第 1000 条"而服务端只发到
第 3 条时，不夹的话整个队列会被当成"已经确认"清掉。

### 一份队列，两种解释

```
       在线：pending = 已分配 seq、还没被 ack 的在途消息
       离线：pending = 待补发（原 seq、原字节、原 flags）
```

同一份数据不需要两套结构，只需要两个读法。ack 到达就 `pop_front` 掉 `seq <= last_ack`；`Enqueue` 超过
`offline_queue`（默认 1024）时丢最旧的**非 control** 条目并 `stats.offline_dropped++`——control（心跳应答、
`policy`、`bye`）是"控制面"，不能被数据挤掉；补发时丢弃超 `offline_ttl`（默认 600s）的条目，因为过期的
指令比没有指令更危险。

### 出帧单写者，关停要"体面"

所有出帧——应答、推送、补发、`bye`——都进一个 `Channel<Outgoing>`，由一个 `RunWriter` 协程独占写。
这样"seq 顺序 == 线序"是结构性成立的，也不会有两个协程把半帧交错写进同一条流。队列满（64）意味着
**对端不读**，这时等它只会把整个节点拖死，所以直接关连接。读循环决定连接寿命；它退出后关掉队列，
写循环把剩下的帧（多半就是那个 `bye`）刷完再退——但排空有宽限期（`shutdown_grace`），对端彻底不读时
由看门狗取消，不让一条死连接永久占着会话。

服务端关停分两段：`Shutdown()` 先给每个会话发 `bye{kShutdown}`，再逐个 `WaitClosed` 等它自己把 bye
刷上线并关连接，宽限期剩下的才交给 `StreamServer` 强制关闭；`Close()` 是"立刻掐断"，用于进程退出和测试
收尾。把"体面"和"立刻"分成两个入口，比给一个函数加 bool 更清楚。

### 业务错误与传输错误是两件事

`Status` 走 `error` 消息，**连接不断**（1001 客户端未知、1002 票据被拒、2001/2002 资源、3001–3003 P2P、
4001 重复、4002 超时、4003 未握手、4004 需要重新对齐、4005 版本、4006 配额、4007 不支持）；`ByeReason`
才是"这条连接为什么结束"（正常/关停/迁移/被踢/协议错/空闲超时），收到即关。两者分开的好处是客户端
能把"这条消息被拒绝"和"我要重连"分开处理——混在一起，客户端只能一律重连。

`Service::Handle` 返回 `nullopt`（或 `Result` 错误）时统一回 `error{kUnsupported}` 并计 `malformed`：
"这条消息处理不了"对客户端的语义是一样的，内部细节不外泄。**会话内消息串行处理**（handler 在读循环里
被 `co_await`），要并行是业务自己 `Spawn`——库不替业务决定并发度，因为乱序执行会破坏"同一客户端的指令
按序生效"这个隐含约定。

### 本地 `Close()` 必须唤醒停着的 `Read()`（这一版真正修掉的库 bug）

`Session` 第一次跑就关不掉：读循环停在 `reader.Read()` 里，`sessions_closed` 永远是 0。根因是 libuv 的
一条不对称语义——`uv_close()` 会把**写、shutdown、connect** 的请求以 `UV_ECANCELED` 回调，但**读只是
静默停止**，读回调永远不会被调用。于是"我自己关掉这条连接"之后，停在那次读上的协程没有任何事件能唤醒它，
只能等 loop 整个停掉。

修法是把"关掉"变成和 `Drain()` 一样的事件：`detail::StreamFailReadWaiters(core)` 在
`TcpCore::OnClosed()`/`PipeCore::OnClosed()` 里以 `UV_EOF` 唤醒停着的读，`StreamReadStop()` 顺手清空
`read_callback`（一次 `Read()` 只收一块，收完就不该再有人被回调）。这条不是 `signaling::` 的私事：
任何"我自己决定断开"的代码都会踩它，所以回归用例放在 `stream` 组
（`read_fails_when_the_stream_closes_underneath_it`），而不是信令组。

### 帧里不能只存 `this`

ASan 抓到过一次 `heap-use-after-free`，栈顶是 `SessionImpl::Finish`：成员协程 `Run()` 的帧里只有 `this`，
一旦上层 handler（`StreamServer` 的 handler 任务）先被 `Close()` 拆掉，读/写循环的收尾就会踩到已经释放的
impl。规则和 §17.33 一样——**协程帧必须自己持有它要用的对象的所有权**：`Run()` 的帧里放一个
`shared_ptr<SessionImpl>`，`SessionFactory::Run` 按值收 `Session`，`RunWriter` 收
`shared_ptr<Channel<Outgoing>>` 而不是裸指针（重连时换队列也不会悬空）。

### 别让"传出去的回调"和"自己的成员"把对象钉住

同一版里 ASan 又抓到两处引用计数问题，形状都是"多了一个不该有的强引用"，但一个表现为**提前释放**、
一个表现为**永不释放**：

- **提前释放**：写循环的完成回调写成 `[impl = shared_from_this()]`。`Run()` 的帧里已经有 `self` 覆盖整条
  写循环，这个 `std::function` 参数再持一个强引用，就让 impl 的计数在写循环收尾时多减一次，门面对象还活着、
  它指向的 impl 已经没了（`~Session` 上 `heap-use-after-free`）。改成 `[this]`：帧活着，`this` 就有效；
  回调只碰 `server->stats`。
- **永不释放**：`StreamServer` 是 `ServerImpl` 的成员，监听回调又存在 `StreamServer` 里，回调却捕获
  `shared_ptr<ServerImpl>`——正好成环，`Server` 一析构整份 impl（连同会话、队列、依赖）永远活着。改成捕获
  `weak_ptr`，接入时 `lock()`：锁不到说明服务端已在收尾，直接关掉新连接。

两条合起来是一条经验规则：**协程帧必须持有它要用的东西；而交给"比自己活得更久的结构"的回调，必须只持
弱引用。** 前者对应 §17.33 的"帧里不能只存 `this`"，后者是它的镜像——判断标准是"谁的生命周期更长"，
而不是"哪个写起来更顺手"。

### 五个接口，一个都不给默认值

`ClientStore`（身份，按设备回归）、`RoutingStore`（谁在哪个节点，TTL 自带过期——节点崩了不会有人替你
`Remove`）、`AuthVerifier`（**没有默认实现**，缺了它就是 `UV_ENOTSUP`：一个"默认放行"的鉴权器迟早会
被留在生产里）、`IdGenerator`（雪花：41+10+12，时钟回拨沿用上一毫秒、序列用满就等到时钟追上，绝不倒退
——倒退的 ID 会让"按 ID 排序 = 按创建排序"这条假设失效）、`TicketSigner`（`HmacTicketSigner` 的票据
是 `base64url(payload).base64url(HMAC-SHA256)`，`kid` 支持换钥，比对用 `CRYPTO_memcmp`）。
内存实现放在头文件里，单机与测试开箱可用；集群后端由使用者注入。

### 没有做的事

- **3.28 时不做目录/查询/协商三条业务线**：当时它们的形状还没定。现在**目录同步**已经落地并进了库
  （3.29，§17.37）——它的形状是"位点 + 重放窗口 + 租期 + 幂等状态更新"，与 `signaling::` 的 seq/ack
  是同一类问题；而**查询/协商**（3.30/3.31）的形状是"打分 + 票据 + 推送 + 转发"，仍然是业务，留接口。
- **不做集群运维面**（节点注册、健康、再平衡，3.32）：它是"哪个节点活着"的问题，属于调度系统。
- **不做 `seq` 级的重传**：重传是底下传输的事；在这里重传等于把 TCP 的活重做一遍，还会放大延迟。
- **不做 `Channel` 式的多路复用**：一条连接上不做多流（那是 QUIC 的形状，§17.10.8）；需要多流就开多条连接，
  或者上 QUIC。
- **不做 TLS 之外的鉴权框架**：token 怎么签发是 `AuthVerifier` 的实现细节；库只保证"没有它就不放行"。

## 17.37 `signaling::CatalogService`：一份会长会缩的目录，怎么同步

`signaling::` 管的是"这一条是不是刚才那条"，但目录不是一条条消息，而是一份**状态**：节点上线要报块、
下线要撤块、崩了要让它的块自然过期、断线重连要接着说而不是从头说。形状定下来之后它和 seq/ack 是同一类
问题（位点、幂等、全量兜底、租期、限流），所以进库；副本表放外面，因为"存哪"是部署决定
（`CatalogStore` 四个方法：`Upsert`/`Erase`/`EraseOwner`/`Lookup`，加 `Count`/`CountOwner`/`EraseExpired`）。

### `file_id` 是字符串，`block_id` 是块索引

这两个字段定义错，目录/查询/协商/缓存四处会一起歪，所以它们是**协议的一部分**而不是使用建议：

- **`file_id` 是从 URL 去掉前缀/query/fragment 后的唯一资源字符串**，不是 `u64`。用整型 id 要么多一张
  外部映射表（每次查目录多一跳），要么走哈希（引入碰撞语义，而且 URL 一改历史缓存全废）。零映射的做法
  就是拿规范化 URL 本身当 ID；库只搬字节、按字节比较相等，规范化规则是业务的事。
- **`block_id` 是块索引（第 0 块、第 1 块…），不是字节偏移**。按 8 MiB 一块算，`2^32` 块 = 32 PiB 单文件
  上限；换块大小只是乘法变了，不用重编号。"我有哪些块"用位图按 index 直接建，增量也天然对齐。
  `(file_id, block_id)` 唯一确定一块，`size` 是**这一块**的字节数（尾块可以更小）。

`epoch` 是这两个字段的"量纲"：块大小一变就换纪元。老客户端带着旧纪元发增量会被要求重新全量——否则目录里
会出现"第 3 块是 8 MiB 还是 4 MiB"这种无法解释的行。续租也校验纪元：给一条 `block_id` 语义已经变了的行为
续租，等于把错误钉在目录里。

### 位点：三种情况，一个整数字段

`catalog_delta` 带 `base_seq`（"我这批变更基于服务端已确认到哪一条"）和 `seq`（我这批的编号）。服务端只有
三个分支：正好接上（应用）、已经应用过（吞掉，回同一个位点）、接不上（回 `error{kResyncRequired}`，
客户端改发全量）。这就是"断点续同步"的全部——不需要协商版本、不需要比对摘要，客户端也不用自己处理
"我该发增量还是全量"，`CatalogClient::FlushAll` 收到 `kResyncRequired` 会自动改发 snapshot。

**去重的身份是 `(seq, 批次指纹)`，不是一个 `seq`。** 只用 seq 会把两种完全不同的情况混成一种：

1. 同一条批次断线重发（同 seq、同内容）——该吞掉，副作用不能执行第二次；
2. 另一个客户端实例/进程从位点 0 重新开始，恰好也用 seq 1（同 seq、内容不同）——**必须**要求它全量，
   否则它的一堆块会被误判成"已经同步过"然后静默丢失。

指纹取整条 body 的 CRC32（已经把 ops 的内容算进去了）。代价是一个 4 字节字段和一个 CRC，换来"重发"与
"撞车"可区分——这是重放窗口能安全存在的前提。

### 整批全应用或全拒

先做静态校验（`max_ops`、`max_entries`、`max_file_id_bytes`、`hash ≤ 64`、`size ≤ block_bytes`、纪元、
`seq != 0`、`kDel` 必须有 `file_id`），任何一条不合法就**整批拒绝**，一条都不落库。半批写入会让目录进入
一个谁也没声明过的状态，之后所有查询都在这个错误状态上做决策；而"整批拒绝 + 待发队列原样保留"让客户端
修好数据重发一次就恢复，且这一步是幂等的。

`size > block_bytes` 单独值得说：一块不可能比块大小还大，这是"客户端和我在不同的块大小上"的**硬信号**，
不是"这条数据有点怪"。记进目录等于把两套量纲混在一张表里。

### 租期：服务端单调时钟 + 读时过期

`expires_ms` 用 `MonotonicNanos()/1e6`，不用墙上时钟：NTP 拨一下不该让整个集群的副本同时过期或永不过期。
租期从**服务端收到**起算，不信客户端的时间——一个时钟快一小时的设备可以让自己的租期永远合法。

过期是**读时行为**：`Lookup` 自己过滤过期行，`EraseExpired`/`Sweep` 只回收内存。这条契约写在
`CatalogStore` 的注释里，因为反过来（依赖清扫）意味着"清扫循环一停，死副本就会被派给客户端"，而清扫是
可以因为任何原因停的（限流、GC、运维手动关）。`SweepLoop` 只是内存优化，不是正确性依赖。

租期还有两道夹子：客户端不写租期时用 `default_lease_s`，写了也不许超过 `max_lease_s`（默认 300 / 3600 秒）。
不能让一个客户端靠一个巨大的租期把自己钉在目录里。

### 续租走 `catalog_status`，不推位点

`catalog_status`（客户端→服务端）只改可用性/续租/标损坏，资源本身不变。它**不占位点**，这是关键：
如果续租也编成 `kMod` 增量，一次位点错位（换节点、断线太久）就会让一串续租全部回 `kResyncRequired`，
把"轻量续租"变成"动辄全量重传"。`catalog_status` 幂等、不推位点、重发无副作用，且在服务端是"找不到这一行
就跳过"（记 `status_unknown`）而不是报错——否则一条刚被清掉的过期条目会让客户端的续租循环整轮失败。

服务端→客户端的 `catalog_status` 是位点确认（`applied_seq`），同一个消息类型两个方向，`entries` 通常为空。

### 限流按 ClientId，不是按连接

一个进程本地扫一遍目录就能把服务端打满，所以每个 `ClientId` 一个 `TokenBucket`（默认 32/s、突发 64）；
`catalog_snapshot`/`catalog_status` 按 `1 + entries/256` 计费——控制消息的代价应该跟它携带的工作量走。
超限回 `error{kQuotaExceeded}`，客户端的待发队列原样保留（被限流不代表数据错了），退避后重发即可。
按连接限流是错的：换条连接就是新配额，等于没限。

### 会话关闭即清，不留到租期

`ServerOptions::on_session_closed`（`ClosedSession{client, session, user, ready}`）在会话收尾后同步回调：
读循环已退出、写队列已关、slot 已清。把 `CatalogService::DropOwner` 挂在这里，客户端进程崩掉时它的块立刻
消失，不用等最长一小时的租期。

**不做的部分**：查询/打分/票据/推送是 3.30（`QueryService`），协商与策略是 3.31；本节的边界是"目录怎么
同步"，不是"目录怎么被用来做决策"。

### 客户端是一份本地镜像 + 一个待发队列

`CatalogClient::Set`/`Erase`/`Touch` 只改本地镜像并记待发，`Flush`/`FlushAll` 才走网络。三条规则保证
"调用方随时可以改，不需要等"：

- `pending_` 是 `map<Key, CatalogOp>`：`add` 被 `del` 抵消、`add` 不被降级成 `mod`（否则新增会在服务端
  变成"改一行不存在的行"→ `status_unknown`）。
- 每次 `Flush` 先**快照**这一批的 key 与 op，确认后只删除"仍然是这一份"的条目（`SameOp`）——await 期间
  调用方可能又改了同一个 key，那个新版本还没被确认，不能连带删掉。
- 全量成功后 `pending_`/`touches_` 清空、`sync_seq_ = 0`：服务端在全量之后也把位点归零，两边一起从 0 起算。

`RenewLoop(interval)` 就是"`Touch` 全部 + `FlushAll`"，而 `FlushAll` 遇 `kResyncRequired` 自动全量，
所以一个长期在线的节点只需要一条循环。

### 用例怎么钉住这些

13 条用例（`tests/test_signaling_catalog.cc`）：三消息逐字节往返（含嵌套条目与 `kDel` 的默认字段）、
位点推进与 `applied_seq`、同批重发不重复执行、滑窗外的 `base_seq` 要求全量且一条不落库、新实例身份撞车时
自动改发 snapshot（旧条目被整批替换）、租期按注入的假时钟到期后 `Lookup` 查不到而 `Sweep` 才回收、
`Touch` 续租改状态且不占位点、超块大小整批拒绝、纪元不符两级拒绝、限流不丢批次、会话关闭 `DropOwner`、
按块删除只删那一行。

## 17.38 `p2p::Socket`：为什么一个端口只能有一个接收泵，以及谁来分派

P2P 节点的第一性问题不是"用哪个协议"，而是"我有几个端口"。答案是一个：**NAT 的映射是按本地端口算的**，
公网 `IP:port` 是这个本地端口 × 这个目的地算出来的。于是：

- 另起一个 socket 去问 STUN"我长什么样"，得到的答案是**另一个端口**的映射，对数据面毫无意义；
- 用 `nat::Pmp` 自带的 socket 去开映射，网关映射的是一个没人在听的端口，严格实现还会按源端口校验并拒；
- 而 libuv 里一个 `uv_udp_t` **只能有一个 `RecvStart`**，第二个调用者拿到 `UV_EALREADY`。

所以"共用 socket"不可能靠各子系统各自注册回调实现，必须有一个分发点：`p2p::Socket` 拥有唯一的 socket 与
唯一的接收回调，按载荷形状分派。

### 分派规则与顺序

1. **STUN：magic cookie 在固定偏移**（`bytes[4..7] == 0x2112A442`）。放在第一位是刻意的——过滤行为探测
   **就是**要收到来自别的源地址的应答，所以这条分支绝不能按"谁发的"过滤。
2. **NAT-PMP：来自网关 + 版本 0**（`bytes[0] == 0`）。请求 2/12 字节、应答 8/12/16 字节，全都短于 KCP 的
   24 字节头，不存在误判空间；`from == gateway` 这一条把"别人扫你的端口"挡在外面。
3. **KCP：前 4 字节是小端 conv**。查会话表喂 `Feed`；查不到且开了 server 模式、且长度 ≥ 24，才 `Adopt`。
4. 都不认 → `stats().unknown++`。**必须计数**：静默丢弃会让端口扫描、协议错配、上游改包在生产里全部隐身。

### 三个刻意的选择

- **可达性只认映射，不认 srflx。** `NatReport::directly_reachable()` 返回 `mapping.active()`。srflx 只对产生
  它的那个目的地有效（凡不是 endpoint-independent 的 NAT 都这样），拿它当"别人能连进来"的依据，在真实网络
  上会稳定地错。过滤行为的 `kUnknown` 同理：一个地址的服务器测不出过滤，就诚实地报未知。
- **会话所有权在应用。** 会话表只存 `weak_ptr`：应用放下最后一个句柄，槽位就退掉。自己持有会话的 mux 会把
  应用忘掉的流全部泄漏；代价是"应用先撒手、对端还在发"的报文计入 `kcp_rejected`——这正是无会话端口该做的。
  同一条规则也让 `session_count()` 是一个可信的"活着几条"。
- **`AcceptKcp` 在没开 server 模式时立刻 `UV_EINVAL`。** 挂起一个永远等不到东西的协程，是把配置错误伪装成
  "对端没连上来"，是最难查的一类线上问题。

### NAT-PMP 的线格式为什么公开

一份编解码两个调用方：`nat::Pmp`（自带 socket，适合"我只要个映射"）和 `p2p::Socket`（必须用数据端口发）。
所以 `nat.h` 增加 6 个公开函数（`PmpEncodeAddressQuery`/`PmpEncodeMap`/`PmpReplyOpcode`/`IsPmpReply`/
`DecodePmpMapReply`/`DecodePmpAddressReply`），`Pmp` 自己走同一套。`DecodePmpMapReply` 会核对回显的
`internal_port`：不是我们的应答就当 `UV_EPROTO`，而不是当成自己的映射（串包在多出口主机上是真实存在的）。

### 用例怎么证明"共享"这件事

- 一个带 2x2 备用地址的 `stun::Responder` 面前，`DiscoverNat` 必须得到 endpoint independent。如果实现给每个
  探测开一个 socket，三个探测的端口各不相同，结论会退化成 address-and-port dependent——**这个断言就是为抓
  这个 bug 写的**，而且它只在这一处能抓到。
- NAT-PMP 的假网关记录它被要求映射的内部端口，断言它等于 `socket->port()`。
- KCP 的 dial/accept 与双向读写全部走这一个端口；顺带用"撒手即退槽"锁住所有权规则。
- 一个 4 字节垃圾报文必须落进 `unknown`，且 `datagrams == stun + nat + kcp + unknown`。


## 17.39 `signaling::Reachability`：谁有资格说"我这个地址能用"

可达性不是"我的地址是什么"的自述，而是"请把这个地址发给别人"的注册。这两件事的区别决定了谁说的算：

- **客户端知道的**：自己有没有公网地址、本地监听在哪个端口、STUN 测出来的 NAT 行为、NAT-PMP 换来的映射。
- **只有服务端知道的**：这条连接**实际**从哪个 `IP:port` 过来。NAT 的映射在客户端这一侧根本不可见。
- **谁都不能假设的**：测出来的地址对别的目的地是否有效。

所以 `Reachability` 有三种互斥形状，按"能不能直连"排优先级（`kMapped` > `kDirect` > `kNatted`），而且
`observed` 字段**只由服务端填**。客户端的自述永远只是线索；别人真去连的时候，用的是服务端记下的那个地址。

### 形状不对就当场拒绝

一条指向不存在端口的可达性记录，比没有记录更糟：它会让别人去连一个永远打不通的地址，而且失败原因显示在
**别人**那一侧（"连不上"），排查会从错误的一端开始。所以服务端做形状校验：`kDirect`/`kMapped` 必须带
`address`，`kNatted` 至少要有 `local`，端口不能是 0。不合法回 `error{kBadRequest}`。

这条错误**必须带 `kResponse`**：`Client::Request` 是按 `request_id` + `kResponse` 配对的，缺这一位，5 秒的
调用方超时会把"参数写错了"伪装成"网络不通"——最难查的一类现场。同理它**不关连接**：消息不合法不是链路坏了。

### 为什么必须共用那个 UDP 端口

`ClientOptions::shared_socket` 不是性能优化。NAT 的映射是"本地端口 × 目的地"的函数，所以：

- 另一个端口问 STUN，得到的是**另一个端口**的映射，对数据面毫无意义；
- 另一个端口开 NAT-PMP，网关映射的是一个没人在听的端口；
- 于是"我测出我是 endpoint-independent"这句话，对真正的数据面不成立。

一条用例把这个钉死了：KCP 信令 + `shared_socket`，则服务端 `peer_endpoint().port()` 必须等于
`socket->port()`。实现里这个等式一旦破掉（比如 KCP 悄悄自建了 socket），结论会立刻失败，而不是等上线后
"NAT 类型测出来是好的，但打洞永远失败"。

### `Transport` 只是一个开关

会话层（seq/ack/去重/续传/离线队列）与底下是 TCP 还是 KCP 无关，因为两者都满足 `Stream` 契约。所以
`Transport` 只决定两件事：客户端怎么拿到那条 `Stream`（`p2p::Socket::DialKcp` / `KcpStream::Dial` /
`Tcp` + `ConnectTo`），服务端从哪儿 accept（`StreamServer::ListenKcp` / `StreamServer::Listen`）。把它做成
两套协议是最容易的短期选择，也是长期维护成本最高的那种。

### 顺手修掉的一个"升级即断链"

`ParseMessage` 以前对所有类型都先按 TLV 校验体。业务扩展类型（0x80+）带一个非 TLV 的体时，客户端会把一条
**正常的**扩展消息判成线格式损坏并断开连接——而 `Unknown` 的定义恰恰是"本版本不解释、原样带过"。现在只有
建模过的类型才解释体。这类缺陷的形态值得记住：**它不会在发版时暴露，会在对端升级时暴露**。


## 17.40 `signaling::QueryService`：查询不是查找，票据不是凭证

PCDN 的调度面上有一句很容易写错的话："这个块在谁那儿？" 如果只回答"有"，业务拿到的是**地址清单**；它还得
自己判断谁快、谁在线、谁计费、谁已经满载，而这些判断它没有任何数据。所以 `offers` 回答的是另一个问题：
**现在该连谁，按什么顺序，用什么凭据**。

| 字段 | 谁产生 | 业务不用再做的事 |
| --- | --- | --- |
| `score`（0..1e6） | 服务端 `Ranker` | 自己拼启发式、自己解释"为什么这条第一" |
| `rtt_us` | 服务端（心跳/探测） | 自己做 RTT 采样 |
| `lan` / `operator` | 副本 `quality` 约定位 | 自己解析对端网段 |
| `online` | `RoutingStore` | 自己猜在线 |
| `ticket` | `TicketSigner` | 自己防止"查过的才能连"被绕过 |

### 结果码：三档不够，四档才够

"没找到"是最容易把四种完全不同的处境混成一句的答案：

| 码 | 处境 | 业务动作 |
| --- | --- | --- |
| `kResourceNotFound` | 这个 `file_id` 从未被发布过 | 回源 / 404，**不要重试** |
| `kNoReplica` | 文件存在，此刻无副本 | 订阅等推送，或稍后重试 |
| `kSyncing` | 有副本，全在 `kBusy` | 仍给列表（列表是有用的），由业务决定等不等 |
| `kOk` | 有可用候选 | 按序连 |

前两个的区别尤其重要：把它们合成"没找到"，业务会对着一个"全网都没有"的文件做无限重试；把它们分开，回源
与重试才是两个能分别配置的策略。

### 打分器是纯函数，因为"为什么它排第一"必须能被回答

`Ranker::Score(RankInput) -> 0..1e6` 不碰时钟、不碰 I/O、不看全局状态。好处不是洁癖：

- 同一份输入永远同一个分 —— 报表、离线回放、A/B 对比才有意义；
- 单测能逐项钉住每个加分项，而不是"跑一遍看哪个在前面"；
- 换策略只需换一个类，不动 `QueryService` 一行。

`quality` 的位布局是**库给出的参考约定**（`quality_bits::kLan/kMetered/kBusy`，高字节存运营商号），不是协议
强制：业务想把它当"机架号 + 磁盘类型"用，换个 `Ranker` 就行。

### 偏好项改的是曲线形状

`kPreferLowRtt` 最初的实现是"RTT 项 ×2 再封顶 300k"。这条公式有个隐蔽的失效：5ms 与 20ms 两条都撞到
300k 天花板，偏好等于没开。**封顶会把快的那一端压平**——凡是"乘系数再 clamp"的偏好项，都要先问一句"两条
都撞上限时还分得出高下吗"。

现在的写法是换一条曲线：偏好档 450ms 清零、每毫秒罚 1.5k，量程与斜率一起动。用例
`query.preferences_reorder_the_candidates` 钉的是"两条都不在内网时，快慢差距必须被拉大"，而不是"5ms 的
远端反超 20ms 的同机房"——后者在成本模型上是错的：同机房 150k 的加分不该被 15ms 翻掉。**测试断言要写
成策略真正承诺的东西**，否则调公式时会被一个"看起来合理"的断言带偏。

### 票据：一次性只能靠一个原子动作

`TicketRegistry::Consume` 的契约是 `SETNX` 语义：第一次见返回 `true`，之后永远 `false`。不能是
"查 + 删"两步——两个并发的协商请求会同时看到"还没用过"，票据就成了装饰。

两处刻意的设计：

- **有效期由签名自带**（`TicketClaims::expires_unix`），台账只记"用过的字符串"。所以 `Sweep` 清理内存
  **不会**让旧票复活："用过就是用过"不能被 GC 撤销。
- **台账不是 `QueryService` 的成员**。签发在查询侧，兑现（3.33 协商）在另一条业务线上，中间还可能跨节点。
  把两边绑在一个对象里，单机好看，集群就得复制状态。

一轮查询签出的所有票共用一个 `p2p_session_id`（客户端没给就现生成），于是"这次打洞尝试"在服务端是一个
可对账的单元；票据签名失败时整条查询回 `kUnsupported` 而**不是**发一批没票的报价——半成品报价比错误更糟，
它会让业务拿到一堆连不上的地址。

### 订阅的前提是"能看见变化"

推送这件事，难点不在推，在**观察**。原来的 `EraseOwner`/`EraseExpired` 只返回条数，于是最常见的两种
下线（租期到期、节点退出）根本发不出事件——推送只会在"节点自己发 `kDel`"时工作，而那恰恰是最少见的一种。

所以这是一处**有意的破坏性改动**：

```cpp
Task<Result<std::vector<ReplicaRecord>>> EraseOwner(owner, now);
Task<Result<std::vector<ReplicaRecord>>> EraseExpired(now);
```

"删了什么"必须能被观察到，否则接口只够做统计。这条规则的普适形态：**任何删除/过期 API，如果它的结果对
别人是可观察事实，就不能只返回计数**。

三处接线各自解决了不同的噪声问题：

- **`OnSnapshot` 走差分。** 重连时的全量同步若逐条发 `kAdd`，订阅者会收到"全部下线 + 全部上线"。现在
  重合且状态相同不发，状态变了发 `kMod`，新出现发 `kAdd`，消失发 `kDel`。
- **`OnStatus` 每条发 `kMod`。** 在线/负载是订阅者最关心的实时信号，它不改变"有没有"，只改变"好不好"。
- **回调里允许摘自己。** `Notify` 先拷贝观察者列表再遍历，业务可以在回调里 `RemoveObserver`。同步回调里
  改容器是典型的自伤，这一层必须替调用方挡住。

### 推送绝不阻塞目录写

`PostNotify` 用 `UVPP_GO` 起协程投递，目录写在 `Notify` 返回时就结束了。一次慢客户端（或一个大离线队列）
不该让整个目录同步变慢——目录是**所有**节点的共享写路径，它的延迟会被乘上节点数。

投递失败或不在线计入 `notify_dropped`；`seq` 按 `(订阅者, 块)` 递增，客户端用 `NotifyFilter` 去重。断线重连
后重复推送是**必然**的（离线队列补发 + 服务端不知道你收到了哪条），所以去重必须在客户端、且必须按"块 + 序号"
而不是整条消息——两块内容完全可能一模一样。

订阅是**租约**不是注册：默认 300s、上限 3600s，`SweepSubscriptions` 惰性清理。客户端崩了，服务端不能永远
替它保留兴趣；这也是"订阅上限 256"之外的第二道资源边界。

### `ServiceChain`：一个槽位是部署形状，不是代码形状

`ServerDependencies::service` 只有一个指针。于是"目录 + 查询 + 协商"要么互相继承，要么由一个上帝类转发，
两种都会在第四个服务出现时崩掉。`ServiceChain` 把 N 个服务串起来：**顺序即优先级**，返回 `false` 表示
"不是我处理的"继续往下，返回错误立即上抛。部署形状（一个槽位）不该决定代码形状。

### 一个副作用：`kNotify` 从"扩展类型"变成了"建模类型"

协议早就留了扩展区间（0x80+），但测试里曾把 `kNotify`（16）当通用载荷载体用。3.32 给 `notify` 建了模型
（`Notify{file_id, block_id, event, owner, seq, state}`），那条用例随之失效，改用协议约定的 `0x90`。
教训很短：**别临时借用自己将来要建模的类型号**。

## 17.41 `signaling::NegotiationService`：中间人要管的三件事

打洞的两个端点通常都没法"自己协商"：它们的地址是 NAT 后面临时分配的，谁先说话、谁等谁、
等多久，只有中间人知道。这个服务因此要管三件事——**转发、守时、给退路**，而每一件都有一个
"看起来能省、实际会出人命"的省法。

### 转发：改写是语义的一部分，不是顺手

服务端把 `negotiate` 转给对端时，必须同时做三件事：

| 字段 | 转发时改成 | 不改会怎样 |
| --- | --- | --- |
| `neg_id` | 服务端新生成（16 hex） | 两端各自编 id，回答对不上号，只能靠 `p2p_session_id` 猜 |
| `peer` | 发起方 | 对端看到的 `peer` 是自己，回报错也找不到人 |
| `ticket` | **清空** | 票据是"发起方与服务端之间"的凭证，转发出去等于给对端一张可重放的串 |

`body` 是**不透明载荷**（ICE 候选 / 私有握手），库不定义它的线格式——这一条与"不做 SDP /
trickle-ICE 线格式"的边界是一致的：一旦库开始解释候选，就得跟着浏览器规范走，而这个库的
用户是要自己做私有握手的 PCDN 节点。

### 守时：超时是一条正常路径，不是异常分支

协商的结论可能十秒后才到，而调用方在 `co_await` 一条应答。所以：

- 服务端为每条挂起项起一条自由协程 `ExpireLater(self, neg_id, timeout)`，
  `SleepFor` 醒来后调 `ExpirePending(neg_id)`：清挂起项、`timed_out++`、给发起方
  `kTimeout` + 兜底地址、同时给对端一条 `negotiate_cancel{reason=kTimeout}`
  （对端不该继续为一轮已经结束的协商准备候选）。
- 与正常回答**共用同一段代答代码**：两条路径的副作用必须一致，否则"超时后的迟到回答"和
  "正常回答"会走出两套行为。
- 迟到的回答只计 `stale_answers` 并**静默丢弃**。回答是单向消息——回一条错误只会在对端
  制造一个它无法处理的收件箱事件（它没有对应的 `Request` 在等）。

### 给退路：`kRelay` / `kOrigin` 必须带地址

`FallbackFor` 先看 `PolicyDocument::relay`（业务配的中继），再看 `Deps::origin(file_id)`
（回源）。两者都没有就返回 `kNone`。这条规则在**编解码层**也有回响：`negotiate_answer` 声明了
`fallback_kind != kNone` 却没给地址，直接 `UV_EPROTO`——静默按"没有兜底"处理，会让调用方在
一个 invalid endpoint 上发起连接，失败原因显示在最难查的那一侧。

### 预校验的顺序是有理由的

```
限速（令牌桶）→ 策略（allow_p2p / 配额 / 阻断）→ 票据（验签 + 逐字段 + 一次性兑现）→ 在线 → 配额
```

票据是一次性的：先扣配额再验票，"配额满"就会**烧掉**一张票，用户下次带着同一张票来会被判
重放。所以票据排在配额之前。反过来，策略排在票据之前是"别让被禁的人浪费一次验签"。

预校验失败一律**当场回 `kXxx`**，绝不转发：被骚扰的会是那个无辜的对端，而且它收到的是一条
它无法处理的协商（它没有任何挂起项可以配对）。

### 代答 API：`Reply` / `DeliverReply`

```cpp
co_await session->Reply(request_id, message, flags);        // 会话内
co_await server->DeliverReply(client, request_id, msg, flags);  // 跨会话
```

信封带 `kResponse` + `request_id`，客户端 `Request()` 据此配对。**没有它们，异步结论就只能
退化成超时**——这是这一版唯一新增的协议能力，也是最容易被"以后再说"掉的一条。

### 撤回：两个方向都要有结论

| 谁撤回 | 要做的两件事 |
| --- | --- |
| 发起方 | 给对端 `negotiate_cancel`（单向）+ `DeliverReply` 结束**自己**那条挂起的 `Negotiate()` |
| 对端 | `DeliverReply` 结束发起方那条请求（对端自己没有挂起项） |

第二列里"结束自己那条"最容易被漏。漏了会怎样：`Cancel()` 拿到 `kCancelled`，而同一个客户端的
`Negotiate()` 一路挂到超时——**同一个客户端对同一次尝试看到两个互相矛盾的结果**。这种不一致在
生产里表现为"偶发超时"，而且只在用户手快撤回时出现。

`Cancel` 本身是一条 `Request`，服务端**必须**应答（`negotiate_answer{status=kCancelled}`），
哪怕挂起项已经没了（那时回"没有挂起项"的 `kCancelled`，语义上仍是"现在没有这轮协商"）。

### 策略：告诉，而不是掐线

`PolicyService` 只做两件事：拉（`kPolicy` 请求 → `Unknown{kPolicy, PackPolicy(...)}`）和推
（`Push` / `Block` / `Unblock`）。**它不关连接**：阻断的语义是"P2P 行为被停"，掐掉信令连接会让
这个客户端连心跳、订阅、策略更新都收不到——它连"我被封了"都学不到，只会不停重连。

强制拒绝发生在 `NegotiationService`（`Precheck` 共享同一个 `PolicyStore`）。两层分工：
服务端拒绝是**执行**，下发是**通知**；只有执行没有通知，客户端会一直重试一个注定被拒的对端。

`kPolicy` 在协议里仍是不透明字节（`Server::Migrate` 已经往里写 `tags::kPolicy` 当
`reconnect_to`），所以 `PolicyDocument` 复用同一套 TLV map：未知 tag 原样保留，加字段不打断
老客户端。

### 两个踩过的坑（值一份记录）

**一、别把非平凡对象按值穿过协程边界。** `PolicyStore::Set(client, PolicyDocument policy)`
一开始是按值的。症状：测试里第二次 `Set` 之后 `free(): invalid pointer`，ASan 指向
`PolicyDocument::~PolicyDocument`，而那块内存"1488 字节在一个 1624 字节的已释放区域里"——
那个区域是**调用方协程的帧**。GCC 11 会把"按值参数"和调用点附近的临时对象折叠/搬运，帧里的
`std::string`（SSO 小字符串）指针因此指向已经销毁的那一边。定论：**接口改成
`const PolicyDocument&`**，实现需要跨挂起持有副本时自己拷。

**二、协程里别用嵌套花括号声明带析构的局部对象。** 同一条用例里，`{ PolicyDocument d; ... }`
这种写法也会让 GCC 11 把对象复制到帧里另一处再析构（SSO 指针留在旧位置）。把局部对象提到函数
顶层（单作用域）就没有了。两条都不是库的语义问题，但都会让"新写的一条用例"变成一场三小时的
排查——所以写进这里。

## 17.42 `signaling::OpsService` 与 `ServiceReply`：运维数据走协议，业务结论要三态

### 17.42.1 一个真 bug：`optional<Message>` 表达不了"我收下了，稍后回"

`Service::Handle` 从 3.28 起返回 `optional<Message>`。这个类型只有两个状态，而业务线实际上有
三种结论：

| 业务线的意思 | 3.33 的表达 | 核心的理解 | 后果 |
| --- | --- | --- | --- |
| 这条不是我的 | `nullopt` | 回 `error{kUnsupported}` | 正确 |
| 这是我的答复 | `Message` | 回这条（加 `kResponse` + `request_id`） | 正确 |
| 我收下了，答复稍后到 | **也只能 `nullopt`** | 回 `error{kUnsupported}` | **错** |

协商就是第三行：`NegotiationService::OnNegotiate` 转发成功后 `co_return nullopt`，等对端回答或
超时再 `DeliverReply`。于是那条**成功的**协商请求会被核心补一个 `kUnsupported`，而客户端
`Request()` 的配对逻辑是"谁的 `request_id` 先到谁赢"——发起方拿到的是假失败，真正的答复后到、
被塞进收件箱当成推送。3.30 的协商用例在 3.33 交付时全绿，是因为那个补发的 `error` 恰好**没带
`kResponse`**，`Request()` 不认识它、直接忽略；这个巧合同时制造了第二个 bug（见下），
所以两个 bug 互相掩盖了整整两版。

第二个 bug 在 `SessionImpl::OnService`：`SendError(Status::kUnsupported, ...)` 不带 `kResponse`。
于是"这个节点没装这条业务线"对调用方来说**不是**一个可立即处理的调用错误，而是"等满
`request_timeout`（默认 10s）再说"。运维排障时这条会被读成"网络不通"，而真相是一个装配错误。

修法是让类型表达三态（而不是加一个 `bool handled` 参数——那种"两态 + 一个标志位"的写法在
第一个新业务线上就会被误用）：

```cpp
struct ServiceReply {
  std::optional<Message> message;
  bool deferred = false;
  static ServiceReply Ignored();  static ServiceReply Of(Message);  static ServiceReply Deferred();
};
```

核心侧只有三条分支：`deferred` → 什么都不发；`message` → 发（`kResponse` + 原 `request_id`）；
空 → `SendErrorResponse(kUnsupported)`（**带** `kResponse`）。`ServiceChain` 只在 `Ignored()`
时继续问下一条：`Of`/`Deferred` 都是终局，否则同一条请求可能被两条业务线各答一次——那会让
"一条请求一个副作用"的保证破产。

库内 5 条业务线（catalog / query / negotiate / policy / ops）全部迁移。为了让内部处理器不必
改签名（`OnDelta`/`OnQuery` 这类有 3~6 个返回点，改签名只会制造 diff），加了一个内部助手
`src/signaling_internal.h::AsServiceReply(Result<optional<Message>>)`：**协议边界只有一个**，
就是 `Handle`，三态只在这一层表达。

回归用例（`tests/test_signaling_ops.cc` 的 `service.tri_state_reply_is_honoured`）用一条"收下
就 `Deferred()`、20ms 后 `DeliverReply`"的业务线钉住两件事：拿到的是业务自己的答复（且 20ms
之内收件箱里没有任何东西）、`Ignored()` 的类型在 1 秒内失败（而不是 10 秒）。时间断言是刻意的：
只断言"结果对"的话，把 `Deferred` 改回 `Ignored` 仍然可能因为"答复先到"而偶尔通过。

### 17.42.2 运维数据走协议，不走旁路

`stats` 类型从 3.28 就占着号（15），一直没有结构体。这一版补上，并且刻意让它走**同一条通道**：

* 与 `query`/`negotiate` 同一套鉴权、同一套限流、同一套 `request_id` 语义——"客户端库看着健康、
  服务端其实在丢包"这类问题，正是要在业务通道上看出来的；
* 进程内导出（HTTP `/metrics`）与线上 `stats` 请求共用 `NodeSnapshot` + `ToPrometheus`，
  两条路的字段不可能漂移。

`NodeSnapshot` 只装**可数的东西**：`node`、`version`、`uptime_ms`、`taken_unix`、`sessions`、
`clients`、`routes`、`Loop::Metrics`、`ServerStats`。主机名、路径、环境变量一概不进——那是
"部署是谁"，不是"现在怎么样"，混进来会让快照变成一份服务器指纹。

三条实现纪律：

1. **计数来自存储，不来自本节点缓存。** `clients`/`routes` 由 `OpsOptions` 的探针注入（Redis 就是
   `SCARD`，内存实现就是 `size()`）。缓存一份本地计数在多节点部署里必然对不上，而"对不上的
   监控"比没有监控更危险。
2. **畸形 varint 必须失败，不能折叠成 0。** `tlv::Map::GetUint(tag, fallback)` 会把"存在但解不出"
   也折成 fallback。对计数器这是**撒谎**：监控上表现为"这台机器一切归零"，读起来像刚重启过。
   所以 `ParseSnapshot` 先对 25 个 uint tag 做一遍严格校验，只有 `UV_ENOENT`（真的没有这个字段）
   才允许 0。
3. **格式化是纯函数。** `ToPrometheus(snapshot, prefix)` 不碰 loop、不碰 `Server`，可以在测试里
   逐行比对。标签值里的 `"`、`\\`、换行按 Prometheus 文本格式转义——一个带引号的节点名足以让
   整个抓取点解析失败，而这类节点名在"按机器名自动命名"的部署里很常见。

### 17.42.3 压测示例存在的意义是自检，不是打数字

`examples/signaling_soak.cc` 除了"N 条空闲连接 + 心跳风暴"，收尾时校验
`accepted == sessions_closed + live`。这条守恒关系能抓到一类只在压测里出现、上线后表现为 fd
泄漏的 bug：会话没有走到 `SessionImpl::Finish()`（例如协程被取消在 `Finish()` 之前、或者
`owner.lock()` 失败走了提前返回）。压测不带自检，等于只测了"能跑"。

`--storm` 把服务端心跳压到 20ms：这是"节点被大量小包打满"的最短复现路径，也是 KCP 信令在
生产上真正会遇到的形状（小包 + 弱网 + 低延迟）。实测 200 条连接 ≈ 10k 帧/秒、`malformed=0`、
账平。

`Router`（跨节点投递）**没有**在这一版出现，原因是它躲不开的下一半：`neg_id` 目前只保证
"本节点唯一"，跨节点协商需要 ①`neg_id` 里编码归属节点、②服务级转发语义（`Service::Handle`
只收真实 `Session`，伪造不了）。只出接口不出实现的 `Router` 是给使用者挖坑，所以整块留到 3.35，
与真正的跨节点投递一起做。

## 17.43 集群投递：两种收件人，一条受信边界

`signaling::Server` 从 3.28 起是**单点**：`Deliver` 找不到会话就进离线队列，它无从知道
"这个人在另一个节点上"。3.35 把"投递"抽成 `Router` 接口（`Route` / `RouteToNode`），
给了单机实现 `LocalRouter`（直接落到本节点 `Server`）与集群实现 `ClusterRouter`
（先问台账，投不出去包一层 `forward` 走对端链路）。

### 17.43.1 为什么必须有两个方法

初版设计只有一个 `Route(client, frame)`，然后在实现里发现它无法承载协商应答：

- **`Route(client, frame)` 是"给人"。** 任何持有台账的节点都能算出收件人在哪个节点，
  所以 `ClusterRouter` 自己就能决定往哪送——本节点直投，否则转发。这一层不需要收件人
  节点配合，转发帧里带 `target` 就够了。
- **`RouteToNode(node, frame)` 是"给节点"。** 它存在的唯一理由是协商应答：挂起项
  （pending）**只在发起方节点上**，而应答要配上那条已发出的请求，得靠发起方的
  `request_id`；这个 id 从来没进过 wire，只有归属节点自己知道。所以应答必须点名回到
  `neg_id` 里记的那个节点，由它把 `request_id` 认回来，而不能"跟着对方"。

把两件事塞进一个方法，就得让应答帧"猜"自己的归属——猜错了的表现是静默丢弃，而业务层
看到的是 `request_timeout` 到期（"打洞失败"）。

### 17.43.2 `neg_id` 编进归属，但不改线格式

`neg_id` 的格式从 `"<16hex>"` 变成 `"<owner>/<16hex>"`：

- wire 上它一直是 `string`，老节点收到带 `/` 的值只会原样回带、不解释，所以这是**零
  线格式变更**的升级：3.34 节点与 3.35 节点可以混跑（老节点的应答永远不会跨节点，
  因为它根本不会转发）。
- 老格式（无 `/`）解析出空 owner → `Conclude` 走"本节点处理"分支，与 3.34 等价。
- `Server::Create` 校验节点名：长度 ≤ 64、不含 `/`、不含 ≤ `0x20` 或 `0x7f` 字节。
  名字进了归属前缀，含分隔符会让"谁认领这条应答"从确定变成猜谜（而且日志里读不出边界）。

判据是**精确前缀**而不是 `find`：`node-a` 与 `node-ab` 必须分得开。

### 17.43.3 转发的四条边界

1. **受信边界。** 节点之间的链路与共享台账属于同一个信任域：`forward` 不解密、不验签、
   不重写内层头。跨不可信网络必须让链路本身是 `Transport::kTls`。
2. **只有一跳。** 台账权威：X 在哪个节点就直投那个节点。不做多跳，因此不需要环检测，
   也不需要 hop 计数。
3. **转发本身不可靠。** 外层 `forward` 的 `flags=0`（`kReliable` 清掉），可靠性在内层帧
   自己的标志位里：内层带 `kReliable` 时由收件方节点的 `DeliverFrame` 决定进离线队列，
   外层丢了则由发起方 `request_timeout` 兜底。
4. **"没有这个节点" ≠ "这个人不在线"。** `RouteToNode` 到未知节点是 `UV_ENOENT`
   （部署里就没有它，重试没有意义），收件人不在线是 `Delivery::kNotOnline`
   （等他回来有意义）。两者混成一个值，运维就没法判断该扩容还是该等。

### 17.43.4 链的顺序即优先级

`forward` 必须排在业务线之前：

```cpp
auto chain = signaling::ServiceChain::Create({});
auto server = signaling::Server::Create(loop, options, deps);  // deps.service = chain
auto router = signaling::ClusterRouter::Create(cluster_options, *server);
(*chain)->Add(router);        // 先：forward
(*chain)->Add(negotiate);     // 后：业务
```

顺序反了，转发帧会落到业务线，而业务线不认识它 → 核心回一条 `error{kUnsupported}` →
兄弟节点把"我发的东西被拒"读成链路异常。这里先建空链、把链交给 `Server`、再建路由器
并 `Add`：路由器要拿 `Server` 的节点名，而 `Server` 要链，这个顺序把循环依赖绕开。

### 17.43.4b 一个装配方式决定的弱引用

`Server → ServiceChain → LocalRouter → Server` 是这一版推荐的装配，于是路由器**不能**
强引用 `Server`：那是一个环，`Server`（连同会话表、离线队列、统计）永远不会析构。
ASan 的 LeakSan 在本版第一次跑全量时就抓到了它：42 KB / 289 次分配，栈里全是
`ServerImpl::ClientSlot`。改成 `std::weak_ptr`，并把节点名在构造期拷出来（`node()` 返回
`string_view`，不能指向一个可能消失的对象）。`Server` 先走时 `Route` → `kNotOnline`、
`RouteToNode` → `UV_EINVAL`：前者是"投不出去"，后者是装配错误。

### 17.43.5 链路质量必须带两个标签

3.34 把 `LinkQuality` 推迟了一版，理由很具体：只有 `rtt_us` 的聚合值既不能定位是哪条
链路抖了，也不能决定该摘哪一条。3.35 的样本是 `{node, peer, rtt_us, jitter_us,
loss_ppm, frames, failures}`，`ToPrometheus` 每条样本重写 `{node="…",peer="…"}`：

```
uvpp_link_rtt_seconds{node="node-a",peer="node-b"} 0.001
uvpp_link_loss_ratio{node="node-a",peer="node-b"} 0.000
```

`loss_ppm` 由 `failed*1e6/(sent+failed)` 现场算，不另存一份（两份计数迟早会不一致）。
单机部署 `links` 为空 → 这些族一条都不输出，3.34 的 26 条样本一条不多。

### 17.43.6 用例怎么证"真的跨节点"

`tests/test_signaling_router.cc` 在**一个 loop 上跑两个节点**（两个独立 `Server`、
共享一份台账、两条 `ClientPeerLink`）。断言里最关键的一条不是"消息到了"，而是接收方
看到的 `neg_id` 以 `node-a/` 开头——单节点部署下这个前缀根本不会出现。加上四处转发记账
（A 的 `remote`/`inbound`/`node_frames`、B 的 `inbound`/`remote`、
`NegotiationStats::forwarded`）非零，才说明整条环路通了，而不是"恰好本节点投递成功"。

## 17.44 流水线顺序与两级限速：两条"错了也能跑"的错误，各在构造期/扣费点拦住

这两个问题有同一个形状：**写错了不会崩、也不会报错，只会悄悄变差**。一种变差是算力白烧
（压密文、压完再序列化），另一种变差是账目失真（一次取消变成一次看不见的限速，监控里凭空
多出流量）。它们都不该靠注释和 review 保证。

### 17.44.1 为什么顺序必须是"构造期"检查

`filter::Stack` 的顺序一旦反了，链还是能建、数据还是能通，只有两类后果：

- `MakeCipher(MakeCompressor(...))`：压的是密文。密文与随机不可区分，压缩率≈0，CPU 白烧，
  而 3.22 的例子把这件事量化了出来——2018 字节明文在线路上变成 2080 字节。
- `MakeCompressor(MakeEncodeFilter(...))`：压的是已经拍平的对象字节，压缩率同样崩掉；
  并且"压缩在序列化外面"会让 `max_expansion` 的上限语义和实际数据对不上。

这两种错误在运行期只会表现为"带宽比预期高"，与拥塞、丢包、对端限速混在一起，几乎无法归因。
放到构造期，它就是 `UV_EINVAL` 加一句"哪一层套错了"。

层号的定义只回答一个问题：**这个过滤器在最外层时，它编码得早不早**。数字越大 = 越靠近
应用 = 出去时越早编码：

| 层 | 值 | 典型实现 |
| --- | --- | --- |
| `kFraming` | 0 | 长度前缀、行分隔（任何不是 `MessageFilter` 的 codec 都算这层） |
| `kCipher` | 1 | AEAD |
| `kCompress` | 2 | deflate / zlib / gzip |
| `kSerde` | 3 | 对象 → 字节 |
| `kOpaque` | 100 | 自定义过滤器、base64/hex 等字节转写 |

规则：`outer > inner` 严格递增，三种例外——`kOpaque` 任一侧（不参与排序）、
`kFraming` 套 `kFraming`（分隔符/长度前缀/base64 都在描述"一条消息怎么摆放"）、
以及 `MakeBase64` 自己的层号取 `kOpaque`。

**base64 这一条是踩出来的，不是想出来的。** 最初把 `Base64Filter` 标成 `kFraming`，
于是 `base64(encrypt(...))`——把密文塞进行协议、日志、配置文件，这是文本链路的标准做法——
被顺序规则拒了，而 `compress(base64(...))` 这种只是"效率差一点"的组合反而被放行。
结论：base64/hex 是**字节转写**，不改信息、不改威胁模型，因此它不属于任何一层；
把"编码形状"和"语义层"混在一个序里，规则一定会伤到真实用法。

`stage_` 必须由**派生类构造函数**传给基类：基类构造期里调 `stage()` 只会走到基类实现
（此时派生类还没构造），拿到的是默认值。`MessageFilter::stage()` 默认返回 `kOpaque`，
所以已有的自定义过滤器不改一行就能继续编译、继续按原样工作。

### 17.44.2 为什么"共享预算"必须是一个对象

`TokenBucket` 是单桶。想表达"这一组流共 8 MB/s、但高优要能抢占"，用 N 个桶各限 8 MB/s
是不行的：100 条流就变成 800 MB/s，组上限形同虚设。所以 `throttle::Limiter` 是**一个**
被多条流共同持有的对象（`RateLimitedStream` 只拿 `shared_ptr<Limiter>`），内部三个桶按份额
切分同一份预算：

```
rate 8 MB/s, share {0.70, 0.25, 0.05}
  → 高优 5.6 MB/s、普通 2.0 MB/s、后台 0.4 MB/s，三者之和 = 8 MB/s
```

份额之和 > 1 在构造期就拒（承诺出去的比总量还多，迟早互相违约）。

借用是单向的：**高优可以吃低优的空闲额度**（低优闲着也是浪费），低优不能借高优的，
否则"高优"只是个名字。实现上 `MayBorrowFrom(lender, borrower)` 只允许 `lender` 索引更大
（更低优先级）；`background_borrows = true` 是显式放弃这条性质，只有纯后台链路（预取、
离线上传）该开。借用记在**使用者**名下（`served[borrower]` 增加），所以从统计能看出
"高优实际吃掉了多少"。

### 17.44.3 先付后写，取消退额度

限速器唯一不能出错的地方是**扣费点**：额度必须在真正调用 `inner_->Write*` 之前扣，
`WriteV` 按总字节一次扣（不是按分片扣，否则"凑够第一片就发"会让多片写绕过预算）。

取消路径更要紧：`Reserve` 在 `CancelToken` 被置位时 `Refund` 并返回 `UV_ECANCELED`。
不退回的后果有两层——一层是这条流被白白扣了额度（取消变成了限速），另一层更难查：
`stats().served` 会记上从未发出去的字节，监控里凭空多出流量，与真实拥塞对不上账。
所以 `served` 是**净**放行量，`Refund` 用新加的 `TokenBucket::Deposit`（"还回去但不超
burst"，`Configure` 是重置语义，做不到这件事）。

时间全部外部注入（`now_nanos`），`TryTake` / `NanosUntil` / `Refund` 因此都是纯函数；
等待粒度 1 ms（`SleepFor` 的下限，再细也只是调度抖动）。`NanosUntil` 对"永远得不到"
（该档份额为 0、超过 burst）返回 `UINT64_MAX`，让调用方能区分"等一会儿"和"别等了"。

### 17.44.4 用例怎么证"这两件事真的成立"

- 顺序：`filter.stage_order_is_checked_at_construction` 用一张小表把"哪条流水线合法"
  变成可读的断言；`filter.factories_reject_a_wrong_wrap` 让四个工厂逐个吃错误嵌套，
  要求 `nullptr` + `UV_EINVAL`，同时要求 `base64(encrypt(...))` 这条真实用法通过。
- 限速：`throttle.shares_split_the_budget_and_reject_bad_config` 让三档依次各拿自己那份，
  三个数相加正好 1000（预算是硬上限）；`throttle.borrowing_is_one_way` 用一个"fresh"
  实例证明后台档拿不到高优的额度；`throttle.stream_cancel_sends_nothing_and_refunds`
  把突发压到小于一个写块，取消后要求对端**一个字节都没收到**、`served` 为 0、`waits ≥ 1`；
  `throttle.two_streams_share_one_budget` 让两条流各写 8 KB，要求最慢者 ≥ 100 ms
  ——如果预算是各算各的，两条流会同时完成。

## 17.45 缓存：四个策略只是"让谁活下来"的四种答案

缓存模块（`uvpp/cache.h`）的复杂度不在数据结构，而在三个问题必须一开始就答清楚：
**内存由谁决定、时间由谁决定、并发由谁决定**。答错任何一个，缓存都会变成事故源
而不是加速器。

### 17.45.1 内存由容量决定，不由对端决定

有界是这个模块存在的第一理由。`Options::capacity` 是**硬上限**：每个 `Put` 之后都会检查，
超了就按策略淘汰，直到回到上限之内。`capacity = 0` 是显式的"我不设上限"，
此时只有 TTL 与 `Erase` 能让条目消失——把"不设上限"做成默认值才是错的，
因为缓存的第一性原理是"用内存换时间"，而不设上限等于放弃了那个"内存"约束。

四个策略真正的差别只有一句：**谁活下来**。

| 策略 | 淘汰点 | 命中时的动作 | 数据结构 |
| --- | --- | --- | --- |
| `Lru` | 队尾（最久没被访问） | 提到队首 | `list` + `map<K, iterator>` |
| `Fifo` | 队首（最早插入） | **不动** | `list` + `map<K, iterator>` |
| `Lfu` | 最低频次桶的桶尾（同频次内最久没被访问） | 挪到 `freq+1` 桶的桶首 | `map<freq, list>` + `map<K, {freq, iterator}>` |
| `Slru` | probation 队尾（试用段里最久没被访问） | probation → protected（第二次访问才升段） | 两条 `list` + `map<K, iterator>` |

用 `std::list` 而不是侵入式链表或环形缓冲，是为了**指针稳定**：`Find` 返回 `Value*`，
命中后可以原地改值。这条性质在实际代码里很值钱——"读出来、改一个字段、写回去"
如果用 `Put` 表达，会被记成一次 `updates`，还会把条目重新排到队首（对 FIFO 甚至会
悄悄改掉淘汰序）。

### 17.45.2 LFU 的 O(1) 与它的固有缺陷

朴素 LFU 每次淘汰都要遍历找最小频次，这是 `O(n)`，在 `n = 10⁵` 时不可接受。这里的实现
把"频次"本身变成索引：`std::map<频次, 桶>`，桶内是访问先后序的链表，于是

- 淘汰 = `levels_.begin()->second.back()`，`O(1)`；
- 命中 = 从 `levels_[f]` 摘下节点、splice 到 `levels_[f+1]` 的头部，`O(1)`（`map` 只有
  在频次种类数增长时才 `O(log k)`，而 `k` 远小于 `n`）。

LFU 的固有缺陷不是实现问题，而是策略问题：**过去的流行度会压制现在的热点**。一条被访问
一万次的老 key 在变冷之后仍然坐在最高频次桶里，新热点要爬很久才能超过它。唯一的解药是
时间衰减，这里提供 `Decay()`：把所有频次减半（向下取整、最低到 1），用 `splice` 保序，
所以桶内"最久没被访问"的顺序不会被打乱。调用时机交给使用者——每 N 次访问、每次巡检、
或每次配置热更，都比库自己拍一个"每 10 分钟衰减一次"更合理。

频次还有饱和上限（`1 << 40`）：再涨也不改变排序（同频次内按先后），但不设上限的话，
一个跑几个月的高频 key 会让 `Decay` 的除二失去意义（除完还是最高），而且 `uint64`
在极端长跑里会溢出。

### 17.45.3 SLRU：为"扫描 + 热点"的混合负载准备的

纯 LRU 有一个众所周知的事故模式：一次全量扫描（备份、巡检、审计、目录遍历）把整张表
冲一遍，真正的热点全部淘汰，扫描结束后命中率要很久才能恢复。SLRU 用两个段解决它：

```
新条目 ──► probation（试用段）
              │  第二次访问
              ▼
          protected（保护段）── 超过 capacity*share 时，队尾降级回 probation 队首
```

- 淘汰永远从 probation 队尾开始，probation 空了才动 protected；
- protected 溢出时**降级**而不是直接淘汰：刚被证明过的条目值得再给一次机会；
- 容量足够大时（`protected_share` 默认 0.8），一次 N 条的扫描最多只能动到 probation，
  protected 里的热点完全不受影响。

代价是诚实的：每条只读一次的负载在 SLRU 上命中率会低于 LRU，因为新条目要"证明自己两次"。
所以它不是"更好的 LRU"，而是"给有扫描的负载准备的 LRU"。选择依据写在头文件里，
不留给使用者猜。

### 17.45.4 TTL 是绝对的，时间由调用方给

`Options::ttl_nanos` 是**默认** TTL，`PutWithTtl` 可以逐条覆盖——票据和图片的存活时长
不可能一样，只给一个全局 TTL 会逼着使用者放弃其中一个。到期时刻在 `Put` 那一刻算死，
之后 `Find`/`Get`/`Peek` 都按它判断，**不做滑动续期**：续期意味着"只要一直有人访问就
永不过期"，那是最难查的一类缓存 bug（内存慢慢涨、数据永远是旧的、还没人能复现）。

时间一律外部注入（`now_nanos`），所以过期判断是纯函数。清扫分两种：

- 访问时发现（`Find`/`Get` 命中已过期 → 删掉、记 `expirations`、计一次 `misses`）；
- `SweepExpired(now, max_scan)` 主动清，**有界**：最多看 `max_scan` 条就返回。
  LRU 的顺序是访问序、不是到期序，一次扫全表在 10⁶ 条时能卡住 loop；把握在调用方
  手里（每 tick 64 条，或低峰期 `max_scan = 0` 扫全表）才是对的。

### 17.45.5 并发由使用者决定，库不假装自己更懂

四个类都是**值类型、单线程受限**，与 `TokenBucket`、`throttle::Limiter` 同一个约定。
不内置锁的理由不是"省一次加锁"：

- 一把全局互斥量会把缓存变成高并发路径上的串行点，而缓存恰恰在最热的路径上；
- 分片（每线程一份 + 按 key 哈希选片）本来就是使用者的选择：分几片、按什么哈希、
  是否允许各片容量不等，都依赖业务；
- 库如果自己加锁，使用者就再也拿不到"我知道这里只有一个线程"这个信息了。

需要跨线程时，`Loop::Post` 或每个 worker 一份（`LoopPool` 天然给出这个形状）都可以，
两条路都不需要库替他做决定。

### 17.45.6 用例怎么证"策略真的按它说的淘汰"

- `cache.lru_evicts_the_least_recently_used`：命中 a 后插入 c，要求被淘汰的是 b——
  这一条与 FIFO 用例是**同一组操作**，只是类型不同，两者结果相反才说明策略真的生效。
- `cache.fifo_evicts_in_insertion_order`：同样的操作序列，被淘汰的是 a；再验证
  "覆盖已有 key 不动队列位置"（否则 FIFO 会悄悄变成"按最后一次写入排序"）。
- `cache.lfu_keeps_the_frequent_key_and_decays`：hot 访问两次（freq 3）后插入新 key，
  被淘汰的必须是 cold；`Decay` 之后 `max_freq` 回到 1。
- `cache.slru_survives_a_full_scan`：8 条热点各访问两次（全部升进 protected），
  然后灌 200 条一次性 key；要求 8 条热点**全在**、`protected_size == 8`、容量不越界。
  如果实现里淘汰从 protected 开始，这条用例会立刻失败。
- `cache.ttl_hides_expired_entries_and_sweeps_in_bounds`：到期的那一纳秒就不可见；
  `SweepExpired(now, 2)` 只能清 2 条（有界性本身是被断言的），`max_scan = 0` 才清全表。
- `cache.move_only_values_and_pointer_stability`：`std::unique_ptr` 作为 value 可用；
  插入新 key 但不触发淘汰时，先前 `Find` 拿到的指针仍然有效——这正是选 `std::list`
  而不是环形缓冲的理由。

## 17.46 两级校验：为什么 piece 用 XXH64、block 用 SHA-256，而不是一个算法

PCDN 的校验不是"算个哈希对不对"，而是两个**不同的问题**，它们的失败代价差三个数量级：

| 问题 | 粒度 | 一次的量 | 失败代价 | 算法 |
| --- | --- | --- | --- | --- |
| 这一片在传输里被改坏了吗 | piece | 8 KB | 重传 8 KB（~20 ms） | `XXH64`，8 字节 |
| 这个块的内容可信吗 | block | 64 MB | 整块重拉 + 来源降权/隔离 | `SHA-256`，32 字节 |

### 17.46.1 为什么 piece 级不能用 SHA-256

8 KB 片、1 MB/s 的单流，piece 级每秒就是 128 次摘要。SHA-256 在 8 KB 上约 2–3 µs，
XXH64 是它的十分之一；而 piece 级要挡的是**随机位翻转、瞬时写坏、传输截断**——这类错误
对任何非退化哈希都是 2⁻⁶⁴ 的漏检率。用 SHA-256 做 piece 级是拿 10 倍 CPU 换一个
"攻击者构造不了 piece 级碰撞"的属性，而 piece 级碰撞**本来就不构成威胁**：
block 级 SHA-256 会在整块到齐时把拼接结果再算一遍，piece 级被做手脚也过不了那一关。

### 17.46.2 为什么 block 级不能用 XXH64

反过来，block 级是**唯一的信任边界**：一块通过校验就被标 `kSealed`、就可以对外共享。
XXH64 的碰撞可以被人为构造（它是为速度设计的，不是为抗对抗设计的），把它当权威基线
意味着"谁想让我转发什么，我就能转发什么"。所以 `verify::Algorithms::Validate()` 在配置期
就拒绝 8 字节的 block 算法（`UV_EINVAL`），而不是等线上出事后才想起来。

### 17.46.3 为什么内置 XXH64、而 XXH3 报 `UV_ENOTSUP`

XXH3 的吞吐约是 XXH64 的两倍，看起来"默认就该用 XXH3"。但 XXH3 的算法规范包含
192 字节的默认 secret 与若干 SIMD 路径，本仓库没有上游 `xxhash` 的头文件与实现。
手写一份"按规范大致实现"的 XXH3 有极大概率在**部分长度**上与官方实现不一致——
于是两端算出的摘要不同、而错误只在小概率长度上出现（长流里一定出现，短流里可能不出现），
这是最难定位的一类互通 bug。

所以：`hash::Available(kXxh3)` 恒为 false，`Create`/`Digest` 返回 `UV_ENOTSUP`，
`DigestSize` 仍然如实回答 8（配置校验会先看长度再看可用性）。要 XXH3 就在构建时链接
上游 `libxxhash` 并把 `Available`/`Create` 接到 `XXH3_64bits`——那是接线，不是重写。

### 17.46.4 摘要的字节序与交付形态

`Hasher::Finish()` 返回**二进制** `std::string`，不是十六进制：

- wire 上放 hex 让每片多 8 字节、每块多 32 字节，8 KB 粒度上纯属浪费；
- hex 是给人看的，二进制是给 `memcmp` 用的，两者的用途不该混在同一个返回值里；
- 十六进制留给 `FinishHex()`（测试、日志、指标标签）。

字节序固定**小端**（`XXH64` 的规范输出形式），因此 `XXH64("")` 的 hex 显示是
`99e9d85137db46ef`，与上游 `XXH64_canonicalFromHash`（大端显示）相反。这是刻意的：
两端只做 `memcmp`，不解析数值，保持一致即可。

### 17.46.5 为什么 `Hasher` 是对象、`Finish()` 后自动复位

`sink`/`source` 式一次性函数（`Digest(algo, data)`）只适合放得下内存的数据。
64 MB 的 block 不能一次性读入，而 8 KB 的 piece 每秒几万次——两个需求指向同一个形态：
**可复用的流式对象**。`Finish()` 内部 `Reset()`，于是 piece 级每个 worker 只需要一个
`Hasher` 实例（`Xxh64` 是 32 字节缓冲 + 4 个 lane，`Sha256` 是一个 `EVP_MD_CTX`），
不必每片分配一次摘要上下文。`Sha256` 的 `EVP_MD_CTX` 尤其贵：`EVP_DigestInit_ex`
在部分 OpenSSL 版本上会做一次 provider 查找，每秒几万次是可见的开销。

### 17.46.6 为什么 `verify::Policy` 是三值枚举而不是两个 `bool`

两个 `bool` 有四种组合，而其中 `{piece=false, block=false}` 与 `None()` 无法区分。
"以为还在校验、其实什么都没校验"是最危险的配置错误，它不会报错、不会变慢、
只会在某天发现坏数据已经在集群里传了三圈。三值枚举让每一种组合都必须显式写出来，
"不做校验"是一个**需要说出口的决定**，而不是忘写一个字段的默认结果。

### 17.46.7 指标为什么必须分列

`piece_failures` 与 `block_failures` 的含义完全不同：

- piece 失败 → 链路问题（丢包重组错位、瞬时 IO、对端写了半片），动作是重传同一片；
- block 失败 → 内容问题（恶意篡改、缓存污染、磁盘静默损坏），动作是整块重拉 +
  该来源降权/隔离 + 报警。

混成一个计数器，运维看到的只是"错误率上升"，无法区分"网不好"与"有人在投毒"。
`verify::Stats` 因此把 `checks` 和 `failures` 各留两格，四个数字。

### 17.46.8 用例怎么证"实现是对的"

摘要实现最容易"看起来对、实际差一位"，所以用例的锚点是**上游的数值**，不是自己的输出：

- `hash.xxh64_matches_upstream_reference_vectors`：17 种长度（0/1/3/4/7/8/9/15/31/32/33/
  63/64/100/255/1000/8192）× 2 个 seed，与 `libxxhash.so.0` 的 `XXH64` 输出逐位相等；
  长度表刻意覆盖"尾部 8/4/1 字节三档"与"32 字节条带的边界"。
- `hash.xxh64_digest_is_eight_le_bytes`：`XXH64("")` 的 8 个字节与 `0xef46db3751d8e999`
  的小端形式逐字节相同——字节序也是契约，不能只验数值。
- `hash.xxh64_chunking_does_not_change_the_digest`：9 种分块（1/3/7/31/32/33/64/1000/4095）
  与一次性结果一致，覆盖"缓冲未满 / 正好 32 / 跨 32 边界"。
- `hash.xxh64_finish_resets_the_hasher`：`Finish()` 后直接喂新数据，结果必须等于新数据的
  一次性摘要——这是"复用"这一设计的唯一证据。
- `hash.sha256_matches_nist_vectors`：空串、`"abc"`、56 字节 NIST 向量三条 hex 全等。
- `hash.sha256_chunking_does_not_change_the_digest`：61 字节分块（故意不整除 64）。

## 17.47 W-TinyLFU 与 ARC：把"谁该活下来"从一次机会变成频率准入

§17.45 的四个策略都是**单段**的：`Lru` 只有一条链，`Slru` 有两条（probation/protected）但
"能不能进 protected"只看**次数够不够两次**。它们的共同上限是：**任何一次访问都只值"一次机会"**——
第 3 次访问和第 300 次访问在结构里没有任何区别。W-TinyLFU 与 ARC 分别补上两种"历史"：
前者记**频率**，后者记**刚被淘汰的 key 又回来了**。

### 17.47.1 单段结构为什么会被扫描打穿

设容量 1024、热点 8 条、一次 2 万 key 的顺序扫描：

- `Lru`：扫描把 1024 个位置全部换成扫描 key，热点全部出局。实测命中率从 48% 掉到 8.88%（§17.47.6）。
- `Slru`：扫描 key 进来先落在 probation（20%），要**再被访问一次**才能升 protected。
  扫描是"每个 key 恰好一次"，于是它们永远留在 probation 并互相淘汰，protected 里的热点不受影响。
  这是 §17.45 里 SLRU 已经解决的问题，实测 12.30%。
- 但 SLRU 的判据仍然是"两次"，不是"多少次"。一个 key 在 probation 里被访问两次就升段，
  不管它是"刚好被访问了两次"还是"每分钟被访问一千次"；反过来，一条**真热点**在 probation
  里排到队尾时，也可能被一个刚进来的两次访问 key 顶掉。

W-TinyLFU 换掉的就是这一步：**不看你被访问了几次，看你比"当前要出局的那个人"更热吗。**

### 17.47.2 三个部件，各管一件事

| 部件 | 占比（默认） | 作用 |
| --- | --- | --- |
| window | `window_share = 1%` | 新 key 落这里，保证"刚写入的立刻能读到"；它只做最近一小段，不承担抗扫描 |
| 主段 probation | 主段的 20% | 通过准入的 key 先到这里，命中一次就升 protected |
| 主段 protected | 主段的 80%（`protected_share`） | 真正被反复访问的 key |
| 频率草图 | 4 行 × width（≥64）× 1 字节饱和计数 | 给"谁更热"提供可比数字，与条目本身解耦（条目被淘汰，历史仍在） |

window 溢出时，队尾那条成为**候选**，交给准入：拿它的频率与主段受害者（probation 队尾，
probation 空了才看 protected 队尾）比。赢了就顶掉受害者，输了候选**直接丢弃**——
不是"塞回 window"，也不是"放进一个溢出区"，因为后两者都会让扫描流在缓存里留下痕迹。

1% 这个数字不是拍的：扫了 1%/3%/10%/20% 四档 × protected 50%/80% 两档，四类 trace 上
`window_share = 0.01` + `protected_share = 0.8` 全面最好（zipf+scan 11.75% vs 9.7%~11.5%）。
Caffeine 的经验值恰好也是 1%，这不是巧合：窗口的作用是"降低写入到可读的延迟"，
与"抗扫描"无关，所以它只需要覆盖"最近一小段时间的写入量"，越大越糟。

### 17.47.3 频率从哪来：只在 `Find`/`Get` 里累积，**未命中也算**，`Put` 不算

这条规则是 v3.39 开发里唯一真正花掉时间的两处，而且两处都被用例/基准抓到了，值得写清楚：

**写入不算。** 如果 `Put` 也 +1，扫描流每个 key 一进来就有 1 分，与 probation 队尾的受害者同分，
准入就只能靠"相等怎么办"来裁决。首版用"相等时按哈希掷 1/4 硬币放行"，结果
`cache.wtinylfu_resists_a_full_scan` 直接失败：200 条扫描过境后，8 条热点里丢了那条
"一直待在 window 里、刚被挤进 probation"的热点——硬币每 4 次就放一个扫描 key 进来，
受害者正好是它。

**未命中也算。** 如果只在命中时 +1，一条被淘汰出去的热点就再也回不来了：它下次访问必然先是
未命中（业务回源后再 `Put`），而 `Put` 不计数、未命中不计数，于是它的频率被永久冻结在
"被淘汰那一刻"的数值上，永远竞争不过现在的受害者。这不是理论担忧——
`benchmarks/cache_trace` 的 zipf 上，只把这一句挪掉，命中率从 56.4% 掉到 51.4%。

两条合起来的语义是：**频率记录的"这个 key 被要过多少次"，而不是"它被写了多少次"。**
这也是唯一能让"扫描"（每个 key 被要一次）与"热点"（每个 key 被要很多次）在同一个数字上区分开的定义。

### 17.47.4 准入是严格大于，被拒不计 `evictions`

`candidate_freq > victim_freq` 才换人，相等一律拒绝。相等放行等于给"所有 key 都只被要过一次"
的流量开一道 25% 的门；而严格大于并不会饿死新热点——被拒的 key 离开缓存，下次被要时频率 +1，
涨过受害者时自然进来（`cache.wtinylfu_lets_a_new_hot_key_in` 就是钉这一条）。

`Stats` 里 `admissions` / `rejections` 单列，且**被拒不记 `evictions`**：`evictions` 的含义是
"一个常驻条目因为容量离开了"，被拒的候选从来没进来过。混在一起，运维就无法回答
"我到底该扩容量，还是该放宽准入"——这两个问题的解法完全相反。

### 17.47.5 ARC 的影子列表与 `p`，以及为什么 T1 命中不升 T2

ARC 不用频率，用**"刚被淘汰的 key 又回来了"**这一信号：

- T1 存"只被访问过一次"的，T2 存"被访问过两次以上"的；
- B1/B2 是两段**影子列表**，只存 key 不存值（各裁剪到 `capacity`，否则一次扫描能把 B1 撑到与访问量同阶）；
- key 命中影子（B1/B2）说明"我把它淘汰错了"，此时调整目标 `p`（T1 的目标大小），
  并把这条 key 直接放进 T2。

`p` 的更新用 |另一侧影子| / |本侧影子| 作为步长，至少 1：B1 命中 → `p` 增大（T1 太小，多留一次性的），
B2 命中 → `p` 减小（T2 太小，多留反复访问的）。这就是"自适应"的全部内容——
它没有任何超参需要调，代价是四个链表 + 一张 key 索引。

**T1 命中不升级到 T2**，这一条是经典的实现陷阱：如果 T1 命中就升 T2，那么"顺序扫一遍"
（每个 key 命中自己一次）就能把全表顶进 T2，抗扫描性质当场消失。T2 的唯一入口是影子命中，
也就是"这条 key 曾经被淘汰过、现在又被要了"——这才叫"证明过自己"。

### 17.47.6 为什么默认仍然是 `Slru`：实测说了算

`benchmarks/cache_trace`（容量 1024、2 万 key、40 万次访问、`Find` 未命中才 `Put`）：

| trace | lru | fifo | lfu | slru | wtlfu | arc |
| --- | --- | --- | --- | --- | --- | --- |
| `zipf`（热点稳定） | 48.05% | 43.71% | 56.44% | 56.72% | **57.16%** | 55.85% |
| `zipf+scan`（周期性全量扫描） | 8.88% | 8.30% | **13.58%** | 12.30% | 11.33% | 10.38% |
| `shift`（热点分三段漂移） | 65.79% | 62.42% | 22.97% | **68.17%** | 67.58% | 66.06% |
| `uniform`（无热点） | 5.12% | 5.11% | **5.16%** | 5.09% | 5.09% | 5.12% |

W-TinyLFU 在"热点稳定"上略胜 SLRU（+0.44 点），在"周期性扫描"（−0.97）与"热点漂移"（−0.59）上略负。
三点差距在日常负载里可以忽略，但**"不劣于 SLRU 才改默认"是 v3.39 写死的验收条件**，
没过就不动默认值——这是"可选策略"与"替换默认"的分界线，也是 §18 里那条
"ARC / W-TinyLFU 不做默认"的判断依据（v3.38 时的理由是调参成本，现在换成数字）。

另外三条从表里直接读出来的结论：

1. **有热点就用带频率的。** LRU 比 LFU/SLRU 低 8 个点，这是最便宜的一次升级。
2. **有周期性扫描就别用 LRU。** 差 4/5 的命中（48.05% → 8.88%），这类事故（夜间备份、巡检、
   审计）值得一个策略开关。
3. **热点会漂移就别用不衰减的 LFU。** 22.97% vs 68.17%，不衰减的历史在漂移面前是负资产；
   `Lfu::Decay` 就是为这个准备的。
4. **没有热点时策略无关。** 六个实现全部贴在 `cap/keys ≈ 5.1%` 的理论上限上——缓存救不了随机访问，
   这一点选型时比命中率数字更重要。

`uniform` 那一行还是这张表的"正确性自检"：任何实现如果在这里明显高于 `cap/keys`，
说明它统计错了命中（比如把 `Peek` 记成命中）。

### 17.47.7 草图的两个工程细节：宽度下限与老化

**宽度下限 64。** 草图宽度照 capacity 取 2 的幂，但下限夹到 64（4 × 64 = 256 字节）。
原因在单测里就能看到：capacity 16 时若照 capacity 取宽度，4 行只有 64 个计数器，
而 trace 里有 200 个 key，所有计数器一起饱和，`Estimate` 对谁都返回同一个数，
"按频率准入"当场退化成"按碰撞准入"。用 256 字节换掉一个只在"极小容量"下出现的错误模式，值。

**半衰老化。** 每 `10 × capacity` 次 `Increment`，全体计数器右移一位（`count >>= 1`）。
不老化的话，历史上的一次爆发会永久占据频率表：一个十年前热过、现在没人要的 key
仍然能挡住今天的热点（这正是 `Lfu` 不衰减时在 `shift` trace 上崩到 23% 的原因）。
老化的代价是"频率只有相对意义"，所以准入比较的是**候选与受害者当场的读数**，而不是绝对阈值。

### 17.47.8 用例怎么证"实现是对的"

抗扫描这类性质只有"跑一遍看结果"能证，所以每条用例都描述一个**可观察的失败**：

- `cache.wtinylfu_keeps_the_window_tiny_and_admits_by_frequency`：容量 100 插 50 条后，
  window 恒为 1 条（其余都走了准入），`admissions > 0`。
- `cache.wtinylfu_resists_a_full_scan`：8 条热点各访问 20 次，再灌 200 条一次性 key，
  8 条热点**一条都不能少**，`protected_size() == 7`（第 8 条是 window 里那条），
  `rejections > 0`，且 `size() <= capacity`。这条用例抓到了 §17.47.3 的"写入也计数"缺陷。
- `cache.wtinylfu_lets_a_new_hot_key_in`：老热点占满主段后，一条新 key 反复访问 40 轮必须进得来——
  防止"严格大于"退化成"谁也别想进来"。
- `cache.arc_ghost_hit_adapts_and_promotes_to_t2`：容量 2 下把 key 1 挤进 B1 再 `Put`，
  `t2_size()` 变 1 且 `target()` 增大。
- `cache.arc_resists_a_full_scan`：容量 8，两条 key 经影子命中进 T2，再灌 200 条扫描，
  `t2_size()` 不变、两条都还在。这条用例的第一版把 20 条 filler 灌进去，结果两条 hot key
  早被 B1 的裁剪挤掉了——用例本身也验证了"影子列表必须有界"。

## 17.48 热度统计：为什么必须"有界 + 会衰减 + 能下发"

PCDN 里"这个资源热不热"这一个问题，被三种不同的用法问了三遍：

| 用法 | 需要什么 | 一次答错会怎样 |
| --- | --- | --- |
| 预热决策 | 谁最热（TopK） | 预热一批没人要的分片：白花带宽与磁盘 |
| 单次请求选路 | 某个 key 有多热（estimate） | 高峰期把它推给 P2P：对端本来就没几个副本 |
| 预算分配 | 现在还算不算热（decay） | 上周的热点永久占着预算：新热点永远排不上 |

`unordered_map<Key, uint64_t>` 三个都答不好：无界（key 空间由对端决定，一条恶意请求序列就能撑爆内存）、
不衰减（历史永久有效）、也没法下发（几百万条 key 塞不进一条信令消息）。所以拆成两个结构。

### 17.48.1 count-min 只回答"至多这么热"

4 行 × width 的计数器，`Estimate()` 取四行的最小值。这是 count-min 的标准结论：
**只高估、不低估**，高估量由"该行其他 key 的计数"决定。对调度这是正确的方向——
高估的代价是多预热一次，低估的代价是该预热的没预热。

草图的价值在于**与 key 数量无关**：4 MiB 的表能跟踪几十万个 key，而精确 map 早就爆了。
代价是"到底几次"这个问题它答不了（被高估），所以需要第二个结构来答 TopK。

### 17.48.2 Space-Saving 的 TopK 自带误差界

候选集固定 `candidates` 条，满了就顶掉当前最冷的那条，新条目的计数取
`最冷者计数 + 本权重`，误差记下"最冷者计数"。于是经典保证成立：
报告的 `count` ≥ 真值，且 `count - 真值 ≤ error`。用例
`heat.space_saving_error_bound_holds_under_key_pressure` 就是拿 20 条 key 挤 4 个候选，
逐条核对这两个不等式——这是"误差有界"这句话唯一的证据。

堆按"衰减后的计数"排序，堆顶就是最冷者；同分按 key 定序，`TopK()` 的输出才是确定的
（不确定的输出会让快照在不同机器上不一致，调试时非常难受）。

### 17.48.3 衰减为什么必须是惰性的

朴素做法是"每秒遍历全表右移一位"。在边缘节点上这是灾难：4 MiB 表 × 每秒 = 白烧一个核，
而且这一步与请求量无关——空闲时也在烧。这里的做法是**每格带 epoch**：
写入时记下当时的 epoch，读的时候按 `epoch_now - epoch_cell` 右移，最大 31 位。
于是 `Advance()` 只改一个计数器，是 O(1)；跨窗口时要重建一次大小为 `candidates` 的堆，
与窗口数无关（跨 100 个窗口也只重建一次）。

代价是"衰减的粒度是整格"：一个格子里的两个 key 共享同一个 epoch。这对热度判断无影响
（它们本来就共享计数器），但如果有人想拿它做精确统计，就会看到"同一格里两个 key 一起变冷"。

### 17.48.4 快照为什么只带候选集

草图是本地近似，MB 级，下发的收益是"对端也能算估计"——但下游真正需要的是"谁最热"，
用于预热与选路。候选集（`candidates` × (key + 16 字节)）足以回答，而且能保证单条消息下发。
这个取舍写在头文件里，而不是让使用者自己发现"快照里没有草图"。

格式刻意简单：1 字节版本 + 4 字节候选数 + 8 字节窗口 + 8 字节 epoch + 8 字节窗口序号 +
4 字节条目数 + 每条（4 字节 key 长 + key + 8 字节计数 + 8 字节误差）。小端写死，
`Restore` 检查版本、长度、尾随字节，任何一项不对返 `UV_EPROTO`——**宁可整条拒绝，
也不要读成"一批 0 热度"**，后者会让对端把全部资源当成冷数据，行为上比报错危险得多。
接收方容量更小时按热度截断：下发方与接收方的 `candidates` 允许不同，这是刻意的。

### 17.48.5 用例怎么证"实现是对的"

- `heat.decay_ages_a_hotspot_out_of_the_topk`：100 次热点 → 5 个窗口后估计值恰为 `100 >> 5 = 3`
  → 新 key 只需 10 次就登顶 → 再过一个窗口新 key 自己也衰到 5。这一条把"衰减方向、
  衰减速度、对新旧热点一视同仁"三件事一次钉住。
- `heat.snapshot_roundtrip_preserves_topk_and_decay_state`：先 `Advance(2 窗口)` 让衰减状态非零，
  再往返，逐项比对 key / count / error / epoch。
- `heat.corrupt_snapshots_are_rejected`：空串、错版本、截断、尾随垃圾四种坏输入全部 `UV_EPROTO`，
  且失败之后好快照仍然能读（失败不留半个状态）。

## 17.49 分片缓存与预读：为什么"要不要多拿一片"必须与"去拿"分开

PCDN 节点上每秒钟发生的决策只有两个：**这一片在不在手上**、**接下来要不要顺手多拿几片**。
两者看着像一件事（都要碰缓存、都要发请求），但混在一个类里就没法验证——尤其"随机访问
不触发预读"这句话，需要真的观察网络请求才能确认，而在单测里发网络请求既是慢的也是不稳定的。

所以拆成两个组件，边界写死在头文件里：`piece::Cache` 管有界存储，`piece::Reader` 管决策，
Reader **一行 IO 都不做**。

### 17.49.1 为什么不直接套 `cache::Slru`

`cache::` 那一族（17.45/17.47）回答的是"有界容器里让谁活下来"。分片缓存多了三件
`cache::` 刻意**不**做的事，每一件都来自"块存储索引"这个语义而不是"容器"语义：

| 差异 | 为什么 `cache::` 不该有 | 分片缓存的理由 |
| --- | --- | --- |
| 按**字节**预算淘汰 | 容器只管条数与权重，不知道元素多大 | 分片大小差异极大（几 KB 到几 MB），按条数算预算等于没算 |
| 按 `Group` **级联**删除 | 容器没有"分组"概念 | 块被封/被判死/被隔离，它下面的片必须一起消失，否则下次还会被"命中" |
| 淘汰时**回调记账** | 容器只报计数，不关心后果 | 要算 `evicted_bytes`，且调度侧要知道"这片刚刚没了，别把它当命中" |

硬把这三件事塞进 `cache::Slru` 会让它变成一个既不是容器也不是索引的东西。`cache::`
仍然是资源目录、DNS 缓存、票据缓存的正确选择。

一个容易踩的细节：**`Key` 用 (块, 序号)，不用"分片内容哈希"**。同一份内容完全可能出现在
多个块里，用内容哈希当唯一键时，删一个块会顺手把别的块里同内容的片删掉——这是那种
"跑得通、偶尔少一片、事后完全查不出来"的 bug。

### 17.49.2 双预算是"或"关系，单片上限是"拒收"而不是"清场"

- 条数预算与字节预算都是 `0 = 不按这条淘汰`；两个都非 0 时，**任一超限就淘汰**。
- 单片超过 `max_piece_bytes` 时**直接拒收**，缓存内容不变。理由是"进不来的一片"不该引发
  一次全局淘汰风暴：一个 9 MiB 分片进来，把整个 64 MiB 缓存按 LRU 洗一遍，是为了一个
  本来就要失败的东西付出的代价。
- 两个预算同时为 0 视为"缓存关闭"，`Put` 一律拒收，计数落在 `rejected_too_large` 上——
  不是精确的语义，但它是**可观测的配置错误信号**，比静默吞掉写入好排查。

`EvictUntilWithinBudget()` 在写入后统一收口（而不是在写入前预测），因为一次写入可能同时
超条数（+1）与超字节（+size），一处循环处理完两种情况。

### 17.49.3 Reader 只产出 `Plan`，因为"该取哪些片"是一段纯函数

`Plan` 有三个字段：`data`（命中时的指针）、`fetch`（要取的片，**第一项恒为本次需求**）、
`random_mode`。把决策变成数据的好处是：调度侧可以改写它（限流时丢掉尾巴）、可以合并、
可以在用例里逐项断言。

三条规则，都是为了"预读只帮忙、不添乱"：

1. **只有顺序访问才预读。** 判据是"这次要的正好是上次要的下一片"。播放器 seek 一次，
   预读四片全废——这是 PCDN 里最常见的浪费。
2. **预读给需求让路。** 在途总数封顶 `max_inflight`，需求先占一条，预读只能用剩下的空位；
   挤不进去记 `preread_dropped`。
3. **连续随机才退出预读。** 一次 seek 不代表"以后都随机"，所以需要 `random_after` 次
   连续的非顺序访问才切模式；一旦恢复顺序访问立刻切回（`random_streak_` 清零）。
   随机模式下的预读请求记 `preread_suppressed`——这个计数和 `preread` 的比例是
   "预读策略是否合适"最直接的健康指标。

游标语义有一个刻意的选择：**失败不推进游标**。`OnFailed` 只把片从在途表摘掉，不动
`cursor_index_`，于是重试同一片仍然算顺序访问，预读窗口不会因为一次超时被打乱。
命中则**要**推进游标——命中也是访问，它同样说明"用户还在顺序读"。

### 17.49.4 `fetch` 是必须逐条回执的清单

Reader 不做 IO，代价是它无法知道"你到底取没取"。因此：

- 成功：`OnFetched(group, index, bytes)`——摘在途 + 写缓存；
- 放弃/失败：`OnFailed(group, index)`——摘在途 + 记 `failures`。

**只回执需求片、把预读片丢掉，那些片会永远留在在途表里**，`max_inflight` 迟早被占满，
预读彻底停摆（这是这条设计唯一的真实风险，所以头文件的示例代码里逐条回执是写全的）。
写用例时这一点也暴露过一次：`piece.reader_failure_keeps_the_sequential_cursor` 第一版
只对需求片调 `OnFailed`，断言 `inflight() == 0` 直接失败——不是实现错，是**用例自己的
契约没履行**，改成遍历 `plan.fetch` 逐条回执后通过。这类"测试替实现背锅"的失败值得留着，
它记录的正是调用方的义务。

### 17.49.5 序号是 `uint32`，预读窗口不许回绕

窗口从 `index + 1` 起往前推 `preread` 片。序号到顶时继续加会回绕到第 0 片——那等于
"跨过末片去取块头"，会把一块的开头当结尾预热。所以窗口在 `2^32-1` 处**停住**
（`reader_prefetch_stops_at_the_last_index`：从 `max-1` 起只能取到 `max` 一片；
从 `max` 起只有需求片，且不计 `preread_dropped`——这是"到头了"，不是"被挤掉了"）。

### 17.49.6 用例怎么证"实现是对的"

| 断言 | 用例 |
| --- | --- |
| 命中提为最近使用、超条数淘汰最旧 | `cache_lru_hit_promotes_and_count_budget_evicts` |
| `bytes_resident` 与 `evicted_bytes` 账目闭合 | `cache_byte_budget_accounts_evicted_and_resident_bytes` |
| 超单片上限拒收且**不动**缓存 | `cache_rejects_an_oversized_piece_without_evicting_anything` |
| 级联删除只删本块（别块同内容不受影响） | `cache_erase_group_is_cascading_and_scoped` |
| 顺序访问触发满窗预读 | `reader_prefetches_a_window_on_sequential_access` |
| 随机访问**不**预读 | `reader_suppresses_prefetch_when_access_is_random` |
| 在途满时预读让路、需求重复不重发 | `reader_prefetch_yields_to_demand_and_dedupes_inflight` |
| 失败不推进游标，重试仍算顺序 | `reader_failure_keeps_the_sequential_cursor` |
| 末片不回绕 | `reader_prefetch_stops_at_the_last_index` |

## 17.50 块存储：为什么"标记已封"不等于"内容还在"

存储侧只有一条硬规则：对外可服务的集合里只允许出现**校验过的完整块**。这条规则在
`block::Store` 里被拆成四件不同的事，每一件的失败模式都不一样：

| 场合 | 状态 | 对外表现 | 崩溃后 |
| --- | --- | --- | --- |
| 正在下 | `kPartial` | `Read` → `UV_EAGAIN`，不进候选集 | 扫描目录重建，继续补 |
| 片到齐、校验中 | 内存态 `kVerifying` | 不可读 | 回落 `kPartial`（校验没有结论，就当没校验过） |
| 校验通过 | `kSealed` | 只读、可服务 | 校验片数，摘要留给 `Verify` |
| 摘要不符 / 缺片 | `kCorrupt` | 索引里没有它 | 目录已在 `quarantine/` |

### 17.50.1 一块一目录，删块 = 删目录

`blocks/<group:16hex>/{meta, p00000000, p00000001, …}`。选目录而不是一个大文件，因为
三件事都需要它：**删块要原子**（删目录是一条路径操作，不是"在若干偏移上打洞"）、
**崩溃恢复要能按块独立判断**（一个目录坏不影响别的块）、**隔离要能留证据**（整目录 rename
到 `quarantine/`，事后还能看它到底哪一片不对）。

这也是 `piece::Cache::EraseGroup`（§17.49）的持久化对应物：内存里的级联删除与磁盘上的
级联删除必须是同一个粒度，否则"内存说删了、磁盘还在"会让下一个请求命中幽灵数据。

### 17.50.2 meta 是唯一真相，且必须"最后写 + 自带尾校验"

`meta` 里的 32 字节固定头（magic / 版本 / 状态 / 期望片数 / 摘要长度 / 字节数 / 最近使用）
加变长摘要，末尾再挂一个整段的 XXH64。于是三种坏输入都落在同一个分支上：**短于最小长度、
magic 不对、尾校验不符**——一律当"没有 meta"，目录整个进隔离区（`orphans`）。
宁可把一块当孤儿，也不要按半截状态服务：半截状态会读出"片数 0 但状态已封"这种组合。

一条踩出来的规则：**第一片写入前就要写一份 meta**。最初的实现在"期望片数变化时"才写，
于是进程崩溃后所有在途块都没有 meta，重启时全部被当孤儿隔离——`resumed` 一直是 0。
`block.reopen_recovers_a_partial_block` 就是拿这条钉住的：先写两片、不关库、重开，
`resumed == 1` 且片还在、还能补第三片封块。

### 17.50.3 片写入用 rename，但**不** fsync

写 `p%08u.tmp` 再 `rename`：rename 是原子替换，任何时刻磁盘上的 `p%08u` 要么是旧版本、
要么是新版本，不会是半个片。这一点比 fsync 重要得多——它保证的是**结构完整性**，
而 fsync 保证的是**掉电后的数据可见性**。

不做 fsync 的理由是量级：8 KB 粒度的 fsync 会把写入吞吐钉死在磁盘 IOPS 上（一块 64 MiB、
8 KB 一片 = 8192 次 fsync）。最坏结果只是"重启后少一片、重拉一次"，而重拉一片的代价
远低于每秒多一次 fsync。`meta` 是例外：一块只写一次，值得 fsync。

### 17.50.4 启动只校验"片数"，摘要留给按需 `Verify`

启动时对每个已封块重算摘要，会把启动时间绑在数据量上（40 GiB 库 = 每次启动读 40 GiB）。
所以启动只做 O(目录项) 的检查：**已封但片数对不上期望值 → 直接判损坏进隔离**。
摘要校验交给 `Verify(group)`，由运维巡检或"读到可疑数据"时触发。

`block.verify_catches_a_bit_flip` 证明这条路是通的：封块 → 直接改盘上某一片的字节
（绕过 Store，模拟位翻转）→ `Verify` 返回 `UV_EPROTO`、块进隔离、`corruptions` +1。
顺带说明为什么状态里**没有** `kVerifying`：校验是内存里的瞬时过程，一旦落盘就说明
已经有结论了（通过 → `kSealed`，不通过 → 目录已挪走）；持久化一个"正在校验"只会
在崩溃后留下一个谁也不知道该不该信的中间态。

### 17.50.5 配额：只淘汰已封块，且绝不淘汰刚写的那一块

`EvictToFit` 先按 `last_used` 挑最久没用的 `kSealed`；只剩半截块时才动半截块
（它最没价值，但淘汰等于白下载）。两条保护：本次操作刚写的块受保护（否则"写一片、
因为配额把自己淘汰掉"会导致无限循环的诡异现象）；如果配额小到只剩受保护的那一块，
宁可暂时超标也不删它。

`last_used` 只在内存里更新，落盘发生在封块/淘汰/退出——"谁最久没被用"不需要秒级精度，
而每片都写一次 meta 会把一次顺序下载变成 N 次随机写。

### 17.50.6 用例怎么证"实现是对的"

| 断言 | 用例 |
| --- | --- |
| 写入 → 封块 → 读回，摘要与内容一致 | `put_seal_read_roundtrip` |
| 半截块 `UV_EAGAIN`、不在 `kSealed` 列表、片不齐封块失败后仍可续写 | `partial_block_is_invisible` |
| 错摘要 → `UV_EPROTO` + 隔离 + 索引消失 | `wrong_digest_quarantines_the_block` |
| 崩溃重开：半截块还在、能补完 | `reopen_recovers_a_partial_block` |
| 有片无 meta → 隔离（不按"看起来像块"服务） | `orphan_directory_is_quarantined` |
| 已封块丢片 → 重开即判损坏 | `sealed_block_missing_a_piece_is_quarantined_on_open` |
| 配额 + LRU：最久没用的已封块先走，目录同时消失 | `quota_evicts_the_least_recently_used_sealed_block` |
| 显式删除幂等（第二次 `UV_ENOENT`） | `erase_removes_the_directory_and_the_index_entry` |
| 位翻转被 `Verify` 抓住 | `verify_catches_a_bit_flip` |

## 17.51 取片调度：为什么"一片只能有一个 owner"是省带宽的第一条

PCDN 客户端最常见的带宽浪费不是选错了源，而是**同一片被派了两遍**：播放器重试一次、
预读窗口和需求窗口重叠一次，一片 1 MiB 就从两个对端各下一遍。所以 `pcdn::Scheduler`
的第一条规则是"一片同一时刻只有一个 owner"，第二条才是"挑哪个源"。

与 `piece::Reader`（§17.49）一样，它**只做决定、不做 IO**。理由也一样：下面每一条断言
（"同一片不会有两个 owner"、"排除了刚失败的源"、"超时的源被降权"）要成立都得能在单测里
逐条验证，而在用例里发网络请求既慢又不稳定。时间由调用方传入：`now` 是纳秒，
"两秒后超时"在用例里就是"传一个更大的数字"。

### 17.51.1 需求、批次、结果：三个入口

| 入口 | 做什么 | 不做 |
| --- | --- | --- |
| `Demand` / `DemandRange` | 登记片；已在途/已在队列的只记账 | 不立刻挑源（挑源发生在 `Next`） |
| `Next(now)` | 从队首找一片，挑源，顺带把**紧邻**且选到同一源的片并成一批 | 不发请求；不和 `range_batch` 之外的片组批 |
| `OnResult(token, ok, now)` | 成功删状态；失败重排并排除该源 | 不认识 token = 忽略（超时后迟到的结果） |
| `Tick(now)` | 收回超过 `deadline_nanos` 的在途批次并降权其源 | 不做别的（清理都走 `OnResult`） |

`token` 而不是"用片列表匹配结果"：批次可能被超时收回、片可能已被重排，用片列表去对
很容易把"迟到的成功"算到一次新的尝试头上。

### 17.51.2 组批为什么必须"连续"

一次派发最多带 `range_batch` 片**紧邻**的分片：P2P 上省掉 N 次往返，HTTP 上正好是一段
Range 请求。遇缺口、或后一片按当前分数会选到另一个源，就停——跨缺口会让一次请求多取
不该现在取的数据。`batches_only_contiguous_pieces` 同时验了两件事：正常连续 6 片按 4+2 切；
有缺口的 0、2、3 只带 1 片（2、3 留给下一批，因为"从 0 起连续"在 1 处就断了）。

### 17.51.3 源打分：成功率是学出来的，在途数是实时的

```
分数 = base × (rate × w + (1 − w)) / (1 + load_weight × 在途批次数)
```

- `rate` 只按成败统计；**没有历史时按 1.0 处理**——新源不该因为"还没成功过"被判死。
- 分母是在途数：这是"慢源不拖住整体"的第二道闸（第一道是每源 `max_inflight`，
  慢源给 1：不是等它超时，而是根本不把第二个批次交给它）。
- 同分按"在途少者优先"，再同分按 id 定序：输出确定，调试时不会因为容器顺序变来变去。
- `AddSource` 对同 id 是"换描述、不擦历史"：重新注册不是洗白，否则一个总失败的源
  只要被重注册一次就又能排到队首。

### 17.51.4 超时按失败计，但代价不小于失败

`Tick` 收回的批次，其源记一次 `failure`——占着槽位的时间也是成本。`slow_source_times_out_and_the_key_moves`
四步钉住这条：1 µs 超时 → `Tick(500)` 不动、`Tick(1000)` 收回 → A 的分数掉到 B 以下 →
重派给 B。第五步是幂等性：**迟到的 `OnResult(stuck->token, true)` 什么也不做**，不会把
已重排的片"完成"掉（这正是用 token 而不是片列表的收益）。

`RemoveSource` 同理：它手上的在途片全部重新排队（否则那些片永远等不到结果），
旧 token 的结果同样无效。`removing_a_source_requeues_its_inflight_keys` 覆盖。

### 17.51.5 回源的两种关法

- **尝试用尽**：`max_attempts` 次之后该片 `origin_only = true`，此后只选非对端源。
- **对端全被排除**：没有剩下的对端时同样进入 `origin_only`。

两种都记一次 `exhaustions`。另有 `origin_fallback=false` 的部署开关：内网纯 P2P 场景
"宁可把片留在队列里，也不打源站"——`origin_fallback_can_be_disabled` 验的就是
`Next` 返回 `nullopt`、片仍在队列、`origin_dispatches == 0`。

一个容易忽略的边界：队列里"暂时没有可用源"的片**留在队里但让位**（`Next` 把它放回队尾
并记 `dropped`），这样别的片还能被派出去；否则队首被一个没有源的片卡死，整个调度就停了。

### 17.51.6 用例怎么证"实现是对的"

| 断言 | 用例 |
| --- | --- |
| 先验分高的先上，成功后状态清除 | `dispatches_to_the_best_scored_source` |
| 只对连续片组批，缺口打断 | `batches_only_contiguous_pieces` |
| 在途/排队中的重复需求被合并，不再派发 | `duplicate_demand_while_inflight_is_deduped` |
| 失败重排排除刚失败的源，`attempt` 递增 | `failed_source_is_excluded_on_retry` |
| 两个对端都失败 → 回源 | `all_peers_failing_falls_back_to_origin` |
| 每源 `max_inflight` 满了就换源 | `per_source_inflight_cap_spreads_load` |
| 全局 `max_inflight` 封顶 | `global_inflight_cap_limits_dispatch` |
| 超时收回 → 降权 → 换源；迟到结果无效 | `slow_source_times_out_and_the_key_moves` |
| `origin_fallback=false` 时宁可不派 | `origin_fallback_can_be_disabled` |
| 注销源 → 在途片回队列，旧 token 无效 | `removing_a_source_requeues_its_inflight_keys` |

## 17.52 资源水位、出片服务与多流复用：把"先记准"和"拦得早"分开

v3.44 一次落地三件东西，它们共享同一个前提：**决策与计数必须在 IO 之外就能断言**。
`resource::Registry` 不讲 IO，只认数字；`pcdn::Server` 不做 socket，只对一片做"能不能给"的判决；
`p2p::Mux` 不碰 UDP，只把报文与流状态机对起来。三条都能在内存里的单测里逐条验。

### 17.52.1 `resource::Registry`：计数求准，准入求早

**为什么 `Handle` 无条件扣账、却不在构造前拦截。** 资源审计的第一性要求是"账是真的"：
库里说活着 500 个句柄，就必须真是 500 个。所以 `Handle::Handle` 末尾 `Acquire(kHandle)`、
`~Handle` 末尾 `Release(kHandle)`，没有任何条件分支——`resource.handle_count_is_conserved_across_create_and_destroy`
用 2000 个 `Timer` 创建销毁后回到基线来证明这条守恒。反过来，构造前不拦，是因为
`uv_xxx_init` 失败时没有"半成品"可回退，而在 `Handle` 基类里拦会让失败路径多出一个
"对象构造了一半但析构不能被调"的坑。要拦在建资源**之前**，用 `Reserve(kind, tag)`：它先
检查硬上限、成功就返回一个 move-only 的 `Slot`，`Slot` 析构即归还——准入与归还都是 RAII，
不存在"忘了减"或"减两次"（`slot_move_does_not_double_release` 钉住 move 后源对象不再归还）。

**告警只报一次，回落到半线以下才重新武装。** 水位在 `warn` 附近抖动时，每次加减都回调
等于把告警通道自己打爆。所以"越过 `warn`"是一次沿事件，只有回落到 `warn/2` 以下才复位；
回调在释放锁之后执行，避免用户在回调里再调 `Registry` 造成重入死锁
（`warn_fires_once_and_rearms_only_below_half`）。

**归属表有界，总数不受影响。** tag（通常是 peer id 或流 id）只为了"泄漏时知道是谁"，
表满（默认 4096）之后新 tag 不记归属、但 `current` 照常加减；tag 计数归零就从表里删，
不会因为长跑时出现过多少 peer 而把表撑成 peer 总数的函数（`tags_are_attributed_and_bounded`）。
`Release` 对不存在的持有是无操作而不是下溢（`release_without_acquire_never_underflows`）——
计数器下溢变成 `UINT64_MAX` 会把"闸门"永远打开，比漏记账更危险。

四类桶（`kHandle`/`kFd`/`kCoroutine`/`kConnection`）沿用加固清单的划分，不给
`pcdn::Server` 的在途请求另开第五类：一个在途请求就是一个正在服务它的协程帧，记在
`kCoroutine` 里，`tag` 填 peer id。

### 17.52.2 `pcdn::Server`：只从已封块出货，三道闸的顺序是算出来的

**票据三查 + 一次性台账。** `TicketValidator` 只负责把票据串验成 `pcdn::Ticket`（具体签名
算法留给 `signaling::TicketSigner`，`Server` 不需要知道是 HMAC 还是别的）。`Server` 自己
再查三件事：`peer` 绑定、`bind_group` 时的 group 绑定、过期（单独计 `denied_expired`，因为它
是"正常过期的旧票"而不是"假票"）。有 `id` 的票记进台账，第二次出现计 `replays`；台账有界
（`max_ledger`，默认 65536，超了丢最老的）——一次性票据的账不可能无限涨，这是内存上界
换"极老票可能被再利用"的取舍，窗口远大于票据本身的有效期时不是问题。空 `id` 的票不查
重放：那类票的生命周期归验证器管。

**配额在 `Begin` 扣，`Lease` 析构/`Release` 还。** `max_inflight_per_peer` 与
`max_inflight_total` 先做便宜的内存判断（`UV_EBUSY`），过了才动 `Registry::Reserve`
（到硬上限是 `UV_EMFILE`）。顺序不能反：否则被对端配额拒掉的请求也会去动一把全局锁。
`Lease` 是 move-only 的 RAII，`Serve` 一步到位、`Begin`+`Read` 分两步时中途失败也归还；
`peer_inflight_` 映射在计数归零时删键，不让表随见过多少 peer 增长。拒掉的请求**不留半条
记录**（`global_inflight_cap_counts_every_peer` 断言被拒的 peer 在途数仍为 0）。

**只服务 `kSealed`，错误分类跟着 `block::Store` 走。** 先 `Get(group)` 判状态，再 `Read`：
半截块是 `UV_EAGAIN`（`not_ready`），不存在的块是 `UV_ENOENT`（`not_found`）——这样上层
能把"等一会再来"和"换个源"分开做决定。`max_piece_bytes` 挡住异常大块（`UV_EFBIG`），
防止一份坏索引把整块内存吃光。

**三路限速是三个独立桶，整片放行。** `Limits` 里 `kUpload`/`kDownload`/`kOrigin` 各一个
`throttle::Limiter`：用完一带不影响另一带（`three_routes_are_independent_budgets`）。
`Route`（哪个方向的带宽）与 `throttle::Priority`（信令/实时/后台的档位）是两个维度，不能
合并成一个枚举。`Lease::Read` 先 `NanosUntil` 问"这一整片现在能不能放"，能才 `TryTake`；
不够就 `throttled` + `UV_EAGAIN`，**不**读了半片再卡住调用方。`Limits::Create` 三路是
"全成或全不成"：某一路速率非法就整组失败，不留下"两路好的、一路坏的"半套对象。
`Serve` 只碰 `kUpload`；另外两路由回源/下行侧各自取用。

**命名避让。** v3.43 的 `Scheduler` 已经占了 `pcdn::Options` 与 `pcdn::Stats`，`Server` 的
对应类型叫 `ServerOptions`/`ServerStats`，两个头文件才能同时被 `uvpp.h` 包含。

### 17.52.3 `p2p::Mux`：一条 ICE 通路，多条流，窗口是信用制

**奇偶 id 必须有角色，否则两端同时 `Open` 必撞号。** 最初写的约定是"本端开奇数、对端开
偶数"，这在单边看能自洽、两边一跑就露馅：A 开 1、B 也开 1，彼此都会把对方的 `kOpen(1)`
当成非法。修正为 `MuxOptions::role`（`Role::kClient` 开奇数、`Role::kServer` 开偶数），
对端的 `kOpen` 必须是另一半奇偶；角色在建立通路时就定了（谁发起连接谁是 client），
不需要额外握手。`Role` 只影响 id 分配与 `kOpen` 的奇偶校验，别的行为两端完全对称。

**一报一帧，12 字节大端头。** `| type(1) | flags(1) | reserved(2) | stream(4) | length(4) |`。
`length` 必须等于报文长度减头长；`flags`/`reserved` 现在必须为 0（留给未来）；`stream == 0`
保留。任何一条不满足整条丢弃、返回 `UV_EPROTO`、`malformed++`——**不建流、不改状态**。
`kOpen` 的 payload 是 u32 窗口，`kFin` 的 payload 必须为空（`Close` 曾误用 `EmitU32` 发了
4 字节 0，对端判畸形导致"半关之后对方根本没见过 `kFin`"，被 `close_is_a_half_close_and_stream_is_reaped_when_done` 抓住）。

**信用制窗口。** 发送方 `Write` 最多写对方宣布的 `send_window`，写满返回 0（"现在不行"，
不是错误——调用方等 `kWindow`）。接收方 `Read` 把数据读走后累计 `pending_window`，攒够
半个窗口才回一个 `kWindow(increment)`：逐片回的话一个 8 KB 窗口会被拆成 20 个控制帧
（`window_credits_gate_the_sender_and_refill_on_read` 验证读 32 回 32、读 64 回 64）。
对端的数据让本端缓冲超过本端窗口 = 违约：**只 `Reset` 这一条流**并记
`window_violations`，同通路别的流照常跑（`a_window_violation_resets_only_that_stream`）。
`kWindow` 的增量把 `send_window` 夹到 `2×window`，防止对端算错或恶意把额度补爆。

**`kReset` 是唯一"立刻"的关流，`Close` 是半关。** `Close` 只置 `local_fin` 并发 `kFin`，
之后本端写是 `UV_EPIPE`，但仍可 `Read` 对端后续数据；只有 `local_fin && remote_fin && 收件缓冲空`
才回收并记 `streams_closed`。`Reset` 立即丢弃收发缓冲、通知对方、发 `TakeResets()` 事件。
对端收到 `kReset` 后 `DropStream`；对端在一个本端已经没了的流上继续发非 Open 帧（帧在路上
时本地刚关掉），本端回 `kReset(UV_ENOENT)` 并记 `unknown_stream`——静默忽略会让对端一直
把窗口占着。`Reset` 不伤别的流、未知流回 `kReset`、半关可回写，三条各有用例
（`reset_closes_one_stream_without_touching_the_other`、`data_for_an_unknown_stream_is_answered_with_reset`、
`close_is_a_half_close_and_stream_is_reaped_when_done`）。

**流数上限。** 本端 `Open` 到 `max_streams` 返 `UV_EMFILE`；对端开过来超过上限或待
`Accept` 队列满，本端不建流、直接回 `kReset(UV_EMFILE)`，对方收到后那条流消失
（`max_streams_caps_open_and_refuses_peer_opens`）。

### 17.52.4 用例对照

| 断言 | 用例 |
| --- | --- |
| 硬上限拒 `UV_EMFILE`；`Slot` 析构/`Release` 归还；别的类不受影响 | `resource.reserve_refuses_at_the_hard_limit_and_slot_releases` |
| `Slot` move 不双释放 | `resource.slot_move_does_not_double_release` |
| 越线告警一次；回落 `warn/2` 以下重武装 | `resource.warn_fires_once_and_rearms_only_below_half` |
| tag 归属、归零即清、`max_tags` 有界但总数照常 | `resource.tags_are_attributed_and_bounded` |
| 释放不下溢 | `resource.release_without_acquire_never_underflows` |
| `Handle` 计数守恒（2000 句柄） | `resource.handle_count_is_conserved_across_create_and_destroy` |
| 有效票据出封好的片 | `pcdn_server.serves_a_sealed_piece_with_a_valid_ticket` |
| 缺票/坏票/错 peer/错 group/过期各自计数 | `pcdn_server.ticket_rejections_are_classified` |
| 票据一次性与重放；空 id 不查 | `pcdn_server.a_ticket_is_redeemable_once` |
| 半截块 `UV_EAGAIN`、缺块 `UV_ENOENT` | `pcdn_server.partial_blocks_are_not_ready_not_missing` |
| 对端配额独立，释放后可再用 | `pcdn_server.per_peer_quota_is_independent_across_peers` |
| 全局在途上限，拒了不留记录 | `pcdn_server.global_inflight_cap_counts_every_peer` |
| `Registry` 名额拒绝 `UV_EMFILE` 与归还 | `pcdn_server.registry_refuses_when_the_coroutine_bucket_is_full` |
| 三路限速独立；`Create` 全成或全不成 | `pcdn_server.three_routes_are_independent_budgets` |
| 上行桶空 `throttled` 且不计 `served`；时间到再放行 | `pcdn_server.upload_limiter_defers_when_the_bucket_is_empty` |
| 打开→写→Accept→读 | `p2p_mux.open_write_accept_read_roundtrip` |
| 窗口满返回 0；读后 `kWindow` 补额 | `p2p_mux.window_credits_gate_the_sender_and_refill_on_read` |
| 超窗只 Reset 那流 | `p2p_mux.a_window_violation_resets_only_that_stream` |
| `Reset` 不伤别流、对方收到事件 | `p2p_mux.reset_closes_one_stream_without_touching_the_other` |
| 半关可回写、读尽才回收 | `p2p_mux.close_is_a_half_close_and_stream_is_reaped_when_done` |
| 未知流回 `kReset(UV_ENOENT)` | `p2p_mux.data_for_an_unknown_stream_is_answered_with_reset` |
| 六种畸形报文 `UV_EPROTO` | `p2p_mux.malformed_datagrams_are_rejected_without_touching_state` |
| `max_streams`：本端拒、对端开超被 `kReset` | `p2p_mux.max_streams_caps_open_and_refuses_peer_opens` |

## 17.53 任务编排：为什么"上报"必须和"任务状态"解耦

`deploy::TaskManager` 是 PCDN 客户端里最容易写乱的一块：它要同时管队列、并发、重试、取消、
以及"把进度告诉信令服务"。把这几件事塞进同一个带定时器的类，出问题只能靠日志猜。
v3.45 的做法是**把它压成一个不碰 IO 的判决层**，所有时间都是入参。

### 17.53.1 时间入参，不是定时器

`StartNext()`、`NextBlock()`、`OnBlock()` 都不看时钟；只有上报路径需要时间，于是
`NextReport(now_nanos)` 与 `OnReport(seq, ok, now_nanos)` 把 `now` 显式传进来。
好处是"退避 200 ms 后该重发"这条规则可以在单测里用一个数字验证，不需要真等，也不会偶发失败。

### 17.53.2 断点跳过放在 `Submit`，不放在取块时

续传的语义是"这块盘上已经有了，就不要再下载"。若放到 `NextBlock()` 里跳过，任务会先占一个
`max_running` 名额、再逐块空转，最后才成功——一条"其实已经下完"的任务会白占并发。
所以在 `Submit()` 里扫一次区间：已 `kSealed` 的块计入 `blocks_skipped`，**全跳过就直接 `kSuccess`
且不占名额**。代价是 `Submit` 会摸一遍存储的块状态，但这个代价只在提交时付一次。

### 17.53.3 准入失败要"卡住"，不要"绕过"

`Registry::Reserve(kConnection, file_id)` 被拒时，正确的反应是**返回空**并把 `denied_resource` +1，
而不是跳过高优先级任务去跑低优先级的。后者会让系统在资源耗尽时表现成"永远在跑小任务"，
而"高优先级任务一直没被启动"这件事在统计里完全看不见——这是最难查的一类饥饿。
同理，取块时"在途满"必须是 `UV_EAGAIN` 而不是返回一个别的块：调用方需要知道"该等回执了"。

### 17.53.4 上报是独立的状态机，`seq` 是它的护栏

任务进终态只意味着"这个任务脏了"。`NextReport(now)` 先 `CoalesceDirty()` 把脏任务合成
`queued_reports_`，再取 id 最小的一条、分配新 `seq`；`OnReport(seq, ...)` 只认当前 `seq`，
旧回执（网络延迟、重发交错）一律 `UV_EINVAL`。**没有这道校验，"迟到的成功回执"会把新一轮上报
错误地标成已确认，而真正该重发的进度就永远丢了。** 失败时 `attempts++` 并按
`base → 2× → … → max` 退避，`now` 还没到点就返空，把"什么时候能发"这件事也变成可断言的。

| 行为 | 用例 |
| --- | --- |
| 提交 → 启动 → 逐块取 → 全部成功，终态后拒取拒回执 | `deploy_task.submit_start_and_finish_all_blocks` |
| 优先级大者先、同优先级按 id、`max_running` 满返空 | `deploy_task.priority_order_and_running_cap` |
| 在途上限 `UV_EAGAIN`；失败块放回且小号优先、`attempt` 递增 | `deploy_task.per_task_inflight_cap_and_retry_same_block` |
| 重试用尽即 `kFailed` 带 `reason`，之后回执被拒 | `deploy_task.block_failure_exhausts_attempts_and_fails_the_task` |
| 已 `kSealed` 的块在提交时被跳过 | `deploy_task.sealed_blocks_are_skipped_at_submit` |
| 全跳过即刻 `kSuccess` 且不占并发名额 | `deploy_task.fully_sealed_task_succeeds_without_starting` |
| 取消幂等、名额归还、迟到回执被拒 | `deploy_task.cancel_releases_resources_and_rejects_late_callbacks` |
| 非法状态迁移（重复启动/终态取块）一律 `UV_EINVAL` | `deploy_task.state_machine_rejects_illegal_transitions` |
| 上报 `seq` 递增、失败按指数退避并夹到上限 | `deploy_task.reports_carry_seq_and_back_off_exponentially` |
| 提交校验：空 `file_id`/零块/块号回绕；被拒不占 id | `deploy_task.submit_validates_the_spec` |
| 取消也要上报（上报与任务状态解耦） | `deploy_task.cancel_is_reported_as_a_terminal_state` |

## 17.54 熔断：为什么阈值不是"失败率 > 50%"这么一句话

`circuit::Breaker` 的形状是：`Acquire` 判准入、`Record` 记账、`Get` 看快照，时间全部入参。
真正需要解释的不是代码，而是四个决定——它们每一个都对应一类"看起来更简单、实际会坏掉"的写法。

### 17.54.1 键必须是 `(peer, transport)`

最自然的写法是"按 peer 熔断"。但 PCDN 客户端的实际拓扑是：同一个 peer 同时提供 KCP 与 TCP
两条通路，而它们的故障模式完全不同——TCP 会被中间设备按五元组重置、被运营商 QoS 掐，
KCP 走 UDP 却常常是通的。按 peer 熔断的结果是：**一条坏链路把一条好链路一起关掉**，
而且日志里只会显示"这个 peer 不可用"，把真正的原因藏起来。

代价是键表变大（peer 数 × 传输数），所以 `max_keys` 与 LRU 淘汰是必须的，不是可选的。

### 17.54.2 窗口用样本数，不用时间窗

时间窗（"最近 30 秒的失败率"）有两个毛病：第一，它要求调用方持续供给样本，低频链路
（比如只在冷启动时握手的 peer）在 30 秒里只有 2 个样本，失败率动辄 50% 或 0%，判决全靠运气；
第二，它把单测变成"等 31 秒再断言"，而等待是 flake 的温床。

样本窗（"最近 20 个样本"）也有代价：一个每秒 1000 次请求的 peer，20 个样本只能反映 20 毫秒，
对"刚被限速"这类慢变故障不敏感。这个代价是明确接受的——熔断要抓的是"立刻能看出来的坏死"，
慢变降权是 `quality.h` 与 `pcdn::Scheduler` 的源打分该做的事，两者不重叠。

### 17.54.3 冷却期不因后续失败而延长

"失败就多关一会儿"是直觉上最舒服的规则，也是最容易写出永久熔断的规则：一个持续坏掉的 peer
每次回执都推远一次 `opened_until`，而它的回执恰恰永远会来（在途请求 + 上层重试）。
结果是"越坏越不恢复"，但恢复能力才是熔断存在的意义（否则直接拉黑就行）。

所以：冷却期内到达的回执只记 `late_feedback`，`opened_until` 一动不动。
"持续坏"由**冷却到期后的探测失败**来表达——那次失败会立刻重新计时，这才是正确的信号源。

### 17.54.4 半开只做一次受控试错

半开的常见误区是"逐渐放量"（1 → 2 → 4 …）。在没有真实流量的库层，放量没有依据：
谁来决定增长速度？失败了要不要退回上一档？这些都是策略，不是设施。

这里只做一件事：**放 `half_open_probes` 个探测，成功够 `half_open_successes` 次就整段恢复
（窗口清空、`reason` 归零），失败一次就重熔并重新计时**。窗口清空是关键——上一轮的失败样本
如果留着，恢复后会立刻按旧账再熔一次，表现为"恢复了但马上又断"，极难归因。

| 行为 | 用例 |
| --- | --- |
| 健康链路放行并逐项记账 | `circuit.healthy_requests_pass_and_are_counted` |
| 连续失败熔断、冷却期拒且不延长 | `circuit.consecutive_failures_trip_and_cooling_denies` |
| 冷却到期只放一个探测，名额满即 `kProbing` | `circuit.cooling_expiry_opens_one_probe_only` |
| 探测成功累计达标 → 恢复并清空窗口 | `circuit.probe_success_recovers_and_clears_the_window` |
| 探测失败 → 立刻重熔（`kProbeFailed`）并重新计时 | `circuit.probe_failure_trips_again_immediately` |
| 失败率必须等够 `min_samples` | `circuit.failure_ratio_waits_for_min_samples` |
| 超时率是独立的一条线 | `circuit.timeout_ratio_is_a_separate_line` |
| 窗口滑动：老失败滑出后不再算账 | `circuit.window_slides_and_old_failures_leave` |
| 人工阻断不动熔断状态，解除后照旧 | `circuit.manual_block_is_independent_of_breaker_state` |
| 未知键 `Record`/`Get` 都是 `UV_ENOENT` | `circuit.unknown_keys_are_reported_as_missing` |
| 键按 `(peer, transport)` 分开 | `circuit.keys_are_per_transport` |
| 空键被拒、`Validate` 抓坏配置、构造时夹取 | `circuit.invalid_keys_and_bad_options` |
| `max_keys` 淘汰最久未用 | `circuit.max_keys_evicts_the_least_recently_used` |
| `OpenKeys()` 列坏 peer、`Forget()` 清账 | `circuit.open_keys_lists_bad_peers_and_forget_clears_them` |

## 17.55 STUN 完整性：为什么 `Encode()` 不能自己算签名

`stun::Message` 是一个"属性表 + 编解码"的容器，`Encode()` 是 const、不知道任何密钥。
把 MESSAGE-INTEGRITY 塞进 `Encode()` 看起来很自然，实际做不到——因为 HMAC 的输入里包含
**头部的 length 字段**，而那个数字必须已经算上 MESSAGE-INTEGRITY 自己。

### 17.55.1 唯一的可行顺序：先定长，再算摘要，最后追加

一条 STUN 报文的 HMAC 覆盖范围是"20 字节头 + 属性区"，其中头部 length 的值等于
"从这个属性开始到属性区结束"的字节数。换句话说是**自指**的。三种写法只有一种能对：

1. 先 `Encode()` 再把 MI 拼在尾部 —— length 不对，验签端算不出同样的输入。
2. 先拼 MI 再改 length —— 改了 length 就得重算 HMAC，而 MI 的值已经在报文里了（循环）。
3. **先算 length（把 MI 的 4+摘要长 计入），用这个长度拼头 + 现有属性区做 HMAC，再追加 MI** —— 对。

`SetMessageIntegrity` 走的就是第 3 条，并且顺手处理两个尾巴问题：

- 旧的 MI（0x0008 或 0x001C）必须先摘掉，否则签名会覆盖上一次的签名值；
- FINGERPRINT 必须摘掉再按新长度重算并**放回最后**。中继与防火墙里有实现会检查
  "FINGERPRINT 是不是最后一个属性"，不在尾部就当畸形丢弃——签名加在指纹后面等于自毁。

### 17.55.2 校验为什么必须吃原始字节

`VerifyIntegrity(wire, secret)` 的入参是未解析的 `std::string_view`，不是 `Message`。
原因不是图省事，而是 `Decode()` 之后信息就丢了：报文里的 length 可能把 FINGERPRINT
与其它尾随属性也算进"属性区总长"，而 HMAC 的覆盖范围只到 MI 结束。校验必须

- 按报文的 length 找到属性区边界（超出实际字节即 `UV_EPROTO`）；
- 扫属性找到 MI 的**偏移**（两种都在时优先 SHA-256，与 RFC 8489 一致）；
- 把头部 length 改写成 `mi_offset - 20 + 4 + 摘要长`，再拿 `wire[0, mi_offset)` 算 HMAC；
- 用**常量时间**比较摘要。

`Decode()` 也能拿原始属性值，但它丢掉了 padding 的原始字节与属性顺序的完整上下文，
而且"解析后再重新编码"会引入 padding 归零这类差异——验签失败时会指向错误的方向。

### 17.55.3 长期凭证是 MD5，不是 SHA

RFC 5389 §10.2 的 key 是 `MD5(username ":" realm ":" password)` 的 16 字节二进制。
这条看起来"过时"的规定必须照做：对端算的是 MD5，我们算 SHA-256 就永远验不过。
`LongTermSecret()` 返回二进制而不是 hex，因为下游要直接当 HMAC key 用；
转 hex 再转回来只会多一个出错的机会。RFC 5769 §2.4 那条带日文用户名、
口令经 SASLprep 处理的样例就是这条路径的回归测试。

### 17.55.4 主备重传不是轮询

`ClientOptions::attempts` 是"对一个目标重发 N 次"，`FailoverOptions` 是"对一串目标、
每个先打死再换下一个"。两者不能合并成一个"总次数"，因为它们的时序完全不同：

- **同一服务器先打死**（`attempts_per_server` 次，RTO 每次 ×`backoff`、夹 `max_rto`）：
  丢包是最常见的失败，第一次没回往往是抖动，立刻换服务器等于把"一个包的丢失"
  变成"一次完整的重新握手"。
- **换服务器时 RTO 归零**：备服务器不该继承主服务器已经翻倍到 3 秒的等待，那是主服务器的
  路径特征，不是它的。继承会让"主挂备快"这个最常见的好情况变得和主一样慢。
- **`UV_ECANCELED` 不参与切换**：用户取消不是网络故障，继续换下一个服务器是在违背调用方意图。
- **返回 `server_index`/`attempt`/`rto`**：上层要靠这三个数字判断"是不是该把主服务器降级"，
  只回一个 `Reply` 就把这个信息丢了。

`ExchangeRto` 是从 `Exchange` 里抽出来的单次收发，两个策略共用它——这样"发送一次、
按 transaction id 匹配、忽略别人的 request、收包错误折算超时"这套逻辑只有一份。

| 用例 | 断言的是哪条决定 |
| --- | --- |
| RFC 5769 §2.1 样例请求 | HMAC 的输入拼对了（length 自指、padding 未归零） |
| 篡改覆盖字节 / 摘要 / 密码 | 三种失败都归到 `UV_EACCES`，不与"畸形"混在一起 |
| RFC 5769 §2.4 长期凭证 | MD5 的输入是 `user:realm:password`，UTF-8 不参与规范化 |
| SHA-1 / SHA-256 编解往返 | 两种摘要长度都对，且 `EncodeWithIntegrity` 不改原对象 |
| 重复签名 | 摘旧 MI，不是叠加一条 |
| FINGERPRINT 重算 | 指纹留在尾部，且 CRC 用逐位实现独立校验 |
| 畸形 / 缺 MI / 空密钥 | `UV_EPROTO` / `UV_ENOENT` / `UV_EINVAL` 三码分明 |
| 主备切换 | 死的主服务器被跳过，`server_index == 1` |
| 同服务器退避 | 第一次丢包、第二次才答时 `attempt == 2` 且 `rto` 翻倍 |
| 全死 / 零重传次数 | `UV_ETIMEDOUT` / `UV_EINVAL` |
| 无 TLS 构型 | 四个入口一律 `UV_ENOTSUP` |

## 17.56 TURN 客户端：为什么"挑战"是流程而不是错误，以及 relay 候选为什么先只登记

`turn::Client` 只做客户端：Allocate / Refresh / CreatePermission / ChannelBind / Send /
Receive / Deallocate。服务端明确不做（见 §18）。这一节记三个不显然的决定。

### 17.56.1 401 不是失败，是第一次握手的正常一步

TURN 的长期凭证需要 `realm`/`nonce`，而这两个值**只有服务器会告诉你**——客户端在第一次
Allocate 之前根本不知道它们。所以"先匿名发一条、拿 401 学参数、再用**同一个事务号**重发
并签名"才是标准路径。三个细节都不能省：

- **事务号必须复用**。换一个新事务号，服务器会把它当成另一条请求，nonce 的有效期与限速
  配额也各自计一遍；有些实现还会因为"同一会话短时间两条 Allocate"直接回 486。
- **签名只签一次**。`Sign()` 先把 USERNAME/REALM/NONCE/MESSAGE-INTEGRITY 全部摘掉再按序
  追加，否则重发时属性叠成两份：HMAC 的覆盖范围里就多出重复字节，而对端扫属性时只认第一份。
- **第二轮仍拼不出凭证就是 `UV_EACCES`**，不是"继续匿名试"。匿名重试只会被一直 401，
  把超时伪装成准入失败会让调用方查错方向。

### 17.56.2 方法号只有 4 位，类位在 bit4 与 bit8

TURN 复用了 STUN 的 16 位类型字段，但语义是 `方法(低 4 位) + 类(bit4 = C0, bit8 = C1)`：
Allocate=0x003、Refresh=0x004、Send=0x006、Data=0x007、CreatePermission=0x008、
ChannelBind=0x009；类位拼上去以后 0x0103 是 Allocate success、0x0113 是 Allocate error、
0x0013 是 Allocate indication。

一开始 `MethodOf` 用了 12 位掩码，于是 `0x0013` 被还原成"方法 19"——所有 indication 与
success/error 的分支都错位，而 request 恰好正确（类位为 0），于是只有一半用例会炸。
掩码改成 `0x000F` 后方法号与类位的正交性才真正成立。用例里对 6 个方法 × 4 个类做了全组合往返，
就是为了钉死这条，而不是只测一个 Allocate。

### 17.56.3 ChannelData 的头不是 STUN，靠前缀分流而不是靠端口

通道数据是 4 字节头（通道号 2 + 载荷长 2），通道号强制落在 `0x4000–0x7FFF`；STUN 类型的
低两位恒为 0，所以这个区间与任何合法 STUN 类型都不重叠。于是 `Receive()` 用"前 2 字节是不是
通道号"分流就够了，不需要第二个端口、也不需要"先试 STUN 再试通道"的歧义判断。

其余两条决定的理由：

- **`BindChannel` 双向清旧**：一个 peer 只能有一条通道、一个通道号只能属于一个 peer。
  只清一侧会让过期映射把数据投到错的 peer 上——这类错误在应用层表现为"串流"，很难查。
- **`Receive` 跳过迟到的控制响应**：并发请求（例如 Refresh 与 Permission 同时飞）时
  服务器的应答可能晚于数据抵达；那些包不是数据，当数据交给调用方就是把控制面包进了载荷。

| 用例 | 断言的是哪条决定 |
| --- | --- |
| 方法号/类位全组合 | `0x0013` 这类 indication 不会被读成方法 19 |
| ChannelData 分帧 | 4 字节头、`0x4000` 下界、空载荷合法、越界/截断即 `UV_EPROTO` |
| 完整一轮 | 401→Allocate→Permission→ChannelBind→收发→Refresh→Deallocate 全通，且**对端地址不是服务器地址** |
| 口令错误 | `UV_EACCES` 且 `last_error_code == 401`，挑战计数为 2（匿名 + 带错凭证） |
| 无通道时发送 | 退化为 Send indication，`indications` 计数加一、没有通道数据 |
| ICE 桥接 | relay 候选字段齐全（type/related/base/priority/foundation），`relay_pairs_skipped == 1` |

### 17.56.4 relay 候选为什么本版只登记、不建 pair

`ice::Agent` 现在只有一个 socket。relay 候选的检查必须**从中继分配自己那个五元组**上发出
（否则服务器看到的源地址与它分配的映射不匹配，检查必然失败），所以这一版拿 relay 候选建
pair 的结局是"每一对都白等一轮超时再放弃"——把一个 5 秒的等待变成 N 个 5 秒。

于是 `BuildPairs` 里 `type == kRelay` 直接 `continue` 并记账到 `Stats::relay_pairs_skipped`。
静默丢掉一半 pair 是最坏的做法：上层看到的只是"连不上"，而计数器一眼就能看出是"中继还没接线"。
真正的接线（用分配的 socket 收发、permission 生命周期、让 relay pair 参与检查与提名）在 3.49。

## 17.57 ICE 中继数据面、Lite、`Restart` 与检查预算：四个不显然的决定

3.48 交出了 relay 候选却"打不出去"（§17.56.4）。3.49 把它接成一条真正能连通的数据面，
顺带补上长会话要的三个能力：ICE-Lite、`Restart()`、每对失败预算与全局检查限速。

### 17.57.1 检查从哪条五元组出去，决定它成不成

中继候选的检查必须**从分配自己的那个五元组**发出去。用 host socket 发，服务器看到的源地址
与它分配的映射对不上，直接静默丢包——没有错误码，没有回显，只有一轮又一轮的超时。
所以 `DoTransaction` 多了一个 `local` 候选参数：`local.type == kRelay` 时走
`RelayAllocator::SendViaRelay(peer, wire, token)`（`turn::Allocator` 的实现是"没权限就
`CreatePermission`，然后 `Send indication`"），否则才是 `socket->SendTo`。

五个调用点（控制方检查、受控方检查、consent、提名、重传）全都补了 `local`——少补一个，
那条路径上的中继检查就会"看起来发出去了"，实际从错的端口出去。

### 17.57.2 中继数据面是"有默认实现的接口"：没有数据面才算跳过

`RelayAllocator` 新增的三个虚函数都有默认实现（`SendViaRelay` 返 `UV_ENOTSUP`、
`TrySendViaRelay` 返 `UV_ENOTSUP`、`ReceiveViaRelay` 返 `UV_ENOTSUP`），所以：

- **只实现了 `AllocateRelay` 的旧分配器照样能编译**。`BuildPairs` 先照常为 relay 建对；
  检查在 `ConnectControlling` 里发送遇 `UV_ENOTSUP` 时，把 `relay_data` 置 false、记
  `relay_pairs_skipped`、该对失败。之后的 pair 才从一开始就跳过。
- **真实的 `turn::Allocator` 走的是另一条路**：权限申请成功 → 发 indication → 正常等应答。
  `relay_pairs_skipped == 0`，`relay_checks == checks_sent`（relay 检查数全部来自中继）。
- **收发数据面同理**：`Agent::Send` 在 `selected_pair.local.type == kRelay` 时走
  `TrySendViaRelay`（同步、返回 int，计 `relay_data_sent`）；入站方向由 `RelayReader`
  协程循环 `ReceiveViaRelay` 拿回 `ice::Packet`，塞进同一条 `OnDatagram` 分派（计
  `relay_data_received`）。复用同一条分派意味着 STUN 检查与中继数据走的是同一套解析、
  同一套去重与 consent——没有"那条路的数据不认识"的分叉。

### 17.57.3 控制面与数据面共用一个五元组：按需启动的"泵" + 按形状分派

TURN 的响应、ChannelData、Data indication 全从 `server` 这一个五元组回来。3.48 的
`Receive()` 是"自己读原始报文、跳过控制响应"——一旦中继读协程长期挂在 `Receive()` 上，
控制面的 `CreatePermission` 应答就会被它读走并当"迟到的响应"扔掉，于是权限申请永远等不到，
`Send indication` 也就永远不会发。

修法不是加锁、也不是"谁先读谁赢"，而是**只有一个读者，按形状分派**：

- `Client::Impl` 里有一个按需启动的"泵"（`Pump` 协程）：有请求或 `Receive` 在等时它才活着；
  `Dispatch` 按报文形状投递——事务响应 → `waiting[transaction]` 里的那个通道；
  通道数据 / 数据指示 → 数据收件箱；都不是就扔掉。
- **最后一个等待者走了不立刻停泵**：停泵动作 `Post` 到本 tick 末尾，连续的 `Receive`
  （`RelayReader` 就是这样）复用同一个泵，不会每条报文重启一次协程。
- 泵持有 `Impl` 的 `shared_ptr`，`Client` 由 `~Client` 释放最后一个引用后 `Impl` 随泵退出
  一起消失——没有"客户端没了、协程还挂着"的孤儿。

这条决定是被段错误逼出来的：第一版用一个常驻读协程 + 在 `~Client` 里就地 `Cancel()`，
结果 `TrySend` 就地唤醒了等响应的协程，它一路返回把最后一个 `Client` 引用放掉，
`~Client` 就跑在读协程自己的栈上。ASan 报的是 heap-use-after-free（`Loop::Post` 里读了
已被释放的 `Loop`），不报的时候就是段错误。现在的形态没有"在回调里析构自己"的路径。

### 17.57.4 `Restart()` 只换凭证：对端候选是对方的资产，不能丢

`Restart()` 的语义是"同一条 ICE 会话重新协商"：

- 换新的 `ufrag`/`password`（本地），停掉旧的 consent 与所有派生上下文；
- **清掉已选对与每对失败计数**（旧的失败账不该让新的一轮继承）；
- **保留远程候选**——它们是对方已经收集好、通过信令告诉我们的地址，丢了就要重新等一轮
  信令；本地候选只留 relay 后重收集（中继分配还在，host 可能已经换了网卡）。
- 没有远程凭证（`remote_ufrag` 为空）时返 `UV_EINVAL`：连对方是谁都不知道，重协商没有对象。

`HandleRequest` 的提名分支从 `role == kControlled` 放宽为 `kControlled || kLite`——
Lite 侧也认 `USE-CANDIDATE`。

### 17.57.5 Lite 与预算：把"永远不该发生的事"变成计数器

- **ICE-Lite（`Role::kLite`）**：只应答、不发检查、不提名、不做角色冲突。`checks_sent == 0`
  而 `requests_answered > 0`，两侧 `Connect()` 都能成功——断言的就是"Lite 一个检查都没发"。
- **每对失败预算**（`max_pair_failures`，默认 2）：同一对连续失败到这个数就不再检查。
- **全局检查速率**（`max_checks_per_second`，默认 50）：相邻检查的间隔下限是
  `max(ta, 1000/rate)`。NAT 上几十个死对不会变成 O(N²) 的 UDP 洪流。
  两个旋钮都是 `AgentOptions` 字段，缺省值对局域网无感、对公网够用。

| 用例（`tests/test_ice_relay.cc`） | 断言的是哪条决定 |
| --- | --- |
| 中继链路端到端 | `chosen.local.type == kRelay`、对端看到的是中继地址、`relay_checks > 0`、`checks_sent == relay_checks`、`relay_pairs_skipped == 0`、收发各计 1 |
| 只有 `AllocateRelay` 的分配器 | `relay_ready()` 变假、`Connect` 返 `UV_ENOENT`、`relay_pairs_skipped == 1`、`checks_sent == 0` |
| ICE-Lite | Lite 侧 `checks_sent == 0`、`requests_answered > 0`、两侧 Connect 均成功 |
| `Restart()` | 凭证变了、`connected() == false`、远程候选保留、本地重收集；无远程凭证返 `UV_EINVAL` |
| 死对预算 | 首次 `UV_ETIMEDOUT` 且 `checks_sent == 1`；第二次仍超时但 `checks_sent` 不再增长 |
| `turn::Allocator` 喂给 `GatherRelay`（`test_turn.cc`） | `Connect` 超时但服务器上 `permission_requests == 1`、`indications >= 1`、`relay_pairs_skipped == 0`、`relay_ready()` |

### 17.57.6 两条踩过的坑

- **`Udp::TrySend` 成功时返回字节数（正数）**，失败才是负错误码。假中继链路判 `!= 0`，
  于是每一次成功发送都变成了"错误"——用例整整超时 20 秒才暴露。所有数据面都判 `< 0`。
- **分派时先取 `shared_ptr` 再 `TrySend`**：`TrySend` 会就地唤醒等它的协程，那个协程返回
  时会把事务从 `waiting` 里摘掉。直接拿 map 里的对象投递，等于在对象自己的成员函数里把它
  析构掉。
- 用例侧：假服务器在 loop 线程上计数，`Send` 只保证交给了内核——断言服务器计数前先
  `WaitFor`，否则在 ASan 下必现"1 != 1"（比较读到 0、打印读到 1）。

## 17.58 QUIC 后端选型：实测三栈后维持 msquic 的四个决定

3.50 要封装 `quic::Client/Server/Session`，候选是 msquic（微软，MIT）、xquic（阿里，Apache-2.0）、
tquic（腾讯，Apache-2.0）。三个都在同一台 2 vCPU 主机上经同一个用户态 UDP 损伤代理跑了 9 个网络场景
（4 MiB 下载 ×3 次取中位 + 100 次 16 B 顺序请求），加密与 1-RTT 明文各测一遍，数据与复现脚本在
`benchmarks/quic_eval/`，完整分析见 `docs/QUIC-EVAL.md`。

### 17.58.1 三栈性能同一档，选型由平台矩阵决定

实测（表 A/C）：RTT 20/50ms 下 msquic 41.7/19.8 Mbps 最好（xquic 20.2/13.8、tquic 关闭 pacing 后 37.1/14.1）；
带宽受限 20Mbps+40ms 时 xquic 6.4 / tquic 6.8 高于 msquic 3.8；1% 丢包下 tquic 6.2 最好；
抖动场景 msquic 3.9 最好；小包 p50 时延 msquic ≈ RTT+0.1ms、xquic ≈ RTT+0.6ms、tquic ≈ RTT+3ms。
差距最多 2 倍、没有任何一家全胜——那就不是性能定胜负，而是 uvpp 的平台矩阵（Win10+/Win11 与
Ubuntu 20.04+ 都是主目标）：**xquic 不支持 Windows，淘汰**；tquic 要 Rust 工具链且暴露了
pacing/明文两个问题，留作备选；**msquic 是唯一同时把 Windows 与 Linux 当一等公民的候选**。

### 17.58.2 加密开销不是变量，明文模式只做基准开关

三家都有「TLS 1.3 握手照常、握手后 1-RTT 包不加密」的非标准开关（msquic `QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION`
在 `QUIC_API_ENABLE_INSECURE_FEATURES` 宏下、xquic `-N`、tquic 两端 `--disable-encryption`）。
实测加密 vs 明文在 9 个场景里差异都在重复方差内（AES-NI 下 4 MiB 的加解密只有几毫秒）。
所以 uvpp 的 `quic::Options::allow_plaintext` 默认 false、只在文档里标「自测/基准用，非标准，不可用于生产」，
不把「支持明文」当作选型加分项。

### 17.58.3 tquic 的两个坑：1 ms 粒度 pacing 与明文挂起

`tquic_tools` 默认 `enable_pacing=true`、粒度 1 ms：在本机虚拟化定时器 + 单线程事件循环下，
发速被压成「每次唤醒 1~2 个包」，RTT 20/50ms 只有 3.07/1.23 Mbps（关闭 pacing 后是 37.1/14.1）。
另外 tquic 明文 + 关闭 pacing 在带 RTT 的路径上，4 MiB 响应会停在「服务端部分写 → 等可写」，
客户端等到空闲超时（5/5 重试超时；加密 27/27 成功）。教训是：**把「1 ms 粒度定时器」当通用设计前提，
在 uvpp 自己的 libuv 循环里一样会踩**——这是 tquic 不作主后端的具体理由，而不是「Rust 不好」。

### 17.58.4 封装只贴公共 C API，不把后端做成插件

最终 v3.50 只依赖 msquic 公共头文件与 `QUIC_API_ENABLE_INSECURE_FEATURES`（仅基准编译单元打开），
`quic::Client/Server/Session` 与 `tcp::` 同形状；测试与示例照常不进默认 CI。若将来要换后端，
是在 `src/quic.cc` 内部换实现，不引入虚接口层——多一个后端不是当前需求，抽象层本身是成本。

---

## 17.59 QUIC 封装：msquic 回调与 uvpp 生命周期之间的五个决定

3.50 用 `src/quic.cc` 把 msquic 包成 `quic::Client/Server/Session`（`include/uvpp/quic.h`）。
`quic::Session` 实现 `Stream`，所以 `http::`/`Codec` 这类只依赖 `Stream&` 的代码不用改；
但 msquic 的回调线程、缓冲所有权与 QUIC stream 的结束语义都与 libuv 的 `uv_tcp_t` 不同，
下面五处是这一版真正花时间的地方。

### 17.59.1 一条 bidi 流 = 一个 `Session`，形状照抄 `tcp::`

`Client::Dial`/`DialEndpoint` 建一条连接并在其上开一条双向流；`Server::Listen` 用
`QUIC_LISTENER_EVENT_NEW_CONNECTION` 接连接、`PEER_STREAM_STARTED` 接流。多路复用没有丢给
用户：一个 `Session` 就是一条 bidi 流，关掉客户端会话会 `ConnectionShutdown` 整条连接
（一条 dial 一条流，这正是 `tcp::` 的语义）；服务端会话关闭不动连接，等对端关或 idle timeout。
`Server::Serve()` 只是因为形状对齐 `tcp::Listener::Accept` 循环而存在，实际收流在 msquic 回调里。

### 17.59.2 `StreamSend` 不拷贝：描述符和字节都要活到 `SEND_COMPLETE`

`SendBufferingEnabled=1` 只表示允许超过 cwnd 排队，**不是**内部复制。早期的
`global-buffer-overflow in QuicStreamSendBufferRequest` 就是 `QUIC_BUFFER` 描述符在栈上、
或 `std::string` 用完即毁造成的。现在每次发送分配
`Outgoing{QUIC_BUFFER buffer; std::shared_ptr<const void> keep;}`，放进 `send_keeps`，
`keep` 持有合并后的字节或 `WriteShared` 的 `ByteBuffer` 所有权；`SEND_COMPLETE` 与
`SHUTDOWN_COMPLETE` 回收（后者清掉 msquic 永远不会完成的尾巴）。

### 17.59.3 `LoopGate`：回调线程不是 loop 线程，且 loop 可能先死

msquic 有自己的工作线程，回调在它上面触发；而 `~Loop` 之后回调仍可能到达（连接正在
`ConnectionClose`），直接 `Loop::Post` 或读 `SessionImpl` 都是 UAF。每个 `Loop` 挂一个
`LoopGate : detail::LoopChild`：`~Loop` 先调用 `OnLoopShutdown()` 把 `alive` 置 false 并
释放自持引用；`Hop(gate, fn)` 活着就 `Post` 回 loop，死了就在回调线程内联跑 teardown
branch（各 `On*` 先判 `LoopAlive()` 直接返回，不唤醒已随 loop 销毁的协程）。

**坑：死 gate 不能按 `Loop*` 地址复用。** 顺序测试里每个用例新建/销毁 `LoopThread`，
堆分配器会把同一个地址给下一个 `Loop`；而 msquic 还在关旧连接，旧 `ConnState` 仍持有旧
`LoopGate`（`weak_ptr` 没过期）。`AcquireLoopGate` 若只按地址返回 `weak_ptr::lock()`，
新 loop 就拿到一个已死的 gate，所有回调都走内联 teardown，dial 永久挂起（全量套件里
时有时无、单跑全过）。修法：取到 existing 后检查 `Alive()`，死的条目换成绑定新 loop 的新 gate。

### 17.59.4 `Close` 的两条路径：对端 FIN 后要发 FIN，客户端还要关连接

msquic 的 stream 在双方 FIN 交换完后会自己发 `SHUTDOWN_COMPLETE`，`SessionImpl::OnShutdownComplete`
把 `local_closed` 置 true。两个后果：

- 客户端稍后调用 `Close()` 时，`BeginLocalClose` 若因 `local_closed` 直接返回，就漏掉了
  `conn->ShutdownConnection()`，服务端连接直到 idle timeout 才消失（测试里表现为
  `connection_count()` 10 秒不归零）。现在流状态已关也照样执行客户端连接关闭。
- 通用 `Stream` handler 常常"读到 EOF 就返回、由 `Close()` 收尾"，不显式调 `Shutdown()`。
  对端已经 FIN（`read_eof`）时若还发 `ABORT`，对端挂起的 `Read` 会收到 `UV_ECONNRESET`
  而不是干净 EOF。现在 `Close()` 在 `read_eof` 时用 `GRACEFUL` 发 FIN；只有对端尚未结束
  才是真中止（`ABORT` → 对端 `RESET_STREAM` → `UV_ECONNRESET`）；已 `Shutdown()` 过则只
  `ABORT_RECEIVE`，避免把已发出的 FIN 变成 RESET。

### 17.59.5 明文协商要回读，错误码要区分来源

- **1-RTT 明文仅在两端都设** `QUIC_PARAM_CONN_DISABLE_1RTT_ENCRYPTION` 时生效；单侧请求被
  msquic 忽略、连接照常加密。`ConnState::OnConnected` 用 `GetParam` 回读协商结果写
  `plaintext`，`Session::plaintext()` 返回的是真实值——测试 `plaintext_requires_both_sides`
  钉住"单侧请求 `plaintext()==false` 且回显正常"。
- `Read()` 先判 `read_eof` 再判 `local_closed/shutdown_complete`：对端 `RESET_STREAM` 后
  msquic 会紧跟 `SHUTDOWN_COMPLETE`，顺序反了就会把 `UV_ECONNRESET` 盖成 `UV_EOF`。
- 握手等待用 `Deadline` 派生 token，超时先报 `UV_ECANCELED`；`Dial` 里仅当
  `waited.error()==UV_ECANCELED && derived.cancelled() && !caller.cancelled()` 时映射为
  `UV_ETIMEDOUT`，调用方自己的取消仍是 `UV_ECANCELED`。msquic POSIX `QUIC_STATUS` 是正 errno，
  `FromStatus` 统一翻成负的 libuv 错误码。

---

---

## 17.60 `probe::` 拨测诊断（v3.51.0）

`probe::Prober` 是 loop 绑定的拨测器，统一入口 `Create(loop, Options)`，五类探针全部返回
`probe::Report`（kind/target/ok/status/started_ns/duration_ns/rtt_min/avg/max/sent/received/lost/bytes/
http_status/capability_unavailable/detail）。每类探针开始前都经可选 `throttle::Limiter::TryTake` 从
`Priority::kBackground` 取预算，额度不足时 `SleepFor` 等 `NanosUntil` 并响应取消，因此批量拨测不会
抢前台流量；`Options` 同时注入 `timeout`、UDP `attempts`/`payload_bytes`、TLS `verify_peer`/`ca_pem`。

- **Tcp**：`Tcp::Create` + `ConnectTo(target, deadline.Token())`，`duration_ns` 即 TCP 建连耗时；
  失败把派生 token 的 `UV_ECANCELED` 映射成 `UV_ETIMEDOUT`，调用方主动取消保持 `UV_ECANCELED`。
- **Udp**：`DatagramClient::Request` 循环 `attempts` 次，统计 sent/received/lost、rtt_min/avg/max
  与回包字节数；至少收到一个回包即 `ok`，全丢返回最后一次错误（通常是 `UV_ETIMEDOUT`）。
- **Dns**：`Resolver::Create` + `Lookup(host, ResolveOptions{service, timeout})`，`bytes` 记地址条数。
- **Tls**：单次 TCP 建连后建 `TlsContext`（`ca_pem` 或默认信任库 + `server_name` SNI）并
  `TlsStream::Handshake(deadline.Token())`；整体耗时含 TCP 与握手，detail 记录 ALPN。
- **Http**：`http::Client::Get(url)`，`http_status` 记响应码、`bytes` 记 body 字节，4xx/5xx 仍
  保留 status 但 `ok=false`；`verify_peer=false` 时注入不校验的客户端 TLS 上下文。
- **Icmp / Tracert**：默认关闭（`UVPP_PROBE_ICMP` 开启且宿主允许 raw socket 才可用）。默认构建
  `DetectCapabilities()` 返回 `icmp=false` 与原因，`Icmp`/`Tracert` 返回 `UV_ENOTSUP` 且
  `capability_unavailable=true`，不因无权限阻塞或抛出。

测试 `tests/test_probe.cc` 7 条：TCP 建连耗时与 `kBackground` 额度消耗、UDP 三包收发与 RTT 统计、
DNS localhost、TLS 受信 CA + 主机名握手、HTTP 200/404、ICMP 能力不可用标记；示例
`examples/probe_diag.cc` 打印全部探针结果。默认构型 654 用例 / 77 组，QUIC 构型 675 用例 / 78 组。


---

## 17.61 路由、状态与指标钩子（v3.52.0）

- **`transport::Router`**（`transport_router.h`）：`Create(loop, Options)` 后 `Dial(Endpoint)` 按
  `Options::order` 展开，`Dial(vector<Route>)` 直接使用显式路由；每条路由按 `attempts_per_route`
  重试，单次超时由 `Deadline` 派生 token，调用方取消保持 `UV_ECANCELED`、超时映射 `UV_ETIMEDOUT`。
  失败时若 `fallback=true` 进入下一条路由并上报 `Degraded`，全部失败上报 `Failed`；`fallback=false`
  在首条路由失败立即返回。所有成功结果都是 `Stream`（内部 `RouterStream` 转发全部虚函数），
  因此业务代码的 `Write`/`Read` 不随 TCP/KCP/QUIC 切换而改写；QUIC 分支仅在 `UVPP_HAS_QUIC`
  下编译，未开启时该路由返回 `UV_ENOTSUP` 并按策略回退。
- **`metrics::MetricSink`**（`metric_sink.h`）：统一 `OnCounter/OnGauge/OnHistogram/OnEvent`，
  提供 `NullMetricSink` 与空指针安全的 `Emit*` 辅助；Router 上报
  `transport.dial.attempts`/`success`/`failures`、`transport.bytes_written` 与 `transport.closed` 事件。
- **`ConnectionState` / `ConnectionStateTracker`**（`connection_state.h`）：显式枚举
  `Idle/Connecting/Connected/Degraded/Closing/Closed/Failed`，`Transition()` 去重并回调
  `OnStateChange(previous, next, reason)`；`RouterStream` 在 EOF/Close/Shutdown 时推进关闭态。
- **`BandwidthEstimator`**（`bandwidth_estimator.h`）：pair 内三段式估算——`OnSend` 记在途字节并开启
  区间，`OnAck` 结算已交付字节、区间达到 `min_interval_ns` 时产出样本（max-filter 窗口内取峰值、
  超 `max_sample_age_ns` 失效），`OnStall` 标记 app-limited 并重置区间避免把空闲算成低带宽；
  `SetOnSample` 同步推送样本。`LinkQuality::SetOnSnapshot` 增加快照推送回调，默认空实现。
- **强度与边界**：本机无 `CAP_NET_ADMIN`，`tc netem` 矩阵与验收口径写入 `docs/DEPLOYMENT.md`，
  需在具权限测试机执行；本机以 TCP/KCP 真 socket 回显、回退与状态/指标用例验证功能面。
- **测试与示例**：`tests/test_transport_router.cc` 7 条 `router.*` 用例（三段式估算与回调、
  状态机去重、`LinkQuality` 快照回调、TCP 状态与指标、闭口端口回退、关闭 fallback、TCP/KCP
  同一消息回显），`examples/router_fallback.cc`；默认构型 661 用例 / 78 组，QUIC 构型 682 / 79 组。


## 17.62 取消原因、资源回收与孤儿巡检（v3.53.0）

- **`CancelCause`**（`cancel.h`）：每个取消状态带 `{reason, text}`（`reason==0` 表示未取消）。
  `CancelSource::Cancel(reason=0, text=nullptr)` 的 `0` 归一化为 `UV_ECANCELED`，首次取消获胜、
  后到调用不改原因；`CancelToken::reason()/cause()` 读取。`CancelSource::Derived()` 的父 hook
  把父状态完整原因传给子状态；无 loop 的取消源也同步执行 hooks（修复此前提前 return 导致子源收不到
  取消的问题）。`Deadline` 到点置 `UV_ETIMEDOUT/"deadline"`；`ErrGroup` 把首个成员失败错误码
  作为取消原因传给其余成员。
- **资源回收计数与孤儿巡检**（`resource.h`）：`Snapshot` 增加 `acquired[]`/`released[]`（含 `Slot`
  析构自动归还），`LiveTags(kind)` 返回仍存活的 tag 及数量（按数量降序），`Inspect()` 返回完整
  `Audit{snapshot, tags[], untagged[]}`；`ResetForTest()` 同步清零累计计数。
- **协程帧自动源头**：`Loop::RegisterCoroutine()` 成功登记时 `Acquire(kCoroutine)`，
  `UnregisterCoroutine()`、loop 析构的 `DestroyCoroutines()` 清场路径对称 `Release(kCoroutine)`；
  因此 `resource::Registry::Global().Current(kCoroutine)` 可直接观测在飞协程帧，根任务取消后与
  `LiveCoroutines()` 一起归零。
- **测试**：`tests/test_cancel_resource.cc` 6 条（默认原因/首次获胜、派生继承与父不受影响、`Deadline`
  超时原因、资源计数与孤儿审计、协程帧自动计数与回收、根取消回收子任务后计数回基线）；默认构型
  **667 用例 / 79 组**，QUIC 构型 **688 用例 / 80 组**。


## 17.63 配置快照与 TLV 能力协商（v3.55.0）

### 17.63.1 为什么是"不可变快照 + 原子换指针"

配置读取在 IO 主路径上，不能每次读都抢锁；热更新又必须"要么全部生效，要么保持上一版"。`config::Snapshot`
因此做成发布后不再修改的纯数据结构，`SnapshotStore::Current()` 原子返回 `shared_ptr<const Snapshot>`，
读者拿到后生命周期由引用计数兜住，写入方在互斥区里完成校验、入历史栈与指针替换。

线上格式直接复用 `tlv::`：`version`（tag 1）、`gray`（tag 2）、`values`（tag 3，每条 `key\0value`）按
规范顺序编码，末尾追加 8 字节小端 FNV-1a 校验和。`Parse()` 先验校验和再解析，篡改、截断、重复键都
返回 `UV_EPROTO`；`Apply()` 额外要求版本严格大于当前版本，否则 `UV_EINVAL`，因此重复下发/乱序旧包
不会覆盖新配置。回滚走 `Rollback()`，从历史栈弹出上一版并恢复；`applied`/`rejected` 计数用于运营观测。

灰度表达式是属性布尔式：`canary && !beta`、`region=cn-xa || tier=gold`、支持括号与 `*`。裸标识符
要求属性存在且值不是 `0/false/no`，`key=value` 做精确匹配；语法错误返回 `false`，避免坏规则把全量
流量放进灰度池。

### 17.63.2 caps 的 TLV 子字段与老端降级

`hello`/`hello_ok` 的 legacy `kCaps` 只有一个 8 位位图，无法承载 QUIC、指标等后续能力。v3.55 保留
`kCaps` 位图与 `kMaxP2p`/`kBlockBytes` 原字段，新增顶层 `kCapsTlv`（tag 0x69），其值是嵌套 TLV：
`kFec/kPush/kQuic/kMetrics`。老端解码器不认识 tag 0x69，会忽略它，只按位图工作——新能力自然关闭，
旧能力不受影响。新端解码时已知子字段覆盖位图，未知子字段原始字节存入 `Caps::extra`，再次编码时用
`tlv::Writer::WriteRaw` 逐字节写回，保证中间节点转发不丢扩展。

服务端 `Greet` 用 `IntersectCaps(hello.caps, server->options.caps)` 得到协商结果：fec/push/quic/metrics
取逻辑与，`max_p2p` 取双方非零较小值，`block_bytes` 沿用服务端声明；结果写入 `hello_ok.caps`，并
通过 `Session::capabilities()` 暴露给业务，业务不需要自己再解析握手帧。

## 17.64 TLS 证书生命周期与信令密钥轮转（v3.56.0）

**TLS 证书生命周期**（`include/uvpp/tls.h`）：

- `TlsOptions::expiry_warning_days`（默认 30）与 `not_after` 解析：`UseCertificatePem()` 记录叶子证书
  `X509_get0_notAfter` 的 Unix 秒；`NotAfterUnix()`、`ExpiresWithin(days, now)`、`ExpiringSoon(now)`
  允许业务注入时钟，驱动过期预警指标。无证书时 `NotAfterUnix()` 返回 0、预警恒 false。
- **多证书 SNI**：`AddCertificatePem(server_name, cert_pem, key_pem)` 登记精确名或 `*.` 通配；
  `SSL_CTX_set_cert_cb` 回调按 `SSL_get_servername` 先精确后通配选择证书，未命中回退默认证书。
  登记时用 `X509_check_private_key` 校验配对，避免把坏组合拖到握手期才暴露。
- **套件白名单**：`TlsOptions::cipher_list`（TLS 1.2 及以下）与 `ciphersuites`（TLS 1.3），或
  `SetCipherSuites()` 动态设置；OpenSSL 拒绝未知/弱配置时返回 `UV_EPROTO`，`Create()` 传播错误
  返回空指针，不留下半配置的 context。
- **轮换模型**：按计划保持“换 context”而非原地 reload。服务端监听回调捕获当前 `shared_ptr<TlsContext>`；
  切换到新 context 后新连接使用新证书，已建立连接各自持有旧 context 不受影响（测试用两段式会话钉住）。

**应用层帧加密与 `kRekey`**（`include/uvpp/signaling.h`）：

- 配置 `cipher_key`（32 字节 raw；空 = 明文）。`FrameCipher` 以 HMAC-SHA256 派生 `c2s`/`s2c` 独立方向密钥，
  AES-256-GCM 的 nonce = `8 字节 0 + 8 字节大端方向计数器`，AAD 绑定版本/类型/去掉 `kEncrypted` 的
  flags/seq/ack/request_id。启用加密后明文帧（降级）或未启用时密文帧一律 `UV_EPROTO`。
- `Rekey{key_id, key, ack}`：`Server::Rekey()` 为每个在线会话生成随机 32 字节新 key 与递增 `key_id`，
  用旧 key 发出；服务端随后切到新 key 发送，但保留 `previous_cipher` 仅解密轮转过渡期内客户端尚未
  感知 rekey 时发出的旧 key 在途帧；客户端收到后切新 key 并用新 key 回 ack，服务端校验 `key_id`
  后丢弃旧 key。计数器只在 seal/open 成功后递增，失败尝试不会破坏下一帧 nonce。
- 可观测：`Session::key_id()` / `Client::key_id()` 暴露当前密钥编号；重连时客户端把 `key_id` 归零，
  以新握手对应的初始密钥重新开始nonce 序列。

## 17.65 BufferChain、池水位与 PCDN 接收窗口背压（v3.57.0）

**零拷贝链式缓冲**（`include/uvpp/buffer.h`）：

- `BufferChain::Segment{buffer, offset, length}` 共享持有 `shared_ptr<const ByteBuffer>`，链本身只维护
  段表与总字节数，`Append(buffer)` / `Append(buffer, offset, length)` / `Append(other)` 都不复制载荷。
- 视图：`BuildIoVec()` 生成 `std::vector<uv_buf_t>`（指向仍存活的段内存，可直接喂 `uv_write`/`writev`）；
  `Views()` 生成 `std::vector<std::string_view>` 供 `WriteV` 使用；`Consume(n)` 前向推进游标并可丢弃
  已耗尽段，`CopyTo(span)` / `Flatten()` 只在需要连续内存时拷贝。
- `Stream::WriteChain(chain, token)` 逐段调用 `WriteShared(segment.buffer, segment.View(), token)`，
  因此库写路径依旧零拷贝且与逐段写字节等价（测试用 `MemoryStream` 对 `WriteChain` 与 `WriteV(Views())` 比对）。

**内存池水位**（`ByteBufferPool`）：

- `Stats` 记录活跃缓冲数与容量字节、峰值、缓存区字节（`cached_bytes`）、水位事件数；`Acquire` 从空闲表
  复用或新建时增加活跃账，`Release` 归还时扣减活跃并累加缓存字节，超类上限/过大直接释放计 `dropped`。
- `SetWatermark(high, low)`：`in_use_bytes >= high` 且此前未越线时置 `over_watermark_` 并递增
  `watermark_events`；回落到 `low` 以下才复位，避免高水位附近抖动重复告警。`OverWatermark()` 可被
  接收队列/业务轮询作为背压信号，`Trim()` 同步扣减 `cached_bytes`。

**PCDN 多流窗口背压**（`p2p::Mux`）：

- 已有信用制窗口（`kOpen` 携带窗口、`kData` 消耗发送额度、`Read()` 消耗一半窗口自动回 `kWindow`）
  之外，新增显式暂停：`PauseReceive(stream)` 后 `Read()` 仍正常取数据，但已消耗额度只累积在
  `pending_window` 不宣布；对端 `send_window` 耗尽后 `Write()` 返回 0（不是错误），即上游停止发片。
- `ResumeReceive(stream)` 一次性补发聚合 `kWindow(pending_window)`，对端恢复发送；`ReceivePaused()` /
  `PendingWindow()` 可观测。`window_updates_sent` / `window_updates_received` 计入 `MuxStats`，
  未知流调用两个控制方法返回 `UV_ENOENT`。

## 17.66 片级加权发送队列、未知报文限速与 LoopPool 亲和（v3.58.0）

**WeightedQueue**（`include/uvpp/throttle.h`）：

- 与按流限速的 `Limiter` 互补：同一个发送口上三档之间按 WFQ 虚拟完成时间排序。每片进入时记录
  `finish = max(vtime[p], virtual_now) + bytes / weight[p]`，`TryPop` 每次弹队首 `finish` 最小的档；
  权重 4:1:1 时高优吞吐约 4 倍、低优由自己的完成时间兜底不会饿死。入队只移动 `BufferChain` 的
  shared_ptr 段视图，不复制载荷；队列总字节超过 `max_queued_bytes` 时返回 `UV_ENOBUFS` 并记
  `queue_cap_rejections`。
- pacing 可选：`pacing_rate_per_second > 0` 时内部持有 `TokenBucket`（默认 burst `max(rate*1%,1)`），
  `TryPop` 需要整片字节令牌才出队，否则不改队列并累加 `pacing_waits`；`NanosUntilNext` 给出 `TokenBucket`
  计算的等待纳秒数。`TakeStats` 返回各档片数/字节、入队片数、上限拒绝、pacing 等待并累加计数。

**未知报文限速 + CookieGuard**（`include/uvpp/p2p.h`）：

- `Options::unknown_rate_per_second/unknown_burst` 构造独立的 `TokenBucket`，只拦"短于 8 字节的
  未知报文"以及"无会话/backlog 满/Adopt 失败的拒收报文"；被拦时 `unknown` 与
  `unknown_rate_limited` 同时加一，`datagrams == stun + nat + kcp + unknown` 的守恒不被破坏。
- `CookieGuard::Create(options)` 校验窗口/阈值/放大系数，空 `secret` 用系统随机源生成 32 字节。
  `Issue(peer, now)` 返回 `SHA-256(secret | peer.ToString() | window)[:16]`；`Verify` 常量时间比较，
  回看 `previous_windows` 个窗口；`RequiresProbe(req_bytes, resp_bytes)` 在响应超过
  `large_response_threshold` 且大于请求 `amplification_factor` 倍时要求先经 cookie 探测。

**LoopPool 角色标签与可选亲和**（`include/uvpp/loop_pool.h`）：

- `LoopRole{kIo,kCompute,kAuxiliary}`；`roles` 为空全部 `kIo`，非空必须与解析后的 worker 数一致，
  非法长度/枚举值创建返回 `UV_EINVAL`。`RoleOf`/`ForRole`/`CountRole` 提供无状态选路。
- `cpu_affinity` 开启后，`Start()` 向每个 worker Post 一次性任务，在 worker 自身线程用
  `uv_thread_self()` + `uv_thread_setaffinity` 设置按 CPU 字节的 cpumask（`requested_cpu < 0` 跳过）。
  越界 CPU 记 `UV_EINVAL`，平台不支持记 libuv 返回码；所有失败只累计 `AffinityReport{failed,last_error}`
  并在 `Affinity()` 暴露，不改变 `Start()` 成功语义。

## 17.67 http::Pool 有界并发与 net::PathMtu（v3.59.0）

**http::Pool**（`include/uvpp/http_pool.h`）：

- `Pool` 持有一个 `http::Client` 与 `Map<string, unique_ptr<Bucket>>`：每个 origin 的 Bucket 带
  `Semaphore(max_per_origin)` 与在途计数，全局再有 `Semaphore(max_total)`。请求按 origin→全局
  固定顺序取许可（取消时归还已取部分），完成后先还全局再还 origin；满额请求在 `Acquire` 上 FIFO
  排队，`stats().queued_waits` 记录发生过等待的次数，因此不会有无限并发建连。
- `Prewarm(url, count)` 逐条获取全局许可后调用 `Client::Prewarm` 建立并回收空闲连接，遵守总并发
  上限；`IdleConnections()` 汇总全部 origin，`Origins()` 分桶给出 limit/in_flight/idle/requests/
  completed/reused。`Client::Connect` 成功（TCP+TLS）后累计 `connections_created_`，由
  `Pool::stats().new_connections` 暴露；`ClientResponse::reused` 汇总为 `stats().reused`，复用率
  = `reused / completed`。
- `Client::Prewarm` 对每个连接执行与普通请求相同的 `Connect`（DNS/拨号/TLS 握手 + ALPN），用
  `Connection::Create` 包装后 `Recycle` 进 per-origin 空闲表，受 `max_idle_per_origin` 与
  `idle_timeout` 既有规则约束。

**net::PathMtu**（`include/uvpp/path_mtu.h`）：

- 状态机保存 `current_mtu`（当前发送上限）、`candidate_mtu`（下一探测尺寸）、`confirmed_mtu`
  （已确认成功档）、`converged`、`blackhole_detected`、`last_activity`、`next_probe_at`。
  `NextProbe(now)` 只有在收敛前、已过探测间隔、且距最后业务流量不少于 `idle_gate_nanos` 时返回
  `candidate_mtu`；有业务流量时返回 nullopt 并累加 `idle_deferred`。
- `OnProbeResult(size, false)` 立即把候选与当前 MTU 下调 `step`（不低于 `min_mtu`），让发送侧马上
  停止发超大包；降到下限仍失败则收敛在 `min_mtu`。`OnProbeResult(size, true)` 确认并收敛。
  `Apply(KcpStream&)` 通过 `KcpStream::SetMtu` 把当前值写入 KCP 会话的 ikcp mtu（KcpConn 同步更新
  `config.mtu`），`KcpStream::Mtu()` 可回读。
- `SetDontFragment(Udp&, bool)` 通过 `Udp::NativeSocket()` 取得原生 fd，在 Linux 设置
  `IP_MTU_DISCOVER`（`IP_PMTUDISC_DO`/`WANT`），在 BSD/macOS 设置 `IP_DONTFRAG`，Windows 设置
  `IP_DONTFRAGMENT`；不支持的平台返回 `UV_ENOTSUP`，无效 socket 返回 `UV_EBADF`。

## 17.68 跨节点 trace-id、协程帧观测与 loop 阻塞看门狗（v3.60.0）

**trace::TraceId**（`include/uvpp/trace.h`）：

- `TraceId{uint64_t hi, lo}` 对应 32 个小写 hex 字符；`ToHex` 无效 ID 输出 32 个 `'0'`，
  `Parse` 只接受恰好 32 位 hex（大小写均可），长度/字符非法返回 `UV_EINVAL`。`Generate()` 用
  `RandomBytes` 16 字节，失败退化为 `MonotonicNanos ^ 常量` 与原子计数器混合，保证非全零。
- 线程局部 `Current()`/`SetCurrent()` 保存当前上下文，`Scope` RAII 构造时设置、析构恢复旧值；
  `Recorder` 加锁保存 `Event{trace,node,message,timestamp_ns}`，`ForTrace` 按记录顺序返回同
  trace-id 的全部事件。跨节点载体：文本头固定 `x-uvpp-trace-id`（`Carrier = map<string,string>`，
  `Inject` 对无效 ID 删除键，`Extract` 对缺失/坏头返回无效 ID），二进制用 TLV tag `0x7F`
  （`WriteField` 写 hex 字符串，`ReadField` 解出）。不引入 OpenTelemetry/OTLP 依赖。

**stall::Watchdog 与协程帧计数**（`include/uvpp/stall.h`）：

- `WatchdogOptions{stall_threshold=200ms,poll_interval=20ms}`；`Create(loop, options, cb)` 校验
  loop 与正数间隔，`Start()` 必须在 loop 线程调用（创建并启动重复 `Timer`），定时器回调读取
  `MonotonicNanos()` 计算与上次心跳间隔并更新 `max_gap_ns/last_gap_ns/loop_beats/live_coroutines`。
- 心跳线程每 `max(poll_interval/2, 1ms)` 检查 `now - last_beat > threshold`，进入 stall 只报一次
  （`in_stall_` 去重，恢复后复位），`AlertCallback` 在心跳线程执行并携带 `gap_ns` 与当时
  `Loop::LiveCoroutines()`。`Stop()` 原子置停并 join 心跳线程，再把停止定时器投递到 loop 线程；
  `~Watchdog` 调用 `Stop()`。
- C++20 无栈协程没有独立栈，因此不提供 Guard Page；`Loop::Metrics` 新增 `live_coroutines`，
  `GetMetrics` 填充 `Loop::LiveCoroutines()`，配合 Watchdog 定位未回收协程帧。

**chaos 测试注入**（`tests/chaos.h`，仅测试二进制）：

- 确定性 `mt19937_64(seed)` 按 drop → delay → duplicate → corrupt 顺序应用规则，`Outcome` 记录
  offered/delivered/dropped/duplicated/corrupted/delayed/total_delay_ms，`Apply` 返回每份
  `Delivery{payload,corrupted,delay}`；不进入 `uvpp` 库或安装头。

## 17.69 统一日志抽象与可选 Mars xlog 适配（v3.61.0）

**log::Logger / log::Sink**（`include/uvpp/log.h`）：

- `Level` 为 `kTrace < kDebug < kInfo < kWarn < kError < kFatal`，`Record` 携带级别、单调/墙钟纳秒时间戳、
  线程 id、tag 与消息；`Sink::Write(const Record&) noexcept` 是唯一后端接口，`Sink::Flush() noexcept`
  默认空实现。`Logger` 用原子变量保存级别与 `std::shared_ptr<Sink>`（`SetSink` 原子替换并保留旧后端到
  调用方释放），统计 `written/filtered/no_sink/failed` 全部原子累加；`Log` 无 try/catch（库禁用异常），
  对空 Sink 或级别过滤只计数，不改变业务错误码。`Default()` 的默认 Sink 为空实现，方便核心代码零依赖接入；
  `MemorySink` 提供线程安全记录保存、按级别统计与清空，测试与示例可直接替换默认后端。
- `MarsXlog` 以 PIMPL 隔离 Mars 头文件，仅在 `UVPP_HAS_MARS_XLOG` 时包含 `mars/xlog/xlogger_interface.h`；
  `Create(Options)` 映射 `XLogConfig`（目录/前缀、缓存目录、异步/同步、压缩级别、单文件大小、存活期、
  控制台开关），用 `NewXloggerInstance(config, TLogLevel)` 获取分类，`Write` 填充 `XLoggerInfo`
  （级别/时间/线程/文件 tag/函数/行）后调用 `XloggerWrite`；`Flush/Close` 分别调用 `Flush` 与
  `ReleaseXloggerInstance`，析构自动关闭。关闭开关时整个类退化为返回 `UV_ENOTSUP` 的 stub，
  `available()` 为 false。
- 构建：`UVPP_LOG_MARS_XLOG` 默认 OFF；开启时 `find_path` 查找 `mars/xlog/xlogger_interface.h`，
  `find_library` 查找 `UVPP_MARS_XLOG_LIBRARY` 或 `xlog/marsxlog`，缺失时配置期直接失败，避免静默漏链。
  Mars xlog 本身跨 Windows/Linux/Android/iOS/macOS，适配层只用标准 C++ 与 Mars 公开 C 接口，不引入新依赖。

## 17.70 轻量无依赖指标框架（v3.62.0）

**句柄与注册表**（`include/uvpp/metrics.h`）：

- `Kind{kCounter,kGauge,kHistogram}`、`CoreCategory{kConnection,kTransport,kCache,kHolePunch,kCustom}`、
  `MetricMeta{name,description,kind,category,bounds}`。`Counter`/`Gauge` 内部是单个 `std::atomic<int64/uint64>`；
  `Histogram` 用固定桶上界和 `unique_ptr<atomic<uint64>[]>` 桶计数（上界个数 +1 个 +Inf 桶），
  `Observe` 通过 `lower_bound` 定位桶、relaxed 原子递增计数并用 CAS 原子更新 double 总和。
- `Registry` 构造函数预注册四类核心指标并暴露 `core()` 句柄指针；`AddCounter/AddGauge/AddHistogram`
  校验名字非空、不重名、直方图 bounds 严格递增。`metadata()` 加锁返回元数据快照，`size()` 返回注册总数。
  框架不依赖 OpenTelemetry/Prometheus，也不全局隐式注册，业务/组件按需持有 `Registry` 或其句柄。
- `Reporter`：`ReporterOptions{interval,delta,sample,callback}`；后台线程在 `interval` 到期后调用
  `BuildBatch`，在 `Reporter` 互斥下按注册顺序快照全部指标：delta 模式下 counter 记录上次原始值并求差
  （回绕时取当前值），histogram 保存上次 count/sum/buckets 并逐桶求差，gauge 恒输出当前值；
  每个 `MetricSample` 带 `sequence`，业务采样回调可据它做 `MaxKeys` 等批次级策略。`ReportNow` 同步
  执行同一路径，`Start/Stop` 幂等，`stats()` 暴露 reports/emitted_samples/filtered_samples/callback_failures。
- `UVPP_METRICS=OFF` 时 CMake 定义 `UVPP_HAS_METRICS=0`，头文件里的句柄方法变成空内联函数，
  不产生原子操作和分支；`metrics.cc` 仍提供链接符号但默认不创建任何全局实例。

## 17.71 自研 mmap 环形缓冲日志插件（v3.63.0）

**历史插件（v5.92 起并入统一 FileSink）**：早期独立 `MmapSink`（`log_mmap.h`）已删除，其 mmap 环形 WAL、崩溃恢复与 `prefault` 能力全部内置到唯一文件 Sink `FileSink`，无需构建开关。以下为旧设计记录：~~`MmapSink` 默认可选~~，
`src/log_mmap.cc` 走 stub 分支（`available()==false`，`Create/Write/Flush` 返回 `UV_ENOTSUP`）；开启时由
CMake 对 `src/log_mmap.cc` 单独定义 `UVPP_HAS_LOG_MMAP=1`，不依赖 Mars 头文件/库。跨平台映射封装在
`MappedFile`：POSIX `open+ftruncate+mmap/msync/munmap`，Windows `CreateFileW+CreateFileMappingW+
MapViewOfFile/FlushViewOfFile`。

**数据布局与写入路径**：mmap 文件 = 4 KiB `RingHeader{magic=UVLR,version,ring_size,write_pos,flushed_pos}`
+ `ring_bytes` 数据区。`Write(Record)` 构造 `FrameHeader{magic=UVRF,payload_len,checksum=FNV32}`
+ payload（level u8、timestamp_ns u64、thread_id u64、tag_len u16、msg_len u32、tag bytes、message），
在 `ring_mutex` 下检查 `ring_size - (write_pos - flushed_pos) >= frame.size()`，从 `write_pos % ring_size`
写入并在越界时拆成两段，随后推进 `write_pos` 并持久化头部。环形缓冲满返回 `UV_ENOBUFS`，已关闭/IO 错误
返回 `UV_EBADF/EIO`；按 `Options::fallback` 可选转发兜底 Sink 并计数。

**刷盘、滚动与恢复**：`FlushInternal` 在 `flush_mutex` 下快照未刷区间（`CopyPendingLocked` 处理环形回绕）、
`ParseFrames` 校验 magic/FNV/长度并渲染文本行，`AppendToArchive` 按行检查 `max_file_bytes` 滚动后写入
当前归档（文件名 `<prefix>_<YYYYMMDD>_<seq6>.log`），成功后推进 `flushed_pos`；跨日触发重开新文件。
`CleanupArchives` 排除当前文件按最后写入时间清理超 `max_keep_days` 与只保留最近 `max_keep_files` 个文件。
`Create()` 加载头部，若 `write_pos/flushed_pos` 校验非法则重置；对上次残留的未刷区间直接 `RecoverPending`
追加到归档并累计 `recovered_frames`，实现强杀后恢复最后日志。后台 `FlushLoop` 以 `flush_interval`
周期调用 `FlushInternal`，`Close()` 停线程、最终排空、`msync`/解除映射并可重复调用。

## 17.72 核心组件真实指标接入与 BridgeSink（v3.64.0）

**为什么需要桥接层**：v3.62 的 `metrics::Registry` 提供了预注册句柄与 `Reporter`，但既有组件用的是
v3.52 的 `metrics::MetricSink`（字符串事件）或直接维护自己的 `Stats`。两种形状不能自动互通，于是
`Router` 的连接/字节事件、`piece::Cache` 的命中/淘汰、`ice::Agent` 的检查结果都只能靠测试手工累加。
v3.64 补的是"真实事件 -> 预注册句柄"这最后一公里，同时不把 Registry 全局化，也不改变旧接口。

**BridgeSink 的边界**：`metrics::BridgeSink` 实现 `MetricSink`，持有 `const CoreMetrics*`（构造时从
`Registry::core()` 取得）。`OnCounter/OnGauge/OnHistogram/OnEvent` 用固定名称的 `if/else` 链直接映射到
预注册句柄；不加锁、不做 map 查找、不在热路径分配。`Registry` 由调用方管理生命周期且必须比 sink 活得久；
`Registry* == nullptr` 时所有事件只累计 `unmapped`，便于先接线后开关。未识别的名称不影响生产者，
只让 `stats().unmapped` 增长，避免静默丢弃又不在热路径失败。连接关闭时活跃连接用
`Gauge::DecNonNegative()`（CAS 到 0 为止），这样重复 close 或漏掉 open 也不会把活跃数减成负数。

**组件接入方式**：`transport::Options::sink` 本来是 `shared_ptr<MetricSink>`，业务传
`std::make_shared<metrics::BridgeSink>(&registry)` 即可；`RouterStream::Read` 补发 `transport.bytes_read`，
与 `bytes_written` 对称。`piece::CacheOptions::metrics` 与 `ice::AgentOptions::metrics` 直接接收
`const CoreMetrics*`：前者在 `Put/Find/EvictUntilWithinBudget/Erase/EraseGroup/Clear` 更新缓存句柄，
后者在 DoTransaction 每次发送计 STUN 请求、在 ConnectControlling/HandleRequest 计 pair 成功失败与
检查耗时、选中 relay 通路时计降级。二者都用 `#if UVPP_HAS_METRICS` 包裹，编译关闭后热路径不生成任何
分支/原子操作；默认 `nullptr` 时只有一个可预测的指针判断，无额外分配。既有 `CacheStats`/`ice::Stats`
保持原样并继续累加，指标句柄是额外的汇聚视图，不替换组件原有的细粒度统计。

## 17.74 跨场景按 tag 观测（v3.74.0）

**问题**：`metrics::Registry` 的核心句柄是全局标量，`BridgeSink` 也把 `Router` 事件汇到同一组数字，
无法回答"客户端连接的 RTT/重传率 vs P2P 打洞成功率 vs 服务器间同步"各自如何。把 `tag` 塞进指标名会
制造无界字符串键，把租户/远端地址带进标签又会造成高基数爆炸。

**固定维度设计**：`transport::ScenarioMetrics` 使用 `4 个 ConnectionTag × 7 个 Kind` 的固定原子桶，
标签只由枚举拼成 `tag=client` 等短串（快照保留 transport 细分，但注册到 Registry 的按 tag 聚合指标
只有 4 组）。热路径是一个 `atomic` 的 relaxed 加/减，无锁、无 map 查找、无堆分配；`active` 与
`pending_requests` 用 CAS 夹到非负，重复 close 不会下溢。比率字段在快照中由其计数推导：
`RetransmitRate = retransmits / tx_packets`（钳位到 [0,1]），
`HolePunchSuccessRate = succeeded / (succeeded + failed)`；Registry 的 gauge 以千分比
（`*_permille`）输出，避免把浮点计数塞进 int64 gauge。

**数据来源**：`ScenarioMetrics` 本身是 `metrics::MetricSink`，可同时喂给 `Router::Options::sink` 与
`ConnectionManager` 的 sink；它解析 `tag=` 与 `transport=`/`kind=` 标签。`ConnectionManager` 的
`transport.connections.active` 沿用 v3.67 的 delta 语义，因此 `OnGauge` 对它做非负增量；连接
opened/closed 由同名的 OnCounter 记账，OnEvent 不重复计数。`RouterStream` 的 legacy
`transport.closed` 单独记入 `streams_closed`，避免与统一连接的 `transport.connection.closed` 重复。
`ice::AgentOptions::metric_sink` 在原 `CoreMetrics*` 之外额外发带标签打洞事件（STUN 请求、pair
成功/失败、check_ms、relay 降级）；`rpc::Options::metrics` 用 `ScenarioMetrics::PendingScope`/直接
加减把客户端在途与服务端活动请求计入 pending。

**标签化 Registry**：`MetricMeta`/`MetricSample` 新增 `labels` 字段；`Registry::AddLabeled*` 以
`(name, labels)` 为唯一键注册，同名不同标签可并存；`Reporter` 的差量缓存键从 `name` 改为
`(name, labels)`，否则同名的 client 与 p2p_peer 会互相吃掉差量。未打标签的既有指标写法/输出完全不变。
`UVPP_TRANSPORT_METRICS=OFF` 时不编译源文件、不定义类型，轻量构型零成本。

**示例**：`examples/deploy_scenarios.cc` 在同一事件循环内创建三个 `Node` 角色（client 监听/拨号、
p2p 连接 Adopt、server_to_server 独立监听/拨号），把同一个 `ScenarioMetrics` 实例作为 sink，执行
真实回显后按 tag 打印统计并展示打洞/RTT/重传的构造数据。

## 17.75 KCP conv 协商、会话 Tag 与节点分配表（v4.03.0）

> 已被 v4.17 取代：32 位 conv 与 UVKC 协商接口已删除，KCP 只保留 64 位 conv（见 §17.89）。本节为历史设计记录。

**问题**：原 KCP 流直接使用调用方指定的 `conv`，节点上两个并发会话可能选到同一个 conv，或者重启后
旧对端的包误命中新会话；同时连接迁移需要一个由握手绑定、会话销毁即失效的 4 字节 Tag 作为明文路径的
辅助校验。v4.03 先把"协商一个不冲突的 conv 并绑定 Tag"做成独立、可测试的状态机，再接入监听侧入口。

**节点分配表**：`KcpSessionRegistry` 以节点为单位维护 active/pending conv。发起方分配高 16 位 `a`，必须在
本节点活跃/待确认 conv 的高位中无冲突；响应方分配低 16 位 `b`，保证低位无冲突。内部除 map 外另维护
`active_high16_`/`active_low16_` 与 `pending_high16_`/`pending_low16_` 位图，使分配/检查为 O(1) 均摊，
65536 个候选全占用时返回 `UV_EADDRINUSE`（不无限自旋）。所有入口由同一互斥锁串行化，`ConfirmInitiator` 与
`OfferResponder` 发现 conv 已存在时按 `peer_id` 分流：同 peer 返回 `kReconnectSamePeer`（不覆盖已有 active
记录），不同 peer 返回 `kConflictPeer`，pending 中返回 `kPending`；`ReleaseConv` 幂等，`ReleaseAll` 供节点关闭清理。

**控制报文**：`KcpControlMessage` 是唯一线上格式，Ping/Pong 共用：`magic="UVKC"`(4) + `version=1`(1) +
`type`(1) + `flags`(1，bit0=accept) + `reserved`(1) + `a`(LE16) + `b`(LE16) + `session_tag`(LE32) +
`challenge`(LE64) 固定 24 字节，随后依次为 `peer_id`/`session_token`/`signature` 三个 LE16 长度前缀字段。
解码对版本、类型、flags、截断、尾随字节与上限（单字段 ≤4096、整包 ≤16384）严格拒绝并返回 `UV_EPROTO`；
`session_tag` 允许 `0x00`，按完整 32 位二进制比较。`IsKcpControl` 只检查 magic 前缀，供 `KcpListener`/`p2p::Socket`
在解析 KCP 数据包前分派，避免控制包被当作非法 KCP 报文丢弃。

**协商状态机**：`KcpConvNegotiator` 持有 registry 与 `KcpConvOptions{enable_conv_negotiation, handshake_timeout,
authenticator}`。发起方 `BeginInitiator(peer_id, token, now_ms)` 先 `AllocateInitiator` 取得 `a`，再用
`RandomBytes`（CSPRNG）生成 4 字节 `session_tag` 与 8 字节 `challenge`，组装 Ping、可选 `Sign` 后编码；任一步失败
都 `ReleaseInitiator`，不残留 pending。响应方收到 Ping 后 `OfferResponder` 分配 `b`：`kReserved` 时 `Activate`
并回 PONG `accept=1`；`kReconnectSamePeer` 也回 `accept=1` 且置 `reply.reconnect=true`（不覆盖 active）；冲突、
pending 冲突或耗尽回 `accept=0` 并带负错误码，绝不 `Activate`。发起方收到 Pong 先校验 challenge/a/tag/peer_id，
`accept=0` 时 `ReleaseInitiator` 返回 `UV_ECONNREFUSED`；成功则 `ConfirmInitiator`+`Activate` 并置 `established=true`。
`SweepExpired(now_ms)` 仅清理超时 pending，不误删 active。存在 `KcpControlAuthenticator` 时 Pong 会复制 Ping 的
`session_token`，由 authenticator 对 Pong 再 `Sign`/`Verify`，任一验签失败即丢弃控制包。

**监听侧接线**：`KcpListener` 与 `p2p::Socket` 通过 `AttachConvNegotiator`/`AttachKcpConvNegotiator` 挂载共享 negotiator，
要求 `enable_conv_negotiation=true` 且非空。收包入口先用 `IsKcpControl` 分派，`HandleControl` 返回应答时用原 socket
回发；`KcpListener` 协商模式下仅允许 registry `IsActive(conv)` 的新会话进入 `Adopt`，会话因超时/关闭被回收时
调用 `ReleaseConv`。未挂载 negotiator 的监听器完全保留旧 raw KCP 行为（既有用例不受影响）。该能力整体受
`UVPP_KCP && UVPP_KCP_CONV_MIGRATION` 控制，关闭时公共头为空壳、源文件不编译、宏定义为 0。

**边界**：v4.03 只交付控制面协商与会话创建入口；`KcpStream` 客户端自动完成 Ping/Pong 协商的便捷入口、
协商后 `primary_remote`/`peer_id`/`session_tag` 访问器，以及密文认证/明文 Tag 两条数据面迁移路径分别由
v4.04/v4.05 计划推进，不在本版伪造未实现的能力。

## 17.76 KCP 密文认证迁移与明文 Tag 可选迁移（v4.04.0）

**问题**：v4.03 解决了 conv 协商与 Tag 绑定，但移动端从 Wi-Fi 切到蜂窝后源地址变化，KCP 仍向旧
`primary_remote` 发送 ACK/重传；同时公网迁移不能只凭 4 字节 Tag，必须有认证与防重放，而纯内网/旧对端
又需要可控的明文兼容路径。v4.04 在 `UVPP_KCP && UVPP_KCP_CONV_MIGRATION` 下新增 `kcp_migration.h/.cc`，
把"会话内报文编解码 + 迁移判定"收敛为一个状态机，由 `KcpStream`/`KcpListener`/`p2p::Socket` 接线。

**两种线路格式**（都保留首 4 字节外层 conv，监听侧分用逻辑不变；内层 ikcp 数据报仍带自己的 conv）：

- 密文：`conv(4) + "UVKE"(4) + version=1(1) + flags=0(1) + reserved=0(2) + provider-sealed bytes`。
  `KcpMigrationOptions::payload_auth=true`（默认）时始终走密文；AAD 固定前缀 `"uvpp-kcp-aad-v1"` + 版本 +
  flags + conv LE32 +（`peer_id_as_aad=true` 时）peer_id 长度与内容；密文载荷中**不携带** `session_tag`，
  认证是唯一信任根。`KcpAuthProvider` 由业务注入（通常包 AEAD），`DeriveKey(session_token)` 在会话建立时
  调用一次；缺 provider、空 token 或派生空密钥都在 `Create` 阶段 fail closed，不会回退成明文。
- 明文 Tag：`conv(4) + session_tag(4) + ikcp datagram`，仅当 `payload_auth=false` 且
  `kcp_plain_auto_migrate=true` 时启用；Tag 0 合法，按完整 32 位比较。该路径不提供机密性与来源认证，
  只防误命中/扫描，默认关闭，公网禁用。关闭时来自新地址的 raw 包计 `migrate_refused_plain` 并丢弃，
  来自 `primary_remote` 的 raw 包保留旧行为直接交付。

**窗口与迁移规则**：`KcpSequenceWindow` 位图窗口长度 clamp 到 64..65536，最大序号用 `int32_t` 模差比较以
支持 uint32 回绕；`Check` 返回 `kFresh/kDuplicate/kTooOld/kTooFar`。主地址来包只 `Observe`（KCP 本身会重传
重复序号，不能当重放拒绝）；来自其他地址的包先完成密文认证/Tag 校验与 KCP ≥24 字节、conv 匹配，再要求
`Check(sn)==kFresh`，随后检查 `migrate_min_interval`（默认 2000ms；首次迁移不限，时钟倒退 `now < last`
也拒绝并计 `rate_limited`）。通过后 `CommitFresh` 并把 `primary_remote`/`migrate_last_time` 更新为新地址，
本次解包出的 KCP 载荷照常交给 `KcpConn::Input`，后续 ACK、重传与新发送全部走新地址；被拒绝的包不改变
任何会话地址状态。`HandleIncoming` 单线程使用，公共方法不加锁。

**接线**：`KcpSessionRegistry` 的 active 记录新增 `session_token`（`Activate` 第 4 参数默认空），Ping/Pong
激活时写入；`KcpStream::ConfigureMigration(peer_id, session_token, session_tag, options, provider)` 建立
状态机并暴露 `primary_remote()`/`peer_id()`/`session_tag()`/`migration_stats()`，出站 KCP 数据报统一经
`EncodeOutgoing`，入站先经 `HandleIncoming` 再解包喂给 `ikcp_input`，迁移成功时更新底层会话对端地址；
8 字节 FIN 仍按原样发送以保持旧对端兼容。`KcpListener::ConfigureMigration` 与
`p2p::Socket::ConfigureKcpMigration` 要求先挂载协商器，对新 `Adopt` 会话从 registry 取 peer_id/token/tag
自动装配，装配失败计 `kcp_rejected` 不接纳会话。指标方面 `ScenarioCellSnapshot`/`ScenarioTagSnapshot`
新增 `kcp_migrate_secure`/`kcp_migrate_tag`/`kcp_migrate_refused_plain`/`kcp_migrate_invalid_tag`，并按
`tag` 与 transport 维度注册 `uvpp.kcp.migrate_*` 导出指标。

**边界与后续**：本版交付数据面双路径与被动监听/p2p 接线，不伪造客户端自动完成 UVKC Ping/Pong 的高层
入口（仍留给 v4.05 的便捷 API）；密文提供者由使用方选择与实现，uvpp 不新增 TLS/OpenSSL 依赖；FIN 未纳入
迁移认证、沿用原有 8 字节报文；明文 Tag 的防重放/限流弱于密文路径，不能作为公网安全边界。统一 P2P
打洞阶段的多传输能力协商、最终协议选型与 QUIC 迁移见 `docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`。

## 17.77 KCP 自动协商建连入口与生命周期收口（v4.05.0）

> 已被 v4.17 取代：32 位 conv 与 UVKC 协商接口已删除，KCP 只保留 64 位 conv（见 §17.89）。本节为历史设计记录。

**问题**：v4.03/v4.04 提供了 `KcpConvNegotiator`、registry 与迁移状态机，但调用方仍要自己
创建 UDP socket、编码/重发 Ping、解析 Pong、计算 conv、创建 `KcpStream` 并调用
`ConfigureMigration`；同时客户端 conv、p2p 被动会话关闭后缺少 registry 释放点。v4.05 把
这些步骤收敛为两个协程入口，并补齐取消/超时清理。

**公共入口**：`KcpNegotiatedDialOptions` 聚合 `peer_id`、`session_token`、`negotiator`、
`config`、`migration`、`provider`、`socket_options`（仅独立拨号使用）、`retry_interval`
（默认 200ms）与 `max_attempts`（默认 3）。`KcpStream::DialNegotiated(loop, remote, options,
token)` 与 `p2p::Socket::DialKcpNegotiated(peer, options, token)` 均返回
`Task<Result<std::shared_ptr<KcpStream>>>`，纯错误码、无裸指针。

**独立拨号流程**：校验参数与 `payload_auth` 对应 provider（缺 provider 直接 `UV_EINVAL`，
fail closed）→ 创建并 `Connect(remote)` 的 UDP socket（内核过滤非对端报文）→
`BeginInitiator` 生成 Ping 并解析 `a` → 在 `Deadline(negotiator.handshake_timeout, token)`
内循环：发送 Ping，用 `retry_interval` 子截止时间从本地 `Channel` 等报文，只把 UVKC 控制
报文交给 `HandleControl`；Pong 成功（`established`）后停止握手接收、复用同一个 socket 启动
`StartDialed`（KCP tick 与收包回调），绑定 registry 并 `ConfigureMigration`。拒绝
（`ECONNREFUSED`/`EEXIST`/`EBUSY`/`EADDRINUSE`）、认证/协议失败（`EACCES`/`EPROTO`）立即
返回；乱序/无关 Pong 忽略以便重试。超时/取消/发送失败时 `CancelInitiator(a)` 原子清除
pending 并释放 registry 分量，不留给下一次握手误用。

**p2p 单端口流程**：`Socket::Impl` 维护 `pending_dials[a]` 到单槽 `Channel` 的映射。`Dispatch`
收到 UVKC 控制报文时先解码 Pong 的 `a`，`HandleControl` 后把终态结果（established、拒绝、
认证/协议错误）投递给对应等待者；`DialKcpNegotiated` 通过 socket 的 `TrySend`/无连接分用与
一个循环完成重试等待，成功后 `Adopt`、`AttachConvRegistry`、装配迁移状态并登记会话表。
`options.negotiator` 必须为空或等于 `AttachKcpConvNegotiator` 挂载的实例；若 socket 已
`ConfigureKcpMigration` 且调用方未传 provider，则复用 socket 级配置与 provider。

**生命周期与边界**：`KcpStream::AttachConvRegistry` 在 `FinishNow`（正常关闭/Abort/超时/
dead-link）与 `FinishAtTeardown`（~Loop）中调用 `ReleaseConv(conv)`；与 `KcpListener` 的
Reap/Close 释放幂等。`KcpConvNegotiator::CancelInitiator(a)` 删除匹配 `a` 的 pending 并调用
`ReleaseInitiator(a)`，重复调用安全。默认安全策略仍为 `payload_auth=true`；只有显式
`KcpMigrationOptions{payload_auth=false,...}` 才走明文，且公网自动流程禁止。客户端自动
UVKC 握手入口不改变 UVKC 线格式，旧 raw KCP 与 v4.03/v4.04 显式 API 保持兼容。

## 17.78 统一 P2P 协商消息层、确定性选型与信令竞速（v4.06.0）

**问题**：v4.03–v4.05 解决了 KCP 自身的 conv/会话 Tag/迁移，但客户端该连哪个信令传输、P2P 打洞
后选 QUIC 还是 KCP、双方能力不一致时如何达成一致、信令竞速败者如何可靠取消，都还没有公共
实现。v4.06 把控制面收进两个头文件，并用纯错误码/协程化的入口暴露。

**信令竞速（`signaling_transport.h`）**：`SignalingEndpoint` 描述 `server_id`、QUIC 与 TLS/TCP
端点、SNI/ALPN、TLS 上下文与 CA；`RacePolicy` 固定 `connect_timeout=3s`、
`happy_eyeballs_delay=250ms`、`backoff 500ms..30s`、`jitter=0.2`、`cache_ttl=10min`、
`max_race_rounds=0`（无限）与 `allow_plaintext=false`。`TransportDialer::Dial(token)` 每轮
把 QUIC 与 TLS/TCP 两个候选喂进 `Channel<CandidateOutcome>`：未命中缓存时两路同时起跑；命中
缓存时粘性类型立即起跑，另一类延迟 `happy_eyeballs_delay`。先拿到已安全握手且可用的 stream
者胜出，取消共享 `CancelSource` 并关闭另一个已建立的 stream；安全类错误（`UV_EPROTO`/
`UV_EACCES`）立即终止整轮与后续重试，不允许换传输绕过证书校验；只有可达性/超时/不支持类失败
才按指数退避 + jitter 进入下一轮。胜者写 `TransportCache`，下次重连作为粘性首选但
不跳过另一候选（除非上层配置单候选）。`Keepalive` 记录发送/接收/最后活动、missed
次数与超时原因，QUIC 走原生 idle 探测，TCP 走应用层 ping/pong。

**UVNP 消息层（`p2p_negotiate.h/.cc`）**：固定 20B 信封（`"UVNP"`、version、type、flags、
`session_id`、`body_len`）+ 类型载荷 + TLV 扩展。TLV 编码前按 `(id, flags, value)` 排序保证
canonical；限制单包 65535B、16 个 TLV、单个 TLV 1KiB、32 个候选、8 项能力；未知版本/非零
未知 flags/未知 critical TLV 返回 `UV_ENOTSUP`，截断/越界/类型不匹配返回 `UV_EINVAL`，超限
`UV_E2BIG`；未知可选 TLV 原样透传。`EncodeP2pTranscript` 把 canonical Offer/Answer/候选与选型
串起来用于后续 ECDH/HKDF 与 commit MAC。

**能力与确定性选型**：`CapabilitySet` 是固定 8 项数组，同时声明传输 + 安全模式 + 迁移/中继/
FEC/偏好。选型时先取双方能力交集，再与 `offer.modes & answer.modes` 以及本地
`LocalEnvironment`（quic/tcp_tls/kcp_fec 编译可用性）求交——不信任对端自报的 `modes`；
`kPlain`/`kPlainTag` 在 `require_secure=true` 或 `allow_plaintext=false` 时返回 `UV_EACCES`，
不会因为评分高而选中。优先级：`prefer_direct_public_tcp` 且存在双方确认的直连公网 TCP 候选时
选 `kTcpDirect`；初始丢包 ≥20% 且双方支持 FEC 直达 `kKcpCipherFec`；否则 QUIC → KCP → FEC。
同层按整数评分
`migration_bonus*10000 + (pref_local+pref_remote)*1000 + latency_bucket*200 + loss_bucket*100 - relay_cost`，
tie-break 由 `offer.tie_breaker & 1` 决定 `path_id` 高低；`path_id=(local_id<<16)|remote_id`。
无交集/无候选返回 `UV_ENOTCONN`。

**状态机**：`NegotiationMachine` 校验 `session_id != 0`、`timeouts` 全为正；initiator 与
responder 走 `Offer→Answer→Select→Commit` 两组对称转移；重复同会话/nonce 返回 `kDuplicate`
且不重复生效；角色不符/乱序/错误 nonce 分别返回 `UV_EPERM`/`UV_EPROTO`/`UV_EINVAL`；
`Expire(now_ms)` 用单调时钟，`now >= deadline` 或当前阶段 deadline 到期进入 `kFailed` +
`UV_ETIMEDOUT`；`Cancel()` 只允许未 committed 的会话进 `kClosed`，committed 后返回 `UV_EPROTO`；
`ReceiveAbort` 记录对端错误码并进 `kFailed`。

**协程帧陷阱（实现记录）**：`UVPP_GO(loop, ([captures]() -> Task<void>{...})())` 这类带捕获的
临时 lambda 协程不能使用——lambda 的 `operator()` 把 `this` 存进协程帧，临时闭包在完整表达式
结束即销毁，首次 `co_await` 恢复后访问捕获就是悬空（实测 `outcome` 指针被堆地址覆盖、写坏
邻居变量）。v4.06 源码的竞速候选改为命名自由函数 `RunCandidate(loop, endpoint, timeout, kind,
delay, dial_fun, cancel, outcomes)`，测试入口改为 `RunDialTask`/`WaitKeepaliveTask`/
`InvokeDialFnTask` 等命名协程，所有参数按值进入协程帧；后续 P2P/KCP/QUIC 新代码沿用此约定。

**编译开关与测试**：`UVPP_P2P_NEGOTIATION`（默认 ON，注册两个源文件并定义
`UVPP_HAS_P2P_NEGOTIATION`）；`UVPP_P2P_QUIC`（默认 OFF，依赖 `UVPP_QUIC`）；`UVPP_P2P_TCP`
（默认 ON，需 `UVPP_TLS`）；`UVPP_KCP_FEC`（默认 OFF，当前 vendored ikcp 无 FEC 接口，ON 时
`FATAL_ERROR`，留待 v4.08）；`UVPP_P2P_RELAY`（默认 OFF）。默认构型 798 tests，其中
`test_p2p_negotiate` 9 项、`test_signaling_transport` 9 项。

**最新完整方案已并入规划**：`docs/PLAN-P2P-UNIFIED-NEGOTIATION.md` §2.3 纳入 PCDN-P2P 单 UDP
主套接字（`0.0.0.0`/`::`、不 connect、端口冲突轮换并上报、STUN/TURN 原生透传、严格收包
顺序与前置限流、KCP/QUIC 回调收包与统一 `sendto`）、统一 20B 公共头 + 私有 `msg_type`
（BINDER 固定 24–64B、PROBE ≤1200B、NEGOTIATE Protobuf ≤1200B、KCP/QUIC payload、信令
Protobuf ≤4KB）、内置最小 proto3 wire 编解码（不引入 libprotobuf）、FEC 仅 KCP 内置可选组件
以及 v4.06 TLV（v1）到 Protobuf（v2）的 version/flags 兼容演进，并重排 v4.07–v4.10 排期与风险表。

## 17.79 单 UDP 主套接字、UVNP v2 线格式与路径探测（v4.07.0）

**问题**：v4.06 的控制面已经能协商"选谁"，但数据面还缺三块基础设施：所有 P2P/STUN 流量如何
共享同一条 NAT 映射、线格式如何从 v1 TLV 平滑演进到带硬上限的 Protobuf/固定二进制、以及打洞
之后如何并发验证候选路径、测 PMTU 并维护可排序的路径集合。v4.07 用 `p2p_wire.h`、`p2p_udp.h`、
`p2p_path.h` 三个头文件落地，不引入 libprotobuf，全部能力可用编译开关裁剪。

**UVNP v2 线格式（`p2p_wire.h/.cc`）**：公共 20B 头为 `"UVNP" | version(1) | type(1) |
flags(2) | session_id(8) | body_len(4)`（网络序）。`version=1` 仍按 v4.06 `MessageType`
与 `kP2pMsgFlag*` 解释，`version=2` 使用 `UvnpMsgType`：Binder `0x01`、ProbePing `0x02`、
P2P Negotiate `0x03`、KCP `0x04`、QUIC `0x05`、信令 `0x20..0x3F`；flags 七位（Protobuf、
Critical、Response、Nomination、Relay、Trickle、Authenticated），未知非零位 `UV_ENOTSUP`。
`ParseUvnpHeader` 校验 magic/version/type/flags 与 `bytes.size() == 20 + body_len`；Binder 与
Probe 禁止 Protobuf 标志，Negotiate 与信令必须带 Protobuf 标志，否则 `UV_EINVAL`。
Binder body 固定 24B（txid/challenge/priority/nonce），整包 24..64B；Probe body 固定头 40B
（path_id/txid/challenge/priority/ttl_ms/seq/payload_len/reserved/sent_ms）+ 不透明 padding
+ 可选 16B `k_path` MAC（`Authenticated` 标志由编码器在传入 MAC 时自动置位，置位却无 MAC
或 MAC 长度不为 16 返回 `UV_EINVAL`；payload 超过 1124B 或整包超过 1200B 返回 `UV_E2BIG`）；
`UvnpProbeMacInput` 返回最终包去掉末尾 16B MAC 的字节区间作为签名输入。

**内置最小 proto3 wire**：`ProtoWriter`（受 max_bytes 预算约束，写满返回 `UV_E2BIG`）与
`ProtoReader`（varint 最多 10 字节且末字节溢出拒绝、fixed32/64、length-delimited、按 wire type
跳过未知字段，拒绝 group 与字段号 0，长度不得超过剩余缓冲）实现 proto3 子集，无 protoc/
libprotobuf 依赖。`NegotiateEnvelope` oneof 字段 1..6 对应 Offer/Answer/CandidateSignal/
Select/Commit/Abort；各消息字段号见 `docs/PROTOBUF.md` 与 `docs/uvnp_v2.proto`。Capability
在 1..7 规划字段外追加 8=`transport`、9=`security`，编码写全、解码优先扩展否则由 mask 推断，
保证逐项往返无损；v1 `extra_tlvs` 以规范 TLV blob 装入各消息扩展字段，critical TLV 编解码两端
都 `UV_ENOTSUP`，未知可选 TLV 透传。所有长度/数量硬上限：整包 1200B（信令 4096B）、
候选 32、能力 8、accepted ids 32、key_share/peer_id 256B、ticket/reason 2048B。v2 入口
`EncodeUvnpNegotiationPacket`/`DecodeUvnpNegotiationPacket`/`PeekUvnpNegotiationType`
同时理解 v1/v2；旧 `EncodeP2p*`/`DecodeP2pMessage` 保持不变以维持 v1 调用方与互通用例。

**单 UDP 主套接字（`p2p_udp.h/.cc`）**：`UdpMainSocket::Create(loop, options)` 校验 loop/选项后
在 `bind_address`（默认 `0.0.0.0`，可配 `::`）上绑定 `port`，不调用 `connect`，收发统一走
`recvfrom/sendto`。首选端口绑定失败（如 `UV_EADDRINUSE`）时从 `fallback_port_start`（0 表示
preferred+1，范围 1024..65535 回绕）起最多尝试 `fallback_port_count=8` 个备选，成功后
`stats.port_rotations = 尝试序数` 并回调 `on_port_selected(final_port)`；port=0 时直接由系统
分配。发送侧 `SendRaw` 原样发 STUN/TURN，`SendPrivate`/`SendPacket` 封装 v2 头，`SendPacket`
接受已编码完整包。接收路径严格有序：状态失败计数 → `<2B` 丢弃 → 全局令牌桶（默认 50000/s、
burst 10000）→ 每源令牌桶（默认 5000/s、burst 1000，FNV 哈希端点，最多跟踪 4096 源，表满淘汰
最旧）→ 前 4 字节等于 STUN magic `0x2112A442` 时 `<20B` 记 malformed、否则原样交 `StunSink`
→ 首字节为数据前缀 `0xA5` 时按第 2 字节查 `kKcpPayload/kQuicPayload` 直接交对应 sink（未知
类型记 unknown_type，只有前缀无 body 记 malformed）→ `<20B` too_short → magic 非 `"UVNP"`
记 unknown_magic → 头解析（`UV_ENOTSUP` 计 unsupported，
其余 malformed）→ v1 协商交 `SignalingSink`；v2 按类型校验 Binder 总长 24..64 且 body=24、
Probe 总长 ≤1200 且 body≥40、Negotiate ≤1200 且带 Protobuf、信令 body≤4096 且带 Protobuf，
然后调用对应 sink；sink 缺失计 `dropped_no_sink`；全部计数在 `UdpMainSocketStats`。KCP/QUIC
通过 `SetSink(kKcpPayload/kQuicPayload)` 回调喂入、发包复用 `SendRaw/SendPacket`，共用同一个
socket 与 NAT 映射，默认不拆控制/数据双 socket。

**数据面两字节前缀（`kUvnpDataPrefix = 0xA5` / `kUvnpDataHeaderBytes = 2`）**：KCP 与 QUIC 的
每一个报文，外层只有 `0xA5 | type | payload`，没有版本、`session_id`、`body_len`。理由是三份
冗余：UDP 数据报边界本身就是长度（`recvfrom` 返回值），多路复用键由内层协议负责（KCP 的 64 位
conv、QUIC 的 CID），长度字段内层各自也有。省下的 18 字节在 1200B 的 QUIC datagram 上是 1.5%，
分发也从"memcmp 4 字节 + 解 20 字节头 + 逐类型长度校验"变成"比 1 字节 + 查表"。判别符必须落在
`0x80..0xBF`：STUN 的首字节上界是 `0x3F`（消息类型高两位固定 `00`），QUIC 短头是 `0x40..0x7F`
（`0x40` 置、`0x80` 清），QUIC 长头是 `0xC0..0xFF`（两位都置），而 RFC 9000 判 `0x80` 置、
`0x40` 清的包为非法，这段空带正好专供私有协议用。与之配套的两条纪律：`EncodeUvnpDataPacket`
拒绝空 body 与非数据面类型；后端拿到的是**已剥壳的干净 datagram**，外层不再做任何会话校验——
归属由内层 conv/CID 与 TLS 1.3 密钥决定，因此陌生源的第一包不许触发建状态或回包（反射放大面）。
控制面（Binder/Probe/Negotiate/信令）继续用 20 字节公共头，它们确实需要 flags（提名/trickle/
响应/`k_path` MAC）与 `session_id`；短头只给数据面，是"按需加字段"而不是"一套头走天下"。

**路径探测与 PathSet（`p2p_path.h/.cc`）**：`PathProbe::Create` 要求 `PathProbeAuth` 的
`sign` 与 `verify` 同时有效，否则 fail closed `UV_EINVAL`；也要求 loop 与已绑定的
`UdpMainSocket`。`SendBinder` 发固定 Binder，`OnBinder` 对同 session 的非应答包回显
`Response`（保留入站方向位并清除出站方向位），`stats.binders_sent/received` 计数。
`ProbePair` 对单个 `CandidatePair` 以 `retry_interval=200ms`、`max_attempts=3` 发送 Probe Ping
（带 `ProbePmtu` 时按 payload 目标大小填充），等待 Pong 时通过 `waiters_`（txid → channel +
challenge）唤醒，每次等待受 `Deadline` 约束并可被 `CancelToken` 取消；`OnProbe` 校验
session/path/`k_path` MAC（`UvnpProbeMacInput` + `verify`，失败直接丢弃并计 `bad_mac`），
收到 Ping 且 MAC 合法时回 Pong 并原样回显 payload 大小（防放大），收到 Pong 唤醒对应 waiter。
`Probe` 用命名自由协程把最多 `max_pairs=64` 个 pair 并发启动，整体受 `check_timeout=3s`
Deadline 与 `WhenAll` 约束，每个结果写入 `PathSet`；PMTU 步骤默认 `{1200,1024,512}` 表示
整包总字节数（固定开销 76B = 20 头 + 40 body + 16 MAC），逐级探测并在超时/丢失时回落，
成功返回实际可用 payload 字节数。`PathSet` 以 `path_id=(local_id<<16)|remote_id` 为键；
`UpsertCandidate` 记录 relay/direct_public/priority 元数据，`RecordProbe` 对完整 pair 覆盖
元数据、对仅含指标的局部结果保留候选属性；`loss_rate=(attempts - (reachable?1:0))/attempts`；
排名顺序为非中继优先 → direct_public 优先 → RTT 低 → 丢包低 → priority 高 → path_id 小；
不可达或 `MarkFailed` 的 pair 进入 `pair_cooldown=30s` 冷却并从 `Best()/Ranked()` 排除，到达
`now_ms >= cooldown_until_ms` 自动恢复；TTL `clock` 由调用方传入毫秒单调时间。

**编译开关与测试**：`UVPP_P2P_UDP`（默认 ON，依赖 `UVPP_P2P_NEGOTIATION`，裁剪时宏
`UVPP_HAS_P2P_UDP=0` 且不编译 `p2p_udp.cc`/`p2p_path.cc`）；`UVPP_P2P_PROTOBUF_WIRE`（默认 ON，
裁剪时提供 Binder/Probe 与 v1 解码，不提供 v2 编码入口与 `ProtoWriter/ProtoReader`）；
`UVPP_P2P_UDP=OFF` 时 `p2p_udp.h`/`p2p_path.h` 为空壳，`UVPP_P2P_PROTOBUF_WIRE=OFF` 时仅隐藏
proto 与 v2 协商入口、公共头/Binder/Probe 仍可用；两种独立开关组合已做源文件/测试对象编译检查。默认构型新增 `test_p2p_wire` 5 项、`test_p2p_udp` 3 项、
`test_p2p_path` 4 项；默认构型 810 tests / 0 failed，插件全开 820 tests / 0 failed，
`UVPP_P2P_NEGOTIATION=OFF` 780 tests / 0 failed，新增源码与测试在 Windows x64/macOS arm64/
Android arm64 目标对象编译通过。`docs/PROTOBUF.md` + `docs/uvnp_v2.proto` 为冻结线格式契约，
后续 v4.08 接入 X25519+HKDF-SHA256 密钥调度、KCP 数据面与完整 Protobuf 协商闭环。

## 17.80 密钥调度、Protobuf 信令分片与 KCP 数据面统一接入（v4.08.0）

**问题**：v4.07 已有单 UDP 主 socket、UVNP v2 公共头与路径探测，但协商结果还缺可验证的端到端
密钥、信令服务还需要可演进且带硬上限的载荷格式，KCP 也还没有真正接入主 UDP 数据面与可选 FEC。
v4.08 用 `p2p_crypto.h`、`p2p_signaling_wire.h`、`p2p_kcp.h` 三个头文件收口，并在 `KcpStream`
上增加外部数据报适配口，不新增第三方依赖（密码学复用 OpenSSL Crypto）。

**密钥调度与 AEAD 适配器（`p2p_crypto.h/.cc`）**：`GenerateP2pX25519KeyPair` 生成 32B 密钥对，
`DeriveP2pX25519SharedSecret` 拒绝错误长度与全零低阶点；`EncodeUvnpTranscriptV2` 把 Offer/
Answer/Candidate/Select/Commit 的规范字段（含 session_id/nonce/候选/选型/能力）确定性地编码为
transcript。`DeriveP2pKeySchedule` 输入 transcript、本端私钥、对端公钥、可选 PSK 与 session_id：
先做 X25519，再以 `SHA256(transcript)` 等为 salt/context 做 HKDF-SHA256，得到 `transcript_hash/
confirm_key/confirm_tag/path_key/cookie_key/migrate_key` 以及角色方向密钥
`initiator_to_responder`/`responder_to_initiator`（均 32B）。`VerifyP2pConfirmTag` 常量时间比较
对端 confirm tag；`MakeP2pPathProbeAuth` 用 `path_key` 生成 16B 截断 HMAC 的 `k_path` 签名/校验
回调。`AeadAuthProvider` 实现 `KcpAuthProvider`：基密钥为 `k_migrate`，`DeriveKey` 对
`session_token` 做 HKDF 派生（空 token 拒绝），`Seal` 输出 `nonce(12)||ciphertext||tag(16)`，
`Open` 把 AAD 与密文一起验签，任何截断/篡改/错 token 返回 `UV_EACCES` 且不泄露明文。

**信令 Protobuf 与有界分片（`p2p_signaling_wire.h/.cc`）**：`SignalingKind` 定义七类消息
（identity/token/candidate/schedule/resource_index/error/keepalive），`SignalingMessage`
序列化为 `SignalingMessage`（字段号：1 kind、2 session_id、3 peer_id、4 token、5 candidate、
6 extra_tlvs、7 payload、8 resource_id）；候选复用 `NegotiateEnvelope` 的 Candidate 布局，
`extra_tlvs` 继续走 v4.06 规范 TLV blob，critical 未知字段编解码两端 `UV_ENOTSUP`。单条信令
整包硬上限 4096B；超过时 `FragmentP2pSignalingMessage` 用 `SignalingEnvelope{message_id,
fragment_index, fragment_count, chunk}` 切片（默认 3500B chunk、最多 256 片、完整消息上限
1MiB），每片仍走 UVNP v2 `kSignalingFirst/kSignalingLast` + Protobuf 公共头。重组器以
`(session_id,message_id)` 为键，最多 64 个 pending，每消息累计字节受上限约束；乱序可收敛、
重复片拒绝、fragment_count 变化或端点/flags 不一致 fail closed，完整消息解析成功后才交付。

**KCP 统一数据面（`p2p_kcp.h/.cc` 与 `KcpStream::AdoptDatagramTransport`）**：`KcpHub::Create`
在 `UdpMainSocket` 上安装 `kKcpPayload` sink；回调拿到的是带 2 字节前缀的完整数据报，Hub 校验
前缀与类型后取 body（`subspan(kUvnpDataHeaderBytes)`）按 LE32 conv 查活跃会话并喂入 KCP。`Open` 校验 peer/认证
参数/FEC 选项/conv 冲突，使用 UVNP commit 的 conv/peer_id/session_tag/token 和可插拔
`KcpAuthProvider`；若传入 `P2pKcpOptions::registry`，先 `ActivateNegotiated` 校验完整 conv 与
high/low 16 位组件不与任何 active/pending 会话冲突（同 conv+peer 幂等），再在流销毁时自动
`ReleaseConv`。`KcpStream::AdoptDatagramTransport` 接受外部 `KcpDatagramSendFn`，跳过 socket
绑定与 `connect`，所有 KCP 数据报经 Hub 封装为 `TYPE_KCP_PAYLOAD` 后由主 socket `sendto`，
FIN/linger/Abort 与既有路径保持一致；`ConfigureMigration` 提供 AEAD 密文、显式 PlainTag 与
旧 raw 兼容，迁移仍由认证信封 + 序列号窗口 + 2s 限流保护。发送/接收共享单一 UDP 端口与 NAT
映射，不拆控制/数据 socket。

**KCP 内置可选 FEC**：vendored ikcp 不提供 FEC 输出/恢复钩子，若把 FEC 做成 UDP 全局过滤层会
干扰 QUIC/拥塞判断；因此把 XOR-FEC 放在 KCP 密文数据面层、仅由 `KcpFecOptions.enabled`
运行时开启。分片 body 为 24B 头（conv、`"UFEC"`、version、flags、group_id、shard_index、
data_shards、parity_shards、sealed_len）+ 每分片独立 AES-256-GCM 密文，AAD 绑定 conv/group/
shard/参数；明文数据分片为 `u16 len||payload||zero padding`，校验分片为 `u16 shard_size||
XOR(padded data)`。首版只支持 `parity_shards=1`（其余 `UV_ENOTSUP`）、`data_shards` 2..8、
`max_shard_bytes` 64..1400；解码器先 `Open` 认证，失败只计 `auth_failed`、不触碰 FEC 状态，
随后按 group 收集并允许乱序恢复丢 1 数据分片；已投递 group 走 128 项窗口去重，pending 最多 64
且按 group_id 老化，不同源端点分片不合并。Hub 发送端缓存加密后的 KCP 数据报，凑齐
`data_shards` 或 flush 定时器（10ms 检查 `flush_interval`，默认 20ms）触发成组；组内仅 1 个
数据报时直接发送 raw KCP body，避免无意义冗余。`UVPP_KCP_FEC` 默认 ON 且可编译关闭，关闭时
启用 FEC 的 `Open`/`EncodeP2pKcpFecGroup` 返回 `UV_ENOTSUP`。

**开关与验证**：新增 `UVPP_P2P_CRYPTO`（默认 ON，需 `UVPP_TLS || UVPP_FILTER_CRYPTO`，否则
`UVPP_HAS_P2P_CRYPTO=0` 且不编译 `p2p_crypto.cc`）、`UVPP_P2P_KCP`（默认 ON，条件依赖
`UVPP_P2P_NEGOTIATION && UVPP_P2P_UDP && UVPP_KCP && UVPP_KCP_CONV_MIGRATION`），
`UVPP_KCP_FEC` 编译默认改为 ON、运行时 opt-in，宏 `UVPP_HAS_KCP_FEC` 按实际可用性 1/0。
默认构型 820 tests / 0 failed（+10：crypto 2、signaling 3、KCP 5）；插件全开 835 / 0；
`UVPP_P2P_NEGOTIATION=OFF` 765 / 0；`UVPP_KCP_FEC=OFF` 820 / 0；无 TLS/OpenSSL 739 / 0
（CookieGuard 测试在 SHA-256 不可用时按前置条件跳过）；新增/修改的 4 个源码与 3 个测试共 21 个
对象在 Windows x64/macOS arm64/Android arm64 目标对象编译通过（OpenSSL 头来自独立头目录）。

## 17.81 P2P 数据面抽象、自适应切换与 QUIC 单 socket 适配（v4.9.0）

**问题**：v4.08 已有 UVNP 协商与 KCP 数据面，但还缺统一的传输抽象、QUIC 接入共享 UDP
套接字的路径、以及运行期按链路质量在 QUIC 密文 / KCP 密文 / KCP 密文+FEC 之间带滞回切换的机制。

**数据面抽象（`p2p_transport.h/.cc`）**：`DataTransport` 统一 `mode()/security()/peer_endpoint()/
stream()/WriteQueueSize()/stats()/SetLinkMetrics()/Migrate()/Abort()`。`KcpDataTransport`
包装 `KcpHub`：`Open` 校验 `kAead` 必须 `payload_auth=true`、`kPlainTag` 必须
`payload_auth=false && kcp_plain_auto_migrate=true`，否则 fail closed；`mode()` 直接反映
`fec_enabled()`；`Migrate()` 返回 `UV_ENOTSUP`（KCP 认证迁移只能由入站包触发）。统计聚合
`migration_stats` 与 `fec_stats` 的 delta 与认证失败计数。

**QUIC 回调后端与单 socket 复用**：不把具体 QUIC 库写死进库的核心路径，而是定义
`QuicBackend`（Attach/Connect/FeedDatagram/Migrate/Rollback/stream/stats/link_metrics/Close）。
`QuicDataTransport::Create(loop, socket, options, backend)` 安装 `kQuicPayload` sink（与 KCP
sink 按类型字节互不覆盖），收包校验 2 字节前缀与类型后剥壳喂 `FeedDatagram`；`QuicBackendContext::send`
经 `UdpMainSocket::SendPrivate(kQuicPayload)` 加壳发送，保证 QUIC/KCP/STUN 共用同一 NAT 映射。
外层不再有 `session_id`，适配器也就没有"会话不匹配"可计：一条来自别的连接的数据报会在 QUIC 栈内
被 CID/密钥丢弃，按源地址过滤反而会打断迁移（`PATH_CHALLENGE` 的报文本来就来自新端点）。
`QuicBackendContext::max_datagram_bytes` 描述的是**内层** QUIC 数据报上限，取 `1200`：
RFC 9000 §14.1 要求客户端 Initial 至少补齐到 1200，任何合规栈都正好发 1200，所以这是后端能接受的
下限而不是可以往下压的预算；外层 UDP 载荷对应 `kP2pQuicMaxOuterDatagramBytes = 1202`，仍能放进
IPv6 最小路径（1280 - 48 = 1232）。cap < 1200 时 `Attach()` 直接 `UV_EINVAL` fail closed，不静默
clamp。安全模式拒绝 `kPlain`/`kPlainTag`（`UV_EACCES`）；自动生成并校验 CID/SCID/reset
token；`Connect()` 要求后端确认 TLS 1.3；`Migrate()` 失败立即 `backend->Rollback()` 并计数，不丢旧路径。
msquic 没有外部 socket 注入接口，因此它连同专用端口 opt-in（`UVPP_P2P_QUIC_DEDICATED_SOCKET`）已从树里
删除：现存 ngtcp2 后端可注入 socket，只有共用主 socket 一条路径，不存在"默认构型要
悄悄拆双端口"的问题。QUIC 可用性等于"编进了后端"，见 `UVPP_HAS_NGTCP2` 与
`transport::IsCompiledIn(Kind::kQuic)`。

**链路质量与滞回状态机**：`ClassifyP2pLinkQuality` 按 loss/jitter 四档划分；控制器只做纯计算
（调用方传单调毫秒时间，便于测试与重放）。任何切换至少驻留 5s；KCP 回 QUIC 需要连续 10s 优质；
KCP+FEC 先要求 loss 连续 10s <12% 降到 KCP（防止在 12–20% 抖动区间乒乓），之后再满足 10s 优质才
升级 QUIC；目标不在 `common_modes` 交集内时保持当前模式并标 `kCapabilitySkipped`。

**模式切换协调**：`ModeSwitchMessage` 固定 22B 二进制（`UVMS` + version/kind/target/accepted/
reason/error/epoch），编解码未知版本/类型/标志、零 epoch、长度不符全部 fail closed。信令层扩展
`SignalingKind::kModeSwitch(8)`/`kModeSwitchAck(9)`，`SignalingMessage.payload` 承载 22B，不改
proto 字段号且旧版本对未知 kind fail closed。`ModeCoordinator` 仅 offerer 可 `BeginSwitch`，
遵守最小驻留与单 pending；answerer 按 epoch 防重放并对重复请求幂等返回 ACK，过期/忙/不支持返回
携带错误码的拒绝 ACK；offerer `HandleAck` 处理拒绝，`ConfirmActive` 提交，`Rollback` 恢复旧模式并计数。

**打洞前 TCP/TLS 快速路径**：`TryP2pDirectTcp` 是可选 T0 路径：默认关闭；要求 `kDirectPublic` +
能力交集 TCP 位 + 密文安全模式；失败/超时返回 `kFailed` 由调用方进入打洞流程；TCP 不参与打洞后
三模式回落。`DialP2pTlsTcp` 将现有 `Dialer` + `TlsContext` 封装成可注入拨号器。

## 17.82 信令 Protobuf 通道收口、P2P 可观测性与集成示例（v4.10.0）

**问题**：v4.09 已能协商并切换 QUIC/KCP/KCP+FEC，但信令还只有分片编码器/重组器，没有可用的流式
收发会话、错误回执与保活映射；打洞/探测/协商/切换/迁移事件也尚未进入统一的 `ScenarioMetrics` 视图。

**信令通道 (`p2p_signaling_wire.h/.cc`)**：`SignalingChannel` 绑定一条已由 QUIC-TLS/TCP-TLS 竞速
胜出的 `Stream`。发送侧将逻辑 `SignalingMessage` 经 `SignalingEnvelope` 自动分片为整包 ≤4096B 的 UVNP v2
数据包（20B 头 + Protobuf，body ≤4076B），同一协程 `Mutex` 串行写；接收侧在字节流上按 20B 头定界
（magic/version/type区间/Protobuf flag/session/长度全部校验，头字段按线上小端），再交给有界
`SignalingReassembler`（≤1MiB、≤256 片、≤64 pending）重组。遇到 `kKeepalive` Ping 时自动回 Pong 并
喂 `Keepalive::Touch`，Pong 喂 `OnPong` 后跳过，不向业务层交付；Ping 周期由 `RunKeepalive` 驱动。
`SendError` 构造 `kError` 回执：固定 12B `"UVSE"` 头（version/reason/error_code/reserved=0）+ ≤512B detail；
`kKeepalive` 固定 16B `"UVKA"`（version/kind/seq/nonce），全部未知/越界/截断 fail closed。

**统一可观测性**：`p2p_metrics.h` 定义低基数事件枚举（STUN 结果、Binder 收发、Punch 结果、Probe 发送/接收/
超时/失败/PMTU 回退、协商阶段与选型模式、模式切换请求/接受/拒绝/回滚、迁移成功/失败/回滚、端口轮换、
UDP 丢弃原因、信令错误、保活结果）与 `EventCallback`；`MakeP2pScenarioMetricsCallback` 将事件折叠到
`ScenarioMetrics` 的固定 `ConnectionTag` 桶，不接收 IP/peer_id/tenant 等高基数字段。`ScenarioMetrics`
新增对应 `ScenarioTagSnapshot` 字段（模式 5 桶、协商阶段 9 桶、UDP 丢弃 9 桶）、`RecordP2p*` API 及
`OnCounter/OnHistogram` 固定名称映射；`ModeCoordinator` 仅在 `ConfirmActive` 记一次 accepted，回滚只计
rollback，避免同一事件在请求/ACK/确认三处重复计数。

**示例**：`examples/p2p_negotiate.cc` 用注入的本地拨号器复现信令 Happy Eyeballs 竞速（QUIC-TLS 胜出、
TCP-TLS 败者取消），随后走通通道分片/错误/保活、本地 RFC5780 STUN 绑定、单 UDP 主 socket Binder+签名
Probe/PathSet、能力交集/确定性选型/状态机 transcript、三模式滞回与协调切换，最后打印 `ScenarioMetrics`
固定字段。`deploy_scenarios` 在原有三场景上追加打洞协商事件路径与面板输出。测试 `tests/test_p2p_v410.cc`
覆盖载荷 fail-closed、通道交互、指标桥接、2000 次畸形报文 fuzz 与 2000 次协商/取消/超时/端口轮换泄漏预算。

### 多 UDP socket 可选扩展（v4.11）

`UVPP_P2P_MULTI_SOCKET`（默认 OFF）新增 `include/uvpp/p2p_socket_group.h` / `src/p2p_socket_group.cc`：
`SocketGroup` 在单个 loop 上管理一个 `kControl` socket 与多个 `kData` / `kAux` socket，用于高隔离、
多网卡队列或独立数据端口场景，避免把默认单 socket 方案改成双 socket（会引入两次打洞与对称 NAT 失败率
上升）。关闭开关时头文件只剩宏守卫、不编译源文件，默认库行为与 v4.10 完全一致。

- **配置与生命周期**：`SocketGroupOptions{sockets, max_sockets, on_port_selected, observer}`；
  `Create(loop, options)` 空列表等价单 `control`（`AnyIpv4(0)`），显式列表必须恰好一个
  `kControl`；`AddSocket(spec)` 运行时追加 data/aux（空名按角色生成 `data`/`data-1`/`aux-1`），
  `RemoveSocket(name)` 关闭并移除（控制 socket 返回 `UV_EBUSY`）；`Close()` 幂等关闭全部。
  默认最大 8 个 socket，硬上限 64（`UV_ENOSPC`）；所有方法为 loop 线程调用。
- **端点冲突与回调**：每个 socket 仍复用 `UdpMainSocket::Create` 的固定端口/冲突轮换；绑定成功后
  检查组内 `local_endpoint()` 是否与其它 socket 相同（同地址+端口），冲突则立即关闭新 socket 并返回
  `UV_EADDRINUSE`。组回调与 per-socket `on_port_selected` 只在通过冲突校验后触发一次；per-socket
  `observer` 优先，group `observer` 仅作未设置时的兜底。
- **按名路由与统计**：`Control()`/`SocketFor(role,index)`/`Find(name)` 获取 socket；`SetStunSink`/
  `SetSignalingSink`/`SetSink(name,type,sink)` 与 `SendRaw`/`SendPrivate`/`SendPacket` 按名字路由，
  未知名字返回 `UV_ENOENT`；`stats()` 聚合 `UdpMainSocketStats` 全部计数并附逐 socket 条目。
  业务可把 `kData` socket 直接交给 `KcpHub::Create` 或 QUIC 后端，实现控制/数据端口隔离；
  每个 socket 独立维护自己的限流桶、端口轮换计数与 sink。
- **错误码**：非法参数/配置/追加第二控制 socket `UV_EINVAL`；重名 `UV_EEXIST`；超过 `max_sockets`
  `UV_ENOSPC`；组内端点冲突 `UV_EADDRINUSE`；移除控制 socket `UV_EBUSY`；未知名字 `UV_ENOENT`；
  group 关闭后修改 `UV_EBUSY`。没有异常与裸指针，全部通过 `Result<T>` 返回。
- **测试**：`tests/test_p2p_v411.cc` 4 项覆盖默认/显式配置校验、增删与冲突及回调只触发成功 socket、
  双 socket sink/收包隔离与 stats 聚合、编译期特性标识；`UVPP_P2P_MULTI_SOCKET=ON` 配置下编译与测试。

## 17.84 可选 DTLS 1.2 数据报安全会话（v4.12）

**问题**：P2P 私有 UDP 数据面已有 KCP AEAD 与 QUIC-TLS，但缺少独立的 DTLS 1.2 数据报安全插件；
计划中 `UVPP_DTLS` 长期标为后续可选实验项。v4.12 复用已有 OpenSSL 3 落地 socket-free 会话，不增加
默认构型依赖。

**分层**：`DtlsContext` 持有 `SSL_CTX*`，`DtlsSession` 持有 `SSL*`、入站/出站 datagram 队列与重传
`Timer`；会话不拥有 socket，数据报通过 `FeedDatagram` 进入、`output_fn` 离开，因此可挂在
`UdpMainSocket`、`SocketGroup` 的 `kData` socket 或业务自有 UDP 入口上，MTU、端口轮换、NAT
映射复用仍由外层统一管理。BIO 采用自定义 datagram `BIO_METHOD`：`BioRead` 一次弹出一个完整
datagram，`BioWrite` 入出站队列，`BIO_CTRL_DGRAM_QUERY_MTU/SET_MTU/GET_FALLBACK_MTU/FLUSH` 映射
预算；未实现的 peer/connected 控制返回 0，避免 OpenSSL 读取未初始化地址。

**握手与重传**：`Handshake(CancelToken)` 协程循环调用 `SSL_do_handshake`，`WANT_READ/WANT_WRITE`
时用 `DTLSv1_get_timeout` 取下次超时并挂 libuv `Timer`；超时回调 `DTLSv1_handle_timeout` 驱动
OpenSSL 重传并 `wake_.Set()`，截止时间独立按 `handshake_timeout_ms` 判定，超时返回 `UV_ETIMEDOUT`。
`FeedDatagram` 入队并唤醒；握手成功前 `ReadDatagram` / `WriteDatagram` 返回 `UV_EPROTO`，不静默缓存
应用数据。证书校验失败/协议错误映射 `UV_EACCES`/`UV_EPROTO`。

**安全与认证**：PSK 模式（`SSL_CTX_set_psk_*_callback` 通过 `SSL_CTX_get_ex_data` 取 `DtlsContext*`，
默认 `PSK-AES128-GCM-SHA256:PSK-AES256-GCM-SHA384`）或证书模式（支持 PEM 链、额外链证书、多
信任根、默认系统信任库）；客户端 `verify_peer` 强制要求 `server_name` 非空，同时设置 SNI 与
`X509_VERIFY_PARAM_set1_host`（IP 字面量走 `set1_ip`），服务端 `require_client_certificate` 设置
`SSL_VERIFY_FAIL_IF_NO_PEER_CERT`；ALPN 按服务端偏好选择。记录层 AEAD 与 DTLS 序列号由 OpenSSL 处理，
重放/篡改不交付应用；`Close()` 幂等，best-effort 发送 close_notify，不因对端消失报错。

**边界**：参数校验覆盖 `max_datagram_bytes` 256..16384、`handshake_timeout_ms` 1..600000、
`max_inbound_queue` 1..1024、PSK identity/key 同空或同非空且 key ≤256、PSK 与证书冲突；`WriteDatagram`
预留 64B record overhead，超预算前置 `UV_EMSGSIZE`；`FeedDatagram` 拒绝空包、>16384B 与队列满
（`UV_EMSGSIZE`/`UV_ENOBUFS`），关闭后 `UV_EOF`。不做 DTLS 1.3、0-RTT、NLA 回调、连接迁移与 socket
绑定；`UVPP_HAS_DTLS` 为 PUBLIC 宏，关闭时头文件仅保留前置声明。测试 `tests/test_dtls.cc` 5 项仅在
`UVPP_TLS AND UVPP_DTLS` 时注册；默认构型 834 项不退化。

## 17.85 Go 协程基础设施波次 G1：Select / Context / Channel Range·Len·Cap 与启动语义（v4.13）

**问题**：v4.12 之前协程层已有 `Task`/`Spawn`/`JoinHandle`/`TaskGroup`/`WhenAll`/`WhenAny`/
`Channel<T>`/`CancelSource`/`Deadline`，但对标 Go 仍缺三块核心体验：`select` 动态等待、带值
`context`（`WithValue`）以及 `channel` 的 `range`/`len`/`cap`；启动入口也没有 `Go`/`Detach`/`Join`
这种一眼对应 Go 的写法。

**Select（`include/uvpp/select.h`）**：`SelectAwaiter` 把异构 case 擦除为
`detail::SelectCase{attempt, cleanup, invoke, is_default}` 列表。挂起时校验至少一个 case 且
至多一个 default（否则 `UV_EINVAL`），外层 `CancelToken` 已取消直接返回其原因；非 default case
用原子计数 + 容器地址做 xorshift seed 的 Fisher-Yates 打乱后依次尝试，第一个就绪者由
`detail::SelectState::Claim(index)` CAS 抢占成为唯一 winner，因此最多执行一次 channel 操作。
所有 case 未就绪且无 default 时注册外层 token hook（取消时 `Claim(-2)` 并唤醒），挂在 loop
上等待。`await_resume` 先撤销 hook/清 waiter，再对失败 case 调幂等 `cleanup`、只调用 winner
的回调一次、最后统一清理；等待期间被取消则不调用任何 case 回调，返回 token 原因
（显式 cancel 为 `UV_ECANCELED`，`Deadline`/`Context::WithTimeout` 为 `UV_ETIMEDOUT`）。
case 工厂：
- `SelectRecv<T>(Channel<T>&, Fn(Result<T>))` / `SelectSend<T>(Channel<T>&, T, Fn(Result<void>))`：
  映射到 `Channel<T>::SelectRecvOp`/`SelectSendOp`。`Try()` 非阻塞尝试一次（成功或关闭即
  ready，`UV_EAGAIN` 则 `Arm()` 把同一 `ParkNode` 挂入 channel）；`Channel` 的 `OfferSend/
  OfferRecv/Close` 在交付前检查 `TryClaim()`，抢占失败的选择节点直接跳过，**不消费/不发送**
  数据，保证 select 的原子性与败者 channel 数据保留。
- `SelectSleep(ms, Fn())`：用 `Loop::RunAfter` 挂一次性 `Timer`；cleanup 停止并释放 timer。
- `SelectCancel(CancelToken, Fn())`：token 已取消立即 ready；否则注册 hook，取消时 claim/wake。
- `SelectHandle(JoinHandle, Fn(Result<void>))`：handle 已 done 立即 ready；否则 `SetOnDone`
  回调 claim/wake，cleanup 清空 `SetOnDone`；取消过的 handle 回调得到 `UV_ECANCELED`。
- `SelectDefault(Fn())`：仅当所有非 default case 都未就绪时被选中；最多一个。
`Select(cases...)` 使用协程 promise 自动注入的 loop/token；另有 `Select(token, cases...)`
显式覆盖外层 token，用于 `co_await Select(ctx.Done(), ...)` 或 `Deadline` 限定整次等待。

**Context（`include/uvpp/context.h`，header-only）**：值类型 `Context` 持有 `CancelToken`、
共享 `CancelSource`、可选超时 `Timer` 与不可变 `ValueNode` 链。`Background()` 无父取消；
`WithCancel(loop)` 通过 `CancelSource::Derived(token, loop)` 派生子取消源（父取消单向传播，
子取消不影响父）；`WithTimeout(loop, ms)` 在 `ms <= 0` 时立即以 `UV_ETIMEDOUT` 取消并返回，
否则 `Loop::RunAfter` 武装 `Timer`，超时取消原因为 `UV_ETIMEDOUT`；`WithDeadline` 按
`steady_clock::time_point` 换算；`Done()/Token()` 给 `Channel::Recv`/`Select` 等使用，
`cancelled()/cause()/reason()/IsTimeout()/IsCanceled()` 查询原因。`WithValue<T>(key, value)`
返回叠加新节点的 `Context`（最近同名 key 遮蔽旧值）；类型以 `TypeTag<T>()`（函数局部静态
地址）标识，不依赖 RTTI 或 `std::any`；`Value<T>(key)` 命中返回 `const T*`，key 存在但类型
不符返回 `nullptr`。所有值、取消状态与 timer 都是共享所有权，不侵入 `CancelState` 热路径。

**Channel 体验（`include/uvpp/go.h`）**：新增 `Len()`/`Cap()`（映射 `size()/capacity()`）；
`Task<Result<void>> Range(Fn fn, CancelToken token = {})` 循环 `co_await Recv(token)`，读到
关闭（`UV_EOF`）视为正常结束并返回成功，其他错误原样返回；回调支持返回 `void`、
`Result<...>`（检查 `.error()`）或 `Task<...>`（`Task<void>` 直接 await，非 void outcome 若
有 `.error()` 则传播失败）。`Channel` 同时为 `Select` 暴露 `SelectRecvOp`/`SelectSendOp`，
普通 `Send/Recv/TrySend/TryRecv/Close` 保持 v4.12 行为。

**启动语义（`include/uvpp/task.h`）**：`Spawn(loop, task)` 返回 `JoinHandle`（可 `co_await`
join、`Cancel()`、`done()`）；`Go(loop, task)` 与 `UVPP_GO` 是 fire-and-forget（丢弃 handle，
帧由 `self_owned` 引用自持至结束）；`Detach(JoinHandle)` 显式丢弃 join 引用，`Join(JoinHandle)`
返回 `Task<Result<void>>`（与 `co_await handle` 同义，取消得到 `UV_ECANCELED`）。

**边界**：单 loop 协作式调度，无 M:N、无抢占；`select` 的随机顺序只保证公平倾向，不承诺分布；
case 回调在 `await_resume` 同步执行，不得再次挂起；`SelectHandle` 等待的是句柄完成而非其
`Result<T>` 值；`Context` 仅做取消/值传递，不自动把 token 注入新 `Spawn` 的子任务（与 Go 一样
需显式传 token）；`Range` 的 `token` 参数默认使用协程注入 token（如有），显式参数优先。
新增 `tests/test_go_parity.cc` 9 项，默认构型 843/843 全绿；`Select`/`Context`/`Range` 改动无
新增 .cc/无新依赖，跨平台对象编译检查通过（iOS 需 Xcode SDK/CI）。计划见
`docs/PLAN-GO-COROUTINE-PARITY.md`，波次 G2（RWMutex/Once/Cond/After/AfterFunc/Copy/GoOn/
ErrGroup 增强）与 G3（调度公平/观测/cookbook）保持待实施。

## 17.86 Go 协程基础设施波次 G2：RWMutex / 定时器 / 组合器 / GoOn / ErrGroup 增强（v4.14）

**同步原语（`include/uvpp/go.h`）**：新增 `RWMutex`，读锁共享（`readers_`）、写锁独占（`writer_`）、
等待队列 `waiters_` 为 FIFO。新读者只有在 `writer_ == false` 且 `waiters_.empty()` 时才可立即获锁，
因此一旦有写者在排队，后来的读者会排在写者之后，避免写饥饿。`Unlock()`/最后一个 `RUnlock()`
调用 `GrantNext()`：队首写者拿到独占锁；连续队首读者可同时获授予（`readers_` 一次性递增），
其后的写者等待最后一个读者释放。`Lock/RLock` 接受 `CancelToken`，取消 hook 将节点从队列移除并
`Finish(UV_ECANCELED) + Wake()`，不占锁；已获授予后取消到达不再回收锁（调用方仍负责解锁，与
Go 的 `Lock` 返回后语义一致）。`TryLock/TryRLock` 不排队、不阻塞；`readers()/writer_locked()/
waiters()` 供测试与观测。`Once` 由既有 `AsyncOnce` 覆盖（真实失败粘住、取消可重试），广播事件由
`Event{Set/Wait/co_await}` 覆盖。

**定时器**：
- `Ticker` 的 `State` 记录 `Loop* loop`，`StartTimer()` 用 `RunEvery` 创建周期 timer，回调通过
  `weak_ptr<State>` 避免 timer 自持环；容量 1 的 channel 满时 `TrySend` 失败只累加 `dropped`（合并 tick）。
  `Reset(period)` 先停并释放旧 timer，再以新周期重启；已 `Stop()` 的 ticker 不能重开，非正周期保持停表。
  `Stop()` 停表并关闭 channel：已入队的 tick 仍先交付，之后 `Tick()` 返回 `UV_EOF`。
- `After(delay, token)` 直接包装 `SleepFor`，超时/取消码沿用 `CancelToken` 原因；非正延迟立即完成。
- `AfterFunc(loop, delay, fn)` 返回 `AfterFuncTimer`：timer 回调持有共享 `State`，触发时置
  `fired=true`、清空 `timer` 并移动出 `fn` 再执行（打破 `State -> timer -> callback -> State` 环）；
  句柄析构调用 `Stop()`，`Stop()` 仅在尚未触发且未停止时成功并清空回调。`stopped/fired` 用
  `std::atomic<bool>` 以便任意线程查询 `active()/fired()`，但 `Stop()` 与构造/析构需在 loop 线程
  （`Timer::Stop()` 直接调 `uv_timer_stop`，与 libuv 的 loop-affine 约定一致）。

**流组合器（`include/uvpp/combinators.h`）**：
- `Stream::Read()` 改为基类非虚包装：若 `pending_` 非空则一次全部返回，否则 `co_await ReadChunk(token)`；
  原虚接口更名为受保护纯虚 `ReadChunk()`，各传输/适配器实现同步改名。此前 `ReadExactly`/`ReadAtMost`/
  `ReadUntil` 把多余字节存进 `pending_` 后，普通 `Read()` 会绕过它直接读传输层，导致 `CopyN` 留下的
  尾部数据丢失；包装后三者与普通 `Read()` 共享同一 pending 缓冲，`ReadAtMost` 取一部分后剩余的
  `defgh` 可由下一次 `Read()` 读取。
- `Stream::ReadAtMost(max_bytes, token)`（`src/stream_adapters.cc`）：`max_bytes==0` 立即返回空串；
  若 `pending_` 为空先 `co_await Read()` 取一个 chunk；取 `min(max_bytes, pending_.size())`，多余
  字节留在 `pending_` 供下一次读取，保证 `CopyN` 不吞掉源流后续数据。
- `Copy` 循环 `Read -> Write`，`Stream::Write` 语义为整块写完（内部处理部分写），`CopyResult.bytes`
  累加实际写入；正常结束条件为 `UV_EOF`。`CopyN` 用 `ReadAtMost(n - written)` 精确取量，源提前 EOF
  返回 `UV_EOF`（已拷贝的前缀已写入 `dst`，但错误路径不返回 `CopyResult`）。限速未内建，可用 `Semaphore`/`CancelToken` 在上层
  控制每次 chunk 节奏，避免在库内引入调度器。
- `Singleflight<T>` 要求 `T` 可拷贝：首调用者把 `shared_ptr<Call>` 放进 `calls_` 作为 leader，
  follower `Event` 等待；leader 完成（包括返回错误）后将结果放入 `Call`，先从 map 移除（若仍是
  自己）再 `Event::Set()` 广播，因此广播后新来的调用必然开启新一轮。等待者没有 token 参数
  （`Do` 不接 token），取消等待不是当前语义；leader 帧若被取消由 `Cancelled` 的 `Result` 正常走完
  广播路径，不会永久挂住 follower。
- `FanIn` 为每个输入 `Spawn` 一个 `ForwardChannel`，全部 join 后关闭 `out`；首个错误记下并在全部
  转发协程结束后返回；输入 `UV_EOF` 视为该路正常结束。非法空指针提前取消已启动转发器并关闭输出。
  传入共享 `CancelToken` 可整体取消。`FanOut` 串行把同一值依次 `Send` 到所有输出（要求 `T` 可拷贝），
  输入 EOF/错误或任一输出失败时关闭全部输出并返回首错。`Pipeline` 同步执行映射函数，支持返回
  `Out` 或 `Result<Out>`；输入 EOF/错误、映射失败、输出失败都会关闭 `output`。

**跨线程入口**：`task.h` 新增 `detail::CallOnLoop(Fn)` 协程（同步执行 `fn()` 后返回）与
`GoOn(Loop*, Fn)`：约束 `Fn&` 可调用且返回 `void`，通过 `Spawn(loop, CallOnLoop(fn))` 在目标 loop
线程执行并返回 `JoinHandle`；在 loop 外调用时由 `Spawn` 投递，loop 内调用直接排队/执行。
调用方可用 `Join(handle)` 等结果、`Cancel()` 取消未开始任务，适合把 loop-affine 的同步初始化
或对象构造安全地迁到目标线程，协程体仍用 `Spawn`/`Go`。

**ErrGroup 增强**：`ErrGroupOptions{limit, aggregate_errors}` 构造时创建 `ErrGroupGate`（独立定义在
task.h 避免与 go.h 循环依赖）并设置 `aggregate`。Gate 的 `Acquire` 在有空槽时同步获槽，否则 FIFO
排队并挂取消 hook；`Release` 直接唤醒队首 waiter 并把槽转交（`active` 不抖动），无 waiter 才递减。
`RunInGroupLimited` 先 `Acquire(group token)`，排队期间被组取消直接返回且不记为成员失败；获槽后
用 `DeferScope` 确保任何退出路径 `Release`，再走 `RunInGroup`。`ErrGroupState::Fail` 保持首错 CAS
并取消兄弟；`aggregate_errors` 下在 CAS 前把非 `UV_ECANCELED` 或非组自身取消的错误追加到 `errors`，
因此并发多错可全部观测，而组结果仍只有一个首错。`errors()` 在成员全部结束后（loop 线程）读取，
不在运行中跨线程读；`SetLimit` 必须在 `Go` 前调用。旧 `ErrGroup(loop)` 转发默认 options，行为不变。

**边界**：`RWMutex`/`ErrGroup`/`Singleflight`/`Channel` 组合器都是 loop-affine（`Singleflight` 的
`calls_`、ErrGroup 的 `errors` 均无锁）；`Ticker::Reset/Stop`、`AfterFuncTimer::Stop` 在 loop 线程
调用；`Copy`/`CopyN`/`FanIn`/`FanOut`/`Pipeline` 的 `CancelToken` 显式传参优先，未传时依靠协程
注入 token（嵌套 Task 内部需要显式传 token 才能观察外层取消，与既有协程约定一致）。新增
`tests/test_go_g2.cc` 6 项，默认构型 849/849 全绿；跨平台对象编译检查覆盖 Windows x86_64 /
Linux x86_64·aarch64 / Android aarch64 / macOS arm64（iOS 需 Xcode SDK/CI）。`docs/PLAN-GO-COROUTINE-PARITY.md`
波次 G2 标为完成（限速拷贝 API 未内建），G3（调度公平/观测/cookbook）待实施。

### 17.87 Go 协程波次 G3：调度公平性约定、观测指标与 Cookbook（v4.15）

**调度切片与长任务告警**：uvpp 不引入抢占线程；协程在 `co_await` 处主动挂起，长 CPU 计算需要
`co_await SchedYield()`（等价 `runtime.Gosched`）让出，让已排队任务先运行。所有运行时恢复入口
（`Op::Complete`、`CoroWaiter::Unpark`、`SelectState::Wake`、`Spawn` 启动、`Join`/`ErrGroupGate`
唤醒、`WakeJoiner`）统一调用 `detail::ResumeCoroutine()`：在 `Loop::Current()` 上记录恢复前时间，
`resume()` 返回后把整个同步切片时长交给 `Loop::RecordTaskDuration()`；`Loop::Impl::Drain/DrainAll`
对 `Post` 投递的普通回调也计时。`Loop::Options::long_task_warn_threshold` 为 0 时只更新
`max_task_duration_ns`，大于 0 且切片达到阈值时累加 `long_task_warnings`。这是协作式调度的
告警指标而非抢占机制：只覆盖“进入协程/任务到下一次挂起或返回”的切片，纯原始 `uv_timer` 回调
内部不做额外计时；长任务诊断依赖该阈值，避免在每次恢复上做日志分配。

**统一观测**：`Loop::Metrics` 保留既有 libuv/协程字段，新增：
- `tasks_spawned`/`tasks_completed`：`Spawn()` 成功启动的根任务数（`Go`/`GoOn`/`UVPP_GO` 均经此），
  以及 `FinalAwaiter` 中 `self_owned` 根任务完成数；嵌套 `co_await` 子协程不计为根任务。
- `parks`：协作等待被唤醒的次数。`detail::Op::Arm()` 记录 `Loop::Current()` 与时刻，
  `Op::Complete()` 在恢复前调用 `Loop::RecordParkWait()`，覆盖所有基于 `Op` 的流/TCP/UDP/Sleep/Yield
  等 I/O；`CoroWaiter::Park/Unpark` 覆盖 Channel/WaitGroup/Event/Mutex/RWMutex/Semaphore/Ticker，
  `SelectState` 在真正 park 时记录 `armed_at` 并在 `Wake` 中上报。等待直方图为 64 桶 2x log2
  上界，故 `wait_p50_ns ≤ wait_p95_ns ≤ wait_p99_ns`，值为桶上界而非精确分位；无样本时为 0。
- `cancels`：`CancelState::Cancel` CAS 成功后向所属 loop 计数（无论本地内联还是 `Post` 到 loop），
  `CancelSource`、`Context`、`Deadline`、`JoinHandle::Cancel` 共享此计数。
- `max_wait_ns`、`long_task_warnings`、`max_task_duration_ns`；`LoopPool::TotalMetrics` 汇总累计
  计数与最大值，分位仍按 worker 通过 `LoopPool::Metrics()` 获取（汇总直方图需合并桶，当前不做）。

**Cookbook 与语义测试**：新增 `docs/GO-COOKBOOK.md` 一页式说明与 5 个可运行示例：
`go_context`（WithValue/WithTimeout/UV_ETIMEDOUT）、`go_channel`（缓冲生产消费/Close/EOF）、
`go_select`（SelectRecv 与 SelectSleep 竞速）、`go_errgroup`（limit 首错取消兄弟/聚合错误）、
`go_ticker`（Tick/Reset/Stop EOF）。`tests/test_go_g3.cc` 4 项验证 SchedYield FIFO 顺序、长任务
告警与任务/park/取消/等待分位计数、Context timeout + SelectCancel、Ticker Stop EOF、Channel 多接收者
关闭广播、ErrGroup 兄弟 `UV_ECANCELED`，以及带挂起 Channel/Select 的 loop 拆除无泄漏。
`docs/PLAN-GO-COROUTINE-PARITY.md` G3 标记完成；默认构型 853/853 全绿。

### 17.88 KCP v2（CONV64 v1.0）协议核心与认证优先迁移（v4.16）

v2 的目标是把 KCP 会话标识从 32 位扩展到 64 位并删除 4 字节 session tag：高 32 位由
PING 发起方分配、低 32 位由 PONG 响应方分配，节点各维护 high/low 两套全局活跃集合。
`KcpConvHalfAllocator` 启动时用 `uvpp::RandomBytes()`（libuv `uv_random`，OS CSPRNG）取
32 位 seed，`next=seed/used=0`；每次分配 `next+=1`，活跃集合命中则 `dup_on_alloc` 并继续
自增，`used>=2^32` 时重新取 seed，CSPRNG 失败返回错误且不产出候选值（fail closed，无
time/rand/PID 降级）。`KcpConvSpace` 把 high/low 两个分配器组合成节点级 conv 空间，
release 幂等并允许半位在会话销毁/半开超时后回收。

线格式采用 29 字节小端统一头（`conv64|ctrl|cmd|frg|wnd|ts|sn|una|len`），`ctrl` bit5..4 为
keyphase，其余保留位发送为 0、接收非 0 判 malformed。明文帧是 `header||payload`；密文帧是
`header||AEAD(payload, nonce=sn, AAD=header||src||dst)||tag16`，`len` 只记明文长度。这样密文
认证失败时无需触碰 sn 窗口/RTT/路径状态，`KcpDemux` 严格把 AEAD 验证放在任何状态更新和
输入回调之前，按源记录 `AuthFailureCount(src)`。控制帧独立于 29B 头：`"UVK2"|ver|cmd|len|payload`，
PING/PONG 携带 half_conv、nonce、公钥；CONFIRM 携带 conv64 与首包数据；PATH_CHALLENGE/
RESPONSE 携带 conv64 与随机 nonce。`KcpNegotiator` 实现 `(conv_hi,nonce)->conv_lo` 10s
幂等缓存、单源 PING 5s 限速、4096 全局 pending 上限、10s 半开超时释放 low 半位，拒绝路径
一律静默丢弃。`KcpPathValidator` 实现候选 ≤4、每路径 5s 一次挑战、1s 超时/3 次重试、
30s 老化、挑战发送字节 ≤3×已收字节的防放大门槛，只有匹配随机 nonce 的 PATH_RESPONSE 才
切换 `current_path`；明文默认拒绝新地址，`plain_auto_migrate` 仅作内网白名单显式开启。

v1 与 v2 按规范独立 socket/端口灰度共存，本波不修改 vendored `ikcp` 的 24B 头与既有
`KcpStream`/`KcpListener`/P2P 接线，因此全量 865 项回归保持通过；v2 的 ikcp 29B 内核替换与
真实数据面适配留待后续波次。新增 `docs/DESIGN_KCP_PROTOCOL.md`、`tests/test_kcp_protocol.cc` 12 项
（含 8 线程 120 万活跃无重复、reseed 边界、幂等/限速/半开超时、认证先于状态、路径验证与
防放大、明文策略），ASan/UBSan 通过；Windows x86_64 / Linux aarch64 / Android aarch64 /
macOS arm64 交叉编译通过。

> v4.17 更新：上述“v1 与 v2 双 socket 灰度共存”已被最终决定取代，KCP 只保留 64 位 conv 实现与接口，详见 §17.89。

### 17.89 KCP 全链路 64 位 conv 唯一化（v4.17）

按用户决定「kcp 只保留 64 位 conv 实现和接口」，v4.17 不再保留 v1 24B 头、32 位 conv 或
UVKC Ping/Pong 协商路径，KCP 在库内只有一种会话标识与线格式：

- **内核**：`third_party/kcp/ikcp.{h,c}` 直接实现 29B 小端统一头（`conv64|ctrl|cmd|frg|wnd|
  ts|sn|una|len`）与 `IUINT64 conv`；`ctrl` 仅 bit5..4 可用，其余保留位非 0 返回 `-4`；
  `mtu` 表示完整明文帧上限，MSS = `mtu - 29`，密文调用额外预留 16B AEAD tag。原来的
  `ikcp_v2.*` 副本、`KcpV2Conn` 独立类与旧 24B 内核全部删除，`KcpConn` 即唯一 64 位实现。
- **`KcpConn` / `KcpStream` / `KcpListener`**：`KcpOptions::conv`、`KcpConn::conv()`、
  `KcpStream::conv()` 及 `p2p::Socket` 会话表键全部改为 `uint64_t`；`KcpConn` 在输出回调
  把内核 flush 批次按 `29+len` 切成单帧数据报；`KcpStream::Dial` 用 CSPRNG 生成非零
  conv64（失败 fail closed），`Adopt` 使用调用方 conv64；FIN 改为 12B（conv64+`"uvpp"`），
  小于最小合法帧 29B；`KcpListener` 读前 8 字节 conv64 分用。删除 `DialNegotiated`、
  `AttachConvNegotiator`、`AttachConvRegistry`、`KcpSessionRegistry`、`KcpConvNegotiator`
  与 `kcp_conv.{h,cc}`。
- **迁移与认证**：`KcpAuthProvider` 移至 `include/uvpp/kcp_auth.h`，供 v2 与 `p2p_crypto`
  共用；`KcpMigrationState` 保留 AEAD 密文认证迁移与显式 PlainTag，但外层头升级为 conv64：
  明文 tag 头 12B=`conv64+tag32`，密文信封 16B=`conv64+"UVKE"+ver+flags+rsvd`，AAD 追加
  LE64 conv；`ParseKcpHeader` 从偏移 17 读 `sn`，最小数据报 29B。
- **P2P 与 FEC**：`KcpHub`/`P2pKcpOptions::conv` 为 `uint64_t`；`UFEC` 分片头扩展为
  28B（conv64+`"UFEC"`+ver/flags/rsvd+group/shard/shards/sealed_len），FEC AAD 绑定 LE64
  conv；`Commit::conv` / `TransportRouterOptions::kcp_conv` / Protobuf commit conv 均
  64 位，二进制 envelope 使用 `AppendU64/U64`，varint 不再禁止大于 `0xFFFFFFFF` 的值；
  `P2pKcpOptions::registry` 删除。`KcpDemux` 新增 `FrameInputCallback`，优先于字节级回调。
- **兼容性与验证**：不提供 32 位回退；`UVPP_KCP_CONV_MIGRATION=OFF` 只裁剪 v2/迁移及依赖
  它的 P2P 集成，KCP 传输仍为 conv64。KCP 相关测试 60 项全绿（含新增 `test_kcp_protocol_conn`
  5 项：29B 单帧、64 位 conv 端到端回环、丢包重传、AEAD demux 篡改隔离、认证源迁移保持
  conv），全量 `build/uvpp_tests` 与四平台交叉编译见 CHANGELOG v4.17.0。

### 17.90 公共版本号头文件与版本一致性守卫（v4.18）

v4.18 把原先只在构建/安装树生成的 `uvpp/version.h` 收敛为源码树内的公开头文件
`include/uvpp/version.h`：直接 `#include <uvpp/version.h>` 即可在未执行 CMake configure
的源码环境中解析，安装时随 `install(DIRECTORY include/uvpp ...)` 一起落盘；删除
`cmake/version.h.in`、`configure_file`、`generated` 构建包含路径与单独安装生成头的规则，
消除同名头文件双来源。

头文件保持 C/C++ 双可用：宏区（`UVPP_VERSION_MAJOR/MINOR/PATCH/STRING/NUMBER` 与
`UVPP_VERSION_AT_LEAST(major, minor, patch)`）不依赖任何头，可供 C 代码和 `#if` 使用；
`#ifdef __cplusplus` 区只包含 `uvpp/export.h`，声明 `uvpp::VersionString()`（返回
`UVPP_VERSION_STRING`）与保留的 `uvpp::LibuvVersionString()`。实现位于 `src/version.cc`，
libuv 最低版本 `static_assert` 不变。

版本号仍以顶层 `CMakeLists.txt` 的 `project(uvpp VERSION X.Y.Z)` 为准；配置阶段读取
`include/uvpp/version.h` 的 major/minor/patch 与字符串宏，与 `PROJECT_VERSION` 逐项比对，
不一致直接 `FATAL_ERROR` 并指明两处修改位置，避免 bump 版本时漏改。版本升至 `4.18.0`；
`tests/test_version.cc` 只包含 `<uvpp/version.h>` 验证宏自洽、`UVPP_VERSION_AT_LEAST`
边界与运行时查询，`tests/package-consumer` 增加 `VersionString()` 与头宏一致检查。
协议线格式、ABI 数据结构与 KCP 64 位 conv 实现均不变。

### 17.91 version.h 唯一版本来源与 project() 前解析（v4.19）

v4.19 把版本来源彻底反转到源码树公开头 `include/uvpp/version.h`：顶层
`CMakeLists.txt` 在 `project()` 之前用 `file(READ)` + 正则解析
`UVPP_VERSION_MAJOR/MINOR/PATCH` 与 `UVPP_VERSION_STRING`，再以拼接出的
`major.minor.patch` 作为 `project(uvpp VERSION ...)` 的参数。因此 `PROJECT_VERSION`、
`uvpp-config-version.cmake` 的 `PACKAGE_VERSION`、库的 SOVERSION 与安装目录全部由头文件
派生，`CMakeLists.txt` 不再保存任何版本字面量；一次发布只需改 `version.h` 一处。

`project()` 前同时执行配置期自洽校验：任一版本宏缺失，或 `UVPP_VERSION_STRING` 不等于
`MAJOR.MINOR.PATCH` 拼接结果，立即 `FATAL_ERROR`；v4.18 的“CMake 为准 + 配置期逐项比对
头文件”守卫随之移除，避免两个来源。公开宏、`version.h` 内容与运行时 `VersionString()`、
ABI 均保持 v4.18 形态，`tests/package-consumer` 仍以
`UVPP_EXPECTED_PACKAGE_VERSION="${uvpp_VERSION}"` 校验包版本与头宏一致。版本号升至
`4.19.0`。

### 17.92 UVPP_VERSION_STRING 由数字宏自动生成（v4.19.1）

v4.19.1 去除 `version.h` 中最后一个冗余字面量：通过两级字符串化辅助宏
`UVPP_DETAIL_STRINGIFY(x)` / `UVPP_DETAIL_STRINGIFY_IMPL(x)`，先展开
`UVPP_VERSION_MAJOR/MINOR/PATCH` 为数字 token，再由 `#x` 转为字符串；相邻字符串字面量
`"4" "." "19" "." "1"` 在翻译阶段拼接为 `"4.19.1"`，`UVPP_VERSION_STRING` 的类型与
C/C++ 可用性不变。CMake 不再解析或比对 `UVPP_VERSION_STRING`，只解析三个数字宏，字符串
与数字的一致性由预处理器展开本身保证。现有 `tests/test_version.cc` 对
`UVPP_VERSION_STRING == to_string(MAJOR)+"."+to_string(MINOR)+"."+to_string(PATCH)` 的
断言直接覆盖该推导。版本升至 `4.19.1`。

### 17.93 按模块划分目录与无旧路径兼容迁移（v5.0.0）

v5.0.0 把平铺的公共头、实现、测试与示例按十个功能模块重组：`core / platform /
transport / web / p2p / signaling / pcdn / resilience / observability / rpc`。139 个模块头（含 8 个模块 detail 头）
迁到 `include/uvpp/<module>/`（`uvpp.h` 与 `version.h` 仍在根目录），122 个实现文件按同名目录
迁到 `src/<module>/`（内部头在 `src/<module>/detail/`，`src/transfer/` 并入
`src/pcdn/transfer/`），测试迁到 `tests/unit/<module>/` 与 `tests/integration/`，夹具在
`tests/support/`，54 个示例迁到 `examples/<module>/`。按用户要求不保留旧 include 路径转发头：
所有代码与 consumer 直接使用新的 `<uvpp/<module>/...>` 路径，旧到新映射由
`docs/LAYOUT-MAP.md` 给出，`scripts/ci/check_layers.py` 强制检查头文件归属、根目录仅允许
`uvpp.h`/`version.h`、include 路径存在以及不新增跨模块依赖（迁移前已存在的 42 条跨层边
记录为基线）。库源码清单拆分到 `cmake/modules/<module>.cmake`（基础源与可选特性源分别列表），
`CMakeLists.txt` 聚合为单一 `uvpp` 目标；测试/示例清单同步改为模块路径；`tests/package-consumer`
升级为 `find_package(uvpp 5.0 REQUIRED)`；版本升至 `5.0.0`。公共符号、`uvpp::` 命名空间、
CMake 选项与协议线格式不变，但 include 路径变更是 BREAKING。

### 17.94 模块 umbrella 头与元数据存储抽象（v5.1.0）

v5.1.0 为十个模块各生成一个根目录伞头 `include/uvpp/<module>.h`，按字典序包含该模块
（不含 `detail/`）的全部公共头；`uvpp/uvpp.h` 退化为只包含十个模块伞头与 `version.h`。
这样使用者可以在「一个总伞头 / 一个模块伞头 / 一个具体头」三档粒度中按依赖成本选择，
同时不再需要在每个业务文件里手写几十条模块头 include。`scripts/ci/check_layers.py` 的
`ROOT_ALLOWED` 扩展为 `uvpp.h`、`version.h` 与十个模块伞头，并把通过伞头引入的跨模块
依赖按同一条依赖方向规则检查。

元数据存储按 `docs/PLAN-METADATA-STORE.md` 落地为「抽象在 core、实现是可选插件」：
`include/uvpp/core/store.h` 定义 `store::MetadataStore` 与 `OpenStore()`，不包含任何
sqlite3 头；`UVPP_PLUGIN_STORE_MEMORY`（默认 ON）提供零依赖内存实现；
`UVPP_PLUGIN_STORE_SQLITE` 与 `UVPP_PLUGIN_STORE_SQLCIPHER` 互斥，后者需要外部
SQLCipher 头/库，二者共享 `src/core/store_sqlite.cc` 的参数化绑定、事务与错误映射，
差异只在 `PRAGMA key` 与认证错误归类。SQLCipher 密钥通过 `StoreOptions::encryption_key`
运行时传入，不进入日志或元数据表；默认构型零数据库依赖，请求未编译后端返回
`UV_ENOTSUP`。CAS 冲突与批量回滚统一映射为 `UV_EAGAIN`，损坏的 SQLite 文件映射为
`UV_EPROTO`，只读写操作映射为 `UV_EPERM`。

### 17.95 统一二进制编解码工具 util::codec（v5.2.0）

v5.2.0 按 `docs/PLAN-CODEC.md` 落地 `uvpp::util::codec`（公共入口
`include/uvpp/core/util/codec.h`，自动进入 `<uvpp/core.h>` 与 `<uvpp/uvpp.h>`）。公共头只包含
标准库与 `export.h`/`result.h`，**不包含 `<uv.h>`**：重试/越界等错误码在
`src/core/util/codec.cc` 中映射为 uvpp 既有的 `UV_*` 错误码（`UV_ENOBUFS`、`UV_EINVAL`、
`UV_EMSGSIZE`、`UV_E2BIG`、`UV_EPROTO`、`UV_ENOTSUP`），因此仅包含 codec 头并链接 uvpp 即可使用，
头文件独立编译也不需要 libuv include 路径。

内部分四层放在 `include/uvpp/core/detail/codec/`：`primitive.h`（公开 `load/store_be|u16_le/32/64`、
`load/store_be|f32_le/f64` 与严格/宽松 LEB128 varint）、`primitive_c.h`（C 兼容的 load/store
底层，供 vendored `third_party/kcp/ikcp.c` 与旧 `detail/endian.h` 薄包装共享，消除重复的
memcpy/byteswap 实现）、`writer.h`（写入固定 `span<std::uint8_t>` 或 `measuring()` 只计长度；
字段/容器失败回滚游标并保持 sticky error）、`reader.h`（逐原语失败不推进游标，字符串/字节块返回
输入上的零拷贝视图，支持 `Rewind`）、`container.h`（五类容器模板与嵌套、元素数量/深度上限）。
所有多字节字段与容器方法统一为“类型/容器名在前，`_be`/`_le` 后缀”（如 `u32_be`、`i64_le`、`f64_be`、`vector_be`、`map_le`），单字节 `u8`/`i8`、`bytes`/`raw_bytes`/`string` 不区分大小端、不附加后缀；不依赖主机字节序；浮点用 `std::bit_cast` 保留 IEEE-754
位模式。`CodecLimits` 对 writer/measure 的整包字节、字符串长度、容器元素数、嵌套深度，以及
reader 的总输入/字符串/容器/深度提供硬上限。有序容器（`set`/`map`）同数据编码稳定；无序容器
只保证往返一致，不序列化哈希结构。

首批迁移沿用既有 wire 格式不变：TLV（`src/core/tlv.cc`）的 tag/len varint 与写端长度计算改为
`util::codec`（TLV 仍保持 canonical varint、tag 0 拒绝与未知字段逐字节透传），旧
`uvpp::codec::AppendVarint/VarintSize/DecodeVarint` 改为薄转发（保留历史宽松 varint 与
`UV_EINVAL` 行为）；uvpp KCP 封装层（`src/transport/kcp.cc`、`kcp_{wire,frame,conv,handshake,session}.cc`、`kcp_migration.cc`、
`kcp_stream.cc`、`src/p2p/p2p_kcp.cc`）的手写大小端工具全部改为 codec primitive，
`third_party/kcp/ikcp.c` 通过共享的 `primitive_c.h` 保持 C 编译不变。其余手写协议字节解析点
（signaling/rpc/p2p wire/STUN/TURN/FEC/持久化等）在后续批次按同一规则清理，新增二进制协议字段
默认使用 `util::codec`。测试见 `tests/unit/core/test_util_codec.cc`；默认构型全量测试与
`scripts/ci/check_layers.py` 通过。

## 17.87 可定制日志模板、字段模型与多目的地（v5.3.0）

**字段与上下文**（`include/uvpp/observability/log.h`）：`Record` 在保留原有级别/timestamp_ns/
thread_id/tag/message 的基础上，尾部追加 process_id、coroutine_id、SourceLocation 源码位置、
logger/service/env/host、trace/span/parent、request/node、error_code 与结构化 fields 视图；
`StoredRecord` 拥有完整字符串副本供异步队列与 MemorySink 安全存活。`LogContext`/`ContextScope`/
`ScopedField` 基于 thread_local 栈实现 MDC 式上下文，析构逐层恢复；`Logger::LogAt/LogWithFieldsAt`
在记录构造时自动注入当前上下文、源码位置与 KV，旧 `Log/Info/Warn...` 保持空 source、不读取上下文之外
的额外开销。`trace::` 增加 `SpanId`（64 位 16 hex）、`SpanContext`、`SpanScope`（析构恢复并同步
`trace::Current()`）与 W3C traceparent 解析/格式化（拒绝全零 trace/span 与非法版本/字符）。

**模板与格式器**（`log_format.h` / `src/observability/log_format.cc`）：`TextFormatter` 在配置阶段把
模板编译为 segment 列表，支持命名占位符、别名、`{{`/`}}` 字面量、对齐/宽度/精度/大小写/short/full/
json/color/default/kv-key 等格式参数、UTC 与本地时间（`rfc3339/ms/us/ns`、`unix*` 与常用 strftime
风格含 `%3f/%6f/%9f/%z`）、级别全称/缩写/severity number、error 名（`uv_err_name`）。渲染走固定
容量 Writer（软截断按 UTF-8 边界，容量不足返回 `UV_ENOBUFS`），格式错误在 `Create` 返回
`UV_EINVAL`。`JsonFormatter` 输出单行 NDJSON：字段固定顺序、空字段默认省略、合法 UTF-8 校验并将
非法字节替换为 U+FFFD、敏感键（authorization/cookie/token/password/secret/api_key/session 等）值
替换为 `***`、结构化 KV 保留数字/布尔类型；`otel_fields` 模式输出 `severity_text/severity_number/
body/trace_id/span_id/caller/attributes`。内置 `Preset`（Default/Console/ConsoleDetail/Glog/Log4j/
Json/OtelJson）与 `PatternForPreset/IsJsonPreset`。

**Sink 与极简配置**（`log_sinks.h` / `src/observability/log_sinks.cc`）：`ByteSink` 作为字节目的地
抽象，`ConsoleSink` 支持 stdout/stderr 或外部 stream、TTY 自动颜色、级别与 tag 前缀过滤；
日志内置输出统一收敛为两种 Sink：`ConsoleSink`（Android logcat / iOS os_log / Windows·Linux·macOS 终端，按平台自动选择）与 `FileSink`（唯一文件输出，固定平铺配额布局 `<module>.<process>.<yyyymmdd>.<seq>.log`，写路径默认 mmap 环形 WAL、环满同步刷盘不丢行、进程崩溃后启动恢复、后台按间隔刷入归档并支持旧文件异步 zip/gzip 压缩与配额回收）。旧的 `FlatFileSink` 仅作为私有归档 writer 存在于 `src/observability/log_archive.h`，不再作为公开 Sink；`AsyncSink`/`MultiSink`/`CallbackSink`/独立平台 Sink/`MmapSink` 已移除。`Setup/SetPattern/AddConsole/AddFile/ResetDefault` 提供一行式默认 Logger 配置。

**构建与验证**：`log_format.cc`/`log_sinks.cc` 加入 `cmake/modules/observability.cmake`，
`log_format.h`/`log_sinks.h` 加入 `observability.h` 伞头；新增 `test_log_template.cc` 15 项用例；
默认构型全量 893 项 0 失败、`check_layers.py` OK。未纳入本版的后续项：gzip 归档、配置热更新、
协程调度器自动上下文传播与零分配格式器深度优化（记录在 `docs/PLAN-LOG-TEMPLATE.md`）。

## 17.96 IPv4/IPv6 能力探测、NAT 两轴画像与四套接字 STUN Responder（v5.4.0）

**能力与标签**（`p2p/ip_capability.h` / `src/p2p/ip_capability.cc`）：`Ipv6AddressClass` 对 IPv6
前缀分类（unspecified/loopback/link-local/ULA/NAT64/IPv4-mapped/multicast/global/other，
`2001:db8::/32`、6to4、Teredo 不误报为公网单播）；`NatLabel` 由 RFC 5780 的 mapping × filtering
两轴纯函数 `DeriveNatLabel` 推导，`open_internet` 仅当 mapping 与本机地址一致（IPv4 无 NAT 或
IPv6 公网前缀）且过滤 endpoint-independent；非公网 IPv6 锥形归 `nat66`；全失败或 P0 无响应归
`udp_blocked`。`ProbeLocalIpCapability` 只做本地探测（AF_INET/AF_INET6 UDP socket 创建、接口枚举、
UDP `connect()` 路由可达性），不发送任何数据报；网卡列表复用 `uvpp::InterfaceList`。

**STUN 扩展**（`p2p/stun.h` / `src/p2p/stun.cc`）：属性补充 `SOURCE-ADDRESS`/`CHANGED-ADDRESS`/
`PADDING`/`CACHE-TIMEOUT` 与 `Binding Indication`。`Responder` 从三槽位扩展为四槽位
（A:P1/A2:P1/A2:P2/A:P2）：`primary_alternate_port` 未显式给出时在已配置三坐标基础上自动补 A:P2，
失败则退回三槽位保持旧行为；`CHANGE-REQUEST` 以槽位位图翻转 IP/端口，change-port alone 从 A:P2
应答；`OTHER-ADDRESS` 按接收槽位对角选择；同源同事务 5 秒内重发缓存应答；每源 IP 与全局令牌桶
在解析前丢弃超限包；响应带 `CACHE-TIMEOUT`（默认 600 秒）。

**主端口探测**（`p2p/p2p.h` / `src/p2p/p2p.cc` + `p2p/nat_discovery.h`）：`Socket::DiscoverNatProfile`
只使用当前主 UDP socket，不另开探测 socket。流程：P0 主探针（失败/超时给出 `udp_blocked` 画像值）→
`mapped==local` 早停跳过 X2/X3（仅补过滤）→ 映射 X1/X2/X3 分类 → 过滤 P3（change-IP+port）失败
回落 change-port（四槽位服务端可区分 address-dependent 与 address-and-port-dependent）→
`RESPONSE-ORIGIN` 必须与报文实际源一致，否则归因 `PROBE_INCONSISTENT`。单探针默认 400 ms、
最多 1 次重试、总预算 1500 ms，超预算不再发新探针；取消返回 `UV_ECANCELED`。支持模式 B
`alternative_nodes`：主服务端无 alternates 时用若干独立节点只测 mapping，filtering 保持 unknown。

**验证与后续**：新增 `tests/unit/p2p/test_nat_discovery.cc` 7 项；全量 900 项 0 失败、
`check_layers.py` OK。v5.20.0 起计时使用 `clock::uptime_ns()`（`MonotonicNanos()` 保留为其兼容包装）。

**v5.21.0 缓存/上报/候选策略**（`p2p/nat_discovery.h` / `src/p2p/nat_discovery.cc`）：`NatProfileCache`
按地址族缓存 `NatProfile`（默认 600 s，基于 `clock::uptime_ns()`），支持 `InvalidateOnNetworkChange()`
网络变更失效（递增 network generation）与 `RecordConnectResult()` 60 s 窗口连续 3 次失败触发重测；
`Socket::DiscoverNatProfileCached()` 命中缓存不重发 STUN，未命中探测后写回。`BuildNatReport()` 输出
调度/拨测用结构化字段；`EvaluateNatLinkStrategy()` 按 §10.1 矩阵给出 IPv4/IPv6 可用性/直连/打洞/
偏好 IPv6/中继兜底；`ApplyNatPolicyToCandidates()` 过滤不可用地址族候选并把策略折叠进
`P2pCandidate::priority`。`DiscoverNatProfile` 本身计时全部切换为 `clock::uptime_ns()`；`NatProfile`
增加 `family/rtt_ms/probed_at_ns`。独立服务端示例、P1/P2/P3 并发与 netns/真机验证仍在
`docs/PLAN-IP-NAT-DISCOVERY.md` 待办；端口映射设备发现与多协议映射另见
[`docs/PLAN-PORT-MAPPING.md`](PLAN-PORT-MAPPING.md)。

**v5.22.0 端口映射设备发现（`p2p/nat_upnp.h` / `p2p/nat_gateway.h`）**：纯编解码 `nat_upnp`
提供 SSDP `M-SEARCH` 构造/响应解析与 UPnP description XML 解析（禁 DOCTYPE/ENTITY，限制 64 KiB、256 节点、32 层，
拒绝不平衡标签），按 `WANIPConnection:2 > WANIPConnection:1 > WANPPPConnection:1` 选服务，`controlURL`
仅允许相对/同主机 `http`。`DiscoverGateways()` 在总预算内用 `TaskGroup` 并发跑 NAT-PMP `Address Query`
（网关 UDP 5351，主 socket 之外的独立发现 socket，不创建映射）、PCP `ANNOUNCE`（24 B 请求、校验 R/opcode/结果/回显
client IP）与 SSDP M-SEARCH（独立临时 UDP socket；校验 `LOCATION` 主机与响应源主机一致，拉取 description
用 `p2p` 允许的 `Tcp`/`TcpStream` 极简 HTTP/1.1 GET，不引入 `web`；仅支持 `Content-Length` 或关闭连接，
拒绝 `Transfer-Encoding: chunked` 与超大 body）。结果按可用性 + 协议优先级（NAT-PMP 10 / PCP 20 / UPnP 100）
排序，`GatewayDevice` 记录协议/网关/控制端点/controlURL/模型名/能力与 `clock::uptime_ns()` 发现时间。
`GatewayDiscoveryCache` 提供 30 min 正向缓存、每协议 5 min 负缓存、`InvalidateOnNetworkChange()` 递增
generation；`DiscoverGatewaysCached()` 命中直接返回、跳过负缓存协议、探测后写回正/负结果。缓存/负缓存/网络失效
已在 `test_nat_gateway.cc` 用假网关/假 SSDP/假 HTTP 验证。v5.22.0 未包含：SCPD 查询与租期上下限读取、
SOAP `AddPortMapping`/`DeletePortMapping`/`GetExternalIPAddress`、`PortMapper` 续期/回退/熔断、PCP IPv6/PEER、
映射候选注入，按 `docs/PLAN-PORT-MAPPING.md` 排期在 v5.23–v5.25 实施。

**v5.23.0 UPnP SOAP 客户端、PortMapper 与主 socket PCP 映射**：`nat_upnp` 在 SSDP/XML 之上新增 SOAP envelope/action 参数构造（`UpnpBuild*`）、fault/响应解析（`ParseUpnpSoapFault`、`ParseUpnpExternalIpResponse`、`ParseUpnpMappingEntryResponse`）、UPnP 错误码→libuv 负码映射（718→`UV_EADDRINUSE`、725→`UV_ENOTSUP` 等）与 `UpnpIgd` 客户端（5 个 action，经 p2p 内部 HTTP 助手 `nat_http.h` 走 `Tcp/TcpStream`，仅 http、同主机、64 KiB 上限、超时映射 `UV_ETIMEDOUT`，不依赖 `web`）。`PortMapper` 负责发现→按 PCP > NAT-PMP > UPnP 顺序尝试→失败熔断→UPnP 718 换端口/725 降级永久租期→续期（`renewal_at_ns` 为半租期夹取 [30s,1800s]）→按原协议回退→删除；NAT-PMP/PCP 的请求由 `PortMapperBackend` 注入到 `p2p::Socket` 主 UDP socket（`Socket::MapPortAuto` 绑定 `MapPort/PcpMapPort`，`Dispatch` 识别网关 PCP 应答并计入 `stats.nat`，PCP 客户端 IPv4 由临时 UDP `Connect(gateway)` 读路由源地址，不发包）。`nat.h` 公开 `PcpEncodeMap/PcpDecodeMap/PcpResultError`，与 NAT-PMP 线格式对称；`Socket::ReleasePortMapping` 调用 `PortMapper::Release`。后台定时续期/候选注入/网络失效回调留 v5.24.0。测试 `test_port_mapper.cc` 覆盖 SOAP 编解码与假 SOAP 服务端、718/725/拒绝/超时/熔断、状态机回退/续期/删除/网络失效、以及假 UDP 网关断言 MapPortAuto 的源端口始终等于主 socket 端口。

**v5.24.0 PCP IPv6/ANNOUNCE/受控 PEER、自动续期/丢失回调与映射候选注入**：`nat::Pcp` 支持 IPv4/IPv6 网关与 pinhole MAP，客户端地址/外部地址按 IPv4-mapped 或原生 IPv6 编解码；新增 ANNOUNCE（24 B，不建映射）、受 `PcpPeerPolicy` 白名单约束的 PEER（80 B，默认 `UV_EACCES`，不暴露 THIRD_PARTY）；结果码提供 `PcpCode/PcpResultCode/PcpResultName` 结构化视图；重传加 0..window/8 随机抖动。`PortMapper` 用一次性 `Timer` 按 `renewal_at_ns` 自动 `Renew()`，失败先发 `on_mapping_lost` 再熔断回退；网络变化清理并通知 `UV_ENETUNREACH`；`preserve_internal_port` 默认优先请求内部端口用于对称 NAT 可预测候选。`nat_discovery` 新增 `BuildMappingCandidate/UpsertMappingCandidate/RemoveMappingCandidate` 把活动租约注入 `kDirectPublic` 候选（同 `(family,port)` 保留高优先级），`Socket::MapPortAuto` 保存候选、丢失/Release 撤回，`SetPortMappingLostCallback` 对接上层重探。


### 17.x 双时钟与连续时钟定时器（v5.20.0）

`uvpp::clock` 提供两条单调时钟：`ClockType::uptime`（系统休眠暂停；Linux/Android `CLOCK_MONOTONIC`、
Darwin `mach_absolute_time`、Windows `QueryPerformanceCounter`）与 `ClockType::continuous`（休眠继续
计入；Linux/Android `CLOCK_BOOTTIME`、Darwin `mach_continuous_time`、Windows
`QueryUnbiasedInterruptTimePrecise`，不可用时降级并在 `clock::Capabilities()` 标记 `continuous_degraded`）。
读取失败返回 `Result<Nanos>` 负错误码，不返回伪造的 0；`MonotonicNanos()` 委托 `clock::uptime_ns()`。

`Timer` 默认仍走 `uptime`（行为与 libuv 完全一致）。选择 `continuous` 时，`src/core/timer.cc` 为每个
loop 维护独立截止时间表（`(deadline_ns, sequence)` 排序），Timer 自身的 `uv_timer_t` 只作为唤醒器；
`Loop` 内建一个 unref 的内部 `uv_prepare_t`，每次 libuv 迭代开始调用
`detail::PollContinuousTimers(loop)`，基于一次连续时钟快照批量触发到期回调：一次性按 deadline 顺序
逐个触发，重复定时器合并错过周期并推进到下一个未来周期（不风暴），回调内新建/修改的定时器下一轮
生效，已 Stop 的不触发。适配实现集中在 `src/core/clock.cc` 与 `src/core/timer.cc`，公共头保持
`include/uvpp/core/clock.h` / `timer.h`，`core` 层不依赖平台公共头或 observability。不承诺后台唤醒：
进程冻结期间不执行回调，恢复后的补偿发生在下一次 loop 迭代开始。

## 18. 明确不做的能力，以及为什么

| 能力 | 为什么不做 |
| --- | --- |
| `ping` / `tracert` | `uv_poll` 能等到 ICMP 原始套接字可读，但收发 ICMP、构造/校验报文、TTL 递减、路由推断都是网络诊断模块的活；而且原始套接字在 Windows 上要管理员权限、Android 上要 `CAP_NET_RAW`，做成库能力等于把平台权限问题塞给使用者。需要时用 `Udp` + 原生套接字（`NativeSocket()`）在业务层做 |
| 基于 libuv 的共享内存日志库 | 那是日志管道（共享内存布局 + 消费端 + 落盘 + 轮转 + 崩溃恢复），libuv 只能提供"谁来定时 flush"。把它塞进事件循环库，会让"库的职责"从"把 libuv 变成 C++"变成"造一个日志系统" |
| `select` | 见 §16.6 |
| 常驻 `StreamReader` / `WriteAll(span)` 零拷贝 | 前者制造第二个"谁拥有缓冲"的生命周期问题（`Read()` + `ReadExactly`/`ReadUntil` 的残留缓冲已覆盖分帧）；后者要么多一次拷贝，要么要求调用方保证缓冲活到写完，等 `Buffer`/写请求池落地再谈 |
| M:N 调度器 | 协程帧与句柄、loop、线程强绑定；`uv_*` 不支持跨 loop 迁移，包一层也变不出来。`LoopPool` 给的是 N 个**独立** loop（多进程/多线程各自为战），不是"把协程在 loop 之间搬" |
| 池内工作窃取 / 连接迁移 | 见 §17.16.3：`uv_tcp_t` 属于创建它的 loop，迁移等于重造 socket；要让连接跟着负载走，正确答案是"分片路由"或"接收线程传 fd"，不是池 |
| QUIC / HTTP3 | 见 §17.10.8：多路复用、连接迁移、0-RTT 都不是 `Stream` 装饰器能表达的语义，libuv 只给 UDP 数据报 |
| HTTP/2 | 二进制分帧 + 连接级流控 + HPACK 动态表，逐连接状态机（不是逐消息变换）。它要的是一个"多路复用传输"，与 `Stream` 的"一条流 = 一条连接"模型冲突；真要做得先有 §17.10.8 那套多路复用层 |
| HTTP 路由 / 中间件 / cookie / 会话 | 应用策略，不是传输设施；进了库就变成"要么全用、要么绕过" |
| WebSocket 的其它扩展（`permessage-deflate` 除外） | RSV 位的语义由扩展定义，每加一个就是一层新的状态机。只实现了 RFC 7692 这一个有广泛实现的扩展（§17.26）；其余扩展一律"RSV 置位即错误" |
| 摘要算法自实现 / HKDF / BLAKE3 内置 | 内嵌一份自己的 SHA-2 或 BLAKE3 源码，等于把"密码学实现审计"变成库的义务：侧信道、长度扩展、secrets 处理都得自己兜。所以 v3.38 的 `hash::` 只做两件事：**内置 XXH64**（非密码学，8 KB 粒度的错误检测，不需要审计），**SHA-256 走已依赖的 OpenSSL**（`UVPP_HAS_FILTER_CRYPTO`，与 TLS 是同一份实现）。BLAKE3 与 XXH3 同处理：`Available()` 返 false、`Create` 报 `UV_ENOTSUP`，要就链上游。通用 `hash::` 仍不单独开放 HKDF；HKDF-SHA256 只在 v4.08 的 P2P 密钥调度适配器 `p2p_crypto` 内部使用（§17.80） |
| TURN 分配（客户端或服务端） | 那是"租一个中继端口"：鉴权、分配生命周期、permission/channel 绑定、服务端的端口池与配额。对称 NAT 互打只能靠它，但它是一个独立的服务，不是一个传输装饰器。`stun::` 留了位置（`ice::` 的 `kRelay` 候选），要做时按 §17.32 的形状再加一个 `turn::` |
| SDP / trickle-ICE 线上格式 / DTLS-SRTP | WebRTC 的栈。候选怎么交换是业务决定（WebSocket、KCP 信令、自己的调度中心都能用），一旦把 SDP 解析写进库，"某家浏览器的方言"就会变成库的兼容性负担 |
| UPnP / IGD（SSDP + SOAP） | 不在 §17.33 一起做的原因不是「没用」，而是「形状不同」：它要组播发现设备、拉设备描述 XML、拼 SOAP 动作，是一套 HTTP 客户端 + 最小 XML 抽取器的组合。它能复用 `http::Client`，但成功率的现实值远低于 NAT-PMP/PCP（大量 CPE 实现残缺），定位是**加速项**而不是前提，排在 `ice::` 之后再评估 |
| `uv_tty` / `uv_fs_event` / `uv_replace_allocator` / `uv_backend_fd` | 平台语义差异大或与"库不该接管全局"冲突，见 §11 |
| 自研 KCP / 多路径 KCP | KCP 是 2000 行、有十年公网验证的 ARQ，自己重写只会更快地重写同样的 bug；多方已经把"多路径"做成了上游特性，uvpp 只要保证 `KcpConn` 的 `OutputFn` 允许多个出口，接线留给业务。要新传输（QUIC/SRT）就按 `KcpStream` 的形状再加一个 `Stream`，而不是把 KCP 改成万能协议 |
| 缓存：ARC / W-TinyLFU 作**默认**、分布式缓存 | 两个结构 v3.39 已作为**可选策略**落地（§17.47），但都不进默认路径：同一份 trace 上 W-TinyLFU 只在"热点稳定"时略胜 SLRU（57.16% vs 56.72%），在周期性扫描与热点漂移上略负，够不上"替换默认"的验收线；ARC 在三种有结构的 trace 上都不进前二（影子列表要"再出现一次"才学得到东西）。默认仍是 `Slru`：四个策略 + 两个可选件覆盖得住真实负载。分布式缓存（Redis/Memcached 协议）是**另一个服务**，不是"有界容器"的延伸——它要一致性、序列化、连接管理、故障转移，属于业务侧选型 |
| KCP 作长肥管道的主力 | ARQ + 激进重传的正确场景是"小包 + 弱网 + 低延迟"，不是"大流量 + 跨洋"。KCP 不分片感知拥塞、不区分丢包与拥塞，大流量下只会把链路压垮；那类流量交给 `Tcp`/TLS 或 QUIC |

最后一类原本包含 `uv_metrics`、`uv_interface_addresses`、`uv_os_*`、`uv_spawn`、`uv_random`：它们都属于"不改变协程层形状、可以按需增量加"，现已分别在 3.10 / 3.12 / 3.13 / 3.14 / 3.15 落地（§17.16.4、§17.18、§17.19、§17.20、§17.21）。libuv 的公开能力里，uvpp **不再有意留白**的部分只剩上表列出的那些。


**v5.25.0 端口映射结构化诊断事件与 probe 示例**：`PortMapper` 新增可选 `on_mapping_event` 回调与 `MappingEvent`/`MappingEventKind`/`MappingEventName()`，覆盖网关发现/探测失败、映射尝试/添加/失败/冲突、续期/续期失败、丢失、删除/删除失败、回退与熔断打开；事件携带协议、传输类型、网关、内外部端口、租期、租约快照、错误码、`uptime_ms`、`duration_ms` 与随 `InvalidateOnNetworkChange()` 递增的 `network_generation`。p2p 层不依赖日志模块，调用方可把稳定事件名桥接到 `observability/log` 或指标。新增 `examples/p2p/port_mapping_probe.cc` 作为独立诊断命令。真实路由器/移动端矩阵在无设备的云主机标记 BLOCKED，回环假网关测试作为替代证据。

**v5.26.0 PCP `THIRD_PARTY`、主 socket PCP IPv6 与映射失败计数归一**：`nat::Pcp` 新增 `PcpThirdPartyRequest/PcpThirdPartyReply` 与 80 字节线格式 `PcpEncodeThirdParty`/`PcpDecodeThirdParty`（沿用 PEER 的 24 字节公共头，末段地址换成第三方内部地址）；`PcpPeerPolicy` 增加 `allow_third_party`（默认关）与 `third_party_allowlist`，`Pcp::ThirdParty()` 未开启或地址+端口未精确命中即 `UV_EACCES`，不开这个口子本机就不会被当成他人的打洞跳板。主 socket 的 `PcpMapPort` 不再对 IPv6 网关返回 `UV_ENOTSUP`：新增 `LocalAddressToward()`，IPv4 走原 `LocalIpv4Toward()`，IPv6 用一次性 connected UDP socket 让内核给出源地址（`Endpoint` 没有 `ParseIpv6`，这条路不猜地址），PCP 的 client 地址按实际族编码与校验。映射结果与 NAT 重测计数归一：`PortMapperOptions::on_connect_result(bool, now_ns)` 在添加/续期成功后报 `true`、`Map()` 全协议失败与 `EmitLost()` 报 `false`；`NatProfileCache::connect_result_sink()` 直接把它绑到 `RecordConnectResult`，于是「端口映射失败」和「P2P 连接失败」共用同一连续失败窗口，`NeedsReprobe()` 不再有两份账。`port_mapper.h` 只声明 `std::function` 而不 include `nat_discovery.h`，因为后者已经包含前者。

**v5.35.0 IPv6 SSDP 发现与 IGDv2 IPv6 防火墙针孔**：SSDP 探测多了一条 IPv6 腿——`SsdpBuildMSearch` 的第三个参数带 `HOST` 头（空串 = 原来的 IPv4 组播地址，保证旧线格式逐字节不变），IPv6 腿用 `[ff02::c]:1900` 与 `WANIPv6FirewallControl` 的 `ST`；`ProbeUpnpIpv6()` 与 IPv4 腿同形状（临时 UDP socket、组播加入尽力而为、同一 `kProbeBudgetMs` 预算），但应答校验更严：`LOCATION` 必须与应答方同主机（IPv6 文本有多种写法，`SameHostText()` 先各自 `Endpoint::ParseIpv6(...,0,&e)` 再比较，两端端口都是 0，所以 `operator==` 只比地址），且必须解析成 `AF_INET6`——否则一台双栈路由器会用 IPv4 `LOCATION` 把针孔请求引到错误的命名空间。设备描述里同时存在 WAN 连接服务与 IPv6 防火墙服务是常态，两者分别记录（`control_url` 给 IPv4 MAP，`ipv6_firewall_control_url` 给 pinhole），`PortMapper::FindDevice()` 只为 IPv4 MAP 选设备，遇到"只有防火墙服务"的设备直接跳过，避免 401 `InvalidAction`。

针孔的语义与 IPv4 端口映射不同：它按来源地址+端口放行入站，`remote_host` 空只表示"任意来源"，多数固件用 708 拒绝。因此 `UpnpPinholeRequest` 保留 `0 = 通配` 的表达而把"要不要通配"交给网关的错误码回答；`AddPinhole` 只对"没有 `internal_client`"这一种明显调用方 bug 提前返回 `UV_EINVAL`。错误码按处置方式分流：701 针孔表满（换设备/等回收，`UV_ENOSPC`）、702 防火墙关着（提示用户，`UV_EACCES`）、703 策略不许（`UV_EPERM`）、704 针孔已不存在（`UV_ENOENT`）、705–708 参数/通配不被支持（`UV_EINVAL`）。

一个必须写进设计约束的坑：`GatewayDiscoveryOptions` 是 `DiscoverGateways()` 协程的按值参数。GCC 11.4 在"参数类型非平凡可拷贝 + 实参是 prvalue"时会在协程收尾释放错位指针（`free(): invalid pointer`），本版新增两个 `Endpoint` 字段使帧变大后稳定触发。修法不是绕开编译器，而是把结构体收成平凡可拷贝：唯一的 `std::string` 换成定长 `char ssdp_ipv6_interface[32]`（接口名本来就是 `IFNAMSIZ`=16）。由此得到一条库内约定：**会被协程按值接收、且可能被临时对象调用的 options 结构保持平凡可拷贝**，非平凡内容放堆上或定长缓冲。

**v5.39.0 `PortMapper` 的 IPv6 防火墙针孔路径**：`PortMappingRequest::ipv6_pinhole` 把一份请求分成两态——`false` 是原来的 IPv4/IPv6 端口映射（PCP/NAT-PMP/UPnP `AddPortMapping`），`true` 是 IGDv2 防火墙针孔（`WANIPv6FirewallControl` 的 `AddPinhole/UpdatePinhole/DeletePinhole`）。针孔不是"外部端口转给内网某台机器"，而是**放行到本机某端口的入站**：没有外部端口可协商（`suggested_external_port` 忽略，`external_port == internal_port`），网关也不返回外部地址（`MappingLease::external_endpoint` 为空，对端拨的是本机自己的全球 IPv6 + `internal_port`）。`PortMapper` 对针孔只走 UPnP 一条路（PCP 的 IPv6 pinhole 在主 socket），设备由 `FindPinholeDevice()` 挑"`supports_ipv6_pinhole` + `ipv6_firewall_control_url` 非空"的那台，客户端用 `ipv6_firewall_service_type`/`ipv6_firewall_control_url` 这对命名空间（与 IPv4 MAP 的 `service_type`/`control_url` 不是一回事）。租约用 `pinhole` + `pinhole_unique_id` 记住网关分配的 `UniqueID`：`Renew()` 走 `UpdatePinhole`，`Release()` 走 `DeletePinhole`。一条刻意的不对称：**704 `NoSuchEntry` 的续期失败不熔断**——针孔被网关清掉不代表映射器坏了，而 UPnP 是针孔唯一的协议，熔断会让回退的 `Map()` 连 `AddPinhole` 都走不到；其余错误照常熔断。`GetFirewallStatus` 只作诊断（`FirewallEnabled=0 → UV_EACCES`、`InboundPinholeAllowed=0 → UV_EPERM`），固件没实现它不拦路，交给 `AddPinhole` 自己的 702/703 走 `MapUpnpError`。

**v5.42.0 PCP `FILTER` 选项与受控 `MapFiltered`**：FILTER（RFC 6887 §13.3）是 MAP 请求的
一个选项：24 字节 TLV，`code=3 | reserved | length=20`，随后 `reserved | prefix_len | port(2)`
和 16 字节远端地址。语义是"网关只放行来自该远端前缀/端口的入站包"——对电池供电的 P2P 节点
是省电件，不必为了丢扫描包把机器唤醒。同一个 MAP 可带多条，按序取并集；`prefix_len == 0`
的一条表示"清空已有过滤器"，所以换过滤是 `{prefix 0, 新 filter}` 两条。

两个容易写错的口径直接写死在代码里：一是 `prefix_length` 按**线上语义**填——IPv4 因为叠了
`::ffff:0:0/96` 的 96 位，合法值是 96..128（单主机 128、/24 子网 120），填 24 会被
`PcpFilterValid()` 拒掉而不是悄悄改写；二是带 FILTER 的 `lifetime == 0` 删除请求按 RFC 会被
网关回 MALFORMED_OPTION，本地编码器直接返回空串、`MapFiltered` 返回 `UV_EINVAL`。

入口和 THIRD_PARTY 一样默认拒绝：`PcpPeerPolicy::allow_filter` 不开时 `Pcp::MapFiltered()`
直接 `UV_EACCES`，一个包都不发。`PcpMap()` 的 `filters` 参数按值收——它是协程参数，引用会在
调用方临时 `std::vector` 析构后悬空（和 §17.27 记的 GCC 11 协程参数拷贝规则同一类坑）。
本版只到 `nat` 层：`PortMapper` / `p2p::Socket` 的 PCP 路径还没有接 FILTER，真机/网关上的
FILTER 支持情况仍 BLOCKED。

**v5.45.0 `PortMapper` 接通 PCP `FILTER`**：把 5.42.0 的线格式接到统一映射器上。上层给
`PortMappingRequest::pcp_filters`（`PortMappingFilter { remote_host, prefix_length,
remote_port }` 的列表，文本形态，前缀长度沿用线上语义：IPv4 写 96+位数，写 24 直接
`UV_EINVAL` 不静默改写），另设 `PortMapperOptions::allow_pcp_filter`（默认 `false`）。
`Map()` 在 `Discover()` 之前处理过滤：没开闸门 `UV_EACCES`、针孔 + filters `UV_EINVAL`、
转换失败 `UV_EINVAL`、PCP 被配置关掉 `UV_ENOTSUP`——四种都 0 次发现、0 次 map 回调、0 个包。
`ProtocolOrder()` 在 filters 非空时只给 `{kPcp}`："映射建好但过滤没生效"意味着任意公网
地址都能打进来，比没有映射更糟，所以绝不回退 NAT-PMP/UPnP。`MapWithProtocol()` 把过滤转成
`PcpFilter` 放进 `MappingRequest::filters`；`PcpEncodeMap()` 改用 `request.filters`（非空时
要求 `lifetime_seconds != 0`，删除 MAP 按 RFC 不能带 FILTER，返回空串）；`Pcp::Map()` 见到
非空 `request.filters` 走 `MapFiltered` 的同一道 `allow_filter` 闸门。`Renew()` 用
`active_request_` 自动沿用同组过滤，`ReleaseCurrent()` 的删除 wire 默认空 filters。
`p2p::Socket::Impl::PcpMapPort()` 同步增按值的 `filters` 参数，只在 `lifetime != 0` 时填入。
真实网关对 FILTER 的支持仍 BLOCKED。

**v5.47.0 PCP FILTER 整组换过滤**：5.45.0 把 FILTER 接进 `PortMapper` 后，换过滤仍要调用方
自己发 MAP，还得记得先放一条 `prefix_length == 0` 的清空项——RFC 6887 §13.3 的 FILTER 是
并集叠加，只发新过滤只会越加越多。`BuildPcpFilterReplacement(filters)` 直接构造
`{清空项, filters...}`（`filters` 为空 = 只清空）；`PortMapper::ReplacePcpFilters(filters,
token)` 只在**活动 PCP 租约**上工作：没有活动租约 `UV_ENOENT`、活动协议不是 PCP（NAT-PMP/
UPnP/针孔）`UV_ENOTSUP`、`allow_pcp_filter` 没开 `UV_EACCES`、过滤器非法 `UV_EINVAL`——都发生
在任何发现/发包之前。通过后把 `active_request_` 复制一份，`preferred = kPcp`、
`pcp_filters = 清空 + 新过滤`、`suggested_external_port = 当前外部端口`、租期沿用当前请求值，
再走 `Map()`（同内部端口 + 同外部端口的 MAP 是网关侧“更新”，事件/熔断/自动续期都复用；
带过滤时协议顺序只剩 PCP）。成功后 `active_request_` 换成新请求，所以 `Renew()` 发出去的
MAP 自动带同一组新过滤。`p2p::Socket::ReplacePcpFilters` 是薄透传，未 `MapPortAuto` 过 →
`UV_ENOENT`。本版只做整组替换，不做“只加一条 / 只删一条”的差量 API；真实网关的替换语义仍
BLOCKED。

## v5.53.0：IPv6 针孔租约 → 直连候选

IGDv2 `WANIPv6FirewallControl::AddPinhole` 的语义与 IPv4 端口映射不同：它不建立"外部端点 →
内部端点"的转发，只是在网关防火墙上为本机某个 IPv6 地址 + 端口开一个洞。网关回包里只有
`UniqueID`，没有外部地址，也没有外部端口——放行的就是本机自己的地址。所以 `PortMapper` 里
针孔租约的 `external_endpoint` 一直为空，`BuildMappingCandidate()`（要求外部端点有效且端口非 0）
对它必然 `UV_EINVAL`：5.39.0 之后针孔"能建、能续、能删"，但 P2P 侧一个候选都注不进去。

本版把候选这一环补齐，并把"哪个地址才算可用"的口径写进 API：

- `BuildPinholeCandidate(lease, local_ipv6, id, priority)`：候选端点 =
  `{local_ipv6, lease.mapping.internal_port}`，`kDirectPublic`。`local_ipv6` 必须是本机自己的
  IPv6，且分类为 `kGlobalUnicast` 或 `kUniqueLocal`；回环、`fe80::/10` 链路本地、组播、
  IPv4-mapped、文档前缀 `2001:db8::/32`（`ClassifyIpv6Address` 判 `kOther`）、Teredo、6to4、
  NAT64、IPv4、空端点都返回 `UV_EADDRNOTAVAIL`。理由：这些地址发到对端后永远敲不通，只会烧掉
  打洞探测预算；ULA 保留是因为同内网/同运营商场景确实可直连，优先级交给调用方压。
- `UpsertPinholeCandidate()` 与 `UpsertMappingCandidate()` 共用 `UpsertBuiltCandidate()`：同 id 覆盖、
  同 `(family, port)` 只留更优优先级，保证"针孔候选"与"IPv4 映射候选"进同一个候选表时行为一致。
- `Socket::MapPortAuto()` 的针孔路径：本地 IPv6 地址必填（`request.internal_client` 或
  `options.upnp_ipv6_internal_client`），缺失或给成 IPv4 在网关发现之前就 `UV_EINVAL`；
  针孔请求不再走 `LocalIpv4Toward()` 去填 `upnp_internal_client`（那是 IPv4 MAP/UPnP 用的字段，
  对针孔毫无意义且要多建一次 socket）；`Map()` 成功与续期回调都按 `lease.pinhole` 分流，
  所以针孔租约现在也会出现在 `Socket::port_mapping_candidate()` 里。

仍 BLOCKED：真实 IGDv2 网关（FRITZ!Box / OpenWrt `miniupnpd`）上针孔放行后"外部真的能直连"
未实测；本机 IPv6 仍需调用方给（`/proc/net/ipv6_route` 自动挑选属后续）；也未把
`NatProfileCache` 的 IPv6 结论接到"要不要发针孔"的决策上。

## v5.56.0：本机 IPv6 自动挑选与一键针孔

v5.53.0 把针孔候选补齐了，但"该拿哪个 IPv6 去开针孔"仍然留给调用方。这件事客户端不该自己
解决：枚举网卡得到的是 `fe80::`（要 scope id，发到对端不可用）和"哪张网卡是默认出口"这种只有
路由表知道的信息。所以本版把这一环收进 `p2p::Socket`：

- `LocalIpv6()` 按两条路取值。显式绑定具体 IPv6（`bind=[fd00::1]:0`）时原样返回——调用方自己
  指定了地址就尊重它，连回环也照原样返回；没绑定时建一个临时 UDP socket、`connect()` 一个 IPv6
  探测目标（默认 `2001:4860:4860::8888:53`，`PortMapperOptions::ipv6_probe_target` 可换），
  读 `getsockname()` 得到内核对"去这个目标会走哪张网卡、用哪个地址"的选择。**一个包都不发**：
  UDP `connect()` 只做路由决策，不产生流量。
- 自动路径只接受 `kGlobalUnicast` 与 `kUniqueLocal`。链路本地要有 scope id 才能用、回环对端
  不可达、`2001:db8::/32` 是文档前缀，这三类发出去只会浪费打洞探测预算，所以直接
  `UV_EADDRNOTAVAIL`；没有 IPv6 出口就如实返回 `UV_ENETUNREACH` / `UV_EADDRNOTAVAIL`。
- `MapPinholeAuto()` 把"拼请求"也收掉：`ipv6_pinhole = true`、`internal_port = port()`、
  `internal_client` 由 `LocalIpv6()` 填（`options.upnp_ipv6_internal_client` 已填则不覆盖），
  之后仍走 `MapPortAuto()`——v5.53.0 的候选分流、v5.39.0 的 `Renew → UpdatePinhole` /
  `Release → DeletePinhole` 全部原样继承，没有第二套针孔状态机。
- `internal_client` 字段只吃裸地址（`ParseIpv6`），所以 `ToString()` 的 `[v6]:port` 要剥掉方括号
  ——`AddressOnly()` 干这一件事，和 `MapPortAuto` 里给 IPv4 内网地址"截端口"的写法对齐。

本机（云主机）只有 `fe80::/64`，`ip -6 route get 2001:4860:4860::8888` 直接
`Network is unreachable`，所以"自动挑到 global/ULA"这一支在这里只能验到"返回说得清的负错误码"；
真实双栈主机的成功样本与 IGDv2 网关联调仍 BLOCKED。

## PCDN 服务端七件套：规划入口

库这边已经把数据面和单节点能力交付完了（`pcdn::Server`、`pcdn::Scheduler`、`resource::ResourceCatalog`
与 `PgCatalog`/`RedisIndex`、`heat::Counter`、`deploy::TaskManager`、`signaling` 的会话与协议、
`stun::Responder`、`store::redis`/`store::postgres`、`rpc::`）。缺的一直是**集群侧的那一层**：
注册发现、配置中心、索引服务化、热度汇聚、任务规划下发、信令集群化、STUN 服务化。

这一层的归属、形态与排期写在 [`docs/PLAN-PCDN-SERVICES.md`](PLAN-PCDN-SERVICES.md)：七个服务不是七个
仓库、也不是七个进程模板，而是一个 `uvppd` 二进制的六种角色 + 五个库内模块（`registry::`、`config::`、
`pcdn::resource::IndexService`、`pcdn::heat::Aggregator`、`pcdn::resource::Planner`/`deploy::Dispatcher`、
`signaling::ClusterRouter`、`p2p::stun::Server`）。两条硬约束写在那里：**PG 权威、Redis 投影，
写路径先 PG 后 Redis，读路径永远校验租约**；**业务拓扑不进库，调度权重与准入策略留在 `apps/uvppd`**。

### S1 落地：`registry::`（v5.63.0）

注册发现是七件套里唯一"每个服务都要用、但谁都不该自己写一遍"的模块，所以它先落地。

- **语义层与介质层分离**。`Core` 只依赖 `RegistryStore` 端口（`Put/Get/Erase/AddMember/
  RemoveMember/Members/Publish`），内存 `MemoryStore`（带模拟 TTL）与 `RedisStore` 共用同一套
  语义。这样"注册即租约、epoch 单调、读时过期、锁外分发"这四条只在 `Core` 里写一次，不会出现
  "内存版对、Redis 版漏清理"的经典漂移。
- **epoch 是唯一的一致性抓手**。`Register()` 每次加一（包括重复注册、包括旧记录已过期），
  旧 epoch 的任何写返回 `UV_EPERM`。它替代了"时间戳比较"与"上次写入者"两种更脆的做法：
  kill -9 后旧进程复活，心跳必然 `UV_EPERM`，不会被误认为活着。
- **`LeaseManager` 不做自动重注册**。`UV_EPERM` 只计数并继续用当前 epoch 试——真被顶替了，
  那是"同 node_id 起了第二个进程"，属于部署事故，应该持续报错被人看见。若替它把对方踢掉，
  就得到两个进程互相踢的活锁，这比注册中心里留一条错误记录危险得多。
- **编码不用 JSON**。记录是行式 `k=v`，`ValidateNodeInfo` 在入口禁掉控制字符与 `=`/换行——
  为十来个字段引入 `integrations` 里的 JSON 依赖不划算，而行式的可读性在 `redis-cli HGETALL`
  里反而更好。未知字段整条拒，避免"新版本写入、旧版本静默丢字段"。
- **命令形状是纯函数**。`PlanPut()/PlanErase()` 产出 argv（HSET 全量 + EXPIRE（向上取整 + 1 s
  余量）+ SADD nodes + 每角色 SADD `role:<name>`；注销 DEL + 各 SREM），Redis 层只做
  argv → `Command` → 解析。于是"命令对不对"不需要真 Redis 就能断言，Redis 路径则通过
  `RedisCommandExecutor` 端口用假实现跑通（`-DUVPP_REDIS=ON` 的独立构建树）。
- **`RegistryNodeProvider` 在适配层过滤角色**，并维护本地 id → 注册中心 id 映射：否则两个消费者
  拿到同一个订阅 id，一个 `Unwatch` 会把另一个的订阅删掉。

### S2 落地：`config::`（v5.65.0）

配置中心与注册发现是同一层里的两种"权威-投影"关系，但配置中心多了一条注册中心没有的
要求：**读者必须能确认"我这份配置是哪一版"**。这条要求决定了下面全部取舍。

- **revision 是唯一版本号，内容行只追加**。一次发布 = 一个 revision；`config_doc` 的主键是
  `(ns, key, revision)`，同键多版本并存。于是"回到任意版本"是读操作（`At()`），
  不是写操作；"谁在什么时候改了哪个键"是 `SELECT` 出来的，不是拼日志拼出来的。
- **回滚是再发布，指针不回退**。把 revision 指回旧值是很多配置中心的做法，但它会打破
  "revision 单调"这条读者前提：订阅者拿 `revision > local` 拉增量，指针回退后新内容
  的 revision 反而更小，增量拉取永远拉不到。所以 `Rollback(ns, r)` 读 `r` 的全集、
  作为新 revision 重发，`Stats().rollbacks` 单独计数以便和普通发布区分。
- **删除也是追加**。`config_doc_tombstone` 记一行"这个键在这个 revision 被删了"。
  否则 `DELETE FROM config_doc` 之后，`Rollback` 到删除前会得到一份"少了那个键"的
  历史——而那时候那个键是存在的。追加式删除让"历史可重放"这条承诺不打折。
- **doc 是不透明文本，不是 jsonb 语义**。PG 列类型确实是 `jsonb`（便于运维用 SQL 查），
  但库内不解析它：`ConfigEntry::doc` 是 `std::string`。要强类型就自己 `from_json`，
  库不做反射式魔法。`selector` 干脆存行式文本——一个只用来判等的结构不值得引入解析器。
- **投影落后不能撒谎**。Redis 里 `cfg:doc:{ns}:{key}` 的头部带 revision；命中后还要与
  `cfg:rev:{ns}` 比对，低于当前 revision 就当未命中回源。少了这一步，"写权威成功、
  写投影失败"会留下一条永远新鲜的旧文档——这是投影层最典型的错误。
- **投影失败不改返回值**。`Publish` 已经成功，投影只是加速层；`SET`/`PUBLISH` 失败计入
  指标、下次读回源就行。反过来（投影成功、权威失败）不可能发生：写路径顺序是权威在前。
- **订阅只投 revision + 键名**。事件里塞整份配置看着省一次读，实际会引入乱序覆盖：
  两条事件先后到达，后到的那条带着更旧的 doc 就会把新值盖回去。只给键名，消费者自己
  `Get()`，读到的永远是当前权威值。
- **分发在锁外**。回调里回查 `Get()`/`Fetch()` 是标准用法，持锁分发必然自锁——这一点
  与 registry 的事件分发同源，也是测试里专门钉住的（`subscribe_delivers_revision_and_keys_outside_lock`
  在回调内部发起一次 `Drive(Get)`）。
- **覆盖解析是纯函数**。`ResolveOverrides(base, overrides, who)` 不碰 IO，特异性
  `node_ids 4 > zones 2 > roles 1 > 空 0`，同级后写者优先（依赖 `ListOverrides` 返回
  写入顺序），多维度非空时 AND。这让"灰度规则对不对"能在无 PG/Redis 的环境里断言，
  也让 `Snapshot()` 只是"拉基线 + 拉覆盖 + 调纯函数"三行。

### S3 落地：`pcdn::resource::IndexService`（v5.68.0）

资源索引是"写多读更多 + 租约制"的控制面服务。它和 S2 配置中心是两种不同的权威-投影：
配置中心按 revision 读，索引按**租约**读；配置的投影落后只影响新鲜度，索引的投影落后
却可能把已过期的节点当候选发出去。这一批的取舍全部围绕"**投影可以被不信，但绝不能被
误信**"。

- **投影命中也要逐块验租约**。`b:{group}` 只是候选集合，节点是否还在租必须看
  `lease:{node}` 的 ZSET 分数 `> now`。任何一块拿不到在租候选，整单**回源权威**
  （不做"这块用投影、那块用权威"的拼接）——拼接会把"投影部分失效"变成最难复现的那种
  半对结果；整单回源多一次 PG 读，换的是每一条返回值都可解释。
- **租约到期是读时行为，不是写时行为**。没有任何后台进程保证"到点就从投影里消失"：
  lookup 永远按 `lease_expire > now` 过滤，清扫（`SweepExpiredLeases`）只清投影成员，
  权威侧的过期行由 `DeleteExpired` 负责删。这样"清扫进程挂了"只会让 Redis 多占内存，
  不会让过期节点被调度。
- **一次 announce 一个事务**。`file_stat` 与全部副本行在同一事务里写；投影在提交后写，
  失败只标 `projected=false` 并计 `cache_failures`，announce 本身仍然成功。
  反过来（投影写成功、权威写失败）不可能发生：写路径顺序永远是权威在前。
- **负缓存只表达"权威也说没有在租副本"**。`miss:{file}` 只在权威查询结果里
  没有任何在租副本时写，TTL 1 s；它不缓存"这个文件不存在"之外的东西，也不参与权限。
- **group 是块的纯函数，不加 hash tag**。`group = XXH64("<file_hex>.<block_id>")` 的前
  16 位 hex，与 `block::GroupOf(bid)` 同算法、同 bid 文本——这样内存别名、Redis 键、
  磁盘布局三处不会各算各的。规划文本里写的 `{file_id}` hash tag 没有落地：`b:{group}`
  被不同文件共用，加 `{file}` 会把同一个副本集按文件撕开；批量读写本来就逐 key pipeline，
  不需要同 slot。
- **候选打分为纯函数、全整数**。RTT/负载/地域/热度/优先级各归一化到 0..1000 桶再加权求和
  （未知 RTT 得 0 分、500 ms 及以上得 0 分），排序终结于 `node_id` 升序：同分节点的顺序
  两次查询必须一致，否则调用方的缓存与重试语义都被破坏。
- **票据只签"可调度块"**。`Lookup` 有签名器且有 ≥1 个可调度块时调 `IssueTicket`，票据的
  `block_ids` 只含可调度块；没签名器就不签（`ticket` 为空），调用方据此决定回 404 还是
  触发部署。
- **PG 复用目录的 `block_replica`**。索引与目录共用一张表、同一主键，索引只加列
  （`lease_expire / block_sha256 / hash_algo / block_length`）；`ON CONFLICT` 子句里
  刻意不出现 `endpoint_ref` 与 `state` 的更新——announce 不应该覆盖目录侧写的接入点。
  `lease_expire IS NULL` 的老目录行按 `COALESCE(...,0)` 读成"不在租"，不能被当成永不过期。
- **Redis `Command::Arg` 只存视图**。拼出来的键与成员必须先落到局部 `std::string` 再构造
  命令，否则临时析构后命令里是悬垂视图——这是本批唯一一个真 bug，被假执行器的
  `Project` 键名断言直接抓出来。

### S6b 落地：浏览器端 WSS 接入（v5.69.0）

原生客户端信令建连仍是 QUIC / TLS-TCP 竞争（`TransportDialer` 与 `SignalingEndpoint`
一字未改）；WSS 是浏览器端的接入方式，所以实现放在**服务端**：`signaling::WssGateway`
自带一个 `http::Server`（与信令 `Server` 同一个 `Loop`，不新增线程），在 `/ws` 上 `OnWebSocket`。
Upgrade 成功（子协议 `uvpp-signal` 已在 101 之前校验、Origin 按白名单校验）后，用既有的
`transport::WsStreamAdapter` 把 `ws::Connection` 包成 `Stream`，交给新加的
`signaling::Server::ServeStream()`。这样一条信令帧 = 一条 binary WebSocket 消息，
`EncodeFrame`/`FrameReader`/`Envelope`/`allocate_client_id`/`hello`/ACK/去重/离线队列全部复用，
只换了字节传输。

落地时确定的三个取舍：

1. **子协议协商由 `ws` 层做，不在 handler 里补**。`http::Server` 在调用 `UpgradeHandler` 之前
   就已经写了 101，handler 再检查就只能关连接，不满足「协商失败按握手失败处理」。于是
   `ws::Options` 增 `subprotocols`（服务端按客户端提议顺序选第一个精确命中的并原样回执，无命中
   回 400 `UV_EPROTO`）与 `on_reject`（4xx 之前回调，gateway 拿它按原因计数）；
   `ws::HandshakeOptions` 增 `require_subprotocol`（默认 false 以保持既有 `ws_client`「服务端没实现
   子协议协商仍可 dial」的语义，浏览器形状的调用方传 true），101 回了别的协议值恒为 `UV_EPROTO`。
2. **`ServeStream()` 不做 TLS**。WSS 的 TLS 已由 `http::Server` 终结，`ServeStream` 走
   `Handle(stream, wrap_tls=false)`，不套 `ServerOptions::tls`；外部流记进 `ServerImpl::attached`
   弱引用表，`Shutdown()` 等完 `StreamServer` 后把还开着的强关，`Close()` 一并清掉。
3. **分层表如实登记**。`signaling_wss.cc` 直接使用 `http::Server` / `ws::Connection`，
   所以 `scripts/ci/check_layers.py` 的 `DEPENDENCIES['signaling']` 增加 `web`、`MODULES['signaling']`
   增加 `signaling_wss`；CMake 在 `UVPP_HTTP AND UVPP_TRANSPORT_ADAPTERS` 时编译
   `UVPP_SIGNALING_WSS_SOURCES`，否则 `signaling_wss.h` 整体 `#if` 不声明。

测试在 `tests/unit/signaling/test_signaling_wss.cc`（5 项）：用 `Tcp` + `ws::Dial` + 手动帧模拟
浏览器（`require_subprotocol=true`），走完 allocate → hello → 业务回显 → 重复 request_id 得
`kDuplicate` → close，并核对 gateway counters；另有子协议不符、Origin 白名单、TLS(WSS) 全流程与
`Create` 参数校验。


### S4 落地：热度汇聚（v5.71.0）

`pcdn::heat::Aggregator` 是**语义层**：只依赖 `HeatStaging`（暂存 / 窗口 / 元数据 / TopN / 桶字节 /
分片锁，16 个方法）与 `HeatRollupStore`（PG 三方法）两个端口，`Report` / `Roll` / `Top` 的校验、
分片、衰减、投影、落库决策只写一份；`MemoryHeatStaging`+`MemoryHeatRollup`、
`RedisHeatStaging`、`PgHeatRollup` 各自只负责介质。和 S3 的 `IndexService` 同一套组织方式。

落地时定下来的六个取舍：

1. **分数用整数定点（1 hit = 1000 分），衰减用右移**。窗口分数、TopN、落库 `score` 全程
   `uint64`：`DecayScore(s, ticks) = ticks >= 63 ? 0 : s >> ticks`。浮点会让内存实现与 Redis
   （ZSET score 走文本解析）出现末位差，测试就只能断言近似；整数让「逐拍衰减」能被精确断言。
2. **三个窗口是一份热度的「质量守恒阶梯半衰」，不是三个独立衰减器**。新到增量排空后直接
   进 `z60`（不立刻打折）；每 60 s `z60` 减半，减半流出的那一半加进 `z300`；每 300 s `z300`
   减半，流出的那一半加进 `z3600`；每 3600 s `z3600` 减半。这样任一时刻一份热度只在一个
   窗口里承担衰减，不会在三个窗口里被各算一遍再加总（那会让 TopN 变成 3 倍加权）。代价是
   它只逼近 `Σ w_i * 2^(-age/half_life)` 到 tick 粒度：60 s 内的冷 key 在 `z300` 上要等
   60 s 半衰后才开始流入，1 h 冷 key 在 `z3600` 上恰好 1/2（验收口径）。跳拍（`Roll` 隔了
   多拍才调）时 `ticks = elapsed / period` 一次补齐（一次右移 `ticks` 位），不逐拍循环。
3. **暂存键按分片带前缀**（`<p>:in:{s}:{key}` + 索引 `<p>:ink:{s}`）。`lock:heat:{s}` 是分片锁，
   `Roll` 逐分片拿锁、算分片内所有 key；暂存若不带分片号，锁的作用域和数据的归属就对不上
   （两个写者各持不同分片锁却去写同一个 `heat:in:{key}`）。`Roll` 内部顺序固定为
   z3600 tick → z300 tick → z60 tick → 排空暂存 → 投影 → 落库，**先衰减后进新量**，
   否则刚上报的热度会被当拍打折。
4. **去重键失败要回滚**。`Report` 先 `MarkReport(SADD)`；若随后 `Stage` 任一分片失败，
   必须 `UnmarkReport(SREM)` 再返回错误，否则节点重试同一个 `seq` 会被当成 duplicate 丢弃，
   这次增量就永久丢了。`stage_failures` 就是这条路径的计数。
5. **TopN 投影与落库都取 `z300` 快照**。`Top()` 只读 `top:{s}`，不实时扫描 `z300`（避免把
   读压力压到 Redis 大 key 上）；投影每 `top_project_interval_ms`（默认 60 s）重算一次，
   容量 `top_n_per_shard`（默认 2000）。落库与投影同源（同一个 `z300`），所以「TopN 与 PG
   5 min 聚合值抽样误差」在语义上是 0——差的是节拍（投影每 60 s，落库每 300 s）。
6. **`WriteBucket` 一个桶一个事务**，冲突子句只更新 `score / bytes / updated_at`，不改主键。
   空 rows 直接返回不发 SQL（无数据的上报分片不会去开事务）。`heat_delta` 表建了但热路径
   不写——审计表写放大太高，留到确实需要对账/回放时再定策略。

测试分三处：`test_heat_aggregate.cc`（6 项，OFF 树，内存介质；含一个 `FailingStaging` 壳验证
暂存失败回滚去重键后可重试）、`test_heat_redis_staging.cc`（3 项，Redis 树，假
`HeatRedisExecutor` 覆盖 13 个命令，并跑通 `Aggregator` 端到端逐拍数字与内存实现同值）、
`test_heat_pg_rollup.cc`（4 项，PG 树，假 PG 服务端验证单事务 / `ON CONFLICT` / 回滚 /
空 rows 不发 SQL / TopAt 与 History 行解码）。

### S5 落地：部署任务规划与下发（v5.75.0）

**为什么 `Planner` 是一个纯函数而不是类**：规划的全部输入（热度候选、现有副本、节点画像、
轮次、时刻、R、并发上限、跨 zone 比例、deadline 预算）都是显式入参，输出只有
`DeployTask` 列表和计数。没有时钟、没有 IO、没有内部状态，就能把「同轮同 id、乱序同结果」
写成逐字段断言，也不会把 PG/Redis 的失败面混进规划逻辑；采样时刻与数据来源交给调用方
（`uvppd` 的定时环，S8）组装。

**节点选择的取舍**：规格要求「同 zone 优先源、跨 zone ≤ 30%、单节点并发 ≤ 4」。落地时
补了两条规则把「规划」从「只要合法」拉到「好使」：(1) 目标节点先比「当前并发占用
（`inflight_tasks` + 本轮已派）少」再比 `load/priority/rtt/node_id`——否则按静态序会把
同一批任务全塞给排序第一的节点直到打满 4 个，而其它节点空着；(2) `source_nodes` 只从
**已有副本**里挑，且跨 zone 配额按同 zone 源实有数折算（`C ≤ floor(S*pct/(100-pct))`），
同 zone 源为 0 时一个跨 zone 源都不带——这比「跨 zone ≤ 30%」的独立比例更严格，保证了
同 zone 优先的单调性。

**`task_id` 为什么就是 XXH64 文本**：`PlanTaskId(group, target_node, round)` 取
`XXH64("<group>:<target_node>:<round>")` 的 16 位小写 hex。作用有二：幂等（同一轮重复规划
必然撞上同一个 id，`Dispatcher::Dispatch` 靠 `TaskStore::Insert` 的
`ON CONFLICT (task_id) DO NOTHING` 返回「已存在」而不是重发）；可读（日志/Redis 键/`task`
表主键里直接能看出是哪个块派给哪个节点）。不把 `round` 放进键前缀而是拼进 preimage，是为了
id 仍是定长 16 hex，直接当 Redis 键后缀不超预算。

**下发为什么是端口而不是直连**：规格里 push 走「信令会话（`ClusterRouter` 定向投递）」，
而 S6 尚未建。把 push 收成 `TaskPushChannel` 端口后，Dispatcher 完全不依赖信令模块：
`Push` 返回 `false`（节点不在线/无法直达）与返回错误（通道故障）同等处理——退回
`PushPull` 落 pull 队列；`DispatcherDeps::push` 可空，没有 push 通道就全部走 pull。
这样 S6 落地时只需提供一个实现该端口的类（把 `Envelope` 投到 `sig:route:{node_id}` 对应
会话），Dispatcher 零改动。

**租约与重派的状态含义**：`Dispatch` 时由服务端先 `TryLease`（`SET 1 NX PX 60s`）；节点
`Ack` 用 `RenewLease`（`SET 1 XX PX 60s`，键在才能续），所以租约是否过期由 Redis（或内存
实现里的调用方时刻）判定。`Ack` 续租失败不报错而是记一次 `lease_misses` 并返回 `false`——
节点可以据此知道「这次接单不算数，重新拉」；连续 `max_lease_misses`(3) 次触发回收：
`attempts+1`、释放旧租约、重新路由（push 或 pull）并换新租约、`lease_misses` 清零；
`attempts > max_attempts`(3) 时置 `state = failed`、`detail = "dead_letter"`、写
`task_dead_letter` 并记 `dead_letter` 事件。`Sweep` 里 deadline 过期只作用于
`pending/dispatched`（还没被接单），`running` 交给租约失效；`Pull` 取到单后校验目标节点与
`state == dispatched` 并换租约进 `running`，同一 task_id 在队列里被重复推送或多次到达时
只有第一次能拿到租约。

**PG 的 `spec` 为什么不解析 JSON**：本库没有 JSON 解析器（与 `config` 的 selector 存行式
文本同一取舍），所以 `spec` 列虽然是 `jsonb`，只写/读固定形状
`{"source_nodes":["a","b"]}`；`EncodeTaskSpec / DecodeTaskSpec` 是成对最小实现（只处理
`"` 与 `\` 转义，其它形状一律拒绝返回 `UV_EPROTO`），其余字段各占一列以便 SQL 直接过滤
（`state IN (1,2)`、`ORDER BY priority DESC, created_at ASC`）。每条语句一个事务（失败
`ROLLBACK` 后返回错误），`task_event` 主键 `(task_id, ts, kind)` 冲突 `DO NOTHING` 避免同一
毫秒同一类事件重复插报错；`task_dead_letter` 走 upsert（重试不冲突）。

**Redis 队列的 TTL 与限长**：`PushPull` 用 pipeline 做 `LPUSH` + `PEXPIRE pull_ttl_ms`
+ `LTRIM 0 255`——TTL 每次入队刷新（滑动 10 min），`LTRIM` 把列表截到 256 条，防止节点
长期离线时单节点队列无限增长；`RPOP` 与 `LPUSH` 配成 FIFO。租约侧全部用 `SET ... PX`
而不是 `SETEX`，因为要带 `NX`/`XX` 条件。`RedisTaskQueue` 的 `now_ms` 入参不参与命令
拼装（过期完全交给 Redis 服务端时钟），避免多实例时钟漂移。

测试分四处：`test_planner.cc`（7 项，OFF 树，纯函数；含 1 万块 × 200 节点 < 200 ms 实测）、
`test_dispatcher.cc`（7 项，OFF 树，内存介质；覆盖 push/离线/pull/Ack/Complete/Sweep/重派/
死信）、`test_task_redis_queue.cc`（3 项，Redis 树，假 `TaskRedisExecutor` 覆盖
LPUSH/RPOP/PEXPIRE/LTRIM/SET NX PX/SET XX PX/EXISTS/DEL，并跑通 Dispatcher 端到端）、
`test_task_pg_store.cc`（4 项，PG 树，假 PG 服务端验证单事务 / `ON CONFLICT DO NOTHING` /
12 列解码 / 失败 `ROLLBACK`）。


### S6 落地：信令服务集群化（v5.77.0）

**为什么单独一层 `signaling_cluster`**：`signaling_router.h` 在 v3.35 已经把"谁负责把帧送进
客户端 X 的会话"抽象成 `Router`（`LocalRouter` / `ClusterRouter`），并留好了两个扩展点：
`RoutingStore`（台账）与 `PeerLink`（节点间链路）。S6 不重写路由决策，而是把这两个端口落到
真实集群介质上，并补齐 PLAN §3.6 的另外三件事：共享离线队列、容量准入、优雅排空。

**键与值的取舍**：`sig:route:{client}` 的值按规格只存 `node_id`（不存 session id），
`SessionRecord::session` 在 Lookup 后为空；`Remove(session)` 要按会话删路由，因此额外写
`sig:sess:{session}` = client_hex 作为清理索引（同 TTL，随 Upsert 一起写；无索引时 Remove 成功
返回，不等价于报错）。TTL 60 s 由握手写入、心跳 Touch 续期（既有 `ServerImpl::OnHeartbeat`
已按 `heartbeat * 5/2` 调 `Touch`，缺键时 `ENOENT` 触发补写）；20 s 刷新节奏是部署侧会话活跃
上报的约定值（`kClusterRouteRefresh`）。`sig:offline:{client}` 用 `RPUSH` 尾插 + `LTRIM -N -1`
（丢最旧）+ `PEXPIRE` 滑动 15 min；重放用 `LRANGE 0 N-1`，坏条目跳过而不是让整次重放失败。

**总线与 PeerLink**：`MemoryBusLink` / `RedisBusLink` 把 `ClusterRouter::SendToPeer` 包好的
`forward` 帧按 `Envelope` 原样字节发布到 `sig:bus:{node}`；`ClusterBusInbox` 订阅本节点频道，
严格解码"恰好一帧"后调用 `ClusterRouter::Handle(nullptr, frame)`，与既有入站 `forward` 走同一条
`HandleForward` 路径（target 有效落本地会话、为空派给 `NodeFrameHandler`）。pub/sub 不可靠的
边界不变：关键消息（token 下发、任务）由上层 RPC 兜底 + 客户端重试（留到 S8 整链）。

**共享离线队列与节点内队列并存**：`ServerDependencies::offline` 为空时行为与之前完全一致
（节点内存队列）；配置后，无活会话的可靠帧在 `Deliver/DeliverFrame/DeliverReply` 统一落共享队列，
握手时在 `Greet` 里按 `SeqAfter(seq, after)` 过滤后 `PostRaw` 并清空。两套队列不互相复制：
本节点断线重连仍走节点内队列，跨节点/全局离线才进共享队列；重复投递由会话层 `request_id`
dedupe 拦截。`Server::Clients()` 只暴露已握手客户端，供排空枚举。

**容量准入与一致性**：`SelectAdmissionTarget` 是纯函数——本地 `capacity=0` 视为不限容量；
本地满时按利用率最低（同率按节点名）选未满候选，全部满则返回空串，不新增直接拒绝路径。
`Status::kSessionMoved(4009)` 表示"路由表说在 A、A 说没有这个会话"：路由表是提示不是权威，
调用方据此按 registry 重连/重查。`Hello::node` 已经是客户端带回的原节点提示（既有 `Greet`
按它决定跨节点时 `last_server_seq` 归零），S6 沿用该字段作为 `node_hint`，不新增协议字段。

**优雅排空**：`ClusterDrainer::Drain` 按顺序做三件事：`on_deregister`（registry/负载均衡摘流）
→ 对 `Server::Clients()` 快照逐个 `Server::Migrate(client, target)`（即 `policy{reconnect_to}`
+ `bye{kMigrate}`，客户端能拿到新节点地址而不是 `bye{kShutdown}`）→ 轮询等
`session_count()==0` 或超时（默认 10 s，`UV_ENOENT` 视为客户端已自行离开不计失败）。
`Drain` 不调用 `Server::Shutdown()`：关停流程会让客户端收到 `bye{kShutdown}`，与排空语义冲突。

**Redis 实现的可测性**：沿用 `registry::RedisStore` 的窄端口 `RedisCommandExecutor`——
`RedisRoutingStore` / `RedisOfflineStore` / `RedisBusLink` 只依赖 `Execute(Command)`，测试用
假执行器在 `UVPP_REDIS=ON` 构建里不需要真实 Redis 就能覆盖命令形状、TTL 单位、LTRIM 负索引、
`UV_ENOENT`/`UV_EIO` 翻转。依赖方向新增 `signaling → store`（仅 `UVPP_HAS_REDIS` 下需要
`store/redis`），已在 `scripts/ci/check_layers.py` 声明。未在本批做真实 Redis + 两进程 2000
连接 P99 / kill -9 重连压测（随 S8 `uvppd` 整链验证）。

## v5.78.0：统一控制面协议层 P1（`uvpp::proto` + protobuf-lite 生成）

**定位**：PCDN 后端各服务与信令控制面共用一套 schema（`proto/uvpp/v1/*.proto`，单一包 `uvpp.v1`），
由 `protoc` 以 `LITE_RUNTIME` 生成 C++ 并编入库；公共层只做两件事：信封校验/编解码（`Envelope` /
`ModulePacket`）与「(module, msg_type) → 消息类型」注册表（`MessageRegistry`）。客户端/SDK 之间的
P2P 数据面**不**走 protobuf（仍用 `util::codec`），见 `docs/PLAN-PROTOBUF.md` §11。

**构建开关**：`UVPP_PROTOBUF` 默认 OFF。OFF 时不调用 `find_package(Protobuf)`、不生成也不编译任何
proto 源、不添加 protobuf include 路径，`UVPP_HAS_PROTOBUF=0`（`<uvpp/uvpp.h>` 据此条件包含
`<uvpp/proto.h>`）。ON 时 `cmake/modules/proto.cmake` 用 `find_package(Protobuf REQUIRED)`，
以 `protobuf::protoc` 自定义命令把 schema 生成到 `${CMAKE_CURRENT_BINARY_DIR}/proto_gen/uvpp/v1/`，
`target_link_libraries(uvpp PUBLIC protobuf::libprotobuf-lite)`，生成头目录以 `SYSTEM PUBLIC`
加入（protobuf 3.12 头在 `-Wpedantic` 下零告警），安装时生成头落到 `include/uvpp/v1/`，
并在 `uvpp-config.cmake` 里写入 `find_dependency(Protobuf)`（仅 ON 时）。

**两级嵌套**：`Envelope{EnvelopeHeader, payload}` 负责路由/可靠性/追踪（10 字段），
`ModulePacket{ModuleHeader, payload}` 负责模块/租户/幂等（7 字段，含 `ext` map）。字段号与枚举值
是冻结契约：`scripts/ci/check_proto_frozen.py` 解析 `.proto` 与 `proto/lock/*.lock` 快照对比，
拦「删字段未 reserve / 改类型 / 改字段号 / 复用退役号 / 删枚举值 / 枚举值复用」，允许纯增量改动
（`--write` 刷新快照）。

**失败语义**：版本或编码不认识 → `UV_ENOTSUP`（不猜）；`MODULE_UNSPECIFIED` / `msg_type == 0` /
空 `msg_name` → `UV_EINVAL`；超长字段、`ext` 超限、整帧 > 4 MiB → `UV_EMSGSIZE`；截断/坏字节/未消费
整包 → `UV_EPROTO`。`Decode` 先比大小再进 `CodedInputStream`（总字节上限 4 MiB、递归上限 8），
未知字段由 protobuf-lite 的内部 unknown-field 缓冲保留，`Decode && Encode` 后原样写回（已用
尾部追加 `78 05` 的用例锁定）。

**proto3 的坑**：未知枚举值在 proto3 里不进字段、进 unknown fields，所以读到未知 `module` 时
`header.module()` 是 `0`（`MODULE_UNSPECIFIED`）并被 `Validate` 拒绝——看起来是 `UV_EINVAL`
而不是「未知枚举」，两种都算 fail closed，用例接受任一。

**层检查**：`check_layers.py` 登记 `proto` 模块（`envelope` / `registry`，依赖仅 `core`），并把
`<uvpp/v1/<name>.pb.h>` 生成头特判为「对应 `proto/uvpp/v1/<name>.proto` 存在且只有 `proto`
模块可以引用」。

### v5.80.0：registry/config 值编码切 protobuf（PLAN-PROTOBUF §5 P2）

**为什么值编码也要换**：S1/S2 的 Redis 值原本是自造文本（registry 是 `k=v` 行拼成十几个 HASH 字段，
config 是 `"<rev> <cur> <schema>\n<doc>"`）。这套文本在三处吃亏：加一个字段就要同时改编码、解码、
`AppendFields()` 与所有断言；`k=v` 里字符串带 `=`/换行就得转义；跨语言端（移动端、运维工具）要各写
一份解析器。换成 `uvpp.v1` 后字段增删只动 `.proto`（冻结检查兜住破坏性改动），解析器由 `protoc` 生成。

**两条编码的迁移口径不同，理由不同**：

- **registry 双写**：节点记录是"活体状态"，老副本读不到新编码就等于该节点从索引里消失（不是读到旧值，
  而是解失败被当坏数据删掉）。所以 `PlanPut()` 在同一个 `HSET` 里既写旧 `k=v` 字段、又写 `v2`
  = 整条 `v1::NodeRecord`——一次 RTT、一次原子写，两个版本都能读。这是**过渡期**手段，不是长期形态：
  `docs/PLAN-PROTOBUF.md` §5 的"单写"目标在 P6 删旧字段时达成。
- **config 单写 + 双读**：投影是可重建的加速层，写失败只是下次多回源一次，不需要为老副本保鲜；
  反过来读侧必须两种都收（老进程写的文本值还在 TTL 内）。分流靠首字节：新值以 `0x00` 开场，
  旧文本必以十进制数字开场，一个字节就够，不必试解析两遍。

**读侧优先级与失败语义**：registry 的 `Get()` 先找 `v2`，找到就按 protobuf 解（不再拼文本），
解码失败**不回落**——一个字段坏掉的记录比没有记录更危险，宁可当作坏数据让核心层按租约处理；
只有 `v2` 缺失（老进程刚写过）才走旧路径。config 的读侧顺序没变：解值 → 比 `cfg:rev` 判新 →
不新鲜就 `DEL` 回源，只是"解值"和"取 stamp"都按首字节分派。

**上限与拒绝**：registry 单条 16 KiB、config 单值 `kMaxDocBytes + 4 KiB`；两者都用
`CodedInputStream` 设总字节上限与 `proto::kMaxNestingDepth` 递归上限，坏字节 `UV_EPROTO`、超限
`UV_EMSGSIZE`、未知枚举 `UV_ENOTSUP`、缺必填 `UV_EINVAL`。未知枚举不猜成 `UNSPECIFIED`：
`NodeStatus` 多一个状态时，老进程应该明确拒绝这条记录而不是把它当 `kUnknown` 混进可用集合。

**层检查的口径变化**：生成头 `<uvpp/v1/*.pb.h>` 原先只许 `proto` 模块引用；P2 起放宽为
"声明了 `proto` 依赖的模块 + `proto`"，仍要求对应 `.proto` 存在。`registry`/`config` 因此显式
声明了 `proto` 依赖（它们只碰值编码，不碰信封）。

### v5.83.0：资源索引值切 protobuf（PLAN-PROTOBUF §5 P3a）

**问题**：`pcdn::resource` 的 Redis 索引值是定长 TLV（`tag u16_be | len u32_be | value`），
`BlockEntry` 要写 15 个字段、副本列表每个 13 个。滚动升级期间新旧副本必须能互读。

**做法：protobuf 副本骑在一个额外 TLV 字段上**

    <旧 TLV 字段…> <tag 0x00FF | len u32_be | v1::BlockEntry 字节>

写侧 `BuildBlockValue`/`BuildFileMetaValue` 先拿旧编码（`EncodeBlockEntry`/`EncodeFileMeta`，
公开契约不变），再追加副本；读侧 `DecodeBlockValue`/`DecodeFileMetaValue` 先 `FindProtoCopy`
扫 `0x00FF`，命中解 protobuf，未命中（`UV_ENOENT`）回落旧解码器。

**为什么不是前缀分流或另起键**：索引值首字节恒是 tag 高字节 `0x00`，没有 config 那种"数字开头"
的空位做前缀；另起一个键存 protobuf 则做不到"一次写一个键一条 TTL"，也保不住原子性。
而"未知 tag 跳过"是旧解码器**已有**的规则（§3.2 规则 1），追加一个 tag 就天然对老副本透明。

**代价与退场**：过渡期每条值多存约一倍（Redis-only 部署里索引是权威存储，老副本读不到等于丢数据，
值得）。P6 删掉旧字段后，值里只剩 `0x00FF` 一份。

**失败语义**：`FindProtoCopy` 无副本 → `UV_ENOENT`（正常路径）；TLV 帧截断/长度越界 → `UV_EPROTO`
（值已损坏，不能静默当成旧值解出半条记录）。副本解不动 → `UV_EINVAL`/`UV_ENOTSUP`，
与旧解码器一致由上层计 `corrupt` 并当 miss。

**presence**：`verified`/`load`/`priority`/`capability_flags` 等 `std::optional` 字段用
`U8Value`/`U32Value`/`U64Value` 包装（protoc 3.12 不支持 proto3 `optional`），保证"没设"与"设成 0"可分。

### v5.84.0：资源面控制信封切 protobuf（PLAN-PROTOBUF §5 P3b）

**问题**：`resource_protocol.h` 自造 20 字节定长头（`Magic 0x5550 | Version | Flags | MessageType |
RequestId | Status | PayloadLength`），与其它控制面服务各写一套信封。P3b 把它收进统一信封。

**做法**：同一套 C++ 接口，两种线上格式——

    uvpp.v1.Envelope {
      header { wire_version = 1, module = MODULE_INDEX,
               msg_type = <MessageType 数值>, request_id, status = <Status 数值>,
               flags = 0, payload_encoding = 0 }
      payload = <块/片裸字节，不二次封装>
    }

`MessageType`（`0x0010`～`0x0061`）与 `Status`（0～18）**按数值直传**：把枚举搬进 `index.proto`
等于造第二份真相，还得为它加一套冻结守护；直传后抓包对照表、日志、既有实现对照都不变。

**只做一层信封**：资源面是点对点控制 + 裸负载，没有租户/幂等键需求，不套 `ModulePacket`；
第二层留到 P5 signaling / P6 uvppd 真需要 tenant 时再上。

**PeekHeader 必须绕过 `proto::Decode`**：后者一上来就把 `wire_version != 1` 判成 `UV_ENOTSUP`，
而 `PeekHeader` 的用途正是在版本不符时也把 header 交出来，好回一条同版本的 `kUnsupported`。
所以 ON 构型用 `CodedInputStream` 裸解析，版本判定只放在 `DecodeEnvelope`。

**payload 不再是零拷贝**：protobuf 解析必然拷贝，`Envelope` 新增 `owned_payload` 承载这份拷贝，
`payload` 指向它；OFF 构型仍零拷贝指向输入。若将来要回零拷贝，正确做法是让调用方直接持有
`v1::Envelope`，而不是让 `Envelope` 再借一份 span。

### v5.85.0：heat / deploy 消息切 protobuf（PLAN-PROTOBUF §5 P4）

**deploy**：`DeployBlockRequest`/`DeployBlockResponse` 的线上值是资源面信封的 payload。沿用 P3a 的
"副本骑在额外 TLV 字段上"：

    <旧 TLV 字段…> <00FF | len | v1::DeployBlockRequest>

与索引值的**唯一差别是上限**：deploy 旧层单字段 64 KiB、整包 1 MiB（`DeployLimits()`）。副本超过
64 KiB 时 `AppendDeployProtoCopy` 原样返回旧值——老读侧会把超长字段判成
`field_length_above_limit_is_msgsize`，在滚动升级窗口里等于断服务。宁可这一条不带副本
（老节点照读、新节点回落旧码），也不能让对端解析失败。

**heat**：两条路各走各的。
- 上报（`HeatReport`）此前**没有**线上编码，本批新加 `EncodeHeatReport`/`DecodeHeatReport`；
  `HeatDelta` 存结构化 `HeatKey`（kind/group/index/file 摘要），key 文本只是 Redis ZSET 的成员表示，
  不进线上格式。
- 分片元数据（`ShardMeta`）走 registry 那套形态：同一 `HSET` 里旧文本字段 `t60/t300/t3600/top/rollup`
  照旧写，再挂一个 `v2` 二进制字段；读侧先找 `v2`，没有才回落文本。`initialized` 不进编码——
  它由"读出空 HASH"判定，存两份状态位只会制造两个真相。

**P4 没碰 `rpc.h` 的 push/pull 容器**：那是 UVR1 帧，和 signaling 共用改动面，留到 P5 一起换，
省一次全量回归。本批换的是 deploy 的**内容**，P5 换的是它的**容器**。

### v5.87.0：signaling 外层与 rpc payload 收敛到统一信封（PLAN-PROTOBUF §5 P5）

**signaling**：把 `signaling::Envelope`（帧头 version/type/flags/seq/ack/request_id）拆成两半——
"谁去哪"交给 `uvpp.v1.EnvelopeHeader`，signaling 专有的剩料（协议版本、ack 号、原始 flags、TLV 体）
进 `SignalingFrame`。TLV 体一个字节不动，`Fields()` 之后的 12 个 op 与全部 S6/S6b 用例原样工作。

两张 flags 位表位号交叉（signaling `kReliable=0x01` / `kAckRequested=0x02` / `kResponse=0x04`，
统一信封 `kAckRequired=0x01` / `kResponse=0x02` / `kReliable=0x04`），都冻结了，
所以是逐位映射而不是整字拷贝；`kEncrypted` 无对应位，用 `SignalingFrame.flags` 保真。
对外层 `msg_type` 宽容（≤0xFF 一律保留）：signaling 允许 0x80 起的业务扩展，
未知类型应让上层回 `kUnsupported` 让客户端降级，而不是在传输层拒帧——这点和资源面（P3b，闭集，未知即
`UV_ENOTSUP`）有意不同。

**rpc**：UVR1 的 24 字节头不动（分帧、请求/响应配对、取消帧、并发上限都是传输层职责，
搬进信封会让"取消一个还没 decode 的帧"变得不可能），换的是 payload：从 opaque bytes 变成
`Envelope`，于是所有走 rpc 的服务自动拿到 module / msg_type / trace_id / 状态码。
`method` 字符串保留：它是日志坐标，与信封的协议坐标并存。响应帧额外把 `Frame::status` 镜像进
`header.status`，业务侧读一处就够；传输层前 4 字节状态位不动（UVR1 契约）。

### v5.88.0：统一协议层旧编码退役（PLAN-PROTOBUF §6 P6a）

**registry 单写**：5.80.0 起的过渡期双写（同一 `HSET` 里 `k=v` 字段 + `v2` protobuf）到期收掉——
`PlanPut()` 在 `UVPP_WIRE_PROTOBUF=1` 时只写 `v2` 一个字段。读侧仍双读（先 `v2`、解不开即报错，
无则回落旧文本），覆盖升级窗口里还留着旧行的数据；旧读路径定于 5.90.0 删除。

注意 `HSET` 不会删除未列出的字段：升级前写下的行在第一次单写之后仍带着旧的 `k=v` 字段（值停在
最后一次双写的快照）。新读侧只认 `v2` 所以无影响；仍读旧字段的 5.80.0 之前副本会读到这份快照——
所以升级到 5.88.0 的前置条件是所有节点已 ≥ 5.80.0。

**`0x00FF` 不改名**：P3a 留的"要不要把副本 tag 改成正式号 `0x000F`"就此定案为不改。它已经是冻结的
线上常量，改名唯一的产出是"看着整齐"，代价是再开一段双读窗口和一次全量数据重写。
"何时只留副本"由数据迁移进度决定，与 tag 编号无关。

`docs/ARCH-PROTOBUF.md` 是这一层协议的落地总览（P1–P6a），后续新增消息照它的 §6 检查表走。

### v5.89.0：统一协议层验收收尾（PLAN-PROTOBUF §7，P6c）

`§7` 四条验收逐条落成可重复执行的检查，而不是口头结论：

- **跨语言**：golden 字节单点存进 `tests/proto_golden/uvpp_v1.golden`，C++（protobuf-lite）与 Python
  （`protoc --python_out` 产物）各解一遍、各自再序列化必须等于原字节。golden 只锁"这段字节解出来是什么
  字段"，不锁"某消息序列化后的字节顺序"——后者跨语言生成器不保证（map 顺序、默认值省略），与 §8.4 一致。
- **冻结核对自身要有负例**：`check_proto_frozen.py --selftest` 用临时 proto 现场改坏 11 次（删字段、改类型、
  改号、复用退役号、删改枚举…），确认每条都报错、两条合法的放行也放行。没有负例的 checker 与没有 checker 等价。
- **上限**：4 MiB 帧、64 KiB 字符串（`trace_id` 与 deploy `auth_context` 各一侧）、4096 repeated、8 层嵌套、
  varint 炸弹各一条拒绝用例。`proto -> pcdn` 的层规则不允许测试跨目录 include，所以 pcdn 侧两条放在
  `tests/unit/pcdn/test_pcdn_proto_limits.cc`。
- **性能**：block value 换成 protobuf-lite 后 encode ~1.25×、decode ~2.0–2.1×（1 副本 <1 µs、8 副本 ~3.5 µs），
  字节体积降到 legacy 的 63–66%。这是"统一值编码"的真实代价，写在 PLAN §7 验收结论里，不当作 ±10% 达标。

### v5.92.0：多 worker STUN 服务（PLAN-PCDN-SERVICES S7）

`stun::Responder` 是一个 loop、一组 socket、一张限流表——够做单机测试应答端，不够做公网服务。
`stun::Service` 把 N 个 `Responder` 放到 N 个 `LoopThread` 上：worker 0 先按 `ResponderSpec` 绑
（`:0` 在这一步落成实际端口），其余 worker 拿 worker 0 实测的 bound spec 加 `UV_UDP_REUSEADDR`
（Linux 上 libuv 同时置 `SO_REUSEPORT`）绑同一组地址端口，内核按四元组把报文分给其中一个 worker。

准入在 `Responder` 已有入口做：每源 `TokenBucket`（默认 2000 pps / burst 4000）+ 可选全局桶；超限静默丢弃、
只加 `rate_limited()`，不回错误包——UDP 服务端回错误包等于给反射放大递刀。`integrity_secret` 打开后
先对原始报文 `VerifyIntegrity` 再解析，失败计 `unauthorized()` 并丢弃；回包用请求验过的算法签。

计数分到 worker 上（原子计数器，loop 线程内写），`ServiceStats` 汇总；`Close()` 先在各自 loop 线程停收、
关 socket，再停并线程，关闭前拍一份快照，所以 Close 之后读到的仍是终值而不是全零。

### v5.92.0：registry / config 旧读路径退役（PLAN-PROTOBUF P6d）

双读窗口的两侧（registry 的 `k=v` 文本 / config 的旧文本投影）在 5.92.0 到期收掉，WIRE=ON 构型只读 protobuf。
关键是把"读不到旧格式怎么办"从隐式回落改成显式语义：

- registry：读策略收进纯函数 `DecodeStoredRecordFields()`——空字段序列才是"键不存在"（`nullopt`），
  有字段但没有 `v2` 是"未迁移的旧行"，统一 `UV_EPROTO`。`RedisStore::Get` 只负责收集 field/value，
  不再自己拼文本，也不再因为"找不到 `v2`"就退回旧解码器。写侧 `PlanPut` 在编码失败时写空 `v2`：
  HSET 不能让"写坏"变成"没有 `v2` 的旧行"，空值让读侧报 `UV_EINVAL` 指向真正原因。
- config：投影是可重建的加速层，所以旧文本值不必报错给调用方——解码失败本来就按"未命中"处理：
  删键、回源、回填新编码。写入侧同步断开"编码失败退回旧文本"，否则等于往缓存里写一条下一版没人认的脏值。
- OFF 构型（`UVPP_WIRE_PROTOBUF=OFF`）走 `#else` 分支保持旧文本读写，`EncodeCacheValue`/`DecodeCacheValue`
  与 `EncodeRecord`/`DecodeRecord` 作为公开工具保留，不再参与 WIRE=ON 的 Redis 读写。

### v5.93.0：信令对外协议层（PLAN-SIGNALING §14 L1）

对外协议用两份规范源 `.proto` 冻结（`proto/signaling/v1/signaling.proto`、`proto/tenant/v1/tenant.proto`），
但 C++ 运行时是手写 proto3 wire 编解码（`signaling_wire.h/.cc`）——原因：对外协议层必须在不装 protobuf
的构建构型（UVPP_PROTOBUF=OFF）里也能工作，同时它的包名/消息名与已冻结的 `uvpp.v1`（`Endpoint`/`Error`
重名）冲突，不能直接并进统一包；沿用 §14.2 "内建 proto3 wire、不引 libprotobuf" 的口径。漂移风险由
golden 字节双向校验兜住：同一段 hex 既由手写实现编解码，也由 `protoc --python_out` 生成的 Python 类
独立解码并断言字段（`scripts/ci/check_proto_golden.py`，现 6 fixture）。

编码按规范 proto3：零值标量/空串/空 repeated/空 map 不写、map 按 key 升序写、嵌套 header 消息总是写出、
未知字段按原字节收集在 `unknown_fields` 并原样追加；解码遇到未知枚举值保留原值而不是拒帧，便于回滚兼容。
分帧从消息编解码拆出来：`FrameDecoder` 用 4 字节大端长度前缀流式切帧，前缀长度 0 即 `UV_EPROTO`、
超上限只凭前缀即 `UV_EMSGSIZE`（不等数据凑齐），出错后粘性停止直到 `Reset()`；WSS/QUIC 每次 append
就是一整帧，不做额外前缀（信令 QUIC 是裸 QUIC 报文，不加 P2P 共享 socket 的两字节 magic）。

### v5.94.0：Protobuf 依赖 submodule 化

控制面 `UVPP_PROTOBUF=ON` 原先依赖宿主机的 `find_package(Protobuf)`；本批把 Protobuf 21.12（最后一个不带
abseil 的 3.x）加为 `third_party/protobuf` submodule，并沿用仓库既有的 `auto | vendored | system` provider 口径
（`UVPP_PROTOBUF_PROVIDER`）。默认 `auto`：非交叉编译且有 submodule 时在树内 `add_subdirectory` 静态构建
`libprotobuf-lite` 与 `protoc`；交叉编译（Android/iOS）时树内只编目标库、`protoc` 必须由
`UVPP_PROTOC_EXECUTABLE` 提供宿主机可执行文件；`system` 保留原 `find_package(Protobuf)` 路径与 `-DProtobuf_*` 覆盖。
vendored 构型的安装导出必须把 `libprotobuf-lite` 纳入同一个 export set（否则 CMake 生成期报
"target uvpp requires libprotobuf-lite not in any export set"），因此该构型下 `uvpp-targets` 额外导出
`uvpp::libprotobuf-lite` 并随安装前缀携带 `google/protobuf` 头，`uvpp-config.cmake` 不再查找系统 Protobuf。
JSON 仍为零第三方依赖（`json_scan`/`pb`/`snappy` 自研）。SQLite / SQLCipher / KCP 在 v5.94.0 曾改为 submodule，v5.95.0 已还原为 `third_party/` 下的普通源文件（官方 amalgamation 快照与 uvpp KCP 64 位 conv 补丁版），避免把上游快照寄存在主仓库孤儿分支上；`third_party/` 现为 8 个 submodule（libuv、zlib-ng、openssl、picotls、ngtcp2、postgresql、protobuf、simdjson）+ 3 个随仓库源码目录（kcp、sqlite3、sqlcipher）；picoquic 的 submodule 在 v7.24.11 连同后端一起删除。


### v5.95.0：SQLite / SQLCipher / KCP 还原为 `third_party/` 普通源文件

v5.94.0 把 `third_party/kcp`、`third_party/sqlite3`、`third_party/sqlcipher` 改为指向主仓库 `deps/*` 分支的 submodule；
这样每个 clone 都要拉主仓库的额外孤儿分支，快照与主仓历史仍耦合。本批把三者还原为普通源文件（内容与
v5.93.0 完全一致）：KCP 保留 uvpp 64 位 conv 修改版 `ikcp.c` / `ikcp.h`，SQLite / SQLCipher 保留官方
amalgamation `sqlite3.c` / `sqlite3.h` / `sqlite3ext.h` 及许可证。`.gitmodules` 删除对应 3 项，保留
libuv / zlib-ng / openssl / picoquic / picotls / ngtcp2 / postgresql / protobuf 共 8 个真正的上游 submodule（随后 v5.95.0 续新增 simdjson，合计 9 个）；
CMake 路径与开关（`UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER` / `UVPP_KCP`）不变。


### v5.95.0（续）：JSON 接入 simdjson

`UVPP_INTEGRATIONS` 的 JSON 定位/校验从手写扫描器改为 simdjson 5.6.0（`third_party/simdjson` submodule，
single-header `simdjson.cpp` 直接编入 uvpp，私有 include，不开公共头/导出依赖）。`json_scan` 保留原 API
与语义：`Find`/`CountArray` 仍返回指向调用方原 buffer 的视图（字符串返回去掉外层引号的原始内层字节），
校验用配置了 `max_depth=64` 的 DOM parser，定位/取原始 token 用 ondemand parser；`Unescape` 保持原样以
保留代理对不合并的契约。仓库不含其他第三方 JSON 依赖。

### v5.99.0：信令 Access 连接面（PLAN-SIGNALING §14 L2）

L1 把线格式固定下来后，L2 用 `signaling::AccessServer` 收口“连接本身”：TLS/TCP 与 WSS 两个真实监听挂在
同一个 `Loop` 上，QUIC 在服务端后端选型（§14.8 决策点）落定前先留 `AcceptStream(kQuic, stream)` 移交入口。
每条连接有独立的 FIFO `SendQueue`：超 1000 条 / 2 MiB 高水位先丢最旧可丢弃帧，仍超则可丢弃新帧丢弃，
关键帧在 2000 条 / 4 MiB 硬水位内继续入队并进入慢消费态（回落到高水位一半才恢复），再超直接拒绝；
丢弃/拒绝计数进 `AccessStats`，避免慢消费者把单连接内存拖到无界。

心跳请求在 Access 内直接回 `HeartbeatResponse`，其余包交 `AccessPacketHandler`；`heartbeat_timeout`
没有收到任何完整帧即关连接；每连接入站令牌桶限流回可重试 `Error{kRateLimited=4001}`；版本不符先回
`Error{1001}` 再 flush-close。`LocalConnectionTable` 维护 `connection_id -> AccessConnection` 与
`FindByPeer`，连接读循环退出即移除；L3 注册成功后通过 `BindIdentity(peer_id, session_id)` 绑定身份。
WSS 复用 `http::Server::OnWebSocket` + `ws::Connection` + `WsStreamAdapter`，Origin/子协议校验由现有
HTTP/WS 栈完成后再转成统一的 `Stream` 生命周期；`Server::ServeStream` 未改。`Shutdown()` 目前停监听并
关闭连接，L7 的 DRAINING / MigrateNotify 尚未实现。8 项用例覆盖背压、连接表生命周期、心跳/限流/版本
错误与三传输共存；默认构型 1312 tests、vendored Protobuf 构型 1347 tests 全绿。

### v5.100.0：信令 Access 会话层（PLAN-SIGNALING §14 L3）

L2 把连接面收口后，L3 `AccessSessionService` 作为 `AccessPacketHandler` 把 L1 三阶段消息落到会话
语义。Handshake 回 server_version/时间/心跳与帧上限/随机 nonce/challenge/压缩列表；Register 支持
长期 credential（经 `AccessPeerAuthenticator` 端口，可返回 peer_id 分配、退出/封禁/限流/鉴权失败
等错误码）和短期 `session_token` 恢复。token 采用 `<16 hex session_id>.<64 hex secret>`，记录键
`sig:session:{session_hex}` 只存整串的 SHA-256，校验常量时间比较；剩余 TTL ≤ renew_before 时重新
Register 会轮换 token 并续期，旧 token 立即失效，过期回 2006、畸形/篡改回 2005。`client_register_id`
幂等缓存（TTL 24h、容量 4096）重复到达回放原 RegisterResponse，不重建会话。心跳默认仍在 L2 内联
（`AccessOptions::local_heartbeat=true`），会话层接管时改 false，记录 `last_seq`/`send_queue_depth`
并回递增 `server_seq`。10xx/20xx/4001 共 9 个错误码路径在 4 项测试中全部覆盖；默认构型 1318 tests、
vendored Protobuf 构型 1353 tests 全绿。会话存储、鉴权仍通过端口注入，Redis 介质与动态 EndpointList
分别留待后续接入层（L4/存储接线）。

### v5.102.0：接入点调度 EndpointList（PLAN-SIGNALING §14 L4）

L4 在 registry 与 signaling 之间定下“节点 → 客户端接入点列表”的投影边界：`registry::NodeInfo` 扩出
`isp`、`transport_mask`（TLS/TCP / QUIC / WSS 位掩码，默认 TLS/TCP）、`weight`（默认 100）与
`list_version`，校验与行式/protobuf 双编码同步，旧记录缺字段补默认值；传输位掩码常量上移到
`core/endpoint.h`，registry 与 signaling 共用而不互相依赖。`signaling::EndpointList` 以
region/isp 分组并排序，使用 core::hash 的 SHA-256 拼 HMAC-SHA256 对“版本+全部分组记录字段”的规范
字节签名（任意构型可用，不依赖 OpenSSL），提供加权 `Select` 与按传输掩码展开 `wire::Endpoint`。
`EndpointListPublisher` 只在内容变化时递增版本、重签并生成 `ConfigPush` 同步回调观察者；DRAINING/
OFFLINE 节点被摘除；相同内容重复发布不产生新版本/推送；非法输入不改快照。7 项新测试覆盖版本单调、
签名校验/篡改拒绝、DRAINING 摘除、加权分布与掩码过滤、空列表、NodeInfo 校验与编解码兼容；默认
构型 1325 tests、vendored Protobuf 构型 1360 tests 全绿。`AccessSession` 动态端点接线与 HMAC key
轮换留待接入面集成批次。

### v5.104.0：客户端竞速对齐（PLAN-SIGNALING §14 L5）

L5 把客户端建连从“只竞速传输”推进到任务书 §6/§7 的两阶段排名：每个候选独立记录传输建连 `t1`
与 Handshake `t2`，只按 `race_ms = t1 + t2` 升序排名；Handshake 成功后仅冠军发送
RegisterRequest（`t3` 单独做总耗时与观测，不参与排名）。首个 Handshake 成功后保留
`race_collect_window`（默认 50 ms）收集其他已完成候选，既避免等满 handshake_timeout，又为“冠军
Register 失败后按 race_ms 顺序回退到下一个已 Handshake 候选”留好回退池；在途败者被取消并关闭流，
败者永不 Register，注册成功时关闭其余保留候选，避免孤儿连接。候选按 priority/candidate_id 截断到
`max_race_candidates`（默认 4），拒绝浏览器专用的 `kTlsWs`、空/重复 candidate_id 与空端点。

失败保护采用按稳定 endpoint+transport 键隔离的 `CircuitBreaker`：默认 30 s 滑动窗口内
5 次失败即 Open，冷却 30 s 后只放行一个半开探测（同一时刻并发探测被拒绝），成功回 Closed、失败
重新计时 Open；熔断跳过候选会写入 attempts（`kCircuitOpen`/`UV_EAGAIN`）并计数，不发起无谓拨号。
Dial/Handshake/Register 失败都计入候选健康度；由于离当前调度与负载无关，同一 endpoint 不同传输
各自拥有独立熔断状态。

好马探测 `ProbeGoodHorse` 复用两阶段竞速路径（含熔断与指标），但所有探测流在返回前关闭且不调用
Register；每候选维护 rolling P95（nearest-rank，默认窗口 16），连续 `good_horse_consecutive_wins`
（默认 3）次 P95 低于当前冠军 P95 的 `good_horse_improvement_ratio`（默认 0.8）才置
`should_switch` 并更新 `preferred_candidate_key()`，同时清零连续计数，避免抖动导致频繁切换；
当前冠军连接不被中断，实际重连时由调用方参考 preferred 候选并沿用新一次竞速排序。默认
Handshake/Register 实现直接基于 `Stream` 与 L1 `signaling_wire` 编解码，生产也可通过
`RaceClientOptions` 注入自定义回调；QUIC 真实拨号仍取决于 §14.8 服务端后端选型。
6 项新测试覆盖熔断阈值/滑动窗口/半开恢复、参数与候选校验、t1+t2 排名与冠军唯一注册、冠军失败
按 race_ms 回退与全失败关流、熔断跳过与半开恢复、好马三连优切换且探测不 Register；默认构型
1332 tests、vendored Protobuf 构型 1367 tests 全绿。好马结果接入重连候选排序/亲和加权、熔断
与质量样本跨进程共享留待后续接入面批次。

### v5.108.0：推送链路与断流兜底（PLAN-SIGNALING §14 L6）

L6 补齐 Signaling→Access 的 P0 推送链路：`PushCoordinator` 先把目标展开成 peer 集合（单点直接
使用 target_id，房间经 `PushRoomMemberProvider` 取成员并去重保序），再用一次 `ResolveBatch` 批量查
路由（Redis 版把 256 个 `sig:route:{peer}` 合成一条 `MGET`，避免房间扇出时逐 peer 往返），在线
peer 按 `node_id` 聚合后按条数 32 / 字节 512 KiB 切批交给 `PushNodeTransport`。每批填充
`PushDeliver` 的 push_id/tenant/app/peer/seq/tenant_packet/expire_at_ms 与 ACK/Droppable 标志；
`kTag`/`kBroadcast` 留接口先回 `UV_ENOTSUP`。

断流兜底不依赖节点流本身可靠：节点未连接或 Send 返回错误时，批次逐条写 `sig:deliver:{node_id}`；
`ReplayFallback` 在重连后先非破坏 Peek、按批 Send，成功后按 Stream entry id `XDEL`/Remove，失败
保留条目防止丢消息。Redis 实现使用 `XADD ... MAXLEN 200 * payload <bytes>`（严格限长）+ `PEXPIRE
900000`（15 min）+ `XRANGE ... COUNT n`，坏条目跳过避免一条脏数据堵死整个队列；内存实现严格上限
丢最旧，保证 OFF 构型和无 Redis 测试同一语义。

ACK 重投账本按 `(peer_id, push_id)` 记忆未确认投递：同房间多 peer 共享 push_id 时各自独立记账，
不会因一个 peer ACK 误删其他 peer；`RetryUnacked(now_ms)` 只重发到期条目，且必须复用原
`PushDeliver`（同 push_id、同 seq/tenant_packet/flags），重投断流时同样落兜底；首次 ACK 移除账本，
重复 ACK 幂等并计数，超过 `expire_at_ms` 的条目不再重投。P0 由调用方显式驱动 `RetryUnacked`
（便于测试注入逻辑时钟），loop 定时器接线放到 L7/L9 集成。

背压策略不加第二套队列：`LocalPushDispatcher` 在 Access 本节点 loop 线程按 peer 查
`LocalConnectionTable::FindByPeer`，编码 `kPushDeliver` 包并调用
`AccessConnection::SendPacket(packet, droppable)`，让 L2 `SendQueue`（1000 条/2 MiB 高水位、
2000 条/4 MiB 硬水位、丢旧可丢弃帧/丢新可丢弃帧/关键帧硬水位拒绝）成为唯一执行者；dispatcher
只负责把 `UV_EAGAIN`/`UV_ENOSPC`/`UV_EPIPE` 与队列 dropped_oldest 差值映射为运维统计，DRAINING
状态直接拒绝新推送。3 项 OFF 测试与 3 项 Redis 测试分别覆盖上述路径（含 Redis MGET 命令形状、
Stream MAXLEN/TTL/XRANGE/XDEL 与 Coordinator 端到端兜底重放）。


## 6.0.0 公共头结构与命名整理

本次为 6.0.0 破坏性清理，目标是把公共头边界收敛为“模块目录 = 依赖方向 = 命名空间”，6.0.0 当时用 `[[deprecated]]` 别名给下游一个迁移窗口，**7.0.0 已把这些别名全部删除**，公共 API 不再保留任何旧名：

1. **拆分巨无霸头**：`include/uvpp/signaling/signaling.h` 拆为 `protocol.h` / `store.h` / `auth.h` /
   `service.h` / `server.h` / `client.h`；`core/go.h` 拆为 `core/go/{detail,channel,sync,ticker}.h`；
   `core/cache.h` 拆为 `core/cache/{common,lru,fifo,lfu,slru,frequency_sketch,wtenylfu,arc}.h`。
   原文件只保留聚合伞头职责，单头可独立 `#include`。
2. **core → transport 依赖倒置**：`Endpoint` 移入 `<uvpp/core/endpoint.h>`、`src/core/endpoint.cc`；
   `TcpStream`/`TcpListener` 与 `ConnectTo`/`Accept` 移入 `<uvpp/transport/tcp_stream.h>`，
   `PipeStream`/`PipeListener` 与 `ConnectPipe` 移入 `<uvpp/transport/pipe_stream.h>`，
   `src/core/stream.h` 与 `src/core/coro_io.h` 不再包含任何 transport 头。
3. **删除转发头**：移除 `transport/transport.h` 与 `transport_{address,context,manager,node}.h`；
   根目录模块伞头只聚合本模块头；`include/uvpp/<module>.h` 由 `check_layers.py` 强制。
4. **命名规范**：44 个 snake_case 类型改 PascalCase；20 个 snake_case 谓词方法改 PascalCase；
   113 个 `P2p*`/`Signaling*`/`Pcdn*` 模块前缀去重；选项结构统一 `*Options`（`*Config`/`*Policy` 旧名已于 7.0.0 删除）；`signaling::UserId` 改为强类型，替代 `std::string` 裸别名。
5. **命名空间归位**：`signaling/discovery.h` 的 `Discovery*` 系列迁入 `uvpp::signaling`，
   原 `uvpp::transport::Discovery*` 以 `using` 别名兼容。
6. **自动化守护**：`scripts/ci/check_public_api_style.py` 检查 SPDX、`#pragma once`、转发头、
   snake_case 新类型、`*Config`/`*Policy` 新选项结构、`using namespace` 与目录/命名空间一致性；
   历史债务固化在 `public_api_style_baseline.json`，只阻止新增违反。

### v6.4.0：Access 排空与滚动升级（PLAN-SIGNALING §14 L7）

L7 把「滚动升级」从一句验收口径变成一条可执行的排空路径。状态机是显式的
`REGISTERED → ACTIVE → DRAINING → EMPTY → STOPPED`：同状态幂等，跨状态一律拒绝并把
`illegal_transitions` 记进账，**刻意不允许 `DRAINING → STOPPED`**——能直接跳过去，就等于允许
「没排空就退出」这件事被静默吞掉；反过来 `REGISTERED → DRAINING` 要允许，因为 SIGTERM 可能落在
启动与注册之间。

排空本身分四段。第一段摘注册（`on_deregister` 回调），让 L4 的 `EndpointList` 不再下发本节点，
新连接从这一刻起不该再来。第二段逐连接下发 `MigrateNotify{reason, delay_min_ms, delay_max_ms,
deadline_ms, endpoint_list_version, preferred_endpoints}`，**随机延迟在服务端按连接各取一次**并记进
报告（wire 上仍只下发区间，客户端自己取随机值），随后 `CloseAfterFlush()`——已经在发送队列里的帧
要先写出，不能像 `Shutdown()` 那样一关了之。第三段是四条件判定：连接数 0、发送队列条数与字节 0、
L6 `PushAckLedger` 未 ACK 0、`AccessRouteReconciler` 对账残留 0，五项全 0 才进 `EMPTY`。这里对
「对账失败」的处理是保守的：错误不折算成 0，而是按 1 条残留算并记 `route_reconcile_failed` 保持
DRAINING——把没数清当成清干净，是滚动升级里最贵的误判。

第四段是 deadline。到点仍不满足就逐条 `Close()` 强关，等连接表退场（≤ 2 s）再重取残留；
`discard_unacked_on_deadline` 允许放弃未 ACK 投递（退出路径上它们已经不可能完成），但**路由残留
不放弃**，所以强关之后也不一定能进 EMPTY，报告会用 `timed_out` / `remaining` / `forced_closed` /
`unacked_discarded` 把真相写清楚，而不是给一个漂亮的 `EMPTY`。SIGTERM 侧用 oneshot `Signal`
（`InstallShutdownSignals`）接一次排空，部署层在排空完成后退出进程，L9 的 uvppd 直接复用这段。

与 S6 的分工保持不变：`ClusterDrainer` 排的是 Signaling 会话（`policy{reconnect_to}` + `bye{kMigrate}`），
本层排的是 Access 连接（`MigrateNotify` + 本地队列 + 未 ACK 账本）。P0 单体只有前者不够、后者也不需要
双份，P1 物理拆分后两层串联：先让连接走，再让会话走。

### v6.7.0：信令可靠性与安全护栏（PLAN-SIGNALING §14 L8）

L8 是横切层，不改 L2–L7 的连接状态机，只提供四个可组合的判定器 + 一个门面：

1. **幂等**（`IdempotencyStore`）：`sig:processed:{client_msg_id}` 的 24 h 记录，`kNew` 才执行、
   `kDuplicate` 回放、`kInFlight` 回 `retry_after_ms`。占位与结果共用一条记录：占位 30 s 失效，
   结果 24 h；淘汰按最早过期。Redis 实现只在 L9 接线，本批键名/TTL 已定稿。
2. **序号窗口**（`SeqWindow`）：`expected` 单调推进，窗口内保留已收集合用于重复判定。三类异常分开：
   窗口内超前 → `kGap`（可补拉）；早于下沿或超前超过窗口 → `kResyncRequired`（不可补拉）；
   `seq == 0` → `kInvalid`。resync 是**粘性**标志，避免跳号后静默接续造成永久空洞。
3. **三档限流**（`ThreeTierRateLimiter`）：固定顺序 服务端 → 连接 → 租户，前档被拒即返回，不扣
   后档；`retry_after_ms` 由令牌缺口除以补充速率向上取整。空 key 表示该档不跟踪，方便单测和
   灰度期只开其中一档。
4. **nonce + 脱敏 + trace**（`NonceReplayGuard` / `LogRedactor` / `TraceIds`）：nonce ±5 min 一次性；
   日志只出哈希后的 `peer#`/`sess#` 与包的元信息（类型/字节/租户/序号/trace），payload 永不出现在
   核心日志；trace 上下文支持 32+16 hex 与 W3C `traceparent`，`Ensure()` 保证下游不丢链。
5. **门面**（`SignalingGuard`）：`AdmitRegister` 先限流后 nonce，`OnTenantPacket` 先幂等后序号。
   顺序是刻意固定的——重放请求不能先花掉令牌桶预算；幂等命中时不再动窗口，避免「重发的包把
   `expected` 推走」。

性能与内存：全部结构是 `std::map` + 单层记录，无锁、无分配热路径外的拷贝；键表都带上限并按最久
未用/最早过期淘汰，最坏内存可估算（幂等 65536 条、nonce 65536 条、限流桶 65536+4096，序号窗口按
活跃作用域数 × 窗口帧数）。

### v7.3.0：`uvppd` 进程外壳（PLAN-SIGNALING §14 L9 第一片）

L2–L8 每批只交付「一个可单测的件」，没有回答「一个进程怎么把它们装起来」。这一片给最小答案：
`UvppdDaemon` 把 `AccessServer` + `AccessSessionService` + `SignalingGuard` + `AccessLifecycle` +
`AccessDrainer` 装进同一个 loop，并且只暴露三个运行期入口——`Start()`、`AcceptStream()`、`Stop()`。

**为什么 guard 在 Access 之后、会话之前**：`AccessServer` 的 parser 已经做了帧边界、版本、
连接级高水位与连接档限流；`SignalingGuard` 补的是**租户档与服务端档**、幂等、序号与 nonce，
这些都需要 `header.tenant_id` / `client_msg_id` / `seq`，只有在解出帧之后才有。进门顺序因此是
`Access → Guard → AccessSession`，被拒帧在 guard 处直接回 `Error{RATE_LIMITED}`，不落会话状态，
客户端重试不会看到「半注册」的连接。

**为什么 `local_heartbeat = false`**：Access 自带心跳应答（L2），Session 也有心跳语义（L3）。
两个都开会同一帧回两次 `HeartbeatResponse`，客户端按 `packet_id` 去重也会看到重复计数。外壳统一
把心跳交给 Session 层，Access 只做「最近活跃」与超时兜底。

**为什么 `Stop()` 先 Drain 再 Shutdown**：`Drain` 负责「告诉客户端换节点」（`MigrateNotify` +
区间延迟 + 可选 `CloseAfterFlush`），`Shutdown(grace)` 只是兜底把不听话的连接掐掉。顺序反了会
出现「连接被强关、MigrateNotify 没发出去」，客户端只能盲重连，失去平滑迁移的意义。`Stop()` 用
`stopping_` 原子做幂等，二次调用回 `UV_EALREADY`，避免 SIGTERM 与运维接口同时触发时重复 drain。

**观测为什么手写 Prometheus 文本**：引 prometheus-cpp 会把一个 header-only 的库拖成外部依赖，
而这里只需要十几条 counter/gauge。`MetricsText()` 直接拼文本，`health()` 复用
`AccessServer::stats()` 的原子快照，两者都可跨线程调用，接到 `/healthz` `/metrics` 只是两行
HTTP handler 的事。`uvppd_up` 只在 serving 时为 1，滚动升级期间 `draining` 会让 LB 先摘流再关连接。

### v7.8.0：`uvppd` 进程入口（L9 第二片）

进程入口刻意做成「没有业务」：`apps/uvppd/main.cc` 只做参数解析、证书加载、监听绑定、accept 转发、
`/healthz` `/readyz` `/metrics` 与信号接线。护栏、排空、指标全部留在 `UvppdDaemon` 里，因此同一套行为
在单测和进程里只有一份实现；app 出错的空间被压到「地址写错、证书读不到」这类可诊断的启动期失败。

两个细节值得记：**一**是 `--listen` 强制要求证书，因为这一片的监听只有 TLS/TCP，明文监听在信令面上
没有合法用途；**二**是 `--wss-listen` 现在显式报错而不是静默忽略——配置了却不监听是最难排查的一类
运维事故，宁可启动失败。

### v7.9.0：`uvppd` 的 WSS 前端（L9 第三片）

WSS 面被刻意做成「同一台 daemon 的第三个入口」而不是「第二个服务」：`http::Server` 只负责 HTTP 升级
和 TLS 收尾，升级后的 `ws::Connection` 交给 `transport::WsStreamAdapter`，再进
`UvppdDaemon::AcceptStream(kWss, ...)`。于是护栏、`trace_id` 补齐、会话状态机、排空、指标对
TLS/TCP、QUIC、WSS 三条面完全一致——新增一条接入面不会带来第二套准入逻辑，也就不会出现
「某条面漏了限流」这种只在生产上暴露的差异。

三个取舍值得记：

- **子协议必须回显**。浏览器侧 `new WebSocket(url, "uvpp-signal")` 在 101 未回显
  `Sec-WebSocket-Protocol` 时会直接判连接失败，而服务端一侧看起来一切正常（连接建立、日志正常、
  客户端却收不到帧）。这是最容易「本地测不出来」的坑，所以 `subprotocols` 在服务端显式配置，
  而不是靠客户端放宽。
- **`OnWebSocket` 在 101 之后才被调用**。这意味着 handler 里已经无法再用 4xx 拒绝 `Origin` 或
  子协议协商——HTTP 响应头已经写走了。真正要「握手期就拒」只能走 `signaling::WssGateway`
  （它绑 `signaling::Server`，与 `UvppdDaemon` 的 `AccessServer` 装配不兼容）。本片的结论是：
  WSS 面准入交给帧内凭证（HELLO 签名 + 会话 token + guard 三档限流），`Origin` 白名单放反代/WAF。
  这是有意的分层，不是遗漏。
- **WSS 不分帧长**。WebSocket 自身带消息边界，`TransportType::kWss` 的 `FrameDecoder` 因此不加
  长度前缀；如果照 TLS/TCP 那样再加一层长度，反而要处理「一条消息里半个帧」的粘包，纯属自找。

### v7.11.0：signaling 的 Redis 介质（`sig:session` / `sig:conn`）

会话与连接身份原来是「端口 + 内存实现」，这一片补上 Redis 实现。两个决定值得记：

- **`sig:conn` 的三件事必须各是一个 Lua**。「读前主 + 写自己」「owner 仍是自己才续」
  「owner 仍是自己才删」都是读-判-写；拆成多条命令，并发重连下必然出现「旧连接删掉了新路由」
  或者「两个连接都以为自己接管成功」。三段脚本都很短，直接 `EVAL` 内联（不预载 SHA），
  换来的是语义上不会错——这正是验收点 7 要的东西。
- **命令计划必须自己拥有 argv**。`store::redis::Command` 只持 `string_view`（为了零拷贝，
  且有不可拷贝的约束），把 `std::string` 临时量塞进去，等 `Execute` 时那个临时量早没了：
  本轮的现场表现是 TTL 参数变成空串、`stoll` 抛 `invalid_argument`。现在分层回到
  `PlannedRedisCommand`（拥有 `vector<string>`）+ 执行前 `ToCommand()` 现转，
  和 `registry::PlannedCommand` 的老做法一致。凡是「返回值里带 Command」的接口都要按这条审。
- **`ENOENT` 与 `EIO` 不能混**。键不存在是业务态（token 过期 → 客户端重注册），
  键存在但内容坏了是故障态（重试无用）。L3 的 `Load()` 已经在区分这两者，Redis 实现必须
  继续给出同样的区分，否则一次存储损坏会退化成「全体客户端疯狂重注册」。

### v7.13.0：把 `sig:conn` 接进进程（L9 第五片）

第四片之后 `sig:conn` 还是「能单测的件」，这一片接进了 `uvppd`。三个决定：

- **身份用 peer 派生，而不是等应用层下发 `ClientId`**。`AccessAuthDecision` 只有 `peer_id`，
  `ClientId` 在应用层（§14.4 明确写的是「应用层给出的客户端身份」）。若等 `ClientId` 从鉴权结果
  里出来，这一片就得改鉴权接口，代价远大于收益；而 `sig:conn` 要解决的只是「同一客户端
  在换连接/换节点后落到同一条路由记录」。SHA-256(peer) 前 8 字节恒定映射，语义够用，
  且键与 Lua 脚本不依赖身份来源——将来换成真 `ClientId` 只改入参。
- **踢线只做同节点，边界写清楚**。跨节点踢线需要节点间通道（`sig:route` 一类），本片没有；
  硬做「全集群立刻踢」只会做出一个会误踢的实现。选择是：`KickConnection` 只查本地连接表，
  跨节点靠对端下一次心跳 `Touch` 失败自行重注册（45 s TTL 兜底）。代价是跨节点接管后旧连接
  最多多活一个心跳周期，收益是实现可验证、不出错。
- **退出事件由接入层提供，而不是让库轮询 Redis**。`AccessOptions::on_closed` 是这一片
  唯一往 L2 加的钩子：连接从表里移除、`closed` 计数更新之后回调一次。若没有它，
  `ReleaseIfOwner` 只能等 TTL，同一 peer 在 TTL 内重连会被判成「接管自己」——既不计接管、
  也不发踢线，路由却已过期，是最难查的一类错。
- **踩到的坑**：`hash::Digest()` 返回原始字节，不是 hex 文本；按 `FromString` 解析它必然失败，
  且失败得很安静（`ClientId` 无效 → `ConnLease` 回 `UV_EINVAL`）。与本轮 `Command` 持有
  `string_view` 是同一类错误：**拿到一个「像字符串」的东西时，先确认它是字节还是文本**。

### v7.15.0：`sig:processed` / `sig:nonce` 为什么换成一个新端口

§14.4 的幂等键一直写着"部署层写"，一直没写的原因是接口形状不对：`IdempotencyStore` 是同步的。

- **同步接口在 loop 上就是灾难**。`Begin()` 一次网络往返，默认 30 s 超时；在 loop 线程上调用
  意味着这段时间整个进程不处理任何其它连接。与其"接上了但偶尔卡死"，不如先开一个协程端口。
  新端口语义照抄旧的（`kNew`/`kInFlight`/`kDuplicate` + `retry_after_ms`），只改返回类型，
  这样将来 `SignalingGuard` 协程化时是纯粹的类型迁移，不夹带语义变更。
- **`kInFlight` 必须给退避，而不是让客户端立刻重试**。占位窗口 30 s，回 `in_flight_ttl/2`
  （15 s）后重试是错开撞车的做法；回 0 或 1 ms 会让重试风暴正好压在同一个窗口上。
- **nonce 用 `SET NX PX`，绝不用 `SETNX` + `EXPIRE`**。后者两步之间有窗口，命令间失败就是
  "永久占位"——一条 nonce 被永久记住，客户端从此无法注册。这和 `sig:session` 用单脚本完成
  `HSET`+`PEXPIRE` 是同一条理由：**凡是"写入 + 过期"两件事，都要么单命令要么单脚本**。
- **不硬接 `SignalingGuard`**。guard 的 `CheckTenantMessage` 等调用点是同步的，硬接只会做出
  "看着用了 Redis、实际仍在同步阻塞"的假接线。端口先落地、可测、可断言命令形状，
  下一片再把 guard 那条路径连同调用方一起协程化。

### v7.16.3：只把"有 IO 的那一段"协程化

第六片做出来的异步幂等端口一直没人用，因为用它的地方（`SignalingGuard` 的租户包路径）是同步的。
这一片选择做适配器而不是改造 `SignalingGuard`：

- **判定与 IO 分开**。限流、nonce、序号窗口都是纯内存、微秒级，没有任何理由进协程；
  真正会阻塞的只有幂等那一步。把整类协程化，代价是"只做限流"的调用方也被迫进协程，
  而收益为零。`SignalingGuardAsync` 拿着 `SignalingGuard&`，只接管幂等这一段。
- **两个实现只能有一份判定**。同步 `OnTenantPacket` 原本内联了序号窗口的五种结论与 `error`
  填法；现在把它抽成 `ObserveTenantSeq()`，同步与协程两条路径都调它。否则最常见的失败形态是
  "协程路径忘了填 `retry_after_ms`"这类只在生产流量下才看得见的偏差。
- **fail-closed 而不是 fail-open**。幂等存储不可用时回 `Result` 错误，让上层 503。
  重复执行一条租户消息的代价（重复扣费、重复投递）远高于一次失败；这也是为什么错误路径
  不能"当作新消息继续"。

### v7.17.0：租户包的进程内分发点

前七片把"件"做齐了，但租户包进进程后仍然消失：`AccessSessionService::Handle` 对
`kTenantMessage` 是明确的不消费、不回包（会话层只做 Handshake/Register/Heartbeat 三件事）。
补的是那个缺失的投递点，以及围着它的一圈边界。

- **投递点做成可选回调，而不是内建业务**。`UvppdOptions::on_tenant_message` 返回
  `Task<Result<std::string>>`：字符串既进 `Ack.message` 也进幂等回放；返回错误则回可重试
  `Error` 并释放占位。签名之所以是协程，是因为业务侧很可能要 IO（查库、转内部服务），
  用同步回调会把 loop 线程钉住——这正是第七片把幂等协程化的同一条理由。
- **没配回调时不能静默丢**。默认行为看起来"最安全"的做法是不回包，但那会让客户端一直等到
  心跳超时；更糟的是占位仍被持有，30 s 内同一 `client_msg_id` 全被判 in-flight。所以默认
  路径是"先释放占位，再回 `Error{retryable=true}`"，让客户端立刻知道这里不承载业务。
- **回包映射抽成纯函数**。`BuildTenantReply` 不碰连接、不碰时钟，`process`/`duplicate`/`gap`
  三种结论各自的回包形态可以逐条断言；daemon 只剩四行接线。把"容易写错的判定"和"需要
  真连接的发送"分开，是这个模块唯一能被单测覆盖住的原因。
- **scope 必须是 per-peer**。`tenant_seq` 是每个 peer 自己的单调序号；用 `tenant_id` 单独做
  scope 会让同租户不同 peer 的序号互相推高窗口，直接造出假缺口——表现为"客户端莫名其妙
  要求 resync"。所以 scope 是 `tenant_id|peer_id`，未注册时退化成连接号（那条路径本来就
  会被会话层拒，不会持久化）。
- **幂等提交失败仍回 ACK**。业务已经执行完、结果只是没落盘：此时回错误会诱导客户端重发，
  等于再执行一遍。回 ACK、记一次 `tenant_rejected` 指标，让运维看到这个偏差，比让业务重复
  执行更安全。

### v7.17.1：为什么夹具比单测更值得先补

第八片的纯函数单测证明了"回包该长什么样"，但证明不了"进程会不会把租户包交给业务"——
那要过 Handshake → Register 才能到业务点，而 daemon 测试里原先只有未注册心跳的模板。

- **夹具本身就是断言**：一条 `MockStream` 上顺序四步，最后读到 `Ack` 才算通。如果
  `kTenantMessage` 仍被下沉到会话层，客户端只会等到超时——这个失败形态没有任何单测能替。
- **重复用例只能端到端做**：`duplicate` 的语义是"handler 不被调第二次 + 回放第一次结果"，
  它跨了幂等存储与序号窗口两层，纯函数只能验其中一半。
- **未配 handler 的用例是防线**：默认路径若退化成静默丢包，客户端要等心跳超时才发现，
  线上表现为"偶发消息丢失"。把它钉成 `Error{retryable=true}` 之后，故障是即时的、可观测的。

### v7.18.3：跨节点踢线为什么用 pub/sub、为什么自己编码

接管（`sig:conn` 换主）只发生在**接管方**；被接管方的旧连接在另一台机器上，it 看不到任何
本地信号。补这条通道有两处值得写清楚的选择：

- **不用轮询**。另一种做法是每节点定期扫 `sig:conn` 与自己连接表的差集。但 `sig:conn` 的规模
  是"全部在线 peer"，45 s TTL 窗口内每节点扫一遍的代价随集群线性增长，而真正的接管事件极稀疏。
  pub/sub 把成本从"节点数 × 路由数 × 频率"换成"接管次数 × 1"。
- **明确接受"没人订阅就丢"**。没有订阅者的节点也就没有连接可踢；消息丢失的唯一后果是退回到
  原来的 TTL 自愈，与这一片之前的行为一致。这是"通道可选、不是正确性前提"的设计取舍。
- **自己编码而不是 JSON/protobuf**：`reason` 是自由文本，可能带 `|`、换行、NUL。用长度前缀
  `"<len>:<bytes>"` 从格式上消除分隔符歧义，反解还要求正好读完——多一个字节就判脏。
  这一层不需要 schema 演进（字段固定五个），引 protobuf 只会多一条依赖与一次编译期耦合。
- **脏消息不终止循环**：`Run()` 里解码失败记 `dropped_` 继续读。如果在脏消息上退出，
  一条坏载荷就能让整个节点的踢线通道停摆，代价远高于丢一条通知。
- **发布不等结果**：接管流程已经在 `sig:conn` 完成，发布失败只影响"另一台机器什么时候知道"，
  不该阻塞注册回包。指标 `uvppd_kick_published_failures` 让这类失败依然可见。

### v7.19.0：为什么订阅连接不能从池里借

踢线通道的订阅端是一条"常驻读"的连接：`Subscriber::Next()` 一直在等服务器推送。而
`sig:session` / `sig:conn` 走的是池化 `Client`——借一条、发一条命令、读一条答复、还回去。
把订阅态连接放进同一个池，第一次归还之后下一条普通命令的答复就会被订阅循环吃掉，
表现为"偶发命令超时 + 踢线通知乱序"，是最难查的一类故障。

所以进程入口 `apps/uvppd/main.cc` 在 `started()` 里**单独 `Dial` 一条连接**，从头到尾不还池，
只用来订阅 `sig:kick`。代价是多一条 TCP（+ 可能的 TLS），换掉的是"池里混进一条永不归还的
连接"这种隐性毒化。

与之配套的第二个决定是**接线的时机**：消费循环挂在 `AttachKickSource()` 上，而不是挂在
`Start()` 上。挂在 `Start()` 上时，没配订阅连接也会起一条永远 `Next()` 不到东西的协程，
它退出时的 `UV_EOF` 与"连接真的断了"在计数上无法区分。把归属改成"接线即起循环"之后，
一个节点要么没有踢线通道（指标恒 0、语义退回 TTL），要么有一条明确归属某连接的通道。

第三个决定是**启动路径降级而不是退出**：`--redis-url` 连不上时只打一条告警。理由是
`sig:session` / `sig:conn` 的失败已经在 `healthz` 与指标里可见，而踢线通道在设计上就是
可选件（"没人订阅就丢"，见 v7.18.3）。让它阻断启动，会把"开发机没有 Redis"变成一个
连进程都跑不起来的场景，反而挡住整链冒烟。

### v7.19.1：重连属于 `KickSubscriber`，不属于部署层

踢线通道是"常驻订阅"，它的可用性由一条 TCP 连接的寿命决定。上一版把断线交给上层决定之后，
Redis 重启一次通道就永久消失：`KickSubscriber` 还在，`Subscriber` 的订阅表还在，只是没人再拨号。
把这个责任推给部署层，等于要求部署层把订阅表抄一份，两边一起维护。

所以 `RunForever()` 拿着 `dialer` 自己接回来：断 → 退避 → 拨 → `Reattach` 重放订阅 → 继续读。
`Run()` 保持"读到断为止"的纯语义，自愈是外面一层，谁不想要谁就不用。

三个细节值得写下来：

- **退避必须有天花板**。纯指数退避在长时间故障下会退到小时级，Redis 回来之后还要等半天。
  10 s 封顶意味着最坏情况"故障恢复后 10 s 内通道回来"，与 45 s TTL 自愈相比仍是数量级优势。
- **自愈要能看出"放弃了"**。`max_attempts = 0` 是默认（一直试），设了上限就必须把最后一次
  底层错误原样返回，让 `apps/uvppd` 把它记成 `uvppd_kick_channel_errors`——否则"策略放弃"
  与"连接还活着"在指标上无法区分。
- **首次 Dial 也走重试**。启动顺序不该被写死。Redis 晚 30 s 起来，进程就该在 30 s 后自己接上，
  而不是带着一个空通道跑一整天。

### L9 第十五片：房间扇出为什么长这样（v7.20.0）

**问题**：扇出这件事，`push_delivery.h` 里已经有协调器（按房间展开目标 → 按节点聚合成
`PushDeliver` 批次 → ACK 账本 → 回退 Stream）和 `LocalPushDispatcher`（写连接发送队列、
映射背压）。缺的只有两件：谁在哪个房间、谁触发一次扇出。所以这一片**不新造发送路径**，
只加成员表与"保留的租户消息类型"。

**保留类型而不是新 PacketType**：协议 schema 在 `proto/signaling/v1` 是冻结的（CI 有
`check_proto_frozen.py`）。房间的进/退/广播是**租户级**语义，落到已有的 `kTenantMessage` +
`tenant_msg_type` 上即可，房间号进 `TenantHeader.ext["room_id"]`。代价是客户端要记得填 ext；
收益是协议不动、老客户端不受影响、业务钩子与平台能力边界清晰（`room.*` 不进业务钩子）。

**成员表放内存、按 peer 双向索引**：单节点内进房是高频低价值操作，走 Redis 会让每次进房多
一个 RTT，而房间成员本来就要在"本节点有哪些连接"上再过滤一遍（`FindByPeer`）。跨节点房间
留给下一片：届时 `RoomService` 只换成"成员表 Redis 化 + 按节点分组"两处实现，扇出接口不变。

**三把上限一律拒绝而不是截断**：`max_rooms` / `max_members_per_room` / `max_rooms_per_peer`。
静默截断会让调用方以为进房成功、实际收不到扇出——这类"以为成功"的失败最难查。拒绝是
`UV_ENOSPC`，daemon 翻成 `Error{kOverloaded, retryable=true}`。

**扇出复用 `LocalPushDispatcher` 的背压口径**：帧带 `kPushFlagDroppable`，队列高位丢新帧并
计数（`dropped_new` / `dropped_oldest`），离线成员计 `not_online`。压测里 `dropped=0 /
offline=0` 说明 2 MiB 的单连接队列在 99~499 帧/次的突发下仍有余量——这是可观测的结论，
不是"应该没问题"。

**压测工具的两个反直觉点（写进 BENCH 文档）**：`Stream::Read()` 阻塞到有数据，读写塞进一个
循环时心跳只能在收到别人的帧之后才发得出去（实测空转 45 s 被服务端心跳超时踢掉），读必须
独立成协程；`client_msg_id` 的幂等窗口（30 s）与 `tenant_seq` 的序号窗口（按
`tenant_id|peer_id`）在 daemon 里是**跨轮次残留**的，同一进程连跑两轮压测会整批吃"重放"
（`delivered=0` 的假故障），压测客户端每轮要换 `run_id`。

### L9 第十六片：跨节点房间为什么是"目录 + 协调器"而不是"给 RoomService 加 Redis"（v7.21.0）

**问题**：第十五片的 `RoomService` 把成员表放在进程内存里，前提是"所有成员都连在我的 loop 上"。
多节点不成立：A 节点上的连接进了房间，B 节点扇出时看不见它。

**方案**：把"谁在哪个房间"抽成 `RoomDirectory`（内存 / Redis 两实现），并让它**同时**是
`PushRoomMemberProvider`。于是跨节点扇出直接复用 `PushCoordinator::Push(kRoom)`——它已经做了
"展开成员 → 批量解析 peer→node 路由 → 按节点聚合 → 每节点批量发送 → 断连节点落 fallback"。
新增的只有两个通用语义：`exclude_peers`（房间不回给发送者）与 `max_targets`（单次扇出上限）。

**为什么不在 `RoomService` 里加 redis 分支**：它是同步、零 I/O、扇出 ~2 ms 的快路径，协程化会
给这条路径加一层状态机；更糟的是"本地内存表 + 远端 Redis"会同时存在两个真相，
`DropPeer`、`max_rooms_per_peer` 这类判断在两处实现里必然漂移。所以两条路径互斥：
单节点 `RoomService`，跨节点 `RoomRemote`，不做镜像。

**复合键**：`PushRoomMemberProvider::Members(room_id)` 只给房间号、不给租户，而房间必须按租户
隔离。解法是把租户编进 `target_id`：`RoomMemberKey(tenant, room)` = `"{tenant}/{room}"`，Redis
侧键名就是 `sig:room:{tenant}/{room}`。代价是 `room_id` 在 coordinator 眼里不透明；收益是不用
改已经冻结的 push 接口。

**上限是"写入后复查"**：目录是存储不是策略。`RoomRemote::Join` 先写、拿到成员数再判断，超了
立刻 `Leave` 回滚。并发进房时可能瞬时超出上限——跨节点没有全局锁，这是刻意的取舍，写在这里
而不是假装没有。

**踩坑（值得记住）**：`Task<...>` 的协程体在调用方 `co_await` 之后才开始跑，`std::string_view`
实参指向的临时量在**调用语句结束**时就销毁了。第一版把 `Members(std::string_view)` 直接写成
协程，传 `RoomMemberKey(tenant, room)` 这种临时键进来后稳定返回空成员表（单测直接挂）。现在
所有 `Task<...>` 接口的公开层都在调用点立刻拷贝，协程只收 `std::string`（`*Owned` 一层），并各
配一条临时量回归单测。以后写协程接口一律照这个套路。

### L9 第十七片：跨节点 push 为什么走 pub/sub + 兜底，而不是 RPC（v7.22.0）

`PushNodeTransport` 之前只有内存实现，跨节点房间"出不了进程"。这一片用 `ClusterBus`
（`PUBLISH sig:push:{node}`）把它接上，并明确把可靠性拆成三层：

1. **传输层**（`ClusterBusPushTransport`）：只负责"快、能报错、有尺寸上限"。PUBLISH 失败就
   返回错误，让协调器把整批落 `sig:deliver:{node}`。
2. **可靠层**（既有 `PushFallbackStore` + `ReplayFallback` + `PushAckLedger`）：节点重连后
   重放兜底队列，ACK 超时按原 `push_id` 重发。
3. **投递层**（`LocalPushDispatcher`）：背压、丢弃、离线判定——**与本地扇出是同一份代码**，
   所以两条路径的指标口径天然一致。

**为什么单独开 `sig:push:{node}` 频道**：`sig:bus:{node}` 上跑会话 `Envelope`，由
`ClusterBusInbox` 喂 `ClusterRouter`。房间扇出的 `PushDeliver` 批次混进去会被判成坏帧，
或者污染路由收件箱。语义不同的流量各走一条频道。

**为什么不做 RPC**：房间扇出是"一对多、可丢、迟到即无用"的流量，为它维护节点之间的长连接、
心跳、重连与流控，成本远高于收益；而节点间 RPC 迟早要做（迁移、配额），到那时
`PushNodeTransport` 换个实现即可，协调器不用改。

**编解码从严**：一帧一条消息，末尾多余字节判 `UV_EPROTO`。集群里宽松解析意味着"发送方编码
错了却看起来能跑"，等扩容或换节点才炸——这种 bug 的定位成本远高于严格校验带来的那点兼容性。

### L9 第十八片：为什么 `uvppd` 直接装五件、退房要队列化、消费协程要持 self（v7.23.0）

**为什么五个件（dispatcher → transport → coordinator → room_remote → inbox）在 `Create()` 里
一起装**：它们之间有严格顺序与所有权关系——inbox 的 `dispatcher_` 指向 dispatcher，
coordinator 与 room_remote 共用 directory/routes，transport 与 inbox 共用 bus 但频道不同。
把装配摊在 `main.cc` 里，迟早会写出"inbox 早于 dispatcher"或"两个真相"的版本。放进
`Create()` 后，`enable_rooms && remote_rooms` 直接 `UV_EINVAL`，错误暴露在进程启动的第一秒。

**为什么"只发不收"的 `RedisClusterBus` 是合法的**：发布端只需要 `PUBLISH`，不需要
`SUBSCRIBE` 自己的频道。`subscriber` 为空时 `Run`/`RunForever` 一律 `UV_EINVAL`——
一个没有订阅能力的对象不该被当成泵，这是"能力缺失就别给入口"的同一条原则。

**为什么退房要队列化、而不是在 `on_closed` 里 `Spawn`**：连接关闭是同步回调，里面起的协程
会活过 loop 的停止；`co_await SleepFor` 的定时器在 loop 收尾时会复活，而那时 `deque` 所在的
daemon 已经析构。实测症状极具误导性：崩点不在本用例，而在**下一个无关用例**里，信号在
SIGBUS 与 SIGSEGV 之间摇摆，栈停在 `OnAccessClosed` 的 `free`。现在的分工是"同步回调只做
O(1) 入队（有上限，超了丢最老并计 `room_drop_overflow_`），唯一的常驻协程 `ServeRoomDrops()`
负责所有目录写入"，`Stop()` 置关闭标记并等队列排空（受 `shutdown_grace` 约束）。

**为什么消费协程持有 `shared_ptr<UvppdDaemon>`**：只要还有人在 `co_await SleepFor`，这个对象就
不能被析构。持有 `self` 把"忘记 `Stop()`"的后果从"写坏内存"降级为"泄漏一个 daemon"；
正常路径 `Stop()` 会让协程退出并释放引用。同样的道理适用于任何"成员协程 + 定时器"的组合：
**协程的寿命必须有人担保，要么由 `Stop()` 显式终止，要么自己持有所有者。**

**为什么 `sig:push:{node}` 与会话的 `sig:bus:{node}` 必须分频道**（第十七片结论，这里再确认
一次）：`ClusterBusInbox` 会把 `sig:bus` 上的字节当 `Envelope` 解，`PushDeliver` 批次混进去
不是被判坏帧就是污染路由收件箱。两条语义不同的流量，两条频道。

### L9 第十八片附带的 UAF 修复：`AcceptStream` 必须握住 impl（v7.23.0）

`AccessServerImpl::AcceptStream` 的连接协程要跑完整个连接生命周期，期间读 `this->options`
（含 `on_closed` 这个 `std::function`）、`counters`、`table`。而 `AccessServer` 的持有者可以
在任何时刻释放它——ASAN 给出的证据很干净：`on_closed` 被调用时，它所在的堆块已经被
`~AccessServerImpl` 释放（UAF，read of size 8）。

修法只有一条：**长寿命成员协程必须自己握住所属对象**。impl 本来就继承
`enable_shared_from_this`，`AcceptStream` 第一行 `auto self = shared_from_this();` 即可；
外层 `AccessServer::AcceptStream` 同样先把 `impl_` 拷进帧里再 `co_await`。

配套的**生命周期契约**（写进 API-REFERENCE）：`Close()` 只是"请关连接"，不等连接协程收尾；
`Shutdown()`/`Stop()` 才是"等排空"的收尾。因此销毁 server / daemon 之前必须走后者，测试
teardown 也必须 `Stop()` + `Join()`——`LoopThread::Stop()` 从不同步等待 loop 线程退出，
"Stop 完就析构"是一个真实的并发窗口。

### L9 第十九片：`sig:route` 的写侧为什么要独立成层（v7.24.1）

跨节点扇出的每一帧都要回答"这个 peer 在哪个节点"。读侧（`PushRouteResolver`）从第十六片就在
用了，写侧却一直是空的——真集群里 `sig:route:{peer_id}` 永远是 `nil`，扇出于是把每个对端都
计成 offline，第十七/十八片送出去的帧全是"发给一个不存在的地址"。

**三条写语义互不相同**，这是拆成 `PushRouteWriter` 的第一理由：

1. 注册：**无条件覆盖**（`SET ... PX ttl`）。同一 peer 重连、换节点、重复注册，都是这条。
2. 续期：**只有值仍是本节点才刷 TTL**。旧节点的心跳不能替新连接续命，否则一条已经迁走的会话
   会被"续"在错误节点上，直到对方连接超时。
3. 释放：**只有值仍是本节点才删**。断开事件是异步的，旧连接的 `Retract` 追上同一个 peer 的
   新连接是常态；不加 owner 判断，就会删掉刚建立的路由。

后两条都是 CAS，和 `sig:conn` 的 claim/touch/release 同一套理由：并发重连下 get-then-set 必然
撕裂。所以 `RedisPushRouteWriter` 的 `Touch`/`Retract` 是 Lua 脚本（`GET==node` → `PEXPIRE`/`DEL`，
回 1/0），`Put` 才是单条 `SET`。

**为什么 TTL 而不是"以显式清理为准"**：`kill -9` 的节点没人能删自己的键。TTL（默认 60 s）+
周期续期（默认 20 s）保证崩溃残留最多活一个 TTL；`Retract` 只是把窗口压到 0。默认值与
`sig:conn` 的 45 s / 15 s **刻意错开**——同一时刻到期的两套键，会在一次 Redis 抖动里一起失效，
而它们的失效后遗症完全不同（路由失效 = 扇出退化；租约失效 = 会话被接管踢线）。

**为什么 `reclaim` 是对的**：`Touch` 回 false 说明路由现在指着别的节点，但触发这次续期的连接
还活在本节点上。两个节点各有一条活连接时，集群没有"真相"可查，唯一自洽的规则是后写的赢
（客户端重连后会重新注册，旧连接随后超时）。所以 `OnHeartbeat` 立刻 `Put` 抢回并计
`reclaimed`——否则扇出会稳定地飘向已经断掉的那侧，直到 TTL 过期。

**为什么 `Sweep` 必须存在**：空闲连接没有上行包，续期不能只靠"处理包时顺手刷"。`ServeDeferred()`
一条常驻协程做两件事：先清空断开收尾队列（退房 + 删路由），再按 `route_refresh` 到点扫一遍。
合并成一条不是省事——第十八片的教训是"每多一条常驻协程，就多一处忘记 `Stop()` 就在收尾写坏
内存的机会"，而这条协程本身就持有 `shared_ptr<UvppdDaemon>`（忘记 `Stop()` 的代价降级为泄漏）。

**失败口径要区分"写不进去"和"删不掉"**：注册写失败 → 计 `publish_failures` 且**不**进在线集合
（排空对账必须看得见"这条还没写成功"）；续期失败 → 计 `refresh_failures` 但**保留**在线；
释放失败 → 计 `retract_failures` 也**保留**在线。三者都不重试（下个心跳/下一轮扫自然重试），
但 `live()` 必须如实反映残留——`AccessRouteReconciler` 就是靠"仍指向本节点的条数 == 0"来决定
能不能摘掉本节点。

**一个老 bug 顺带修掉**：`OnAccessClosed` 的门原来是 `HasRooms()`（只看 `rooms_` /
`room_remote_`），只配路由不配房间的进程会直接跳过收尾；`connection_peers_` 的 peer 索引也只在
`HandlePacket` 里靠 `connection->peer_id()` 补，而注册帧自己进来时连接还没有 peer（它在会话层
才被赋值）。现在收尾门是"有房间**或**有路由写侧"，索引在 `AfterSessionPacket` 拿到已注册会话时
补一次。

**GCC 11 编译器 bug（值得写进任何新协程代码的检查清单）**：协程里
`co_await X({std::string(peer)})`——把 braced-init 当实参传给被等待的协程——GCC 11.4 报
`internal compiler error: in build_special_member_call, at cp/call.c:10200`，而且报错行落在函数
**右花括号**上，看上去像返回值转换的问题（先怀疑过 `co_return bool` → `Result<bool>`，改了两轮
才发现与返回值无关）。实参落成具名容器即解：`const std::vector<std::string> peers{...};`。

### L9 第二十片：排空的第四条件是集群事实，必须接真端口（v7.24.3）

`AccessDrainConditions` 的四条里，`connections` / `queue_frames` / `queue_bytes` / `ack_pending`
都是本地能看到的事实；只有 `stale_routes`（仍指向本节点的路由条数）是**集群**事实，只能问
`sig:route`。第十九片把写侧做好之后，这条条件仍然是空的——`route_reconciler` 没人注入，
`EvaluateDrainConditions()` 把"没有对账端口"当成"对账通过"。于是"排空完成"只等于"本进程没
连接了"，不等于"别的节点不再把帧扇给我们"。TTL（60 s）就是这段窗口的长度，滚动升级时它对端
来说是"往一个刚下线的节点扇 60 秒"。

接法刻意做成一行：`drain.route_reconciler = [keeper]{ return keeper->live(); }`。
它不查 Redis、不 ping、不重试——`live()` 是 `SessionRouteKeeper` 自己维护的"本进程认为仍写着
的路由集合"，而它只在三种情况下减少：`OnDetached` 按 owner 删成功、`RetractAll()` 成功、
写失败时压根没加进去。换句话说，**对账问的是"我们自己认不认账"，不是"Redis 现在怎么说"**：
后者会把每一次 Redis 抖动都变成排空卡死，前者只在"我们确实还留着键"时卡。

删不掉就必须显式超时，而不是跳过：`Retract` 失败 → `live()` 不归零 → 条件不满足 → 到
`deadline` 判 `timed_out` 并如实报 `remaining.stale_routes`。把"删不掉"当"删掉了"，后果是
滚动升级在路由表还指着本节点时就把节点摘掉，对端扇出静默落到空处——这种失败没有任何报错，
只有丢包。所以这条片子的验收标准不是"排空变快"，而是"排空不会再在错误的前提下宣告成功"。

### L9 第二十一片：注册路径的"一半成功"只能靠一条 Lua 消掉（v7.24.4）

两条独立命令的问题不是"可能失败"，而是"可能只成功一半"，而且**两半都返回成功**。先
`SET sig:route` 再 `EVAL` 认领 `sig:conn` 时，中间那一次 RTT 里集群看到的是"这个 peer 在
node-a，但 node-a 的 `sig:conn` 上没有它"。对端按路由扇过来，本节点找不到连接，扇出被判
offline；反过来先认领后写路由，窗口里对端根本不知道我们存在，出席一律走 offline 兜底。
两种都不是错误，所以两种都不会报警，只是慢慢丢帧。

把它压成一条 Lua 之后，"一半成功"这件事在协议层就不存在了：`KEYS[2]` 的 `SET` 与
`KEYS[1]` 的 `HSET/PEXPIRE` 在同一次脚本执行里。Redis 脚本出错不会回滚已执行的部分，但
`ClaimWithRoute` 拿到错误就把整次认领当失败、不登记 `leased_peer_`，于是上层看到的是"没认领
成功"，而不是"认领了但路由不见了"——这是我们能接受的最坏情况。

两个实现细节值得记住：

1. **keeper 必须在租约之前装配**。合并的前提是把 `sig:route:` 前缀交给 `ConnLease`，而前缀
   来自 `RedisPushRouteWriter::keys()`。第一版把 keeper 放在 `Create()` 末尾，租约装配时
   `session_route_` 还是空的，前缀留空、`route_merged()` 恒为 false——代码能跑、测试全绿、
   合并**静默失效**。这类"装配顺序决定行为"的坑只能靠看装配顺序 + 一条断言挡住，所以
   `FakeRedis` 的用例专门断言"只发了一条命令"。
2. **合并之后 keeper 仍然要知道这条路由存在**。路由是别人的脚本写的，keeper 的在线集合没被
   更新过，`live()` 就会少算——第二十片刚修好的排空对账会立刻重新出现"自称干净、其实有键"。
   所以 `MarkPublished` 只做记账、不发命令，两个职责（写 Redis / 维护在线集合）被显式拆开。

### L9 第二十二片：心跳的两个 CAS 必须同源（v7.24.5）

注册一辈子一次，心跳是每 45 s 一条连接一次。两条独立命令在这里的代价不只是多一次 RTT，
更是**两个结论来自不同时刻**：`sig:conn` 的 CAS 说"这连接还是我的"，`sig:route` 的 CAS
说"路由还是我的"——这两个答案之间隔着一次往返，而接管恰好可以发生在这一次往返里。于是
最常见的一种错法是：连接已被新连接接管（`connection=false`），路由却按"旧一刻的结论"又续了
60 秒，等于替别人的连接续命。

合成一条脚本之后，两者的结论在同一个 Redis 原子执行里产生（`{conn, route}` 一起返回），
上层拿到的是一致快照。这里刻意**不**把两者揉成一个布尔：`connection=false` 与
`route=false` 的含义完全不同——前者说"别管路由了，它归别人"，后者说"我的连接还在，路由
被抢了，抢回来"。合成结论容易写，但会把这两种处置方式糊成一个。

两处刻意的"不合并"：

- `Sweep()` 仍是路由单续。keeper 只有 `peer_id`，为了合并去反查连接表会把安全网变成新的
  依赖；心跳缺席时它本来就只该管路。
- `Retract` 与 `sig:conn` 释放不合并。释放是"按连接"做的（要用连接 id 做 CAS），删路由是
  "按 peer"做的、而且必须先判断"这个 peer 是否已被新连接接管"，两个判定分属不同对象。
  把它们塞进一个脚本，就得在 Lua 里读连接表——那是把进程内的一致性问题挪进 Redis，得不偿失。

### L9 第二十三片：滚动重启这一格证明了什么（v7.24.6）

"滚动升级零感知"这句话可以拆成两条互不蕴含的断言：本节点**排空干净**（不再有别人会扇到的
路由），以及对端**没被打断**（它的连接、房间成员关系、收件箱订阅都不变）。只验证前者会把
"把自己的连接关掉也算升级成功"当成绩；只验证后者则看不见"键还指着旧节点"这种更隐蔽的残留。
用例把两条放在一起断言：排空报告 `emptied && stale_routes == 0`，同时 node-b 的
`connections_active` 与目录成员数在整段里没变过，重启后跨节点扇出仍落到同一 peer 上。

写这一格时踩的坑本身也值得记：首轮失败在建连条件的门上——`WaitForDeliver` 会先等"被观察的
连接已入房"。对 node-b 那条老连接，这个门永远不会自己打开，于是失败看起来完全是"投递丢了"。
两者的可观测表象一模一样（10 s 里没收到帧），所以这类用例里"门"必须显式表达意图，而不是靠
时序巧合。同样的理由，这一片把 on-call 判据写进了 `docs/RUNBOOK-SIGNALING.md`：**先给
"怎么看出它正在悄悄出问题"的指标，再给动作**——这套信令面的多数故障不报错，只丢帧。

### L9 第二十四片：写不进去要降级，读不到要静默（v7.24.7）

`sig:route` 决定"能不能跨节点扇到"，不决定"这条连接还活着吗"。这句话落到两条实现约束上：

1. **写失败只降级，不断会话、也不记账**。`Put` 失败时 keeper 不能把 peer 记进在线集合，
   否则 `live()` 与键就会分叉：排空时本进程以为"我的路由都撤干净了"，而 Redis 里还指着它。
   于是第二十四片把 `live() == 0` 与 `tracked == 0` 和 `connections_active == 1` 一起断言。
   补偿不靠写侧重试队列，靠心跳：未 tracked 的 peer 下一次心跳就会重新 `Put`——这也是把
   `MarkReclaimed` 保留成"唯一会因心跳写路由的路径"的原因。
2. **读不到就静默跳过**。成员所在节点消失时（路由被 TTL 清掉、或猝死节点没机会 `Retract`），
   扇出退化成 offline 并照常回 `Ack`，且 `push_frames_sent` 保持 0：**不许**用目录里的旧节点
   或者"上一次见过的节点"猜一个地址发出去。发错地方会在别人的收件箱里留下一帧无法解释的消息，
   比丢一帧难查得多。

两条都刻意不让发送方看到错误。发送方此刻没有任何可做的动作（重试只会放大故障），
把错误丢回去等于把加速器的抖动升级成业务失败。

### QUIC 只留 ngtcp2：为什么"两个可互换后端"是个负担（v7.24.11）

`QuicBackend` 是一层薄端口，所以"多留一个后端"看起来成本很低。实际不是：

- **两套 TLS 接线**。picoquic 直接吃 picotls，ngtcp2 经 `libngtcp2_crypto_picotls` 吃同一份 picotls。
  共用一个 TLS 库这件事本身就说明二者没有能力差，只是入口不同——于是每次动 TLS（证书回调、
  ALPN、keylog、OpenSSL 升级）都要在两处各改一遍，并各自验证。
- **两套 bug**。横评期间修的两个真 bug 分别是 ngtcp2 不交还流控额度、xquic 超过一个窗口的入队数据
  滞留。这类问题只会在**实际跑起来的那一个**后端上被踩到，另一个长期处于"编译通过、没人跑"的状态，
  等于仓库里养着一份需要同步维护、但没有用户的代码。
- **两个构建路径**。in-tree submodule 与 prebuilt prefix 两条发现路径本来就是两套 CMake 分支，
  乘上两个后端就是四条，其中三条永远不会被 CI 跑到。

决策（`docs/PLAN-SIGNALING.md` 14.8）：留 ngtcp2——CPU 约为 picoquic 的 1/1.74，且拥塞控制可选
Reno/CUBIC/BBR/BBRv2；把 picoquic 后端、它的测试、它的 bench 分支、它的 option 与 submodule 一起删掉。
`QuicBackend` 这层保留，理由不是"为将来换栈留口子"，而是它把 `uvppd`/`QuicDataTransport` 与
ngtcp2 的头文件隔开——换栈是想象，隔离是每天都要用的东西。

一个必须记住的副作用：picotls 此前是通过 picoquic 的 `FetchContent` 进来的，删掉 picoquic 后
它变成 `add_subdirectory(third_party/picotls)`。这条路径只在 `-DUVPP_NGTCP2=ON` 构型下才会被走到，
所以这一片额外用该构型做了一次全量构建与测试，而不是拿默认构型的绿灯当证据。

### QUIC 监听：为什么用 CID 路由，为什么 accept 要等握手（v7.24.12）

`QuicAccessListener` 干三件很小、但每件都容易做错的事。

**一、路由只能靠 CID。** 一条 UDP 数据报落到监听器手里时，能用来找连接的信息只有两个：对端
地址和 DCID。用地址是错的——QUIC 的连接迁移就是要换地址（RFC 9000 §9），按地址粘会把合法迁移
变成"查无此连接"，把连接的整个卖点弄丢。所以表键必须是 CID，而 CID 只能问 ngtcp2：本层自己
生成一个 CID 写进表里，那个 CID 永远不会出现在对端的报文里（对端用的是我们 `scid`，由 ngtcp2
在 `conn_server_new` 时生成）。这就是为什么补了 `local_cids()` 而不是在监听层里造随机字节。

顺带一个全零/短首部的坑：short header 的长度是**本端 CID 的长度**，不是固定的 8。ngtcp2 用
20 字节，所以第一次建连接之前根本没法解析 short header——那一律拒（此时也确实不可能有连接）。

**二、accept 必须等"握手完成 + 对端已开流"，且只交一次。** 上层拿到 stream 就会投协程、开始
读第一个包，而且**不会有第二次交付**来纠正。这里的门是两道而不是一道：

- `ready()`（TLS 1.3 完成）挡"握手还没成"，那时写任何东西都只是排队；
- `stream() != nullptr` 挡"对端还没开口"。QUIC 的流由**对端**开，服务端在收到客户端第一个
  STREAM 帧之前手里是空的——只查 `ready()` 会交出一个 `nullptr`。

信令面本来就由客户端先发 `Hello`，所以这个门正好落在协议自然的那一刻，不需要额外约定。
`stats` 也就顺势分两档：`connections_ready` 说明"握好了"，`connections_accepted` 才是"真交出
去了"，两者之差就是"正在等对端开口"的连接数。

顺带一条判活的教训：实现里最初用 `stream() == nullptr` 表示"连接已关"，于是 `ReapClosed()` 在
握手刚成、对端还没开口时就把连接从路由表里摘掉，之后每条合法报文都"查不到 CID"（现象是
`connections_accepted` 一直是 0、`rejected_unroutable` 一直涨，而握手本身完全正常）。现在后端
暴露 `is_closed()`（就是 `MarkClosed()` 设的那个位），判活只看连接、不看流。

**一点四、拨出来的 QUIC 流自带它的 socket 与连接。** `Ngtcp2Stream` 只持 `Ngtcp2Backend*`，而
信令竞速的 `DialFn` 只能回一个 `shared_ptr<Stream>`——没有位置挂"这条流依赖哪个 socket、哪个
连接"。`DialedQuicStream` 就是那个位置：它把三者绑成一个生命周期，流关 = 连接关 = socket 停收，
端口不漏。反过来说，任何"交出一条依赖别的东西的流"的接口，都得在返回值里带上那件东西，否则
调用方一定会漏。

**一点五、指标用 appender 注入，不让 daemon 认识监听层。** `/metrics` 的文本由 daemon 拼，而
QUIC 的计数在监听层手里，两者的编译开关还不同（`UVPP_NGTCP2` 可关）。所以 daemon 只留一个
`std::function<std::string()>`：`apps/uvppd` 把 `uvppd_quic_*` 的渲染挂上去，关掉 QUIC 的构建里
这个 appender 根本不存在。反向依赖（daemon 里 `#if UVPP_HAS_NGTCP2` 包一个监听层指针）也能跑，
代价是每个没有 QUIC 的构建都带着一个永远为空的接口与一处 `#if`。

**二点五、定时器分两层，缺一层就"握手能成、数据不重传"。** QUIC 的进展不只在"收到报文时"发生：
重传要等 PTO 到期、ACK 要等延迟 ACK 计时、空闲要等 idle timeout。所以 `Create(loop, …)` 把 `loop`
交给每条连接自己的 `Ngtcp2Backend`（它按 `ngtcp2_conn_get_expiry()` arm 一个精确 timer，到点
`handle_expiry` + `Pump`），监听层只保留一个 100 ms 的巡检 timer 做"握手超时"与"连接回收"——
那两件事与某个连接的协议时钟无关，只是人容易忘的簿记。没有 `Loop` 时（单测）这两层都不启动，
行为退化成"调用方 `Pump()` 推进"，与上一片一致。

**三、到顶不挤老连接。** 信令面的老连接往往正在搬房间状态（`room.*` 与 `sig:route` 的一致性
靠它），把它挤掉换一个新连接，等于用一次 DDoS 换一次"看起来还活着"。新 Initial 到顶直接拒，
并记 `rejected_over_cap`，让上层的连接数上限与 ops 的告警对得上。

### L9 第三十片：为什么"两条 dialer 都是真的"还得有一条同场用例（v7.24.18）

`TransportDialers` 一直有 `quic` 与 `tls_tcp` 两个字段，看起来"两个传输都在"。但真实情况是：
竞速的所有单测都注入 mock dialer（因为真 socket 慢、且要证书），于是两个字段里只要有一个是
假的，测试永远是绿的——上一片修的就是 `quic` 分支回 `UV_ENOTSUP` 却全绿这件事。

修完之后还差一步：**验收排序**。`race_ms = t1 + t2` 只有在两条候选都真拨过、真握过手时才是
可比数字；而"QUIC 能赢"这种事，如果只在 QUIC 单独一条候选上验，验的其实是"QUIC 能拨"。
所以第三十片的形状是三条约束同时成立：

1. 两条候选一次交给 `RaceClient`，走**默认** dialer（不注入）；
2. 两条路的延迟差要远大于测量噪声（TLS 侧固定多等 40 ms），否则"谁赢"由 jitter 决定；
3. 断言必须绑住输的那条——它得出现在 `attempts` 里（已完成或被取消），证明它真的参与了。

第三条最容易被漏：只断言"冠军是 quic"时，一个把 TLS 候选直接过滤掉的 bug 也能通过。测试的
价值在于它能不能抓住"我以为在比、其实没比"。

### L9 第三十一片：SIGPIPE 为什么必须由服务端自己忽略（v7.24.19）

写一个"对端已经走掉"的 socket 不是异常，是服务端的日常：客户端放弃握手、浏览器关标签页、
代理掉线。POSIX 的默认处置是**在写入线程里送 `SIGPIPE`**，默认动作是终止进程——于是守护进程
消失得干干净净，退出码 141，日志一个字都没有。

libuv 不做这件事（它按 `MSG_NOSIGNAL` 写，但那只覆盖它自己的写路径，且很多库/插件会直接对
fd 写）。所以网络库的惯例是让应用在启动时显式忽略：Node 在进程初始化里就有一句
`signal(SIGPIPE, SIG_IGN)`。

我们把它做成 `uvpp::IgnoreSigPipe()`，但**故意不在 `Loop::Create` 里自动调用**：这是进程级处置，
库不该在别人 `main()` 之前替它做决定（有人可能自己要装 handler）。落点在
`UvppdDaemon::InstallSignalHandlers()` 的第一步——那里本来就在装 `SIGTERM`，是"我要长期跑"
这句话唯一的集中表述。

这条缺陷的发现方式也值得记：单测全绿、`--transport quic` 连跑 12 轮也全绿，只有"竞速把输掉的
候选取消、客户端关掉 TCP、服务端此时正好在写"这个组合才触发。**能造出这种组合的不是又一个
断言，而是一个反复跑真进程的压测模式。**

### L9 第三十二片：竞速冠军上的场景为什么必须"同一段代码"（v7.24.20）

竞速本身只是个排行榜：它挑出一条连接，然后呢？真正要回答的问题是"挑出来的这条连接能不能
承载业务"。所以第三十二片让冠军继续跑进房/心跳/announce，并且**把 `RunOne` 里注册之后的那段
抽成一个协程**，直连与冠军共用。

复制一份代码实现"冠军也能跑场景"是更快的写法，但它会让两份数字失去可比性：房间扇出的
`delivered`（3 条 announce × 3 个接收者 = 9）只有在两边走同一套发送/解码/结算逻辑时才是同一个
指标。抽出来的成本是一处 `move(link)`，收益是"竞速冠军 vs 直连"的任何对比都成立。

冠军 → `Link` 的转换要一起搬三件事，缺一件就出错：

1. **流**：`result.connection.stream`；
2. **帧格式**：由 `connection.kind` 决定（TLS/TCP 与 QUIC 的长度前缀不同，猜错就是解析错位）；
3. **收尾顺序**：先 `Keepalive::Stop()` 再 `Stream::Close()`——反过来 keepalive 醒来看到已关的
   流，会把"我自己关的"记成一次心跳超时。

对账这一半也不能省：`uvppd_quic_connections_created 4 / closed 4` 才说明"流关 ⇒ 连接与 socket
一起收"在真进程里成立；`room_leaves 0` 而 `room_members 0` 则提醒口径问题——断开清理与显式
退房是两条路，差值不是在线人数。

### L9 第三十三片："最后一个响应"为什么需要一次显式的 `Drain`（v7.24.21）

`Connection::WriteResponse` 的成功语义是"字节进了传输层"，不是"对端收到了"。这不是偷懒：
`TcpStream` / `TlsStream` 都会**攒**（cork）小响应，等下一次读事件或跨过 `kEagerFlushBytes`
一起 `writev`——一次 syscall 换一批小包，在 keep-alive 的请求/响应节拍里几乎总是正收益。

代价是收尾：服务的最后一个响应往往正是最小、最急的那个（503、404、重定向），而它落在攒的
窗口里。此时如果调用方直接结束协程、让 `std::shared_ptr<Stream>` 掉到零，`~TcpStream` 不会
替你做 flush（`Close()` 才会，而且只是 best-effort 的 `uv_try_write`），缓冲连同流一起消失。
客户端看到的现象是"连接建立成功、请求发送成功、零字节回来"——**一个完美的、指错方向的现场**。

`http::Server::ServeConnection` 一直有 `stream->Drain(0)`，所以这条坑只在"自己拿 `Connection`
写响应"的调用方（`apps/uvppd` 的 admin 端点）露头。把它补成 `Connection::Finish()` 的理由是：
契约应该在**拥有 stream 的那一层**表达，而不是每个调用方各自记得调一个传输层方法。

同一片挖出的第二条：`Stop()` 摘掉 SIGTERM 处理器之后没有停 loop。守护进程的"排空完成"与
进程的"退出"是两个决定，`UvppdDaemon` 作为进程外壳默认替应用做第二个（`InstallSignalHandlers(true)`），
但把选择权留在参数上——`Stop()` 自己仍然只排空、不退出，测试与多实例宿主才能自己定时机。
