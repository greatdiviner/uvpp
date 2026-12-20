# uvpp

把 libuv 封装成 **C++23** 的 RAII / 智能指针接口：句柄由 `std::shared_ptr` 拥有，析构即关闭，跨线程用 `uv_async` 唤醒，loop 与线程解耦，**全部错误走错误码，库内不使用 C++ 异常**。C++23 不是装饰：`uvpp::Task` 建立在 `std::coroutine` 上，`uvpp::expected` 用的是 `std::expected`。

- libuv 版本：**v1.53.0**（CMake 默认值，可通过 `UVPP_LIBUV_TAG` 改）；**最低 1.41.0**，低版本在 configure 阶段直接失败，`src/version.cc` 的 `static_assert` 再兜一层
- 语言 / 编译器下限：**C++23**，GCC ≥ 11、Clang ≥ 16、MSVC ≥ 19.35（VS 2022 17.5）；低于门槛时 configure 直接给出人话报错。无第三方依赖（除 libuv 本身）；库目标默认以 `-fno-exceptions` / `/EHs-c-` 编译
- 已实测：Windows 10/11 x64 + MSVC 14.44（Debug / Release，90 个单测全绿；静态与共享构建均 0 警告）
- 已具备构建支持：macOS arm64、Linux x86_64、Android arm64-v8a、iOS arm64（交叉编译默认关测试，需对应 SDK/NDK 实机验证）

## 错误处理：只有错误码

```cpp
int rc = 0;
auto tcp = uvpp::Tcp::Create(loop, &rc);       // 失败返回 nullptr，原因在 rc
if (!tcp) { fprintf(stderr, "%s\n", uvpp::StrError(rc).c_str()); return rc; }

rc = tcp->Connect(addr, [](int status) {});    // 0 成功，负值是 libuv 的 UV_E*
if (rc < 0) { /* ... */ }
```

约定：`0` 成功，负值 = libuv 负错误码（`UV_ECONNREFUSED` 等）；所有可能失败的调用返回 `int`，所有工厂是 `static Create(..., int* error = nullptr)`。没有 `try`、没有 `throw`、没有 `std::error_code`。

## 能力一览

| uvpp 类型 | libuv 原语 | 用途 | 线程约束 |
| --- | --- | --- | --- |
| `Loop` | `uv_loop_t` | 单线程事件循环 + 线程安全任务队列 | 创建/运行/销毁在同一线程；`Stop/Post/RunInLoopSync` 任意线程 |
| `LoopThread` | `uv_thread_t` | 自带线程的事件循环，`MakeOnLoop<T>()` 在 loop 线程建句柄 | 任意线程调用 |
| `Async` | `uv_async_t` | 跨线程唤醒 / 投递（libuv 唯一线程安全的句柄） | `Send()` 任意线程 |
| `Timer` | `uv_timer_t` | 一次性 / 重复定时器，`Again()`、`SetSelfClosing()` | 启动/停止在 loop 线程 |
| `Poll` | `uv_poll_t` | fd / socket 可读可写、断开、优先级 | 启动/停止在 loop 线程 |
| `Signal` | `uv_signal_t` | 进程信号 → 回调，支持 oneshot | 启动/停止在 loop 线程 |
| `Idle` / `Prepare` / `Check` | `uv_idle_t` 等 | 每次迭代的三个钩子（Prepare/Check 可夹住 poll 测耗时） | 同上 |
| `Work` | `uv_queue_work` | 线程池跑阻塞任务，回调回 loop 线程 | `Submit()` 任意线程 |
| `Tcp` | `uv_tcp_t` | **客户端**（`Connect`）与**服务端**（`Bind`+`Listen`+accept 回调），`ReadStart/Write/TryWrite/Shutdown/SetNoDelay/SetKeepAlive`，`WriteQueueSize/NativeSocket` | loop 线程（`Close()` 除外） |
| `Pipe` | `uv_pipe_t` | **Unix domain socket / Windows 命名管道**，客户端 + 服务端，`Adopt()` 接管已有 fd，`LocalName/PeerName` | 同上 |
| `Udp` | `uv_udp_t` | **服务端**（`Bind`+`RecvStart`+`SendTo`）与**客户端**（`Connect`+`Send`+`RecvStart`），广播/TTL/组播选项，`SendQueueSize/NativeSocket` | 同上 |
| `Endpoint` | — | IPv4/IPv6 地址值类型，`Parse/ToString/Local/Remote` | 无约束 |
| `Fs` | `uv_fs_*` | **异步文件 IO**：`Open/Read/ReadV/Write/WriteV/SendFile/Fsync/Fstat/Stat/Scandir/Rename/CopyFile/...`，带偏移、零拷贝 | 调用在 loop 线程，回调在 loop 线程 |
| `File` | `uv_file` | fd 的 RAII 拥有者，析构即 `close(2)`，`Read/Write/Fstat/...` 转发给 `Fs` | `Close()` 任意线程 |
| `Resolver` / `ResolveRequest` | `GetAddrInfoExW` / `CFHost` / `uv_getaddrinfo` | 异步域名解析，返回值是 `Address` 而非 `addrinfo*`；`Reverse()` 做反向解析 | `Resolve()` 任意线程，回调在 loop 线程 |
| `Task<T>` / `Spawn` | `std::coroutine` | **Go 风格协程**：惰性、move-only、帧随作用域销毁；`UVPP_GO` 起一个 detached 协程 | `Spawn()` 任意线程（跨线程自动 marshal） |
| `Sleep` / `SchedYield` | `uv_timer` / `uv_async` | 协程内定时等待与让出 tick（`time.Sleep` / `runtime.Gosched`） | 协程内，loop 线程 |
| `ConnectTo` / `WriteTo` / `ReadFrom` / `ConnectPipe` / `Lookup` | `uv_connect` / `uv_write` / `uv_read` / `getaddrinfo` | **`co_await` 版 I/O**，失败以 `int` 错误码返回，不用异常 | 协程内，loop 线程 |

