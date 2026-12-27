# 传输热路径：测量、三刀改动，以及真正的瓶颈在哪

本文回答四个问题：热路径现在花在哪、改掉的三刀分别值多少、这台机器的天花板是多少、在这个模型里还剩多少空间。

## 先读这一条：对照组的服务端文件放在哪，比实现差异大一个数量级

本机（overlay 根文件系统）上 nginx 1.18 服务 1024 B 静态文件只有 **1,390 QPS / 每请求约 760 µs**。原因是 nginx 默认不开 `open_file_cache`，每个请求都要 `stat`+`open`+`read`+`close`；这四步在 overlay 上的开销把引擎本身完全淹没。把同一个站点挪到 `/dev/shm/www` 后，同一份配置、同一个 nginx 是 **119,290 QPS**——差 86 倍。

所以：**任何 HTTP 对照都必须确认对照组的文档根在 tmpfs 上**。本文早期与 README 早期引用的「nginx 66,167 QPS、uvpp 175%」是被文件系统污染的结论，真实比值是 **123%**（uvpp 133,425 / nginx 108,224，同窗口交替三轮中位）。

同一条坑对 WS 对照的变体：对照组的业务代码要先抓帧确认它真的在做你以为它在做的事。uWebSockets 的 echo 示例 `ws->send(message, opCode, false)` 的第三个参数是 `compress`，写 `false` 只解压、明文回——这会让压缩组的对照值虚高一倍以上；改成 `true` 后它从 140k 掉到 54k。同理它并不遵守客户端在握手时要求的 `server_no_context_takeover`，抓握手响应即可确认（它只回 `client_no_context_takeover`）。客户端必须支持连续窗口解压才能同时测这两种服务端。

## 方法

`benchmarks/io_path.cc`（目标 `uvpp_bench_io_path`，跟随 `UVPP_BUILD_BENCHMARKS`，默认不构建）。服务端与客户端**分进程、分核**（`taskset -c 0` / `-c 1`），否则在 2 核机器上量到的是客户端自己。

四个指标，只有一个进 CI：

| 指标 | 为什么 | 能不能当门禁 |
| --- | --- | --- |
| QPS / p50 / p99 | 吞吐与尾延迟 | 不能：这台机器 2 核共享，绝对值每次都在飘 |
| **每请求堆分配次数** | 一次请求在堆上留下多少垃圾 | **能**：同一二进制、同一负载下它是常量（实测三次完全相同），与机器噪声无关 |
| 每请求 CPU（`getrusage`，进程内取） | 单 loop 服务器的墙钟是队列，CPU 才说明"是不是到顶了" | 不能当门禁，但它是判断"还能不能更快"的唯一指标 |
| 分配尺寸直方图 + 调用点 | 告诉你"是什么在分配、从哪一行分配" | 诊断用 |

环境：Linux x86_64，2 核，GCC 11.4.0，`-DCMAKE_BUILD_TYPE=Release`（`-O3 -DNDEBUG`），libuv 1.53.0 从源码静态构建，loopback，客户端与服务端同机分核。负载：32 连接 × 2000 请求（64,000 请求），keep-alive；默认一次一往返，`--pipeline N` 改成先发 N 个请求再读 N 个响应（见"天花板"一节——形状比实现更能决定数字）。

## 天花板，以及负载形状比"谁快"更重要

这一节原来写的是"手写 epoll 187k、uvpp 80k、差 2.3×"。那个 187k 是 1 KiB 负载下的一次性实现，和 64 B echo 不同框；更要紧的是它只测了一种形状，而**形状决定了差距的大小**。

所以参考实现重写成 `benchmarks/reference/ref_echo2.c`（约 200 行 C，epoll + 非阻塞 + 每连接读满即写回，协议与 bench 一致：64 B echo），客户端也支持 pipelining，两种形状都能跑。同机、分核、32 连接 × 2000 请求：

| 实现 | pipeline=1 | pipeline=8 | pipeline=32 |
| --- | --- | --- | --- |
| 手写 epoll（C↔C） | 147k | 280k | 297k |
| uvpp（5.7.7） | 104k | **401k** | **529k** |

客户端 user CPU/请求：

| 实现 | pipeline=1 | pipeline=8 | pipeline=32 |
| --- | --- | --- | --- |
| 手写 epoll | 0.90 µs | 0.25 µs | 0.21 µs |
| uvpp | 3.86 µs | 1.26 µs | 0.92 µs |

pipeline=1（一次一往返）下 uvpp 落后 1.4×；pipeline=8 和 32（真实服务端常见的形状：一个连接上同时压着多个请求）下 uvpp **反超**这份朴素实现 1.4–1.8×。后者不说明 uvpp 强过所有 epoll 程序——`ref_echo2` 的客户端每事件一次 `epoll_ctl(MOD)`、读回调里还 `memmove`，它自己也不快——但它说明一件事：**拿 pipeline=1 的数字去论证"库比裸 epoll 慢一倍"，是把负载形状的账记到了库头上。**

## 每请求 2 次取时：这台机器上最贵的一行不在 uvpp 里

pipeline=1 下 uvpp 的 user CPU 是 3.86 µs，其中 2.6 µs 花在 `clock_gettime` 上。三个测量把这件事钉死了：

1. **次数**：`LD_PRELOAD` 一个只计数的 `clock_gettime` 包装，32 / 128 / 256 连接各跑一遍，`CLOCK_MONOTONIC` 调用数除以请求数分别是 **2.03 / 2.02 / 2.02**——与并发无关，恒定两次。
2. **来源**：libuv 的 `uv_run` 每次迭代调两次 `uv__update_time`（`uv__io_poll` 之后一次、迭代末尾一次，见 `src/unix/core.c`）。pipeline=1 时客户端每个 loop 迭代正好处理一个请求，于是两次迭代取时就是两次每请求。
3. **单价与代价**：这台 VM 没有直通 TSC，`clock_gettime(CLOCK_MONOTONIC)` 实测 **1307 ns**（200 万次循环取均值）。2 × 1307 ≈ 2.6 µs，与采样到的比例吻合（`ITIMER_PROF` 里 27.5% 的总 CPU）。
   把时钟换成一个只返回递增计数的假函数（`LD_PRELOAD`，纯上界实验、不可用于生产），客户端 QPS 从 **76k 跳到 284k**，user CPU 3.61 → 1.85 µs。

pipeline=8 时同一个计数降到 **0.27 次/请求**，pipeline=32 是 0.066——因为一个迭代里处理了多个请求，两次取时被摊薄。这就是为什么 pipeline 一开，uvpp 的 user CPU 会从 3.86 µs 掉到 0.92 µs，而"uvpp 慢"的表象同时消失。

uvpp 这一层能做的只有自己别取时（`Loop::Options::timing_metrics`，默认 `kAuto` 已经在慢时钟主机上关掉了 `Op::Arm`/`Op::Complete` 的读数）。libuv 的那两次是库内部的，盖不掉；要盖掉只能换事件后端（自建 epoll / io_uring），那已经是另一个项目。

