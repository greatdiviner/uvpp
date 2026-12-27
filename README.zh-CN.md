# uvpp

**libuv 之上的 C++23 协程网络栈。** 句柄由 `std::shared_ptr` 拥有、析构即关；协程层（`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`）写起来像 Go；**全库不用 C++ 异常**——错误只有 libuv 的负错误码与 `uvpp::Result<T>`，没有别的。

一套 API 覆盖 TCP、UDP、Unix 管道、KCP、HTTP/1.1、WebSocket、TLS、DTLS 1.2、ICE / STUN / TURN、NAT-PMP / PCP、信令通道与 PCDN 资源目录。

[English](README.md) · [完整 API 参考](docs/API-REFERENCE.md) · [设计](docs/DESIGN.md) · [性能实测](docs/BENCH-IO-PATH.md) · [变更记录](CHANGELOG.md)

## 实测性能

单核、loopback、同一台 2 vCPU 的虚拟机，服务端与客户端各绑一核（`taskset`），交替多轮取中位：

| 场景 | uvpp | 对照 | 比值 |
| --- | --- | --- | --- |
| HTTP/1.1 keep-alive，1 KiB 响应 | **133,425 QPS** | nginx 1.18（静态文件放在 tmpfs、`sendfile on`）108,224 QPS | **123%** |
| 裸 echo，64 B 一次一往返 | **220,517 QPS** | 手写 epoll 参考实现（约 200 行 C）134,375 QPS | **164%** |
| HTTP/1.1 gzip，1 KiB 响应 | **78,207 QPS** | nginx 1.18（`gzip on`，6 级）69,331 QPS | **113%** |
| HTTPS keep-alive，1 KiB 响应 | **71,163 QPS** | nginx 1.18（`listen 443 ssl`）64,842 QPS | **110%** |
| HTTPS gzip，1 KiB 响应 | **57,097 QPS** | nginx 1.18（`gzip on`，6 级）53,060 QPS | **108%** |
| WebSocket echo，4 KiB 文本帧 | **141,519 条/秒** | uWebSockets（关闭压缩）160,962 | **88%** |
| WebSocket + permessage-deflate，4 KiB | **38,522 条/秒** | uWebSockets 54,877 | **70%** |
| WSS echo，4 KiB 文本帧 | **72,343 条/秒** | uWebSockets（`WITH_OPENSSL`）119,674 | **60%** |
| WSS + permessage-deflate，4 KiB | **33,907 条/秒** | uWebSockets（`WITH_OPENSSL`）52,007 | **65%** |

怎么读这些数字：

- 每一行都是**同一窗口内三轮交替测量**的中位（服务端绑 cpu0、客户端绑 cpu1）。uvpp 侧逐轮波动 ±20%，所以只引用中位，不引用单次最大值。**跨窗口的数字不可比。**
- nginx 那一列只有在文档根目录放到 **tmpfs** 上时才公平。nginx 1.18 默认不开 `open_file_cache`，放在 overlay 文件系统上时每个请求要多付 `stat`+`open`+`read`+`close`（约 760 µs），把引擎本身完全淹没，只报出 1,390 QPS；同一个 nginx 放到 tmpfs 上是 119,290。本表早期版本引用过 66,167 QPS 和「175%」，那是文件系统造成的，不是 uvpp 的能力。
- 这台 2 vCPU 的机器上，**4 个连接就到平台**（112,519 QPS），加到 128 个连接仍在 106k–117k——单核已经打满，不是并发或调度不够。
- io_uring 实测不划算（socket 路径峰值 1.23 倍、中位 0.95 倍），传输层没有换；用户态还能抠的约 2–3%，在 ±20% 噪声下测不出来，没有改。
- WebSocket 是竞品领先的一块。明文 4 KiB 是 uWebSockets 的 88%，因为 `ReadMessage` 交给调用方的是自有字符串（两次拷贝），而 uWebSockets 在读缓冲上就地解析。压缩帧是 70%：在 `no_context_takeover`（浏览器请求的语义，也是本库默认）下每条消息都要用干净的 zlib 窗口，且必须遵守客户端请求；uWebSockets 不遵守，它始终保留滑动窗口，代价更低但与客户端的请求不一致。TLS 是差距最大的一块（60%）：本库 TLS 层每条 4 KiB 消息多花约 6.7 µs，uWebSockets 约 2.1 µs，而 4 KiB 往返的 AES-GCM 本身只要 1–2 µs。
- 所以 **nginx 的 123% 就是「单核 + libuv + TCP loopback」在 HTTP 上能买到的**。要更高得换前提：多核（`LoopPool` + `UV_TCP_REUSEPORT`，代码路径已现成）或换传输层。方法与原始数据见 [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)。

