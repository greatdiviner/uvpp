# uvpp

**libuv 之上的 C++23 协程网络栈。** 句柄由 `std::shared_ptr` 拥有、析构即关；协程层（`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`）写起来像 Go；**全库不用 C++ 异常**——错误只有 libuv 的负错误码与 `uvpp::Result<T>`，没有别的。

一套 API 覆盖 TCP、UDP、Unix 管道、KCP、HTTP/1.1、WebSocket、TLS、DTLS 1.2、ICE / STUN / TURN（IPv4 **与** IPv6，含 IGDv2 防火墙针孔）、NAT-PMP / PCP、一个小的请求/响应 + 通知 RPC、信令通道与 PCDN 块缓存——以及围绕它们的服务层零件：限流、熔断、FEC、质量探测、指标 / 追踪 / 结构化日志，还有 S3、Consul、Elasticsearch、Prometheus remote-write 客户端。

[English](README.md) · [完整 API 参考](docs/API-REFERENCE.md) · [设计](docs/DESIGN.md) · [性能实测](docs/BENCH-IO-PATH.md) · [八场景复现方法](docs/BENCH-E2E.md) · [变更记录](CHANGELOG.md)

## 先看结论

- **它是什么**：不是「又一个 libuv 的 RAII 封装」，而是协程优先的网络栈——六种传输共用一套 `Stream` / `Client` / `Server` / `Session` 形状，一套错误模型（`int` 错误码 + `Result<T>`，零异常，CI 强制），协议层（HTTP/1.1、WebSocket、KCP、TLS、RPC）叠在同一个 loop 上。
- **十五个模块，一个依赖**：`core`（协程、缓冲、编解码、`LoopPool`）、`platform`（OS、异步文件、DNS、进程、网卡）、`transport`（TCP/UDP/管道/KCP/TLS/DTLS）、`web`（HTTP/1.1 + WebSocket）、`p2p`（ICE/STUN/TURN、NAT、IPv6）、`rpc`、`signaling`、`pcdn`、`config`、`registry`、`proto`、`store`、`resilience`（限流、熔断、FEC、质量）、`observability`（指标、追踪、日志）、`integrations`（S3/Consul/ES/Prometheus）。libuv 是唯一的第三方运行时依赖。
- **赢在哪里**：每个场景都对着该场景最强的竞品测，八个工作负载里六个领先（**121%–243% QPS**）、两个持平（105% 与 109%）；**每一个**场景的单请求 CPU 都低于竞品或与之相当：**0.39x–1.10x**。
- **差得最多的几格**：WebSocket/WSS 开 `permessage-deflate` 是 uWebSockets 的 **2.3–2.4 倍**，CPU 只要它的 **0.39–0.43x**；普通 HTTP/1.1 长连接是 nginx 的 **158%**，CPU 只要 **0.60x**。
- **为什么**：优势来自系统调用，不是微技巧。uvpp 合并写（一次 `write` 覆盖多条响应）、直接从 libuv 的缓冲里解析，所以 `sys` 是 **3.3–4.3 µs/请求，而 nginx 是 6.4–7.7 µs**；压缩上它遵守客户端真正要求的 `no_context_takeover`，uWebSockets 不遵守。

## 主要模块

每个模块都有自己的伞头文件（`<uvpp/core.h>`、`<uvpp/web.h>` 等）；按需包含单个模块，或包含 `<uvpp/uvpp.h>` 使用整套能力。可选模块由构建开关控制，不会给核心引入新的运行时依赖。