设计取舍与参考实现缺陷逐条分析见 [docs/DESIGN.md](docs/DESIGN.md)。

## Go 风格的协程层

回调层解决"一个事件"，协程层解决"一串事件"。同一个回显服务，用 `co_await` 写成顺序代码：

```cpp
using namespace std::chrono_literals;

uvpp::Task<void> Session(uvpp::Loop* loop, std::shared_ptr<uvpp::Tcp> connection) {
  UVPP_DEFER(connection->Close());                 // 协程退出（含帧被销毁）时执行
  for (;;) {
    uvpp::ReadResult result = co_await uvpp::ReadFrom(connection.get());
    if (result.status != 0) co_return;             // UV_EOF / 错误都是返回值
    const int rc = co_await uvpp::WriteTo(connection.get(), result.data);
    if (rc != 0) co_return;
  }
}

uvpp::Task<void> Client(uvpp::Loop* loop, uvpp::Endpoint server) {
  int error = 0;
  auto socket = uvpp::Tcp::Create(loop, &error);
  if (!socket) co_return;
  UVPP_DEFER(socket->Close());

  if (co_await uvpp::ConnectTo(socket.get(), server) != 0) co_return;
  if (co_await uvpp::WriteTo(socket.get(), "hello\n") != 0) co_return;

  uvpp::ReadResult echo = co_await uvpp::ReadFrom(socket.get());
  std::printf("echo: %.*s", int(echo.data.size()), echo.data.data());

  co_await uvpp::Sleep(loop, 50ms);                // 协程内的定时等待
  loop->Stop();
}

// 一个连接一个协程，和 Go 的 `go handle(conn)` 是同一件事
server->Listen(64, [loop](int status, std::shared_ptr<uvpp::Tcp> conn) {
  if (status != 0 || !conn) return;
  UVPP_GO(loop, Session(loop, conn));
});
```

语义（完整推演见 [DESIGN §16](docs/DESIGN.md)）：

- `uvpp::Task<T>` **惰性**：构造不执行代码，`co_await` 或 `UVPP_GO` 才开始跑。move-only，析构即销毁帧。
- `UVPP_GO(loop, expr)` = Go 的 `go`：detached，无 join，跑完自毁帧并执行它的 `defer`；在 loop 线程外调用会自动 marshal 过去。
- `UVPP_DEFER(stmt)` = Go 的 `defer`：作用域退出时执行，多个按逆序；协程里"作用域"就是帧，所以**被提前丢弃的协程也会执行 defer**。它不 `co_await`（帧销毁时挂起没有意义）。
- 没有异常：awaiter 返回 `int` 错误码或 `{status, data}` 结构体，`await_suspend` 返回 `false` 表示"同步就失败了，直接往下走"。
- 没有取消（v1）：`Loop::Stop()` + 销毁 loop 是唯一的停止手段，文档不装作有 `context`。
- 不做 `co_await AcceptFrom(server)`：accept 是事件流不是一次性未来，硬包成 await 只会在"返回后拒绝后续连接"和"自己实现一个 accept 队列"之间二选一。