## 数字

四个阶段，每阶段三遍取中位数，同一台机器、同一会话。前三刀在 5.7.7 一起发布；右三列各自与前一列同机对比，不是与 5.7.1 比：

| 场景 | 起点（5.7.1） | +写快路径 | +注册表/不取时 | +读槽（5.7.7） |
| --- | --- | --- | --- | --- |
| echo 64 B 往返 · QPS | 47.6k | 66.3k | 80k | **84.5k**（−无 bench 取时 **108.7k**） |
| echo 64 B 往返 · p50 | 655 µs | 462 µs | 375 µs | **362 µs** |
| echo 64 B 往返 · 分配/请求 | 24.01 | 19.01 | 14.01 | **10.01** |
| echo 64 B 往返 · 客户端 CPU/请求 | 19.6 µs | — | 10.2 µs | **9.6 µs**（−无 bench 取时 7.3 µs，其中 user 3.9 µs） |
| HTTP 1 KiB keep-alive · QPS | 36.3k | 47.0k | 56.6k | **60.0k** |
| HTTP 1 KiB keep-alive · p50 | 820 µs | 624 µs | 513 µs | **483 µs** |
| HTTP 1 KiB keep-alive · 分配/请求 | 68.01 | 63.01 | 42.01 | **38.01** |

分配数在每一阶段都是**三次完全相同**（24.01 / 19.01 / 14.01 / 10.01 / 68.01 / 63.01 / 42.01 / 38.01），所以它可以当门禁：`--assert-alloc-per-request` 超标即失败。

带延迟测量与不带是两条口径，别混：`--no-latency` 关掉的是**客户端**每请求那两次 `steady_clock`（这台 VM 上一次 1.2 µs），关掉后 echo 从 84.5k 走到 108.7k——那 21k 是基准工具的成本，不是库的成本。同理，"不读时钟"这一刀之前所有 `--no-latency` 数字都被 `EchoDrive` 里那次无条件的 `end = now()` 拖了 1.2 µs，已修。

## 改动一：写不再进池

位置在 `TcpStream::WriteV`：

1. **`Tcp::TryWriteV(span)`** 新增：一次 `uv_try_write`，最多 16 个 iovec，把段直接交给内核。**不建 `uv_write_t` 请求对象、不向 `ByteBufferPool` 租缓冲、不拷贝字节**。`uv_try_write` 不保留指针，所以调用方的生命周期就够——协程局部变量满足这一点。
2. **`TcpStream::WriteV` 先走它**：整段被接收就 `co_return`；只接收一部分就把已写的前缀按"整段 + 段内偏移"切掉，剩下的走原来的"合并进池化缓冲 + 一次 `uv_write`"路径，**不会重复发送**；`UV_EAGAIN` / `UV_ENOSPC` 静默落回慢路径，其它负码原样返回。
3. 原来的合并路径一行没删：段数超过 16、或者 socket 满了的时候照旧工作，`stream.writev_sends_segments_as_one_pooled_write` 继续钉住它（该用例现在用 17 段，刻意越过快路径上限），新增的 `stream.writev_fast_path_skips_the_pool_and_the_request_object` 钉住快路径（断言池子的 `acquired == 0`）。

这就是 nginx 的做法：先 `writev`，短写才缓冲。区别是我们没有"每个连接一个输出链"，缓冲仍然是池化的一次性合并。

## 改动二：注册表不分配，热路径不读时钟

这两件事一起做，因为第一件量完发现**它一个人没用**——这恰好是本文最有用的一条经验。

### 2a 协程注册表：每请求 5 次分配 → 0

`Loop` 把每个 `Task` 帧登记进 `std::unordered_map<void*, CoroutineEntry>`，目的是 loop 拆除时能按父子顺序销毁还挂着的帧。一次 echo 请求会创建若干短命协程（调用方的 Task、`ReadChunk`、`WriteV`、`AwaitWritable`……），于是**一次请求在注册表上留下 5 个堆节点**（HTTP 请求路径是 21 个）——用 `UVPP_BENCH_SITES=1` 数出来的，不是猜的。

改成开地址表（一个 2 的幂的 `std::vector<Slot>`，槽内直接放 `{frame, entry}`，墓碑标记删除，装载因子 0.7 时翻倍）：注册与注销**一次分配都不做**，只有扩容分配，摊薄到可忽略。语义不变（`insert_or_assign` 的返回值、拆除时"先父后子、跳过外部持有的帧"的顺序都没动）。

结果：分配 19.01 → 14.01（HTTP 63.01 → 42.01），**QPS 66.3k → 66.3k，一点没动**。

这条要记住：**在这台机器上，每请求少 5 次 malloc 换不来一个 QPS**。malloc/free 一对约 50–100 ns，5 对是 0.5 µs，而一次请求要 19.6 µs——抓小放大。

### 2b 热路径不读时钟：+17%，这才是那一刀

用 `ITIMER_PROF` + `SIGPROF` 在进程内采样（`UVPP_BENCH_PROF=1`，因为 gprof 看不到 libstdc++/libc），第一份剖面是这样的：

```
 53.85%  linux-vdso.so.1      clock_gettime
 27.22%  libc.so.6            write
  3.94%  libc.so.6            read
  2.37%  libc.so.6            syscall
  1.18%  libc.so.6            epoll_pwait
```

**一半以上的用户态 CPU 在读时钟。** 这台虚拟机没有直通 TSC，`clock_gettime(CLOCK_MONOTONIC)` 单价 **1213 ns**（同一台机器上 `getpid` 是 324 ns）。而 uvpp 每个被 await 的操作读两次时钟（`Op::Arm` 记 `parked_at`，`Op::Complete` 算等待时长），一次请求还有 bench 自己两次、libuv 每轮一次：每次请求 5–7 µs 就这么没了——比这台机器上一次 1 KiB 往返的内核成本还高。

所以度量本身成了最大的开销。改法：

- `Loop::Options::timing_metrics`（`kAuto` / `kOn` / `kOff`，默认 `kAuto`）。`kAuto` 在 `Loop::Create` 时探一次时钟单价（65 次读），**超过 100 ns 就自动关掉**等待时长与任务时长度量；普通 Linux 主机上 `clock_gettime` 是 20–25 ns，默认行为不变。想强制要指标就 `kOn`。
- `Op::Arm` / `Op::Complete` 只在开关打开时才取时；`Loop::Impl::Drain` 的任务时长同理。
- 受影响的只有 `Metrics::wait_p50/p95/p99_ns`、`max_wait_ns`、`max_task_duration_ns`、`long_task_warnings` 在慢时钟主机上变成 0，行为与错误码一概不变。

结果：用户态 12.8 → 6.2 µs（其中 bench 自己的两次取时还占 2.4 µs），echo 66.3k → **80k**，HTTP 47.0k → **56.6k**。

## 改动三：读槽归流所有

