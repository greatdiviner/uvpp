# uvpp

**libuv 之上的 C++23 协程网络栈。** 句柄由 `std::shared_ptr` 拥有、析构即关；协程层（`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`）写起来像 Go；**全库不用 C++ 异常**——错误只有 libuv 的负错误码与 `uvpp::Result<T>`，没有别的。

一套 API 覆盖 TCP、UDP、Unix 管道、KCP、HTTP/1.1、WebSocket、TLS、DTLS 1.2、ICE / STUN / TURN（IPv4 **与** IPv6，含 IGDv2 防火墙针孔）、NAT-PMP / PCP、一个小的请求/响应 + 通知 RPC、信令通道与 PCDN 块缓存——以及围绕它们的服务层零件：限流、熔断、FEC、质量探测、指标 / 追踪 / 结构化日志，还有 S3、Consul、Elasticsearch、Prometheus remote-write 客户端。

[English](README.md) · [完整 API 参考](docs/API-REFERENCE.md) · [设计](docs/DESIGN.md) · [性能实测](docs/BENCH-IO-PATH.md) · [八场景复现方法](docs/BENCH-E2E.md) · [变更记录](CHANGELOG.md)

## 先看结论

- **它是什么**：不是「又一个 libuv 的 RAII 封装」，而是协程优先的网络栈——六种传输共用一套 `Stream` / `Client` / `Server` / `Session` 形状，一套错误模型（`int` 错误码 + `Result<T>`，零异常，CI 强制），协议层（HTTP/1.1、WebSocket、KCP、TLS、RPC）叠在同一个 loop 上。
- **十二个模块，一个依赖**：`core`（协程、缓冲、编解码、`LoopPool`）、`transport`（TCP/UDP/管道/KCP/TLS/DTLS）、`web`（HTTP/WS 客户端与服务端）、`p2p`（ICE/STUN/TURN、NAT、IPv6）、`rpc`、`signaling`、`pcdn`、`store`、`resilience`（限流、熔断、FEC、质量）、`observability`（指标、追踪、日志）、`integrations`（S3/Consul/ES/Prometheus）、`platform`。libuv 是唯一的第三方运行时依赖。
- **赢在哪里**：每个场景都对着该场景最强的竞品测，八个工作负载里六个领先（**122%–212% QPS**）、两个持平（99% 与 106%）；**每一个**场景的单请求 CPU 都低于竞品或与之相当：**0.45x–1.09x**。
- **差得最多的几格**：WebSocket/WSS 开 `permessage-deflate` 是 uWebSockets 的 **2.0–2.1 倍**，CPU 只要它的 **0.45–0.47x**；普通 HTTP/1.1 长连接是 nginx 的 **149%**，CPU 只要 **0.64x**。
- **为什么**：优势来自系统调用，不是微技巧。uvpp 合并写（一次 `write` 覆盖多条响应）、直接从 libuv 的缓冲里解析，所以 `sys` 是 **3.4–4.5 µs/请求，而 nginx 是 6.6–7.6 µs**；压缩上它遵守客户端真正要求的 `no_context_takeover`，uWebSockets 不遵守。

## 实测性能

单机 2 vCPU 虚机，双方各占一核、回环、服务端 cpu0 客户端 cpu1（`taskset`），**同一窗口内交替三轮**取中位。CPU 取服务端进程自报的 `user`+`sys`（`/proc`），按完成的请求数除算。

| 场景 | uvpp QPS | 竞品 QPS | QPS | uvpp CPU/请求 | 竞品 CPU/请求 | CPU |
| --- | --- | --- | --- | --- | --- | --- |
| HTTP/1.1 长连接，1 KiB | **117,836** | nginx 1.18 78,942 | **149%** | **6.33 µs** | 9.92 µs | **0.64x** |
| HTTP/1.1 + gzip，1 KiB | **70,290** | nginx 1.18 52,593 | **134%** | **12.34 µs** | 15.31 µs | **0.81x** |
| HTTPS 长连接，1 KiB | **81,425** | nginx 1.18 65,754 | **124%** | **9.84 µs** | 12.58 µs | **0.78x** |
| HTTPS + gzip，1 KiB | **52,481** | nginx 1.18 42,889 | **122%** | **15.70 µs** | 19.38 µs | **0.81x** |
| WebSocket 回声，4 KiB 帧 | 149,443 | uWebSockets 151,605 | 99% | 3.88 µs | **3.57 µs** | 1.09x |
| WebSocket + permessage-deflate，4 KiB | **115,692** | uWebSockets 54,671 | **212%** | **7.94 µs** | 17.66 µs | **0.45x** |
| WSS 回声，4 KiB 帧 | **118,256** | uWebSockets 111,510 | **106%** | 6.88 µs | **6.38 µs** | 1.08x |
| WSS + permessage-deflate，4 KiB | **103,505** | uWebSockets 51,241 | **202%** | **8.88 µs** | 18.75 µs | **0.47x** |