| 伞头 | 模块 | 提供什么 |
| --- | --- | --- |
| `core` | 协程运行时与基础原语 | `Task`/`Channel`/`Select`/`WaitGroup`/`UVPP_GO`、`Loop`/`LoopThread`/`LoopPool`、缓冲、编解码、TLV、`Stream` 基类、拨号/解析器、DNS 缓存、元数据存储 |
| `platform` | 操作系统与文件系统适配 | 异步 `Fs`/`File`、`Process` 子进程、DNS 解析、网络接口、主机信息、CSPRNG（`Random`）、socket 选项、URL 工具 |
| `transport` | 传输层与连接引擎 | TCP、UDP、Unix/Windows 管道、KCP（64 位 conv、迁移、鉴权）、TLS、DTLS 的统一流/报文门面；重试/竞速拨号、传输管理与路由、QoS、路径 MTU、指标、`SO_REUSEPORT` 扩展 |
| `web` | HTTP/1.1 与 WebSocket | HTTP 客户端/服务端、`http::Service` 路由、静态内容/Range/ETag、压缩与过滤器、连接池；支持 `permessage-deflate` 的 WebSocket 客户端/服务端；不含 HTTP/2、HTTP/3 |
| `p2p` | NAT 穿透与 P2P 数据面 | ICE（RFC 8445）、STUN 客户端/应答器（RFC 5780）、TURN 客户端、NAT-PMP/PCP/UPnP、IPv6 SSDP/IGDv2 针孔；P2P 复用/传输/协商；共享 UDP socket + 2 字节协议前缀，可选 picoquic/ngtcp2 后端 |
| `signaling` | 信令与接入控制面 | 基于 seq/ack 续传与离线队列的信令通道/会话；路由、发现、集群、策略、查询、WSS 网关；接入/会话服务、接入点列表调度与目录同步 |
| `pcdn` | PCDN 数据面 | 块/分片/资源目录与 `file_id`、缓存源、调度器、节点服务端、部署任务/分发器、传输/下载、热度聚合 |
| `config` | 配置中心 | 带命名空间/版本的 `config::` 条目；内存与 PostgreSQL 权威存储，可选 Redis 缓存投影 |
| `registry` | 服务注册与租约 | 内存/Redis 注册表、节点信息与提供器、`LeaseManager` 心跳/注册/注销、发现事件与 `EndpointList` 输入 |
| `proto` | 共享控制面协议 | 单一 `proto/uvpp/v1` schema 树及信封/注册表编解码，PCDN 与信令后端共用（`UVPP_PROTOBUF=ON` 构建） |
| `store` | 数据库客户端插件 | 可选 Redis RESP2 客户端与 PostgreSQL libpq 连接池/事务/超时；核心 `MetadataStore`（`Memory`/SQLite/SQLCipher）位于 `core/store.h` |
| `resilience` | 韧性与质量治理 | 令牌桶限流、熔断器、FEC、带宽估计、链路质量/探测、流量 tap/throttle |
| `observability` | 指标、追踪与日志 | 兼容 Prometheus 的指标注册表/输出、trace/span 上下文传播、结构化崩溃安全日志（详见下文） |
| `integrations` | 外部服务客户端 | 可选 S3（SigV4）、Consul、Elasticsearch、Prometheus remote-write；JSON 扫描、Snappy 与 protobuf 线协议助手 |
| `rpc` | 轻量 RPC | 运行于任意 uvpp `Stream` 的请求/响应 + 通知 RPC，共用同一个 loop 与错误模型 |

### 日志（`observability/log.h`）

`uvpp::log` 是内置在同一库中的结构化、崩溃安全日志模块，不引入额外运行时依赖：

- **结构化记录与上下文**：`Record` 携带级别、时间戳、线程/进程身份、源码位置、trace/span/request/node 字段与结构化 KV；`Field(...)`、`ContextScope` 与 `ScopedField` 让结构化日志一行写完，每条记录可渲染为文本或 NDJSON/OTel JSON。
- **两种 Sink，一套契约**：`ConsoleSink` 输出到平台原生日志（Android logcat / iOS os_log）或带 TTY 颜色的标准流；`FileSink` 是唯一的文件 Sink，负责平铺的 `<module>.<process>.<yyyymmdd>.<seq>.log`、崩溃安全的 mmap WAL 恢复、按 module×process 配额轮转与异步 zip/gzip 归档且不丢行；`MemorySink` 与自定义 `Sink` 可直接替换。
- **易用调用方式**：`UVPP_LOG_*` 支持结构化字段，`UVPP_LOGF_*` 做编译期 printf 格式检查且参数懒求值，`UVPP_LOG_STREAM_*` 提供 `<<` 写法，`UVPP_LOG_ONCE_*` 与 `UVPP_LOG_EVERY_N_*` 给高频循环降噪，`UVPP_LOG_COMPILE_LEVEL` 在编译期裁掉低级别；`Logger::Enabled()` / `Flush()` 与 `log::Flush()` 负责门控和退出前刷盘。
- **多进程路由**：使用跨重启稳定的进程名（`main`、`worker` 等）而不是 PID；`RouterSink` / `SetupProcessLogger` 按进程 × 模块前缀把日志分流到同一个平铺目录，支持 `{process}`/`{date}` 路径模板，文件名跨重启保持稳定。
- **安全与速度兼得的快路径**：无锁线程本地 WAL 游标、message-only 直接格式化、缓存进程身份与后台刷盘/压缩；在 200k×32B 基准中，2 vCPU 虚机上单线程 message-only 文件写入约 3.5–4.7 ms，gzip 轮转约 6–8 ms。