`ReadFrom()` 每读一个 chunk 原本要付三次分配：`make_shared<IoSlot<std::string>>`（槽 + 控制块），加上把捕获该 `shared_ptr` 的 lambda 装进 `std::function`——捕获 `shared_ptr` 不是平凡可复制，`std::function` 只能把目标搬到堆上。一条 echo 请求一次读，所以前两次改完剩下 14 次分配里有 4 次是这条路。

改法是让**流自己持有一个槽**：

1. `detail::ReadSlot : Op` 放进 `StreamState`，带 `data` / `status` / `aborted` 与 `Rearm` / `Fail(rc)` / `Cancel()`。`Tcp` / `Pipe` 各加一个 `ReadSlotPtr()` 把它交给 awaiter。
2. 回调只捕获裸指针。8 字节、平凡可复制，`std::function` 直接内联，**不分配**。
3. `data.assign()` 复用上一条 chunk 留下的 capacity：1 KiB 稳态下这条字符串只在第一次读时分配。

为什么槽不能挂在 awaiter 上：awaiter 可能在回调在途时被销毁（取消、帧销毁、close 时 `StreamFailReadWaiters`），槽必须活得比它久。挂在 `StreamState` 上并不引入新假设——`OnRead` 每一次回调本来就要解引用同一个对象。

三条状态转换保证了语义没变：awaiter 析构 `Abandon()`（回调在途就静默丢弃）、取消 `Cancel()`（协程读到 `UV_ECANCELED`）、`ReadStart` 被拒 `Fail(rc)`（awaiter 不挂起，直接观察错误码）。一次流只有一个在途读是 `ReadFrom()` 的既有契约，`uv_read_stop` 返回后 libuv 保证不再回调，所以槽可以被下一条读复用而不会 ABA。

第三方 transport 不受影响：`if constexpr (requires(Stream* s) { s->ReadSlotPtr(); })`，没有这个成员的走原路径，`CallbackTransport` 概念没动。

收益是分配 **14.01 → 10.01**、echo 带延迟测量的 QPS 只 +6%（80k → 84.5k）。这和 2a 同一条规律：**分配数不是这个负载的瓶颈**，一次往返的 10 µs CPU 里 4 次 malloc 值 0.2–0.4 µs。真正把 QPS 推上去的是不读时钟那一刀，而真正还差 1.7× 的地方在下面"分配直方图与调用点"里列的那些结构，尤其是 6 个协程帧。

## 系统调用：已经没有可省的了

`LD_PRELOAD` 拦 libc 数出来的每请求调用次数（客户端，1000 请求）：

```
write=1002  read=1000  epoll_ctl=4  epoll_pwait=450  sendmsg=0  recvmsg=0  futex=0
```

一次请求正好一次 `read`、一次 `write`；`epoll_ctl` 只有每连接一次（libuv 1.53 把 `epoll_ctl` 批量攒到 `epoll_pwait` 前才刷，读的启停并不真的每次下系统调用）；循环迭代 0.45 次/请求。

这条数据推翻了一个原本写在本文里的计划：**"每读完一块就 `ReadStop`/`ReadStart`，一来一回两次 `epoll_ctl`，改成持续读能省一对系统调用"——不成立**，因为 libuv 早就没在付这对调用。持续读 + 溢出缓冲的方案因此没有收益，只剩"空闲连接多驻留一块内存"的代价，不做。

## 分配直方图与调用点

改动后一次 64 B echo 往返在客户端侧是 14 次分配，按尺寸：

```
<= 32 : 4    控制块、小 lambda 的堆载荷
<= 64 : 1    读出的 64 B
<= 128: 3    IoSlot / 请求对象
<= 256: 2    写请求或解析中间体
<= 512: 3    解析缓冲
<= 1024: 1   读缓冲/字符串的一次增长
```

按调用点（`UVPP_BENCH_SITES=1` + `addr2line`）现在的 10 次是：

| 次数 | 调用点 | 归属 |
| --- | --- | --- |
| 6 | `TcpStream::ReadChunk` / `ReadExactly` / `Write` / `AwaitWritable` / `WriteV` 的协程帧 | 每个 `co_await` 一层子协程，帧就是一次分配 |
| 2 | `CancelState::Add`：hook 节点（`make_shared`）+ `hooks` 向量首次扩容 | 每次带 token 的 await 挂一次取消 |
| 1 | `TaskPromiseBase::MakeToken()`：`CancelState` 本体 | 每个 `Task` 一个 |
| 1 | `std::string::_M_mutate`：读出 1 KiB 的那一次增长 | 公开契约要 `Result<std::string>` |

后两行都不该动：`MakeToken` 是每个 `Task` 一次的既有成本，读出的 `std::string` 是 API 的一部分（`ReadFrom()` 返回 `std::string`，move 出去会丢 capacity，copy 就是同一次分配）。

还剩下的结构性空间，按 ROI 排：

- **协程帧池化**：6 个帧大小固定，promise 的 `operator new` 可以按大小档从 per-loop freelist 取，帧销毁归还。这是最大的一块（6 次分配 + 6 次 free），但要在公共头里改 `promise_type::operator new/delete`，且必须证明"帧归还时协程确实结束"，风险仅次于取消内核。
- **取消 hook 改侵入式链表**：hook 节点内嵌进 awaiter，`CancelState` 不再 `vector<shared_ptr<CancelHook>>`，砍 2 次分配。要动 `cancel.h` 内核。
- **写合并（输出链）**：同一 loop 迭代内的多个响应合成一次 `uv_write`，小包密集场景还有 20–40% 空间，但要引入 per-loop 的 pending 队列和 flush 时机。
- **UDP 批处理**：`recvmmsg`/`sendmmsg` + `UDP_SEGMENT`(GSO)/`UDP_GRO` 走 `NativeSocket()` 自取 fd。libuv 不暴露这两个 API，所以这块只能自己做；KCP/QUIC/PCDN 数据面受益最大。
- **io_uring**：libuv 1.53 没有后端。真要碰，正确做法是把 `transport/` 的事件注册抽成可插拔 backend，而不是重写传输；收益在 >100k 连接与小包密集场景。

还有一个不上不下但要写下来的观察：一个空 `Task`（`co_await` 一层嵌套）在这台机器上是 **75 ns**（`--mode task-cost`）。协程机制本身不是瓶颈，5 层嵌套也就 0.4 µs——所以"协程慢"这种说法在这里是错的，慢的是围绕它的取时、分配与取消状态。

## 吞吐的上限在哪里：负载批量决定一切

前面所有"每请求 2 次取时""每请求 1.5 次系统调用"的结论，都建立在 pipeline=8 这个形状上。把批量放大，结论会变：**pipeline=8 时测到的是客户端的极限，不是库的极限。**

两个客户端开关就是为此加的：`--coalesce` 让整批请求一次写出去，`--bulk-read` 让整批响应用一次 `ReadExactly` 收完。前者省掉服务端的多次读，后者省掉客户端自己的逐请求协程恢复。

**只改客户端、服务端一行不动：**