`user` / `sys` 拆分，单位 µs/请求（上表 CPU 列是两者之和）：

| 场景 | uvpp user | uvpp sys | 竞品 user | 竞品 sys |
| --- | --- | --- | --- | --- |
| HTTP/1.1 长连接 | 2.89 | 3.44 | 3.12 | 6.80 |
| HTTP/1.1 + gzip | 8.28 | 4.06 | 8.67 | 6.64 |
| HTTPS 长连接 | 5.78 | 4.06 | 5.86 | 6.72 |
| HTTPS + gzip | 11.25 | 4.45 | 11.80 | 7.58 |
| WebSocket 回声 | 0.97 | 2.91 | 0.66 | 2.91 |
| WebSocket + deflate | 6.53 | 1.41 | 16.38 | 1.28 |
| WSS 回声 | 4.38 | 2.50 | 3.41 | 2.97 |
| WSS + deflate | 7.47 | 1.41 | 17.31 | 1.44 |

这些数字怎么读：

- 每一行都是**同一窗口内交替三轮的中位**——uvpp 与竞品交替跑，两边吃到的是同样的宿主机状态。**跨窗口的数字不可比**：这台虚机上单请求成本在一天之内漂移超过 2 倍（同一个二进制、同一个竞品），所以只有并排测出来的比值有意义。
- nginx 那一列只有在文档根目录位于 **tmpfs** 时才是公平的。nginx 1.18 默认不开 `open_file_cache`，放在 overlay 文件系统上时每请求要付 `stat`+`open`+`read`+`close`，把引擎本身埋掉、只报出 1,390 QPS；同一个 nginx 放在 tmpfs 上是 78,942。
- **两格 WebSocket 明文是唯一没有领先的**，而且差距都落在用户态而不是系统调用：uvpp 的 `sys` 比 uWebSockets 低（WSS 上 2.50 对 2.97），差的是帧层与回声回路的每消息固定开销 +0.31 µs（WS）与 +0.97 µs（WSS）。由 deflate 循环主导的压缩 WebSocket 反过来领先 2 倍。
- HTTP 的领先几乎全在 `sys`：**3.4–4.5 µs/请求，而 nginx 是 6.6–7.6 µs**，来自合并写——一次 `write` 覆盖多条响应。HTTPS 下 `user` 与 nginx 持平（5.78 对 5.86），优势仍然全在系统调用侧。
- 压缩的领先是语义带来的，不是偶然：按 `no_context_takeover`（浏览器请求的语义，也是 uvpp 的默认）每条消息都要用干净的 zlib 窗口；uvpp 遵守，uWebSockets 改为保留滑动窗口——代价更低，但不是客户端要求的。即便这样 uvpp 在 `user` 和 `sys` 上都更快。
- io_uring 测过并否决（socket 上峰值 1.23x、中位 0.95x），所以传输层没有替换。要越过这些数字等于换前提：加核（`LoopPool` + `UV_TCP_REUSEPORT`，代码路径已经在了），而不是继续抠微优化。
- 八个场景之外，早前窗口测过：裸 TCP 64 B 回声 **220,517 QPS**，手写 epoll 参考实现（约 200 行 C）134,375 QPS，**164%**。方法与逐轮原始数据见 [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)。

### 最新复核（2026-12-28）

上面的表是记录下来的基准窗口。2026-12-28 用同一个脚本在一个新窗口里复测了 WebSocket 四格；HTTP 那半**当天无法判定**——`pairbench.sh` 在四个 HTTP 格上都返回「噪声过大」（qps 的 MAD 折合最高 66 µs，这台虚机当天在与其他负载抢核），所以那些数字没有被采用。

| 场景（2026-12-28 窗口） | uvpp QPS | 竞品 QPS | QPS | uvpp CPU/请求 | 竞品 CPU/请求 | CPU |
| --- | --- | --- | --- | --- | --- | --- |
| WebSocket 回声，4 KiB 帧 | 267,485 | uWebSockets 258,937 | 103% | 2.66 µs | **2.50 µs** | 1.06x |
| WebSocket + permessage-deflate，4 KiB | **129,976** | uWebSockets 44,448 | **292%** | **6.94 µs** | 21.62 µs | **0.32x** |
| WSS 回声，4 KiB 帧 | **163,540** | uWebSockets 110,886 | **147%** | **5.56 µs** | 7.16 µs | **0.78x** |
| WSS + permessage-deflate，4 KiB | **128,980** | uWebSockets 42,626 | **303%** | **7.34 µs** | 22.50 µs | **0.33x** |