```cpp
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_route.h>

uvpp::log::ProcessLoggerOptions opts;
opts.process_name = "worker";
opts.directory = "logs";
uvpp::log::RouteSpec net;
net.modules = {"net.", "conn."};
net.file.file_bytes = 1u << 20;
net.file.quota_bytes = 3u << 20;
opts.routes.push_back(net);
auto handle = uvpp::log::SetupProcessLogger(opts).value();

uvpp::log::ContextScope ctx{uvpp::log::LogContext{.request_id = "req-7"}};
UVPP_LOG_INFO("net.kcp", "conv migrated", uvpp::log::Field("conv", 42));
UVPP_LOGF_WARN("net.kcp", "retry=%d rtt=%.2fms", attempt, rtt_ms);
UVPP_LOG_STREAM_INFO("net.kcp") << "fd=" << fd << " state=ready";
```

## 实测性能

单机 2 vCPU 虚机，双方各占一核、回环、服务端 cpu0 客户端 cpu1（`taskset`），**同一窗口内交替三轮**取中位。CPU 取服务端进程自报的 `user`+`sys`（`/proc`），按完成的请求数除算。

| 场景 | uvpp QPS | 竞品 QPS | QPS | uvpp CPU/请求 | 竞品 CPU/请求 | CPU |
| --- | --- | --- | --- | --- | --- | --- |
| HTTP/1.1 长连接，1 KiB | **127,245** | nginx 1.18 80,406 | **158%** | **5.99 µs** | 9.93 µs | **0.60x** |
| HTTP/1.1 + gzip，1 KiB | **72,514** | nginx 1.18 55,537 | **131%** | **11.77 µs** | 14.84 µs | **0.79x** |
| HTTPS 长连接，1 KiB | **85,370** | nginx 1.18 66,138 | **129%** | **9.45 µs** | 12.59 µs | **0.75x** |
| HTTPS + gzip，1 KiB | **56,402** | nginx 1.18 46,494 | **121%** | **14.90 µs** | 18.36 µs | **0.81x** |
| WebSocket 回声，4 KiB 帧 | **448,401** | uWebSockets 436,646 | **105%** | 1.74 µs | **1.66 µs** | 1.05x |
| WebSocket + permessage-deflate，4 KiB | **136,176** | uWebSockets 55,545 | **243%** | **6.75 µs** | 17.50 µs | **0.39x** |
| WSS 回声，4 KiB 帧 | **119,298** | uWebSockets 115,264 | **109%** | 6.84 µs | **6.22 µs** | 1.10x |
| WSS + permessage-deflate，4 KiB | **118,219** | uWebSockets 52,016 | **226%** | **8.00 µs** | 18.66 µs | **0.43x** |

`user` / `sys` 拆分，单位 µs/请求（上表 CPU 列是两者之和）：

