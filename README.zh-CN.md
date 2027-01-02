# uvpp

**构建在 libuv 之上的 C++23 协程网络栈：HTTP QPS 是基线的 158%、CPU 只要 0.60x，压缩 WebSocket 2.3–2.4 倍，一个依赖，零异常。**

句柄由 `std::shared_ptr` 拥有、析构即关；协程层（`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`）写起来像 Go；**全库不用 C++ 异常**——错误只有 libuv 的负错误码与 `uvpp::Result<T>`，没有别的。

[English](README.md) · [快速开始](#快速开始) · [完整 API 参考](docs/API-REFERENCE.md) · [设计](docs/DESIGN.md) · [性能实测](docs/BENCH-E2E.md) · [变更记录](CHANGELOG.md)

## 为什么选 uvpp

- **速度，并排实测。** 八个工作负载、每个场景都对着最强基线、同一窗口内交替成对：uvpp 六项领先（**121%–243% QPS**）、两项持平（105% 与 109%），单请求 CPU 只要基线的 **0.39x–1.10x**。优势来自系统调用而不是微技巧：合并写让一次 `write` 覆盖多条响应、请求直接从 libuv 的缓冲里解析（`sys` 为 **3.3–4.3 µs/请求，基线是 6.6–7.1 µs**），压缩上则遵守客户端真正要求的 `no_context_takeover`。
- **一套 API 覆盖整套栈。** TCP、UDP、Unix 管道、KCP、HTTP/1.1、WebSocket、TLS、DTLS 1.2、ICE / STUN / TURN（IPv4 **与** IPv6，含 IGDv2 防火墙针孔）、NAT-PMP / PCP、一个小的请求/响应 + 通知 RPC、信令控制面（接入连接层与会话层、接入点列表调度、客户端传输竞速）与 PCDN 块缓存——以及围绕它们的服务层零件：限流、熔断、FEC、质量探测、指标 / 追踪 / 结构化日志，还有 S3、Consul、Elasticsearch、Prometheus remote-write 客户端。
- **十五个模块，一个依赖。** `core`（协程、定时器与两个单调时钟、有界缓存、缓冲、编解码、`LoopPool`）、`platform`（OS、异步文件、解析器与 `DnsCache`、子进程、网卡）、`transport`（TCP/UDP/管道/KCP/TLS/DTLS）、`web`（HTTP/1.1 + WebSocket）、`p2p`（ICE/STUN/TURN、NAT、IPv6、共享 socket 的 QUIC）、`signaling`、`pcdn`、`config`、`registry`、`proto`、`store`、`resilience`（限流、熔断、FEC、质量）、`observability`（指标、追踪、日志）、`integrations`（S3/Consul/ES/Prometheus）、`rpc`。默认构型只有 libuv 一个第三方依赖；其余全部可选且随仓库 vendored。
- **C++23 里的 Go 风格协程。** `Task` / `Channel` / `Select` / `ErrGroup` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` 把回调代码变成顺序代码；六种传输共用同一套 `Stream` / `Client` / `Server` / `Session` 形状（报文式 UDP 是唯一没有 `Session` 的），结果以 `uvpp::Result<T>` 返回。
- **无异常，无隐藏机制。** `-fno-exceptions` / `/EHs-c-` 是默认值并在 CI 中强制；每线程一个 loop，没有隐藏线程池，每个可选功能都对应一个显式 CMake 开关。

## 快速开始

```bash
git clone --recursive <repo> && cd uvpp   # libuv、zlib-ng、OpenSSL、QUIC、PostgreSQL、Protobuf、simdjson 是 submodule；SQLite/SQLCipher/KCP 为仓库内源文件
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

一个 TCP 回声服务端就是协程的全部套路——accept、读、写、defer：

```cpp
#include <cstdio>
#include <memory>
#include <utility>

#include <uvpp/uvpp.h>

uvpp::Task<uvpp::Result<void>> Echo(std::shared_ptr<uvpp::Tcp> conn) {
  UVPP_DEFER(conn->Close());
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(conn.get());
    if (!chunk) co_return uvpp::Result<void>{};            // peer closed
    UVPP_TRY_VOID(co_await uvpp::WriteTo(conn.get(), *chunk));
  }
}

uvpp::Task<void> Serve(std::shared_ptr<uvpp::Tcp> server) {
  for (;;) {
    auto conn = co_await uvpp::Accept(server.get());
    if (!conn) co_return;
    UVPP_GO(uvpp::Loop::Current(), Echo(std::move(*conn)));
  }
}

int main() {
  auto loop = uvpp::Loop::Create();
  auto server = uvpp::Tcp::Create(loop.get());
  server->Bind(uvpp::Endpoint::LoopbackIpv4(0));
  server->Listen(128);
  std::printf("echo on %s\n", server->Local().ToString().c_str());
  UVPP_GO(loop.get(), Serve(server));
  loop->Run();
}
```

这是 [`examples/core/coro_echo.cc`](examples/core/coro_echo.cc) 的精简版；`examples/` 下有 **58 个可直接运行的示例**，CMake 集成（FetchContent / `find_package` / `add_subdirectory`）、线程规则与逐模块 API 见 [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md)。

## 实测性能

单机 2 vCPU 虚机，双方各占一核、回环、服务端 cpu0 客户端 cpu1（`taskset`），**同一窗口内交替成对**取中位。CPU 取服务端进程自报的 `user`+`sys`（`/proc`），按完成的请求数除算。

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

- 每一行都是**同一窗口内交替成对的中位**——uvpp 与基线交替跑，两边吃到同样的宿主机状态；**跨窗口的数字不可比**（这台虚机上同一个二进制一天之内漂移超过 2 倍），所以只引用并排测出来的比值。完整方法——包括曾经成为天花板的 WebSocket 批量客户端，以及每对之前先核对响应内容指纹的 HTTP 配对脚本——都在 [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md)。
- 基线的文档根目录必须放在 **tmpfs**：放在 overlayfs 上时同一个服务端只报 1,390 QPS 而不是 80,406，因为每个请求都要付 `stat`+`open`+`read`+`close`。两格 WebSocket 明文是唯一的持平格（105% 与 109%），差距在用户态而不在系统调用：uvpp 的 `sys` 更低（WS 1.12 对 1.19，WSS 2.28 对 2.97），而帧层与回声回路每消息多花 0.15 µs（WS）与 1.31 µs（WSS）的 `user`。
- HTTP 的领先主要来自 `sys`：**3.3–4.3 µs/请求，而基线是 6.6–7.1 µs**，来自合并写——一次 `write` 覆盖多条响应；`user` 在四格 HTTP/HTTPS 里也都更低（明文 2.62 对 3.16，gzip 8.00 对 8.28，HTTPS 5.59 对 5.88，HTTPS+gzip 10.66 对 11.25）。
- 压缩的领先是语义带来的，不是偶然：按 `no_context_takeover`（浏览器请求的语义，也是 uvpp 的默认）每条消息都要用干净的 zlib 窗口；uvpp 遵守，基线改为保留滑动窗口——代价更低，但不是客户端要求的。一部分差距来自压缩库本身——同一条消息用 zlib-ng 是 8.97 µs，用基线所链接的 zlib 1.2.11 是 14.7 µs。同日稍晚的第二个窗口里压缩四行落在 **1.8–2.4x**、明文两行落在 101%–103%；把仓库退回更早的提交也能复现这个偏移，所以这是宿主机状态而非代码回归——压缩那几行请按区间读。
- io_uring 测过并否决（socket 上峰值 1.23x、中位 0.95x）。要越过这些数字等于换前提：加核（`LoopPool` + `UV_TCP_REUSEPORT`——WS 回声中两个 worker 从 446k 升到 509k QPS，每消息 CPU 持平在 1.80 到 1.98 µs，两个 worker 的 CPU 分配 53/47），而不是继续抠微优化。
- 八个场景之外，早前窗口测过：裸 TCP 64 B 回声往返 **220,517 QPS**，手写 epoll 参考实现（约 200 行 C）134,375 QPS，**164%**。方法与逐轮原始数据见 [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)。

## 主要模块

每个模块都有自己的伞头文件（`<uvpp/core.h>`、`<uvpp/web.h>` 等）；按需包含单个模块，或包含 `<uvpp/uvpp.h>` 使用整套能力。可选模块由构建开关控制（见[环境与平台要求](#环境与平台要求)），不会给核心引入新的运行时依赖。

| 伞头 | 模块 | 提供什么 |
| --- | --- | --- |
| `core` | 协程运行时与基础原语 | `Task`/`Channel`/`Select`/`ErrGroup`/`WaitGroup`/`UVPP_GO`、`Loop`/`LoopThread`/`LoopPool`、定时器与两个单调时钟、有界缓存（LRU/FIFO/LFU/SLRU）、缓冲、编解码、TLV、`Stream` 基类、`Hash`、元数据存储接口 |
| `platform` | 操作系统与文件系统适配 | 异步 `Fs`/`File`、`Process` 子进程、`Resolver` 与 `DnsCache`、网络接口、主机信息、CSPRNG（`Random`）、socket 选项、URL 工具 |
| `transport` | 传输层与连接引擎 | TCP、UDP、Unix/Windows 管道、KCP（64 位 conv、迁移、鉴权）、TLS（`UVPP_TLS`）、DTLS 1.2（`UVPP_DTLS`）的统一流/报文门面；重试/竞速拨号、传输管理与路由、QoS、路径 MTU、指标、`SO_REUSEPORT` 扩展 |
| `web` | HTTP/1.1 与 WebSocket | HTTP 客户端/服务端、`http::Service` 路由、静态内容/Range/ETag/304（`ServeContent`）、连接池；支持可选 `permessage-deflate` 的 WebSocket 客户端/服务端；gzip 与 deflate 需要 `UVPP_FILTER_ZLIB=ON`；不含 HTTP/2、HTTP/3 |
| `p2p` | NAT 穿透与 P2P 数据面 | ICE（RFC 8445）、STUN 客户端与多 worker `stun::Service`（RFC 5780）、TURN 客户端、NAT-PMP/PCP/UPnP、IPv6 SSDP/IGDv2 针孔；P2P 复用/传输/协商、X25519+HKDF-SHA256 密钥派生与 AES-256-GCM KCP 鉴权、共享 UDP socket + 2 字节协议前缀，可选的 ngtcp2 后端 |
| `signaling` | 信令与接入控制面 | 基于 seq/ack 续传与离线队列的信令通道/会话；路由、发现、集群、策略、查询、WSS 网关、目录同步；接入连接层（`AccessServer` 在同一个 loop 上聚合 TLS/TCP 与 WSS 监听并接收外部移交的连接流、`AccessConnection`、带背压的 `SendQueue`、`LocalConnectionTable`、连接级限流）与会话层（`AccessSessionService`：Handshake → Register → Heartbeat、`session_token` 只存 SHA-256 并常量时间校验、幂等注册、可插拔鉴权）；`EndpointList` 调度（按 region/ISP 分组、单调版本、HMAC-SHA256 签名、按权重选择、`ConfigPush`）；`RaceClient`（按 `t1+t2` 排名的两阶段竞速、只有冠军才注册、按序回退、熔断、好马探测） |
| `pcdn` | PCDN 数据面 | 块/分片/资源目录与 `file_id`、缓存源、调度器、节点服务端、部署任务/分发器、传输/下载、热度聚合 |
| `config` | 配置中心 | 带命名空间/版本的 `config::` 条目；内存与 PostgreSQL 权威存储，可选 Redis 缓存投影 |
| `registry` | 服务注册与租约 | 内存/Redis 注册表、节点信息（`isp`、`weight`、`transport_mask`、`list_version`）、`LeaseManager` 心跳/注册/注销、发现事件与 `EndpointList` 输入 |
| `proto` | 共享控制面协议 | 单一 `proto/uvpp/v1` schema 树及信封/注册表编解码，PCDN 与信令后端共用（`UVPP_PROTOBUF=ON` 构建） |
| `store` | 数据库客户端插件 | 可选 Redis RESP2 客户端与 PostgreSQL libpq 连接池/事务/超时；核心 `MetadataStore`（`Memory`/SQLite/SQLCipher）位于 `core/store.h` |
| `resilience` | 韧性与质量治理 | 令牌桶限流、熔断器、FEC、带宽估计、链路质量/探测、流量 tap/throttle |
| `observability` | 指标、追踪与日志 | 兼容 Prometheus 的指标注册表/输出、trace/span 上下文传播、按平铺 `module.process.date.seq.log` 路由的结构化崩溃安全日志（详见下文） |
| `integrations` | 外部服务客户端 | 可选（`UVPP_INTEGRATIONS=ON`）S3（SigV4）、Consul、Elasticsearch、Prometheus remote-write；JSON 扫描、Snappy 与 protobuf 线协议助手 |
| `rpc` | 轻量 RPC | 可选（`UVPP_RPC=ON`）运行于任意 uvpp `Stream` 的请求/响应 + 通知 RPC，共用同一个 loop 与错误模型 |

### 日志（`observability/log.h`）

`uvpp::log` 是内置在同一库中的结构化、崩溃安全日志模块，不引入额外运行时依赖：

- **结构化记录与上下文**：`Record` 携带级别、时间戳、线程/进程身份、源码位置、trace/span/request/node 字段与结构化 KV；`Field(...)`、`ContextScope` 与 `ScopedField` 让结构化日志一行写完，每条记录可渲染为文本或 NDJSON/OTel JSON；JSON 格式器还提供 `lean` 精简开关，省略进程恒定的 `pid`/`tid`/`process`/`logger`，单条记录体积约减少四分之一，200k×32B 基准中 JSON 写入时间快 27%；`minimal` 预设更进一步（去掉 `service`/`env`/`host`、调用点位置、`severity_number`、空 `attributes` 以及 `attributes` 内重复的外层字段），带完整上下文的记录 JSON 写入从 149.1 ms 降到 50.1 ms。
- **中文与 ASCII 各走批处理路径**：JSON 转义拆成两条批处理路径——`AppendJsonUtf8Run` 仍逐码点严格校验（截断序列、过长编码、代理区、`> 0x10FFFF` 一律仍替换为 U+FFFD），但把一段连续合法码点合并成一次写入；`AppendJsonAsciiRun` 保持原来的 8 字节块跳过；只算渲染的基准里，1 KB 中文消息从 4816 降到 1656 ns/条（-65.6%），33 字节中文从 124.7 降到 90.1 ns（-27.8%），1 KB 纯 ASCII 也从 254 降到 243 ns（-4.5%）。中英混排（真实日志行的常态）由一次批处理走完，不再每切换一次就重入一次：真实形态记录渲染 397 → 299 ns（-24.7%），中文端到端 200k 条从 125.4 降到 99.4 ms（-20.7%，与 7.15.1 的 157.5 ms 相比两批合计 -36.9%）；逐字节等价性用同进程差分对拍 40023 条输入验证（0 不一致）。
- **稳定字段段只渲染一次**：`span_id`/`parent_span_id`/`request_id`/`node_id`/`service`/`env`/`host` 这 7 个字段每条都要输出、但在同一条链路上逐字节不变，于是把整段渲染结果缓存到线程本地，命中时只做一次 `append`；命中判定是「formatter 归属 + `include_empty` + `drop_deployment` + 逐字段指针/长度 + 内容 `memcmp`」（后者防同一缓冲原地换内容），连续 4 次未命中自动旁路 4096 条，所以「每个请求换一次 `request_id`」这类动态字段场景不会为缓存多付一次拷贝；只算渲染的 5 字段上下文从 327.0 降到 255.5 ns/条（-21.9%），JSON 直渲 200k 条 ASCII 从 52.5 降到 39.0 ms、中文从 86.9 降到 75.6 ms（-25.6% / -13.0%）；真实 `FileSink` 端到端由文件轮转与 mmap dirty 页节流主导，未测到稳定收益，因此不宣称端到端收益。
- **中文转义码点特化**：一条 470 B 的 JSON 记录里 `message` 的渲染占约 78%，而中文段每码点都要算 `min_cp` 并做范围/代理区判定；现在给 UTF-8 **3 字节码点**加特化路径，只判「截断 + 两个续字节 + `E0`/`ED` 两个边界」，`E1..EF + 续 + 续` 直接合法返回（合法多字节序列的字节都 ≥ 0x80，不可能与 `"`/`\\`/控制字符冲突，确认合法即可原样拷贝），2 字节与 4 字节分支不动；中文渲染 200k 条从 73.3 降到 61.3 ms（**-16.4%**），真实 `FileSink` 端到端从 107.2 降到 97.2 ms（**-9.3%**），纯 ASCII 口径不动，306 行 golden（含 15 条 UTF-8 边界用例：过长编码、代理区、超界、截断、孤立字节）逐字节一致。
- **轮转不再重建路径对象**：每转一次分片都要拼「分片名 + WAL 名」两条路径，原先走 `std::filesystem::path` + `std::to_string`，光构造析构就要十几微秒；现在在 `Impl` 里预拼三条前缀，轮转只做 `append` + `std::to_chars`，实测单次开新分片从 21 µs 降到 6 µs。同时 WAL 窗口重置不再 `memset` 整个 64 KiB（1642 次/200k 条），崩溃恢复改为信任 WAL 头里已发布的 `valid_end` 并用 `LastNewlineEnd` 截掉撕裂半行；真实 `FileSink` 端到端 200k 条中文 98.1 → 95.0 ms（**-3.2%**，6 轮 6 快）、ASCII 59.6 → 57.6 ms（**-3.4%**，6 轮 5 快）。
- **性能回归现在由门禁挡住，而不是靠人看表**：`uvpp_bench_log --gate` 跑五个固定场景（渲染/端到端 × ASCII/UTF-8、文本模板），判的是「最好一轮耗时 / 标定耗时」这个无量纲比值——标定是一段与日志无关的定长计算，频率与邻居争用会在商里抵消；预算按机器类型分档（`benchmarks/log_budgets.tsv`），陌生机器打印数字并放行，正是新主机录入第一行的方式。此前用中位数判定，三次里会误报一次（`real_json` +5.7%），换成比值判最好一轮后连跑 6 次全 PASS，反向把预算调低则如实报 `REGRESSED +10.4%`（用法与边界见 `docs/LOG-PERF-GATE.md`）。
- **「从不丢一行」现在是两个可读的水位，而不是一句承诺**：`FileSink::Stats` 新增 `pending_bytes`（已受理进 WAL 窗口、但还没进最终 `.log` 的字节；它贴着 `file_bytes` 上限就说明产生速度追上了磁盘，下一次写入要付一次同步 flush + 轮转——是延迟，不是丢失）与 `overlong_records`（`failed` 里唯一一类改配置就能修的子集：格式化后的行放不进 `max_record_bytes`，或超过单个分片的 `file_bytes`）。`dropped` 仍然是 0，因为代码里没有可走的丢弃分支，新测试连同「`Flush()` 后水位归 0」一起断言（见 `docs/LOG-BACKPRESSURE.md`）。
- **一张会自我检查的跨平台矩阵，以及它查出的一个真实缺口**：审计日志模块的平台分支时发现了一处假等价——`sync_flush` 在 Windows 上只调了 `FlushViewOfFile`，而 MS 文档写明不配合 `FlushFileBuffers` 就到不了设备，于是「覆盖掉电」这个承诺在那边不成立。现在两处落盘都收口到两个助手（`SyncFdToDisk` / `SyncMapRegionToDisk`），模块内不再有裸 `fsync`/`FlushViewOfFile` 调用点。十条行为轴按平台列进 `docs/LOG-PLATFORM-MATRIX.md`，包括那条**故意不修**的差异（gzip 在 POSIX 崩溃留截断 `.gz`、Windows 留 `.tmp`），并由 `scripts/ci/check_log_platform_matrix.sh` 守门：源码里出现矩阵未登记的平台宏，CI 直接失败。
- **架构师清单上的最后一项是被量掉的，不是被做掉的**：把 `Record` 的上文字段指针化（272 B → 136 B）要付一次 MAJOR ABI 破坏，所以先用一个不动 ABI 的等价物量上界（线程本地 `Record`、冷字段只初始化一次）。合成上界看着有 13.2 ns/记录（约 `fmt_json` 的 10%），但真实 A/B 是反的：中位 20.09 ms → 21.02 ms，慢 4.6%——那 272 B 本来就落在同一批栈/L1 行上，编译器已经把「默认构造 + 覆盖」折叠成少量对齐写入。已否决，两个数字都记进 `docs/LOG-BENCHMARK.md`，以后不必再试。
- **`Flush`/`Close` 之后不再残留半成品归档**：异步压缩先写 `<归档名>.part.<pid>.<n>` 再 `rename`，而 `Flush`/`Close` 只取消在途任务、从不等后台执行器把临时文件收尾，返回瞬间遍历目录会看到 `.part` 文件；现在 `DrainCompressionLocked` 先等执行器的 `compress_executor_busy` 归零再接管队列，`Flush` 返回时目录里只有 `.log` 与 `.log.zip`（新增回归用例 `log_route.async_compression_leaves_no_part_file_after_flush`）。
- **单次拷贝落盘补上了特化快路径**：`zero_copy` 模式下 `FastFileFormatAt` 原先遇到非 message-only 就 `return kFastFallback`，所有格式化都回落通用路径（此前的 +425% 量到的是回落成本）；现在 mapped 模式直接格式化进 `map + pos`、不碰 WAL 头也没有第二次 `pwrite`，该模式 200k 条从 386.9 降到 329.9 ms（**-14.7%**）。但**它仍然比 WAL 慢 3.7 倍**（90.2 ms）：`ru_minflt` 从 712 涨到 21 681，本机一次用户态缺页约 5 µs，且 mapped 每次轮转要 `munmap/ftruncate/mmap`（438 µs，WAL 模式 6 µs）——单次拷贝把「每 64 KiB 批量 16 µs 的内核 memcpy」换成了「每页 5 µs 的缺页」，所以 WAL 仍是默认，`zero_copy` 只留给需要最终文件立刻可见的场景。
- **`attributes` 不再重复外层字段**：`attributes_dedup` 默认开启（`JsonFormatterOptions::attributes_dedup` 与 `FileSink::Options::json_attributes_dedup` 两处），JSON 格式器不再把 `tag`/`process`/`logger`/`service`/`env`/`host`/`request_id`/`node_id` 在 `attributes` 里再写一遍，`attributes` 只承载调用方自带的结构化字段；只算渲染的口径是 340.5 → 169.8 ns/条（-50%），200k×32B 基准中 JSON 写入 80.1 → 62.0 ms（-22.6%）。任一把开关设回 `false` 即恢复旧形态。剩下的是每个字符串字段约 21 ns 的固定开销，因此把外层字段的多次 `append` 合并实测 +4.3%、跳过转义扫描实测 -1.8%（在噪声内），两项都已回退并记录在 [`CHANGELOG.md`](CHANGELOG.md) 7.15.1。
- **默认模板内联渲染**：`{timestamp} [{level}] [{tag}] {message}` 这条最常用的模板在头文件里直接渲染——一次算总长、一次容量检查，时间戳按秒缓存 19 字节前缀，级别与 tag 按位置写入，不再经历一次跨 TU 的函数指针调用与逐段容量检查；200k 行基准里默认文本 17.16 ms → 13.47 ms（-21.5%），带 trace 17.42 ms → 13.25 ms（-24%），且与通用渲染逐字节一致。
- **绝不写半行**：每线程 WAL 的空间预检按上一条真实长度预留，渲染容量始终夹到剩余配额；一旦文本 formatter 的软上限被击穿（会按字符边界截断），快路径直接判失败、回落通用路径去轮转，而不是把截断后的半行落盘。
- **有 trace 也不掉快路径**：默认文本模板不含 trace/span 位，所以只要 formatter 是默认模板，带活动 trace 的记录同样走"格式化直写 WAL"，不再构造 272 字节 `Record` 再拷贝；200k 行基准里带 trace 的默认文本 22.3 ms → 16.05 ms（-28%），从"比无 trace 多 45%"降到"多 6%"。
- **追踪上下文也在热路径上**：启用 trace 上下文（`SpanScope`/`trace::Scope`）时，记录仍复用线程局部 `Record`，span/parent/trace id 直接渲染进栈缓冲，不再为每个 id 分配 `std::string`；因此带 trace 的 200k 行写入是 28.0 ms（比无 trace 基线多 53%），而不是 37.6 ms（多 105%）。
- **两种 Sink，一套契约**：`ConsoleSink` 输出到平台原生日志（Android logcat / iOS os_log）或带 TTY 颜色的标准流；`FileSink` 是唯一的文件 Sink，负责平铺的 `<module>.<process>.<yyyymmdd>.<seq>.log`、崩溃安全的 mmap WAL 恢复、按 module×process 配额轮转与异步 zip/gzip 归档且不丢行；`MemorySink` 与自定义 `Sink` 可直接替换。
- **时间戳成本压到地板**：默认时间戳取内核粗粒度时钟（`CLOCK_REALTIME_COARSE`，实测 5.7 ns/次），比 `system_clock`（未启用 vDSO 的虚拟化环境实测 1271 ns/次）快 223 倍；200k 行全链路默认文本从 291.1 ms 降到 22.1 ms（13.2×）、JSON `minimal` 从 317.1 ms 降到 30.5 ms（10.4×）。需要纳秒级时间戳时用 `log::SetClockSource(log::ClockSource::kPrecise)` 切回精确时钟。
- **上下文不再每条重拷**：同一个请求里 `service`/`env`/`host`/`request_id`/`node_id`/`logger` 不变，热路径改为按上下文版本号只比一次，省掉每条 6 次 `string_view` 构造与 96 字节拷贝；200k 行全链路默认文本 20.7 ms → 18.5 ms（-10.6%）。
- **多线程写入**：写入/失败计数放在每线程的 `alignas(64)` 槽里，两个核写同一个 `Logger` 不再争抢同一条缓存行；200k 行基准里日志层两线程 8.9 ms → 6.2–7.5 ms（改前同配置下两线程比单线程更慢）。
- **易用调用方式**：`UVPP_LOG_*` 支持结构化字段，`UVPP_LOGF_*` 做编译期 printf 格式检查且参数懒求值，`UVPP_LOG_STREAM_*` 提供 `<<` 写法，`UVPP_LOG_ONCE_*` 与 `UVPP_LOG_EVERY_N_*` 给高频循环降噪，`UVPP_LOG_COMPILE_LEVEL` 在编译期裁掉低级别；`Logger::Enabled()` / `Flush()` 与 `log::Flush()` 负责门控和退出前刷盘。
- **多进程路由**：使用跨重启稳定的进程名（`main`、`worker` 等）而不是 PID；`RouterSink` / `SetupProcessLogger` 按进程 × 模块前缀把日志分流到同一个平铺目录，支持 `{process}`/`{date}` 路径模板，文件名跨重启保持稳定。
- **四个格子全量实测，弱的那格也照写**：`benchmarks/log_compare.cc` 里的四格（同进程配对、5 轮、三方写入字节数硬校验）uvpp 端到端全部领先——`file` 对 spdlog 3.4–3.9 倍、对 quill 2.3–3.0 倍，`flush_each` 34 倍，`console` 10.3–11.5 倍 / 6.3–6.6 倍，`quota_gzip` 2.4–2.9 倍 / 2.2–2.6 倍；文档同时写清三处不可比（逐条 flush 两边都只到页缓存、quill 没有逐条落盘模式、滚动文件不等于配额+压缩），而字节自校验还抓到 spdlog 异步在两格里分别丢了 12% 与 93% 的记录——所以没有这道校验的异步数字一律不进表（见 [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)）。
- **和最强竞品同台量，而不是用形容词**：`benchmarks/log_compare.cc` 跑同一个格子——200k 条 32 B、只写消息、不轮转，三方落盘都是 6 600 000 B 作为自校验——对比 spdlog 1.17 与 quill v15，并把"写循环"和"收尾 flush"分两列打印：异步库把记录 memcpy 进不断增长的队列时，循环里只有 14 ns/条，而 flush 还要 6.0–11.6 ms，所以端到端 uvpp 是 6.0–6.6 ms、quill 是 11.2–17.0 ms、spdlog 是 30.5–32.4 ms——对 spdlog 4.8–5.4 倍，**对 quill 只有 1.7–2.8 倍**，这张表不粉饰这一点（见 [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)）。
- **两个进程共用一个目录**：同一个 `module`+`process` 被两个进程写时，原来会互相 `O_TRUNC`——分片序号是进程内计数器、隐藏 WAL 名用的是槽位地址（只在进程内唯一）、启动扫描又把对端的活文件当已关闭文件采纳，于是轮转会续写它、配额还会把它压缩掉；现在分片用 `O_CREAT|O_EXCL` 抢占、撞名就顺延，WAL 名带 pid，采纳的文件加 `mtime` 门控，对端的活文件绝不续写、不压缩、不删除——两个进程各 400 行现在落在两个分片、800 行一行不丢（`log_route.two_processes_same_module_never_lose_or_corrupt_lines`），`quota_bytes` 也明确按 sink 实例计而不是按 module×process 跨进程合计。
- **结论都能自己验**：`uvpp_bench_log --soak-seconds=14400` 同时开着轮转、配额清理、异步压缩、后台刷盘与四个写线程，任何一条契约被破坏就失败（`dropped==0`、`Close` 后 `pending_bytes==0`、`compress_failed==0`、无 `.part.`/`.tmp` 残留）——90 秒就能写 177 000 000 行、2.1 M 行每秒、245 155 次轮转、零丢弃、RSS 平稳 7 MB；日志格式器另有 libFuzzer 目标（`-DUVPP_BUILD_FUZZERS=ON`），CI 在 ASan+UBSan 下跑日志三组，nightly 作业跑四小时浸泡加全套带消毒器的测试（见 [`docs/LOG-PRODUCTION-READINESS.md`](docs/LOG-PRODUCTION-READINESS.md)）。
- **六格同台对比：五格领先，一格如实记为平手**：`benchmarks/log_compare.cc` 现在覆盖 `file` / `file_2t`（两线程共用同一 sink）/ `flush_each` / `console` / `quota_gzip` / `json` 六格，同进程配对、5 轮取最好、磁盘字节硬自校验（`file`/`file_2t`/`flush_each` 必须正好 6 600 000 B，`json` 校验 200k 条）。7.24.8 的结果：`file` 3.4–3.9×（对 spdlog）/ 2.3–3.0×（对 quill）、`file_2t` 4.6× / 3.8–4.3×、`flush_each` 34×、`console` 10.3–11.5× / 6.3–6.6×、`quota_gzip` 2.4–2.9× / 2.2–2.6×；`json` 对 spdlog 2.1–2.2×，对 quill **0.8–1.1× 平手**——这一格受写带宽限制（0.65–0.87 GB/s），我们每条比 quill 多 28 B、格式化只多 38 ns，两条出路（`FormatDefaultFast`、砍掉每条 28 B）都写在文档里但各自要付代价，所以不把平手说成领先。
- **`minimal` 的键位砍到单字母**：`JsonFormatterOptions::short_keys`（`minimal` 隐含）把 `timestamp`/`level`/`tag`/`message`/`attributes` 压成 `t`/`l`/`g`/`m`/`a`，时间戳改 ISO 8601 basic（`20270102T030405.678Z`）、级别写单字母，可选字段（`trace_id`/`request_id`/`error` 等）保留原名以便排障。同二进制 A/B（同一 Formatter、同 64 KiB 批量、交替 5 轮）：短键 10.89–12.33 ms / 90 B，长键 13.87–14.33 ms / 122 B —— **1.24× 更快、每条 -26%**；六格基准的 `json` 格因此从 24 400 000 B 降到 18 800 000 B，与 quill 的落盘字节完全相同。键名是契约，映射表在 API 参考与模块 README 里。
- **消毒器证据从「接进 CI」变成「本机跑过」**：ASan + UBSan 在 `-O0` 下编完整套（`RelWithDebInfo` 会把 `cc1plus` 逼到 OOM），`log_route` 28/28、`log_template` 17/17 的输出里 0 条 `ERROR:`，并且抓出 3 处测试侧生命周期缺陷（`MemorySink::records()` 返回快照拷贝、`Record::message` 是 `string_view`）已修；gcc 版 fuzz 壳跑 20 万输入 0 崩。接口、选项默认值与运行时契约的权威说明另起 [模块级 README](src/observability/README.md)。
- **带上下文同样是快路径**：带 `LogContext`/`ContextScope`（service、env、host、request/node id）的记录复用 thread_local `Record`，默认文本模板还走无锁文件入口（有活动 trace 也一样，因为该模板没有 trace 槽位）；JSON 记录则按实测留在通用 `FileSink::Write`，因为大记录在通用路径更快。
- **日志模块现在有真实调用点，不只跑基准**：三个低频入口已经接上——`signaling.conn` 在 debug 级为每次连接建立/关闭记一行（`server.connection.id`、`network.transport`、当前连接数），`signaling.register` 在 info 级记首次与幂等注册（`peer.id`、`session.id`、`endpoint.count`、`endpoint.version`、`register.replay`），`pcdn.dispatch` 在 info 级记每个下发任务（`task.id`、`pcdn.node`、`pcdn.pushed`、`pcdn.priority`、`pcdn.state`）。每个调用点都先 `Enabled(level, tag)` 短路再拼字段，字段名有 OTel 语义的就按 OTel 写，采集端不需要翻译层。三个既有单测现在直接断言这几行：连接生命周期的建立与关闭、注册只留一行且接入点条数/版本对得上、下发行带上 task.id。
- **逐格复测，两格短板照写不粉饰**：7.24.9 砍键之后再跑六格，每格两整轮、每方取最好一轮、倍数按两个竞品各自最好一轮算。取数必须用 `CLOCK_REALTIME → CLOCK_REALTIME_COARSE` 的 preload 垫片，因为本机细时钟要 trap 到宿主、实测 4 151–13 118 ns/次，而两个竞品都是每条记录读一次它，光这一项就给 200k 条的一格凭空加上 0.8–2.6 s（`CLOCK_MONOTONIC` 不动，否则基准自己的计时会被量化）。垫片下的结果：`file` 对 spdlog **2.52 倍**、对 quill 1.43 倍，`file_2t` **4.35 / 4.15 倍**，`flush_each` **31.2 倍**，`console` **17.2 / 6.7 倍**，`quota_gzip` **2.08 / 1.02 倍**，`json` 对 spdlog **1.6–1.9 倍**、**对 quill 本机不可判定**——这一格我方与 quill 每轮都写同样的 18 800 000 B（在 `write`/`pwrite` 系统调用边界上数出来的）；连跑 5 次我方 45.6–51.9 ms（±7%）、quill 27.9–55.5 ms（±33%），而独立探针量到同样的字节纯 `pwrite` 要 37.7–48.0 ms、我方 WAL 的 mmap 脏化只有 0.75–0.90 ms，即我们已压在「地板 + 约 8 ms 格式化」上，quill 的最好一轮低于同一地板，所以这一格记为**本机不可判定**，既不写领先也不写落后（见 [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)）。
- **安全与速度兼得的快路径**：无锁线程本地 WAL 游标、message-only 直接格式化、缓存进程身份与后台刷盘/压缩；在 2 vCPU 虚机的 200k×32B 基准中，单线程 message-only 文件写入约 3.5–4.7 ms，gzip 轮转约 5–7 ms——与主流 C++ 日志库的同台对比数字见 [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)。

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

## QUIC：只在 P2P 数据面上，以及选哪个协议栈

QUIC 只出现在 P2P 数据面（`p2p`，`QuicBackend`）：它与 STUN、KCP 共用同一个 UDP 裸 socket，为了区分不同协议的 payload，会在每个 QUIC payload 之前插入 2 字节——第 1 字节是 magic，用来和 STUN 的标准报文头区分；第 2 字节是协议类型，用来做 payload 路由（KCP、QUIC 等）。协议栈看不到这 2 字节：由持有 socket 的一方在发送时加上、在 `FeedDatagram()` 之前剥掉。信令和其他所有传输走 TCP/TLS-TCP/UDP/KCP/管道/WebSocket（浏览器经 WSS 网关接入）；基于 msquic 的 `quic::Client` / `quic::Server` / `quic::Session` 传输已经移除。

P2P 这一侧在 `QuicBackend` 后面只有一个后端：ngtcp2。它不持有 socket、默认关闭（构建开关 `UVPP_NGTCP2`），形状是入向走 `FeedDatagram()`、出向走 `Attach().send` 回调（见 [`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md)）。它的源码是 git submodule（`third_party/picotls`、`third_party/ngtcp2`）：执行 `git submodule update --init --recursive` 后由 CMake 在树内一起构建。TLS 走基于 OpenSSL 3 的 picotls，也就是 `UVPP_TLS` 已经链接的那个库——一套 TLS 栈、一份 libcrypto，没有 BoringSSL。picoquic 原本与它并列，已在 v7.24.11 移除（[`docs/PLAN-SIGNALING.md`](docs/PLAN-SIGNALING.md) 14.8）；下面的数字保留为当初拍板的那次实测。

### 选型结论

`uvpp_bench_quic_backends`（`UVPP_BUILD_BENCHMARKS=ON` 且 `UVPP_NGTCP2=ON` 时构建）把引擎放进同一个进程、**不经过 socket**：每侧 `send` 先把数据报入队，下一轮再经 `FeedDatagram()` 喂给对端。它测的是适配层加上 QUIC 协议栈自身的 CPU 开销——TLS 1.3 记录层、帧封装、ACK、流记账——没有别的。它不是网络基准。

方法：16 MiB 单向流、16 KiB 分块、2 vCPU 虚机、5 轮按 A B A B 交替跑（这台机器的后台负载一分钟内会漂 2–3 倍，按后端分块跑等于拿不同的机器作对比）；每个后端取最好的一轮。

| 后端 | 吞吐 | 每 MiB CPU | 相对 CPU | 16 MiB 报文数 | wire/pay | 主动路径迁移 |
| --- | --- | --- | --- | --- | --- | --- |
| **ngtcp2** | **125.8 MiB/s** | **7.7 ms** | **1.00x** | 16 012 | 1.045 | 支持 |
| picoquic（v7.24.11 已移除） | 62.6 MiB/s | 13.4 ms | 1.74x | 14 941 | 1.032 | 支持 |

**结论：ngtcp2，而且现在只剩它。** 要看比值而不是绝对值：绝对值随宿主机后台负载浮动，而排序和约 1.7x 的 CPU 差距在多次交替运行里保持不变——这正是把 picoquic 直接删掉、而不是留成第二个开关的理由。ngtcp2 的数字用的是 `Ngtcp2Options::ack_thresh = 16`：用 ngtcp2 默认的 2 在同一天 A/B 实测为 87.6 MiB/s、11.2 ms/MiB、22 442 个报文、wire/pay 1.070——每两三个数据包就单独发一个 ACK 报文。第三个协议栈 xquic 用同样的方法测出来是 ngtcp2 的 3.60x CPU（9.9 MiB/s、100.0 ms、没有主动路径迁移），已经移出仓库；这次横评还顺手抓到并修掉了两个真 bug（ngtcp2 从不交还流控额度，xquic 超过一个窗口的入队数据滞留），见 [`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md) 第八节。

## 与其他库的区别

一句话：**libuv 之上的 C++23 协程网络栈**，不是「又一个 RAII 封装」。除 TCP/UDP/管道/KCP/HTTP/WS 之外，它还带 ICE/STUN/TURN 穿透、信令控制面和 PCDN 块缓存——这三块在 C++ 生态里没有可直接替换的实现。心智模型是 Go 的：`net.Dialer` 对应 `Dialer`，`pion` 对应 `ice::Agent`，`http.Server` 对应 `http::Server`。

| 你可能改用 | 它擅长什么 | uvpp 的不同 |
| --- | --- | --- |
| **uvw** | libuv 的 RAII 封装，header-only，C++17 | uvpp 加了协程（`Task`/`Channel`/`WaitGroup`/`UVPP_GO`）、跨六种传输统一的 `Client`/`Server`/`Session` 门面、HTTP/WS/KCP、ICE 与信令 |
| **Boost.Asio（+ Beast）** | 成熟反应器、执行器与生态；HTTP/WS 用 Beast | 没有模板膨胀税；只有一套错误模型（`int` 错误码 + `Result<T>`，全库无异常，CI 强制）；KCP 与 NAT 穿透内置，Asio 需要自己拼 |
| **Drogon / Pistache** | 全家桶式 HTTP 框架（路由、ORM、模板、AOP） | uvpp 只做传输与协议，不带 ORM 与模板；换来的是管道/KCP/UDP/WS 与 NAT 穿透，这些 Drogon 没有 |
| **libjuice / libnice + coturn** | ICE、TURN，纯 C | uvpp 内置 ICE（RFC 8445）、RFC 5780 映射/过滤行为探测、多 worker STUN 服务、IPv6 SSDP 发现与 IGDv2 针孔、NAT-PMP/PCP 与 TURN 客户端，与信令、各传输共用同一套协程层和错误模型 |
| **brpc / gRPC** | 带 IDL、流式与代码生成的完整 RPC 框架 | uvpp 只有一个小巧的请求/响应 + 通知 RPC，跑在任意 `Stream`（TCP、KCP、TLS、管道）上，不需要 protobuf 或 HTTP/2 那套机械——够做内部控制通道，且与数据面同一个 loop |
| **用一堆库拼** | Prometheus client、S3 SDK、Consul client、日志库，各自带自己的 loop 和线程池 | uvpp 的 `observability` 与 `integrations` 就是同一套协程栈：带抓取端点的指标、追踪、结构化/MMAP 日志、S3（SigV4）、Consul、Elasticsearch 与 Prometheus remote-write，都跑在你已经在跑的 loop 上 |
| **Seastar** | share-nothing 极限吞吐 | uvpp 用 libuv loop + `LoopPool`（每个 worker 一个 `SO_REUSEPORT` 监听），跑在 Windows/macOS/iOS/Android 上，且不需要内核调参 |
| **nginx / 手写 epoll** | 成熟、稳定、无依赖的 HTTP 服务器与事件循环 | 单核 HTTP 上 uvpp 是 nginx 的 **158%**、CPU 只要 **0.60x**；裸回声上是手写 epoll 参考实现的 **164%**（见上一节）——而同一套代码还能加 WebSocket、自定义二进制协议和 NAT 穿透 |

**以下情况不要用 uvpp**：

- 只需要一个 HTTP 服务器——全家桶式框架（见上表）功能面更宽，或者直接用现成的独立服务端；
- 需要 HTTP/2 或 HTTP/3——这里只有 HTTP/1.1 与 WebSocket（QUIC 本身评估并实测过，见 [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md)；P2P 数据面只有一个 QUIC 后端 ngtcp2，与 STUN/KCP 共用同一个 UDP socket，默认关闭）；
- 工具链还卡在 C++17——没有协程，uvpp 的主要价值就没了，改用 C++17 的 libuv 封装即可；
- 需要多核线性扩展吞吐——单核已经到顶（[`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)）；要更高就靠进程级 `LoopPool` + `SO_REUSEPORT`，或换到基于 io_uring 的运行时；
- 需要在 Windows 上撑 10 万连接——支持，但只有 Linux x86_64 做过压测（[`docs/HTTP-WS-TLS-AUDIT-FINAL.md`](docs/HTTP-WS-TLS-AUDIT-FINAL.md)）。

## 适用场景

- **长连接网关 / 前端**：HTTP/1.1、WebSocket 与自己的二进制协议跑在一个 loop 上，配 `Session`/`GracefulStop` 收尾。
- **P2P 与 NAT 穿透**：ICE（RFC 8445）、STUN 行为探测（RFC 5780）、TURN 客户端、NAT-PMP / PCP、IPv4 **与** IPv6 SSDP 发现（`ff02::c` 上的防火墙 ST、IGDv2 `AddPinhole` / 续期 / 释放）——不需要第三方 ICE/TURN 拼装。
- **不止一个核**：`LoopPool` + `UV_TCP_REUSEPORT` 让每个 worker 在同一端口上各有一个监听器；`examples/web/pooled_ws_server.cc` 就是压测用的回声服务加这两行（`--workers N`）。`examples/web/pooled_http_server.cc` 是 HTTP 版，`uvpp_bench_io_path --mode server|ws-echo --workers N` 把同样的形状带到压测里；两个 HTTP worker 的单请求 CPU 仍在基线的 0.6 倍左右（[`docs/BENCH-E2E.md`](docs/BENCH-E2E.md)）。
- **信令控制面**：`AccessServer` 在同一个 loop 上聚合 TLS/TCP 与 WSS 监听，并接收任意其他传输移交进来的连接流；`AccessSessionService` 跑 Handshake → Register → Heartbeat 三阶段，支持可续期的会话令牌与可插拔鉴权；`EndpointListPublisher` 为接入点列表升版本并签名以配合 `ConfigPush`；`RaceClient` 按 `t1+t2` 竞速候选，带按序回退、熔断与好马探测。
- **服务层零件**：熔断器、令牌桶限流、带宽估计、FEC、质量探测与流量整形在 `resilience`；指标、追踪与结构化日志在 `observability`；它们都跑在同一个 loop 上，都不需要线程池。
- **自有协议的服务端**：`tlv` 标签编解码、`Codec` 分帧、过滤器链、KCP 可靠 UDP——都在与 TCP 相同的 `Stream` 抽象之后。
- **跨平台一致**：Windows x86_64、Linux x86_64/aarch64、Android arm64-v8a、macOS arm64、iOS arm64——一套 CMake。
- **PCDN 与目录同步**：块缓存、资源目录、调度器、节点服务端与热度聚合——都在仓库里实现。

## 环境与平台要求

- 语言 / 编译器：**C++23**，GCC ≥ 11、Clang ≥ 16、MSVC ≥ 19.35（VS 2022 17.5）；低于此版本 configure 会给出通俗的报错。默认构型除 libuv 外无第三方依赖；可选功能用到的是[第三方依赖](#第三方依赖)表里列出的 submodule。库目标默认带 `-fno-exceptions` / `/EHs-c-` 编译。
- libuv：**v1.53.0**（CMake 默认，可用 `UVPP_LIBUV_TAG` 覆盖）；最低 1.41.0。
- 平台：Windows 10 20H2 (19042) / x86_64、Linux 内核 ≥ 5.4 / x86_64 与 aarch64、Android 11 (API 30) / arm64-v8a、macOS 11 / arm64、iOS 14 / arm64（详见 [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md)）。
- 构建开关，默认开启：测试与示例（宿主机构建）、DNS、FS、FEC、KCP（64 位 conv 与迁移）、P2P 协商 / UDP / KCP / protobuf wire、HTTP 与 WebSocket、registry、config、元数据存储（内存）、传输管理与指标。完整开关表——每个 option、对应宏、默认值与作用——由脚本生成在 [`docs/OPTIONS.md`](docs/OPTIONS.md)。
- 构建开关，默认关闭——按需打开：`UVPP_TLS`、`UVPP_DTLS`、`UVPP_NGTCP2`、`UVPP_FILTER_ZLIB`、`UVPP_FILTER_CRYPTO`、`UVPP_RPC`、`UVPP_INTEGRATIONS`、`UVPP_PROTOBUF`、`UVPP_REDIS`、`UVPP_POSTGRES`、`UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER`、`UVPP_PCDN_NODE_CACHE`、`UVPP_P2P_MULTI_SOCKET`、`UVPP_P2P_RELAY`、`UVPP_DISCOVERY` / `UVPP_TAP` / `UVPP_SIGNAL_CHANNEL`、`UVPP_BUILD_BENCHMARKS`。库产形态与依赖链接形态分别由 CMake 标准变量 `BUILD_SHARED_LIBS` 与 `UVPP_LINK_DEPS_SHARED` 决定。
- CMake preset：`linux-x64`、`linux-aarch64`、`windows-msvc`、`macos-arm64`、`android-arm64`、`ios-arm64`。

## 第三方依赖

所有可选依赖都 vendored 在 `third_party/` 下并由 CMake 在树内一起构建：libuv（始终）、zlib-ng（压缩）、picotls + ngtcp2（QUIC 数据面）、OpenSSL 3（TLS/DTLS、AEAD 过滤器、P2P AES-GCM、QUIC 加密与 SQLCipher）、PostgreSQL（可选的 libpq 客户端）、Protobuf 21.12（可选的 `UVPP_PROTOBUF` 控制面协议层：libprotobuf-lite + protoc）与 simdjson 5.6.0（`UVPP_INTEGRATIONS` 的 JSON 解析：single-header `simdjson.cpp` 直接编入 uvpp）以 git submodule 固定提交（`git clone --recursive` 即可）；SQLite / SQLCipher / KCP 保持为 `third_party/sqlite3`、`third_party/sqlcipher`、`third_party/kcp` 下的普通源文件（官方 amalgamation 快照 / uvpp KCP 64 位 conv 补丁版）。`pb`、`snappy` 仍为自研实现。带 provider 开关的依赖共用同一套 `auto | vendored | system` 规则：`auto` 在树内构建 submodule，只有当 submodule（或它构建所需的工具）缺失时才回退到宿主机库。

所有依赖都以 git submodule 固定在确定 commit 放在 `third_party/`（`git clone --recursive` 就是全部准备工作），并且只有 CMake 在编译和链接它们。provider 开关已经全部取消：`-DUVPP_LIBUV_PROVIDER=system`、`-DUVPP_OPENSSL_PROVIDER=system`、`-DUVPP_ZLIB_PROVIDER=system`、`-DUVPP_POSTGRES_PROVIDER=system` 或 `fetch` 都是 configure 阶段的硬错误，所以构建既不会联网，也不会悄悄链上宿主机的库。

上游有两个项目本身不提供 CMake（OpenSSL 是 `perl Configure` 加 Makefile，PostgreSQL 是 autoconf 加 make）。这两个由 uvpp 自己维护 CMake 前端，分别在 `cmake/third_party/openssl` 和 `cmake/third_party/postgresql`：上游那一步只用于它才是权威的代码生成（OpenSSL 的 `Configure` 布局表、`build_generated` 展开头文件与 asm、PostgreSQL 的 configure），之后的每一次编译和链接都是 CMake 目标。`cmake/third_party/openssl/gen_cmake.pl` 把 `configdata.pm` 直接渲染成对象清单，而不是重新推导 OpenSSL 的构建决策，所以 CMake 产出的库和上游 Makefile 会产出的库是同一份。

| 依赖 | 使用方 | 来源 | 构建驱动 |
| --- | --- | --- | --- |
| libuv 1.53.0 | 所有传输 | submodule `third_party/libuv` | CMake |
| zlib-ng | HTTP/WS gzip 与 deflate（`UVPP_FILTER_ZLIB=ON`）、`uvpp::filter` | submodule `third_party/zlib-ng` | CMake |
| OpenSSL 3.6.5 | TLS/DTLS、AEAD 过滤器（`UVPP_FILTER_CRYPTO`）、P2P AES-GCM、QUIC 加密、SQLCipher | submodule `third_party/openssl` | `cmake/third_party/openssl`（Configure 只做代码生成；所有对象由 CMake 编译；Linux 上 `enable-ktls`） |
| ngtcp2（+ picotls） | P2P QUIC 数据面 | submodule `third_party/ngtcp2`、`third_party/picotls` | CMake |
| PostgreSQL 18（libpq） | `UVPP_POSTGRES` 存储客户端 | submodule `third_party/postgresql` | `cmake/third_party/postgresql`（configure 只做代码生成；Git 检出需要 bison + flex） |
| Protobuf 21.12（`libprotobuf-lite` + `protoc`） | `UVPP_PROTOBUF` 控制面协议层 | submodule `third_party/protobuf` | CMake；交叉编译用 `UVPP_PROTOC_EXECUTABLE` 指定宿主机 protoc |
| simdjson 5.6.0 | `UVPP_INTEGRATIONS`（`json_scan` / ES / Consul JSON） | submodule `third_party/simdjson` | single-header `simdjson.cpp` 编入 uvpp |
| SQLite / SQLCipher | 元数据存储、PCDN 块缓存 | 普通源文件 `third_party/sqlite3`、`third_party/sqlcipher`（官方 amalgamation） | CMake；二选一条件编译 |
| KCP（ikcp） | `UVPP_KCP` | 普通源文件 `third_party/kcp`（uvpp 的 64 位 conv 分支，补丁有文档） | CMake |

SQLite 与 SQLCipher 保持普通源文件而不是 submodule：它们以单文件 amalgamation 发布，且两者都在同一个 `uvpp::store` C++ 接口之后，选哪个是条件编译问题，不是依赖解析问题。

## 时钟与定时器

uvpp 通过 `uvpp::clock`（`include/uvpp/core/clock.h`）暴露两个单调时钟：

| 需求 | 时钟 | 示例 |
| --- | --- | --- |
| 协议超时：KCP/QUIC 重传、心跳、RTT、ICE/P2P 探测、限速、优雅退出 | `ClockType::uptime`（默认；设备休眠期间暂停） | `Timer::Start(delay, cb)` / `Loop::RunAfter(delay, cb)` / `clock::uptime_ns()` |
| 跨休眠计算的业务期限：会话 TTL、离线/部署任务、缓存 TTL | `ClockType::continuous`（设备休眠期间继续走） | `Timer::Start(delay, cb, ClockType::continuous)` / `Loop::RunAfter(delay, cb, ClockType::continuous)` / `clock::continuous_ns()` |
| 日志与自然时间对齐 | 墙钟 | `UnixMillis()` / `FormatRfc3339()` |

```cpp
auto timer = uvpp::Timer::Create(loop.get(), {uvpp::ClockType::continuous, false});
timer->Start(std::chrono::minutes(30), []() { /* session expired */ });
auto caps = uvpp::clock::Capabilities();   // backend names + continuous_degraded
```

时钟读取返回 `Result<Nanos>`，失败时带 libuv 的负错误码（绝不返回假的 0）。`continuous` 定时器在唤醒后于下一个 loop 迭代开始时补偿：一次性定时器按期限顺序触发一次，重复定时器把错过的周期合并到下一个未来周期。不承诺后台唤醒。

## 文档地图

| 文档 | 内容 |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | 完整 API 参考：错误模型、类型后缀与选型、能力表、各模块细节与示例 |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | 性能实测：方法、逐轮数据、系统调用成本、上限与剩余空间 |
| [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) | 八场景端到端矩阵：工作量、`scripts/bench-regression.sh`、只给比值的基线表，以及会让一次测量作废的陷阱 |
| [`docs/SCALING.md`](docs/SCALING.md) | 一个端口铺到多核与多进程：三种支持的形态、哪些是"每 worker"而非"每服务"、优雅排空、Windows 的限制，以及还缺什么 |
| [`docs/ARCH-SIGNALING.md`](docs/ARCH-SIGNALING.md) | 信令服务架构设计：接入与信令分离、归属表、容量模型、迁移 |
| [`docs/PLAN-SIGNALING.md`](docs/PLAN-SIGNALING.md) | 信令 L1–L9 批次：线协议、接入连接层、会话层、接入点列表调度、客户端竞速，以及后续批次 |
| [`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md) | 共享 UDP socket 布局（magic + 协议类型字节）、QUIC 后端适配契约、横评方法与修掉的 bug |
| [`docs/ARCH-PROTOBUF.md`](docs/ARCH-PROTOBUF.md) | 统一控制面 Protobuf 层：schema 树、信封、双读单写与落地状态 |
| [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md) | 日志模块同台对比基准与方法 |
| [`docs/PERF-NEXT.md`](docs/PERF-NEXT.md) | 明文格剩余差距在哪里、怎么测 |
| [`docs/DESIGN.md`](docs/DESIGN.md) | 设计契约与取舍 |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Go 风格协程层的用法 |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | 部署与运维 |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC 协议栈评估 |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | 平台支持与基线 |
| [`docs/PLAN-PCDN-SERVICES.md`](docs/PLAN-PCDN-SERVICES.md) | PCDN 控制面：七个服务、S1–S8 批次、Redis 三池、落地记录 |
| [`docs/RUNBOOK-PCDN.md`](docs/RUNBOOK-PCDN.md) | PCDN v1 运维手册：部署步骤、告警口径、回滚 |
| [`docs/PLAN-CHAT-SERVICE.md`](docs/PLAN-CHAT-SERVICE.md) | 聊天服务：一次性身份、房间生命周期、P0–P4 批次 |
| [`docs/PLAN-EVENT.md`](docs/PLAN-EVENT.md) | 事件订阅收敛：`detail::Topic<T>`、协程流与事件路径规矩 |
| [`CHANGELOG.md`](CHANGELOG.md) | 变更记录 |

`docs/` 下大部分文档为中文；[`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) 与 [`docs/PERF-NEXT.md`](docs/PERF-NEXT.md) 为英文。

## 许可证

MIT，见 `LICENSE`。uvpp 以静态或动态方式链接 libuv（MIT）；二进制分发须附 libuv 的许可声明。详见 `THIRD_PARTY_NOTICES.md`。