方向与基准一致：明文两格余量更小、压缩两格余量更大。**这些 QPS 与上表不可比**——不同窗口；只有这张表内部的比值有意义。

## 与其他库的区别

一句话：**libuv 之上的 C++23 协程网络栈**，不是「又一个 RAII 封装」。除 TCP/UDP/管道/KCP/HTTP/WS 之外，它还带 ICE/STUN/TURN 穿透、信令通道和 PCDN 块缓存——这三块在 C++ 生态里没有可直接替换的实现。心智模型是 Go 的：`net.Dialer` 对应 `Dialer`，`pion` 对应 `ice::Agent`，`http.Server` 对应 `http::Server`。

| 你可能改用 | 它擅长什么 | uvpp 的不同 |
| --- | --- | --- |
| **uvw** | libuv 的 RAII 封装，header-only，C++17 | uvpp 加了协程（`Task`/`Channel`/`WaitGroup`/`UVPP_GO`）、跨六种传输统一的 `Client`/`Server`/`Session` 门面、HTTP/WS/KCP、ICE 与信令 |
| **Boost.Asio（+ Beast）** | 成熟反应器、执行器与生态；HTTP/WS 用 Beast | 没有模板膨胀税；只有一套错误模型（`int` 错误码 + `Result<T>`，全库无异常，CI 强制）；KCP 与 NAT 穿透内置，Asio 需要自己拼 |
| **Drogon / Pistache** | 全家桶式 HTTP 框架（路由、ORM、模板、AOP） | uvpp 只做传输与协议，不带 ORM 与模板；换来的是管道/KCP/UDP/WS 与 NAT 穿透，这些 Drogon 没有 |
| **libjuice / libnice + coturn** | ICE、TURN，纯 C | uvpp 内置 ICE（RFC 8445）、RFC 5780 映射/过滤行为探测、IPv6 SSDP 发现与 IGDv2 针孔、NAT-PMP/PCP 与 TURN 客户端，与信令、各传输共用同一套协程层和错误模型 |
| **brpc / gRPC** | 带 IDL、流式与代码生成的完整 RPC 框架 | uvpp 只有一个小巧的请求/响应 + 通知 RPC，跑在任意 `Stream`（TCP、KCP、TLS、管道）上，不需要 protobuf 或 HTTP/2 那套机械——够做内部控制通道，且与数据面同一个 loop |
| **用一堆库拼** | Prometheus client、S3 SDK、Consul client、日志库，各自带自己的 loop 和线程池 | uvpp 的 `observability` 与 `integrations` 就是同一套协程栈：带抓取端点的指标、追踪、结构化/MMAP 日志、S3（SigV4）、Consul、Elasticsearch 与 Prometheus remote-write，都跑在你已经在跑的 loop 上 |
| **Seastar** | share-nothing 极限吞吐 | uvpp 用 libuv loop + `LoopPool`（每个 worker 一个 `SO_REUSEPORT` 监听），跑在 Windows/macOS/iOS/Android 上，且不需要内核调参 |
| **nginx / 手写 epoll** | 成熟、稳定、无依赖的 HTTP 服务器与事件循环 | 单核 HTTP 上 uvpp 是 nginx 的 **149%**、CPU 只要 **0.64x**；裸回声上是手写 epoll 参考实现的 **164%**（见上一节）——而同一套代码还能加 WebSocket、自定义二进制协议和 NAT 穿透 |

**以下情况不要用 uvpp**：

- 只需要一个 HTTP 服务器——Drogon 功能面更宽，或者直接用 nginx；
- 需要 HTTP/2 或 HTTP/3——这里只有 HTTP/1.1 与 WebSocket（QUIC 评估并实测过，见 `docs/QUIC-EVAL.md`，默认关闭）；
- 工具链还卡在 C++17——没有协程，uvpp 的主要价值就没了，用 uvw；
- 需要多核线性扩展吞吐——单核已经到顶（`docs/BENCH-IO-PATH.md`）；要更高就靠进程级 `LoopPool` + `SO_REUSEPORT`，或换到 io_uring / Seastar 那条路；
- 需要在 Windows 上撑 10 万连接——支持，但只有 Linux x86_64 做过压测（`docs/HTTP-WS-TLS-AUDIT-FINAL.md`）。

## 适用场景