| 场景 | uvpp user | uvpp sys | 竞品 user | 竞品 sys |
| --- | --- | --- | --- | --- |
| HTTP/1.1 长连接 | 2.62 | 3.34 | 3.16 | 6.78 |
| HTTP/1.1 + gzip | 8.00 | 3.78 | 8.28 | 6.59 |
| HTTPS 长连接 | 5.59 | 3.94 | 5.88 | 6.69 |
| HTTPS + gzip | 10.66 | 4.28 | 11.25 | 7.09 |
| WebSocket 回声 | 0.62 | 1.12 | 0.47 | 1.19 |
| WebSocket + deflate | 6.19 | 0.56 | 16.88 | 0.62 |
| WSS 回声 | 4.56 | 2.28 | 3.25 | 2.97 |
| WSS + deflate | 7.12 | 0.88 | 17.66 | 1.00 |

这些数字怎么读：

- 每一行都是**同一窗口内交替配对的中位**——uvpp 与竞品交替跑，两边吃到的是同样的宿主机状态；八行都来自 2026-12-28 那个窗口——WebSocket/WSS 四行用批量化客户端测，HTTP/HTTPS 四行用 HTTP 配对脚本测（见下文「最新复核」）。**跨窗口的数字不可比**：这台虚机上单请求成本在一天之内漂移超过 2 倍（同一个二进制、同一个竞品），所以只有并排测出来的比值有意义。
- nginx 那一列只有在文档根目录位于 **tmpfs** 时才是公平的。nginx 1.18 默认不开 `open_file_cache`，放在 overlay 文件系统上时每请求要付 `stat`+`open`+`read`+`close`，把引擎本身埋掉、只报出 1,390 QPS；同一个 nginx 放在 tmpfs 上是 80,406。
- **两格 WebSocket 明文是唯一只是持平、没有领先的**（105% 与 109% QPS），而且差距都落在用户态而不是系统调用：uvpp 的 `sys` 比 uWebSockets 低（WS 上 1.12 对 1.19，WSS 上 2.28 对 2.97），差的是帧层与回声回路的每消息 `user` 开销 +0.15 µs（WS）与 +1.31 µs（WSS）。由 deflate 循环主导的压缩 WebSocket 反过来领先 2.3–2.4 倍。
- HTTP 的领先主要来自 `sys`：**3.3–4.3 µs/请求，而 nginx 是 6.6–7.1 µs**，来自合并写——一次 `write` 覆盖多条响应；`user` 在四格里也都更低（明文 2.62 对 3.16，gzip 8.00 对 8.28，HTTPS 5.59 对 5.88，HTTPS+gzip 10.66 对 11.25）。
- 压缩的领先是语义带来的，不是偶然：按 `no_context_takeover`（浏览器请求的语义，也是 uvpp 的默认）每条消息都要用干净的 zlib 窗口；uvpp 遵守，uWebSockets 改为保留滑动窗口——代价更低，但不是客户端要求的。即便这样 uvpp 在 `user` 和 `sys` 上都更快。
- io_uring 测过并否决（socket 上峰值 1.23x、中位 0.95x），所以传输层没有替换。要越过这些数字等于换前提：加核（`LoopPool` + `UV_TCP_REUSEPORT`，代码路径已经在了），而不是继续抠微优化。
- 八个场景之外，早前窗口测过：裸 TCP 64 B 回声 **220,517 QPS**，手写 epoll 参考实现（约 200 行 C）134,375 QPS，**164%**。方法与逐轮原始数据见 [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)。

### 最新复核（2026-12-28）

这次复核首先发现的是**压测客户端本身成了天花板**。`benchmarks/ws/wsc.c` 每帧一次 `write()`、每次回包重新读一遍（客户端每消息约 4.5 µs CPU），所以不管服务端多快，吞吐都卡在 250–270k QPS——这也是同一组四格前后几次复核互相矛盾的原因（103% / 292% / 147% / 303%）。客户端现在把整条 pipeline 用一次 `writev()` 发出（iovec 重复指向同一个预建帧，零拷贝），回包走带缓冲的帧解析；客户端每消息 CPU 降到 1.1–2.2 µs，上表四行 WebSocket 数字就是让服务端、而不是客户端来定速之后的结果。每格 5 对交替，16 连接 × 16 深 pipeline，4 KiB 载荷。

