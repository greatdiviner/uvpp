# uvpp

**libuv 之上的 C++23 协程网络栈。** 句柄由 `std::shared_ptr` 拥有、析构即关；协程层（`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`）写起来像 Go；**全库不用 C++ 异常**——错误只有 libuv 的负错误码与 `uvpp::Result<T>`，没有别的。

一套 API 覆盖 TCP、UDP、Unix 管道、KCP、HTTP/1.1、WebSocket、TLS、DTLS 1.2、ICE / STUN / TURN、NAT-PMP / PCP、信令通道与 PCDN 资源目录。

[English](README.md) · [完整 API 参考](docs/API-REFERENCE.md) · [设计](docs/DESIGN.md) · [性能实测](docs/BENCH-IO-PATH.md) · [变更记录](CHANGELOG.md)

## 实测性能

单核、loopback、同一台 2 vCPU 的虚拟机，服务端与客户端各绑一核（`taskset`），交替多轮取中位：

| 场景 | uvpp | 对照 | 比值 |
| --- | --- | --- | --- |
| HTTP/1.1 keep-alive，1 KiB 响应 | **115,833 QPS** | nginx 1.18（静态文件、`sendfile on`）66,167 QPS | **175%** |
| 裸 echo，64 B 一次一往返 | **220,517 QPS** | 手写 epoll 参考实现（约 200 行 C）134,375 QPS | **164%** |
| HTTP/1.1 gzip，1 KiB 响应 | **61,500 QPS** | nginx 1.18（`gzip on`，6 级）51,500 QPS | **119%** |
| WebSocket echo，4 KiB 文本帧 | **108,000 条/秒** | uWebSockets（关闭压缩）126,000–161,000 | **70–85%** |

怎么读这些数字：

- HTTP 那一行是**三组独立测量**的中位比值：161% / 197% / 175%；uvpp 侧样本 103k–159k（±20%），所以只引用中位，不引用单次最大值。
- nginx 各轮绝对值也会漂（66k–71k）。**跨时间不可比**，只认同窗口交替。
- 这台 2 vCPU 的机器上，**4 个连接就到平台**（112,519 QPS），加到 128 个连接仍在 106k–117k——单核已经打满，不是并发或调度不够。
- io_uring 实测不划算（socket 路径峰值 1.23 倍、中位 0.95 倍），传输层没有换；用户态还能抠的约 2–3%，在 ±20% 噪声下测不出来，没有改。
- WebSocket 是唯一一项竞品领先的指标：4 KiB 帧是 uWebSockets 的 70–85%，因为 `ReadMessage` 交给调用方的是自有字符串（两次拷贝），而 uWebSockets 在读缓冲上就地解析；64 KiB 帧则持平。这组数字还取决于 pipeline 深度——1 测的是往返延迟，8–16 才是吞吐，两者差一倍以上。
- 所以 **175% 是「单核 + libuv + TCP loopback」的上限**。要更高得换前提：多核（`LoopPool` + `UV_TCP_REUSEPORT`，代码路径已现成）或换传输层。方法与原始数据见 [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)。

## 和别的库差在哪

一句话：**libuv 之上的 C++23 协程网络栈**，不是"又一个 RAII 包装"。除了 TCP/UDP/pipe/KCP/HTTP/WS，它还带 ICE/STUN/TURN 穿透、信令通道、PCDN 节点块缓存——这三块在 C++ 生态里没有能直接装上的平替。心智模型接近 Go：`net.Dialer` 对应 `Dialer`，`pion` 对应 `ice::Agent`，`http.Server` 对应 `http::Server`。

| 你现在的选择 | 它擅长什么 | uvpp 的差别 |
| --- | --- | --- |
| **uvw** | libuv 的 RAII 包装，header-only，C++17 | uvpp 多出协程（`Task`/`Channel`/`WaitGroup`/`UVPP_GO`）、六种传输统一的 `Client`/`Server`/`Session` 门面、HTTP/WS/KCP、ICE 与信令 |
| **Boost.Asio（+ Beast）** | 成熟的 reactor、执行器与生态，HTTP/WS 靠 Beast | uvpp 没有模板展开的心智负担；错误模型只有一种（`int` 错误码 + `Result<T>`，全库禁异常并有 CI 强制）；KCP 与 NAT 穿透自带，Asio 侧要自己拼 |
| **Drogon / Pistache** | 开箱即用的 HTTP 框架（路由、ORM、模板、AOP） | uvpp 只做传输与协议、不做 ORM/模板；反过来它能给你 pipe/KCP/UDP/WS 与 NAT 穿透，Drogon 不给 |
| **libjuice / libnice + coturn** | ICE、TURN，纯 C | uvpp 内置 ICE（RFC 8445）、RFC 5780 映射/过滤行为探测、NAT-PMP/PCP、TURN 客户端，且与信令、传输共用一套协程与错误码 |
| **Seastar** | share-nothing 的极限吞吐 | uvpp 走 libuv 单 loop + `LoopPool`（`SO_REUSEPORT` 每 worker 一监听），跨 Windows/macOS/iOS/Android，不需要专用内核调优 |
| **nginx / 裸 epoll** | 成熟、稳定、零依赖的 HTTP 服务与事件循环 | uvpp 在单核 HTTP 吞吐上是 nginx 的 **175%**、是手写 epoll 参考实现的 **164%**（见上一节）；而且你能在同一套代码里加上 WebSocket、自定义二进制协议与 NAT 穿透 |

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