| 连接数 | pipeline | 客户端模式 | QPS | 客户端 cpu/请求 | 服务端 CPU 利用率 |
|---|---|---|---|---|---|
| 32 | 1 | 逐请求读写 | 169,000 | 4.13 µs | — |
| 32 | 8 | 逐请求写 | 1,020,000 | 0.73 µs | — |
| 32 | 64 | coalesce | 2,832,000 | 0.30 µs | — |
| 64 | 128 | coalesce | 3,098,000 | 0.29 µs | — |
| 64 | 64 | coalesce + bulk-read | 5,082,133 | 0.17 µs | 41% |
| 64 | 128 | coalesce + bulk-read | **6,360,924** | 0.14 µs | **35%** |
| 64 | 256 | coalesce + bulk-read | 6,132,885 | 0.15 µs | 31% |

**同一个服务端，从 169k 到 6.36M，37 倍，全部来自客户端负载形状。**

**服务端每请求的 CPU 成本随批量摊薄到 56 ns**（`/proc/<pid>/schedstat` 差值 ÷ 请求数），而峰值点上它只用了 35% 的单核——**这台 2 核机器上仍然没有把服务端压满**。

**同形状对比参考实现（同一个 coalesce + bulk-read 客户端）：**

| | QPS | 服务端利用率 | 服务端 ns/请求 |
|---|---|---|---|
| uvpp, p64 | **5,082,133** | 41% | **80** |
| 参考实现, p64 | 887,029 | 54% | 612 |
| uvpp, p128 | **6,360,924** | 35% | **56** |
| 参考实现, p128 | 917,279 | 55% | 600 |

- 吞吐 **5.7× / 6.9×**；服务端每请求 CPU **7.7× / 10.7×**。
- 参考实现的 QPS 几乎不随批量上升（887k → 917k）：它的 `read` 卡在 0.25/请求、`epoll_ctl` 卡在 0.25/请求，这两个都不随 pipeline 摊薄，所以它的天花板由 syscall 次数固定住了。
- uvpp 的 `read`/`write` 精确等于 `1/pipeline`（pipeline=64 时 0.016），`epoll_ctl` 为 0，所以批量越大越省。

**注意倍数随形状剧烈变化**：pipeline=8 时只有 1.19×，pipeline=128 时 6.9×。**1.19× 那个数字衡量的是"两个客户端一样快时的差距"，6.9× 衡量的是"服务端本身差多少"。** 对外引用必须连带形状一起说。

## HTTP 层：吞吐与每请求 CPU 都超过 nginx

裸 echo 测的是 socket 层。真实服务走 HTTP，这一层受协议约束，量级完全不同，必须单独测。

**先说结论：**

- **多连接（吞吐，conns=32、1 KB）：uvpp 是 nginx 的 110.6%，每请求 CPU 低 6.6%。** 82,977 QPS / 8,792 ns 对 75,008 / 9,417 ns。
- **单连接（纯延迟）：uvpp 超过 nginx。** 25,193 QPS / p50 36.7 µs / p99 67.1 µs，nginx 20,058 / 39.1 µs / 107.1 µs。
- 这个反超是三轮改动叠出来的：先去掉 `Response` 的三次深拷贝（97.1%），再把请求行与头行的协程内联（106.2%），最后停掉默认配置下没人读的每请求拷贝（110.6%）。
- **没有再剩"已知但没修"的差距**；继续往下走要靠小协程特化这类结构性改造，收益不再是两位数百分比。

### 旧结论里的"CPU 更低"是错的

上一版这里写着"uvpp 吞吐是 nginx 的 91%，每请求 CPU 低 8%"。吞吐没错，**CPU 那句错了**：10.10 µs vs 10.95 µs 是读**整机** CPU 除以请求数，同机跑的客户端也在里面，把"服务端更贵"这点盖住了。把服务端进程单独拎出来读 `schedstat`，结论反过来：

| conns=32、1 KB、四轮交替 | QPS（中位） | 服务端 util | 每请求 CPU |
|---|---|---|---|
| nginx 1.18（静态文件、sendfile） | **77,171** | 72% | **9,266 ns** |
| uvpp `--mode server`（改造前） | 67,418 | 75% | **10,772 ns** |

uvpp 每请求多烧 **1.5 µs 用户态 CPU**，util 更高（75% vs 72%）吞吐却更低——CPU 花在了不产生吞吐的地方。

### 1.5 µs 花在哪：`Response` 被深拷贝三次

一条响应走 `RequestContext::Respond` → `Connection::WriteResponse` → `Connection::PrepareResponseHead`，**每一层都写了一遍 `Response 副本 = 原头`**。`Response` 里的 `Headers` 是 `vector<Header>`，`Header` 是两个 `std::string`，所以每次拷贝都要重新分配一个 vector，再按字段数各分配两个字符串。1 KB 响应的 bench 上就是 3 次深拷贝。

修法是让这条链**一次拷贝都不做**：新增 `ResponseHeadPlan` 描述"还要追加哪几行"（`Content-Length`、`Transfer-Encoding`、`Connection`、`Server`、`Keep-Alive`），`SerializeResponseHeadInto` 直接读调用方的头、序列化进 per-connection 复用的缓冲；`PlanResponseHead` 只读地算 plan 并设置写模式。`Server` / `Keep-Alive` 两行来自服务端配置，改走 `ResponseExtras` 重载，不再为了插两行拷一整份头。

**结果（同一轮四轮交替，取中位）：**

| | QPS | 服务端 util | 每请求 CPU |
|---|---|---|---|
| nginx | 77,171 | 72% | 9,266 ns |
| uvpp（改造后） | **74,963** | 73% | **9,792 ns** |

从 **91.1% → 97.1%**，每请求 CPU 差距从 **+16.3% → +5.7%**。

### 反超的那一刀：请求行与头行不再各起一个协程

上一版把 5.7% 的差距归因到"每请求 8–10 个协程帧"，并列出两条收窄路径。第一条已经做了。

`ReadHeaderBlock` 原来对**每个 header** 都：

1. 在循环里新建一个 `std::string line`（空串，`assign` 时分配）；
2. `co_await ReadLine(...)`，那是一个独立协程，一个帧；
3. `ReadLine` 里面若缓冲没有完整行，再 `co_await Fill(...)`，又一个帧。

一个 1 KB 请求带 4–6 个字段，就是 6–7 个帧加同样多的分配，全部花在"从缓冲里切一行"这件事上。

改法是把这件事从协程降级成普通函数：新增 `TryTakeLine`，缓冲里有完整行就直接切出来返回 `true`，没有才由调用方 `co_await Fill` 后重试。头块整个共用一块行缓冲；请求行同理。同时把 EOF 语义显式写进循环——**连接在还没开始一行时关闭是正常 keep-alive 结束（`UV_EOF`），在半个行里有数据时关闭是头截断（`UV_EPROTO`）**，与原实现一致。

另外 `Headers::Reserve` 按 `max_headers`（上限 8）一次预留 `entries_`，替掉 1-2-4-8 的重分配阶梯。

**结果（同一轮四轮交替，取中位）：**

| | QPS | 服务端 util | 每请求 CPU |
|---|---|---|---|
| nginx | 75,180 | 71–72% | 9,410 ns |
| uvpp（5.8.9） | **79,845** | 73–74% | **9,199 ns** |