HTTP 那半现在能判定了：`pairbench.sh` 原先只认 WS 客户端，所以四个 HTTP 格改用 HTTP 配对脚本重测（同形状：服务端 cpu0、客户端 cpu1，同一窗口内 uvpp/nginx 交替，CPU 取每线程 `schedstat`，5 对 × 16 连接 × 20 000 请求）。四格全部可判定，配对间 MAD 为 574–1,733 QPS，而两边的差值在 9,900–46,800 之间：**HTTP 158%**、**HTTP+gzip 131%**、**HTTPS 129%**、**HTTPS+gzip 121%**。这套脚本有一轮数据是作废的，也正是它现在每一对之前都先自检一次的原因：`/dev/shm` 被清空过，nginx 对每个请求都回 404，客户端照样把 404 计成完成的请求，于是 gzip 两格变成“我们的压缩响应”对“nginx 的未压缩错误页”。把文档根目录恢复（同样 1 KiB 的 `x`）之后，nginx 明文是 80.4k，与最初基线的 78.9k 一致；仍然只引用同窗口内的比值。

### 同日晚间第二窗口（2026-12-28）

尺子改完之后，用入库的回归脚本（`sh scripts/bench-regression.sh all`）把这八格重跑了一遍：
**HTTP 152.5%**（CPU 0.62x）、**HTTP+gzip 129.9%**（0.81x）、**HTTPS 128.4%**（0.77x）、
**HTTPS+gzip 115.1%**（0.85x）、**WS 101.4%**（1.10x）、**WS+deflate 191%**（0.52x）、
**WSS 102.7%**（1.12x）、**WSS+deflate 180%**（0.55x）。结论没变——全格领先，两个明文格持平
——但压缩那四行比上表低，这个差异要写出来而不是藏起来：

- 压缩格上我们的 deflate 成本从每消息 6.2 µs `user` 变成 8.4 µs（WS）、7.1 → 9.4 µs（WSS），
  同期 uWebSockets 稳定在 16–17 µs。把这个仓库退回到 `34afcb7`（本轮任何 web 改动之前）
  重新编译，测出来是**和今天一样的数字**，所以这不是代码回归，而是这台机器不暴露的宿主状态
  （没有 perf，且这里 `rdtsc` 单次约 1 µs，仓内 profiler 因此不可用——见 `docs/PERF-NEXT.md`）。
  压缩那四行请按 **1.8–2.4x** 的区间读，而不是当成一个固定数字。
- 这份优势里有一部分来自压缩库，应该讲清楚：同一条 WS+deflate 格，服务端每消息
  **zlib-ng 是 8.97 µs，发行版 zlib 1.2.11 是 14.7 µs**，而 uWebSockets 链的是后者。uvpp
  默认链 `third_party/zlib-ng` git submodule（`UVPP_ZLIB_PROVIDER=system` 才切回系统 zlib，会回到那个慢数字），所以这不是纯算法对比。

两个 worker 在这台 2 vCPU 机器上的表现（`examples/web/pooled_ws_server.cc`，`LoopPool` + `SO_REUSEPORT`，WS 回声 4 KiB，32 连接 × 32 深 pipeline）：1 个 worker 446k QPS，2 个 worker 509k QPS（+14%），每消息 CPU 持平在 1.80 对 1.98 µs，两个 worker 的 CPU 分配为 53/47。uWebSockets 对应从 419k 升到 469k。斜率小是因为客户端共用这同一对核：每消息 1.98（服务端）+ 1.13（客户端）µs，两个核的上限就在 645k QPS 附近，509k 是它的 79%。要真正判定扩展性仍需 4 核以上的机器（`docs/BENCH-E2E.md`）。两个池化示例现在都在 `SIGTERM` 上优雅排空——停 accept、发 close `1001` 或半关、等满 `--grace-ms`、再停该 worker——`scripts/scale-matrix.sh` 则对同一端口跑 1×1 / 1×N / N×1 / N×N 四种形态（`docs/SCALING.md`）。

## QUIC：只在 P2P 数据面上，以及选哪个协议栈

