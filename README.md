# uvpp

把 libuv 封装成 C++17 的 RAII / 智能指针接口：句柄由 `std::shared_ptr` 拥有，析构即关闭，跨线程用 `uv_async` 唤醒，loop 与线程解耦，**全部错误走错误码，库内不使用 C++ 异常**。

- libuv 版本：**v1.53.0**（CMake 默认值，可通过 `UVPP_LIBUV_TAG` 改）
- 语言 / 编译期：C++17，无第三方依赖（除 libuv 本身）；库目标默认以 `-fno-exceptions` / `/EHs-c-` 编译
- 已实测：Windows 10/11 x64 + MSVC 14.44（Debug / Release，54 个单测全绿）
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
| `Tcp` | `uv_tcp_t` | **客户端**（`Connect`）与**服务端**（`Bind`+`Listen`+accept 回调），`ReadStart/Write/TryWrite/Shutdown/SetNoDelay/SetKeepAlive` | loop 线程（`Close()` 除外） |
| `Udp` | `uv_udp_t` | **服务端**（`Bind`+`RecvStart`+`SendTo`）与**客户端**（`Connect`+`Send`+`RecvStart`），广播/TTL/组播选项 | 同上 |
| `Endpoint` | — | IPv4/IPv6 地址值类型，`Parse/ToString/Local/Remote` | 无约束 |
| `Resolver` / `ResolveRequest` | `GetAddrInfoExW` / `CFHost` / `uv_getaddrinfo` | 异步域名解析，返回值是 `Address` 而非 `addrinfo*` | `Resolve()` 任意线程，回调在 loop 线程 |

设计取舍与参考实现缺陷逐条分析见 [docs/DESIGN.md](docs/DESIGN.md)。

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
#   find_package(uvpp 1.0 REQUIRED)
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

`Loop::RunAfter / RunEvery / MakeAsync / MakePoll / MakeSignal / MakeTcp / MakeResolver` 是不用自己 `Create` 的便捷工厂；一次性定时器可以直接 `loop->RunAfter(1s, cb)`。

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
| Windows x64 (MSVC) | Windows 10 | 已编译 + 54 单测通过（Debug/Release，DNS 走 `GetAddrInfoExW`） | `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` 然后 `cmake --build build --config Release` |
| macOS arm64 | macOS 11 Big Sur (2020) | 无本机验证，CI 覆盖（DNS 走 `CFHost`，已链 CFNetwork/CoreFoundation） | `cmake --preset macos-arm64 && cmake --build --preset macos-arm64` |
| Linux x86_64 | Ubuntu 20.04 LTS | CI 覆盖（DNS 为线程池后端） | `cmake --preset linux-x64 && cmake --build --preset linux-x64` |
| Android arm64-v8a | Android 10 (API 29) | 工具链就绪，需 NDK 验证（DNS 为线程池后端） | `ANDROID_NDK=/path/to/ndk cmake --preset android-arm64 && cmake --build --preset android-arm64` |
| iOS arm64 | iOS 14 (2020) | 工具链就绪，需 Xcode 验证（DNS 走 `CFHost`） | `cmake --preset ios-arm64 && cmake --build --preset ios-arm64` |

平台差异（会在编译期或运行期明确报错，而不是静默失效）：

- **Windows**：`uv_poll` 只支持 socket（用 `Poll::FromSocket`；`Poll::FromFd` 返回 `nullptr` + `UV_ENOSYS`）；`uv_signal` 只有 `SIGINT` / `SIGBREAK` 会被真正投递，注册其它信号返回 `UV_ENOSYS`。
- **POSIX**：`Poll::FromFd` 与 `FromSocket` 都能用（socket 走 `uv_poll_init_socket`）；信号全量可用。
- **Android**：loop 跑在你自己创建的线程上，注意 JNI 线程附着与 `ALooper` 无关（libuv 用 epoll，不依赖 UI 线程）；建议 `ANDROID_PLATFORM=android-29`（Android 10）起。
- **iOS**：信号可用但应用挂起时会延迟；后台任务受系统限制，长连接/定时请结合 `BGTaskScheduler` 自行调度。
- 交叉编译（Android/iOS）默认 `UVPP_BUILD_TESTS=OFF`：测试与示例是宿主可执行文件，跑不了。

## 构建与测试

```bash
cmake -S . -B build -DUVPP_BUILD_TESTS=ON -DUVPP_BUILD_EXAMPLES=ON
cmake --build build --config Debug          # 单配置生成器去掉 --config
./build/Debug/uvpp_tests.exe                # 或 ctest --test-dir build -C Debug
./build/Debug/uvpp_tests.exe timer           # 按名字子串过滤
```

测试是自带的轻量框架（`tests/test_framework.h`），覆盖：loop 任务顺序/线程归属/同步语义/停止时延、定时器、async 合并与关闭后拒绝、poll 事件掩码切换、signal 平台限制、work 取消与对象先死的场景、DNS（localhost 解析、`AI_NUMERICHOST` 不发查询、不可解析名字、20 个并发、取消只回调一次、loop 拆除时请求还在飞、resolver 先于请求销毁、后端种类断言），以及一组专门针对生命周期与 UAF 的用例（2000 个句柄批量创建销毁、句柄比 loop 活得久、快速 create/close 循环）。

## 目录结构

```
include/uvpp/     公共头文件（uvpp.h 为伞头；DNS 见 resolve.h）
src/              实现（resolve.cc + 每平台一个后端：windows / apple / threadpool）
tests/            自研轻量测试框架 + 9 组用例
examples/         6 个可运行示例（定时器 / async 乒乓 / poll 就绪 / 信号 / 线程池 / DNS）
cmake/            Findlibuv.cmake、包配置模板、Android/iOS 工具链
docs/DESIGN.md    设计说明 + 参考实现缺陷对照
```

## 明确不做的事

- 不接管 TCP/UDP/管道/文件系统的封装（`uv_tcp_t`、`uv_fs_*`、`uv_spawn`、`uv_thread_*`）——需要这些请在 uvpp 之上再包一层，或等后续的 `uvpp_stream` / `uvpp_fs` 可选模块。
- 不做 Promise/Future 风格的 API：回调 + `Cancel()` 已经够表达，协程适配属于使用方。
- 不做跨 loop 的句柄迁移（libuv 不支持）。
- 不隐藏线程规则：除了上表列出的接口，其余都要求 loop 线程，uvpp 用 `IsLoopThread()` 显式暴露而不是猜测。