可用 awaiter：`ConnectTo(Tcp*, Endpoint)`、`ConnectPipe(Pipe*, name)`、`WriteTo(stream*, view)`、`ReadFrom(stream*)`（一次一块，配 `UV_EOF` 判断收尾）、`Lookup(Resolver*, host, service)`、`Sleep(loop, ms)`、`SchedYield(loop)`。

## 快速开始

```cmake
# 方式一：FetchContent（推荐，无需预装 libuv）
include(FetchContent)
FetchContent_Declare(uvpp
  GIT_REPOSITORY <your-repo>/uvpp.git
  GIT_TAG        main)
FetchContent_MakeAvailable(uvpp)

target_link_libraries(app PRIVATE uvpp::uvpp)

# 方式二：先安装，再 find_package
#   cmake --install build --prefix /opt/uvpp
#   find_package(uvpp 2.3 REQUIRED)
# 方式三：add_subdirectory(third_party/uvpp)
```

libuv 来源由 `UVPP_LIBUV_PROVIDER` 决定：`auto`（默认，有 `third_party/libuv` 就用它，否则 FetchContent）、`fetch`、`vendored`、`system`（`find_package(libuv)`）。源码放进 `third_party/libuv` 即可离线构建。

最小示例：

```cpp
#include <uvpp/uvpp.h>
#include <cstdio>

int main() {
  uvpp::LoopThread thread("worker");
  int rc = thread.Start();
  if (rc < 0) { std::printf("start: %s\n", uvpp::StrError(rc).c_str()); return 1; }

  // 句柄必须在 loop 线程创建：MakeOnLoop 帮你 marshalling 过去。
  auto timer = thread.MakeOnLoop<uvpp::Timer>(&rc);
  thread.RunInLoopSync([&] {
    rc = timer->Start(std::chrono::milliseconds(100), [] { std::puts("tick"); });
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  thread.Stop();          // 任意线程，幂等
  thread.Join();          // 析构前必须 Join（或让析构函数做）
}
```

`Loop::RunAfter / RunEvery / MakeAsync / MakePoll / MakeSignal / MakeTcp / MakeResolver / MakeFs` 是不用自己 `Create` 的便捷工厂；一次性定时器可以直接 `loop->RunAfter(1s, cb)`。

## TCP 与 UDP：客户端 + 服务端

```cpp
// 服务端
auto server = uvpp::Tcp::Create(loop, &rc);
rc = server->Bind(uvpp::Endpoint::AnyIpv4(8080));
rc = server->Listen(128, [&sessions](int status, std::shared_ptr<uvpp::Tcp> conn) {
  if (status != 0 || !conn) return;
  sessions.push_back(conn);          // 会话由你自己持有
  conn->ReadStart([conn](int s, std::string_view data) { if (s == 0) conn->Write(data); });
});

// 客户端
auto client = uvpp::Tcp::Create(loop, &rc);
rc = client->Connect(uvpp::Endpoint::Parse("127.0.0.1:8080", 0, &addr), [](int status) { ... });
client->Write("hello");
```

UDP 两个角色同理：服务端 `Bind` + `RecvStart` + `SendTo(from)`，客户端 `Connect` + `Send` + `RecvStart`（第一个 `Send` 自动分配本地端口）。

## 异步 DNS 解析

`Resolver` 的参数和返回值都是 C++ 形状：传 `std::string`，拿 `std::vector<uvpp::Address>`（`ip` / `port` / `family` / `ToString()`），不用碰 `addrinfo` 链表的生命周期。

```cpp
auto dns = loop->MakeResolver();            // 每个 loop 一个就够
auto request = dns->Resolve("example.com", "443", [](int status, std::vector<uvpp::Address> addrs) {
  if (status != 0) { std::printf("%s\n", uvpp::StrError(status).c_str()); return; }
  for (const auto& a : addrs) std::puts(a.ToString().c_str());   // 1.2.3.4:443 / [::1]:443
});

request->Cancel();                          // 可选：回调仍会触发，status == UV_ECANCELED
dns->pending();                             // 还没回调的请求数
dns->kind();                                // 实际用的是哪个后端
```