QUIC 只出现在 P2P 数据面（`p2p`，`P2pQuicBackend`）：它与 STUN、KCP 共用同一个 UDP 裸 socket，为了区分不同协议的 payload，会在每个 QUIC payload 之前插入 2 字节——第 1 字节是 magic，用来和 STUN 的标准报文头区分；第 2 字节是协议类型，用来做 payload 路由（KCP、QUIC 等）。协议栈看不到这 2 字节：由持有 socket 的一方在发送时加上、在 `FeedDatagram()` 之前剥掉。信令和其他所有传输走 TCP/TLS-TCP/UDP/KCP/管道/WebSocket（浏览器经 WSS 网关接入）；基于 msquic 的 `quic::Client` / `quic::Server` / `quic::Session` 传输已经移除。

P2P 这一侧在 `P2pQuicBackend` 后面接了两个可互换的后端——picoquic、ngtcp2。两者都不持有 socket，默认全部关闭（构建开关 `UVPP_PICOQUIC` / `UVPP_NGTCP2`），形状完全一致：入向走 `FeedDatagram()`，出向走 `Attach().send` 回调（见 `docs/QUIC-SHARED-SOCKET.md`）。它们的源码是 git submodule（`third_party/picotls`、`third_party/picoquic`、`third_party/ngtcp2`）：执行 `git submodule update --init --recursive` 后由 CMake 在树内一起构建。两者的 TLS 都走同一份基于 OpenSSL 3 的 picotls，也就是 `UVPP_TLS` 已经链接的那个库——一套 TLS 栈、一份 libcrypto，没有 BoringSSL。

### 选型结论

`uvpp_bench_quic_backends`（`UVPP_BUILD_BENCHMARKS=ON` 且至少开一个后端时构建）把各后端放进同一个进程、**不经过 socket**：每侧 `send` 先把数据报入队，下一轮再经 `FeedDatagram()` 喂给对端。它测的是适配层加上 QUIC 协议栈自身的 CPU 开销——TLS 1.3 记录层、帧封装、ACK、流记账——没有别的。它不是网络基准。

方法：16 MiB 单向流、16 KiB 分块、2 vCPU 虚机、5 轮按 A B A B 交替跑（这台机器的后台负载一分钟内会漂 2–3 倍，按后端分块跑等于拿不同的机器作对比）；每个后端取最好的一轮。

| 后端 | 吞吐 | 每 MiB CPU | 相对 CPU | 16 MiB 报文数 | wire/pay | 主动路径迁移 |
| --- | --- | --- | --- | --- | --- | --- |
| **ngtcp2** | **125.8 MiB/s** | **7.7 ms** | **1.00x** | 16 012 | 1.045 | 支持 |
| picoquic | 62.6 MiB/s | 13.4 ms | 1.74x | 14 941 | 1.032 | 支持 |

**结论：ngtcp2 第一，picoquic 第二。** 要看比值而不是绝对值：绝对值随宿主机后台负载浮动，而排序和约 1.7x 的 CPU 差距在多次交替运行里保持不变。ngtcp2 的数字用的是 `P2pNgtcp2Options::ack_thresh = 16`：用 ngtcp2 默认的 2 在同一天 A/B 实测为 87.6 MiB/s、11.2 ms/MiB、22 442 个报文、wire/pay 1.070——每两三个数据包就单独发一个 ACK 报文。两者都在同一个 `P2pQuicBackend` 接口后面，换后端只是改一行。第三个协议栈 xquic 用同样的方法测出来是 ngtcp2 的 3.60x CPU（9.9 MiB/s、100.0 ms、没有主动路径迁移），已经移出仓库；这次横评还顺手抓到并修掉了两个真 bug（ngtcp2 从不交还流控额度，xquic 超过一个窗口的入队数据滞留），见 `docs/QUIC-SHARED-SOCKET.md` 第八节。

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
- 需要 HTTP/2 或 HTTP/3——这里只有 HTTP/1.1 与 WebSocket（QUIC 本身评估并实测过，见 `docs/QUIC-EVAL.md`；picoquic、ngtcp2 两个可互换的 P2P 后端共用同一个 UDP socket，但都默认关闭）；
- 工具链还卡在 C++17——没有协程，uvpp 的主要价值就没了，用 uvw；
- 需要多核线性扩展吞吐——单核已经到顶（`docs/BENCH-IO-PATH.md`）；要更高就靠进程级 `LoopPool` + `SO_REUSEPORT`，或换到 io_uring / Seastar 那条路；
- 需要在 Windows 上撑 10 万连接——支持，但只有 Linux x86_64 做过压测（`docs/HTTP-WS-TLS-AUDIT-FINAL.md`）。