吞吐 **106.2%**，每请求 CPU **低 2.2%**。从 5.8.6 的 9,792 ns 降到 9,199 ns，**−6.1%**。

### 再降一档：三处"没人读的拷贝"

协程帧内联之后最值钱的已经不是抽象本身，而是**每条请求都做、但默认配置下结果被丢掉**的活。三处：

1. **访问记录**。`AccessScope` 给每条请求构造 `AccessRecord`，复制 `peer` / `method` / `target` 三个字符串；`EmitAccess` 随后在 `log_requests == false` 且没装 `access_log` 回调时，把这三份拷贝直接丢掉。改成持 `string_view`，只在真有 sink 时装。计数（`responses_2xx` 等）不看字符串，所以拆成 `CountAccess`（永远跑）与 `LogAccess`（要字符串）。
2. **Host 校验**。`GetAll("Host")` 每条请求分配一个 `vector<std::string>` 并复制值，只为回答"是不是恰好一个、格式对不对"。加 `Headers::Count`（只比较、不分配），调用点换成 `Count` + `Get`。
3. **请求目标**。`SplitTarget` 把 `request.target` 切成两个新 `std::string`；`RequestContext::path_` / `query_` 也是 `std::string`。两者都改成 `string_view`——指向调用方本来就持有的 target，而 `path()` 本来就返回 view。顺带把 `EndBody` 的 kLength 分支（长度校验 + 状态复位，没有挂起点）内联进 `WriteResponse`。

| | QPS | 服务端 util | 每请求 CPU |
|---|---|---|---|
| nginx | 75,008 | 70–72% | 9,417 ns |
| uvpp（5.9.0） | **82,977** | 73–74% | **8,792 ns** |

吞吐 **110.6%**，每请求 CPU **低 6.6%**。从 5.8.6 的 9,792 ns 累计 **−10.2%**，QPS 从 74,963 到 82,977（**+10.7%**）。

**读这张表要注意两件事。** 一是 nginx 这一轮是 9,410 ns，5.8.6 那节写的是 9,266 ns——**跨时间数字不可比**，只有同一窗口内的交替 A/B 才有意义，所以两个结论要各自和它当轮的 nginx 比。二是 nginx 的响应头比 uvpp 长（带 `Date`、`Last-Modified`、`ETag`），它每请求要多格式化一次时间；这是两者的真实差异，不是测量偏差，但要引用就得一起说。

### 还没做的：小协程特化

剩下仍各自成帧的是 `ReadRequest`、`ReadHeaderBlock`、`Fill`、`Respond`、`WriteResponse`、`WriteResponseHead`，每帧约 25 ns，全部收掉也就是 3–4% 的量级。要再往下只有给 `Task` 做无堆分配的小协程特化（帧内联进调用方），属于结构性改造。

**到 110.6% 之后，继续压每请求 CPU 的边际收益已经明显变小**：三轮改动的收益是 +5.7%、+6.2%、+4.4% 的带宽口径，且后两轮都依赖"先把每请求固定成本数清楚"。再往下如果还要有两位数，得换方向——比如把 `writev` 的 head+body 合并成一次 `sendmsg` 配 `MSG_ZEROCOPY`，或者对静态资源走 `sendfile`（见下一节，大 body 上已经有 2 倍级优势）。

**为什么 HTTP 只有 75k 而裸 echo 有 6.36M**：HTTP/1.1 每请求必须 1 次 write + 1 次 read，无法批量化；裸 echo 在 pipeline=128 时每请求只有 0.016 次 syscall。**84 倍的差距是协议给的，不是实现给的。**

**测 HTTP 必须处理 `Connection: close`。** nginx 默认 `keepalive_requests 100`，连接跑满 100 个请求就关闭。不重连的客户端会在第 101 个请求上失败，如果把失败当结束、又按名义请求数算 QPS，会得到虚高 5 倍的假数字（这个坑本项目踩过）。bench 的 `Drive` 每轮检查 `Connection::keep_alive()`，为 false 就重连。

**复现（nginx 最小配置）：**

```nginx
worker_processes 1;
error_log /tmp/nginx_err.log warn;
events { worker_connections 1024; use epoll; }
http {
  access_log off;
  sendfile on;
  tcp_nopush on;
  default_type text/plain;
  server { listen 21501 backlog=512; location / { root /tmp/www; } }
}
```

```bash
head -c 1024 /dev/zero | tr '\0' 'x' > /tmp/www/index.html
taskset -c 0 nginx -c /tmp/nginx.conf -p /tmp/
taskset -c 1 ./build/uvpp_bench_io_path --mode client --port 21501 \
        --conns 32 --requests 600 --no-latency
```

## 文件发送：`sendfile` 在 64 KB 以上稳定胜出

静态文件响应的自然写法是把文件读进用户缓冲再 `writev` 出去，那是两次拷贝。
Linux 的 `sendfile(2)` 让内核把文件页直接挂到 socket 缓冲上，用户态一次拷贝都
不做。uvpp 的 `TcpStream::SendFile` 就是这条路，不是 `Fs::SendFile`。

**先说被否掉的那条路。** `uv_fs_sendfile` 走 libuv 的线程池：一次调用要在事件
循环线程和池线程之间往返两趟（提交 + 完成回调），这台机器上是 4–5 µs。64 KB
响应本身只要 1.2 µs，所以线程池的往返把零拷贝省下的那点拷贝开销全吃掉还有
剩余——实测所有尺寸都输给 `writev`（1 KB 82,143 对 136,441 QPS，64 KB 5.2 对
19.4 GB/s）。`Fs::SendFile` 只能用于文件到文件，不要拿它做 socket 输出。

**原生 `sendfile(2)` 的形状。** 非阻塞 socket 上 `sendfile` 会返回 `EAGAIN`，
这时把当前任务挂在 socket 的可写事件上，可写了再重试；`EINTR` 重试；
`moved == 0` 表示文件在读满请求长度前就结束了。整个路径没有第二个线程，也没有
一次用户态拷贝。

**同形状对比。** 两个模式发同样的请求、回同样多的字节，区别只在字节从哪来：
`echo-buffer` 从进程内的一块用户内存 `writev` 出去，`echo-file` 从文件
`sendfile` 出去。客户端用 `--request-size 64` 只发 64 字节、读满整个响应，也就是
静态文件服务器的真实形状。

| 响应大小 | `writev`（echo-buffer） | `sendfile`（echo-file） | 差异 |
| --- | --- | --- | --- |
| 1 KB | 145,847 QPS / 41 MB/s / util 71% | 144,965 QPS / 41 MB/s / util 70% | 持平 |
| 64 KB | 55,103 QPS / 20.6 GB/s / util 55% | 64,374 QPS / **27.2 GB/s** / util 48% | QPS +17%，带宽 +32% |
| 256 KB | 19,599 QPS / 39.1 GB/s / util 51% | 25,679 QPS / **63.6 GB/s** / util 38% | QPS +31%，带宽 +63% |
| 1 MB | 4,156 QPS / 28.8 GB/s / util 53% | 5,190 QPS / **43.0 GB/s** / util 29% | QPS +25%，带宽 +49% |