**后端矩阵（这是本模块最需要说清楚的地方）**

| 平台 | 后端 | 查询在飞的时候谁在阻塞 |
| --- | --- | --- |
| Windows | `GetAddrInfoExW()` + 完成例程（本机实测返回 `WSA_IO_PENDING`） | 没有线程阻塞；只有 1 个常驻泵线程在 alertable wait 里等，队列空时纯等待 |
| macOS / iOS | `CFHost`（即 mDNSResponder，系统解析器本体） | 同上，1 个常驻 CFRunLoop 泵线程 |
| Linux / Android | `uv_getaddrinfo()`，即线程池里的阻塞 `getaddrinfo()` | 会占一个 libuv 线程池线程直到查询返回 |

前两行是**系统自带的异步解析接口**，不是把同步 API 丢进线程池；`Cancel()` 走 `GetAddrInfoExCancel()` / `CFHostCancelInfoResolution()`。第三行是诚实标注：Linux 内核没有异步 NSS 解析器（glibc 的 `getaddrinfo_a` 内部也是线程），要"完全无线程"只能自己发 UDP DNS 报文，但那会绕过 `/etc/hosts`、`nsswitch.conf`、systemd-resolved、mDNS 和搜索域——那是另一种语义，不该由 DNS 封装层悄悄替换。用 `resolver->kind()` 可以在运行时确认到底拿到了哪种后端。

已知限制：

- 服务名只能是数字端口。`CFHost` 没有 service 入参，非数字的服务名（`"https"`）在 Apple 上会被忽略（端口记 0）；Windows 侧交给 `GetAddrInfoExW` 处理，可以解析 `services` 文件里的名字。
- `CFHost` 不支持 family / socktype 提示，只能先解析再过滤（uvpp 已在返回前按 `family` 过滤）。
- Linux/Android 的 `Cancel()` 是立即把请求标记为 `UV_ECANCELED`，不会真的打断线程池里那次 `getaddrinfo()`（`uv_cancel()` 对已开始执行的请求返回 `UV_EBUSY`）。
- `-DUVPP_DNS=OFF` 可以整块关掉（Android 等裁剪场景），此时 `Loop::MakeResolver()` 不参与编译。

## 异步文件 IO：uv_fs

`uv_fs_*` 是**请求式** API（不是句柄，不能 `uv_close`、不能取消），所以 uvpp 的形状是"提交返回 `int`，结果在回调里"：

```cpp
auto fs = loop->MakeFs(&rc);                  // 一个 loop 一个就够，但可以建多个

static char buffer[64 * 1024];                // 缓冲区归调用方，uvpp 不拷贝
fs->Open(path, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
         [fs](int status, int fd) {
           if (status < 0) { std::printf("%s\n", uvpp::StrError(status).c_str()); return; }
           fs->Write(fd, uvpp::Buffer(buffer, sizeof buffer), 0,      // offset 0 = pwrite
                     [](int write_status, std::size_t written) { ... });
         });
```

`File` 是 fd 的 RAII 拥有者：`File::Open(fs, path, flags, mode, cb)` 成功后拿到 `shared_ptr<File>`，最后一个引用析构时用 `close(2)` 释放（不经过 loop，任意线程安全）。

**为高效读写做的四件事**

| 设计 | 换来什么 |
| --- | --- |
| 显式 `offset`（`>= 0` 就是 pread/pwrite） | 同一个 fd 上多个请求可以在池里**并行**跑，没有 seek 竞争，uvpp 内部不加锁；`fs::kCurrentOffset` 仍然走共享文件位置 |
| 不拷贝数据 | `Buffer` 只是 `{char*, size}`，每个请求只分配一个请求结构体 |
| `ReadV` / `WriteV` | 一次 readv/writev 覆盖多个缓冲区（scatter/gather） |
| `SendFile` | 内核内部拷贝，用户态不落缓冲区 |

**实测：64 MiB 文件复制（Windows 10 x64、Release、页缓存热、线程池默认 4 线程）**

| 在飞块数 | 吞吐（3 次） |
| --- | --- |
| 1 | 1.05 / 1.02 / 1.36 GiB/s |
| 2 | 1.39 / 1.37 / 1.38 GiB/s |
| 4 | 1.39 / 1.39 / 1.42 GiB/s |
| 8 | 1.44 / 1.43 / 1.42 GiB/s |
| 16 | 1.09 / 1.07 / 1.08 GiB/s |