## 和别的库差在哪

一句话：**libuv 之上的 C++23 协程网络栈**，不是"又一个 RAII 包装"。除了 TCP/UDP/pipe/KCP/HTTP/WS，它还带 ICE/STUN/TURN 穿透、信令通道、PCDN 节点块缓存——这三块在 C++ 生态里没有能直接装上的平替。心智模型接近 Go：`net.Dialer` 对应 `Dialer`，`pion` 对应 `ice::Agent`，`http.Server` 对应 `http::Server`。

| 你现在的选择 | 它擅长什么 | uvpp 的差别 |
| --- | --- | --- |
| **uvw** | libuv 的 RAII 包装，header-only，C++17 | uvpp 多出协程（`Task`/`Channel`/`WaitGroup`/`UVPP_GO`）、六种传输统一的 `Client`/`Server`/`Session` 门面、HTTP/WS/KCP、ICE 与信令 |
| **Boost.Asio（+ Beast）** | 成熟的 reactor、执行器与生态，HTTP/WS 靠 Beast | uvpp 没有模板展开的心智负担；错误模型只有一种（`int` 错误码 + `Result<T>`，全库禁异常并有 CI 强制）；KCP 与 NAT 穿透自带，Asio 侧要自己拼 |
| **Drogon / Pistache** | 开箱即用的 HTTP 框架（路由、ORM、模板、AOP） | uvpp 只做传输与协议、不做 ORM/模板；反过来它能给你 pipe/KCP/UDP/WS 与 NAT 穿透，Drogon 不给 |
| **libjuice / libnice + coturn** | ICE、TURN，纯 C | uvpp 内置 ICE（RFC 8445）、RFC 5780 映射/过滤行为探测、NAT-PMP/PCP、TURN 客户端，且与信令、传输共用一套协程与错误码 |
| **Seastar** | share-nothing 的极限吞吐 | uvpp 走 libuv 单 loop + `LoopPool`（`SO_REUSEPORT` 每 worker 一监听），跨 Windows/macOS/iOS/Android，不需要专用内核调优 |
| **nginx / 裸 epoll** | 成熟、稳定、零依赖的 HTTP 服务与事件循环 | uvpp 在单核 HTTP 吞吐上是 nginx 的 **123%**、在裸 echo 上是手写 epoll 参考实现的 **164%**（见上一节）；而且你能在同一套代码里加上 WebSocket、自定义二进制协议与 NAT 穿透 |

**别用 uvpp，如果**：

- 你只要一个 HTTP 服务端——Drogon 的功能面更宽，或者直接上 nginx；
- 你要 HTTP/2 / HTTP/3——这里只有 HTTP/1.1 与 WebSocket（QUIC 有实测评估，见 `docs/QUIC-EVAL.md`，默认关闭）；
- 你的工具链停在 C++17——没有协程就没有 uvpp 的主要价值，用 uvw；
- 你需要多核线性扩展的高吞吐——单核已经到顶（`docs/BENCH-IO-PATH.md`），要再上得用 `LoopPool` + `SO_REUSEPORT` 起多进程，或者换 io_uring / Seastar 那条线；
- 你需要在 Windows 上跑 10 万连接——支持，但只在 Linux x86_64 上做过压测（`docs/HTTP-WS-TLS-AUDIT-FINAL.md`）。

## 适用场景