**怎么读这张表。** 1 KB 持平是应该的：这个尺寸下拷 1 KB 和发一次
`sendfile` 的系统调用成本相当，零拷贝没有可省的。从 64 KB 起拷贝成本开始压过
调用成本，`sendfile` 稳步拉开，并且服务端 CPU 占用明显更低（1 MB 时 29% 对
53%）——省下来的就是那次用户态拷贝和随之而来的缓存污染。倍数随尺寸单调上升
到 256 KB 后回落到 1 MB，因为 1 MB 已经撞到 socket 缓冲深度，瓶颈从 CPU 转到
了链路。**引用时必须带尺寸**。

**一个坑：双向死锁。** 最初用等尺寸的请求和响应（客户端发 256 KB 再等 256 KB
回来）测 256 KB 和 1 MB，两端都报 `EPIPE`。原因不在 `sendfile`，而在形状：
两边同时往一个方向写满对方没读的缓冲，握手就卡死了。服务端在 `sendfile` 之前
还没把请求读干净。换成 `--request-size 64` 之后一切正常，这也正是真实文件服务
器的形状——请求很小，响应很大。

复现：

```bash
# 内存基线
taskset -c 0 ./build/uvpp_bench_io_path --mode echo-buffer --port 18300 --body 262144 &
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18300 \
        --conns 4 --requests 512 --body 262144 --request-size 64 --no-latency

# sendfile
taskset -c 0 ./build/uvpp_bench_io_path --mode echo-file --port 18301 \
        --file /tmp/www/big.bin --body 262144 &
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18301 \
        --conns 4 --requests 512 --body 262144 --request-size 64 --no-latency
```

## 三条发送路径，各自的适用区间

响应字节可以从三个地方出去，实测的赢家随大小反转，所以库按大小选路而不是固定一条。

| 场景 | 路径 | 依据 |
| --- | --- | --- |
| 内存 body ≤ 16 KB | head + body 一次 `writev`（`uv_try_write` 直传 iovec） | 一次 syscall，拷贝 16 KB 以内比第二次 syscall 便宜 |
| 内存 body > 16 KB | 同上（仍是单次 `writev`，短写才转缓冲） | `MSG_ZEROCOPY` 在大 body 上反而更慢，见下 |
| 文件 body ≤ 16 KB | `pread` 进缓冲后合并成一次 `writev` | 见「交叉点」 |
| 文件 body > 16 KB | `sendfile(2)` | 见「交叉点」 |
| TLS / 管道 | `pread` + `Write`（`Stream::SendFile` 的基类实现） | 没有内核零拷贝路径，正确性优先 |

### 交叉点：20 KiB，而且这个数曾经测错过

HTTP 层比裸 socket 多一次 head 写入，所以 `sendfile` 起步更晚。

**先说一次测错的过程，因为它是个通用的坑。** 第一版结论写的是"交叉点在 16 KB 与 32 KB 之间"，依据是一张 4/8/16/32/64 KB 的表。问题在于那张表是拿 `--mode server-file` 跑的，而 `server-file` 内部在阈值以下会退回内存路径——**测量工具被自己的阈值限住了**：16384 那一点两列都是内存，16896 那一点才真的 `sendfile`，于是曲线在 16 KB 上方出现一个 15 个百分点的"悬崖"。那是阈值，不是性能。

修法是让阈值可配置（`ServerOptions::sendfile_min_bytes`），bench 加 `--min-sendfile 0` 强制全走 `sendfile`，再重测。真正的曲线（同窗口交替、三轮、文件预热）：

| 响应大小 | 内存 body | `sendfile` | 比值 | 备注 |
| --- | --- | --- | --- | --- |
| 4 KB | 42,065 | 39,287 | 93% | 噪声内 |
| 8 KB | 39,528 | 38,989 | 99% | 噪声内 |
| 16 KB | 39,143 | 39,897 | 96% | **内存侧三轮 36.5k–50.8k（±20%）** |
| **20 KB** | 35,673 | 39,291 | **110%** | 两侧都只有 ±1% |
| 24 KB | 31,801 | 38,675 | **122%** | |
| 32 KB | 27,181 | 37,506 | **138%** | |

**16 KiB 以下没有可用的结论**，不是"内存赢"，是**测不准**：内存路径自己在 16 KiB 上的 QPS 就在 36.5k 与 50.8k 之间摆，`sendfile` 落在 93%–103% 之间乱走。20 KiB 是第一个两侧都能重复（±1%）且 `sendfile` 明确领先的点，所以阈值定在 20 KiB，比较用严格小于——阈值那一点本身走 `sendfile`。

**取路已经单独验证过**，不靠 QPS 猜：`LD_PRELOAD` 挂一个 `sendfile` 计数器，16,384 字节的响应打 0 次 `sendfile`（确实走内存），20,480 字节打 52,000 次（确实走 `sendfile`）。

**这个阈值跟着文件系统走。** 同一份代码在 overlayfs 上量出上表；页面缓存是否命中、底层是不是网络文件系统都会挪动它。所以它是 `ServerOptions` 字段而不是常量，部署时按自己的存储调。

**两个此前也测错的数字，一并纠正：**

- 256 KB 上 `sendfile` 一度掉到内存路径的 21%，看着像实现问题。复测是 **page cache 冷**：`--mode server` 的 body 常驻内存，`--mode server-file` 每次要从文件读，两个模式先后跑时页面刚被挤出。预热后 256 KB 是 737 对 753、1 MB 是 147 对 146，持平。
### 每请求三处白付的成本（v5.9.3）

对 nginx 从 110.6% 到 **150%**（同窗口交替五轮取中位）。三处都不做任何有用的事：

1. **两次取时，没人读结果。** `AccessScope` 构造取一次 `steady_clock::now()`、`Finish()` 再取一次算 `AccessRecord::duration`。这个字段只有两个消费者：`log_requests` 的日志行和 `access_log` 回调——`CountAccess` 只看状态码分类、错误标记、body 字节数。两个开关默认关，于是每个不打日志的部署都在为没人读的字段付两次 `clock_gettime`。本机 `CLOCK_MONOTONIC` 单次 1,240 ns（无 vDSO 快路径），两次 = 2.5 µs，占 8.8 µs 预算的 28%。`Server::TimingWanted()` 现在关掉它；装日志的部署照旧拿时长。
2. **每请求重建 `Deadline`。** 一次 `CancelSource` 分配 + `uv_timer_init` + `uv_timer_start` + `uv_close`，下一个请求前全丢，而那个超时几乎从不触发。改成连接级建一次、`Deadline::Reset()` 复用（配套 `CancelState::Reset()`，`cancelled` 最后以 release 清，读到未取消的人看不到上一轮的残留原因）。**前提是上一轮操作已完全结束**——keep-alive 顺序处理满足，注释里写明了这个契约。
3. **请求行每请求一个 `std::string`。** "GET /path HTTP/1.1" 超过 15 字节 SSO 上限，于是每请求一次 malloc + free，只为放一百来字节，而解析完立刻变成两个 `string_view`。改用连接级缓冲，和 header 块一致。