复现：`uvpp_example_file_copy <parallel>`（不带参数就是 64 MiB 自生成自校验）。结论：offset 化让单 fd 的读写能重叠，2–8 块就到顶；16 块反而退化——libuv 线程池默认只有 4 个线程，再多的请求只是在队列里排队并让写操作互相打断。想突破这个上限得换 `io_uring` / IOCP 的专用通道，那不是封装层能解决的。

**边界与坑**

- 请求不是句柄，**不能取消**；libuv 一定会回调（除非进程没了）。`uv_fs_req_cleanup` 由 uvpp 在回调之后自动做，用户不需要碰 `uv_fs_t`。
- 单个 `Buffer` 上限 4 GiB：`uv_buf_t::len` 在 Windows 上是 32 位，uvpp 直接返回 `UV_EINVAL` 而不是静默截断。
- `Pending()` 是在飞请求数；**不要在有请求在飞时销毁 `Loop`**——`uv_loop_close()` 会返回 `UV_EBUSY`，uvpp 的拆除逻辑会宁可泄漏也不 UAF，但这不该被依赖。
- 在某个 fd 的请求还没回调时关闭它，是竞态；先等回调。
- `Scandir` 一次性把整个目录读进内存（`std::vector<DirEntry>`）；百万级目录请用 libuv 的 `uv_fs_opendir/readdir` 流式接口（本模块未封装）。

已封装：`Open/Close/Read/ReadV/Write/WriteV/SendFile/Fsync/Fdatasync/Ftruncate/Fstat/Stat/Lstat/Unlink/Mkdir/Rmdir/Rename/CopyFile/Access/Chmod/Utime/Link/Symlink/Readlink/Realpath/Scandir`。
未封装：`mkstemp/mkdtemp`、`futime/lutime/fchmod/chown`、`statfs`、`opendir/readdir` 流式遍历、`uv_fs_event`/`uv_fs_poll`（平台语义差异大，见 DESIGN §11）。
`-DUVPP_FS=OFF` 可以整块关掉，此时 `Loop::MakeFs()` 与 `uvpp/fs.h` 都不参与编译。

## 管道与底层逃生口：uv_pipe 与 uv_fileno

`Pipe` 就是 `uv_pipe_t`：POSIX 上是 Unix domain socket，Windows 上是命名管道。客户端/服务端两套角色与 `Tcp` 完全对称，因为它们共用同一份读写状态机（`detail::StreamState`，见 DESIGN §15）：

```cpp
auto server = uvpp::Pipe::Create(loop, &rc);
rc = server->Bind(uvpp::Pipe::Name("uvpp-demo"));      // 平台名字差异封在这一个函数里
rc = server->Listen(64, [](int status, std::shared_ptr<uvpp::Pipe> conn) {
  conn->ReadStart([conn](int, std::string_view data) { conn->Write(data); });
});

auto client = uvpp::Pipe::Create(loop, &rc);
client->Connect(uvpp::Pipe::Name("uvpp-demo"), [](int status) { /* status < 0 见下表 */ });
```

**名字是唯一不能跨平台统一的东西**，所以 uvpp 不装作统一，只提供 `Pipe::Name()` 拼装：

| 平台 | `Pipe::Name("x")` | 说明 |
| --- | --- | --- |
| Windows | `\\.\pipe\x` | libuv 原样交给 `CreateNamedPipe()`，前缀属于名字的一部分；`LocalName()` 会返回 `\\?\pipe\x` 形式，同一条管道 |
| Linux / macOS / iOS | `x`（通常给 `/tmp/x.sock`） | 真实文件路径；libuv **不会**在关闭时 unlink，需要自己删 |
| Linux / Android | `"\0x"`（首字节是 NUL） | abstract namespace：不落文件系统，最后一个 socket 关闭即消失。uvpp 用 `uv_pipe_bind2/connect2` 传长度，不会被 `strlen` 截断 |

`Pipe::Adopt(loop, file)` 接管一个已有描述符（POSIX 的 fd，Windows 上注意是 **CRT 描述符**而不是 HANDLE——libuv 内部会 `_get_osfhandle`）。这是把 stdio、继承来的 socket、systemd socket activation 接进 loop 的入口。

**逃生口**：libuv 没包但 OS 有的能力（`setsockopt`、`ioctl`、`SO_REUSEPORT`、未来的 io_uring）都从这两个函数进入：