- **长连接网关 / 前端**：HTTP/1.1、WebSocket 与自己的二进制协议跑在一个 loop 上，配 `Session`/`GracefulStop` 收尾。
- **P2P 与 NAT 穿透**：ICE（RFC 8445）、STUN 行为探测（RFC 5780）、TURN 客户端、NAT-PMP / PCP、IPv4 **与** IPv6 SSDP 发现（`ff02::c` 上的防火墙 ST、IGDv2 `AddPinhole` / 续期 / 释放）——不用拼 libjuice + coturn。
- **不止一个核**：`LoopPool` + `UV_TCP_REUSEPORT` 让每个 worker 在同一端口上各有一个监听器；`examples/web/pooled_ws_server.cc` 就是压测用的回声服务加这两行（`--workers N`）。
- **自有协议的服务端**：`tlv` 标签编解码、`Codec` 分帧、过滤器链、KCP 可靠 UDP——都在与 TCP 相同的 `Stream` 抽象之后。
- **跨平台一致**：Windows x86_64、Linux x86_64/aarch64、Android arm64-v8a、macOS arm64、iOS arm64——一套 CMake。
- **Go 风格的 C++**：`Task` / `Channel` / `Select` / `Context` / `ErrGroup` / `WaitGroup`，协程帧随作用域销毁。
- **PCDN 与信令**：信令通道、资源目录同步、节点块缓存与调度、两级校验——都在仓库里实现。

## 环境与平台要求

- 语言 / 编译器：**C++23**，GCC ≥ 11、Clang ≥ 16、MSVC ≥ 19.35（VS 2022 17.5）；低于此版本 configure 会给出通俗的报错。除 libuv 无第三方依赖；库目标默认带 `-fno-exceptions` / `/EHs-c-` 编译。
- libuv：**v1.53.0**（CMake 默认，可用 `UVPP_LIBUV_TAG` 覆盖）；最低 1.41.0。
- 平台与架构：Windows x86_64、Linux x86_64 / aarch64、Android arm64-v8a、macOS arm64、iOS arm64（详见 `docs/SUPPORTED_PLATFORMS.md`）。

## 快速开始

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

CMake 集成（FetchContent / `find_package` / `add_subdirectory`）、最小示例、各模块 API 与线程规则见 [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md)；可直接运行的示例在 `examples/`。

## 时钟与定时器

uvpp 通过 `uvpp::clock`（`include/uvpp/core/clock.h`）暴露两个单调时钟：

| 需求 | 时钟 | 示例 |
| --- | --- | --- |
| 协议超时：KCP/QUIC 重传、心跳、RTT、ICE/P2P 探测、限速、优雅退出 | `clock_type::uptime`（默认；设备休眠期间暂停） | `Timer::Start(delay, cb)` / `Loop::RunAfter(delay, cb)` / `clock::uptime_ns()` |
| 跨休眠计算的业务期限：会话 TTL、离线/部署任务、缓存 TTL | `clock_type::continuous`（设备休眠期间继续走） | `Timer::Start(delay, cb, clock_type::continuous)` / `Loop::RunAfter(delay, cb, clock_type::continuous)` / `clock::continuous_ns()` |
| 日志与自然时间对齐 | 墙钟 | `UnixMillis()` / `FormatRfc3339()` |

```cpp
auto timer = uvpp::Timer::Create(loop.get(), {uvpp::clock_type::continuous, false});
timer->Start(std::chrono::minutes(30), []() { /* session expired */ });
auto caps = uvpp::clock::Capabilities();   // backend names + continuous_degraded
```

时钟读取返回 `Result<Nanos>`，失败时带 libuv 的负错误码（绝不返回假的 0）。`continuous` 定时器在唤醒后于下一个 loop 迭代开始时补偿：一次性定时器按期限顺序触发一次，重复定时器把错过的周期合并到下一个未来周期。不承诺后台唤醒。

## 文档地图

| 文档 | 内容 |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | 完整 API 参考：错误模型、类型后缀与选型、能力表、各模块细节与示例 |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | 性能实测：方法、逐轮数据、系统调用成本、上限与剩余空间 |
| [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) | 八场景端到端矩阵：工作量、`scripts/bench-regression.sh`、只给比值的基线表，以及三条会让一次测量作废的陷阱 |
| [`docs/DESIGN.md`](docs/DESIGN.md) | 设计契约与取舍 |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Go 风格协程层的用法 |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | 部署与运维 |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC 协议栈评估 |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | 平台支持与基线 |
| [`CHANGELOG.md`](CHANGELOG.md) | 变更记录 |

README 以下的所有文档目前均为中文。

## 许可证

MIT，见 `LICENSE`。uvpp 以静态或动态方式链接 libuv（MIT）；二进制分发须附 libuv 的许可声明，详见 `THIRD_PARTY_NOTICES.md`。