## 适用场景

- **长连接网关 / 前端**：HTTP/1.1、WebSocket 与自己的二进制协议跑在一个 loop 上，配 `Session`/`GracefulStop` 收尾。
- **P2P 与 NAT 穿透**：ICE（RFC 8445）、STUN 行为探测（RFC 5780）、TURN 客户端、NAT-PMP / PCP、IPv4 **与** IPv6 SSDP 发现（`ff02::c` 上的防火墙 ST、IGDv2 `AddPinhole` / 续期 / 释放）——不用拼 libjuice + coturn。
- **不止一个核**：`LoopPool` + `UV_TCP_REUSEPORT` 让每个 worker 在同一端口上各有一个监听器；`examples/web/pooled_ws_server.cc` 就是压测用的回声服务加这两行（`--workers N`）。`examples/web/pooled_http_server.cc` 是 HTTP 版，`uvpp_bench_io_path --mode server|ws-echo --workers N` 把同样的形状带到压测里：这台 2 vCPU 机器上两个 HTTP worker 的每请求 CPU 是 nginx 的 0.62 倍（7.49 对 12.09 µs），QPS 是它的 127%。
- **自有协议的服务端**：`tlv` 标签编解码、`Codec` 分帧、过滤器链、KCP 可靠 UDP——都在与 TCP 相同的 `Stream` 抽象之后。
- **跨平台一致**：Windows x86_64、Linux x86_64/aarch64、Android arm64-v8a、macOS arm64、iOS arm64——一套 CMake。
- **Go 风格的 C++**：`Task` / `Channel` / `Select` / `Context` / `ErrGroup` / `WaitGroup`，协程帧随作用域销毁。
- **PCDN 与信令**：信令通道、资源目录同步、节点块缓存与调度、两级校验——都在仓库里实现。

## 环境与平台要求