| 函数 | 返回 | 用来做什么 |
| --- | --- | --- |
| `Handle::Fileno(uv_os_fd_t*)` | `0` / 负错误码 | 任意有描述符的句柄；`uv_timer`/`uv_async` 会失败（Windows 是 `UV_EINVAL`，别只判 `UV_EBADF`） |
| `Tcp/Udp::NativeSocket(uv_os_sock_t*)` | `0` / 负错误码 | socket 专用：Windows 上 socket 是 `SOCKET`，不是 `HANDLE`，混用会在 `setsockopt` 里炸 |

配套的三个观测/调优接口，别和 uvpp 自己的缓冲搞混：`SetKernelSendBufferSize/SetKernelRecvBufferSize` 改的是**内核** `SO_SNDBUF/SO_RCVBUF`（`0` 表示回到系统默认，OS 可能翻倍），`Tcp::SetReadBufferSize` 改的是 uvpp 复用给 `uv_read_start` 的那块用户态缓冲，`WriteQueueSize()`（TCP/Pipe）与 `SendQueueSize()/SendQueueCount()`（UDP）是背压信号——持续增长就该自己限流。

## 线程模型

libuv 的硬约束：**一个 loop 只能被一个线程驱动；`uv_close`、`uv_timer_start`、`uv_stop` 都不是线程安全的**。uvpp 把这条规则显式化：

| 操作 | 允许的线程 |
| --- | --- |
| 构造 `Loop`、`Run()`、`RunOnce()`、`RunNoWait()`、析构 | loop 线程（`Run*` 首次调用会把当前线程登记为驱动线程） |
| 构造任意句柄、`Start()`、`Stop()`、`Again()`、`SetEvents()` | loop 线程，或 loop 尚未运行 |
| `Loop::Post / RunInLoop / RunInLoopSync / Stop / PendingTasks` | 任意线程 |
| `Handle::Close / CloseAndWait` | 任意线程（跨线程时自动 marshal 到 loop 线程） |
| `Async::Send()` | 任意线程 |
| 回调 | 永远在 loop 线程 |

跨线程调 `timer->Start()` 是**未定义行为**，请包一层 `loop->Post([&]{ timer->Start(...); })`；只有 `Post` 会替你做同步。`RunInLoopSync()` 在 loop 线程内被调用时改为就地执行，因此不会自锁。

`Loop` 不自带线程：需要"后台 loop"就用 `LoopThread`。`LoopThread::Join()` 先 `join()` 线程再释放 `Loop`，所以 `~Loop` 的清理永远发生在 loop 线程退出之后，不存在"析构时另一个线程还在跑回调"的竞态。

## 生命周期

- 句柄用 `std::shared_ptr` 持有。**最后一个引用析构 = 请求关闭**，不需要手动 `uv_close`；`Close()` 只是提前关闭的手段，幂等。
- 关闭是异步的，但内存安全：每次 `Close()` 之后 libuv 还要跑一次 close 回调，uvpp 内部的引用计数保证那块内存活到那一刻（见 DESIGN 里的 `HandleCore` 协议）。
- `CloseAndWait(timeout)` 阻塞到关闭真正完成；在 loop 线程内调用会退化为异步关闭并返回 `false`（否则会自锁）。
- 在 loop 线程上析构句柄会**立即**关闭，之后不会再收到该句柄的任何回调。
- `~Loop` 会关闭并解绑所有还活着的句柄（`uv_walk`），不执行队列里残余的任务（它们捕获的栈变量可能已经失效），然后在有界预算内 drain 掉 close 回调。

## 平台支持

| 平台 | 最低版本 | 状态 | 构建命令 |
| --- | --- | --- | --- |
| Windows x64 (MSVC) | Windows 10 | 已编译 + 90 单测通过（Debug/Release，DNS 走 `GetAddrInfoExW`） | `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` 然后 `cmake --build build --config Release` |
| macOS arm64 | macOS 11 Big Sur (2020) | 无本机验证，CI 覆盖（DNS 走 `CFHost`，已链 CFNetwork/CoreFoundation） | `cmake --preset macos-arm64 && cmake --build --preset macos-arm64` |
| Linux x86_64 | Ubuntu 22.04 LTS（GCC 11，C++23 下限） | CI 覆盖（DNS 为线程池后端） | `cmake --preset linux-x64 && cmake --build --preset linux-x64` |
| Android arm64-v8a | Android 10 (API 29) | 工具链就绪，需 NDK 验证（DNS 为线程池后端） | `ANDROID_NDK=/path/to/ndk cmake --preset android-arm64 && cmake --build --preset android-arm64` |
| iOS arm64 | iOS 14 (2020) | 工具链就绪，需 Xcode 验证（DNS 走 `CFHost`） | `cmake --preset ios-arm64 && cmake --build --preset ios-arm64` |