- **长连接网关 / 接入层**：HTTP/1.1、WebSocket 与自定义二进制协议跑在同一个 loop 上，一套 `Session`/`GracefulStop` 外壳收尾；
- **P2P 与 NAT 穿透**：ICE（RFC 8445）、STUN 行为探测（RFC 5780）、TURN 客户端、NAT-PMP / PCP 自带，不需要再拼 libjuice + coturn；
- **带着自己协议的服务端**：`tlv` 带编号字段编解码、`Codec` 分帧、过滤器链、KCP 可靠 UDP 传输，和 TCP 用同一个 `Stream` 抽象；
- **跨平台一致**：Windows x86_64、Linux x86_64/aarch64、Android arm64-v8a、macOS arm64、iOS arm64，同一份 CMake；
- **写 Go 风格的 C++**：`Task` / `Channel` / `Select` / `Context` / `ErrGroup` / `WaitGroup`，协程帧按作用域销毁；
- **PCDN 与信令**：信令通道、资源目录同步、节点块缓存与调度、两级校验，仓库里都有实现。

## 环境与平台

- 语言 / 编译器：**C++23**，GCC ≥ 11、Clang ≥ 16、MSVC ≥ 19.35（VS 2022 17.5）；低于门槛时 configure 直接报人话错误。无第三方依赖（除 libuv 本身）；库目标默认以 `-fno-exceptions` / `/EHs-c-` 编译
- libuv：**v1.53.0**（CMake 默认，可用 `UVPP_LIBUV_TAG` 改）；最低 1.41.0
- 平台与架构：Windows x86_64、Linux x86_64 / aarch64、Android arm64-v8a、macOS arm64、iOS arm64（细节见 `docs/SUPPORTED_PLATFORMS.md`）

## 快速开始

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

CMake 接入（FetchContent / `find_package` / `add_subdirectory`）、最小示例、逐模块 API 与线程约束见 [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md)；全部示例在 `examples/`。

## 时钟与定时器

`uvpp::clock`（`include/uvpp/core/clock.h`）提供两类单调时钟：

| 场景 | 时钟 | 用法 |
| --- | --- | --- |
| 协议超时：KCP/QUIC 重传、心跳、RTT、ICE/P2P 探测、限速、优雅关闭 | `clock_type::uptime`（默认，休眠暂停） | `Timer::Start(delay, cb)` / `Loop::RunAfter(delay, cb)` / `clock::uptime_ns()` |
| 跨休眠业务截止：会话有效期、离线/部署任务、缓存 TTL | `clock_type::continuous`（休眠继续计时） | `Timer::Start(delay, cb, clock_type::continuous)` / `Loop::RunAfter(delay, cb, clock_type::continuous)` / `clock::continuous_ns()` |
| 日志与自然时间对齐 | 墙钟 | `UnixMillis()` / `FormatRfc3339()` |

```cpp
auto timer = uvpp::Timer::Create(loop.get(), {uvpp::clock_type::continuous, false});
timer->Start(std::chrono::minutes(30), []() { /* 会话过期 */ });
auto caps = uvpp::clock::Capabilities();   // 后端名称与 continuous_degraded
```

读取失败返回带负 libuv 错误码的 `Result<Nanos>`（绝不返回伪造的 0）；`continuous` 定时器在冻结恢复后的下一次 loop 迭代开始补偿：一次性定时器按 deadline 顺序各触发一次，重复定时器合并错过周期推进到下一个未来周期；不承诺后台唤醒。

## 文档地图

| 文档 | 内容 |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | 完整 API 参考：错误模型、类型后缀与选型、能力一览、逐模块说明与示例 |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | 性能实测：方法、每轮数字、syscall 开销、上限与剩余空间 |
| [`docs/DESIGN.md`](docs/DESIGN.md) | 设计契约与取舍 |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Go 风格协程层用法 |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | 部署与运行 |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC 三栈实测评估 |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | 平台支持与基线 |
| [`CHANGELOG.md`](CHANGELOG.md) | 逐版本变更 |

README 之外的文档目前均为中文。

## 许可

MIT，见 `LICENSE`。uvpp 静态或动态链接了 libuv（MIT），分发二进制时需要一并附上 libuv 的许可声明；更细的来源与义务见 `THIRD_PARTY_NOTICES.md`。