逐项：110.6% → 144.9%（取时）→ 154.9%（Deadline）→ 150.3%（行缓冲，噪声内）。

**idle 定时器复用后已不是成本**：`--idle-timeout-ms 0` 把整个 deadline 关掉只换来 0.7%。

**剩下最大的一块是结构性的：读槽每请求两次 `epoll_ctl`。**

读槽每次 `co_await` 结束都 `ReadStop`，下一次 `ReadFrom` 再 `ReadStart`——**每请求两次 `epoll_ctl`**（DEL + ADD），各约 400–600 ns。nginx 用 edge-triggered 一直 armed，每请求零次。这是 6–9%。

**做成了（v5.10.1）。** 读在两次 `ReadFrom` 之间保持注册，`ReadSlot` 从「一块」变成**有界多块队列**（深度 4）。对 nginx 的中位比值约 **175%**（三组七/五轮：161%、197%、175%，uvpp 侧方差仍大，只认中位）。

**第一次尝试为什么失败，以及这一版差在哪。**

第一版是单块槽 + 「已有未取块就停读、直接丢弃新块」。`high_watermark` 与 `drain` 两个写队列测试死锁。根因不是抽象的「规则冲突」，是**丢块**：`data` 指向 libuv 的读缓冲区，下一次分配会复用，所以回调一旦「拒收」，那块字节就永久消失——而 `OnRead` 已经从内核读走了，TCP 不会再送一遍。慢读者每两块丢一块，`got` 永远够不到总数。

这版的原则是**绝不拒收**：

```
回调：先 queued.push(块)；然后 才 判断 queued() >= depth → uv_read_stop
```

停读是「暂不继续拉」，不是「把已经拉到的扔掉」。内核接收缓冲区随之填满，TCP 收缩通告窗口——这才是背压。

配套三处必须同步，否则是悬垂或重放：

- **`abandoned()` 不能当闸门。** 它在持续 armed 下把「无人等且无数据」这个**正常空闲**判成「无人认领」。改判 `aborted` 与队列状态。
- **取消路径清干净。** `Cancel()` 会顺手置 `completed`，所以所有出口都清 `aborted`/`status`/队列，否则同一条连接的下一次读会消费残留块并重报 ECANCELED。
- **回调只能停裸 `uv_stream_t*`。** 关闭时 `StreamFailReadWaiters -> callback` 可能在 frame 死后触发，碰 `Stream` 包装是 UAF；`uv_stream` 在 `StreamReadStop` 和 `StreamFailReadWaiters` 里都要清空。

**RSS 不受影响**：队列存的是实际到达的字节（一块一个 `std::string`），`OnAlloc` 仍只在有数据时才分配，空闲连接依旧零读缓冲。

三条更早的改动（取时、`Deadline`、行缓冲）都是纯粹的删减，语义不变——它们能当天落地，这一条不行。

- 但 700 级 QPS 说明**bench 的 HTTP client 在大响应上自己就是瓶颈**（`cpu/request` 775 µs、每请求 113 次缺页），所以 HTTP 层 256 KB 以上的对比**仍然不可用**——测到的是客户端。`curl` 验证过 1 MB 响应字节精确、keep-alive 正常，服务端侧没问题；要拿大响应的 HTTP 数字得换 `wrk` 之类的工具。

### `MSG_ZEROCOPY`：CPU 省下来了，吞吐没有

直觉上把 body 直接 pin 住交给内核发送应该更好。实测三种发送路径（同形状，`--send-mode`）：

| 响应大小 | vectored（`uv_try_write`） | `sendmsg` | `sendmsg` + `MSG_ZEROCOPY` |
| --- | --- | --- | --- |
| 64 KB | 11.1 GB/s / util 60% | 11.6 / 60% | 9.7 GB/s / util **37%** |
| 256 KB | 22.7 / 58% | 21.9 / 56% | 19.7 / **26%** |
| 1 MB | 17.0 / 60% | 20.0 / 61% | 11.5 / **24%** |

**ZC 的服务端 CPU 占用确实砍了一半**（60% → 24–37%），证明内核真的不再做那次拷贝。**但吞吐每个尺寸都降 10–20%。** 原因是它换来的两样东西都不便宜：完成通知要走 error queue，每条消息都要 `recvmsg(MSG_ERRQUEUE)` 排空（不排空就会 `ENOBUFS` 退回普通发送），以及页 pinning 本身。对 loopback 上一份刚写过就已经在缓存里的 64 KB 来说，那次拷贝比这套机制便宜。

`sendmsg` 与 `vectored` 在噪声内持平（1 MB 那次 20.0 vs 17.0 是唯一超出噪声的，重复测量后不稳定），说明 libuv 的 `uv_try_write` 包装层可以忽略——**没有必要为了绕开 libuv 而自己发 `sendmsg`**。

结论：ZC 记录在案但不集成。它的适用面是"发送端 CPU 是瓶颈、且愿意用吞吐换 CPU"的场景，不是这里。

## 限制（读数字前必须知道）

- 客户端与服务端同机、同 loopback、无 netem、无公网 CDN：**绝对 QPS 不可跨机比较**，只能同机前后对比。历史审计（`docs/HTTP-WS-TLS-AUDIT-FINAL.md`）里 15,503 QPS vs nginx 9,792 是另一套负载（1 KiB 响应、单进程模型），两者不要混着念。
- 参考实现（`ref_echo2`）是同一台机器上的实测值，不是"理论上限"；换机器数字会变，但同形状的比值可比。**必须连同 pipeline 一起念**：pipeline=1 时 uvpp 落后 1.4×，pipeline≥8 时反超 1.4–1.8×。
- 未测：TLS、100k idle 连接、Windows/macOS、多 loop（`LoopPool`）横向扩展。
- `--assert-alloc-per-request` 只统计客户端侧（服务端在另一个进程），所以它衡量的是"每请求在客户端堆上留下多少垃圾"，不是全链路总量。
- 慢时钟主机上默认关掉了等待/任务时长度量：这是**有意的取舍**，不是漏了。要指标就 `Loop::Options::timing_metrics = kOn`，代价写在上面的剖面里。

## 复现