Apple 的 deployment target 现在由 `CMakeLists.txt` 兜底：不传 `-DCMAKE_OSX_DEPLOYMENT_TARGET` 时，macOS 取 `11.0`、iOS 取 `14.0`，不再是“跟着宿主 SDK 走”。显式传参仍然优先——上一版本只有 preset 里写了这两个数字，手写 configure 会静默生成一个要求更高系统版本的二进制。

Linux 的下限从 Ubuntu 20.04 提到了 **22.04**：20.04 默认的 GCC 9.4 既没有 `<coroutine>`（需要 GCC 10）也不支持 C++23（需要 GCC 11），协程层在它上面无法编译。想在 20.04 上用，得自己装 `gcc-11`（`ubuntu-toolchain-r` 源）再 `-DCMAKE_CXX_COMPILER=g++-11`；这条路径没有 CI 覆盖，不作为承诺。

平台差异（会在编译期或运行期明确报错，而不是静默失效）：

- **Windows**：`uv_poll` 只支持 socket（用 `Poll::FromSocket`；`Poll::FromFd` 返回 `nullptr` + `UV_ENOSYS`）；`uv_signal` 只有 `SIGINT` / `SIGBREAK` 会被真正投递，注册其它信号返回 `UV_ENOSYS`。
- **POSIX**：`Poll::FromFd` 与 `FromSocket` 都能用（socket 走 `uv_poll_init_socket`）；信号全量可用。
- **Android**：loop 跑在你自己创建的线程上，注意 JNI 线程附着与 `ALooper` 无关（libuv 用 epoll，不依赖 UI 线程）；建议 `ANDROID_PLATFORM=android-29`（Android 10）起。工具链默认 `ANDROID_STL=c++_static`——库不该逼使用方额外打包 `libc++_shared.so`，也不该让一个 APK 里出现两份 C++ 运行时；如果宿主 App 本身用 `c++_shared`，configure 时传 `-DANDROID_STL=c++_shared` 保持一致。
- **iOS**：信号可用但应用挂起时会延迟；后台任务受系统限制，长连接/定时请结合 `BGTaskScheduler` 自行调度。
- 交叉编译（Android/iOS）默认 `UVPP_BUILD_TESTS=OFF`：测试与示例是宿主可执行文件，跑不了。

## 构建与测试

```bash
cmake -S . -B build -DUVPP_BUILD_TESTS=ON -DUVPP_BUILD_EXAMPLES=ON
cmake --build build --config Debug          # 单配置生成器去掉 --config
./build/Debug/uvpp_tests.exe                # 或 ctest --test-dir build -C Debug
./build/Debug/uvpp_tests.exe timer           # 按名字子串过滤
```

测试是自带的轻量框架（`tests/test_framework.h`），覆盖：loop 任务顺序/线程归属/同步语义/停止时延、定时器、async 合并与关闭后拒绝、poll 事件掩码切换、signal 平台限制、work 取消与对象先死的场景、DNS（localhost 解析、`AI_NUMERICHOST` 不发查询、不可解析名字、20 个并发、取消只回调一次、loop 拆除时请求还在飞、resolver 先于请求销毁、后端种类断言、反向解析与非法地址）、TCP/UDP 双角色（回显、多客户端并发、连接被拒、半关闭 EOF、关闭后写被拒、UDP 空报文与选项、内核缓冲与写队列）、管道（回显、无服务端 ENOENT、重名 bind 失败、`Adopt` 接管 fd、名字回读）、句柄逃生口（`Fileno`/`NativeSocket`，无描述符的句柄返回错误）、文件 IO（定位读写、单 fd 并发块读写、vectored IO、append、sendfile、目录树 scandir/copyfile/rename、ENOENT/EBADF/EINVAL 错误码、`File` 的 RAII 关闭、`Pending()` 计数）、协程层（惰性、嵌套 `co_await` 的返回值、跨线程 `UVPP_GO` 的线程归属、`defer` 的逆序/可撤销/在协程完成与被销毁帧上执行、`Sleep` 实际等待时长与无 loop 时立即返回、`SchedYield` 真的让出 tick、TCP 与管道回显、连接失败以错误码返回、`Lookup` 解析 localhost），以及一组专门针对生命周期与 UAF 的用例（2000 个句柄批量创建销毁、句柄比 loop 活得久、快速 create/close 循环）。