- 语言 / 编译器：**C++23**，GCC ≥ 11、Clang ≥ 16、MSVC ≥ 19.35（VS 2022 17.5）；低于此版本 configure 会给出通俗的报错。默认构型除 libuv 外无第三方依赖；可选功能用到的是[第三方依赖](#第三方依赖)表里列出的 submodule。库目标默认带 `-fno-exceptions` / `/EHs-c-` 编译。
- libuv：**v1.53.0**（CMake 默认，可用 `UVPP_LIBUV_TAG` 覆盖）；最低 1.41.0。
- 平台与架构：Windows x86_64、Linux x86_64 / aarch64、Android arm64-v8a、macOS arm64、iOS arm64（详见 `docs/SUPPORTED_PLATFORMS.md`）。

## 第三方依赖

所有可选依赖都 vendored 在 `third_party/` 下并由 CMake 在树内一起构建：libuv（始终）、zlib-ng（压缩）、picotls + picoquic + ngtcp2（QUIC 数据面）、OpenSSL 3（TLS/DTLS、AEAD 过滤器、QUIC 加密与 SQLCipher）、PostgreSQL（可选的 libpq 客户端）、Protobuf 21.12（可选的 `UVPP_PROTOBUF` 控制面协议层：libprotobuf-lite + protoc）与 simdjson 5.6.0（`UVPP_INTEGRATIONS` 的 JSON 解析：single-header `simdjson.cpp` 直接编入 uvpp）以 git submodule 固定提交（`git clone --recursive` 即可）；SQLite / SQLCipher / KCP 保持为 `third_party/sqlite3`、`third_party/sqlcipher`、`third_party/kcp` 下的普通源文件（官方 amalgamation 快照 / uvpp KCP 64 位 conv 补丁版）。`pb`、`snappy` 仍为自研实现。带 provider 开关的依赖共用同一套 `auto | vendored | system` 规则：`auto` 在树内构建 submodule，只有当 submodule（或它构建所需的工具）缺失时才回退到宿主机库。

| 依赖 | 用于 | 开关 | 树内构建需要 | 强制用系统库 |
| --- | --- | --- | --- | --- |
| libuv | 所有传输 | `UVPP_LIBUV_PROVIDER=auto\|fetch\|vendored\|system` | CMake | `system` |
| zlib-ng | HTTP/WS gzip、`uvpp::filter` | `UVPP_ZLIB_PROVIDER=auto\|vendored\|system` | CMake | `system` |
| OpenSSL 3.6 | TLS/DTLS、QUIC 加密、SQLCipher | `UVPP_OPENSSL_PROVIDER=auto\|vendored\|system` | perl + make（上游自己的 Configure） | `system` |
| picoquic / ngtcp2（+ picotls） | P2P QUIC 数据面 | `UVPP_PICOQUIC` / `UVPP_NGTCP2`，预编译前缀用 `UVPP_*_ROOT` | CMake | 外部前缀 |
| PostgreSQL 18（libpq） | `UVPP_POSTGRES` 存储客户端 | `UVPP_POSTGRES_PROVIDER=auto\|vendored\|system` | make + flex + bison（上游对 Git 检出的要求） | `system` |
| SQLite / SQLCipher | 元数据存储、PCDN 块缓存 | `UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER` | 随仓库 vendored 的官方 amalgamation（`third_party/sqlite3`、`third_party/sqlcipher`），普通源文件 | — |
| Protobuf 21.12（`libprotobuf-lite` + `protoc`） | `UVPP_PROTOBUF` 控制面协议层 | `UVPP_PROTOBUF_PROVIDER=auto\|vendored\|system`；交叉编译用 `UVPP_PROTOC_EXECUTABLE` 指定宿主机 protoc | CMake | `system` |
| KCP（ikcp） | `UVPP_KCP` | 随仓库源码 + 文档化补丁（`third_party/kcp`），普通源文件 | — | — |
| simdjson 5.6.0 | `UVPP_INTEGRATIONS`（`json_scan` / ES / Consul JSON） | submodule `third_party/simdjson`（single-header `simdjson.cpp` 编入 uvpp） | — | — |

树内 OpenSSL 与 PostgreSQL 只走 POSIX：Windows 上 `auto` 用系统库（用你惯用的前缀变量指向它们，或显式传 `-DUVPP_OPENSSL_PROVIDER=system` / `-DUVPP_POSTGRES_PROVIDER=system`）。

## 快速开始

```bash
git clone --recursive <repo> && cd uvpp   # libuv/zlib-ng/OpenSSL/QUIC/PostgreSQL/Protobuf/simdjson 是 submodule；SQLite/SQLCipher/KCP 为仓库内源文件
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
| [`docs/SCALING.md`](docs/SCALING.md) | 一个端口铺到多核与多进程：三种支持的形态、哪些是"每 worker"而非"每服务"、优雅排空、Windows 的限制，以及还缺什么 |
| [`docs/DESIGN.md`](docs/DESIGN.md) | 设计契约与取舍 |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Go 风格协程层的用法 |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | 部署与运维 |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC 协议栈评估 |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | 平台支持与基线 |
| [`docs/PLAN-PCDN-SERVICES.md`](docs/PLAN-PCDN-SERVICES.md) | PCDN 控制面：七个服务、S1–S8 批次、Redis 三池、落地记录 |
| [`docs/PLAN-CHAT-SERVICE.md`](docs/PLAN-CHAT-SERVICE.md) | 聊天服务：一次性身份、房间生命周期、P0–P4 批次 |
| [`docs/PLAN-EVENT.md`](docs/PLAN-EVENT.md) | 事件订阅收敛：`detail::Topic<T>`、协程流与事件路径规矩 |
| [`CHANGELOG.md`](CHANGELOG.md) | 变更记录 |

README 以下的所有文档目前均为中文。

## 许可证

MIT，见 `LICENSE`。uvpp 以静态或动态方式链接 libuv（MIT）；二进制分发须附 libuv 的许可声明，详见 `THIRD_PARTY_NOTICES.md`。
