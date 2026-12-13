# uvpp 设计说明

本文回答三个问题：为什么不用"每个类里塞一个 heap Context"的写法、uvpp 如何保证关闭期的内存安全、以及哪些地方是被有意限制的。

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