## 安装与接入

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
cmake --install build --prefix /path/to/prefix
```

装出来的东西：

```
include/uvpp/*.h                 公共头（version.h 由 CMake 生成）
include/uvpp/detail/*.h          实现细节，跟着一起装（公共头会引用）
lib/cmake/uvpp/                  uvpp-config.cmake / uvpp-targets.cmake / Findlibuv.cmake
```

接入方只需要：

```cmake
find_package(uvpp 2.3 REQUIRED)
target_link_libraries(app PRIVATE uvpp::uvpp)
```

`include/uvpp/detail/` 是装出来的实现细节，不是 API 承诺，别在业务代码里直接 include。**libuv 的静态/动态选择由构建它的那份 CMake 决定**：如果 `libuv::libuv` 解析到共享版（Windows 上会装出 `uv.dll` + `uv.lib`），那么 uvpp 的消费者运行时也需要 `uv.dll` 在 PATH 或 exe 同目录；发布静态产物时请让 libuv 走 `uv_a`。`tests/package-consumer/` 是一个只靠 `CMAKE_PREFIX_PATH` 就能 configure 的最小消费者，CI 的 `install-and-consume` 作业就是跑它——这是唯一能发现导出目标或包配置写错的办法。

### 共享库与符号可见性

默认构建静态库（所有符号可见、链接器丢弃未用的部分）。需要 `.so`/`.dll` 时：

```bash
cmake -S . -B build -DUVPP_BUILD_SHARED=ON
```

打开后 uvpp 走**显式导出**：公共类型在头文件里用 `UVPP_API` 标注，Windows 上是 `dllexport/dllimport`（不再用把内部符号一起导出的 `WINDOWS_EXPORT_ALL_SYMBOLS`），ELF/Mach-O 上以 `-fvisibility=hidden` 编译、只有标了 `UVPP_API` 的符号导出。这也是一道自检：漏标的函数在消费者链接时会立刻变成未定义符号，本地已用 `build/shared`（Windows 共享构建，90 单测全绿）验证过。

## 目录结构

```
include/uvpp/     公共头文件（uvpp.h 为伞头；协程见 task.h / coro_io.h，DNS 见 resolve.h，文件 IO 见 fs.h，管道见 pipe.h）
src/              实现（stream.cc 为 Tcp/Pipe 共用的读写状态机；task.cc + coro_io.cc 为协程层；resolve.cc + 每平台一个后端；fs.cc）
tests/            自研轻量测试框架 + 13 组用例
examples/         11 个可运行示例（定时器 / async 乒乓 / poll 就绪 / 信号 / 线程池 / TCP / UDP / 管道 / 协程回显 / DNS / 文件复制）
cmake/            Findlibuv.cmake、包配置模板、Android/iOS 工具链
docs/DESIGN.md    设计说明 + 参考实现缺陷对照
```

## 明确不做的事

- 不接管子进程、终端与文件变更监听（`uv_spawn`、`uv_tty`、`uv_fs_event`）——需要这些请在 uvpp 之上再包一层，或等后续的 `uvpp_spawn` 可选模块（`uv_pipe_t` 已在 2.2 覆盖，它是 `uv_spawn` 的前置条件）。
- 不做 Promise/Future 风格的 API：`std::future` 需要线程来等待，和单线程 loop 是反的。异步表达用上面的 `co_await` 协程层，或者直接用回调 + `Cancel()`。
- 不做协程取消（v1）：真正的取消需要 `context` 级别的传播机制，半吊子版本在"永久挂起"的 awaiter 上无效，见 DESIGN §16.6。
- 不做跨 loop 的句柄迁移（libuv 不支持）。
- 不隐藏线程规则：除了上表列出的接口，其余都要求 loop 线程，uvpp 用 `IsLoopThread()` 显式暴露而不是猜测。

## 许可

MIT，见 `LICENSE`。uvpp 静态或动态链接了 libuv（MIT），分发二进制时需要一并附上 libuv 的许可声明；更细的来源与义务见 `THIRD_PARTY_NOTICES.md`。