```bash
git clone https://github.com/greatdiviner/uvpp && cd uvpp
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DUVPP_BUILD_BENCHMARKS=ON -DUVPP_BUILD_TESTS=OFF
cmake --build build --target uvpp_bench_io_path

# 两个进程，两个核
taskset -c 0 ./build/uvpp_bench_io_path --mode echo-server --port 18100 &
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18100 --conns 32 --requests 2000

taskset -c 0 ./build/uvpp_bench_io_path --mode server --port 18101 --body 1024 &
taskset -c 1 ./build/uvpp_bench_io_path --mode client --port 18101 --conns 32 --requests 2000

# 吞吐形状：先发 8 个再读 8 个
./build/uvpp_bench_io_path --mode echo-client --port 18190 --conns 32 --requests 2000 \
    --no-latency --pipeline 8

# 整批写 + 整批读：把客户端自身成本压到最低，才看得到服务端上限
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18100 --conns 64 \
        --requests 2000 --pipeline 128 --no-latency --coalesce --bulk-read

# 同形状的裸 epoll 对照
gcc -O2 -o ref_echo2 benchmarks/reference/ref_echo2.c
taskset -c 0 ./ref_echo2 server 18191 &
taskset -c 1 ./ref_echo2 client 18191 32 2000 8

# 库自身成本（不读客户端时钟）
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18100 --conns 32 --requests 2000 --no-latency

# 诊断：分配从哪一行来 / CPU 花在哪个函数
UVPP_BENCH_SITES=1 ./build/uvpp_bench_io_path --mode echo-client --port 18100 --conns 8 --requests 500
UVPP_BENCH_PROF=1  ./build/uvpp_bench_io_path --mode echo-client --port 18100 --conns 8 --requests 4000

# 协程机制本身的成本
./build/uvpp_bench_io_path --mode task-cost --tasks 200000

# CI 用的确定性门禁
taskset -c 1 ./build/uvpp_bench_io_path --mode echo-client --port 18100 \
        --conns 8 --requests 500 --assert-alloc-per-request 15
```

### 剩余空间的上界：三个测量

**一、框架不是瓶颈。** 同 echo 场景交替五轮：uvpp `echo-buffer` 中位 **220,517**，手写 epoll 的 `ref64` 中位 **134,375** → **164%**。手工 epoll 更低，因为它没有 uvpp 的读写批处理与零拷贝快路径。

**二、单核已饱和。** body 1024、每连接 20000 请求，连接数 1 / 4 / 16 / 32 / 64 / 128 对应 17,977 / **112,519** / 106,532 / 109,324 / 106,088 / 116,601。**4 个连接就到平台**，再加连接不涨。

**三、syscall 层没有免费午餐。** 每请求约 6,300 ns，两次进内核约 3,000 ns。io_uring 批量提交这一条早已实测（`io-uring-bench/`、`IO_URING_EVALUATION.md`）：socket 峰值 1.23 倍、**中位 0.95 倍**，2 vCPU 也装不下 SQPOLL 的轮询核不。所以"换 io_uring 再上 30%"是错的。

**用户态还剩 2–3%**：`Headers` 每请求一次 512 B vector 分配（~80 ns）、`buffer.erase(0,n)` 约 9 次（~50 ns）、响应头约 20 次 `+=`（~40 ns）。**而样本方差是 ±20%**，做了也测不出来；且 `Headers::entries()` 对外返回 `const std::vector<Header>&`，改内联存储是破坏 API。所以不改。

**结论：175% 是"单核 + libuv + TCP loopback"的上限。** 再往上必须换前提——多核（`LoopPool` + `UV_TCP_REUSEPORT` 代码路径已现成，本机 2 vCPU 装不下"worker + 压测客户端"所以验证不了线性度）、io_uring 传输层（实测不划算）、内核旁路（需 root 与专用网卡）。

## 响应压缩：这一项曾经只有 nginx 的 10%（v5.11.2）

1 KiB 静态文件、`gzip on`、`gzip_min_length 1`、level 6，同窗口交替三轮：

| | 优化前 | 优化后 | nginx 1.18 |
| --- | --- | --- | --- |
| QPS | 5,015 / 5,088 / 5,032 | 61,578 / 61,230 / 61,674 | 50,903 / 51,497 / 50,832 |

根因不在算法而在准备动作：每请求一次 `deflateInit2` + `deflateEnd`。微测（1 KiB、level 6）：

```
init+deflate+end: 27273 ns/op
reset+deflate:     5015 ns/op   (省 22,259 ns)
```

也就是说每次响应为「造一个压缩器」付 22 µs，而它只省下约 1 KiB 的线速。nginx 每个 worker 留一份 `z_stream` 正是这个原因。改成 `thread_local` 单槽 + `deflateReset` 后 **12.3 倍**，gzip 实体仍解得出原始 1024 字节。

**这一项此前没量过，是因为压缩在 uvpp 里默认关**（`CompressionOptions::enabled = false`，理由见头文件：混合秘密与攻击者输入的压缩体就是 BREACH）。默认关不等于可以不快——一旦业务打开它，10% 就是事故。

## WebSocket：大帧曾经只有 uWebSockets 的 33%（v5.10.2 / 5.11.1）

小帧（64 B）与 uWebSockets 打平，4 KiB 只有 33%。裸 TCP echo 在同样 4 KiB 下能到 uWebSockets 的量级，所以瓶颈全在帧层。压测客户端是 `benchmarks/ws/wsc.c`：每连接一个阻塞 socket、预建掩码帧原样重发，两个服务端用**同一个二进制**压，换客户端就等于换尺。

| 载荷 | 优化前 | 优化后 | uWebSockets |
| --- | --- | --- | --- |
| 4 KiB | 46.5k | 108k | 126k–161k |
| 64 KiB | 4.9k | 30k | 24k–46k |

三处，按收益排序：

1. `buffer.erase(0, n)` 每次读帧头（2 字节）就把剩余全部前移，一条 64 KiB 消息搬 ~n² 字节。改成读偏移 + 阈值回收。
2. 每片 `std::string piece(...)` 再 `append`：一次 malloc、两次拷贝。改成 `reserve` 一次、直接 append 到目标串、就地解掩码。
3. 掩码逐字节 `^ key[i % 4]`，改相位对齐后的 64 位 SWAR。

顺带：UTF-8 校验（收、发各一遍）每字节一个分支，全 ASCII 的 4 KiB 文本就是 4096 次，两条都加 8 字节快速路径；`WriteMessage` 无条件调 `EncodeMessage`，而它在不压缩时返回 `std::string(payload)` —— 每帧一次 malloc 加整串拷贝，只为交给传输层再拷一遍。

**为什么还差 15–30%**：`ReadMessage` 交给调用方的是**自有** `std::string`，而 uWebSockets 在读缓冲上就地解析。要在不改变 API 语义的前提下追平，得另开一条 `ReadMessageView()` 之类的零拷贝读取路径——属于设计变更，不在这一轮。

**口径**：pipeline 1 测往返延迟（4 KiB 时约 76k），8–16 测吞吐；两者差一倍以上，写数字必须说明用的是哪个。64 KiB 那一列的 uWebSockets 方差很大（24k–46k），只认中位。

## 路由：量过了，不改

`Service::Resolve` 是线性扫描，注册序优先。用 `--routes N` 把目标 `/` 压到路由表末尾，64 条路由 vs 1 条，三轮：96k / 98k 与 99k / 95k —— 差异在噪声内。同一窗口 nginx 的 64 个精确 `location` 是 69k，仍低于 uvpp 的单条路由表。改成哈希索引会破坏「先注册者优先」的语义，换来的收益低于测量噪声，所以**不做**。
