# uvpp API 参考

这是 [中文 README](../README.zh-CN.md) 的完整版：逐模块的类型、线程约束与示例。入口与选型请先看 [README](../README.md)（英文）或 [中文 README](../README.zh-CN.md)。本文为中文。

## v7.0.0 迁移要点

- 公共头拆分：`signaling/signaling.h`、`core/go.h`、`core/cache.h` 变为伞头，按需包含子头即可，旧包含方式仍可用。
- `Endpoint` 头文件改为 `<uvpp/core/endpoint.h>`；TCP/Pipe 流适配器与协程 connect/accept awaiter 位于
  `<uvpp/transport/tcp_stream.h>`、`<uvpp/transport/pipe_stream.h>`。
- KCP 协议核心按层拆分：`<uvpp/transport/kcp_wire.h>`（29B 线格式，唯一来源）、`kcp_frame.h`（帧/AEAD）、
  `kcp_conv.h`（conv64 分配器）、`kcp_handshake.h`（控制帧与协商）、`kcp_session.h`（路径验证与 demux）；
  `kcp.h`（`KcpConn`，socket-free ARQ）保持不变。符号名去掉 `V2` 版本号（`KcpFrame`、`KcpDemux`、`KcpNegotiator` 等）。
- 类型名统一 PascalCase、选项结构统一 `*Options`、模块前缀去重；6.0.0 的 `[[deprecated]]` 旧名别名已于 7.0.0 全部删除，
  代码里只有规范名一种写法，不再有别名层。
- 完整逐项列表见根目录 `CHANGELOG.md` 的 7.0.0 条目与 `docs/LAYOUT-MAP.md`。

## 错误处理：只有错误码

```cpp
int rc = 0;
auto tcp = uvpp::Tcp::Create(loop, &rc);       // 失败返回 nullptr，原因在 rc
if (!tcp) { fprintf(stderr, "%s\n", uvpp::StrError(rc).c_str()); return rc; }

rc = tcp->Connect(addr, [](int status) {});    // 0 成功，负值是 libuv 的 UV_E*
if (rc < 0) { /* ... */ }
```

约定：`0` 成功，负值 = libuv 负错误码（`UV_ECONNREFUSED` 等）。没有 `try`、没有 `throw`、没有 `std::error_code`。

两层报错，各有其位：

| 层 | 形态 | 例子 |
| --- | --- | --- |
| libuv 保真层（句柄包装、单次调用） | `int` 返回码 / `Create(..., int* error)` | `Tcp::Create(loop, &rc)`、`tcp->Connect(...)`、`tcp->Write(...)` |
| 入口点（拿到一个 client / server / 连接） | `Result<T>`（要等待则是 `Task<Result<T>>`） | `http::Client::Create(loop, opts)`、`TcpListener::Listen(loop, ep)`、`ws::DialUrl(loop, url)` |

入口点契约（`docs/DESIGN.md` §17.28，`tests/unit/core/test_api_surface.cc` 钉住）：动词只有 `Dial`（客户端）/`Listen`（服务端）/`Accept`；参数顺序 `(loop, 目标, 自己的 Options, 通用 ListenOptions, CancelToken)`；loop 永远显式，传 `nullptr` 是 `UV_EINVAL`，不去猜 `Loop::Current()`。

三层（`docs/DESIGN.md` §17.29）：**`XxxClient` 拥有 1..N 个 `XxxStream`（竞速/连接池/重连重试）→ `XxxServer` 拥有 listener + 会话集合 + 上限 + 优雅停 → `XxxService` 只放业务（路由/请求响应/协议编解码）**。

```cpp
// 服务端：一个对象 = 监听器 + 会话上限 + 优雅停
auto server = uvpp::StreamServer::Listen(loop, Endpoint::AnyIpv4(9000), EchoHandler);
UVPP_GO(loop, (*server)->Serve());                 // accept 循环
co_await (*server)->Shutdown(5s);                  // 半关 → 等 handler → 超时强关

// 客户端：一个对象 = 重试策略 + 它拨出来的连接
auto client = uvpp::StreamClient::Create(loop, StreamClientOptions{.attempts = 3});
auto conn = co_await (*client)->Dial("example.com", 9000);   // Result<DialResult>
auto pipe = co_await (*client)->DialPipe("/run/app.sock");   // 同一个入口，同一个重试策略
auto kcp = co_await (*client)->DialKcp(Endpoint::Parse("1.2.3.4:9000"));
```

六个传输六个命名空间（`docs/DESIGN.md` §17.31）：`tcp::` / `udp::` / `pipe::` / `kcp::` / `http::` / `ws::`，每个都有 `Client`（拨号/请求）、`Server`（监听 + 停）、`Session`（一条连接；`udp` 没有，因为报文没有会话）。

```cpp
auto server = uvpp::tcp::Server::Listen(loop, Endpoint::AnyIpv4(9000), EchoSession);
UVPP_GO(loop, (*server)->Serve());

auto client = uvpp::tcp::Client::Create(loop, uvpp::tcp::ClientOptions{.attempts = 3});
auto session = co_await (*client)->Dial("example.com", 9000);   // tcp::Session = TcpStream
```

处理函数的形状跟着"有没有会话"走：`tcp::Server`/`pipe::Server`/`kcp::Server` 的 handler 拿到 `std::shared_ptr<Stream>`，`http::Server` 拿到 `Connection&`，`udp::Server` 拿到 `(self, from, payload)`——`ContextHandler` 把 server 递进去，所以回包不需要全局变量。

这是**门面**不是第二套实现：`tcp::Client` 持有 `uvpp::StreamClient`，`engine()` 随时可取回（跨传输、`Adopt`、`DialResult` 的细节都在引擎上）。

地址在三层同答（`docs/DESIGN.md` §17.30）：`server->local_endpoint()` / `server->listener()->local_endpoint()` / `stream->peer_endpoint()`。socket 有地址、pipe 有名字，所以 `local_endpoint()` 与 `local_name()` 成对提供、默认空——调用方不必先问传输类型。旋钮集合一律 `XxxOptions`（3.22 的 `XxxPolicy` 保留为别名），会话计数一律 `connection_count()`。

## 类型后缀与选型：`Stream` / `Listener` / `Client` / `Server`

后缀说明**责任**，不说明传输。想知道"我要的东西叫什么"，查这张表：

| 我想要 | 用哪个 | 备注 |
| --- | --- | --- |
| 按传输选东西（推荐） | `tcp::` / `udp::` / `pipe::` / `kcp::` / `http::` / `ws::` 下的 `Client` / `Server` / `Session` | 门面，比引擎窄：`tcp::Client` 没有 `DialPipe`，`pipe::Server` 没有 `ListenKcp` |
| 一条连上的 TCP/管道/KCP/TLS 连接 | `TcpStream` / `PipeStream` / `KcpStream` / `TlsStream` | 都实现 `Stream`：`Read`/`WriteV`/`WriteShared`/`Drain`/`Shutdown` |
| 拨号并拿到连接 | `StreamClient::Dial`/`DialEndpoint`/`DialPipe`/`DialKcp`（带重试）；保真层 `Dialer::Dial`（竞速）、`ConnectTo`/`ConnectPipe`（awaiter）、`KcpStream::Dial`、`ws::DialUrl`；KCP 协商控制面使用 `KcpNegotiator`/`KcpConvSpace`（64 位 conv） | 客户端动词一律 `Dial`/`Connect`；四个传输同一入口 |
| 监听并收连接 | `TcpListener` / `PipeListener` / `KcpListener` | 只负责 accept，不持会话；`local_endpoint()`/`local_name()` 报告绑在哪 |
| 起一个能收场（上限 + 优雅停）的传输服务端 | `StreamServer`（`Listen` / `ListenPipe` / `ListenKcp`） | 连接型：TCP / 管道 / KCP 同一个对象 |
| 客户端要重试/退避/竞速 | `StreamClient`（或 `Dialer` + `ConnectAny`） | 返回 `DialResult`（`stream` + `attempts`） |
| UDP 服务端 / 客户端 | `DatagramServer` / `DatagramClient` | 报文型没有会话：在途上限 + 请求/应答/超时 |
| HTTP 路由表（可跨 server 共享） | `http::Service` | `http::Server::UseService()` |
| HTTP 客户端（池/重定向/截止时间/压缩/TLS） | `http::Client` | `Create` 返回 `Result` |
| HTTP 服务端（路由/keep-alive/WS 升级/优雅停） | `http::Server` | `Listen` 返回 `Result` |
| HTTP 内容/条件请求/Range（ETag 304、206/416、multipart） | `http::ServeContent()` | `http_content.h`，路由处理器内 `co_await` |
| WebSocket 会话 | `ws::Connection`（`ws::DialUrl` / `ws::Client::Dial` / `ws::Accept` 产出） | 101 之后两端同型；服务端是 `http::Server` 的一次升级，没有 `ws::Server` |
| libuv 句柄本身 | `Tcp` / `Udp` / `Pipe` / `Timer` / `Poll` / `Signal` / `Process` / `Fs` | 名字与 `uv_*` 一一对应，同步动词 + 回调 |

刻意不叫 `TcpClient`/`TcpServer`/`ws::Server`：`TcpStream` 只是连接（没有池与重连），`TcpListener` 只是 acceptor（没有会话与路由），WS 的服务端是 `http::Server` 的一层升级。理由与判据在 `docs/DESIGN.md` §17.28。

## 能力一览

| uvpp 类型 | libuv 原语 | 用途 | 线程约束 |
| --- | --- | --- | --- |
| `Loop` | `uv_loop_t` | 单线程事件循环 + 线程安全任务队列；`GetMetrics()` 给出 `loop_count`/`events`/`events_waiting`（`Options::metrics_idle_time` 打开后还有空闲时间） | 创建/运行/销毁在同一线程；`Stop/Post/RunInLoopSync` 任意线程 |
| `LoopThread` | `uv_thread_t` | 自带线程的事件循环，`MakeOnLoop<T>()` 在 loop 线程建句柄 | 任意线程调用 |
| **`LoopPool`** | `uv_thread_t` × N | **多 loop 池**：N 个自带线程的 loop；`Next()` 轮转、`Post`/`RunInLoopSync`/`MakeOn<T>` 按 worker 寻址、`IndexOfCurrentThread()` 让任务知道自己落在哪；`Metrics()`/`TotalMetrics()` 汇总每个 worker 的迭代数、事件数、空闲时间。配 `Tcp::Bind(ep, UV_TCP_REUSEPORT)` 就是"每 worker 一个监听，内核分发" | `Start/Stop/Join/Post` 任意线程 |
| `Async` | `uv_async_t` | 跨线程唤醒 / 投递（libuv 唯一线程安全的句柄） | `Send()` 任意线程 |
| `Timer` | `uv_timer_t` | 一次性 / 重复定时器，`Again()`、`SetSelfClosing()` | 启动/停止在 loop 线程 |
| `Poll` | `uv_poll_t` | fd / socket 可读可写、断开、优先级 | 启动/停止在 loop 线程 |
| `Signal` | `uv_signal_t` | 进程信号 → 回调，支持 oneshot；协程里用 `co_await NextSignal(sig)` 直接等一次投递 | 启动/停止在 loop 线程 |
| `Idle` / `Prepare` / `Check` | `uv_idle_t` 等 | 每次迭代的三个钩子（Prepare/Check 可夹住 poll 测耗时） | 同上 |
| `Work` | `uv_queue_work` | 线程池跑阻塞任务，回调回 loop 线程 | `Submit()` 任意线程 |
| **`Process`** | `uv_spawn` | **子进程**：`Spawn(loop, ProcessOptions{file, args, env, cwd, stdin_mode/stdout_mode/stderr_mode, detached, uid/gid})`，三个 `*Pipe()` 就是普通 `Pipe`，`OnExit()`、`HasExited()`、`Kill(sig)`，协程里 `co_await child->Wait()` | 创建/启动在 loop 线程；`Kill()`/`HasExited()`/`status()` 任意线程 |
| **`Random`**（`uvpp/random.h`） | `uv_random` | **OS CSPRNG**：`RandomBytes(buf, size)`（阻塞、无 loop、任意线程）、`RandomUInt64(&v)`、`RandomHex(&str, bytes)`（小写 hex id，按 1 KiB 分块）、协程 `co_await RandomFill(loop, buf, size)`（走线程池） | 同步形式任意线程；`RandomFill` 在协程内，loop 线程 |
| `Tcp` | `uv_tcp_t` | **客户端**（`Connect`）与**服务端**（`Bind`+`Listen`+accept 回调），`ReadStart/Write/TryWrite/Shutdown/SetNoDelay/SetKeepAlive`，`WriteQueueSize/NativeSocket` | loop 线程（`Close()` 除外） |
| `Pipe` | `uv_pipe_t` | **Unix domain socket / Windows 命名管道**，客户端 + 服务端，`Adopt()` 接管已有 fd，`LocalName/PeerName` | 同上 |
| `Udp` | `uv_udp_t` | **服务端**（`Bind`+`RecvStart`+`SendTo`）与**客户端**（`Connect`+`Send`+`RecvStart`），广播、TTL、**组播**（`JoinMulticastGroup`/`LeaveMulticastGroup`/`SetMulticastInterface`/`SetMulticastLoop`/`SetMulticastTtl`），`SendQueueSize/NativeSocket` | 同上 |
| **`stun::Service`**（`uvpp/p2p/stun_server.h`） | `LoopThread` × N | 多 worker STUN 服务（S7）：每 worker 一个 `Loop` + `Responder`，`SO_REUSEPORT` 共享 2x2 地址端口；`ServiceOptions`（workers、responder 默认 2000 pps/源）；可选 `integrity_secret` 要求 MESSAGE-INTEGRITY；`ServiceStats` + `PrometheusMetrics()` 输出 `stun_binding_total{mapped_family,behavior}` | 线程安全（`Listen/Close/stats` 可从任意线程） |
| **`stun::Client` / `stun::Responder` / `stun::Message`**（`uvpp/stun.h`） | `uv_udp_t` | **NAT 行为探测**（RFC 5389 + 5780）：`Message` 是 binding 报文的编解码（4 字节对齐、属性透传、XOR-MAPPED 的 v4 cookie / v6 cookie+transaction），`Client::Bind` 拿回自己的公网地址，`Client::Discover` 跑三到五次探测给出**映射行为 + 过滤行为**（各四档），`Client::Exchange` 是低层逃生口（回包按 transaction id 关联，所以能收「换源地址发回来的答复」）；`Responder` 是双 IP 双端口的服务端，认 `CHANGE-REQUEST`/`RESPONSE-PORT`，回 `RESPONSE-ORIGIN`/`OTHER-ADDRESS`——RFC 5780 的行为分类必须有这样一个服务，公网 STUN 不提供 | 协程内，loop 线程 |
| **`ice::Agent`**（`uvpp/ice.h`） | `uv_udp_t` | **把候选变成一条已验证的路**（RFC 8445）：一个 agent 独占一个 UDP socket（STUN 与数据同端口），host / srflx 候选采集、pair priority 排序、Ta 节奏与 RTO 退避、MESSAGE-INTEGRITY（HMAC-SHA1）+ FINGERPRINT（CRC32）校验、角色冲突按 tiebreaker 收敛、nomination、prflx 学习、consent 存活（连续 3 次无答复即 `Disconnect()`），以及只在选中对端上转发的数据通路；`CandidatePriority`/`Foundation`/`PairPriority` 是不需要 socket 的纯函数 | 协程内，loop 线程 |
| **`signaling::Server` / `signaling::Client` / `signaling::Session`**（`uvpp/signaling.h`） | `uv_tcp_t`（+ 可选 `TlsStream`） | **信令通道骨架**：`varint(总长) + 20 字节头 + TLV body` 的帧（`seq`/`ack`/`request_id`/`flags`），`Message` = 8 种核心消息 + `Unknown` 原样透传；服务端 `Create/Serve/Shutdown/Deliver/Migrate`，客户端 `Connect/Send/SendFrame/Request/Receive/Close`，会话状态机 `new → id_claimed → ready`，**seq/ack 不是重传而是续传/去重锚点**（服务端方向 per-`ClientId` 一条流，跨重连连续），`request_id` 服务端去重（命中回 `kDuplicate` 且不重做副作用），离线队列按原 seq 补发并按 TTL 丢弃，心跳保活 + 路由 TTL（`ClientStore`/`RoutingStore`/`AuthVerifier`/`IdGenerator`/`TicketSigner` 五个接口，内存实现可选） | 协程内，loop 线程 |
| **`signaling::CatalogService` / `CatalogClient`**（`uvpp/signaling_catalog.h`） | `signaling::` 的会话 | **资源目录同步**：`catalog_delta`（`base_seq`/`seq`/`epoch` + 一批 `CatalogOp`）、`catalog_snapshot`（全量替换）、`catalog_status`（幂等续租/改状态，不推位点）；服务端 = 位点 + 重放窗口 + 整批全应用或全拒 + 租期（单调时钟、读时过期）+ 按 ClientId 的令牌桶限流；客户端 = 本地镜像 + 待发队列（`add`/`del` 抵消）+ 位点滑出自动改发全量 + `RenewLoop` 续租；`CatalogStore`/`MemoryCatalogStore` 可替换，`ServerOptions::on_session_closed` → `DropOwner` 让"进程崩了块就消失" | 协程内，loop 线程 |
| **`nat::Pmp` / `nat::Pcp`**（`uvpp/nat.h`） | `uv_udp_t` | **端口映射**（NAT-PMP RFC 6886 + PCP RFC 6887）：`FindDefaultGatewayIpv4()` 读路由表拿网关（Linux `/proc/net/route`、macOS/iOS `PF_ROUTE`、Windows `GetBestRoute2`）；`Pmp::ExternalAddress` 拿公网地址、`Map`/`Unmap` 建/撤映射；`Pcp::Map` 一条 RPC 拿回分配到的外部地址与端口；回包按 opcode + internal port（PMP）或 96 位 nonce + client IP（PCP）关联，不是我的包不算重传；重传按 RFC 翻倍、封顶 30 秒、可取消；错误码覆盖 `UV_ETIMEDOUT`/`UV_EACCES`/`UV_ENOSPC`/`UV_ENETUNREACH`/`UV_ENOTSUP` | 协程内，loop 线程 |
| **`tlv::Reader` / `tlv::Writer` / `tlv::Map`**（`uvpp/tlv.h`） | 纯内存 | **带编号字段的消息体编解码**（`tag varint + len varint + value`）：`Reader` 逐字段零分配迭代、`Map` 一次解析 + 按 tag 取值（`GetBytes`/`GetUint`），`Writer` 追加到调用方的 `std::string`；**未知 tag 用 `Field::raw` 原样透传**（`CopyUnknown`），这是"新增字段不破坏旧解析"唯一靠得住的落地方式；非规范 varint、tag 0、截断体一律 `UV_EPROTO`，单字段/字段数/总额三个上限分别 `UV_EMSGSIZE`/`UV_E2BIG`/`UV_EMSGSIZE`；写端失败粘滞且单次失败不落半条字段 | 任意线程，无 I/O |
| `Endpoint` | — | IPv4/IPv6 地址值类型，`Parse/ToString/Local/Remote` | 无约束 |
| **`InterfaceList`** | `uv_interface_addresses` | 本机网络接口快照（`uvpp/interface.h`）：每个地址一条 `InterfaceAddress{name, internal, mac, address, netmask}`，`Refresh()` 重读（VPN/漫游后必须刷），`FindFirst(family)`、`FindByName`、`FindFor(peer)` 按网段匹配、`NameFor(peer)` 直接给出组播接口名 | 无约束（一次性读表） |
| **`Os`**（`uvpp/os.h`） | `uv_os_*`、`uv_cpu_info`、`uv_uptime` | **主机事实**：`Hostname/Homedir/Tmpdir/ExePath/Cwd/Chdir`、`GetEnv/SetEnv/UnsetEnv/Environment`（未设置与空值是两个答案）、`GetUname`、`AvailableParallelism`（尊重 cgroup 配额与亲和性，才是 `LoopPool` 该用的数）、`CpuInfo`、`Uptime/LoadAvg/ResidentSetMemory`、`Pid/Ppid` | 无约束（纯查询，任意线程） |
| **`SocketOptions`** / `ApplySocketOptions` | `setsockopt` | **一组跨平台的 socket 选项**（`uvpp/socket_options.h`）：`no_delay`、`keep_alive`（含 idle/interval/count 调优）、`linger`、send/recv buffer、low water、`broadcast`、`no_sig_pipe`（Apple）、`type_of_service`、`user_timeout`（Linux/Android）、`fast_open`/`fast_open_connect`、`max_segment`、`not_sent_low_water`；外加 `reuse_address`/`reuse_port`/`ipv6_only`/`exclusive_address_use` 的 fd 级设置与查询。平台表达不了的那一项回 `UV_ENOTSUP` 并**继续应用其余项**，`SocketOptionsReport` 逐项记账 | 任意线程（`Tcp::SetOptions`/`Udp::SetOptions` 需要 loop 线程取 fd） |
| **`clock`**（`uvpp/clock.h`） | `uv_hrtime` | **两种时钟**：`MonotonicNanos/Seconds` 与 libuv 定时器同源（RTT、重传、拥塞、超时都该用它，系统时间回拨不影响），`UnixMillis/UnixSeconds` 是墙上时间；`Stopwatch` 只记起点；`FormatRfc3339`/`ParseRfc3339` 用 civil-from-days 纯算术，不依赖 `strftime`/locale/`gmtime_r`（解析只认 UTC，`+08:00` 明确拒绝） | 无约束（纯查询） |
| **`util`**（`uvpp/util.h`） | 无（纯算术） | **链路上的小工具**：`HexEncode/HexDecode`、`Base64Encode/Base64Decode`（url-safe、padding 可关，解码两套字母表通吃）、`PercentEncode/PercentDecode`、`Crc32`（IEEE，zlib 同款）与 `Crc64`（XZ 同款，seed 可串联）、`HexDump`（offset + hex + `|ascii|`，按 `max_bytes` 截断）。**是校验和不是密码学**——`util` 里没有 MD5/SHA/BLAKE3 | 无约束（纯计算） |
| **`LinkQuality`**（`uvpp/quality.h`） | 无（纯计算） | **链路观测器**：RTT 的 last/min/mean/p50/p95/p99/max（固定 256 样本环 + nearest-rank，不急分配、不驻留堆）、RFC 3550 jitter、丢包三口径（显式 `OnPacketLost`、序号缺口 `ObserveSequence`、重排）、滑动 1 秒 goodput（定长环）、重传与 FEC 恢复/失败计数。`Snapshot(now)` 可挂在指标定时器上 | 无约束（一个实例一个线程；`Snapshot` 是 const） |
| **`TokenBucket`**（`uvpp/rate_limit.h`） | 无（纯计算） | **限速**：`TryTake(n, now)` / `Available(now)` / `NanosUntil(n, now)` / `Configure(rate, burst, now)`，每个 API 都接受显式 `now_nanos`，所以决策是纯函数、可完全单测；`NanosUntil` 对"永远得不到"（超过 burst、rate 为 0）返回 `UINT64_MAX` | 无约束（一个实例一个线程） |
| `Fs` | `uv_fs_*` | **异步文件 IO**：`Open/Read/ReadV/Write/WriteV/SendFile/Fsync/Fstat/Stat/Scandir/Rename/CopyFile/...`，带偏移、零拷贝 | 调用在 loop 线程，回调在 loop 线程 |
| `File` | `uv_file` | fd 的 RAII 拥有者，析构即 `close(2)`，`Read/Write/Fstat/...` 转发给 `Fs` | `Close()` 任意线程 |
| `DnsCache` | — | **解析结果缓存**：`(host, service, family)` → 地址表，TTL 表 + 负缓存（域名不存在记住 5s，别让重试循环压垮解析器）+ 容量上限（先淘汰最早过期的）；`ResolveWithCache()` 一行接起 `Lookup()`，命中不产生任何解析流量 | 方法内部加锁；协程侧在 loop 线程 |
| `Dialer` / `ConnectAny` | `uv_tcp_connect` | **Go `net.Dialer` 的形状**：数值地址短路、域名走缓存、按 RFC 8305 家族交错排序、每 250ms 错开发起下一个候选、第一个成功者胜出并取消其余（每个 attempt 自带超时且是竞速的子取消）；`Dial(host, port)` 返回 `DialResult{stream, remote, from_cache, attempts}` | 协程内，loop 线程；一个 Dialer 可重复 dial |
| `Resolver` / `ResolveRequest` | `GetAddrInfoExW` / `CFHost` / `uv_getaddrinfo` | 异步域名解析，返回值是 `Address` 而非 `addrinfo*`；`Reverse()` 做反向解析 | `Resolve()` 任意线程，回调在 loop 线程 |
| `Task<T>` / `Spawn` / `Go` / `Detach` / `Join` | `std::coroutine` | **Go 风格协程**：惰性、move-only、帧随作用域销毁；`Go(loop, task)`/`UVPP_GO` 起 detached 协程，`Spawn` 返回 `JoinHandle`，`Detach`/`Join` 显式表达分离与等待 | `Spawn()`/`Go()` 任意线程（跨线程自动 marshal） |
| `Sleep` / `SchedYield` | `uv_timer` / `uv_async` | 协程内定时等待与让出 tick（`time.Sleep` / `runtime.Gosched`） | 协程内，loop 线程 |
| `JoinHandle` / `Spawn` | — | **可等待的 `go`**：`co_await` 即 join，`Cancel()` 触发协作取消，`done()` 轮询 | `Spawn()` 任意线程 |
| `TaskGroup` / `WhenAll` / `WhenAny` | — | 一组协程的统一 join / 统一取消 | 协程内 |
| `ErrGroup` | — | Go 的 `errgroup`：第一个失败决定组错误并取消其余成员；**自己取消不算失败** | 协程内 |
| `AsyncOnce` / `Semaphore` / `Ticker` | `uv_timer` | `sync.Once`（失败粘住、取消可重试）、计数信号量、`time.Ticker`（慢订阅者合并 tick） | 协程内 |
| `CancelToken` / `CancelSource` / `Deadline` | `uv_timer` | **协作取消**：`context.WithCancel` / `WithTimeout`；被取消的 `co_await` 返回 `UV_ECANCELED`/`UV_ETIMEDOUT` | `Cancel()` 任意线程 |
| **`Context` / `Select`**（v4.13） | `uv_timer`（`WithTimeout`） | **Go 风格上下文与多路等待**：`Context::Background().WithValue/WithCancel/WithTimeout/WithDeadline`，`Done()/reason()/IsTimeout()`；`Select(cases...)` 支持 `SelectRecv`/`SelectSend`/`SelectSleep`/`SelectCancel`/`SelectHandle`/`SelectDefault`，可传显式 token；分支随机尝试、最多执行一次 channel 操作 | 协程内，loop 线程 |
| **`RWMutex` / `After`·`AfterFunc` / 组合器**（v4.14） | `uv_timer`、已有 `Stream` | G2：`RWMutex` 读写锁（FIFO、防写饥饿、可取消）；`Ticker::Reset/period`、`After`、`AfterFunc`；`Copy/CopyN`（`ReadAtMost` 保留剩余字节）、`Singleflight`、`FanIn/FanOut/Pipeline`；`GoOn(loop, fn)`；`ErrGroupOptions{limit,aggregate_errors}` | 协程内，loop 线程 |
| **公平性 / 观测 / Cookbook**（v4.15） | `uv_timer`、已有 `ResumeCoroutine` | G3：`SchedYield` 显式让出 + `Options::long_task_warn_threshold` 长任务告警；`Metrics` 新增 `tasks_spawned/completed`、`parks`、`cancels`、`wait_p50/p95/p99_ns`、`max_wait_ns`、`max_task_duration_ns`、`long_task_warnings`；`docs/GO-COOKBOOK.md` + `examples/go_{context,channel,select,errgroup,ticker}.cc` | 协程内 / loop 线程 |
| `Result<T>` / `UVPP_TRY` | — | 错误码 + 值的联合体（`std::expected` 的最小子集），没有异常也能 `?` 式传播 | 无约束 |
| `Channel<T>` | — | Go 的有缓冲/无缓冲 channel：`Send/Recv/TrySend/TryRecv/Close`、`Range(fn)`、`Len/Cap`，可选 `CancelToken` 限时；与 `Select` 配合使用 | 协程内；`Close` 任意线程 |
| `WaitGroup` / `Event` / `Mutex` | — | `sync.WaitGroup`、`close(done)` 广播、公平协程互斥量 | 协程内 |
| `NextSignal` | `uv_signal_t` | Go 的 `<-sigCh`：`Result<int>` 拿到信号号；`UV_ECANCELED` 超时、`UV_EOF` 句柄已关 | 协程内，loop 线程 |
| **`Stream` / `Listener`** + `TcpStream` / `TcpListener` / `PipeStream` / `PipeListener` | — | **传输抽象**：TCP 与管道的统一读写面（`Read`/`Write`/`WriteV`/`WriteShared`/`Drain`/`Shutdown`/`WaitClosed`/`Close` + `Accept`），协议代码写一次；`ReadExactly`/`ReadUntil` 是建在它上面的分帧；测试里可换成 `MemoryStream` | 协程内，loop 线程 |
| `ByteBuffer` / `ByteBufferPool` | — | **写路径的字节容器**：可增长/可消费的连续字节，按 5 档 size class 池化复用（`Acquire` 返回 `shared_ptr`，池先死则直接 delete）；`WriteV` 与 `WriteShared` 都从池里拿 | 无约束（池内部加锁） |
| **`SessionSet` / `Serve` / `GracefulStop`** | — | **服务外壳**：`Serve` 是"接、登记、派发"三合一的 accept 循环；`GracefulStop` 是 `http.Server.Shutdown` 的形状——停接新连接 → 半关闭所有会话（对端看到正常 EOF）→ 等 handler 收尾 → 超时强关并给出 `StopReport{sessions, forced}` | 协程内，loop 线程 |
| **`TlsContext` / `TlsStream`**（`-DUVPP_TLS=ON`） | OpenSSL 3，无 libuv 原语 | **TLS 是 `Stream` 的装饰器**：内层是任意 `Stream`（TCP、管道、甚至另一个 `TlsStream`），握手与 `Read/Write` 都是协程；memory BIO + 显式 WANT_READ/WANT_WRITE 泵，不受 fd 限制、不碰 `uv_poll`；证书/私钥/信任根全部走 PEM 字符串，`server_name` 同时做 SNI 与主机名校验，ALPN 按服务端偏好协商 | 协程内，loop 线程（一个 `TlsStream` 不跨线程） |
| **`DtlsContext` / `DtlsSession`**（`-DUVPP_TLS=ON -DUVPP_DTLS=ON`，v4.12） | OpenSSL 3（DTLS 1.2），无 libuv 原语 | **数据报安全会话**：socket-free，自定义 datagram BIO 进出队列，`FeedDatagram` 入站 / `WriteDatagram` 出站，`Handshake` 协程驱动 `DTLSv1_get_timeout` + `DTLSv1_handle_timeout` 重传；PSK 或 PEM 证书/mTLS，客户端 `verify_peer` 强制主机名校验，ALPN，MTU 预算与 64B record 预留；篡改/重放 fail closed，握手前读写 `UV_EPROTO`，`Close` best-effort close_notify | 协程内，loop 线程 |
| **`Codec`**：`LengthPrefixedCodec` / `LineCodec` | 无（纯 `Stream` 之上） | **分帧**：长度前缀（u8/u16/u32/varint/无前缀，可选大小端）与行分隔两种最常见的消息边界；`ReadMessage()` / `WriteMessage()` / `WriteMessageV()` 都是协程，超长报文以 `UV_EMSGSIZE` 拒绝而不是把内存吃光 | 协程内，loop 线程 |
| **`MockStream`** | 无（内存） | **协议的单测传输**：`CreatePair()` 得到一条双向内存线，`Feed()` 灌入、`written()` 取出；`SetReadChunk()` 强制部分读，`FailNextRead`/`FailNextWrite` 注入错误，`Shutdown()` 即对端 EOF。同一份协议代码在它和真 socket 上跑同样的用例 | 任意线程（`Feed/written` 加锁） |
| **`filter::StreamFilter`** + `MakeByteCounter` | 无（纯 `Stream` 装饰器） | **字节级过滤器**：变换的是字节，不知道消息边界（记录分帧、混淆、字节计数、流密码）；实现 `Encode`/`Decode`/`Finish` 即可插进任意 `Stream` 链 | 沿用内层 `Stream` 的线程约束 |
| **`filter::MessageFilter`** + `MakeCompressor` / `MakeCipher` / `MakeBase64` / `MakeEncodeFilter` | 无（`Codec` 装饰器）+ 可选 zlib / OpenSSL Crypto | **消息级过滤器**：变换的是整条消息（压缩、AEAD、MAC、base64、序列化适配）。每个工厂都可选具体实现，模块没编译进来时返回 `UV_ENOTSUP` | 协程内，loop 线程 |
| **`filter::Stack` / `filter::Build`** | — | **一条变换链的配置**：`Build(codec, stack)` 按固定顺序套上压缩与加密（顺序由线序决定，不可调），空栈原样返回 | 无约束 |
| **`fec::Sender` / `fec::Receiver`** | 无（GF(256)，纯算术） | **前向纠错**：字节流切成分块符号，每 `k + r` 个数据报一组，任意 `k` 个到达即可还原（擦除解码：块号与块内下标在头里，缺哪个是已知量）；块头自带 k/r/scheme/symbol_size，所以参数中途可改、接收端自动跟随 | 无约束（纯计算，不碰 loop） |
| **`fec::LossEstimator`** / `fec::Policy` / `Recommend` | — | **自适应参数**：把实测丢包率变成 `(k, r)` 的**纯函数**决策（二项尾概率 + 迟滞），库不猜网络、不藏超时，闭环由应用显式完成 | 无约束 |
| **`http::Connection`**（`-DUVPP_HTTP=ON`，默认开） | 无（纯 `Stream` 之上） | **HTTP/1.1 消息层**：报文头解析（字节预算 + 字段数上限 + 注入拒绝）与报文体分帧（Content-Length / chunked + trailer / close-delimited，按 RFC 9112 优先级），`keep_alive()` 由头部推导（**消息层不重连**：为 false 时调用方自行重连，需要自动重放的用 `http::Client`）；`ReadBodyChunk`/`WriteBody` 流式收发，`ReadBody` 是带上限的便利；服务端与客户端共用同一个对象 | 协程内，loop 线程（一个连接不跨线程） |
| **`ws::Connection`** + `ws::Accept` / `ws::Dial`（`-DUVPP_HTTP=ON`） | 无（自带 SHA-1 与 base64） | **WebSocket（RFC 6455）**：握手复用 `http::Connection`（`TakeBuffered()` 交接已读到的帧字节）；掩码方向、分片重组、控制帧（ping 自动 pong、pong 吸收）、关闭握手（回显对端状态码）、文本 UTF-8 校验全在层内；**`permessage-deflate`（RFC 7692）按需协商**，未协商时 RSV 位即协议错误 | 协程内，loop 线程 |
| **`http::Server` / `http::Client` / `ws::DialUrl`**（`-DUVPP_HTTP=ON`） | 无（`http::Connection` 之上） | **一行路由、一行请求**：服务端是 accept 循环 + 每连接 keep-alive 协程 + 路由表 + 405/413/431 + `HEAD` 落 `GET` + `Expect: 100-continue` + 优雅停 + `OnWebSocket` 交棒；客户端是连接池 + 重定向 + 截止时间 + `https` 自动 TLS + 死连接重放 + `Accept-Encoding` | 协程内，loop 线程 |
| **`compress.h`**（依赖可选 zlib） | zlib（`-DUVPP_FILTER_ZLIB=ON`） | **应用层内容编码**：`Content-Encoding` 的协商/编码/解码（gzip、deflate、`Vary`、压缩后长度、`max_decoded_bytes` 炸弹防护），以及 WS `permessage-deflate` 的编解码底座；与传输过滤器链是两件事 | 无约束（纯计算） |
| **`KcpConn`**（`-DUVPP_KCP=ON`，默认开） | vendored `ikcp`，无 libuv 原语 | **socket-free 的 ARQ**：`Send`/`Recv`/`Input`/`Update`/`Check` 全是对内存状态的调用，唯一出口是 `OutputFn`——所以它能在测试里跑虚拟链路（虚拟时钟 + 丢包模型），也能接在任何数据报通道上 | 无约束（不碰 loop，不碰 socket） |
| **`KcpWireHeader` / `KcpFrame` / `KcpConvSpace` / `KcpNegotiator` / `KcpPathValidator` / `KcpDemux`**（`uvpp/transport/kcp_wire.h`、`kcp_frame.h`、`kcp_conv.h`、`kcp_handshake.h`、`kcp_session.h`） | 无 loop（纯协议核心，socket 由上层接入） | **唯一 KCP 64 位 conv 协议核心**：29B 统一头（`KcpWireHeader`：conv64 + keyphase ctrl）、明文/密文帧与 `header||src||dst` AAD、CSPRNG high/low 半位分配器（自增查重/reseed/fail closed）、`UVK2` PING/PONG/CONFIRM/PATH 控制帧、幂等限速协商与半开超时、每会话路径挑战验证/防放大/30s 老化、严格 AEAD-先于状态的 demux；v4.17 起 `ikcp.c`、`KcpConn`、`KcpStream`/`KcpListener` 与 P2P 全链路只保留 conv64，无 32 位 conv / UVKC 协商双栈 | loop 线程（协议状态机本身无 socket） |
| **`KcpStream` / `KcpListener`** | `uv_udp_t` + `uv_timer_t` | **KCP 当传输用（唯一 64 位 conv）**：`KcpOptions::conv`、`KcpConn::conv()`、`KcpStream::conv()` 均为 `uint64_t`；数据报固定 29B 统一头，每个数据报一帧，`KcpListener` 按前 8 字节 conv64 分用会话；半关闭是 12 字节 FIN（conv64 + `"uvpp"`，小于最小合法 KCP 帧 29B，永不误判，每 200ms 重发最多 20 次）；档位 `normal/fast/fast2/fast3/manual` 与 kcptun 同名同参；`KcpMigrationState`（`kcp_auth.h` / `kcp_migration.h`，`UVPP_KCP_CONV_MIGRATION` 默认开）提供 conv64 外层头、AEAD 密文认证迁移与显式 PlainTag，明文自动迁移默认关、公网禁用；`KcpAuthProvider` 同时供 `kcp_wire`/`kcp_frame`/`kcp_conv`/`kcp_handshake`/`kcp_session` 与 P2P 加密层复用 | 协程内，loop 线程 |
| **`P2pNegotiation*` / `TransportDialer`**（`uvpp/p2p_negotiate.h`、`uvpp/signaling_transport.h`，v4.06） | 传输无关（信令竞速适配 QUIC/TCP+TLS） | **统一 P2P 打洞协商控制面**：UVNP 固定 20B 信封 + TLV（`Offer/Answer/Candidate/Select/Commit/Abort`）、canonical transcript、固定上限与未知 critical 拒绝/可选透传；能力交集（不信任对端自报 modes）、整数权重评分 + tie-break 确定性选型（公网 TCP/TLS 直连 → QUIC → KCP → KCP+FEC，明文 fail closed）；协商状态机（重复/乱序/nonce/超时/abort/cancel）；信令通道固定 QUIC 密文 + TCP/TLS 密文并发 Happy Eyeballs 竞速，先安全握手者留用、败者取消，安全失败不换传输绕过，全失败指数退避+jitter，胜出类型 TTL 缓存为下次粘性首选，`Keepalive` 计量 QUIC idle/TCP ping-pong | 协程内，loop 线程 |
| **`UdpMainSocket` / `PathProbe` / `PathSet` / `EncodeUvnpProbe`**（`uvpp/p2p_udp.h`、`uvpp/p2p_path.h`、`uvpp/p2p_wire.h`，v4.07） | UDP 单主套接字 + 回调 sink（QUIC/KCP/STUN/Binder/Probe 共用） | **PCDN-P2P 数据面基础**：单 UDP socket 固定端口/冲突轮换/不 connect、STUN 原生透传与严格收包顺序、全局+每源令牌桶前置限流；20B UVNP 头 v1/v2 分派；固定 Binder/Probe（含 `k_path` MAC 与防放大）、内置 proto3 wire（无 libprotobuf）编码 v2 协商消息；候选 pair 并发打洞探测、PMTU 阶梯、PathSet 排名与失败冷却 | loop 线程 |
| **`P2pCrypto` / `P2pSignalingWire` / `KcpHub`**（`uvpp/p2p_crypto.h`、`uvpp/p2p_signaling_wire.h`、`uvpp/p2p_kcp.h`，v4.08） | OpenSSL Crypto（X25519/HKDF/AES-GCM）+ 主 UDP socket 回调 | **统一 P2P 安全与 KCP 数据面**：X25519+HKDF-SHA256 密钥调度（transcript/confirm/path/cookie/migrate/双向 KCP 密钥）、AES-256-GCM `KcpAuthProvider`、`k_path` HMAC；Protobuf 信令消息与 ≤4096B 自动分片/有界重组（单消息 ≤1MiB、最多 256 片、64 pending）；`KcpHub` 把 KCP 会话挂到 `UdpMainSocket` 的 `TYPE_KCP_PAYLOAD` sink/发包回调，支持 commit conv/tag/token、registry 激活、AEAD 密文/PlainTag/旧 raw 兼容与认证迁移；可选 KCP 内置 XOR-FEC（`UVPP_KCP_FEC`，运行时可关，分片先 AES-GCM 再 FEC） | loop 线程 |
| **`SignalingChannel` / `ObservedEvent` / `ScenarioMetrics P2P`**（`uvpp/p2p_signaling_wire.h`、`uvpp/p2p_metrics.h`、`uvpp/p2p_scenario_metrics.h`，v4.10） | 信令流（QUIC-TLS/TCP-TLS 竞速胜者）与主 UDP 回调 | **信令收口 + P2P 可观测性**：`SignalingChannel` 整包 ≤4KB 自动分片（逻辑消息 ≤1MiB/256 片）、串行写、自动回 Pong、`kError` `"UVSE"` 12B 回执、`kKeepalive` `"UVKA"` 16B 映射 `Keepalive`；`EventCallback` 覆盖 STUN/Binder/Punch/Probe/协商/切换/迁移/端口轮换/UDP 丢弃，桥接到 `ScenarioMetrics` 固定 tag 桶（无 IP/peer_id 高基数标签） | 协程内，loop 线程 |
| **`SocketGroup`**（`uvpp/p2p_socket_group.h`，v4.11，`UVPP_P2P_MULTI_SOCKET` 默认 OFF） | `UdpMainSocket` × N | **高隔离/多网卡多 UDP socket 可选组**：唯一 `kControl`（STUN/TURN、binder/probe/negotiate、信令）+ 多个 `kData`/`kAux`；运行时 `AddSocket`/`RemoveSocket`、按名设置 sink/发送、聚合 stats；重名/非法控制配置/超限/组内端点冲突（`UV_EADDRINUSE`）/移除控制 socket 全部 fail closed；关闭时公共头为空壳、零新增编译开销 | loop 线程 |
| **`DataTransport` / `AdaptiveModeController` / `ModeCoordinator`**（`uvpp/p2p_transport.h`，v4.09） | 主 UDP socket 回调（KCP/QUIC 共用） | **三模式数据面与自适应切换**：`DataTransport` 抽象；`KcpDataTransport` 映射 KCP 密文 / KCP 密文+FEC（FEC 为 KCP 内置可选层）；`QuicBackend` 回调式后端 + `QuicDataTransport` 把 QUIC 原始数据报封装为 `TYPE_QUIC_PAYLOAD` 走同一主 UDP socket（仅 TLS1.3 原生或叠加业务 AEAD，CID/SCID/reset token，迁移失败自动回滚）；四档链路质量 + 滞回状态机（5s 最小驻留、KCP 10s 优质回 QUIC、FEC 10s<12% 先降 KCP）；offerer 单方 `mode_switch` 协调（22B 固定载荷走信令 kind 8/9，epoch 防重放、拒绝/确认/回滚）；可选打洞前公网 TCP/TLS 快速路径，失败回落打洞 | loop 线程 |
| **`p2p::QuicBackend`**（`-DUVPP_NGTCP2=ON`，默认关） | ngtcp2 + picotls（`third_party/` submodule，树内构建，TLS 走 OpenSSL 3） | **QUIC 数据面**：后端不持有 socket，入站 `FeedDatagram()`、出站经 `Attach().send` 回调，与 STUN/KCP 共用同一个 UDP socket（2 字节前缀分流）；`QuicStream` 提供可靠有序字节流、`Migrate()`/`Rollback()` 走 PATH_CHALLENGE 语义；`Ngtcp2Options::ack_thresh` 控制主动 ACK 阈值（默认 16） | 协程内，loop 线程 |
| `ConnectTo` / `WriteTo` / `ReadFrom` / `ConnectPipe` / `Lookup` | `uv_connect` / `uv_write` / `uv_read` / `getaddrinfo` | **`co_await` 版 I/O**，失败以 `int` 错误码返回，不用异常 | 协程内，loop 线程 |

HTTP/1.1 · HTTPS · WebSocket · WSS 的 L1 验收结论见 [docs/HTTP-WS-TLS-AUDIT-FINAL.md](HTTP-WS-TLS-AUDIT-FINAL.md)（v5.5.5：66/66 P0 PASS、114/120 P1 PASS、5 项环境受限、1 项阻塞；**L1 有条件通过，仅对 Linux x86_64 运行时成立**，Windows / Android / iOS / macOS 本轮无运行证据）。逐条证据见 [matrix.md](audits/http-ws/2026-12-25/matrix.md) 与 [results.json](audits/http-ws/2026-12-25/results.json)。

设计取舍与参考实现缺陷逐条分析见 [docs/DESIGN.md](DESIGN.md)。

## Go 风格的协程层

回调层解决"一个事件"，协程层解决"一串事件"。同一个回显服务，用 `co_await` 写成顺序代码：

```cpp
using namespace std::chrono_literals;

uvpp::Task<uvpp::Result<void>> Session(std::shared_ptr<uvpp::Tcp> connection) {
  UVPP_DEFER(connection->Close());                       // 离开作用域（含帧被销毁）时执行
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(connection.get());
    if (!chunk) co_return uvpp::Result<void>{};          // UV_EOF：对端关了，读完就走
    UVPP_TRY_VOID(co_await uvpp::WriteTo(connection.get(), *chunk));
  }
}

uvpp::Task<uvpp::Result<void>> Serve(uvpp::Loop* loop, std::shared_ptr<uvpp::Tcp> server) {
  for (;;) {                                             // accept 循环就是一个协程
    auto accepted = co_await uvpp::Accept(server.get());
    if (!accepted) co_return uvpp::Error(accepted.error());   // UV_EOF: 服务端已关闭
    UVPP_GO(loop, Session(std::move(*accepted)));             // 一个连接一个协程
  }
}

int main() {
  auto loop = uvpp::Loop::Create();
  auto server = uvpp::Tcp::Create(loop.get());
  server->Bind(uvpp::Endpoint::AnyIpv4(8080));
  server->Listen(128);                                   // 队列模式：连接由 Accept() 取

  uvpp::Spawn(loop.get(), Serve(loop.get(), server));
  loop->RunUntilIdle();                                  // 干完活自己返回，不需要 Stop()
}
```

语义（完整推演见 [DESIGN §17](DESIGN.md)）：

- `uvpp::Task<T>` **惰性**：构造不执行代码，`co_await` 或 `Spawn()` 才开始跑。move-only。
- `UVPP_GO(loop, expr)` = Go 的 `go`：detached，无 join，跑完自毁帧并执行它的 `defer`；在 loop 线程外调用会自动 marshal 过去。需要 join/取消时用 `uvpp::Spawn`，它返回 `JoinHandle`。
- `UVPP_DEFER(stmt)` = Go 的 `defer`：作用域退出时执行，多个按逆序；协程里"作用域"就是帧，所以**被取消或被丢弃的协程也会执行 defer**。它不 `co_await`（帧销毁时挂起没有意义）。
- 没有异常：`co_await` 的结果是 `Result<T>`（值或负错误码），`UVPP_TRY(name, expr)` / `UVPP_TRY_VOID(expr)` 做 `?` 式提前返回；await `JoinHandle` 得到 `UV_ECANCELED` 表示它被取消了。`await_suspend` 返回 `false` 表示"同步就失败了，直接往下走"。
- loop 与 token 由 promise 自动注入：`co_await SleepFor(50ms)` 不用传 loop，每个协程自带 `CancelToken`，`JoinHandle::Cancel()` 开箱可用。
- `Loop::Run()` 是"worker 线程"语义（只由 `Stop()` 退出），`Loop::RunUntilIdle()` 是"跑完就回来"语义（没有任务、没有挂起协程、没有 armed 句柄就返回）。
  注意"armed 句柄"包含**一直不结束的 watcher**：一个还开着的 `Signal` 监听、一个 `RunEvery` 定时器，都会让 `RunUntilIdle()` 不返回——关停路径里要把它们 `Close()`/`Stop()`（`examples/core/coro_signal.cc` 就是这么做的）。

### 与 Go 的对应关系

| Go | uvpp | 说明 |
| --- | --- | --- |
| `go f()` | `UVPP_GO(loop, f())` / `Go(loop, f())` / `Spawn(loop, f())` | `Go`/`UVPP_GO` 是 fire-and-forget；`Spawn` 返回 `JoinHandle`，可 `co_await`/`Cancel()`；`Detach(handle)` 显式分离，`Join(handle)` 显式等待 |
| `defer f()` | `UVPP_DEFER(f())` | 逆序执行；协程被销毁时也执行 |
| `ctx, cancel := context.WithCancel(ctx)` | `Context ctx = parent.WithCancel(loop); ctx.Cancel();` 或 `CancelSource source{loop}; source.Token(); source.Cancel();` | 父子单向传播；取消是协作式：只在可中断的 `co_await` 点生效 |
| `context.WithTimeout(ctx, d)` | `Context ctx = parent.WithTimeout(loop, 500ms);` 或 `Deadline deadline(loop, 500ms); deadline.Token();` | 超时原因 `UV_ETIMEDOUT`；`Context.IsTimeout()` 可直接判别 |
| `context.WithValue(ctx, k, v)` / `ctx.Value(k)` | `ctx = ctx.WithValue("tenant", v); ctx.Value<T>("tenant");` | 值链不可变、子覆盖父；类型不匹配返回 `nullptr` |
| `ch := make(chan T, n)` / `ch <- v` / `<-ch` / `close(ch)` | `Channel<T> ch(n); co_await ch.Send(v); co_await ch.Recv(); ch.Close();` | 关闭后 `Recv` 先读空缓冲再返回 `UV_EOF`，`Send` 返回 `UV_EPIPE`；`Len()/Cap()`、`co_await ch.Range(fn)` |
| `select { case ...: ... default: }` | `co_await Select(SelectRecv<T>(ch, fn), SelectSend<T>(ch, v, fn), SelectSleep(...), SelectCancel(token, fn), SelectHandle(handle, fn), SelectDefault(fn));` | 返回 `Result<std::size_t>` 命中索引；分支随机顺序尝试、最多执行一次 channel 操作；失败分支清理后不消费 channel 值 |
| `var wg sync.WaitGroup` | `WaitGroup wg; wg.Add(); wg.Done(); co_await wg;` | `Count()==0` 时 `co_await` 立即返回 |
| `close(done)` 广播 | `Event ev; ev.Set(); co_await ev;` | 一次性广播：`Set()` 幂等，唤醒当前与之后的等待者 |
| `sync.Mutex` | `Mutex m; co_await m.Lock(); m.Unlock();` | FIFO 公平，`TryLock()` 不阻塞 |
| `sync.RWMutex` | `RWMutex rw; co_await rw.RLock(); rw.RUnlock(); co_await rw.Lock(); rw.Unlock();` | 读共享/写独占、FIFO 等待队列、新读者排在等待写者之后防写饥饿；`TryRLock()/TryLock()`，`Lock/RLock` 可传 `CancelToken` 取消出队 |
| `signal.Notify(ch, SIGINT)` / `<-ch` | `auto sig = Signal::Create(loop, SIGINT, {}); Result<int> s = co_await NextSignal(sig.get());` | 投递给最老的等待者；没人等时回落到回调；句柄关闭时等待者拿 `UV_EOF` |
| `errgroup.Group` / `WithContext` / `SetLimit` | `ErrGroup g(loop, {.limit = 8, .aggregate_errors = true}); g.Go([](CancelToken t){...}); co_await g;` | 首个失败即取消兄弟并作为组结果；`limit` 为 FIFO 并发上限（排队被取消不算失败）；`aggregate_errors` 时 `errors()` 记录全部非取消错误；`g.Cancel()` 属于正常退出 |
| `sync/singleflight` | `Singleflight<T> sf; co_await sf.Do("k", []() -> Task<Result<T>> { ... });` | 同 key 并发调用共享一次执行结果；完成后 map 先移除再广播，后续调用重新执行；等待者取消暂不支持（无 token 参数） |
| `io.Copy` / `io.CopyN` | `co_await Copy(src, dst); co_await CopyN(src, dst, n);` | 逐 chunk 搬运并有写侧背压；`CopyResult{bytes}` 统计；`CopyN` 不足 n 返回 `UV_EOF`，超出字节留在源流 `pending_`（`Stream::ReadAtMost`） |
| `sync.WaitGroup` / fan-in·fan-out | `FanIn(loop, inputs, out); FanOut(input, outputs); Pipeline(in, out, fn);` | FanIn 每输入一个转发协程、全部结束后关输出；FanOut 广播并保序；Pipeline 同步映射（返回 `Out` 或 `Result<Out>`）并在输入 EOF/错误时关输出 |
| `time.After` / `AfterFunc` | `auto r = co_await After(50ms); auto t = AfterFunc(loop, 50ms, fn); t.Stop();` | `After` 可取消（返回 `UV_ECANCELED`/token 原因）；`AfterFuncTimer` 句柄析构取消未触发回调，`Stop()/active()/fired()`；定时器操作在 loop 线程调用 |
| `sync.RWMutex` / 跨线程 `go` | `GoOn(loop, [&]{ /* 在目标 loop 线程执行 */ });` | 同步可调用对象投递到目标 loop 并返回 `JoinHandle`（可 `Join`/`Cancel`）；协程工作仍用 `Spawn`/`Go` |
| 调度公平性 / 长任务观测 | `co_await SchedYield();` / `loop->GetMetrics(&m);` | 非抢占协作式：长计算需显式让出或投阻塞池；`long_task_warn_threshold` 告警 + `m.long_task_warnings/m.max_task_duration_ns`；`m.tasks_spawned/parks/cancels/wait_pXX_ns` 观测（等待分为 64 桶 log2 上界） | 协程内 / loop 线程 |
| `TaskGroup` / `WhenAll` / `WhenAny` | — | `~TaskGroup` 取消还没跑完的协程；join 完成后的唤醒走 `Post`，不在成员帧里内联恢复 |
| `context.WithCancel(parent)` | `CancelSource child = CancelSource::Derived(parent.Token());` | 父子单向传播（父取消→子取消），子取消不影响父，可多级 |
| `sync.Once` | `AsyncOnce once; co_await once.Do(init);` | 并发调用者共享一次初始化的结论；真实失败不重试，取消则允许重试 |
| `semaphore.Weighted` | `Semaphore slots(8); co_await slots.Acquire(); slots.Release();` | FIFO；`Release()` 不必由持有者调用 |
| `time.Ticker` | `Ticker t(loop, 1s); co_await t.Tick(); t.Reset(2s);` | 容量 1 的 channel：读得慢就合并 tick，`dropped()` 与 `ticks()` 计数；`Reset` 重启周期，`Stop` 关闭 channel（缓冲 tick 先交付，随后 `Tick()` 得 `UV_EOF`） |
| `_, ok := <-ch` | `Result<T> r = co_await ch.Recv();` | `IsError(r, UV_EOF)` 就是 `!ok` |

**`select`（v4.13 起提供）**：`Select(...)` 把任意数量、不同类型的 case 擦除成同一张等待表，挂起前先按随机顺序尝试；第一个就绪 case 通过原子抢占只执行一次 channel 操作，其余 case 在 `await_resume` 里清理注册/计时器，失败/取消不会消费 channel 数据。命中 case 的回调只执行一次；没有 case 就绪时挂起在 loop 上等待，`SelectDefault` 作为兜底，外层取消走注入的 `CancelToken`，也可显式传 token 界定整次等待：

```cpp
using namespace std::chrono_literals;
auto index = co_await Select(
    SelectRecv<int>(ch1, [&](Result<int> r) { /* 命中接收 */ }),
    SelectSend<int>(ch2, 42, [&](Result<void> r) { /* 命中发送 */ }),
    SelectSleep(100ms, [&]() { /* 超时分支 */ }),
    SelectCancel(deadline.Token(), [&]() { /* 取消分支 */ }),
    SelectHandle(worker, [&](Result<void> r) { /* 等待子协程完成 */ }),
    SelectDefault([&]() { /* 都不就绪时的默认分支 */ }));

// 显式 token 限定整次等待（优先于协程自身 token）：
auto r = co_await Select(ctx.Done(), SelectRecv<int>(ch, on_value));  // 超时 -> UV_ETIMEDOUT
```

`SelectRecv`/`SelectSend`/`SelectSleep`/`SelectCancel`/`SelectHandle`/`SelectDefault` 的完整签名与语义见 `docs/DESIGN.md` §17.85。

### 传输抽象：`Stream` / `Listener`

`Tcp` 和 `Pipe` 对 libuv 都是 `uv_stream_t`，但 C++ 层是两个独立类型、两套读写实现。上层（分帧、HTTP、代理、mock）如果要同时支持两者，就只能写模板或写两遍。`Stream` 就是那个缺失的接缝：

```cpp
Task<Result<void>> ServeLines(std::shared_ptr<uvpp::Stream> stream) {
  UVPP_DEFER(stream->Close());
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");       // 分帧建在 Read() 上
    if (IsError(line, UV_EOF)) co_return Result<void>{};  // 对端关了
    if (!line) co_return Error(line.error());
    UVPP_TRY_VOID(co_await stream->Write(*line));         // 整块写完或报错
  }
}

auto listener = TcpListener::Listen(Endpoint::AnyIpv4(8080));
for (;;) {
  auto accepted = co_await (*listener)->Accept();         // 换 PipeListener 即可换传输
  if (!accepted) break;
  UVPP_GO(Loop::Current(), ServeLines(*accepted));
}
```

语义选择（都是为了不把问题藏起来）：

- `Read()` 返回**一块**，不是"读到 EOF"——否则缓冲区无上界，背压就只能靠运气；`UV_EOF` 是"对端结束"的错误码，等价 Go 的 `io.EOF`。
- `Write()` 吃掉**整个** buffer（内部循环处理部分写），调用方不必再写这个循环。
- `ReadExactly(n)` / `ReadUntil(delim, limit)` 多读的字节留在流里，下次照用，不丢；`limit` 超了返回 `UV_EMSGSIZE` 而不是无限涨；`UV_EOF` 时残留的半条消息作为**成功**返回，最后一次调用才报 EOF。
- `Shutdown()` 是半关闭（对端看到 EOF，自己还能读），`WaitClosed()` 让出 loop 等 `uv_close` 的回调跑完——阻塞式 `CloseAndWait()` 会冻住整条 loop，协程里不能用。

### 写路径：`WriteV`、`WriteShared`、水位与 `Drain`

`Write()` 只解决"这段字节发出去"，不解决"发四段拼起来的一个报文"和"对端读得慢时队列别无限涨"。这三件事由写路径负责：

```cpp
// 1) 多段一次写出：N 段先合并进一个池化 buffer，只发一次 uv_write
auto sent = co_await stream->WriteV({http_header, body_prefix});

// 2) 零拷贝借用：请求持有 buffer 的所有权，字节不进第二个副本
co_await stream->WriteShared(pooled_body, std::string_view(pooled_body->Data() + off, len));

// 3) 背压：队列高于水位时 Write 挂起这个协程（不是冻结 loop），降到 1/4 水位再继续
stream->SetWriteHighWatermark(256 * 1024);

// 4) 队列真的空了（生产者不是协程时的收尾）
UVPP_TRY_VOID(co_await stream->Drain(0));
```

为什么合并而不是把 N 个 `uv_buf_t` 一次丢给 `uv_write`：libuv 的 iovec 写入要求**每个段的内存活到完成回调**，N 段就意味着 N 个所有权要跟着请求走、取消时逐个收回；合并成一块后请求只持有一个 `shared_ptr<const ByteBuffer>`，取消/关停路径只有一个所有权要管，代价是一次 `memcpy`——对 4 KiB~64 KiB 的协议帧，这比管 N 份生命周期便宜。

水位默认 1 MiB，`SetWriteHighWatermark(0)` 关闭。它拦的是**并发写同一个流的多个协程**：单协程顺序 `co_await Write` 时队列本来就是空的（`Write` 返回即已交给内核），水位不会触发。

`Drain(low)` 的语义是"队列降到 `low` 以内"，`Drain(0)` 就是"空了"。写路径被 `uv_close` 丢弃时它返回 `UV_ECANCELED` 而不是成功——队列归零也可能是"字节被扔掉"，两者不能混为一谈。

示例：[`examples/transport/stream_backpressure.cc`](../examples/transport/stream_backpressure.cc)（4 个生产者 × 1 MiB → 一个慢读者，打印观测到的队列峰值）。

> **编译器坑（GCC 11）**：`co_await f(cond ? A() : B())` 里如果 `A()/B()` 产出**类类型临时量**，GCC 11.4 会先无条件求值第一个分支再判断条件（`-O0/-O2` 都复现，20 行可复现，与 uvpp 无关）。写成先落一个具名局部再传进去即可。uvpp 自己的测试就是这样写的。

可用 awaiter：`ConnectTo`、`ConnectPipe`、`Accept`、`WriteTo`、`ReadFrom`、`Lookup`、`ReverseLookup`、`NextSignal`、`SleepFor`、`SchedYield`、`RunBlocking`、`OpenFile`/`ReadSome`/`WriteSome`/`StatPath`/`ListDir`/`Mkdir`/`Unlink`/`Rmdir`/`Rename`/`CopyFile`/`Access`，以及 `ReadFile`/`WriteFile`/`EnsureDir` 三个整文件协程。

### 服务外壳：`Serve` + `GracefulStop`

自己写 accept 循环时，"接连接、记账、关停时通知谁"这三件事会被每个服务抄一遍。`uvpp/service.h` 把它收成一个函数和一个报告：

```cpp
uvpp::SessionSet sessions;

// 接、登记、派发；handler 返回即关连接，登记与释放不用 handler 操心
uvpp::Spawn(loop, uvpp::Serve(listener, sessions,
                              [](std::shared_ptr<uvpp::Stream> conn) {
                                return EchoUntilEof(std::move(conn));
                              }));

// 停：不再 accept → 每条连接 Shutdown（对端看到正常 EOF）→ 等 handler 返回
auto stopped = co_await uvpp::GracefulStop(listener, sessions, std::chrono::seconds(2), token);
if (!stopped) return stopped.error();
if (!stopped->graceful()) {
  // 有 forced 个 handler 没在宽限期内结束：它们的 socket 已被强关，handler 可能还在跑
  log("forced shutdown of %zu sessions", stopped->forced);
}
```

语义要点：

- **先半关闭再等**，所以"让 handler 自然退出"不需要新机制——它本来就在 `Read()` 返回 `UV_EOF` 时收尾；直接 `Close()` 会让对端看到 `ECONNRESET`。
- `SessionSet` 统计的是**还在跑的 handler**，不是打开的 fd。强制阶段关掉 socket 后，一个只睡不读的 handler 仍占着槽位直到它返回——C++ 没法安全杀掉挂起的协程帧（见 [DESIGN §17.8](DESIGN.md)）。
- 宽限期到点后 `GracefulStop` 先 `CloseAll()`、再 `co_await` 这些 fd 真正回收，才返回，避免"函数返回了、端口还没释放"。
- `Serve` 的 accept 循环对任何失败都收摊：`UV_EOF` 是监听器被关（正常关停），其余是错误，重试只会空转。
- 停过之后 `sessions.Add()` 返回 false，新连接直接被关掉，不会被派发。

示例：[`examples/transport/service_shutdown.cc`](../examples/transport/service_shutdown.cc)（3 个只连不走的客户端 → 优雅关停 → 3 个都看到 EOF、报告中 `forced=0`、端口已拒绝新连接）。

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
#   find_package(uvpp 5.0 REQUIRED)
# 方式三：add_subdirectory(third_party/uvpp)
```

libuv 来源由 `UVPP_LIBUV_PROVIDER` 决定：`auto`（默认，有 `third_party/libuv` 就用它，否则 FetchContent）、`fetch`、`vendored`、`system`（`find_package(libuv)`）。源码放进 `third_party/libuv` 即可离线构建。

可选的第三方依赖都是 `third_party/` 下的 git submodule，`git clone --recursive` 后默认在树内构建，并共用 `auto | vendored | system` 的 provider 开关：`auto` 有 submodule 就树内构建、缺失（或宿主机缺少其构建工具）才回退系统库，`vendored` 强制树内，`system` 强制 `find_package`。

| 依赖 | 开关 | 树内构建方式 / 需要 | 强制系统库 |
| --- | --- | --- | --- |
| zlib-ng（`third_party/zlib-ng`） | `UVPP_ZLIB_PROVIDER` | `add_subdirectory` | `system`；另有 `UVPP_ZLIB_PREFIX` 显式前缀 |
| OpenSSL 3.6（`third_party/openssl`） | `UVPP_OPENSSL_PROVIDER` | 上游自带 `Configure` + `make`（经 ExternalProject，需 perl、make；POSIX） | `system`；`UVPP_OPENSSL_JOBS` 控制并行度 |
| ngtcp2（`third_party/{ngtcp2,picotls}`） | `UVPP_NGTCP2` | `add_subdirectory`；缺失时回退 `UVPP_NGTCP2_ROOT` 前缀 | 外部前缀 |
| PostgreSQL 18 libpq（`third_party/postgresql`） | `UVPP_POSTGRES_PROVIDER` | 上游 `configure --disable-shared` + `make -C src/interfaces/libpq submake-libpgport libpq.a`（经 ExternalProject，需 make、flex、bison，POSIX；按同一份 OpenSSL 配置 `--with-ssl=openssl`；只产静态 `libpq.a`） | `system`（`find_package(PostgreSQL 14)`）；`UVPP_POSTGRES_JOBS` 控制并行度；`UVPP_POSTGRES_BISON` / `UVPP_POSTGRES_FLEX` 指向非 PATH 上的 bison/flex |
| Protobuf 21.12（`third_party/protobuf`，`libprotobuf-lite` + `protoc`） | `UVPP_PROTOBUF_PROVIDER` | `add_subdirectory`；树内同时构建 `libprotobuf-lite` 与 `protoc`，交叉编译时需 `UVPP_PROTOC_EXECUTABLE` 指向宿主机 protoc 并只编目标库 | `system`（`find_package(Protobuf)`，`Protobuf_*` 显式前缀仍可用） |
| SQLite / SQLCipher（`third_party/sqlite3`、`third_party/sqlcipher`） | `UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER` | 随仓库 vendored 的官方 amalgamation（普通源文件，不是 submodule），二者互斥 | — |
| KCP（`third_party/kcp`） | `UVPP_KCP` | 随仓库源码 + 文档化补丁（普通源文件，不是 submodule） | — | — |
| simdjson 5.6.0（`third_party/simdjson`） | `UVPP_INTEGRATIONS` | submodule；`singleheader/simdjson.cpp` 直接编入 uvpp，`json_scan` 的 JSON 校验/定位改由 simdjson 驱动（不暴露公共头） | — |

树内 OpenSSL 一律静态构建（`no-shared`）并安装到构建树的 `third_party/openssl-install`；树内 libpq 也只出静态 `libpq.a`（连同 `libpgcommon_shlib.a`、`libpgport.a` 一起链进 `PostgreSQL::PostgreSQL`），产物留在构建树的 `third_party/postgresql-build`。libpq 是对 Git 检出无条件要求 bison/flex 的，因此 `auto` 在找不到这两个工具时会回退系统 libpq，`vendored` 则直接报错提示装工具或改用 `system`。Windows 上 `auto` 跳过树内 OpenSSL/PostgreSQL，直接用系统库。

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

写协程程序时更短的路子是"一个 loop + `Spawn` + `RunUntilIdle`"，不需要自己建线程：

```cpp
#include <uvpp/uvpp.h>

uvpp::Task<uvpp::Result<void>> Fetch() {
  int rc = 0;
  auto tcp = uvpp::Tcp::Create(uvpp::Loop::Current(), &rc);
  if (!tcp) co_return uvpp::Error(rc);
  UVPP_DEFER(tcp->Close());                                  // 帧被丢弃时也会执行

  UVPP_TRY_VOID(co_await uvpp::ConnectTo(tcp.get(), uvpp::Endpoint::FromString("93.184.216.34:80")));
  UVPP_TRY_VOID(co_await uvpp::WriteTo(tcp.get(), "HEAD / HTTP/1.0\r\n\r\n"));

  auto reply = co_await uvpp::ReadFrom(tcp.get());            // Result<std::string>
  if (!reply) co_return uvpp::Error(reply.error());
  std::printf("%.*s", static_cast<int>(reply->size()), reply->data());
  co_return uvpp::Result<void>{};
}

int main() {
  auto loop = uvpp::Loop::Create();
  uvpp::JoinHandle handle = uvpp::Spawn(loop.get(), Fetch());  // 可 join、可 Cancel
  loop->RunUntilIdle();          // 协程全部结束（或 Stop()）后返回
}
```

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

## 拨号：DNS 缓存 + Happy Eyeballs

`Resolver` 解决"怎么异步解析"，`Dialer` 解决"解析完怎么连"——这两件事分开写的时候，每个项目都会写出同一个 bug：按顺序试地址，第一个地址的网络不通就烧掉整个超时。

```cpp
auto cache  = uvpp::DnsCache::Create(uvpp::DnsCacheOptions{});   // 或 DnsCache::Default()
auto dialer = uvpp::Dialer::Create(cache);                       // 同一个 Dialer 可重复用

uvpp::DialOptions options;
options.connect_timeout       = 10s;    // 每个 attempt 自己的预算
options.happy_eyeballs_delay  = 250ms;  // 第 k 个候选延后 k*250ms 出发
dialer->SetOptions(options);

auto conn = co_await dialer->Dial("example.com", 443, token);
if (!conn) std::fprintf(stderr, "%s\n", uvpp::StrError(conn.error()).c_str());
// conn->stream 是普通 TcpStream；conn->remote 是真正连上的那个地址
```

行为要点：

- **数值地址短路**：`Dial("127.0.0.1", 8080)` 不进解析器、不碰缓存（`attempts == 1`），因为对一个字面量做 getaddrinfo 纯粹是浪费一次线程池往返。
- **竞速而不是串行**：候选按 RFC 8305 交错两个地址族（IPv6 优先），第 k 个延后 `k * delay` 出发；任意一个连上就立即取消其余（它们的 socket 在同一轮就关掉），所以"IPv6 有路由黑洞"的机器上 250ms 就能落到 IPv4，而不是等满 10s。
- **每个 attempt 的双重取消**：attempt 的 `Deadline` 挂在竞速的 token 上（`Deadline(loop, connect_timeout, race_token)`），所以"别人赢了"和"自己超时"是同一个信号，不需要第二个定时器，也不需要多一个协程盯着。
- **失败语义**：全部失败时返回最后一个真正完成的 attempt 的错误（`UV_ECONNREFUSED` 等）；`UV_ECANCELED` 不参与聚合——它是"被取消"，不是"连不上"。调用方取消时整体返回 `UV_ECANCELED`。
- **缓存**：`DnsCache` 只存值（地址表），不持有 `Resolver`，所以能跨 loop 共享、也能活得比某个 loop 更久。命中返回 `from_cache=true`。域名不存在的负缓存只有 5s：目的是打断重试风暴，不是把刚创建的名字藏一分钟。瞬时错误（`UV_EAI_AGAIN`）不缓存，否则"网络刚恢复"这件事会被缓存掩盖。
- `bypass_cache = true` 让单次 dial 无视缓存（换网后重连想要新答案）。

示例：[`examples/transport/dialer_happy_eyeballs.cc`](../examples/transport/dialer_happy_eyeballs.cc)（IPv4-only 监听 + `localhost` 双栈解析 → 打印 `attempts=2`、真正胜出的地址、以及第二次 dial 的 `from_cache=yes`）。

## TLS：`TlsStream`

libuv 没有 TLS。一个"网络编程统一基础设施库"没有 TLS 就只是个套接字库，所以第 5 步补上它——但补的方式决定了它能不能和其余部分组合。

**它不是一个新传输，而是 `Stream` 的装饰器**：`TlsStream` 持有内层 `Stream`，对它来说"对端有数据了"就是 `co_await inner->Read()`。因此：

- 不需要 fd，也不需要 `uv_poll`。常见封装走"raw socket + `uv_poll` 等可读"，那是因为它只有 fd；uvpp 的传输层本身就以"可等待的 Read"暴露就绪，装饰器直接继承这件事。
- 能套在任何 `Stream` 上：TCP、命名管道/Unix socket，甚至另一个 `TlsStream`（TLS-in-TLS、端到端加密里嵌一层代理隧道）。
- `ReadExactly` / `ReadUntil` / 分帧 / `Serve` / 写水位全部照旧可用，因为它们在 `Stream` 上，不知道下面是明文还是密文。

```cpp
int rc = 0;
// 服务端：一份 context 给所有连接用（SSL_CTX 每连接新建一次会重解析信任库）
uvpp::TlsOptions server_options;
server_options.role = uvpp::TlsRole::kServer;
server_options.alpn_protocols = {"h2", "http/1.1"};        // 服务端偏好，决定协商结果
auto server_context = uvpp::TlsContext::Create(server_options, &rc);
server_context->UseCertificatePem(cert_pem, key_pem);       // PEM 字符串，不碰磁盘

// 每条连接：装饰 accept 来的 Stream
auto tls = uvpp::TlsStream::Create(std::move(conn), server_context, &rc);
UVPP_TRY_VOID(co_await tls->Handshake());
UVPP_TRY_VOID(co_await tls->Write("HTTP/1.1 200 OK\r\n\r\n"));
// 之后的协议代码只认 Stream：ReadUntil/ReadExactly/WriteV/水位/Serve 的 handler 都不用改

// 客户端：SNI + 主机名校验 + 信任根
uvpp::TlsOptions client_options;
client_options.server_name = "example.com";                 // 同时用于 SNI 和证书校验
auto client_context = uvpp::TlsContext::Create(client_options, &rc);
client_context->AddTrustedCertificatePem(ca_pem);
auto conn = co_await dialer->Dial("example.com", 443, token);
auto tls  = uvpp::TlsStream::Create(conn->stream, client_context, &rc);
UVPP_TRY_VOID(co_await tls->Handshake());
co_await tls->Write("GET / HTTP/1.1\r\n\r\n");
```

行为要点：

- **握手是普通的协程**：`Handshake()` 在等对端握手报文时让出 loop，所以一个 loop 能同时握手上千条连接；`Read/Write` 在握手完成前返回 `UV_EPROTO`，不会悄悄放行明文。
- **校验在握手内完成**：`SSL_set1_host` 让主机名不匹配直接中断握手（而不是握手成功后再"补一句警告"），`verify_peer=true` 且信任库为空时握手必然失败——默认安全，示例里要连自签证书得显式 `verify_peer=false`。
- **没有异常、没有半截错误**：`SSL_ERROR_ZERO_RETURN` → `UV_EOF`（对端正常关闭），`SSL_ERROR_SSL`（证书校验失败、协议错误）→ `UV_EPROTO`，`SSL_ERROR_SYSCALL` → `UV_ECONNRESET`；取消走内层 `Read` 的 token，返回 `UV_ECANCELED`。
- **写路径服从内层水位**：`WriteV` 合并成一块再 `SSL_write`（开 `SSL_MODE_ENABLE_PARTIAL_WRITE`），循环处理部分写与 `WANT_WRITE`；`WriteQueueSize()`/`Drain()` 转发给内层，所以慢对端一样会被 1 MiB 的写水位压住。
- **关停是 best-effort 的 `close_notify`**：发一次 `SSL_shutdown` 并把待发字节冲出去，然后内层 `Shutdown()`；对端已经消失不会让关停变成错误。
- **单线程所有权**：一个 `TlsStream` 与它的 `SSL*` 不跨线程（和 `Tcp`/`Pipe` 一致）；`TlsContext` 是 `shared_ptr`，可跨线程共享，但只能在没有在飞握手时修改（`UseCertificatePem`/`SetAlpnProtocols` 在启动阶段调用）。

边界（有意不做）：不做 0-RTT / early data、不做 `SSL_SESSION` 复用 API（OpenSSL 的 ticket 默认就生效）、不在 `TlsStream` 里承载 QUIC（QUIC 只在 P2P 数据面，见 `p2p::QuicBackend`）、不自己实现 TLS 也不引入第三套 TLS 栈。最低协议版本 TLS 1.2。

构建：`-DUVPP_TLS=ON`（默认 OFF，核心保持无第三方依赖），需要 OpenSSL ≥ 3.0；开启后 `uvpp-config.cmake` 里会带上 `find_dependency(OpenSSL)`，静态库把 `OpenSSL::SSL/Crypto` 以 `$<LINK_ONLY:...>` 传给接入方，接入方不需要自己写链接规则。

## 可选 DTLS 1.2：`DtlsSession`

`UVPP_DTLS=ON`（默认 OFF，且必须 `UVPP_TLS=ON`）在已有 OpenSSL 3 之上提供 socket-free 的 DTLS 1.2 数据报安全会话，用于 P2P 私有 UDP 数据面或 `UdpMainSocket` 的可选加密覆盖；不引入新的第三方依赖，默认构型完全不受影响。

```cpp
uvpp::DtlsOptions server_opts;
server_opts.role = uvpp::DtlsRole::kServer;
server_opts.psk = {.identity = "pcdn", .key = "0123456789abcdef0123456789abcdef"};
auto ctx_r = uvpp::DtlsContext::Create(server_opts);
auto session_r = uvpp::DtlsSession::Create(loop, *ctx_r,
    [udp, peer](std::span<const uint8_t> datagram) { udp->SendTo(datagram, peer); });
auto& session = **session_r;
UVPP_GO(loop, [&]() -> uvpp::Task<void> {
  if (auto h = co_await session.Handshake({}); h) {
    auto in = co_await session.ReadDatagram({});   // Result<std::vector<uint8_t>>
    if (in) co_await session.WriteDatagram(*in, {});
  }
});
// 主 UDP 入口收到该 peer 的包后：session->FeedDatagram(datagram);
```

- **不自带 socket**：`DtlsSession` 只吃 `FeedDatagram` 并回调 `output_fn`，MTU/端口复用/分片策略仍归 UDP 主入口；`handshake_timeout_ms` 控制握手超时，超时重传由 OpenSSL `DTLSv1_handle_timeout` 与 libuv `Timer` 驱动。
- **认证双路径**：PSK（`DtlsPsk`，默认 AES-GCM PSK 套件）或 PEM 证书/私钥/多信任根；客户端 `verify_peer=true` 时必须提供 `server_name`，同时设置 SNI 与 `X509_VERIFY_PARAM_set1_host`；服务端 `require_client_certificate` 强制 mTLS；`alpn_protocols` 按服务端偏好选。
- **边界 fail closed**：握手完成前 `ReadDatagram`/`WriteDatagram` 返回 `UV_EPROTO`；`WriteDatagram` 预留 64B record overhead，超出 `max_datagram_bytes` 直接 `UV_EMSGSIZE`；`FeedDatagram` 拒绝空包、>16384B、入站队列满（`UV_EMSGSIZE`/`UV_ENOBUFS`），关闭后 `UV_EOF`；篡改与重放不会交付给应用。
- **统计与关闭**：`stats()` 提供 datagram/app 收发、重传、解密错误、超长/队列满丢弃、定时器事件、close_notify 等计数；`Close()` 幂等并 best-effort 发送 close_notify。
- **范围**：不做 DTLS 1.3、0-RTT、迁移/NLA 回调；连接迁移仍由 KCP/QUIC 各自路径负责。测试 `tests/unit/transport/test_dtls.cc` 5 项（参数/PSK/证书/篡改重放与边界/超时与握手前 fail closed），仅在 `UVPP_TLS AND UVPP_DTLS` 时注册。

## 消息层：`Codec` 与 `MockStream`

`Stream` 给的是字节流，协议要的是消息。分帧是每次写服务端都要重写一遍、每次都写出不同 bug 的那段代码，所以它进库：

```cpp
// 长度前缀：u32 大端，16 MiB 上限，都是默认值
auto codec = uvpp::LengthPrefixedCodec::Create(stream);
for (;;) {
  auto message = co_await codec->ReadMessage();     // Result<std::string>
  if (uvpp::IsError(message, UV_EOF)) break;        // 对端在消息边界上正常关闭
  if (!message) break;                              // 半截消息/超长/传输错误
  UVPP_TRY_VOID(co_await codec->WriteMessage(Handle(*message)));
}

// 行分隔（Redis inline / SMTP / HTTP 头这类）：
uvpp::LineCodecOptions options;
options.delimiter = "\r\n";
options.max_message = 8 * 1024;
options.keep_delimiter = false;                     // 剥掉分隔符，只给内容
auto lines = uvpp::LineCodec::Create(stream, options);
```

`LengthPrefixedCodec` 支持 u8/u16/u32/varint/无前缀五种前缀，大小端可选；`FramePrefix::kVarint` 用 LEB128，小消息只花 1–2 字节。`kNone` 是"读到对端关闭为止算一条消息"，用于一次性响应体这类天然有边界的场景。

三条不变量，和 `Stream` 的契约严丝合缝：

- **一条消息要么完整、要么是错误**：内部用 `ReadExactly` 循环，不可能把半条消息交出去；超长（超过 `max_message`）在读前缀时就返回 `UV_EMSGSIZE`，不会先分配再截断。
- **写是一条原子消息**：header 与 payload 拼进一个 `WriteV`（写请求合并成一次系统调用），不会出现"两个协程各写半条"的交错——前提自然是"一个 codec 一个写者"，这也是 `Stream` 一直以来的约定。
- **底层是谁都行**：`Create` 收 `std::shared_ptr<Stream>`，所以明文 TCP、命名管道、`TlsStream` 用法完全一样。

### `MockStream`：不碰内核地测协议

协议 bug 大多藏在"分片位置不对"上：一个 4 字节头被拆成 1+3，两个消息粘在一次读里。真 socket 很难稳定复现这些，`MockStream` 让它变成一行：

```cpp
auto wire = uvpp::MockStream::CreatePair(loop);      // 一条双向内存线
wire.client->Feed("GET / HTTP/1.1\r\n");            // 想让它"收到"什么就灌什么
wire.server->SetReadChunk(3);                        // 每次 Read 最多 3 字节：强制部分读
wire.server->FailNextRead(UV_EAGAIN);                // 一次性错误，模拟 EINTR 类抖动
// ... 跑同一份协议代码 ...
CHECK_EQ(wire.client->written(), "HTTP/1.1 200 OK\r\n");
```

`Shutdown()` 一侧、另一侧读到 `UV_EOF`，`Close()` 会让挂起的 `Read` 以 `UV_EOF` 返回——和真 `TcpStream` 的语义一致，所以用例换到真 socket 上不需要改逻辑（`codec_framing` 示例就是把同一份协议在两种传输上各跑一遍）。

边界（有意不做）：不做压缩/加密/序列化（那是 codec 之上的一层，且各自要选型），不做流控（`Stream` 的水位已经压住慢对端），不做多路复用（一个连接上跑多个逻辑流是 HTTP/2/QUIC 的语义，`Stream` 表达不了）。

## 字段编解码：`uvpp/tlv.h`

一条消息的 body 全是"编号字段"时用它：`tag(varint) len(varint) value`。它是 `signaling::`（`docs/PLAN-SIGNALING.md` §3）的 body 格式，与传输无关，任何二进制协议都能直接用。

```cpp
std::string body;
uvpp::tlv::Writer writer(&body);
writer.WriteUint(0x01, 42);                  // 小整数 3 字节
writer.WriteString(0x02, "peer-7");          // 字符串就是字节字段
writer.WriteBytes(0x03, session_id_bytes);   // 16 字节 raw

auto map = uvpp::tlv::Map::Parse(body);
if (!map) return Handle(map.error());        // UV_EPROTO / UV_EMSGSIZE / UV_E2BIG

auto seq   = (*map).GetUint(0x01);           // Result<uint64_t>，缺字段是 UV_ENOENT
auto name  = (*map).GetBytes(0x02);          // Result<string_view>，指向 body 内部
auto retry = (*map).GetUint(0x09, 3);        // 缺省值重载
```

- **未知字段要能活着穿过去**。老版本收到新版本发来的消息，把自己不认识的 tag 用 `Field::raw`（含 tag+len 的原始字节）经 `Writer::WriteRaw` 或 `CopyUnknown(map, {懂的 tag}, &writer)` 原样写回，转发、审计、缓存都不会丢字段。白名单解码器（固定结构体）做不到这件事——它要么拒绝，要么静默丢。
- **varint 必须是规范形式**。`0x80 0x00` 和 `0x00` 都是 0，两种编码同时接受就等于"同一个 tag 有两种写法"：重复 tag 检测会被绕过，"再编码逐字节相同"也不再可测。所以非规范 varint 一律 `UV_EPROTO`。
- **tag 0 是非法的**。这样一块没写完（或清零）的缓冲会解成错误，而不是"字段 0、值为空"。
- **三个上限各管一件事**：`max_field_bytes`（单字段值，默认 1 MiB）、`max_fields`（默认 1024，同时界定重复检测的代价）、`max_bytes`（`Writer` 总额，默认 4 MiB）。超限分别是 `UV_EMSGSIZE` / `UV_E2BIG` / `UV_EMSGSIZE`。
- **写端失败粘滞、单次失败不留残片**：需要多少字节先算清楚再 `append`，所以输出串永远停在字段边界上；一旦失败，后续写入全是 no-op。
- **没有 schema、没有"必填"标记**。「哪些 tag 必填」只对某个消息类型成立，那是 `signaling::Message` 的活；在这里加一个没人能正确执行的 `required` 只是装饰。也**不做**压缩/加密/校验——那些是 `filter::` 的环节。

为什么是 TLV 而不是 protobuf、以及它与 §17.32 的 STUN 属性透传是同一个契约，见 `docs/DESIGN.md` §17.34。

## 过滤器：可插拔的变换链

分帧解决"消息边界"，过滤器解决"消息内容怎么变形"。两者是**两层**，不是一层：

- `filter::StreamFilter` 变换**字节**，不知道消息边界——记录分帧、混淆、字节计数、流密码这类。
- `filter::MessageFilter` 变换**整条消息**——压缩、AEAD、MAC、base64、序列化适配这类。

分开的理由是硬性的：AEAD 的 nonce 必须绑定一个"双方都能计数"的单元，只有消息级能保证；字节级流密码看着像、其实弱得多（一次失步就全乱，且没有完整性）。

```cpp
// 一条链 = 一个配置结构 + 一次 Build；上面的 handler 一行都不用改
uvpp::filter::Stack stack;
stack.compressor = uvpp::filter::Compressor::kDeflate;   // 或 kGzip / kZlib / kNone
stack.cipher = uvpp::filter::Cipher::kChaCha20Poly1305;  // 或 kAes256Gcm / kNone
stack.max_expansion = 1 << 20;                            // 解压上限，默认 64 MiB

int error = 0;
auto codec = uvpp::filter::Build(uvpp::LengthPrefixedCodec::Create(stream, frames), stack, &error);
if (!codec) { /* error == UV_ENOTSUP：对应模块没编译进来 */ }
// 之后照旧 ReadMessage() / WriteMessage()，压缩与加密对上层不可见
```

**顺序不是旋钮**。`MessageFilter` 在"出"的方向先编码再交给内层，所以最贴近分帧的装饰器最后编码：`Build` 得到的是 `Compressor(Cipher(frame))`——先压缩、再加密。反过来压缩密文毫无收益（示例把这条量化了：2018 字节明文压完反而 2080），而"加密压缩流"正是 CRIME/BREACH 的攻击面。

可插拔的落点是工厂函数，每个都带 `int* error`：

| 工厂 | 具体实现 | 备注 |
| --- | --- | --- |
| `MakeCompressor(codec, Compressor, level, max_expansion, &error)` | raw DEFLATE / zlib / gzip（zlib 模块） | 逐消息压缩：`Z_FINISH` 一次收尾，没有 flush 策略要调、没有队头延迟，`max_expansion` 是能真正执行的上限（压缩炸弹不会变成一次巨型分配） |
| `MakeCipher(codec, Cipher, AeadOptions, &error)` | AES-256-GCM / ChaCha20-Poly1305（OpenSSL Crypto） | 线格式 `ciphertext \|\| tag(16)`；nonce 不上线路，由 `nonce_prefix(4) \|\| 序号(8)` 双方各自计数；解封失败即中毒，之后每次调用直接 `UV_EPROTO` |
| `MakeBase64(codec, &error)` | 自带 | 配置项里**故意没有** base64 字段：它编码的是载荷，帧头仍是二进制；要端到端纯文本必须配文本分帧（`MakeBase64(LineCodec::Create(stream))`） |
| `MakeEncodeFilter(codec, EncodeFilterFns{encode, decode}, &error)` | 你自己 | 序列化的挂载点：protobuf / JSON / TLV 都以一对 `std::function<Result<std::string>(std::string_view)>` 接进来，库不背任何依赖 |
| `MakeByteCounter(stream, counts, &error)` | 自带 | 字节级：`Counts{bytes_in, bytes_out, reads, writes}` 直方图，排查"线上到底多少字节" |
| `Build(codec, Stack, &error)` | 自带 | 把上面的选择器拼成一条链 |

模块化：`-DUVPP_FILTER_ZLIB=ON`（zlib）、`-DUVPP_FILTER_CRYPTO=ON`（OpenSSL Crypto），都默认 OFF，宏 `UVPP_HAS_FILTER_ZLIB` / `UVPP_HAS_FILTER_CRYPTO` 为 `PUBLIC` 定义，所以业务代码可以用 `#if` 决定配置。没编译进来的工厂返回 `UV_ENOTSUP`，不会是链接错误——`filter_pipeline` 示例就是这么写的：同一份 `Pipeline()`，模块全关时自动退化成空栈。

边界（有意不做）：应用层加密**不做成流式装饰器**（AEAD 必须与消息边界对齐）；内建 protobuf/JSON **不做**（挂载点是 `MakeEncodeFilter`，见上）；不做 FEC 与重传（FEC 的作用单位是数据报与块，不是消息，见 `docs/DESIGN.md` §17.12.8）。

## 前向纠错：`uvpp/fec.h`

FEC 是"丢包换冗余"，用在**会丢的传输**上（UDP/RTC/卫星/组播）。跑在 TCP 或管道上时下面的重传已经保证不丢，FEC 只是纯开销——所以它不是默认打开的。

```cpp
uvpp::fec::Options config;                   // k=10, r=3, 1200 字节符号
config.symbol_size = 1200;                  // 留在路径 MTU 之下
auto sender = uvpp::fec::Sender::Create(config, &error);
auto receiver = uvpp::fec::Receiver::Create(config, &error);

// 发送侧：字节流进，数据报出
for (auto& symbol : *sender->Add(payload)) co_await udp->SendTo(symbol, peer, token);
for (auto& symbol : *sender->Flush())      co_await udp->SendTo(symbol, peer, token);  // 收尾半块

// 接收侧：数据报进，连续字节出
receiver->Expect(1);                        // 数据报会乱序，起点得说出来
auto out = receiver->Put(datagram);
if (!out) break;                            // 不是我们的符号（UV_EPROTO/UV_EINVAL/UV_EMSGSIZE）
if (out->lost_blocks) { /* 这里有洞：重新对齐你的上层分帧 */ }
Consume(out->bytes);
```

四条设计要点：

- **不是 `filter`**。FEC 的作用单位是"块与数据报"，不是消息：编码器吃 `k` 个符号吐 `k+r` 个（进/出不等），解码器可能吃一个什么都不吐、也可能一吐一整块。`MessageFilter` 是"一条进、至多一条出"的契约，表达不了。而且恢复需要"块号 + 块内下标 + 本块 k/r"，那是数据报头，不是流头。
- **擦除解码，不做纠错**。每个符号都带着块号和下标，所以接收端永远知道**缺的是哪个**，Reed-Solomon 于是退化成"把手里这 `k` 行矩阵求逆"，不需要 Berlekamp-Massey、不需要 Forney、也不需要对"坏在哪"做任何假设。码字是系统 Cauchy 构造（`C[i][j] = 1/(x_i ^ y_j)`，任意 `k` 行线性无关），`kXor` 是它的退化特例（`r = 1`，一个 XOR，几乎零成本）。
- **参数可中途改**。`k/r/scheme/symbol_size` 全在每个符号的头里，`Sender::SetConfig` 从下一块生效，接收端不需要带外通知。这也是自适应能成立的前提。
- **洞由应用决定放弃**。`Receiver` 只在"洞填上"时交付连续字节；一条永远填不上的洞不会自己消失，所以要么内存上限（`max_buffered_blocks`）把它挤掉并报告，要么应用按自己的抖动预算调 `SkipTo(block)`。库不发明超时。

自适应是一条**应用闭环**，库只提供纯函数：

```cpp
uvpp::fec::LossEstimator estimator(0.25);          // EWMA
uvpp::fec::Policy policy;                           // 目标残损率、迟滞、预算
// 接收端每块报一次："发了 15 个，丢了 1 个"
estimator.OnBlock(15, 1);
auto config = uvpp::fec::RecommendedConfig(policy, sender->config(),
                                           uvpp::fec::Feedback{estimator.rate()});
sender->SetConfig(config);                          // 从下一块生效
```

`Recommend` 是对 `(k, r)` 的穷举 + 二项尾概率：对每个 `k` 求出满足 `P(X > r) ≤ target_residual` 的最小 `r`，取 `(k+r)/k` 最小的那一对；当前参数带一个迟滞折扣参与竞争，所以丢包率小幅抖动不会让参数来回跳。库不自己驱动这个循环，因为**它看不见网络**：发送端看不到丢包，接收端看不到对方发了什么。

边界（有意不做）：不在 TCP/管道上用（无意义）；不做 Fountain/RaptorQ（无码率码字要几千行加专利史，`k+r` 块码已覆盖绝大多数场景）；不做交织（interleaving，那是应用层的抖动预算问题）；不做重传（那是 ARQ，`Stream`/`Codec` 已经覆盖可靠路径）。

## HTTP/1.1 与 WebSocket：`uvpp/http.h`、`uvpp/websocket.h`、`uvpp/http_client.h`、`uvpp/http_server.h`、`uvpp/url.h`、`uvpp/ws_client.h`

这是"统一基础设施"里最后一层人人都要重写的东西。它不是 web 框架：没有路由、没有 cookie、没有中间件，只有**报文边界**和**连接复用**这两件最容易写错的事。

```cpp
// 服务端：一个 keep-alive 循环就是全部
auto connection = uvpp::http::Connection::Create(stream);
for (;;) {
  auto request = co_await connection->ReadRequest();
  if (!request) break;                                  // UV_EOF 就是"对端正常关了"，不是错误
  auto body = co_await connection->ReadBody();           // Content-Length / chunked 都一样
  uvpp::http::Response response;
  response.status = 200;
  response.headers.Set("Content-Type", "text/plain");
  if (auto wrote = co_await connection->WriteResponse(response, *body); !wrote) break;
  if (!connection->keep_alive()) break;                  // 头部说了 close 就不再读下一个
}
```

流式响应不用自己算长度：**头里没有 `Content-Length` 时层会自动加 `Transfer-Encoding: chunked`**（HTTP/1.0 上退化成 close-delimited 并加 `Connection: close`），于是 `WriteBody` 可以边算边发，连接依然可复用。

```cpp
uvpp::http::Response response;          // 200，无 Content-Length
if (auto head = co_await connection->WriteResponseHead(response); !head) co_return;
for (auto& piece : pieces) if (auto w = co_await connection->WriteBody(piece); !w) co_return;
co_await connection->EndBody();         // 写 "0\r\n\r\n"
```

WebSocket 的两端：

```cpp
// 服务端：升级请求本来就是 HTTP，先按 HTTP 读，再交棒
auto request = co_await http->ReadRequest();
auto session = co_await uvpp::ws::Accept(*http, *request, {});   // 已在 101 里写好 Accept 键
for (;;) {
  auto message = co_await (*session)->ReadMessage();             // ping/pong/分片都在层内
  if (!message || message->opcode == uvpp::ws::Opcode::kClose) break;
  co_await (*session)->WriteMessage(message->opcode, message->payload);
}

// 客户端：一次调用完成握手（随机 key、校验 Accept、复用已读字节）
uvpp::ws::HandshakeOptions handshake;
handshake.host = "example.com";
handshake.target = "/echo";
auto session = co_await uvpp::ws::Dial(stream, handshake, {});
```

四条设计要点：

- **报文头先验证再落地**。字段名必须是 RFC 7230 的 token，字段值不允许 CR/LF/控制字符（写出时同样拒绝），obs-fold 直接 `UV_EPROTO`：与其"清洗"一个可疑的头，不如让对端重说一遍。预算（`Limits`）管住三件事：头字节、字段数、单块大小。
- **报文体分帧是唯一真相**。`Transfer-Encoding: chunked` 优先于 `Content-Length`（RFC 9112 §6.3：同时出现时忽略后者，这正是请求走私的经典入口）；请求没有分帧头就是没有体积，响应没有分帧头就是读到 EOF 为止——后者必然让连接不可复用，`keep_alive()` 会如实返回 false。
- **未读的报文体会被排空**。应用只读头不读体（比如直接 413），下一次 `ReadRequest` 会先把残留体丢掉再读头，并且**标记连接不可复用**：能救一次误用，但不能假装分帧还可信。
- **WebSocket 只碰一个扩展，而且只在被要求时**。`permessage-deflate`（RFC 7692）在 `Options::deflate.enabled` 时参与握手：客户端在请求里 offer，服务端在 101 里按 `Accept-Encoding` 式的参数接受（默认双方都 `no_context_takeover`，与浏览器一致）。RSV1 只在"已协商 + 数据消息首帧"时合法，其余一律 1002；解压后仍然受 `max_message_bytes` 约束，压缩炸弹在解压那一侧被拦。没有协商时 RSV 位就是协议错误，不会静默误解析。

边界（有意不做）：不做 HTTP/2、HTTP/3（一个连接多路复用要另一套流控，`QUIC` 更是独立栈）；不做路由/中间件/cookie（应用策略，不是传输设施）；不做 `Expect: 100-continue` 的自动应答（`WriteContinue()` 交给应用决定要不要收这个体）；不做 subprotocol 的挑选（`HandshakeOptions::subprotocol` 只负责在请求里声明，选哪个是应用的路由决策）。

### 高层：`http::Server` / `http::Client` / `ws::DialUrl`

报文层之上的两块脚手架，一行路由、一行请求：

```cpp
uvpp::http::ServerOptions options;
options.tls = server_tls_context;                       // 有它这个监听就是 HTTPS/WSS
auto server = uvpp::http::Server::Listen(loop, uvpp::Endpoint::AnyIpv4(8080), options);

server->OnGet("/", [](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
  co_await ctx.Respond(200, "index");
});
server->OnPost("/echo", [](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
  co_await ctx.Respond(200, ctx.body());                // 体已经按 Limits 缓冲好了
});
server->OnGet("/api/*", [](uvpp::http::RequestContext& ctx) -> uvpp::Task<void> {
  co_await ctx.RespondJson(200, R"({"ok":true})");      // 前缀路由：先注册先命中
});
server->OnWebSocket("/ws", [](uvpp::http::RequestContext&,
                              std::shared_ptr<uvpp::ws::Connection> socket) -> uvpp::Task<void> {
  for (;;) {                                            // 101 已经写好了
    auto message = co_await socket->ReadMessage();
    if (!message) co_return;                            // 或 kClose
    co_await socket->WriteMessage(message->opcode, message->payload);
  }
});

UVPP_GO(loop, serve(server));                           // 接受循环
co_await server->Shutdown(5s);                          // 优雅停：不再 accept、半关、等 handler
```

```cpp
auto created = uvpp::http::Client::Create(loop);        // Result：池 + 重定向 + 截止时间
if (!created) co_return;                                 // created.error() 是错误码
std::shared_ptr<uvpp::http::Client> client = std::move(*created);
auto index  = co_await client->Get("https://example.com/");       // https 自动 TLS
auto echoed = co_await client->Post("https://example.com/echo", "body", "text/plain");
// 第二次请求在同一个 socket 上：echoed->reused == true
auto socket = co_await uvpp::ws::DialUrl(loop, "wss://example.com/ws");
```

`uvpp::Url`（`uvpp/url.h`）是这两者的共同地基，也是被单独导出的：`Parse()` 严格按 RFC 3986 拆五段（scheme/userinfo/host/port/path+query），`Resolve()` 处理 `Location:` 的所有形状（绝对、`//host`、`/abs`、`rel`、`../`、`?q`），`Origin()` 是池的键，`Target()` 是请求行上的 origin-form。它不做 percent 解码（解码是应用决定，且会让 `Target()` 不再逐字节等于对端发的），也不做 IDNA（非 ASCII 主机名直接拒绝，而不是偷偷改写成别的 host）。

高层实现上的四条取舍：

- **身体先缓冲再交给 handler**，上限是 `Limits::max_body_bytes`。要流式收一个 10 GB 上传说到底还是拿 `connection()` 自己读块；默认路径选的是"不可能被用来打爆内存"的那条。
- **handler 不响应就是 500**，不是"没有内容"。在 keep-alive 连接上沉默和挂死对客户端无法区分，把它变成一个响应既让连接可复用，也让这个 bug 立刻可见。
- **`HEAD` 落到 `GET` 路由**并抑制报文体的写出，但 `Content-Length` 保留 GET 会产生的那一个（RFC 9110 §9.3.2）。
- **池里的连接可能已经死了**（对端在空闲时关掉了它）。这不是调用方的错误：只要一个字节都还没发出去（或方法是幂等的），请求就在新连接上重放一次——这也是"池永远不做正确性假设"的原因。

`http::Server` 的 405 带 `Allow`、413/431 来自 `Limits`、`Expect: 100-continue` 在服务端自动应答（客户端在等服务端点头，先读体会双向死锁）。

### 内容编码：`Content-Encoding` 与 `permessage-deflate`

压缩在 uvpp 里是**两层，不混在一起**：传输过滤器链（`filter.h`，framer / tlv / compress / AEAD / FEC）是两端私有约定，应用层内容编码（HTTP `Content-Encoding`、WS `permessage-deflate`）是每对 peer 协商出来的。`uvpp/compress.h` 是后者的底座：

```cpp
uvpp::CompressionOptions compression;   // enabled / min_bytes / level / max_decoded_bytes
compression.enabled = true;

uvpp::http::ClientOptions client_options;
client_options.compression = compression;    // 自动 Accept-Encoding，响应体透明解码
uvpp::http::ServerOptions server_options;
server_options.compression = compression;    // 按 Accept-Encoding 协商 + 编码
```

- **客户端**发 `Accept-Encoding: gzip, deflate`，收到 `Content-Encoding` 后在 `Attempt` 里解码：`ClientResponse::decoded` 说明"体已经是我解开的"，`content_encoding` 保留线上原值。解不开就失败（`UV_EIO`），不会把压缩字节当成明文交上去。
- **服务端**只在 `min_bytes` 以上、`Content-Type` 不是已压缩类型（`image/*`、`video/*`、`zip`、`woff2`…）、handler 没自己设 `Content-Encoding`、状态不是 204/304 时才压，并且一定补 `Vary: Accept-Encoding`、把 `Content-Length` 改成压缩后的长度（`HEAD` 只改头不写体，长度与 GET 一致）。
- **解码侧上限** `max_decoded_bytes`（默认 16 MiB）是解压炸弹的唯一防线：线上 1 KB 可以膨胀成 4 GB，长度头管不了这件事。
- **`deflate` 宽容解码**：RFC 9110 说 zlib 包装（RFC 1950），实际上很多服务器发裸 deflate（RFC 1951）；`DecompressDeflateLenient` 两种都收，编码侧只发包装形式。
- **`permessage-deflate`** 在 WebSocket 层协商（见上一节），`Options::deflate` 控制 `enabled / level / min_bytes / no_context_takeover`；不可压缩的消息自动退回不压缩帧（不带 RSV1），不会为了"用上扩展"而让报文变大。

**安全边界要自己判断**：压缩 + 攻击者可控输入 + 机密内容 = BREACH/CRIME。所以默认 `enabled = false`，由应用决定对哪些路由开门。

zlib 是可选依赖：`-DUVPP_FILTER_ZLIB=ON` 时 `UVPP_HAS_FILTER_ZLIB` 为 1，`ContentCodecAvailable()`/`DeflateAvailable()` 返回真；没有 zlib 时这些 API 全部返回 `UV_ENOTSUP`，HTTP/WS 其余部分照常工作（不压缩、不解码）。

## KCP 传输：`uvpp/kcp.h`、`uvpp/kcp_stream.h`

KCP 是"用带宽换延迟"的可靠 ARQ：不做慢启动、不等 RTO 退避、不合并小包，因此在不丢包的长肥管道上不如 TCP，但在有丢包、有抖动、包又小的链路上（节点控制、信令、心跳）明显更快。uvpp 直接 vendor 了 `skywind3000/kcp`（MIT，出处与补丁见 `third_party/kcp/README.md`），在它上面做两层：

```cpp
// 一层：socket-free 的 ARQ，自己不碰任何 fd
auto conn = uvpp::KcpConn::Create(uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast2),
                                  [](std::span<const std::uint8_t> datagram) {
                                    socket->Send(datagram);   // 唯一出口
                                  },
                                  &error);
conn->Send(payload);        // 入 ARQ 队列，返回真正被接受的字节数（背压）
conn->Input(received);      // 收到的数据报
conn->Update(now_ms);       // 驱动重传与 ACK

// 二层：KCP 当传输用，形状和 Tcp/Pipe 一样
auto listener = uvpp::KcpListener::Listen(loop, uvpp::Endpoint::AnyIpv4(9000),
                                          uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast2));
for (;;) {
  auto session = co_await listener->Accept();          // std::shared_ptr<Stream>
  UVPP_GO(loop, Echo(std::move(*session)));            // Echo 里 ReadFrom/WriteTo 照旧
}
```

### 档位：kcptun 的四个名字，一套参数

| mode | nodelay | interval | fast_resend | no_congestion_control | 适用 |
| --- | --- | --- | --- | --- | --- |
| `kNormal` | 0 | 40 ms | 2 | 是 | 大流量、愿意用带宽换稳定 |
| `kFast` | 0 | 30 ms | 2 | 是 | 默认值 |
| `kFast2` | 1 | 20 ms | 2 | 是 | 信令、控制面：延迟优先 |
| `kFast3` | 1 | 10 ms | 2 | 是 | 内网 / 短 RTT，10ms 的 tick 才有意义 |
| `kManual` | 自定义 | 自定义 | 自定义 | 自定义 | 自己算过链路再填 |

名字和 kcptun 的 `-mode` 一一对应，因为运维说的是"我们跑 fast2"，不是"我们跑 nodelay=1,interval=20"。`nodelay=1` 的含义是：ACK 不延迟、RTO 不退避、最小 RTO 降到 30ms；`fast_resend=2` 的含义是：后面有两个段被 ACK 了就立刻重传，不等超时。这两条合起来就是"激进重传"——它让 KCP 在丢包链路上很快，也让它在共享链路上很没礼貌。

### 六个决定

- **ARQ 不持有 socket**。`KcpConn` 只有一个 `OutputFn`。这样它能在用例里跑"虚拟时钟 + 丢包 + 重排"的链路模型（`test_kcp.cc` 的 `SimulatedLink`，6 秒虚拟时间验 `dead_link`），也能接在 TCP、WebRTC DataChannel、共享内存队列上，而不只是 UDP。
- **一个 socket 分用所有会话**。`KcpListener` 只 bind 一个 `Udp`，用数据报头里的 conv 找会话。这既是服务端该有的样子（端口只占一个），也顺手解决 NAT：客户端换端口后，只要 conv 不变，会话继续。
- **conv 由 dialer 随机生成**。`KcpOptions::conv` 是服务端的分用键，且唯一为 64 位（无 32 位回退）；客户端照抄配置会撞 conv，所以 `KcpStream::Dial` 每次用 `RandomUInt64`（CSPRNG，失败 fail closed）取非零随机 conv64；只有 `Adopt`/`Listen` 使用配置里的 conv。
- **FIN 是 12 字节的独立数据报**，不是"KCP 里的一个特殊段"。v2 最小合法 KCP 帧是 29 字节（29B 统一头且可零载荷），12 字节（conv64 + `"uvpp"`）永不与合法帧混淆；UDP 会丢包，所以它每 200ms 重发一次，最多 20 次，收到对端 FIN 也照发不误——两个方向是独立的。
- **`retransmits` 是累计计数**。ikcp 只暴露"当前 snd_buf 里每段重传了几次"，段被 ACK 后就从 snd_buf 消失、数字归零。uvpp 在每次 `Update()` 前后各采一次样，只累加正增量，于是 `Stats().retransmits` 是"这个会话一共重传了多少次"——指标该有的语义。
- **`Send` 一次最多 127 个段**。`ikcp_send()` 有 `count >= IKCP_WND_RCV(128)` 就返回 -2 的硬上限，200KB 一次写进去直接被拒。`KcpConn::Send` 把单次入队量夹到 127 段，超出的部分靠背压（返回值 = 实际接收字节数）交给调用方重试。

### 线格式：唯一 64 位 conv（v4.17）

从 v4.17 起 KCP **只保留 64 位 conv 实现和接口**，不提供 32 位 conv / v1 24B 头兼容模式。vendored `third_party/kcp/ikcp.c` 直接实现 29 字节小端头（`conv64|ctrl|cmd|frg|wnd|ts|sn|una|len`，ctrl bit5..4 keyphase，保留位必须为 0）与 `IUINT64 conv`，编解码全部经 `uvpp/detail/endian.h` 的 `memcpy`/显式小端辅助函数，无未对齐访问；`KcpConn` 把内核每次 flush 的多段批拆成"一个数据报一帧"输出给 `KcpV2Frame`/上层 AEAD。

**协议核心**（`uvpp/kcp_session.h`）：29B 统一头与明文/密文帧（AAD=`29B 头||src||dst`，16B tag 不计入 len，无 4 字节 session tag）、CSPRNG seed 自增 + 全局活跃集合查重 + reseed fail closed 的 high/low 半位分配器、`UVK2` 控制帧（PING/PONG/CONFIRM/PATH_CHALLENGE/PATH_RESPONSE）、10s 幂等 `(conv_hi,nonce)` 缓存/单源 5s 限速/4096 队列/10s 半开超时、每会话路径验证（≤4 候选、5s 间隔、1s 超时/3 次重试、30s 老化、3×防放大）及认证先于状态的 demux。协议图/时序/计数器见 `docs/DESIGN_KCP_PROTOCOL.md`。

**全链路 64 位化**：`KcpOptions::conv` / `KcpConn::conv()` / `KcpStream::conv()` / `p2p::Socket` 与会话表 / `KcpHub` / `Commit::conv` / `TransportRouterOptions::kcp_conv` 全部为 `uint64_t`；P2P `UFEC` 分片头升级为 28B（conv64 + `"UFEC"` + 字段），FEC AAD 绑定 8 字节 conv；旧的 32 位 UVKC Ping/Pong 协商（`KcpConvNegotiator`/`KcpSessionRegistry`/`DialNegotiated`/`AttachConvNegotiator`）已删除，协商统一走 `KcpNegotiator`/`KcpConvSpace`。

### 单 UDP 主套接字与统一报文（v4.07）

v4.07 在 v4.06 的 UVNP 协商层之上落地 PCDN-P2P 数据面基础，三个头文件默认开启且可独立裁剪：

- **统一公共头与 v2 线格式**（`uvpp/p2p_wire.h`，`UVPP_P2P_PROTOBUF_WIRE`）：20B `"UVNP"`
  头（version/type/flags/session_id/body_len）按 `version` 分派 v1 TLV 与 v2；v2 的
  Binder 固定 24..64B、Probe 固定 40B body + 可选 payload + 16B MAC（整包 ≤1200B，Pong 回显
  payload 防放大）、`TYPE_P2P_NEGOTIATE` 为内置最小 proto3 wire 编码的 `NegotiateEnvelope`
  （整包 ≤1200B，无 libprotobuf 依赖），信令预留 `0x20..0x3F`（body ≤4KB）。冻结契约见
  [`docs/PROTOBUF.md`](PROTOBUF.md) 与 [`docs/uvnp_v2.proto`](uvnp_v2.proto)。
- **单 UDP 主套接字**（`uvpp/p2p_udp.h`，`UVPP_P2P_UDP`）：`UdpMainSocket::Create` 绑定固定本地
  端口（`0.0.0.0`/`::` 可配、不 `connect`），首选端口冲突按 `fallback_port_count` 自动轮换并回调
  `on_port_selected(final_port)`；发送侧 STUN/TURN 原生报文不加私有头、P2P 私有报文统一加头；
  收包严格按「长度 → STUN magic `0x2112A442` 透传 → UVNP magic → version/flags/type 分派」
  处理，入口前置全局 + 每源令牌桶限流，畸形/未知/无 sink 都计入 `UdpMainSocketStats`；
  Binder、Probe、Negotiate、KCP、QUIC、信令分别通过 sink 回调分发，所有 P2P 流量复用同一 NAT 映射。
- **打洞、路径探测与排名**（`uvpp/p2p_path.h`）：`PathProbe` 通过 `UdpMainSocket` 收发 Binder/
  Probe，候选 pair 并发探测（每 pair 200ms × 3、整体 3s 预算、最大 64 pair），Pong 按 txid 匹配
  并保留 `k_path` MAC 校验（`PathProbeAuth` 未注入时 fail closed `UV_EINVAL`）；`ProbePmtu`
  按 `{1200,1024,512}` 阶梯探测并在丢包时回落，不依赖 IP 分片；`PathSet` 按「非中继 → 直连公网
  → RTT 低 → 丢包低 → priority 高 → path_id 小」排名，失败 pair 进入冷却期并保留候选元数据。

```cpp
#include <uvpp/uvpp.h>

uvpp::p2p::UdpMainSocketOptions opts;
opts.bind_address = "0.0.0.0";
opts.port = 0;  // 0 由系统分配；非 0 冲突时自动轮换
auto sock = uvpp::p2p::UdpMainSocket::Create(&loop, opts);
if (sock) {
  auto probe = uvpp::p2p::PathProbe::Create(&loop, *sock, probe_opts);
  if (probe) {
    (*sock)->SetSink(uvpp::UvnpMsgType::kBinder,
                     [p = *probe](const uvpp::Endpoint& from, std::span<const std::uint8_t> d) {
                       p->OnBinder(from, d);
                     });
    (*sock)->SetSink(uvpp::UvnpMsgType::kProbePing,
                     [p = *probe](const uvpp::Endpoint& from, std::span<const std::uint8_t> d) {
                       p->OnProbe(from, d);
                     });
    auto paths = co_await (*probe)->Probe(candidates, cancel_token);
  }
}
```

测试：`test_p2p_wire` 5 项（proto 原语、公共头/STUN/Binder/Probe 逐字节、v2 六类消息往返、
v1/v2 互通与 critical fail closed、尺寸上限与非法字段）、`test_p2p_udp` 3 项（严格分派顺序与
STUN 透传、全局限流 + 每源限流、端口冲突轮换）、`test_p2p_path` 4 项（PathSet 排名与冷却、
Binder + Ping/Pong 探测、错误 MAC 丢弃与不可达 pair 冷却、并发上限与 PMTU 回落）。

### 密钥调度、信令分片与 KCP 数据面统一接入（v4.08）

v4.08 把 UVNP 协商闭环接到真实数据面：控制面拥有可验证的密钥材料与 Protobuf 信令通道，
KCP 成为第一个通过主 UDP socket 回调接入的数据传输。

- **密钥调度与 KCP 密码适配器**（`uvpp/p2p_crypto.h`，`UVPP_P2P_CRYPTO` 默认 ON，需要
  OpenSSL Crypto）：`GenerateP2pX25519KeyPair` + `DeriveP2pX25519SharedSecret`（拒绝非法长度与
  全零低阶点）→ `EncodeUvnpTranscriptV2` 生成规范 transcript → `DeriveP2pKeySchedule`（可选
  PSK 与 `session_id` 绑定）派生 `transcript_hash/confirm_key/confirm_tag/path_key/cookie_key/
  migrate_key` 以及 `initiator_to_responder`/`responder_to_initiator` 双向密钥；
  `VerifyP2pConfirmTag` 常量时间校验；`MakeP2pPathProbeAuth` 直接生成 Probe `k_path` MAC 适配器；
  `AeadAuthProvider` 把 `k_migrate` 作为基密钥，用 `session_token` 经 HKDF 派生会话密钥，
  `Seal` 输出 `nonce(12)||ciphertext||tag(16)`，`Open` 对 AAD/tag 篡改返回 `UV_EACCES`。
- **Protobuf 信令消息与分片**（`uvpp/p2p_signaling_wire.h`）：七类 `SignalingKind`
  （identity/token/candidate/schedule/resource_index/error/keepalive）走 `SignalingMessage`；
  单条超 4096B 时用 `SignalingEnvelope` 分片（默认 3500B chunk，单消息硬上限 1MiB、最多 256 片），
  `SignalingReassembler` 按 `(session_id,message_id)` 做 64 pending 的有界重组，支持乱序、
  拒绝重复片、未知 critical 字段 fail closed。冻结字段见 `docs/PROTOBUF.md` §6 与
  `docs/uvnp_v2.proto`。
- **KCP 数据面统一接入**（`uvpp/p2p_kcp.h`，`UVPP_P2P_KCP` 默认 ON）：`KcpHub::Create`
  在主 UDP socket 上安装 `TYPE_KCP_PAYLOAD` sink，收包先解析 20B UVNP 头再按 8 字节 conv64 分发；
  `Open` 用 UVNP commit 的 conv64/peer_id/session_tag/token 通过 `KcpStream::AdoptDatagramTransport`
  建流，支持 AEAD 密文、显式 PlainTag 与 raw 路径，迁移复用 `KcpAuthProvider` 认证与序列号窗口；
  发包回调统一经主 socket 封装后 `sendto`，所有会话共享同一 NAT 映射。
- **KCP 内置可选 FEC**（`UVPP_KCP_FEC` 默认 ON，运行时由 `KcpFecOptions.enabled` opt-in）：
  因 vendored ikcp 无原生 FEC 接口，在 KCP 密文数据面层内置 XOR 校验分片（28B `UFEC` 头：conv64 + `"UFEC"` + 字段，
  仅支持 `parity_shards=1`、`data_shards` 2..8、`max_shard_bytes` 64..1400），每个分片独立
  AES-256-GCM 认证后再进入 FEC 解码，认证失败的伪造分片不会污染恢复状态；Hub 按 `data_shards`
  或 10ms flush 成组、单数据报组直接发 raw KCP，支持乱序恢复丢 1 分片、group 去重与跨端点隔离。
  FEC 只属于 KCP 数据面，不是全局 UDP 过滤器，也不默认叠加到 QUIC。

```cpp
#include <uvpp/uvpp.h>

uvpp::p2p::P2pKcpOptions opts;
opts.peer = peer_endpoint;                 // UVNP commit 选定的对端地址
opts.peer_id = "peer-b";
opts.conv = committed_conv;                // commit 协商值；0 则随机
opts.session_tag = committed_tag;
opts.session_token = "short-lived-token";  // AEAD 迁移必需
opts.provider = aead_provider;             // AeadAuthProvider::Create(k_migrate)
opts.registry = session_registry;          // 可选：激活并托管 conv 生命周期
opts.fec.enabled = true;                   // 仅弱网能力协商命中时开启
auto hub = uvpp::p2p::KcpHub::Create(&loop, udp_main_socket);
auto transport = (*hub)->Open(opts);
if (transport) {
  co_await (*transport)->stream()->Write("payload");
  auto stats = (*transport)->fec_stats();
}
```

测试：`test_p2p_crypto` 2 项（X25519/HKDF 对称派生、transcript 绑定、confirm 校验、AEAD 密封/
篡改拒绝）、`test_p2p_signaling_wire` 3 项（七类消息往返与 critical fail closed、强制分片/乱序
重组/4KB 上限、候选列表补全与 pending/fragments 上限）、`test_p2p_kcp` 5 项（AEAD 端到端、
PlainTag+raw legacy、FEC 端到端与 Open 校验、Hub 认证迁移重定向 ACK、FEC 丢片恢复/篡改在 AEAD
被拒/重放/跨端点隔离）。

### 多 UDP socket 可选扩展（v4.11）

默认 P2P 路径仍是单 `UdpMainSocket` 共享 NAT 映射；v4.11 为高隔离、多网卡队列场景新增可选
`UVPP_P2P_MULTI_SOCKET`（默认 OFF）。开启后 `SocketGroup` 管理一个 `kControl` 控制 socket 与
多个 `kData`/`kAux` 独立 socket：

```cpp
SocketGroupOptions opts;
opts.sockets.push_back(SocketSpec{.name = "control",
                                     .role = UdpSocketRole::kControl});
opts.sockets.push_back(SocketSpec{.name = "data",
                                     .role = UdpSocketRole::kData});
auto group = uvpp::p2p::SocketGroup::Create(&loop, std::move(opts));
auto data_socket = (*group)->SocketFor(uvpp::p2p::UdpSocketRole::kData);
auto hub = uvpp::p2p::KcpHub::Create(&loop, data_socket);  // 数据面独占端口
```

- 生命周期：`Create(loop, options)` 空配置自动创建 `control`；显式配置必须恰好一个 `kControl`。
  `AddSocket` 运行时追加 `data`/`aux`（空名自动生成 `data-1`/`aux-1`），`RemoveSocket` 关闭并移除，
  控制 socket 不可移除（`UV_EBUSY`）；`Close()` 幂等关闭全部 socket。
- 路由与统计：`Find`/`SocketFor`/`Control` 取 socket；`SetSink`/`SetStunSink`/`SetSignalingSink`
  与 `SendRaw`/`SendPrivate`/`SendPacket` 按名字路由；`stats()` 汇总 `UdpMainSocketStats` 并给出
  逐 socket 快照。
- 边界：默认 8 个 socket、硬上限 64；组内相同本地地址+端口绑定后拒绝（`UV_EADDRINUSE`），
  被拒绝的 socket 不会触发端口回调；关闭后 `AddSocket`/`RemoveSocket` 返回 `UV_EBUSY`。
- 测试：`tests/unit/p2p/test_p2p_v411.cc` 4 项，仅在 `UVPP_P2P_MULTI_SOCKET=ON` 时注册。

### 信令 Protobuf 通道、统一 P2P 可观测性与集成示例（v4.10）

v4.10 补齐 UVNP 的「最后一公里」：`SignalingChannel` 把 `SignalingEnvelope` 分片封装成可用的
流式会话（20B UVNP 头定界、整包 ≤4096B，发送自动分片、`Mutex` 串行写、接收有界重组）。`Receive`
自动应答保活 Ping 并把 Pong 喂给 `Keepalive`，`SendError` 发送 `"UVSE"` 12B 固定头 + ≤512B
detail 的错误回执，`RunKeepalive` 为 TCP 信令提供周期 Ping；逻辑消息上限 1MiB（256 片），字段不再受
2048B 限制。新增 `p2p_metrics.h` / `p2p_scenario_metrics.h`：STUN、Binder、Punch、Probe/PMTU、协商阶段与
选型模式、模式切换、迁移、端口轮换、UDP 丢弃原因与信令/保活事件统一经低基数 `ConnectionTag` 桶进入
`ScenarioMetrics`，快照增加对应字段、`RecordP2p*` 与 `p2p.*` 固定指标名映射。示例 `p2p_negotiate`
演示信令竞速 → 通道 → STUN → 单 UDP socket 打洞/PathSet → 选型/状态机 → 模式滞回/协调切换 → 指标汇总；
`deploy_scenarios` 增加打洞协商观测输出。

### 数据面抽象、三模式自适应切换与 QUIC 单 socket 适配器（v4.09）

v4.09 把「已协商的模式」接到可运行的数据面：KCP、KCP+FEC 与 QUIC 共享一个主 UDP socket 的
NAT 映射，并用带滞回的状态机在 QUIC 密文 / KCP 密文 / KCP 密文+FEC 间切换。

- **统一数据面**（`uvpp/p2p_transport.h`）：`DataTransport` 暴露 `mode/security/peer_endpoint/
  stream/WriteQueueSize/stats/SetLinkMetrics/Migrate/Abort`；`KcpDataTransport::Open/Wrap`
  映射 `kAead → kKcpCipher`、FEC 开启 → `kKcpCipherFec`；`kPlainTag` 只接受显式
  `payload_auth=false + kcp_plain_auto_migrate=true`，其余非法组合 fail closed。
- **QUIC 回调式后端**：`QuicDataTransport::Create(loop, UdpMainSocket, options, backend)`
  安装 `TYPE_QUIC_PAYLOAD` sink：先 `ParseUvnpHeader` 校验 v2/type/session_id/长度，再剥离 20B
  头把 body 交给 `backend->FeedDatagram`；`QuicBackendContext::send` 把后端原始数据报经
  `SendPrivate(kQuicPayload)` 发出。仅允许 `kTransportNative` 与 `kAead`；自动生成 8B CID/SCID 与
  16B reset token；`Connect()` 校验 `tls13_verified`；`Migrate()` 使用后端 PATH_CHALLENGE 语义，
  失败时调用 `Rollback()` 保留旧路径。两个后端都不持有自己的 socket，因此只有"共用主 socket"这一条
  路径；msquic 及其专用端口 opt-in（`UVPP_P2P_QUIC_DEDICATED_SOCKET`）已随 msquic 一起删除，不存在
  第二个端口，也就没有可静默打开的开关。QUIC 是否可用只取决于编进了哪个后端：`UVPP_HAS_NGTCP2`。
- **自适应切换**：`AdaptiveModeController` 依据 `LinkMetrics` 分四档（loss<3% 且 jitter<30ms
  优质；3–8% 或 30–80ms 中等；≥8% 或 ≥80ms 弱网；≥20% 恶劣）；默认 QUIC 起步，弱网切 KCP 密文、
  恶劣切 KCP+FEC（无 FEC 退 KCP）；KCP 持续 10s 优质才回 QUIC；KCP+FEC 先需 loss 连续 10s <12%
  降档 KCP，再满足 10s 优质回 QUIC；任何切换最小驻留 5s；目标不在能力交集时跳过。
- **`mode_switch` 协调**：`ModeCoordinator` 仅 offerer 发起，22B 固定二进制 `ModeSwitchMessage`
  通过信令 `kind=8/9` 的 `payload` 承载；answerer 校验能力/epoch/pending，重复请求幂等、过期/忙/
  不支持拒绝并带错误码；offerer 收到拒绝清空 pending，确认后 `ConfirmActive`，失败 `Rollback` 恢复旧模式。
- **打洞前 TCP/TLS 快速路径**：`TryP2pDirectTcp` 仅在显式开启偏好、对端 `kDirectPublic`、能力交集
  含 TCP 位且密文条件下拨号；任何失败返回 `kFailed` 由调用方进入打洞流程，TCP 不作为打洞后的回退。

测试：`test_p2p_transport` 9 项（阈值/滞回/能力交集、22B 载荷 fail closed、协调器 ACK/确认/回滚/
拒绝、KCP 适配器、QUIC 单 socket 收发/连接/迁移回滚、单 socket 同时分派 QUIC/KCP、TCP 直连回退、
FEC 切换与回滚）。

## 线程模型与关闭

一个 `KcpStream`/`KcpListener` 归属一个 loop：`Send` 走 ARQ 队列、`Tick` 是 loop 上的 `Timer`（间隔 = `interval_ms`，最小 10ms）。`Shutdown()` 先 `Drain(0)` 把队列写完，再发 FIN，然后等对端的 FIN 变成 `UV_EOF`。`Close()` 不会丢你已经写进去的字节：队列非空时它进入**有界 linger**（读者拿 `UV_EOF`、写者 `UV_EPIPE`、tick 继续推 ARQ，`Waitsnd() == 0` 之后发 FIN 并重发 3 次才拆 socket），上限由 `SetLingerTimeout()`（默认 5s）封死；队列为空则立即关闭。硬关是 `Abort()`（listener 关停与超时路径用它）。空闲回收用 `SetIdleTimeout()`，默认关。

## 组播与接口枚举：`uvpp/interface.h`

组播的坑不在收发，而在"哪一个网卡"。同一台机器有两块网卡时，`239.255.0.1` 的报文从哪出去、`IP_ADD_MEMBERSHIP` 挂在哪块网卡上，决定了你能不能收到。所以这一层把"接口长什么样"和"组播怎么进组"放在一起：

```cpp
uvpp::InterfaceList interfaces;
interfaces.Refresh();                       // 快照；VPN/漫游后重新刷

uvpp::Endpoint group;
uvpp::Endpoint::ParseIpv4("239.255.0.1", 0, &group);   // 端口的语义在 SendTo 里

const std::string iface = interfaces.NameFor(group);   // 按网段挑网卡，可能是 ""
receiver->Bind(uvpp::Endpoint::AnyIpv4(0));
receiver->JoinMulticastGroup(group, iface.empty() ? "127.0.0.1" : iface);
receiver->RecvStart(on_datagram);

sender->Bind(uvpp::Endpoint::LoopbackIpv4(0));
sender->SetMulticastInterface(iface);       // 出方向走同一块网卡
sender->SetMulticastLoop(true);             // 同机收发必须打开
sender->SetMulticastTtl(1);                 // 本地域组播不该出主机
sender->SendTo(uvpp::Endpoint::ParseIpv4("239.255.0.1", port, &target), "hello");
```

三条实战约定：

- **先 `Bind()` 再 `JoinMulticastGroup()`**。成员关系挂在已绑定的 socket 上，绑完再改端口等于"入组的是旧 socket"。
- **`SetMulticastLoop` 与 `SetMulticastInterface` 是出方向的**，入组管不了它们；同机自收自发必须显式打开 loop。
- **接口名 vs 接口地址**：`uv_udp_set_membership` 两者都接受（Linux 走 `ip_mreq`，名字会被解析成地址），但地址更可靠——接口改名（`en0` → `en1`）之后名字就失效了。

`InterfaceList` 是快照而不是活视图：接口表变化不会回调，需要时重新 `Refresh()`。`FindFor()` 用地址 + 掩码做子网匹配（不做路由表查询），这已经足够回答"这块网卡能不能直达那个地址"。

## NAT 行为探测：`uvpp/stun.h`

NAT 后面的进程有两件事只能问外面：自己的公网地址是什么，以及外来的包会不会被丢掉。两件事决定了打洞值不值得试。

```cpp
uvpp::stun::Server service{.primary = Endpoint::FromString("1.2.3.4:3478")};

auto client = uvpp::stun::Client::Create(loop);
auto mapped = co_await (*client)->Bind(service);        // 203.0.113.7:51820
```

要的不只是地址，还有**行为**（RFC 5780）：

```cpp
auto behavior = co_await (*client)->Discover(service);
switch (behavior->mapping) {
  case uvpp::stun::Mapping::kEndpointIndependent:      break;  // 怎么打都通
  case uvpp::stun::Mapping::kAddressAndPortDependent:  break;  // 每个对端一个端口
  default: // kUnknown：坐标不全或探测失败，报告没测到的部分
}
```

`Mapping`（映射）说的是"同一个本地端口对三个不同目标是否映射成同一个公网端口"，`Filtering`（过滤）说的是"外网进来的包放不放行"。两者都是端点无关，打洞几乎必成；都是地址端口相关，基本必败，只能靠中继。

为什么库里还带一个服务端：RFC 5780 的探测要**两个 IP、两个端口**（`A:P1`、`A2:P1`、`A2:P2`），公网 STUN 只给单地址单端口，做不了分类。`stun::Responder` 就是那台服务——同时它也让客户端那一半能在进程内被真 socket 测到。

```cpp
uvpp::stun::ResponderSpec spec;
spec.primary.bind       = Endpoint::LoopbackIpv4(3478);
spec.alternate_ip.bind  = Endpoint::FromString("127.0.0.2:3478");  // 同端口，另一地址
spec.alternate_port.bind = Endpoint::FromString("127.0.0.2:3479");
auto responder = uvpp::stun::Responder::Listen(loop, spec);   // 监听即开始应答
```

三条边界（`docs/DESIGN.md` §17.32）：只做 binding——没有 TURN 分配、没有 MESSAGE-INTEGRITY 鉴权、没有 SDP/DTLS；行为分类不猜，坐标不全就是 `kUnknown`；探测全部是协程 + 截止时间 + 可取消，一个 `Client` 每个地址族一个 socket，三次探测共用同一个端口——那才叫"一个映射"。

## 端口映射：`uvpp/nat.h`

`stun::` 只能**观察** NAT。这条路径问的是另一半问题：**让网关替我开一个洞**（NAT-PMP / PCP）。

```cpp
auto gateway = uvpp::FindDefaultGatewayIpv4();          // 读路由表，不发包
auto mapper  = uvpp::nat::Pmp::Create(loop);            // 网关地址可显式给
auto public_ip = co_await (*mapper)->ExternalAddress(); // NAT-PMP 才有这个 opcode
auto mapping = co_await (*mapper)->Map({.protocol = uvpp::nat::Protocol::kUdp,
                                        .internal_port = 51820});
// mapping.external_port / lifetime_seconds；external_address 请用 ExternalAddress() 拿

auto pcp = uvpp::nat::Pcp::Create(loop);
auto assigned = co_await (*pcp)->Map({.internal_port = 8080, .lifetime_seconds = 600});
// assigned.external_address 是填好的：PCP 的 MAP 应答自带分配到的地址
```

- **只有 `MAP`**：没有 UPnP/IGD、没有 PCP `PEER`/`ANNOUNCE`、没有 IPv6 pinhole（IPv6 网关直接 `UV_ENOTSUP`，本库还没有 IPv6 路由发现）。
- **`lifetime_seconds = 0` 就是删除**（两个 RFC 都这么定义），`Unmap()` 是便利封装；**续期是调用方的事**（RFC 让你在一半时长续期）。
- **回包必须是我的**：NAT-PMP 校验 opcode + 回显的 internal port，PCP 校验 96 位 nonce + 回显的 client IP。不是我的包在 accept 谓词里就被丢掉，**不消耗一次重传**；只有确定是我的应答才轮到 `UV_EPROTO`。
- **超时 / 取消 / 拒绝是三种结论**：`UV_ETIMEDOUT`（网关不说话）、`UV_ECANCELED`（调用方取消）、`UV_EACCES`（网关拒绝）——重试、放弃、换路径。重传按 RFC 翻倍（250ms 起）但**封顶 30 秒**。
- **`gateway_port` 只在地址不带端口时生效**：网关自己在端口转发后面是真实场景，显式端口优先。

两套报文布局、错误码映射、以及"为什么 `Pcp` 没有 `ExternalAddress()`"见 `docs/DESIGN.md` §17.33。

## 打洞：`uvpp/ice.h`

`stun::` 观察 NAT、`nat::` 请求开洞，但真正的问题是：**手里的这些地址，哪一对能通，通了之后数据走哪条路。**

```cpp
auto agent = uvpp::ice::Agent::Create(loop);         // 拥有一个 UDP socket
(*agent)->GatherHostCandidates();                     // 每个接口地址一个候选，端口 = socket 端口
co_await (*agent)->GatherReflexive({stun_server});    // 同一个 socket 上问 STUN，拿 srflx 候选

// 通过信令把 local_ufrag()/local_password()/local_candidates() 发给对端，并收下对方的
(*agent)->SetRemoteCredentials(peer_ufrag, peer_pwd);
(*agent)->SetRemoteCandidates(peer_candidates);

auto pair = co_await (*agent)->Connect();             // 按 pair priority 逐对检查 + 提名
if (pair) {
  (*agent)->Send("hello");                            // 只发给选中对端
  auto packet = co_await (*agent)->Receive();         // 只收选中对端
}
```

- **一个 agent = 一个 socket**：STUN 报文和数据报共用同一个端口（这就是"候选"的含义），所以二者必须在同一个对象里解复用。非 STUN 报文只有在"已连接且源地址 = 选中对端"时才入队，其余计 `data_dropped`。
- **一台 agent 一族地址**：`bind` 的 family 决定采集哪一族，一个 agent 只管一族一个 component；真正的双栈是两台 agent。
- **检查是带节奏的**：每对之间停 `ta`（默认 20ms），单次超时按 RTO 翻倍、封顶 3s——把 20 对候选一次性砸出去，在 NAT 看来和攻击没区别。
- **角色冲突有确定结论**：双方都 controlling 时比 tiebreaker，大的保持 controlling，另一方翻成 controlled 并计 `role_conflicts`。
- **存活由库判断**：连上后每 5s 做一次 consent 检查，连续 3 次无答复就 `Disconnect()`——`connected()` 变 false、挂着的 `Receive()` 拿 `UV_EOF`、下次 `Connect()` 重建数据队列。
- **零长度属性是协议的一部分**：`USE-CANDIDATE` 就是空值属性，所以 `stun::Message::SetRawAttribute()` 原样追回（具名 setter 仍是"空即删除"）。
- **不做信令 / TURN / trickle / SDP**：候选与凭据怎么交换是业务（`signaling::`，见 `docs/PLAN-SIGNALING.md`），`kRelay` 只是给未来的 `turn::` 留了位置。

候选算术、MI/FP 为什么必须在编码后追加、以及"固定到单地址的 socket 只采一个候选"的理由见 `docs/DESIGN.md` §17.35。

## Socket 选项：`uvpp/socket_options.h`

`setsockopt` 的每个常用开关在不同平台上叫法不同、有的根本不存在（`SO_REUSEPORT` 在 Windows 不存在，`TCP_USER_TIMEOUT` 只有 Linux/Android，`SO_NOSIGPIPE` 只有 Apple，keep-alive 的三个旋钮在 Windows 上是 `WSAIoctl(SIO_KEEPALIVE_VALS)`）。这一层把它们收成一套值语义 API：

```cpp
#include <uvpp/uvpp.h>

uvpp::SocketOptions options;
options.no_delay = true;              // TCP_NODELAY
options.keep_alive = true;            // SO_KEEPALIVE
options.keep_alive_idle = 30;         // 30s 无数据开始探测
options.keep_alive_interval = 5;
options.keep_alive_count = 3;         // 3 次无应答判死
options.linger = uvpp::Linger{true, 5};
options.send_buffer = 256 * 1024;

int rc = tcp->SetOptions(options);    // 句柄便利版（需要 Bind()/Connect() 之后）
// 或对任意 fd：uvpp::ApplySocketOptions(fd, options);

uvpp::SocketOptionsReport report;
tcp->SetOptions(options, &report);
printf("%s\n", report.Summary().c_str());
// applied 5, unsupported 1 (kUserTimeout=ENOTSUP), failed 0
```

三条约定：

- **只改你赋值的字段**（全部 `std::optional`）。空白批次是 no-op，不是"把所有选项重置"。
- **平台不支持 ≠ 静默失败**：该项记 `UV_ENOTSUP`，其余照常应用，返回值是**第一个**非零状态。想区分"这台机器做不到"和"参数错了"，看 `report.unsupported(kUserTimeout)` 与 `report.failed()`。
- **绑定期选项归 `Bind(flags)`**：`reuse_address`/`reuse_port`/`ipv6_only` 是内核在 bind 时读的，绑定之后再设会被接受但不生效。句柄层用 `Tcp::Bind(ep, UV_TCP_REUSEPORT)`、`Udp::Bind(ep, UV_UDP_REUSEADDR)`；这层的同名字段用于自己创建 socket 的场合与查询。

一个实际收益：在**监听 socket** 上设置 `no_delay`、keep-alive 调优、缓冲区，accept 出来的连接会继承它们——服务器的整套默认值一次设完，不用每连接重设。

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

## 主机事实：`uvpp/os.h`

服务启动时要在日志里说清"我在哪台机器、什么内核、几个核可用、多少内存"；这些都不需要 loop，也不需要句柄，所以是一组自由函数，任何线程都能调：

```cpp
std::string host, exe, tmp;
uvpp::Hostname(&host);
uvpp::ExePath(&exe);                 // Linux 上走 /proc/self/exe，已解符号链接
uvpp::Tmpdir(&tmp);

uvpp::Uname kernel;
uvpp::GetUname(&kernel);             // sysname/release/version/machine

int workers = uvpp::AvailableParallelism();   // cgroup/亲和性感知，不是 CpuInfo().size()

std::string region;
if (uvpp::GetEnv("REGION", &region) == UV_ENOENT) {   // 未设置 != 空值
  region = "default";
}
```

两个容易被忽略的点：

- **`AvailableParallelism()` 才是分片/线程数的正确来源**。容器里 `nproc` 和 `uv_cpu_info` 都可能报宿主机的 96 核，而 cgroup 只给了 2 核；`uv_available_parallelism` 会按 cgroup 配额和亲和性收敛。`CpuInfo()` 给的是宿主机视角的逐核信息，适合做日志，不适合做容量决策。
- **环境变量区分"未设置"和"设为空"**：`GetEnv` 未设置返回 `UV_ENOENT`，`SetEnv(name, "")` 是一个真实的值。配置文件合并、`HTTP_PROXY=` 这类"显式清空"的语义都要靠这个区别。

`Chdir()` 改的是**进程**工作目录（全局状态），库内部不调用它；多线程下别的线程解析相对路径会跟着漂移。

## 随机数：`uvpp/random.h`

`uv_random` 是 OS 的 CSPRNG（`getrandom`/`getentropy`/`/dev/urandom`/`BCryptGenRandom`），uvpp 把它拆成两种形状：

```cpp
unsigned char token[32];
uvpp::RandomBytes(token, sizeof(token));           // 阻塞，但只是几次系统调用

std::uint64_t id = 0;
uvpp::RandomUInt64(&id);                           // 一个 64 位值

std::string trace;
uvpp::RandomHex(&trace, 8);                        // "9f3ab1c04e77d215"，日志/头部友好

co_await uvpp::RandomFill(loop, big_buffer, 64 * 1024 * 1024);   // 线程池，大块
```

三个判断：

- **默认给阻塞形式**。内核 CSPRNG 的读取是内存拷贝，不是 I/O 等待；把它做成"回调 + 句柄"只会让 `Token()` 这种一行的函数变成三部曲。真正需要不阻塞 loop 的场景（一次几十 MB 的随机数据）才用 `RandomFill`。
- **失败就给错误码，不给"弱随机"**。`std::random_device` 在某些实现上是确定性的，`mt19937` 更是可预测；`uv_random` 要么给真熵，要么返回 `UV_ENOSYS`/`UV_EIO`。用于 session id、nonce、盐、幂等键时，这个区别就是安全边界。
- **`RandomHex` 按 1 KiB 分块**：优先不用堆（`5000` 字节的 hex 也走栈上 1 KiB 缓冲循环），`out` 先清空，失败时也保持空串。

## 子进程：`uvpp/process.h`

`uv_spawn` 是 libuv 里唯一"一次调用把进程拉起来"的能力，uvpp 把它包成和句柄同一套形状：工厂返回 `shared_ptr`，失败给负错误码，回调都在 loop 线程，没有异常。

```cpp
uvpp::ProcessOptions options;
options.file = "git";                                  // 不搜 PATH，就是要 exec 的那个文件
options.args = {"rev-parse", "HEAD"};                  // 不含 argv[0]，uvpp 补上
options.cwd  = "/home/user/repo";
options.env  = {{"GIT_TERMINAL_PROMPT", "0"}};         // 非空 = 替换环境；空 = 继承
options.stdout_mode = uvpp::StdioMode::kCreatePipe;

int rc = 0;
auto child = uvpp::Process::Spawn(loop, options, &rc);  // rc: UV_ENOENT / UV_EACCES / UV_E2BIG ...
if (!child) return;

child->StdoutPipe()->ReadStart([](int status, std::string_view data) { /* status == UV_EOF 结束 */ });
child->OnExit([](uvpp::ExitStatus status) {
  // status.Exited() / Signaled() / Ok() / code / signal / ToString()
});

// 协程里更直接：
auto status = co_await child->Wait();                  // Result<ExitStatus>
```

四条约定：

- **`args` 不含 argv[0]**。libuv 要求 `argv[0]` 存在且惯例就是程序名，uvpp 统一用 `file` 补在最前，调用方不用重复写。
- **`env` 非空即替换**，不是追加。这是 `execve` 的语义，也是唯一不会"悄悄继承一个不该存在的变量"的语义；要继承再加，就先 `uvpp::Environment(&env)` 起底。
- **`UV_*_PIPE` 说的是子进程那一端**：子进程读它的 stdin（`UV_READABLE_PIPE`），写它的 stdout/stderr（`UV_WRITABLE_PIPE`），父进程拿到的是相反能力。uvpp 已经按这个方向接好，`StdoutPipe()->ReadStart()` 就是"读子进程的输出"。
- **`Kill()` 只是发信号**（默认 `SIGTERM`）。退出是异步的，真正的回收点还是 `OnExit`/`Wait()`；Windows 只有 `SIGINT`/`SIGTERM`/`SIGKILL` 三个名字，落到 `TerminateProcess`，`ExitStatus::Signaled()` 因此恒为 false，要看 `code()`。

`detached = true` 对应 `UV_PROCESS_DETACHED`（POSIX `setsid()`）：子进程活过父进程，且 Windows 上不带控制台。`uid`/`gid` 只在 POSIX 生效，Windows 忽略。**`spawn` 失败也要把 `uv_process_t` 关掉**——libuv 已经把这个句柄挂进了 loop 的 handle 队列，不关就会让 `uv_loop_close` 永远 `UV_EBUSY`；uvpp 在失败路径上做了这件事（见 DESIGN §17.20.3）。

## 时钟：`uvpp/clock.h`

> **v5.20.0 已实现**跨平台双时钟（`ClockType::uptime` 系统休眠暂停 / `ClockType::continuous` 休眠继续走时）、`clock::Capabilities()` 降级诊断、`Timer` 时钟源选择与 `Loop` 冻结恢复补偿（见 [`docs/PLAN-CLOCK.md`](PLAN-CLOCK.md) §12）。
>
> | 场景 | 选择 | API |
> |---|---|---|
> | 协议栈：KCP/QUIC 超时与重传、心跳、RTT/滑动窗口、ICE/P2P 探测、限速、优雅关闭 | `uptime`（默认） | `clock::uptime_ns()` / `Timer::Start(delay, cb)` / `Loop::RunAfter(...)` |
> | 业务：会话有效期、离线任务/部署/下载超时、缓存 TTL、退避绝对截止时间 | `continuous` | `clock::continuous_ns()` / `Timer::Start(delay, cb, ClockType::continuous)` / `Loop::RunAfter(delay, cb, ClockType::continuous)` |
> | 日志/审计/指标自然时间对齐 | 墙钟 | `UnixMillis()` / `UnixSeconds()` / `FormatRfc3339()` |
>
> ```cpp
> uvpp::Result<uvpp::clock::Nanos> now = uvpp::clock::continuous_ns();
> if (!now) { /* 负错误码，不是 0 */ }
>
> auto timer = uvpp::Timer::Create(loop.get(), {uvpp::ClockType::continuous, false});
> timer->Start(std::chrono::minutes(30), []() { /* 会话过期 */ });
> const auto caps = uvpp::clock::Capabilities();  // continuous_degraded / backend 诊断
> ```
>
> `continuous` 定时器在每次 loop 迭代开始批量检查：冻结恢复后一次性定时器按 deadline 顺序逐个触发，重复定时器合并错过周期推进到下一个未来周期；不承诺后台唤醒。平台降级（如旧 Windows 无高精度间歇时间、无 `CLOCK_BOOTTIME`）通过 `Capabilities().continuous_degraded` 暴露。

> **v5.4.0 已实现** IPv4/IPv6 本地能力分类、NAT 映射×过滤两轴标签、四套接字 RFC 5780 STUN Responder（限流/去重/CACHE-TIMEOUT）与 `p2p::Socket::DiscoverNatProfile` 主端口探测。**v5.21.0 补齐** `NatProfileCache`（TTL 600 s / `InvalidateOnNetworkChange()` / `RecordConnectResult()` 60 s 内 3 次失败触发重测）、`Socket::DiscoverNatProfileCached()`、`BuildNatReport()`、`EvaluateNatLinkStrategy()`、`ApplyNatPolicyToCandidates()`；探测计时使用 `clock::uptime_ns()`。**v5.22.0 新增** 端口映射设备发现 [`p2p/nat_gateway.h`](../include/uvpp/p2p/nat_gateway.h)（`DiscoverGateways` 并发探测 NAT-PMP/PCP/SSDP，`DiscoverGatewaysCached` + `GatewayDiscoveryCache` 30 min 正向/5 min 协议负缓存/网络变更递增 generation；`GatewayDevice`/`MappingProtocol`/`MappingProtocolName`）与 [`p2p/nat_upnp.h`](../include/uvpp/p2p/nat_upnp.h)（`SsdpBuildMSearch`、`ParseSsdpResponse`、`ParseUpnpDescription`（禁 DOCTYPE/ENTITY、64 KiB/256 节点/32 层限制）、`SelectWanConnectionService` 优先级 `WANIPConnection:2 > :1 > WANPPPConnection:1`、`ResolveUpnpControlUrl` 仅 http 且同主机）。示例/真机验证见 [`docs/PLAN-IP-NAT-DISCOVERY.md`](PLAN-IP-NAT-DISCOVERY.md) 后续项；**v5.23.0 新增**：`nat_upnp.h` SOAP 编解码（`UpnpBuildSoapEnvelope`/`UpnpBuild*PortMappingArgs`/`ParseUpnpSoapFault`/`ParseUpnpExternalIpResponse`/`ParseUpnpMappingEntryResponse`/`UpnpErrorName`/`MapUpnpError`）与 `UpnpIgd`（`GetExternalIPAddress`/`AddPortMapping`/`DeletePortMapping`/`GetSpecificPortMappingEntry`/`GetGenericPortMappingEntry`，`UpnpIgdOptions{control_endpoint,control_url,service_type,timeout_ms,max_response_bytes}`）；新增 [`p2p/port_mapper.h`](../include/uvpp/p2p/port_mapper.h)（`PortMapper::Create/Map/Renew/Release/InvalidateOnNetworkChange`，`PortMappingRequest`/`MappingLease`/`PortMapperOptions`/`PortMapperBackend`/`PortMapperStats`，默认 PCP > NAT-PMP > UPnP，718 换端口、725 永久租期降级、熔断/回退/半租期续期）；`nat.h` 公开 `PcpEncodeMap`/`PcpDecodeMap`/`PcpResultError`；`p2p::Socket::MapPortAuto(request, options, token)` 返回 `MappingLease`（NAT-PMP/PCP 走主 socket，UPnP 控制面独立 TCP），`p2p::Socket::ReleasePortMapping(token)` 删除当前映射。端口映射完整计划（v5.24–v5.25：PCP IPv6/PEER、候选注入、平台真机）见 [`docs/PLAN-PORT-MAPPING.md`](PLAN-PORT-MAPPING.md)。

**v5.26.0 新增**：`nat.h`：`PcpThirdPartyRequest`（`protocol/internal_port/suggested_external_port/lifetime_seconds/third_party/third_party_port`）、`PcpThirdPartyReply`（`result/code/lifetime/internal_port/external_port/external_address/third_party/third_party_port`）、`PcpEncodeThirdParty(request, nonce, client)` / `PcpDecodeThirdParty(nonce, client, payload)`（80 字节，opcode 3）、`PcpPeerPolicy::allow_third_party`（默认 `false`）与 `third_party_allowlist`、`Pcp::ThirdParty(request, token)`（默认 `UV_EACCES`，白名单精确 IP+端口）。`port_mapper.h`：`PortMapperOptions::on_connect_result(bool success, std::uint64_t now_ns)`（添加/续期成功 `true`，映射最终失败与租约丢失 `false`）。`nat_discovery.h`：`NatProfileCache::connect_result_sink()`，返回可直接赋给 `on_connect_result` 的回调（内部即 `RecordConnectResult`）。`p2p.h`：`Socket::MapPortAuto` 的 PCP 分支接受 IPv6 网关（此前 `UV_ENOTSUP`），`net::Mapping::external_address` 可为 IPv6。

**v5.56.0 新增**：`p2p.h`：`Socket::LocalIpv6(token)`（本机可用 IPv6：显式 `bind` 是具体 IPv6 则原样返回，否则临时 UDP socket `connect()` 探测目标读 `getsockname()`、不发包；只认 `kGlobalUnicast`/`kUniqueLocal`，链路本地/回环/文档前缀 → `UV_EADDRNOTAVAIL`，无 IPv6 出口 → `UV_ENETUNREACH` 等；`token` 取消 → `UV_ECANCELED`）、`Socket::MapPinholeAuto(options, token)`（一键 IPv6 针孔：`ipv6_pinhole` + 本端口 + 自动 IPv6 → `MapPortAuto`）。`port_mapper.h`：`PortMapperOptions::ipv6_probe_target`（探测目标，默认 `2001:4860:4860::8888:53`；非 IPv6 端点 → `UV_EAFNOSUPPORT`）。
**v5.53.0 新增**：`nat_discovery.h`：`BuildPinholeCandidate(lease, local_ipv6, id, priority = kDirectMappingCandidatePriority)`（IPv6 针孔租约的直连候选：端点 = `{local_ipv6, lease.mapping.internal_port}`、`kDirectPublic`、KCP|QUIC(+TCP)；只认 `kGlobalUnicast`/`kUniqueLocal`，回环/链路本地/组播/IPv4-mapped/`2001:db8::` → `UV_EADDRNOTAVAIL`；租约非 Active/非针孔/端口 0/id 0 → `UV_EINVAL`）、`UpsertPinholeCandidate(candidates, lease, local_ipv6, id, meta = nullptr)`（去重/覆盖规则同 `UpsertMappingCandidate()`）。`p2p.h`：`Socket::MapPortAuto()` 对 `ipv6_pinhole` 请求要求本机 IPv6（`request.internal_client` 或 `options.upnp_ipv6_internal_client`，缺失或 IPv4 → 发现前 `UV_EINVAL`），针孔租约现在也会填充 `Socket::port_mapping_candidate()`（`{本机 IPv6, 内部端口}`）。
**v5.47.0 新增**：`port_mapper.h`：`BuildPcpFilterReplacement(filters)`（返回 `{prefix_length=0 的清空项, filters...}`，空列表 = 只清空）、`PortMapper::ReplacePcpFilters(filters, token)`（活动 PCP 租约上整组换 FILTER：无活动租约 `UV_ENOENT`、非 PCP 租约 `UV_ENOTSUP`、`allow_pcp_filter=false` `UV_EACCES`、过滤非法 `UV_EINVAL`，都 0 发包；成功用同内部/外部端口与租期重发 MAP，续期沿用新过滤）。`p2p.h`：`Socket::ReplacePcpFilters(filters, token)`（未 `MapPortAuto` 过 → `UV_ENOENT`）。
**v5.45.0 新增**：`port_mapper.h`：`PortMappingFilter{remote_host, prefix_length=128, remote_port=0}`（PCP FILTER 的文本形态；前缀长度按线上语义，IPv4 写 96+位数；`prefix_length==0` = 清空项，须 `remote_port==0`）、`PortMappingRequest::pcp_filters`、`PortMapperOptions::allow_pcp_filter`（默认 `false`：带 `pcp_filters` 的 `Map()` 直接 `UV_EACCES`，不发现不发包；`ipv6_pinhole` + filters / 坏地址 / 坏前缀 / 清空项带端口 → `UV_EINVAL`；`enable_pcp=false` → `UV_ENOTSUP`，绝不回退 NAT-PMP/UPnP；`Renew()` 沿用同组过滤，`Release()` 删除 MAP 不带）。`nat.h`：`MappingRequest::filters`（`PcpEncodeMap()` 非空时编成 60+24N 字节，lifetime 0 或非法返回空串）、`Pcp::Map()` 见到非空 `filters` 走 `MapFiltered` 同一 `allow_filter` 闸门。`p2p.h`：`Socket::Impl::PcpMapPort` 增 `filters` 参数。
**v5.42.0 新增**：`nat.h`：`PcpFilter`（`remote`/`prefix_length`/`remote_port`；prefix_length 是线上值，IPv6 0..128、IPv4 必须 96..128，0 = 清空过滤器）、`PcpFilterValid(filter)`、`PcpEncodeFilter(filter)`（24 字节 FILTER 选项 TLV）、`PcpEncodeMapFiltered(request, nonce, client, filters)`（60 + 24*N 字节 MAP，lifetime 0 返回空串）、`PcpDecodeMapFilters(payload)`（从 MAP 请求/应答按序抽 FILTER，跳过其它选项，畸形返回 nullopt）、`Pcp::MapFiltered(request, filters, token)`（受 `PcpPeerPolicy::allow_filter` 控制，默认 `UV_EACCES`；空列表/非法项/lifetime 0/internal_port 0 → `UV_EINVAL`）。

**v5.39.0 新增**：`port_mapper.h`：`PortMappingRequest` 增 `ipv6_pinhole`（true = IGDv2 IPv6 防火墙针孔路径，只走 UPnP，忽略 `suggested_external_port`，`MappingLease::external_endpoint` 为空）、`remote_host`、`remote_port`（0 = 通配）、`internal_client`（内网 IPv6，空时取 `PortMapperOptions::upnp_ipv6_internal_client`）；`PortMapperOptions` 增 `upnp_ipv6_internal_client`；`MappingLease` 增 `pinhole`、`pinhole_unique_id`；`nat.h`：`Mapping::pinhole_unique_id`（`AddPinhole` 的 `NewUniqueID`，0 = 非针孔）。`PortMapper`：`ipv6_pinhole` 请求经 `GetFirewallStatus`（`FirewallEnabled=0 → UV_EACCES`、`InboundPinholeAllowed=0 → UV_EPERM`，该动作不可用时不拦路）→ `AddPinhole`；`Renew()` → `UpdatePinhole(unique_id, lease)`，其中 704 `NoSuchEntry`（`UV_ENOENT`）**不熔断**、`EmitLost → kFallback → Map()` 重新 `AddPinhole` 换新 `UniqueID`；`Release()` → `DeletePinhole(unique_id)`。`enable_upnp=false` 时针孔请求 `UV_ENOTSUP`。

**v5.35.0 新增**：`nat_upnp.h`：`kSsdpMulticastIpv6`（`"ff02::c"`）、`kUpnpIpv6FirewallSearchTarget`（`urn:schemas-upnp-org:service:WANIPv6FirewallControl:1`）、`SsdpBuildMSearch(search_target, mx_seconds, host_header)`（第三参空串 = IPv4 组播 `HOST`，IPv6 传 `[ff02::c]:1900`）、`IsWanIpv6FirewallServiceType()`、`SelectWanIpv6FirewallService(desc)`；IGDv2 防火墙针孔：`UpnpPinholeRequest{remote_host, remote_port(0=通配), internal_client, internal_port(0=通配), protocol, lease_seconds}`、`UpnpFirewallStatus{firewall_enabled, inbound_pinhole_allowed}`、`UpnpBuildAddPinholeArgs/UpdatePinholeArgs/DeletePinholeArgs/GetPinholePacketsArgs/CheckPinholeWorkingArgs`、`ParseUpnpFirewallStatus`（含漏 `New` 前缀兼容）、`ParseUpnpAddPinholeResponse`、`ParseUpnpPinholePackets`、`ParseUpnpPinholeWorking`，以及 `UpnpIgd::GetFirewallStatus/AddPinhole/UpdatePinhole/DeletePinhole/GetPinholePackets/CheckPinholeWorking`（`options.service_type` 必须是防火墙服务类型）。`nat_gateway.h`：`GatewayDevice` 增 `supports_ipv6_pinhole`/`ipv6_firewall_service_type`/`ipv6_firewall_control_url`；`GatewayDiscoveryOptions` 增 `enable_upnp_ipv6`（默认 `true`）、`ssdp_target_ipv6`（默认 `[ff02::c]:1900`）、`ssdp_bind_ipv6`、`ssdp_ipv6_interface[32]`（定长，`char` 数组；该结构因此平凡可拷贝，见 `docs/PLAN-PORT-MAPPING.md` §21.3）。错误码：701 `UV_ENOSPC`、702 `UV_EACCES`、703 `UV_EPERM`、704 `UV_ENOENT`、705–708 `UV_EINVAL`。

**v5.25.0 新增**：`port_mapper.h`：`MappingEventKind`（`kGatewayDiscovered/kGatewayProbeFailed/kMappingAttempt/kMappingAdded/kMappingFailed/kMappingConflict/kMappingRenewed/kMappingRenewFailed/kMappingLost/kMappingRemoved/kMappingRemovedFailed/kFallback/kCircuitOpen`）、`MappingEventName()`（`nat.gateway.discovered`/`nat.gateway.probe_failed`/`nat.mapping.*`）、`MappingEvent`（`kind/mapper/transport/gateway/internal_port/external_port/lifetime_seconds/lease/error/uptime_ms/duration_ms/network_generation`）、`PortMapperOptions::on_mapping_event` 可选诊断回调（不依赖 log 模块）；`PortMapper` 在每次 `InvalidateOnNetworkChange()` 递增 `network_generation` 并写入事件。新增示例 `examples/p2p/port_mapping_probe.cc`（`uvpp_example_port_mapping_probe`）：`--discover`、`--map udp[:port]|tcp[:port]`、`--gateway host[:port]`、`--upnp-client ipv4`、`--lifetime N`、`--timeout ms`，打印发现结果、结构化事件、丢失事件和统计。

**v5.24.0 新增**：`nat.h`：`Pcp::Announce(lifetime,token)`、`Pcp::Peer(PcpPeerRequest,token)`、`Pcp::SetPeerPolicy/peer_policy`（`PcpPeerPolicy{allow_peer, peer_allowlist, allow_filter}`，默认拒绝并返回 `UV_EACCES`）、`PcpEncodeAnnounce/PcpDecodeAnnounce`、`PcpEncodePeer/PcpDecodePeer`、`PcpResultCode/PcpResultName` 与 `PcpCode` 枚举（`PcpMapReply`/`PcpAnnounceReply`/`PcpPeerReply` 携带 `code`）；`Pcp::Create` 现接受 IPv6 网关，MAP 支持 IPv6 pinhole 外部地址解析。`port_mapper.h`：`PortMapperOptions` 新增 `auto_renew`（默认 true）、`min_renewal_ns/max_renewal_ns`、`preserve_internal_port`（默认 true）、`on_mapping_updated`、`on_mapping_lost`；新增 `MappingLostEvent{protocol,reason,expired,lease}`；`PortMapperStats` 新增 `auto_renew_ticks/lost_events`；`PortMapper` 内部以 `Timer` 自动续期，析构/Release/网络变化停止定时器。`nat_discovery.h`：`MappingCandidateMeta`、`kDirectMappingCandidatePriority`、`BuildMappingCandidate/UpsertMappingCandidate/RemoveMappingCandidate`。`p2p::Socket`：`port_mapping_candidate()`（当前 `kDirectPublic` 映射候选）、`SetPortMappingLostCallback()`，`MapPortAuto` 成功后自动写入候选、`ReleasePortMapping` 或租约丢失后撤回。

> HTTP/1.1 · HTTPS · WebSocket · WSS 的真实支持度验收任务书（196 项检查、P0/P1/P2 分级修复、Autobahn 门禁与明文/密文 diff）见 [`docs/PLAN-HTTP-WS-TLS-AUDIT.md`](PLAN-HTTP-WS-TLS-AUDIT.md)。

> 信令服务架构方案（一切传输皆 Stream、归属表权威单跳投递、Redis 只做字典、容量复合分与四层准入、加权随机 discover、限流 Migrate 再平衡，以及 v1 单机 → v4 规模化路线）见 [`docs/ARCH-SIGNALING.md`](ARCH-SIGNALING.md)。

libuv 的定时器、`uv_now`、`uv_hrtime` 都是单调时钟，RTT、重传超时、拥塞窗口、限速令牌必须建立在同一个时基上，否则系统时间被 NTP 拨一下就出现"负延迟"。uvpp 把这件事固定成两条：

```cpp
const std::uint64_t t0 = uvpp::MonotonicNanos();   // 与 uv_timer / uv_hrtime 同源
...
const std::uint64_t rtt = uvpp::MonotonicNanos() - t0;

uvpp::Stopwatch watch;                              // 只是记起点的糖
DoWork();
const std::uint64_t micros = watch.ElapsedMicros();

const std::int64_t now_ms = uvpp::UnixMillis();     // 墙上时间：只用于日志、证书、文件名
std::string stamp;
uvpp::FormatRfc3339(now_ms, &stamp);                // "2026-12-22T05:00:00.123Z"
std::int64_t parsed = 0;
uvpp::ParseRfc3339("2026-12-22T05:00:00.123456Z", &parsed);
```

三个决定：

- **RFC 3339 自己算，不调 `strftime`/`gmtime_r`**。`strftime` 受 locale 影响（在某些 locale 下连数字都能变成别的字符），`gmtime_r` 在 Windows 上是 `_gmtime64_s`、命名和签名都不一样；civil-from-days 是十几行整数运算，跨平台行为完全一致，还能顺手处理 `9999-12-31` 与 year 10000 的越界（`UV_EINVAL`）。
- **解析只接受 UTC**。`2026-12-22T05:00:00+08:00` 明确返回 `UV_EINVAL`：接受偏移就得处理"本地时间 + 夏令时 + 时区数据库"，那是另一个库的活。真要本地时间，先按 UTC 解析再自己加偏移，比一个悄悄错一小时的 API 好。
- **`FormatRfc3339` 的毫秒恒为三位**。线序稳定（日志和头部都当它是定长），`ParseRfc3339` 则宽松接受任意位数的小数（`.5` 是 500 ms，多余位数截断而不是四舍五入）。

## 编解码与校验和：`uvpp/util.h`

链路上真正天天用的不是 SHA-256，而是 hex/base64/percent 三个编码和 CRC 两个校验和：

```cpp
std::string text;
uvpp::Base64Encode(&text, bytes, /*url_safe=*/true, /*padding=*/false);
uvpp::PercentEncode(&text, "a b/c?d=e&f");        // a%20b%2Fc%3Fd%3De%26f

std::uint32_t crc = uvpp::Crc32(first_half);
crc = uvpp::Crc32(second_half, crc);              // 分段串联 == 一次算完
uvpp::Crc64(whole);

std::printf("%s", uvpp::HexDump(packet, 64).c_str());
// 00000000  68 65 6c 6c 6f 20 77 6f  72 6c 64 0a              |hello world.|
```

四个决定：

- **`util` 里没有密码学**。SHA-2/BLAKE3/HKDF 各有自己的实现与授权，塞进"工具集"会让这个头文件从"零依赖"变成"依赖一个 crypto 库"；需要摘要的调用方自己接 OpenSSL（要 AEAD 的话 `filter::MakeCipher` 已经在了）。CRC 明确的定位是"非密码学校验"。
- **base64 解码同时认两套字母表和缺 padding 的写法**。服务端把 `+/` 写成 `-_`、把 `=` 省掉是日常；解码端宽容、编码端严格（`padding` 参数决定输出），比两侧都严格少一类线上事故。
- **`PercentEncode` 默认编码一切非 unreserved**，`extra_unsafe` 只能往里**加**字符。这样默认值就是"路径段/查询值都安全"的那个集合，忘记传参数不会产生一个能注入 `&` 的 URL。
- **`HexDump` 对齐 `hexdump -C`**。同一份日志在 Linux 上用 `hexdump -C` 看、在应用里用 `HexDump` 看，列位置一致才能对照；`max_bytes` 截断后打一行 `... N more bytes`，不会让一个 4 MB 的包把日志撑爆。

## 链路质量：`uvpp/quality.h`

拥塞控制、FEC 参数、告警阈值都要同一组数字，而这些数字的算法一旦散落在各处就会各算一套（"我的 p95 和你的 p95 差 3 ms"）。`LinkQuality` 是一个**纯计算**的观测器，不碰 loop、不发包、不启线程：

```cpp
uvpp::LinkQuality quality;
quality.AddRttSample(rtt_nanos);
quality.ObserveSequence(seq);          // 缺口计 missing，滞后计 reordered
quality.OnPacketSent(payload);         // 也收 OnPacketReceived / OnPacketLost /
quality.OnRetransmit();                // OnFecRecovered / OnFecFailed
const auto snapshot = quality.Snapshot();   // 挂在 1 s 的指标定时器上
```

`Snapshot()` 给出的字段：RTT 的 last/min/mean/p50/p95/p99/max、jitter、`packets_sent/received/lost/missing/reordered`、`loss_ratio`（显式丢包）、`inferred_loss_ratio`（序号缺口）、`bytes_sent/received`、`goodput_bps`、`retransmits`/`fec_recovered`/`fec_failed`。

四个决定：

- **百分位用定长环 + nearest-rank，不做 t-digest**。256 个 `uint64` 拷贝一遍加三次 `nth_element` 是微秒级，可以放心在指标定时器里调；t-digest 的合并误差在"p99 决定要不要降码率"这种场景里是负价值。
- **jitter 用 RFC 3550 的 `J += (|D| - J) / 16`**，与 RTP 的 `jitter` 字段同一定义，抓包工具算出来的数能直接对上。
- **丢包给两个口径**：显式（传输层知道哪个包没了）和推断（序号缺口）。两者都要，因为 FEC 场景下"包丢了但被恢复"既不该计入推断丢包，也要在 `fec_recovered` 里留痕。
- **goodput 是最近 1 秒的滑动窗口，不是累计平均**。累计平均在链路中途变化时永远滞后；环里放的是"当前窗口内的字节数"，窗口长度 = `buckets × bucket_nanos`，`Snapshot` 只读不推。

## 令牌桶：`uvpp/rate_limit.h`

```cpp
uvpp::TokenBucket bucket(/*rate=*/8.0 * 1024 * 1024, /*burst=*/256 * 1024);
if (bucket.TryTake(frame.size(), uvpp::MonotonicNanos())) {
  Send(frame);
} else {
  const std::uint64_t wait = bucket.NanosUntil(frame.size(), uvpp::MonotonicNanos());
  // wait == UINT64_MAX：这一帧比桶还大（或 rate 为 0），等多久都没用
  ArmTimerFor(wait);
}
```

三个决定：

- **时间从参数进来，不从时钟读**。`TryTake(n, now)` 的 `now` 是显式入参，所以限速决策是纯函数：测试不需要 sleep，重放一段抓包也能算出"当时该不该发"。
- **`NanosUntil` 而不是 `Wait`**。库不该替你睡；返回"还差多少纳秒"让调用方决定是挂定时器、降码率还是丢帧，这一层选择权留在应用。
- **时间倒退不铸币**。`now` 比上次小（两个 shaper 共用一个时间读数、或者调用方传错了）时按 0 处理，不会因为一次时基错误凭空多出一桶令牌。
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

**逃生口**：libuv 没包但 OS 有的能力（`setsockopt`、`ioctl`、`SO_REUSEPORT`、未来的 io_uring）都从这三个函数进入——`Fileno()` 拿描述符，`NativeSocket()` 拿套接字，`raw_handle()` 拿 `uv_handle_t*` 本身（把管道交给 `uv_spawn`、做 `uv_process_kill` 之类的原生调用）：

| 函数 | 返回 | 用来做什么 |
| --- | --- | --- |
| `Handle::Fileno(uv_os_fd_t*)` | `0` / 负错误码 | 任意有描述符的句柄；`uv_timer`/`uv_async` 会失败（Windows 是 `UV_EINVAL`，别只判 `UV_EBADF`） |
| `Tcp/Udp::NativeSocket(uv_os_sock_t*)` | `0` / 负错误码 | socket 专用：Windows 上 socket 是 `SOCKET`，不是 `HANDLE`，混用会在 `setsockopt` 里炸 |

配套的三个观测/调优接口，别和 uvpp 自己的缓冲搞混：`SetKernelSendBufferSize/SetKernelRecvBufferSize` 改的是**内核** `SO_SNDBUF/SO_RCVBUF`（`0` 表示回到系统默认，OS 可能翻倍），`Tcp::SetReadBufferSize` 改的是 uvpp 复用给 `uv_read_start` 的那块用户态缓冲，`WriteQueueSize()`（TCP/Pipe）与 `SendQueueSize()/SendQueueCount()`（UDP）是背压信号——持续增长就该自己限流。

## 日志与指标：`log.h`、`log_mmap.h`、`metrics.h`（v3.61–v3.64）

### P2 插件化外围能力（默认关闭）

四个独立插件均由编译开关控制，默认 OFF；关闭时源码与 PUBLIC 宏不启用，轻量构建不增加目标文件：

| 开关 | 宏 | 能力 |
| --- | --- | --- |
| `UVPP_DISCOVERY` | `UVPP_HAS_DISCOVERY` | `signaling::Discovery`（兼容别名 `transport::Discovery`）：`NodeProvider` 抽象（静态/回调/DNS），不可变节点快照、版本与 observer、失败保留旧值 |
| `UVPP_TAP` | `UVPP_HAS_TAP` | `tap::Tap` 流装饰器：默认关闭纯透传，确定性采样、字节预算截断、按 `ConnectionTag` 过滤 |
| `UVPP_SIGNAL_CHANNEL` | `UVPP_HAS_SIGNAL_CHANNEL` | `channel::StreamChannel`（4 字节大端长度前缀，可靠/复用）与 `channel::DatagramChannel`（UDP + 有界入站队列） |
| `UVPP_RPC` | `UVPP_HAS_RPC` | `rpc::Client`/`rpc::Server`：请求-响应、单向通知、超时与取消传播，可运行在 TCP 或 P2P `Mux` 流上 |

### 统一日志抽象与可选后端

> **v5.3.0 已实现**可定制日志模板、主流字段与多目的地（文本/JSON 格式器、预设模板、Console/File/Async/Multi/平台 Sink、trace/span/request 上下文、极简 `Setup/SetPattern/AddFile` 配置）。设计取舍与后续可选项见 [`docs/PLAN-LOG-TEMPLATE.md`](PLAN-LOG-TEMPLATE.md)。

`uvpp::log::Logger` 只依赖回调接口 `log::Sink`：`Record` 带级别、Unix 纳秒时间戳、线程 ID、tag 与消息；`Write()` 返回错误码，失败只计入 `stats()`，不影响业务。默认全局实例为 `log::Default()`（便捷函数 `log::Info/Warn/Error...`），可用 `MemorySink` 做测试，也可注入任意自定义 `Sink` 替换后端。核心不硬链任何日志库；日志写入失败不抛异常、不改变业务错误码。

```cpp
#include <uvpp/log.h>

uvpp::log::MemorySink sink;
uvpp::log::SetSink(&sink);
uvpp::log::SetLevel(uvpp::log::Level::kDebug);
uvpp::log::Info("boot", "service started");
```

可定制模板（v5.3.0，`<uvpp/observability/log.h>` + `log_format.h` + `log_sinks.h`，或模块伞头 `<uvpp/observability.h>`）：

```cpp
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_format.h>
#include <uvpp/observability/log_sinks.h>

// 一行启用控制台详细预设（也可 kDefault/kConsole/kGlog/kLog4j/kJson/kOtelJson）
uvpp::log::Setup(uvpp::log::Preset::kConsoleDetail, uvpp::log::Level::kInfo);
// 一行换模板：时间戳、级别、文件:行号、trace/span、KV 与消息
uvpp::log::SetPattern(
    "{timestamp:rfc3339ms} [{level:<5}] [{tag}] [{caller}] "
    "[{trace_id}/{span_id}] [{request_id}] {message}");
// 一行加文件目的地（平铺配额布局：单文件 1 MiB、每 module×process 配额 3 MiB、旧文件压缩归档）
uvpp::log::FileSink::Options file;
file.module = "app";
file.file_bytes = 1u << 20;
file.quota_bytes = 3u << 20;
uvpp::log::AddFile("logs", file);
uvpp::log::AddConsole({.level = uvpp::log::Level::kWarn});

// 使用上下文（作用域退出自动恢复；SpanScope 同时更新 trace::Current）
uvpp::log::ContextScope ctx{uvpp::log::LogContext{.request_id = "req-7", .service_name = "node"}};
uvpp::log::ScopedField tenant("tenant", "acme");
uvpp::trace::SpanScope span(trace_id, span_id);

uvpp::log::Info("net.kcp", "conv migrated");  // 自动带出上下文字段与源码位置
```

#### 易用性速查（v5.102.0）：不改性能的前提下尽量少写代码

```cpp
// 1) 结构化字段：无需手写 FieldValue{key/kind/text/i64...}
uvpp::log::Info("net", "dial failed", uvpp::log::Field("host", host),
                uvpp::log::Field("port", port), uvpp::log::Field("ok", false));
UVPP_LOG_WARN("net", "retry", uvpp::log::Field("attempt", 3));

// 2) printf 风格：编译期检查格式串；级别关闭时不执行格式化，参数不被求值
UVPP_LOGF_INFO("order", "id=%lld amount=%.2f", order_id, amount);

// 3) 流式写法：内联缓冲，适合拼接多个标量
UVPP_LOG_STREAM_INFO("http") << "status=" << status << " bytes=" << bytes;

// 4) 高频循环降噪：每个调用点只打一次 / 每 N 条打一条
UVPP_LOG_ONCE_WARN("boot", "fallback mode", uvpp::log::Field("mode", mode));
UVPP_LOG_EVERY_N_INFO(1000, "net", "tick", uvpp::log::Field("seq", seq));

// 5) 提前判断级别（可带 tag，一并考虑 Sink/模块路由过滤）、刷出缓冲
if (uvpp::log::Enabled(uvpp::log::Level::kDebug)) { /* 昂贵调试信息 */ }
if (uvpp::log::Enabled(uvpp::log::Level::kDebug, "net.kcp")) { /* 仅当该模块会被接收时 */ }
uvpp::log::Flush();
```

- **编译期裁剪**：在包含 `log.h` 前定义 `#define UVPP_LOG_COMPILE_LEVEL 2`（0=TRACE…5=FATAL），低于该级别的
  `UVPP_LOG_*` / `UVPP_LOGF_*` / `UVPP_LOG_ONCE_*` / `UVPP_LOG_EVERY_N_*` 被常量折叠成 0，生成代码为零；
  流式 `UVPP_LOG_STREAM_*` 会变成不活跃对象，跳过拼装与写入（链式 `<<` 参数仍遵循 C++ 流求值语义）。
- **运行时懒求值**：`UVPP_LOG_*` / `UVPP_LOGF_*` / `ONCE` / `EVERY_N` 与流式 `LogMessage` 先判断
  `Logger::Enabled(level, tag)`（同时检查 Logger 级别、Sink 自身级别、tag 前缀与 RouterSink 模块规则/兜底最低级别）；
  被过滤时字段表达式与格式参数不会求值（仍保留 `stats().filtered` 计数）。流式 `<<` 的参数按 C++ 流语义先求值，
  只跳过拼装与写入。`Fatal` 成功写入后自动 `Flush()`；被过滤的 Fatal 不写也不 Flush。
- **热路径**：宏捕获 `SourceLocation` 不影响 `message_only` 模板的 `FileSink`/`ConsoleSink` 快速路径；
  直接 API、宏、字段重载走同一套无锁 TLS WAL 快路径。`Field` 不堆分配（仅在下一次同步 `Sink::Write` 期间被引用）。
  非 `message_only` 的 `FileSink` 默认文本/JSON 模板也在 `Logger` 内直接格式化进 WAL；默认文本模板还可通过
  `Formatter::FormatDefaultFast` 跳过完整 `Record` 构造，目标容量不足或存在活动 trace 时安全回落通用路径；
  `RouterSink` 按只读快照匹配后直接分发到快速 `FileSink`/`ConsoleSink`，并按
  `(impl, 快照, 进程名, tag 长度, tag 哈希)` 缓存上次命中的规则下标，命中后仍做一次模块/进程校验兜底；
  分发到文件路由时直接复用同一套无锁写入函数（`detail::FastFileFormatAt`），不再经过 `SpinMutex` 与 WAL 头发布。
  带 `LogContext`/`ContextScope` 的记录在没有活动 trace、也没有上下文字段时同样复用 thread_local `Record`
  （只覆盖 `request_id`/`node_id`/`service`/`env`/`host`/`logger_name`），默认文本模板还会经
  `FastFileFormatAt` 的 `FastContextRefs` 走无锁入口；JSON 记录在这一情形下仍走 `FileSink::Write`
  （实测更快，见 `docs/LOG-BENCHMARK.md`）。
  `TextFormatter` 对无宽度/精度/颜色修饰的字段直写输出缓冲，`std::tm` 与默认时间戳前缀按秒缓存；`JsonFormatter`
  把 `level`+`severity_number` 合成静态常量块，`pid`/`process`/`tid`、`tag`/`logger` 与空 `attributes` 按线程缓存的
  恒定文本一次写入，时间戳直写主缓冲，并对连续普通 ASCII 片段先做 8 字节字级预筛（只会在命中窗口退化为逐字节，
  不会漏转义）。`Writer::AppendInt/AppendUInt` 用两位十进制查表倒填；`UVPP_LOGF_*` 常见
  `%s/%d/%u/%x/%o/%c/%%` 走无 locale 的整数快路径，其余格式自动回退 `vsnprintf`；流式 `LogMessage` 的浮点/指针使用 `to_chars`。

- **字段**：`{timestamp}`（`rfc3339/ms/us/ns`、`unix*`、strftime 风格与 `%3f/%6f/%9f/%z`）、
  `{level}`/`{level_short}`/`{severity_number}`、`{tag}`/`{logger}`、`{caller}`/`{file}`/`{line}`/`{function}`、
  `{tid}`/`{pid}`/`{process}`/`{coroutine}`、`{trace_id}`/`{span_id}`/`{parent_span_id}`/`{request_id}`/`{node_id}`、
  `{service}`/`{env}`/`{host}`、`{error}`/`{error:name}`、`{message}`、`{kv}`/自定义字段；支持
  对齐/宽度/大小写/截断/默认值 `-` 等格式参数。
- **格式器**：`TextFormatter`（模板预编译、TTY 自动颜色、可选换行转义）与 `JsonFormatter`
  （单行 NDJSON、UTF-8 校验、敏感键脱敏 `***`、`otel_fields` 对齐 OpenTelemetry 字段）。
  `JsonFormatterOptions::lean`（默认 `false`，`FileSink::Options::json_lean` / `ConsoleSink::Options::json_lean` 直通）
  开启后省略同进程/同日志器恒定的 `pid`/`tid`/`process`/`logger` 与 `attributes` 内重复的 `process`/`logger`，
  其余字段与转义、脱敏、UTF-8 语义完全不变；200k×32B 基准中 JSON 完整写入由约 74.6 ms 降到约 54.4 ms（-27%）。
  单进程服务用它可以省掉每条记录里四段恒定文本，跨进程聚合场景或需要进程身份时应保持默认关闭。
  再往下一档是四个独立裁剪开关 `omit_empty_attributes`（空 `attributes` 不输出）、`drop_deployment`
  （省 `service`/`env`/`host`）、`drop_caller`（省 `file`/`line`/`function`）、`drop_severity_number`
  （省数字级别），以及 `attributes_dedup`（`attributes` 只留调用方 `fields`，不再重复外层已输出的
  `tag`/`process`/`logger`/`service`/`env`/`host`/`request_id`/`node_id`）。`minimal = true` 是一次性打开
  `lean`、上述五项与 `short_keys` 的预设（**会覆盖**同名开关的显式取值），得到最小可变字段集；此档在无
  attributes 时走“缓存前缀 + message + 结尾”三段整行路径，与逐字段路径逐字节等价。
  `short_keys = true`（`minimal` 隐含，7.24.9 起）把恒定出现的外层键压成单字母、时间戳改 ISO 8601 basic：

  | 长键 | 短键 | 形态 |
  |---|---|---|
  | `timestamp` | `t` | `20270102T030405.678Z`（UTC）或 `20270102T030405.678+0800` |
  | `level` | `l` | 单字母 `T`/`D`/`I`/`W`/`E`/`F` |
  | `tag` | `g` | 原样（转义规则不变） |
  | `message` | `m` | 原样 |
  | `attributes` | `a` | 原样（空且有 `omit_empty_attributes` 时仍整体省略） |
  | `logger` | `lg` | 非 `lean` 时才出现 |

  可选字段（`trace_id`/`span_id`/`request_id`/`node_id`/`error`/`coroutine` 等）保持可读原名——它们不是
  每条都出现，压缩收益小、排障成本高。典型 32 B 正文 + 7 B tag 的记录：121 B → 94 B（**-22%**）。基准（200k×32B，真实上下文含 caller
  与部署字段）：JSON 149.1 ms → `minimal` 50.1 ms（-66%）；无外部上下文时 69.3 ms → 31.0 ms。
  注意这些开关只作用于普通 JSON 字段集；`otel_fields` 模式仍按 OTel 字段集（`severity_text`/`body`/`attributes`）
  输出，只受 `lean`（省略 `attributes` 内重复的 `process`/`logger`）影响。
- **目的地（仅两种）**：
  - `ConsoleSink`：平台控制台输出。`ConsoleTarget::kAuto`（默认）在 Android 用 logcat、iOS 用 os_log，Windows/Linux/macOS 及 `stream_override` 用标准输出/错误流；TTY 自动颜色，每行自动补换行并刷新。
  - `FileSink`：唯一的落盘目的地，**只采用平铺配额布局**，所有日志文件直接写入一个目录（无子目录）：
    `<directory>/<module>.<process>.<yyyymmdd>.<seq>.log`。写路径先格式化并追加到 mmap 环形 WAL，后台线程按 `flush_interval`（默认 500ms）刷入归档文本；环满时同步刷盘腾空间后重试，**不丢弃任何一行**；进程崩溃后下次 `FileSink::Create` 自动校验并恢复 WAL 中未刷帧。`sync_flush=true` 时额外 `msync` 覆盖掉电/OS 崩溃。`zero_copy=true`（或 `flush_each/sync_flush`）改用 direct mmap 直接写最终 `.log`，省去隐藏 WAL 的二次 `pwrite` 拷贝；格式化输出在容量足够时直接格式化进 WAL/最终文件 mmap，不再经过临时缓冲二次拷贝。`WriteBatch(span<const Record>)` 按条写入并走同一套无损路径；`Flush()` 排空后台压缩队列（必要时由调用线程直接完成排队/在途归档任务）。
  - 自定义 `ByteSink` + `LoggerOptions` 仍可直接接入 `Logger::Configure`，但不再提供 `AsyncSink`/`MultiSink`/`CallbackSink`/独立平台 Sink/MmapSink。
- **平铺配额**：`file_bytes`（默认 1 MiB）写满后切换下一序号（`.2.log`、`.3.log`……），跨本地日期重新从当日序号递增；`quota_bytes`（默认 3 MiB）按每个 module×process 独立统计活跃 `.log`，超限从最旧文件回收。`compress_old=true`（默认）按 `archive_format` 压缩为 `.log.zip`（默认）或 `.log.gz`，`max_archives` 限制保留归档数（0=不限）；`compress_old=false` 直接删除。`async_compress=true`（默认）后台异步压缩，`Flush()` 等待队列排空。mmap 文件为输出目录下隐藏文件 `.<module>.<process>.mmap`（`cache_dir` 可覆盖目录）。
- **热路径**：`Logger::Log` 缓存进程号（POSIX 下 fork 子进程自动失效重取）；写入/失败计数按每线程统计槽累加（各核只写自己那条缓存行，多线程写同一 `Logger` 不再互相争用），`stats()` 汇总该 `Logger` 的全部槽、`ResetStats()` 一并归零；`FileSink::Write` 格式化后直接写 mmap 环形 WAL，后台批量刷入平铺归档；默认文本/JSON 模板在 `Logger::LogWithFieldsAt` 内通过每线程热缓存无锁直写 WAL，仅在容量边界或失败时回落加锁路径；带 `LogContext` 或活动 trace 的记录复用线程局部 `Record`（span/parent/trace id 渲染进栈缓冲，不分配字符串），只有调用点自带结构化字段时才逐行构造。
- **协程上下文安全（v5.107.0）**：`LogContext` / `ContextScope` / `ScopedField` 通过 `TaskPromiseBase` 的协程上下文钩子在每次 `co_await` 挂起时把线程本地上下文栈保存进协程 promise，恢复时换回，并在协程结束清理 TLS；多个协程在同线程交错或跨线程迁移时上下文互不串扰，子 Task 继承创建点上下文。`ContextScope`/`ScopedField` 带令牌帧，取消销毁悬挂协程时不会误弹其他协程的上下文。

#### 按「进程 × 模块」路由（v5.80.0，`<uvpp/observability/log_route.h>`）

多进程 APP（主进程、长连接进程、推送进程……）里，进程维度用**跨重启稳定的进程名**（Android 风格：`main`、`worker`），不用 PID：

- `log::ContextScope` / `log::SetCurrentContext()`：切换上下文时会让内部上下文版本号递增；日志热路径按版本号判断六个上下文字符串（service/env/host/request_id/node_id/logger）是否还是同一份，同一份时不重复拷贝。因此同一个 `Request` 只付一次上下文拷贝成本；`CurrentContext()` 只返回 `const&`，也就是说通过公开 API 无法在不递增版本号的情况下改写上下文内容。
- 默认文本模板的内联渲染：当 formatter 是默认模板（`HasDefaultFastFormat()`）时，`FileSink` 的快路径在头文件内直接用 `detail::FastInlineDefaultText` 渲染，输出与 `TextFormatter::FormatDefaultFast` 逐字节一致（时区跟随 `Options::timezone`）；自定义 `pattern` 或 JSON formatter 不受影响。
- 快路径的配额预检：每线程 WAL 的"剩余空间是否够写这一条"按**上一条的实际写入长度**判断（首次按 `max_record_bytes`），渲染容量始终夹到真实剩余配额；`TextFormatter` 的 `max_output_bytes` 是软上限（击穿时按字符边界截断），所以快路径用 `w.ok()` 判定，一旦被截断就返回 `ENOBUFS` 并回落通用 `FileSink::Write`（由它轮转），保证不会落盘半行。
- 快路径与 trace 的关系：`FileSink` 且 formatter 是默认文本模板（`format_default_fast`）时，即使线程上有活动 trace，记录也直接格式化进每线程 WAL（该模板没有 trace/span 槽位，输出与无 trace 完全一致）；`ConsoleSink`/`RouterSink` 的快路径不带 trace 字段，有活动 trace 时回落通用路径；JSON 记录一律留在通用 `FileSink::Write`（实测大记录更快）。
- `log::SetClockSource(log::ClockSource::kCoarse | kPrecise)`：记录时间戳所用的时钟源（进程级、多线程安全、默认 `kCoarse`）。`kCoarse` 取内核粗粒度时钟（POSIX 上 `CLOCK_REALTIME_COARSE`，实测约 6 ns/次，精度为一个内核 tick ≈ 1 ms，与默认毫秒级时间戳输出匹配）；`kPrecise` 取 `std::chrono::system_clock`（约 20 ns/次，但未启用 vDSO 的虚拟化环境可达 1.2 µs/次）。`log::GetClockSource()` 读取当前值；切换只影响之后的记录。
- `log::SetProcessName("worker")`：进程启动早期调用一次（字符集 `[A-Za-z0-9._-]`，1..64；未设置默认 `"main"`）。`log::ProcessName()` 读取；每条 `Record::process_name` 自动带上，文本模板 `{process}`、JSON/OTel 字段 `"process"` 同步输出。
- `log::RouterSink`：按 `(process_name, tag 模块前缀)` **首匹配互斥**路由，命中规则直接写对应目的地并返回；都不命中交给 `Options::fallback`，没设兜底则丢弃并计入 `stats().unmatched`。规则在 `AddRule` 时整表快照原子替换，`Write` 热路径无锁。
- `log::OpenFileDestination(FileSink::Options)`：展开路径模板（`{process}`、`{pid}`、`{date}`、`{date:<strftime 格式>}`）、创建目录并返回统一 `FileSink`（自动启用 mmap WAL 与平铺配额布局）。
- `log::SetupProcessLogger(ProcessLoggerOptions)`：一步安装——设置进程名、按 `routes`（`RouteSpec{process, modules, module_name, file}`）与 `default_file` 创建统一 `FileSink` 并挂成 `RouterSink`；未命中记录写 `<directory>/<default_module>.<process>.<date>.<seq>.log`（`default_module` 为空则不设兜底）。`directory`/`module`/`process` 留空时分别继承 `ProcessLoggerOptions::directory`、`module_name`（或 `modules` 派生模块名）、当前进程名；规则表可多进程共用，`process` 非空且不等于本进程名的规则在安装时直接跳过。`handle.stats()` 线程安全返回 `ProcessLoggerStats{router, destinations}`，每个目的地含 `{process, module, FileSink::Stats}`；`handle.Flush()` 刷新所有 mmap WAL 与后台压缩队列。`RouteRule::min_level`（默认 `kTrace`）为规则级最低级别；`RouterSink::SetRuleLevel(index, level)` / `SetFallbackLevel(level)` 与 `handle.SetModuleLevel(module_name, level)` 可在运行期调整最低级别（不重建管线，过滤在格式化前生效；模块名不在本次路由目的地中返回 `UV_ENOENT`）。

```cpp
#include <uvpp/observability/log_route.h>

uvpp::log::ProcessLoggerOptions options;
options.process_name = "worker";                 // 本进程稳定名
options.directory = "logs";                      // 所有日志平铺在这一个目录，无子目录
options.default_file.flush_each = true;

uvpp::log::RouteSpec conn;                       // 长连接模块：a.b. 式平铺文件名
conn.modules = {"conn.", "net."};                // module 段自动取 "conn"
conn.file.file_bytes = 1u << 20;                 // 单文件 1 MiB
conn.file.quota_bytes = 3u << 20;                // 最多 3 个活跃 .log
conn.file.compress_old = true;                   // 最旧的 .log → .log.zip
options.routes.push_back(conn);

uvpp::log::RouteSpec live;                       // 其他模块可以有自己的配额
live.modules = {"live."};
live.file.file_bytes = 1u << 20;
live.file.quota_bytes = 4u << 20;
live.file.archive_format = uvpp::log::ArchiveFormat::kGzip;  // 旧文件 -> .log.gz
options.routes.push_back(live);

auto setup = uvpp::log::SetupProcessLogger(options);
uvpp::log::Info("conn.link", "dial ok");   // -> logs/conn.worker.20261229.1.log
uvpp::log::Info("live.room", "join");      // -> logs/live.worker.20261229.1.log
uvpp::log::Info("misc.boot", "up");        // -> logs/default.worker.20261229.1.log
```

落地要点：同一 `(process, module)` 在同一个 `directory` 下每个进程只能有一个该名字的实例；文件名里的 `module`/`process` 只允许 `[A-Za-z0-9._-]`（`.` 与 `ProcessName()` 的字符集一致）；`{pid}` 只留作排查字段，不用于需要跨重启稳定的文件名。

可运行示例见 `examples/observability/log_routing.cc`（`uvpp_example_log_routing`，v5.82.0 起展示平铺配额布局）。

### 轻量无依赖指标框架

`metrics::Registry` 在内存中预注册四类核心句柄，热路径只做原子操作：

| 类别 | 核心指标 |
| --- | --- |
| 连接 | `uvpp.connections.attempts/created/active/closed/failed/timeouts` |
| 传输 | 收发字节/包数、RTT/jitter 直方图、重传/丢包、队列深度 |
| 缓存 | 命中/未命中/淘汰/驻留字节 |
| 打洞 | STUN 请求、候选对成功/失败、检查耗时直方图、relay 降级 |

`Counter`/`Gauge`/`Histogram` 无锁原子累加；`Reporter` 按 `interval` 定时批量产出 `ReportBatch`（counter/histogram 差量、gauge 当前值），采样策略（`All`/`None`/`Probability`/`MaxKeys` 或自定义回调）完全由业务决定；库不内置网络发送，也不引入 OpenTelemetry/Prometheus。`UVPP_METRICS=OFF`（`UVPP_HAS_METRICS=0`）时所有句柄内联为空，热路径零开销。

```cpp
#include <uvpp/metrics.h>

uvpp::metrics::Registry registry;
auto* requests = registry.AddCounter("biz.requests");
requests->Inc();

uvpp::metrics::ReporterOptions options;
options.interval = std::chrono::seconds(5);
options.callback = [](const uvpp::metrics::ReportBatch& batch) {
  // 这里交给业务日志/消息队列/监控服务
};
auto reporter = uvpp::metrics::Reporter::Create(&registry, std::move(options));
if (reporter) (*reporter)->Start();
```

### 跨场景按 `tag` 观测：`transport::ScenarioMetrics`

`UVPP_TRANSPORT_METRICS=ON`（默认，宏 `UVPP_HAS_TRANSPORT_METRICS`）提供固定低基数的三场景观测。
指标只按固定枚举 `tag=unknown|client|p2p_peer|server_to_server` 分桶，快照仍保留每种传输类型细分：

| 维度 | 内容 |
| --- | --- |
| 连接 | attempts / opened / active / closed / failed / timeouts（由 `ConnectionManager` 事件或直接 API 更新） |
| 传输 | tx/rx bytes、tx/rx packets、RTT 直方图与均值、retransmits、packet_loss、重传率 `retransmits/tx_packets` |
| 打洞 | STUN 请求数、候选对成功/失败、check 耗时与均值、成功率、relay 降级 |
| 请求 | pending_requests（`PendingScope` 或 `AddPendingRequests`/`SetPendingRequests`） |

```cpp
#include <uvpp/metrics.h>
#include <uvpp/transport/metrics.h>

uvpp::metrics::Registry registry;
auto metrics = *uvpp::transport::ScenarioMetrics::Create({&registry});

uvpp::transport::NodeOptions options;
options.router.sink = metrics;      // 或 std::make_shared<ScenarioMetrics>()
options.manager.sink = metrics;
options.router.tag = uvpp::transport::ConnectionTag::kClient;

const auto snap = metrics->Snapshot();
const auto& s2s = snap.Tag(uvpp::transport::ConnectionTag::kServerToServer);
// s2s.connections_active / s2s.AverageRttMs() / s2s.RetransmitRate()
// s2s.HolePunchSuccessRate() / s2s.pending_requests
```

`ScenarioMetrics` 同时实现 `metrics::MetricSink`，因此可直接接在 `Router`/`Node` 的 `sink` 上消费
`transport.dial.*`/`transport.connection.*`/`transport.bytes_*` 事件；`ice::AgentOptions::metric_sink`
会让打洞事件带 `tag=p2p_peer,transport=p2p` 输出；`rpc::Options::metrics` 让 Client 在途与 Server
活动请求自动计入 pending。传入 `Registry*` 时同名指标以 `labels="tag=client"` 等注册，`Reporter`
按 `(name, labels)` 独立计算差量，可直接输出到业务采集端。关闭该开关时源文件不编译、不引入依赖。

示例：[`examples/pcdn/deploy_scenarios.cc`](../examples/pcdn/deploy_scenarios.cc)：同一进程内 client↔server、
p2p_peer、server↔server 三场景共用 `Node`/`ConnectionManager` 和 `ScenarioMetrics`，退出前输出各
tag 的 active/opened/closed/failed、RTT、重传率、打洞成功率、pending 与 sink mapped/unmapped。

### 与现有组件接线

- **`transport::Router`**：设置 `Router::Options::sink = std::make_shared<metrics::BridgeSink>(&registry)`，`BridgeSink` 把既有 `MetricSink` 字符串事件无锁映射到 `Registry` 预注册句柄；`RouterStream` 同时上报 `transport.bytes_written` 与 `bytes_read`。未知事件只累计 `BridgeSink::stats().unmapped`。
- **`piece::Cache`**：`CacheOptions::metrics = &registry.core()`，`Put/Find` 与淘汰/删除路径直接更新命中、未命中、淘汰、驻留字节。
- **`ice::Agent`**：`AgentOptions::metrics = &registry.core()`，连接性检查更新 STUN 请求、候选对成功/失败、检查耗时与 relay 降级计数；不改变原有 `ice::Stats`。
- **`transport::Node` / `ConnectionManager` / `rpc::`**：`options.router.sink`/`manager.sink` 可传 `std::shared_ptr<ScenarioMetrics>` 得到按 tag 的完整视图；`ice::AgentOptions::metric_sink` 与 `rpc::Options::metrics`（加 `tag`/`transport`）分别接入带标签打洞与 pending 请求指标。

`Registry` 必须比组件或 `BridgeSink` 活得久；`metrics` 字段默认 `nullptr`，不接线时无额外分配。完整设计见 `docs/DESIGN.md` §17.69–§17.72，新增测试覆盖真实 Router TCP 事件、真实分片缓存与双 Agent loopback ICE 连接。

## 统一 P2P 协商与信令通道（v4.06）

`UVPP_P2P_NEGOTIATION`（默认 ON）提供两块公共能力，均纯错误码、协程化、不引入新第三方依赖：

- **UVNP 协商消息层**（`uvpp/p2p_negotiate.h`）：`Offer/Answer/P2pSelect/Commit/Abort`
  与候选地址、能力集合的编解码（固定 20B 信封 + TLV、canonical transcript、长度/数量硬上限），
  `SelectionPolicy` + `SelectP2pPath` 做双方独立可复现的确定性选型（公网直连 TCP/TLS →
  QUIC → KCP → KCP+FEC；明文在 `require_secure`/公网默认策略下返回 `UV_EACCES`），
  `NegotiationMachine` 管理 Offer/Answer/Select/Commit 状态、重复/乱序/nonce、deadline 超时、
  Cancel/Abort。`UVPP_P2P_QUIC`/`UVPP_P2P_TCP` 控制对应适配器，`UVPP_KCP_FEC` 当前因 vendored
  ikcp 无内置 FEC 接口默认 OFF，打开会明确报错；`UVPP_P2P_NEGOTIATION=OFF` 时头文件为空壳、源文件不编译。
- **信令通道竞速**（`uvpp/signaling_transport.h`）：`TransportDialer::Dial(token)` 把
  `QUIC 密文` 与 `TCP/TLS 密文` 并发竞速（Happy Eyeballs，命中缓存时胜出类型错峰先发），
  先完成安全握手并取得可用 stream 者胜出，取消共享 `CancelSource` 并关闭败者；安全类错误
  （`UV_EPROTO`/`UV_EACCES`）立即终止整轮与重试，不换传输绕过；可达性失败按指数退避 + jitter
  重试；胜出类型按 `(server_id, endpoint, server_name, alpn)` 缓存 10min 作为下次粘性首选；
  `Keepalive` 记录活动统计、missed、超时原因与等待。

```cpp
#include <uvpp/uvpp.h>

uvpp::signaling::SignalingEndpoint endpoint;
endpoint.server_id = "signal-1";
endpoint.quic_endpoint = quic_addr;   // 可空：仅 TCP/TLS 可用时保留单候选
endpoint.tls_endpoint = tls_addr;
endpoint.server_name = "signal.example.com";
endpoint.tls_context = tls_ctx;

auto dialers = uvpp::signaling::TransportDialers::Default(&loop, policy);
auto dialer = uvpp::signaling::TransportDialer::Create(
    &loop, endpoint, policy, std::move(dialers));
if (dialer) {
  auto conn = co_await (*dialer)->Dial(cancel_token);
  if (conn) { /* conn->transport == kQuic / kTlsTcp，conn->stream 已安全握手 */ }
}
```

最新「PCDN-P2P 单 UDP 主套接字 + 统一公共头 + Protobuf 载荷（内置最小 wire、无 libprotobuf）+
Binder/Probe/size 上限 + 信令 ≤4KB + FEC 仅 KCP 内置」完整方案与 v4.07–v4.10 排期已写入
[`docs/PLAN-P2P-UNIFIED-NEGOTIATION.md`](PLAN-P2P-UNIFIED-NEGOTIATION.md)（§2.3、§10）；
v4.06 的 TLV 线格式保留为 v1 兼容，新 Protobuf 载荷以 `version=2` + `flags` 分派。

## 服务注册发现：`uvpp/registry.h`（v5.63.0，S1）

节点注册发现的最小可用形态：**注册即租约 + epoch 单调 + 过期是读时行为**。语义层
（`Core`）与介质层（`RegistryStore`）分离，内存实现与 Redis 实现共用同一套语义。

```cpp
#include <uvpp/registry.h>

using namespace std::chrono_literals;

// 单进程 / 测试
auto reg = uvpp::registry::CreateInMemoryRegistry().value();

// 生产：Redis 实现（需 -DUVPP_REDIS=ON）。租期 15s、心跳 5s 是默认值
auto reg = uvpp::registry::CreateRedisRegistry(redis_client).value();

uvpp::registry::NodeInfo info;
info.node_id = "sig-1";                       // ≤ 64，禁控制字符与 '='
info.roles = uvpp::registry::NodeRole::kSignaling | uvpp::registry::NodeRole::kStun;
info.public_endpoint = uvpp::Endpoint::FromString("203.0.113.7:8443", 0);
info.internal_endpoint = uvpp::Endpoint::FromString("10.0.0.7:8443", 0);
info.zone = "z1";
info.load.max_connections = 5000;

co_await reg->Register(info);                  // → lease_epoch（重复注册 = 换代次）
co_await reg->Heartbeat("sig-1", epoch, info.load);   // 旧 epoch → UV_EPERM
co_await reg->ListByRole(uvpp::registry::NodeRole::kSignaling);

// 订阅：回调在释放内部锁之后调用，因此回调里可以安全地 Get()/Unsubscribe()
auto sub = reg->Subscribe([](const uvpp::registry::RegistryEvent& ev) { /* ... */ });
```

`LeaseManager` 把"注册 → 周期心跳 → 排空 → 注销"打包成一个可取消的循环：

```cpp
uvpp::CancelSource cancel(&loop);
auto lease = uvpp::registry::LeaseManager::Create(reg, info).value();
UVPP_GO(&loop, lease->Run(cancel.Token()));      // 循环心跳，直到 cancel.Cancel()

// 让 signaling::Discovery 用上注册中心：按角色过滤，且与别的消费者互不干扰
auto provider = uvpp::registry::RegistryNodeProvider::Create(reg);
```

| 行为 | 口径 |
| --- | --- |
| 注册 | `Register()` 返回本次 `lease_epoch`；同 `node_id` 再注册 epoch 加一，旧 epoch 立刻失效 |
| 续租 | `Heartbeat()` 必须带当前 epoch；不符 `UV_EPERM`，记录缺失/过期 `UV_ENOENT` |
| 过期 | 读时判定（`Get/List` 自己过滤）；`RunMaintenance()` 只补 `kExpired` 事件与回收残留 |
| 注销 | `Deregister()` 成功清 nodes 集合与各角色集合；epoch 不符 `UV_EPERM` |
| 事件 | `kRegistered/kUpdated/kDraining/kStopping/kDeregistered/kExpired`，带单调 `event_seq` |
| 编码 | 行式 `k=v`；未知字段整条拒（`DecodeRecord` → `UV_EINVAL`） |
| 上限 | 订阅满 `UV_ENOSPC`；列表超 `max_list_nodes` 截断并打点 |

Redis 键（默认前缀 `uvpp:registry`）：`reg...` 形态见 `docs/PLAN-PCDN-SERVICES.md` §4.1；
`PlanPut()/PlanErase()` 是纯函数，可在无 Redis 环境断言 argv 形状，`RedisCommandExecutor`
端口让 Redis 路径也能用假实现测。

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

## 多 loop 与 SO_REUSEPORT：`uvpp/loop_pool.h`

一个 `uv_loop_t` 只能被一个线程驱动，所以"用满所有核"的唯一办法就是多个 loop。`LoopPool` 只做分配与寻址，不做事后调度：

```cpp
#include <uvpp/uvpp.h>

uvpp::LoopPool::Options options;
options.workers = 4;              // 0 = hardware_concurrency()
options.metrics_idle_time = true; // 想读 Metrics() 就打开
int rc = 0;
auto pool = uvpp::LoopPool::Create(options, &rc);
rc = pool->Start();               // 4 个线程，4 个 loop

// 每个 worker 一监听：同一个端口、内核分发、句柄不跨 loop
std::shared_ptr<uvpp::TcpListener> listeners[4];
uvpp::SessionSet sessions[4];
uvpp::Endpoint bound;
for (std::size_t i = 0; i < pool->size(); ++i) {
  auto socket = pool->MakeOn<uvpp::Tcp>(i, pool->At(i), &rc);
  pool->RunInLoopSync(i, [&]() {
    // POSIX: 内核按 4 元组哈希把新连接分到各 socket；Windows 没有 SO_REUSEPORT，
    // 这里会失败，退回"单 loop 接收"即可（代码路径一样，只是只有 0 号 worker）
    if (socket->Bind(bound.valid() ? bound : uvpp::Endpoint::AnyIpv4(8080),
                     UV_TCP_REUSEPORT) != 0) { /* fallback */ return; }
    bound = socket->Local();
    if (socket->Listen(128) != 0) { return; }
    listeners[i] = uvpp::TcpListener::Create(socket);
    UVPP_GO(pool->At(i), uvpp::Serve(listeners[i], sessions[i], Handler));
  });
}

// 观测：每个 worker 各自计数，汇总就是整机
for (const auto& m : pool->Metrics()) {
  // m.loop_count / m.events / m.events_waiting / m.idle_time_ns
}
```

四条设计取舍：

- **不做工作窃取，也不搬连接**。libuv 句柄属于创建它的 loop，`uv_tcp_t` 跨 loop 迁移不是"没实现"而是不存在；真需要那种模型，正确答案是"接收线程把 fd 传给 worker 再 `uv_tcp_open`"，那是另一种架构，不该伪装成一个池的属性。
- **内核分发优于用户态分发**。`SO_REUSEPORT` 让每个 worker 拥有自己的监听 socket：没有惊群、没有中央 accept 队列、没有跨线程唤醒，worker 之间**零共享**，所以也没有锁。代价是连接落在哪个 worker 由 4 元组哈希决定，不能挑。
- **`Metrics` 是观测而不是调度输入**。`loop_count`/`events` 涨而 `idle_time_ns` 不涨，说明这个 loop 被单个长回调拖住（不是被内核拖住）；这是先看指标再改结构的那种指标，拿它做负载均衡只会引入抖动。
- **`IsRunning()` 报的是"池子起来了"，不是"此刻每个 loop 都在 `uv_run()` 里"**。后者依赖线程调度，启动后立刻查询必然时真时假。

## 生命周期

- 句柄用 `std::shared_ptr` 持有。**最后一个引用析构 = 请求关闭**，不需要手动 `uv_close`；`Close()` 只是提前关闭的手段，幂等。
- 关闭是异步的，但内存安全：每次 `Close()` 之后 libuv 还要跑一次 close 回调，uvpp 内部的引用计数保证那块内存活到那一刻（见 DESIGN 里的 `HandleCore` 协议）。
- `CloseAndWait(timeout)` 阻塞到关闭真正完成；在 loop 线程内调用会退化为异步关闭并返回 `false`（否则会自锁）。
- 在 loop 线程上析构句柄会**立即**关闭，之后不会再收到该句柄的任何回调。
- `~Loop` 只关闭并解绑 **uvpp 自己拥有的**句柄（内部维护注册表，不用 `uv_walk`：loop 被第三方共享时，别人的 `uv_handle_t::data` 是任意值，强转成 uvpp 的内部结构会崩），不执行队列里残余的任务（它们捕获的栈变量可能已经失效），然后在有界预算内 drain 掉 close 回调。
- 拆除时**仍然挂起的协程帧会被 `destroy()`**（不是 `resume()`：此时句柄正在关闭，跑用户代码比丢弃更危险），它们的 `defer` 块照常执行；`Loop::LiveCoroutines()` 可以在关停前查还有多少个。

## 配置中心：`uvpp/config.h`（v5.65.0，S2）

**PG 权威、Redis 投影、revision 定版本**。语义层 `ConfigService` 只依赖 `ConfigStore`
端口，内存实现与 PG 实现共用同一套语义；Redis 只是加速层，投影失败不影响正确性。

```cpp
#include <uvpp/config.h>

auto cfg = uvpp::config::CreateInMemoryConfig().value();   // 单进程 / 测试

uvpp::config::ConfigEntry entry;
entry.ns  = "signaling";
entry.key = "router.max_sessions";
entry.doc = R"({"v":4096})";                               // 不透明文本，通常 JSON
entry.schema_ver = 1;

auto rev = co_await cfg->Publish("signaling", std::span(&entry, 1), {});  // → revision
auto one = co_await cfg->Get("signaling", "router.max_sessions");         // optional<ConfigEntry>
auto all = co_await cfg->Fetch("signaling", /*since=*/0, /*limit=*/1000); // vector<ConfigEntry>

// 订阅：只拿到 revision 与键名，值自己回查（避免乱序覆盖）
auto id = cfg->Subscribe("signaling", [&](const uvpp::config::ConfigEvent& event) {
  for (const auto& key : event.changed_keys) {
    auto fresh = co_await cfg->Get(event.ns, key);
  }
});

// 灰度：按 node / zone / role 覆盖（特异性 4 > 2 > 1）
uvpp::config::ConfigOverride override;
override.entry.ns = "signaling";
override.entry.key = "router.max_sessions";
override.entry.doc = R"({"v":512})";
override.selector.zones = {"z1"};
co_await cfg->PutOverride(override);

uvpp::config::NodeIdentity me{"node-7", "z1", "signaling"};
auto effective = co_await cfg->Snapshot("signaling", me);   // 基线 + 覆盖解析后的全集

// 回滚：把 r1 的内容作为**新 revision** 重发（指针不回退）
auto rolled_back = co_await cfg->Rollback("signaling", /*to_revision=*/1, "bad rollout");
```

生产形态（需要 `UVPP_POSTGRES=ON`，投影需要 `UVPP_REDIS=ON`）：

```cpp
auto cfg = uvpp::config::CreatePostgresConfig(pool).value();
cfg = uvpp::config::AttachRedisCache(
          cfg, uvpp::config::MakeRedisCacheExecutor(redis_client),
          uvpp::config::ConfigOptions{.key_prefix = "uvpp:config"}).value();
```

| 方法 | 返回 | 行为口径 |
| --- | --- | --- |
| `Publish(ns, entries, opts)` | `uint64_t` revision | 空批次 / 重复键 / 超长一律报错；一次发布 = 一个 revision，原子 |
| `Delete(ns, keys, opts)` | `uint64_t` revision | 删除也占一个 revision，写 tombstone（历史可重放） |
| `Rollback(ns, to, note)` | `uint64_t` revision | 读旧版本全集 → 作为新 revision 重发；未知 revision → `UV_ENOENT` |
| `CurrentRevision(ns)` | `uint64_t` | 从未发布过的 ns 返回 0，不是错误 |
| `Fetch(ns, since, limit)` | `vector<ConfigEntry>` | 只回 `revision > since` 的键，同键取最新；`limit == 0` → `UV_EINVAL` |
| `Get(ns, key)` | `optional<ConfigEntry>` | 不存在是 `nullopt`；键被删除后也是 `nullopt` |
| `Snapshot(ns, who)` | `vector<ConfigEntry>` | 基线 + 覆盖，按 `NodeIdentity` 解析 |
| `PutOverride / RemoveOverride` | `Result<void>` | 删除不存在的覆盖 → `UV_ENOENT` |
| `Subscribe / Unsubscribe` | `SubscriptionId` / `Result<void>` | 事件锁外分发；未知 id → `UV_ENOENT`；超过 `max_subscribers` → `UV_ENOSPC` |
| `Stats()` | `ConfigStats` | `publishes / rollbacks / fetches / subscribers / rejected` |

Redis 键（前缀默认 `uvpp:config`）：

| 键 | 类型 | 值 |
| --- | --- | --- |
| `cfg:rev:{ns}` | STRING | 当前 revision（不过期，作为投影判据） |
| `cfg:doc:{ns}:{key}` | STRING | `"<revision> <schema_ver>\n<doc>"`，TTL 10 min |
| `cfg:chan:{ns}` | PUB/SUB | `rev <revision> <k1,k2\|->` |

**投影落后于 `cfg:rev` 的文档视为未命中**并回源；投影读写失败只降级（下次回源），
不改变 `Publish` 的返回值。PG 侧表结构见
[`docs/sql/0002_pcdn_services.sql`](sql/0002_pcdn_services.sql)。

## 资源索引：`uvpp/pcdn/resource/index_service.h`（v5.68.0，S3）

`pcdn::resource::IndexService`：节点 announce 自己有哪块 → 查询方按文件/块要候选节点 →
服务端打分、截断、签票据。**PG（或内存）权威，Redis 投影，租约读时生效**。

```cpp
#include <uvpp/pcdn.h>

// 单进程 / 测试：内存权威 + 内存投影
auto svc = uvpp::pcdn::resource::CreateInMemoryIndex().value();

uvpp::pcdn::resource::AnnounceRequest announce;
announce.node_id = "node-a";
announce.file_id_sha256 = file_digest;
announce.total_size = total_size;                 // 块数 = BlockLayout::Count(total_size)
announce.blocks.push_back({/*block_id=*/0, block_sha256, uvpp::pcdn::resource::BlockHashAlgo::kSha256,
                           /*block_length=*/uvpp::pcdn::resource::kBlockSize, /*frames=*/{}});
announce.lease_expire_unix_ms = 0;                // 0 = 用 options.default_lease_ms（60 s）
announce.now_unix_ms = now_ms;
auto res = co_await svc->Announce(announce);
// res->accepted / res->rejected[]（逐块拒因）/ res->lease_expire_unix_ms / res->projected

uvpp::pcdn::resource::LookupRequest lookup;
lookup.file_id_sha256 = file_digest;
lookup.block_ids = {0, 1};                        // 空 = 文件全部块
lookup.need = 3;                                  // 每块最多回几个候选（候选池 ≤ need*3）
lookup.zone = "xa";
lookup.rtts.push_back({"node-a", 12000});         // query.h 的 RttHint
lookup.client_id = "client-9";
lookup.now_unix_ms = now_ms;
auto hit = co_await svc->Lookup(lookup);
// hit->blocks[i].schedulable / .nodes（≤ need，已打分排序）
// hit->cache_hit / negative_hit / ticket / ticket_expire_at
```

生产形态（权威需 `UVPP_POSTGRES=ON`，投影需 `UVPP_REDIS=ON`）：

```cpp
auto store = std::make_shared<uvpp::pcdn::resource::PgIndexStore>(pg_pool);
auto cache = uvpp::pcdn::resource::RedisIndexCache::Create(
                 std::make_shared<uvpp::pcdn::resource::ClientIndexRedisExecutor>(redis_client),
                 uvpp::pcdn::resource::IndexOptions{.key_prefix = "uvpp:index"}).value();

uvpp::pcdn::resource::IndexServiceDeps deps;
deps.store = store;
deps.cache = cache;                                  // 可空：没有投影就每次回源
deps.node_lease = my_registry_lease_port;            // 可空：不校验注册租约
deps.signer = my_ticket_signer;                      // 可空：不签票据
auto svc = uvpp::pcdn::resource::CreateIndexService(std::move(deps)).value();
```

| 方法 | 返回 | 行为口径 |
| --- | --- | --- |
| `Announce(req)` | `AnnounceResult` | `UV_EINVAL`（空 node_id / 空摘要 / `total_size=0` / 显式租约已过期）；`UV_EMSGSIZE`（> 512 块）；`UV_EPERM`（`NodeLeasePort` 说不在租）；逐块拒因回在 `rejected[]`，其余块照常入库 |
| `Withdraw(req)` | 删除行数 | `block_ids` 空 = 撤该节点在该文件的全部副本；投影尽力删除（失败只计 `cache_failures`） |
| `Lookup(req)` | `LookupResult` | 负缓存 → 投影（逐块验租约，任一块拿不到在租候选则整单回源）→ 权威 → 回填投影；权威没有该文件 → `UV_ENOENT`；`block_ids` 超 `max_lookup_blocks` → `UV_EMSGSIZE` |
| `SweepExpiredLeases(node, now, batch)` | 清理条数 | 只清投影（`lease:{node}` 过期成员 + 对应 `b:{group}` 成员）；无投影层返回 0 |
| `Repair(sample_size, now)` | `RepairReport` | 抽样比对投影与权威；不一致整份重投影；`divergent*1000 > sampled*threshold_permille` 置 `threshold_exceeded`；无投影层 → `UV_EINVAL` |
| `Stats()` | `IndexStats` | `announces/withholds/blocks_accepted/blocks_rejected/lookups/lookup_hits/lookup_misses/negative_hits/backfills/sweeps/cache_failures/repairs` |

常量与打分（纯函数，单测可直接断言）：

| 项 | 值 |
| --- | --- |
| `kMaxBlocksPerAnnounce` | 512 |
| `kCandidateFactor` | 3（候选池 = `need * 3`；`IndexOptions::candidate_factor` 只能调小不能调大） |
| `kMissCacheTtlMs` / `kFileIndexTtlMaxMs` / `kRepairThresholdPermille` / `kMaxLookupBlocks` | 1000 / 300000 / 1 / 1024 |
| `BlockHashAlgo` | `kSha256=1`、`kBlake3=2`（白名单，其余整块拒） |
| `BlockGroupHex(file, block)` | `XXH64("<64 位小写 hex file>.<block_id>")` 的 16 位小写 hex（与 `block::GroupOf(bid)` 同算法） |
| `ScoreCandidate` | `Σ bucket*w`：rtt `max(0,(500ms-rtt)/500)`、load `1000-min(load,1000)`、zone 同区 1000、heat/priority `min(x,1000)`；权重默认 `rtt4/load2/zone3/heat1/priority2` |
| `RankCandidates` | score 降 → priority 降 → rtt 升（未知最后）→ load 升 → node_id 升（稳定终判） |

Redis 键（前缀 `IndexOptions::key_prefix`，默认 `uvpp:index`）：

| 键 | 类型 | 内容 |
| --- | --- | --- |
| `<p>:b:{group}` | SET | 块的副本节点集 |
| `<p>:bf:{file_hex}` | HASH | `block_id → group`（`PEXPIRE`，TTL = min(剩余租约, 5 min)） |
| `<p>:lease:{node_id}` | ZSET | member `<file_hex>.<block_id>`，score = 到期 ms |
| `<p>:miss:{file_hex}` | STRING | 负缓存（`PX` 1 s） |

**不加 `{file}` hash tag**：`b:{group}` 被所有文件共用，加 tag 会把同一副本集撕成多份；
批量一律逐 key pipeline。租约永远读时判断（`ZSCORE > now`），Redis 里的分数可能比权威新
也可能旧。PG 侧表见 [`docs/sql/0002_pcdn_services.sql`](sql/0002_pcdn_services.sql)。

## 浏览器端信令：WSS 接入（`uvpp/signaling/signaling_wss.h`，v5.69.0，S6b）

原生客户端（SDK/节点）的信令建连仍是 QUIC / TLS-TCP 竞争（`TransportDialer`，见上节）。
浏览器打不了 QUIC 也开不了裸 TLS-TCP，只能开 WebSocket；`signaling::WssGateway` 让同一个
`signaling::Server` 多出一个 `wss://host/ws` 入口，Upgrade 后的连接注入同一会话层：

```cpp
#include <uvpp/uvpp.h>   // 需要 UVPP_HTTP=ON 且 UVPP_TRANSPORT_ADAPTERS=ON

uvpp::signaling::WssOptions wss;
wss.bind = uvpp::Endpoint::AnyIpv4(443);
wss.tls = server_tls_context;                      // wss://；空 = 明文 ws://（内网/测试）
wss.path = "/ws";
wss.subprotocol = "uvpp-signal";                   // 101 之前强制校验并原样回
wss.allowed_origins = {"https://app.example"};     // 空 = 不限制（生产必须配）
auto gateway = uvpp::signaling::WssGateway::Create(loop, wss, signal_server).value();
UVPP_GO(loop, gateway->Serve());
// 浏览器：new WebSocket("wss://host/ws", "uvpp-signal")，
// 每条信令帧作为一条 binary 消息收发（就是 EncodeFrame 的字节）。
```

| 接口 | 行为 |
| --- | --- |
| `WssGateway::Create(loop, WssOptions, target)` | 绑端口、建 `http::Server`（`tls` / `websocket_options.subprotocols={subprotocol}` / `allowed_origins` / `max_message_bytes` / `on_reject`），注册 `OnWebSocket(path)`；`UV_EINVAL`（空 loop/target、非法 bind、path 不以 `/` 开头、空 subprotocol/max_message_bytes） |
| `Serve(token)` / `Shutdown(grace)` / `Close()` | 转发到底层 `http::Server`；`Shutdown(grace<0)` 用 `WssOptions::shutdown_grace` |
| `local_endpoint()` / `options()` / `stats()` | `WssGatewayStats{accepted, active, closed, upgrade_failed_origin, upgrade_failed_subprotocol, upgrade_failed_handshake}` |
| `Server::ServeStream(stream)` | 接管一条已完成 TLS 的外部字节流（跳过 `ServerOptions::tls`）跑完整信令会话，结束返回；计入 `stats().accepted`，`Shutdown()` 同样发 `bye`，宽限期到后被强关；须在 Server 的 loop 线程调用 |
| `TransportKind::kTlsWs = 3` | 会话种类标记（浏览器 WSS）；不参与原生客户端竞争 |

WebSocket 侧新增（`uvpp/web/websocket.h`）：

| 接口 | 行为 |
| --- | --- |
| `ws::Options::subprotocols` | 服务端接受列表；`ws::Accept` 按客户端 `Sec-WebSocket-Protocol` 顺序选第一个精确命中的回在 101；非空且无命中 → 400 `UV_EPROTO`（`subprotocol not offered`） |
| `ws::Options::on_reject(reason)` | 服务端在拒绝的 4xx 写出之前回调，`reason` 与响应体同文案 |
| `ws::Connection::subprotocol()` | 协商出的子协议（空 = 未协商） |
| `ws::HandshakeOptions::require_subprotocol` | 默认 false；true（浏览器语义）时 101 未回执 `subprotocol` 即 `UV_EPROTO`；回了别的值恒为 `UV_EPROTO` |

## 热度汇聚：`uvpp/pcdn/resource/heat_aggregate.h`（v5.71.0，S4）

节点每 5 s 上报一次"看了哪些块/文件、看了几次、走了多少字节"的增量；服务端按
`(node_id, epoch, seq)` 幂等去重后暂存，单写者按分片滚动三个半衰窗口（60 s / 300 s / 3600 s），
投影 TopN 给索引打分与部署规划读，每 5 分钟把 TopN 快照 + 桶内字节落 PG。

```cpp
#include <uvpp/uvpp.h>   // 或 <uvpp/pcdn.h>

namespace heat = uvpp::pcdn::heat;

// 内存实现（测试 / 单进程）：直接拿到 Aggregator
auto agg = heat::CreateInMemoryHeatAggregator().value();

// 生产：Redis 暂存（UVPP_HAS_REDIS）+ PG 落库（UVPP_HAS_POSTGRES）
auto staging = heat::RedisHeatStaging::Create(executor).value();
auto rollup = std::make_shared<heat::PgHeatRollup>(pool);
heat::AggregatorDeps deps;
deps.staging = staging;
deps.rollup = rollup;
auto agg = heat::CreateHeatAggregator(std::move(deps)).value();

// 1) 上报（每节点 5 s 一次，seq 单调递增；重复上报返回 duplicate=true）
heat::HeatReport report;
report.node_id = "node-a";
report.epoch = 1;                      // 节点每次重启 +1，旧 epoch 的去重键自然过期
report.seq = 42;
report.deltas.push_back({heat::HeatKey::Piece(group, index), 10, 64 * 1024});
report.deltas.push_back({heat::HeatKey::File(file_sha256_digest), 1, 0});
auto r = co_await agg->Report(report);   // r.value().duplicate / accepted

// 2) 滚动（单写者定时调，例如每 10 s 一次；分片锁拿不到就跳过该分片）
auto rolled = co_await agg->Roll(now_unix_ms);

// 3) TopN（跨分片合并，按 score 降序、同分键文本升序）
auto top = co_await agg->Top(100);
```

| 类型 / 函数 | 说明 |
| --- | --- |
| `HeatKey` | `{kind, group, index, file_id_sha256}`；`HeatKey::Piece(group, index)`（`group` 是 `block::GroupOf(bid)` 的 16 位值）或 `HeatKey::File(digest)`；两种 kind 之外不新增第三种。`EncodeHeatKey` / `ParseHeatKey` 用规范文本 `p:<16 位小写 hex>:<十进制 index>` / `f:<64 位小写 hex>`，反解严格（非法 `UV_EINVAL`） |
| `HeatWindow` | `k60s / k300s / k3600s`；`WindowName` → `"60s"/"300s"/"3600s"`，`WindowHalfLifeMs` → 60000/300000/3600000；`DecayScore(score, ticks)` = `ticks >= 63 ? 0 : score >> ticks`；`ShardOf(key_text, shard_count)` = FNV-1a64 % count |
| 常量 | `kScoreScale = 1000`（1 hit = 1000 分整数定点）、`kDefaultShardCount = 16`、`kDedupTtlMs = 300000`、`kStagingTtlMs = 600000`、`kLockTtlMs = 10000`、`kTopProjectIntervalMs = 60000`、`kRollupPeriodMs = 300000`、`kDefaultTopNPerShard = 2000`、`kDefaultMaxDeltasPerReport = 4096` |
| `HeatReport` / `ReportResult` | `Report(report)`：空 `node_id` 或某 delta `hits==0 && bytes==0` → `UV_EINVAL`；`deltas.size() > max_deltas_per_report` → `UV_EMSGSIZE`；重复 `(node, epoch, seq)` → `duplicate=true, accepted=0`；任一分片暂存失败回滚去重键并返回错误（可重试） |
| `Roll(now_unix_ms)` → `RollResult` | 逐分片拿锁后：z3600 tick → z300 tick（流出量进 z3600）→ z60 tick（流出量进 z300）→ 排空暂存进 z60（`hits*1000`）+ 桶字节累计 → TopN 投影（`top_project_interval_ms`）→ PG 落库（`rollup_period_ms`）→ 写回时钟；拿不到锁的分片计 `shards_locked_out`，返回成功。结果里的 `shards_rolled / ticks_* / drained_deltas / rollup_rows` 都是本次跨分片合计 |
| `Top(limit)` → `vector<TopEntry>` | 逐分片读 `top:{s}` 投影（`HeatTopKey`），合并排序后截断；`limit=0` 不截断 |
| `AggregatorStats` | `reports / duplicates / deltas_accepted / roll_calls / top_projects / rollup_flushes / rollup_rows / stage_failures` |
| `AggregatorOptions` | `shard_count(16) / dedup_ttl_ms / staging_ttl_ms / lock_ttl_ms / max_deltas_per_report / top_project_interval_ms / rollup_period_ms / top_n_per_shard / key_prefix("uvpp:heat") / lock_prefix("lock:heat")`；`Validate()` 校验分片数、各项 TTL/间隔非 0、前缀非空、`top_n_per_shard >= 1` |
| 端口 | `HeatStaging`（16 个虚方法：去重、暂存、窗口、元数据、TopN、桶字节、分片锁）与 `HeatRollupStore`（`WriteBucket / TopAt / History`）；`MemoryHeatStaging` / `MemoryHeatRollup` 是进程内实现（带 `ScoreOf / StagedCount / IsLocked / rows / Clear` 测试辅助） |

Redis 实现 `RedisHeatStaging`（`heat_redis_staging.h`，`UVPP_HAS_REDIS`）键计划：

| 键（`<p>` = `key_prefix`，`<lp>` = `lock_prefix`，`<s>` = 分片号） | 类型 | 命令 / TTL |
| --- | --- | --- |
| `<p>:dedup:{node_id}:{epoch}` | SET | `SADD seq` + `PEXPIRE dedup_ttl_ms`；`MarkReport` 以 `SADD` 返回 1 为新上报；`UnmarkReport` = `SREM` |
| `<p>:in:{s}:{key}` / `<p>:ink:{s}` | HASH / SET | `HINCRBY hits / bytes` + `PEXPIRE staging_ttl_ms` + `SADD ink`；`Drain` = `SMEMBERS ink` → pipeline `HGETALL` + `DEL` → `DEL ink` |
| `<p>:z:{60s|300s|3600s}:{s}` | ZSET | `ZRANGE ... WITHSCORES` / `ZINCRBY` / `ZADD` / `ZREM`（分数为整数定点） |
| `<p>:meta:{s}` | HASH | 字段 `t60 / t300 / t3600 / top / rollup`（ms）；`HGETALL` / `HSET` |
| `<p>:top:{s}` | ZSET | `SetTop` = `DEL` + `ZADD`；`GetTop` = `ZRANGE 0 -1 WITHSCORES` |
| `<p>:bkt:{s}` | HASH | 当前 5 分钟桶的 key → bytes 累计；`HINCRBY` / `HGETALL` + `DEL` |
| `<lp>:{s}` | STRING | `SET 1 NX PX lock_ttl_ms`（`TryLock`）/ `DEL`（`Unlock`） |

PG 实现 `PgHeatRollup`（`heat_pg_rollup.h`，`UVPP_HAS_POSTGRES`）：表 `heat_rollup(bucket_ts, kind,
key, score, bytes, updated_at, pk(bucket_ts, kind, key))`，`kind` 为 1(piece)/2(file)；
`WriteBucket` 一个桶一个事务逐行 upsert（`ON CONFLICT DO UPDATE SET score, bytes, updated_at`；
空 rows 不发 SQL；出错回滚）；`TopAt(bucket_ts_ms, kind, limit)` 按 `score DESC, key ASC` 读；
`History(kind, key_text, from_ms, to_ms)` 闭区间按桶升序读。语义层与 Redis/PG 实现的取舍理由见
[`docs/DESIGN.md`](DESIGN.md)「S4 落地」与 [`docs/PLAN-PCDN-SERVICES.md`](PLAN-PCDN-SERVICES.md) §3.4 落地记录。

## 部署任务规划与下发：`uvpp/pcdn/resource/planner.h` + `uvpp/pcdn/deploy_dispatcher.h`（v5.75.0，S5）

把热度 TopN 候选块 + 现有副本 + 节点画像变成可下发的 `DeployTask`（纯函数规划），再由
`Dispatcher` 走 push / pull 双通道下发到节点，带租约、续租、重派与死信。

```cpp
#include <uvpp/uvpp.h>   // 或 <uvpp/pcdn.h>

namespace resource = uvpp::pcdn::resource;
namespace deploy = uvpp::pcdn::deploy;

// 1) 规划（纯函数，无 IO）
resource::PlanInput in;
in.now_unix_ms = now_ms;
in.round = 7;                                   // 规划轮次，进 task_id
in.redundancy = 2;                              // 目标副本数 R
in.candidates = {{group, score}, ...};          // 来自 heat::Aggregator::Top()
in.replicas = {{group, "node-a"}, ...};         // 现有副本（PG block_replica）
in.nodes = {{.node_id="node-a", .zone="xa", ...}, ...};
resource::PlanResult planned = resource::Plan(in);
for (const resource::DeployTask& t : planned.tasks) { /* t.task_id 同轮同 id */ }

// 2) 下发（内存实现用于测试；生产用 PgTaskStore + RedisTaskQueue + 信令 push 通道）
auto store = std::make_shared<deploy::MemoryTaskStore>();
auto queue = std::make_shared<deploy::MemoryTaskQueue>();
deploy::DispatcherDeps deps; deps.store = store; deps.queue = queue;
auto dispatcher = deploy::Dispatcher::Create(std::move(deps)).value();

auto out = co_await dispatcher->Dispatch(task, now_ms);   // created / pushed / state
auto ack = co_await dispatcher->Ack(task.task_id, now_ms); // 续租 → running
auto st  = co_await dispatcher->Complete(task.task_id, true, "ok", now_ms);
auto sw  = co_await dispatcher->Sweep(now_ms);            // 过期 / 租约失效重派 / 死信
auto got = co_await dispatcher->Pull("node-a", now_ms);   // 节点离线时走 pull 队列
```

| 类型 / 函数 | 说明 |
| --- | --- |
| `PlanCandidate` / `PlanReplica` / `PlanNode` | 候选块 `{group, score}`（`score` 为定点热度分，1 hit = 1000）；现有副本 `{group, node_id}`；节点 `{node_id, zone, online, can_serve, inflight_tasks, max_tasks, load, rtt_ms, priority, capacity_blocks, used_blocks}`（`max_tasks=0` 用 `PlanInput::max_tasks_per_node`；`rtt_ms=0` 未知排最后；`capacity_blocks=0` 不限） |
| `PlanInput` | `candidates / replicas / nodes / redundancy(2, 0 当 1) / round / now_unix_ms / max_tasks_per_node(4, 0 不限) / cross_zone_percent(30) / deadline_ms(600000) / max_tasks(0 不限)` |
| `DeployTask` | `{task_id, group, target_node, source_nodes[], priority(0..1000), deadline_unix_ms}` |
| `PlanTaskId(group, target_node, round)` | `XXH64("<group>:<target_node>:<round>")` 的 16 位小写 hex |
| `Plan(input)` → `PlanResult` | `tasks` + `PlanStats{candidates, duplicate_groups, already_satisfied, no_eligible_node, tasks}`。候选 `score` 降序 / `group` 升序、同 group 去重取最高分；已有副本 ≥ R 跳过、本轮最多补到 R；目标节点先同 zone 后全场，按「inflight+本轮已派 少 → load 升 → priority 降 → rtt 升（未知最后）→ node_id 升」；`source_nodes` 同 zone 在前、跨 zone ≤ `floor(S*pct/(100-pct))`；`priority = min(score/1000, 1000)`；`deadline = now + deadline_ms` |
| `DispatchState` | `kPending(0) / kDispatched(1) / kRunning(2) / kDone(3) / kFailed(4) / kExpired(5)`；`StateName`、`IsTerminal`、`operator<<` |
| `TaskRecord` | `{task_id, group, target_node, source_nodes[], priority, deadline_unix_ms, state, attempts, lease_misses, detail, created_unix_ms, updated_unix_ms}` |
| `TaskStore` / `MemoryTaskStore` | 端口：`Insert`（false = 已存在）/ `Get` / `Save` / `AppendEvent(task_id, kind, detail_json, ts_ms)` / `DeadLetter(task_id, reason, ts_ms)` / `ListActive(limit)`（dispatched/running，按 priority 降序、created 升序）；内存实现的 `records / events / dead_letters` 公开可查 |
| `TaskQueue` / `MemoryTaskQueue` | 端口：`PushPull(node, task_id, ttl_ms)` / `PopPull(node)` / `TryLease(task_id, ttl_ms, now)` / `RenewLease(task_id, ttl_ms, now)` / `LeaseAlive(task_id, now)` / `ReleaseLease(task_id)`；内存实现的 `pull_lists / lease_expire_ms` 公开可查 |
| `TaskPushChannel` | `Push(const DeployTask&) -> Task<Result<bool>>`：true = 已投在线会话；false / 错误 = 退回 pull 队列 |
| `DispatcherOptions` | `lease_ttl_ms(60000) / max_attempts(3) / max_lease_misses(3) / pull_ttl_ms(600000) / sweep_batch(256)`；`Validate()` |
| `Dispatcher` | `Create(Deps)`；`Dispatch(task, now)` → `DispatchOutcome{created, pushed, state}`（幂等：同 task_id 只返回现有状态）；`Ack(id, now)` → true 续租成功进 running / false 续租失败（记 miss，达上限当场重派或死信）；`Complete(id, ok, detail, now)` → 新状态（终态再调 `UV_EPERM`，缺失 `UV_ENOENT`）；`Sweep(now)` → `SweepResult{scanned, expired, lease_misses, requeued, dead_lettered}`；`Pull(node, now)` → `optional<DeployTask>`；`Stats()` → `DispatcherStats` |
| `EncodeTaskSpec` / `DecodeTaskSpec` + `PgTaskStore` | `task_pg_store.h`（`UVPP_HAS_POSTGRES`）：`PgTaskStore(pool)` 实现 `TaskStore`；`spec` jsonb 固定形状 `{"source_nodes":[...]}`，坏输入解码 `UV_EPROTO`；`Insert` 走 `ON CONFLICT (task_id) DO NOTHING`（affected_rows>0 → true）；`Save` 的 0 行 → `UV_ENOENT`；每条 SQL 一个事务 |

Redis 实现 `RedisTaskQueue`（`task_redis_queue.h`，`UVPP_HAS_REDIS`）：

| 键（`<p>` = `key_prefix`，默认 `task`） | 类型 | 命令 / TTL |
| --- | --- | --- |
| `<p>:pull:{node_id}` | LIST | `PushPull` = pipeline `LPUSH task_id` + `PEXPIRE pull_ttl_ms` + `LTRIM 0 255`；`PopPull` = `RPOP`（nil → nullopt）。FIFO：LPUSH 入、RPOP 出 |
| `<p>:lease:{task_id}` | STRING | `TryLease` = `SET 1 NX PX ttl`；`RenewLease` = `SET 1 XX PX ttl`（键没了 → false）；`LeaseAlive` = `EXISTS`；`ReleaseLease` = `DEL` |

PG 表（`docs/sql/0002_pcdn_services.sql` S5 段落）：`task(task_id pk, target_node, group_hash,
spec JSONB, state SMALLINT, priority, deadline, attempts, lease_misses, detail, created_at,
updated_at)` + `(state, deadline)` 与活跃部分索引；`task_event(task_id, ts, kind, detail JSONB,
pk(task_id, ts, kind))`（`ON CONFLICT DO NOTHING`）；`task_dead_letter(task_id pk, reason,
moved_at)`（upsert）。语义层与 Redis/PG 实现的取舍理由见 [`docs/DESIGN.md`](DESIGN.md)
「S5 落地」与 [`docs/PLAN-PCDN-SERVICES.md`](PLAN-PCDN-SERVICES.md) §3.5 落地记录。

### 信令服务集群化：`uvpp/signaling/signaling_cluster.h`（v5.77.0，S6）

把 `signaling::ClusterRouter` 接到集群基础设施：Redis 路由表、跨节点消息总线、共享离线队列、
容量准入与优雅排空。

```cpp
#include <uvpp/uvpp.h>   // 或 <uvpp/signaling/signaling_cluster.h>

using namespace uvpp::signaling;

ClusterKeys keys;                       // 默认前缀 "sig"
// sig:route:{client} = node_id（TTL 60 s）；sig:bus:{node}；sig:offline:{client}（200 条/15 min）
auto routing = RedisRoutingStore::Create(redis_client, keys);          // 或 MemoryRoutingStore
auto offline = RedisOfflineStore::Create(redis_client, keys);          // 或 MemoryOfflineStore

// 节点装配：Server 的 deps.routing / deps.offline 与 ClusterRouter 共享同一份存储
ServerDependencies deps;
deps.routing = routing;
deps.offline = offline;
// auto server = Server::Create(loop, options, deps).value();
// ClusterOptions co; co.node = "node-a"; co.routing = routing;
// auto router = ClusterRouter::Create(co, server).value();
// chain->Add(router);

// 跨节点总线：发布侧 = PeerLink，订阅侧 = ClusterBusInbox
auto bus = std::make_shared<MemoryBus>();                              // 生产用 Redis PUBLISH + Subscriber
auto link = RedisBusLink::Create(executor, "node-b", keys).value();    // PUBLISH sig:bus:node-b
router->AttachPeer(link);
auto inbox = ClusterBusInbox::Create(bus, "node-a", router).value();  // 解码后注入本节点

// 容量准入与排空（SIGTERM：摘注册 → 重定向 → 等 in-flight 归零）
std::string target = SelectAdmissionTarget({"node-a", conns, capacity}, candidates);
DrainOptions d; d.redirect_to = "node-b"; d.on_deregister = [] { /* registry.Erase */ };
auto report = co_await ClusterDrainer::Drain(*server, d);             // DrainReport
```

| 类型 / 函数 | 说明 |
| --- | --- |
| `ClusterKeys` | `prefix`（默认 `"sig"`）；`Route(client)` = `sig:route:{hex}`、`Bus(node)` = `sig:bus:{node}`、`Offline(client)` = `sig:offline:{hex}`、`Session(session)` = `sig:sess:{hex}`（`Remove(session)` 清理索引） |
| 常量 | `kClusterRouteTtl(60s)` / `kClusterRouteRefresh(20s)` / `kClusterOfflineLimit(200)` / `kClusterOfflineTtl(15min)` / `kClusterDrainTimeout(10s)` |
| `ClusterBus` / `MemoryBus` | `Publish(node, payload)`（无订阅者 = 成功）、`Subscribe(node, Deliver)`（每 node 一个回调，重复覆盖）、`Unsubscribe(node)`；内存版 `subscribed()` / `subscriber_count()` |
| `MemoryBusLink` | 实现 `PeerLink`：`Send(frame)` → `EncodeFrame` 后 `Publish(node, 字节)`；`max_frame_bytes = kDefaultMaxMessageBytes` |
| `ClusterBusInbox` | `Create(bus, node, router)` 订阅 `node` 频道；payload 必须恰好一帧，`ClusterRouter::Handle(nullptr, frame)` 注入；`received()` / `malformed()` / `injected()` / `attached()` |
| `OfflineStore`（`signaling.h`） | 端口：`Push(client, frame)` / `Replay(client, limit)` / `Clear(client)`；`kSharedOfflineLimit = 200` |
| `MemoryOfflineStore(limit=200, ttl=15min)` | 超限丢最旧、按入队时间 TTL 过滤；`Size(client)` 返回未过期条数 |
| `ServerDependencies::offline` | 非空时：无活会话的可靠帧（`Deliver` / `DeliverFrame` / `DeliverReply`）落共享队列并返回 `Delivery::kQueued`；握手成功后按 seq（`SeqAfter`）有界重放并 `Clear`。空 = 原节点内离线队列不变 |
| `Status::kSessionMoved` | `4009`，`ToString` = `"session_moved"`：路由表是提示不是权威，对端节点无此会话时按它重查/重连 |
| `Server::Clients()` | 当前在线且已握手的 `ClientId` 列表（排空/运维枚举） |
| `RedisCommandExecutor` / `ClientRedisExecutor` | 极窄命令执行端口（`Execute(Command) -> Task<Result<Reply>>`）；生产实现借 `store::redis::Client` 池连接 |
| `RedisRoutingStore` | `Create(executor/client, keys)`：`Upsert` = `SET route node PX ttl`（+ `SET sess client PX ttl`）、`Lookup` = `GET`（nil → `UV_ENOENT`）、`Touch` = `PEXPIRE`（0 → `UV_ENOENT`）、`Remove(session)` = `GET sess` → `DEL route sess`（无索引也成功）；空 node → `UV_EINVAL`；Redis error → `UV_EIO` |
| `RedisOfflineStore` | `Create(executor/client, keys, limit=200, ttl=15min)`：`Push` = `RPUSH` + `LTRIM -N -1` + `PEXPIRE`；`Replay` = `LRANGE 0 N-1`（坏条目跳过）；`Clear` = `DEL` |
| `RedisBusLink` | `Create(executor, target_node, keys)`：`Send` = `PUBLISH sig:bus:{target} <frame bytes>`；`max_frame_bytes = kDefaultMaxMessageBytes` |
| `RunBusSubscriber` | 订阅泵：`Subscriber::Next` 循环，`kMessage` 交给 `Deliver`，其它帧跳过；断线/取消返回错误 |
| `NodeCapacity` / `SelectAdmissionTarget` | 本节点未满或 `capacity=0` 返回空串；否则返回利用率最低且未满的候选节点，无候选返回空串 |
| `DrainOptions` / `DrainReport` | `redirect_to` / `pick_target(client)` / `on_deregister` / `timeout(10s)` / `poll(50ms)` → `{deregistered, redirected, failed, remaining, timed_out}` |
| `ClusterDrainer::Drain(server, options)` | 摘注册 → 逐个 `Server::Migrate(client, target)`（`policy{reconnect_to}` + `bye{kMigrate}`，`UV_ENOENT` 不算失败）→ 轮询等 `session_count()==0` 或超时 |

取舍与验收边界见 [`docs/DESIGN.md`](DESIGN.md)「S6 落地」与
[`docs/PLAN-PCDN-SERVICES.md`](PLAN-PCDN-SERVICES.md) §3.6 落地记录。

## 控制面统一协议层：`uvpp/proto.h`（可选，`UVPP_PROTOBUF=ON`）

一套 schema 树 `proto/uvpp/v1/*.proto`、单一包 `uvpp.v1`，所有 PCDN 后端服务与信令控制面共用；由 `protoc` 生成 protobuf-lite（`optimize_for = LITE_RUNTIME`）C++ 代码并随库编译。公共头 `include/uvpp/proto/envelope.h` 直接 `#include <uvpp/v1/envelope.pb.h>`，安装时生成头落在 `include/uvpp/v1/`；伞头是 `<uvpp/proto.h>`，`<uvpp/uvpp.h>` 在 `UVPP_HAS_PROTOBUF=1` 时也纳入。默认 `UVPP_PROTOBUF=OFF`：不找 protobuf/protoc、不编任何源，库照常全量构建与测试。设计见 [`docs/PLAN-PROTOBUF.md`](PLAN-PROTOBUF.md)。

```bash
# 打开统一协议层：默认从 third_party/protobuf submodule 树内构建 libprotobuf-lite + protoc（21.12）
cmake -S . -B build -DUVPP_PROTOBUF=ON
# 交叉编译（Android/iOS 等）：树内只编目标库，protoc 用宿主机可执行文件
cmake -S . -B build -DUVPP_PROTOBUF=ON -DUVPP_PROTOC_EXECUTABLE=/usr/bin/protoc
# 强制用系统 Protobuf（find_package(Protobuf)，-DProtobuf_* 前缀仍可用）
cmake -S . -B build -DUVPP_PROTOBUF=ON -DUVPP_PROTOBUF_PROVIDER=system \
  -DProtobuf_INCLUDE_DIR=/usr/include \
  -DProtobuf_LITE_LIBRARY=/usr/lib/x86_64-linux-gnu/libprotobuf-lite.a \
  -DProtobuf_PROTOC_EXECUTABLE=/usr/bin/protoc
```

### 两级嵌套信封

| 消息 | 字段 | 作用 |
| --- | --- | --- |
| `v1::Envelope` | `header = 1`（`EnvelopeHeader`）、`payload = 2`（bytes） | L1 路由 / 可靠性 / 追踪：`wire_version`、`module`、`msg_type`、`request_id`、`trace_id`、`flags`、`status`、`seq`、`timestamp_ms`、`payload_encoding` |
| `v1::ModulePacket` | `header = 1`（`ModuleHeader`）、`payload = 2`（bytes） | L2 模块 / 租户 / 幂等：`module`、`tenant_id`、`msg_name`、`seq`、`client_msg_id`、`version`、`ext`（`map<string,string>`） |
| `v1::Module` | 0–9：`UNSPECIFIED`、`REGISTRY`、`CONFIG`、`INDEX`、`HEAT`、`DEPLOY`、`SIGNALING`、`STUN`、`RPC`、`NODE` | 目标模块。字段号与枚举值冻结：`scripts/ci/check_proto_frozen.py` 对照 `proto/lock/*.lock` 检查，只许增不许改 |
| `v1::Empty` / `v1::Error` / `v1::Digest` / `v1::Endpoint` | 见 `proto/uvpp/v1/common.proto` | 各模块共用的小消息（空体 / 业务错误 `{code,message,retry_after_ms}` / SHA-256 / 端点） |

### API（`namespace uvpp::proto`）

| 接口 | 说明 |
| --- | --- |
| `kWireVersion = 1`、`kPayloadEncodingProtobuf = 0` | 当前协议层版本 / 唯一允许的 payload 编码 |
| `kMaxEnvelopeBytes = 4 MiB`、`kMaxNestingDepth = 8` | 单帧硬上限 / protobuf 嵌套上限 |
| `kMaxTraceIdBytes = 64`、`kMaxTenantIdBytes = 64`、`kMaxMsgNameBytes = 128`、`kMaxClientMsgIdBytes = 128`、`kMaxExtEntries = 256`、`kMaxExtKeyBytes = 64`、`kMaxExtValueBytes = 256` | 字段级上限，编解码两侧统一执行 |
| `envelope_flags::{kAckRequired=0x01, kResponse=0x02, kReliable=0x04, kControl=0x08}` | `EnvelopeHeader.flags` 位定义 |
| `Validate(const v1::EnvelopeHeader&)` | `wire_version != 1` / `payload_encoding != 0` / 未知 `module` → `UV_ENOTSUP`；`MODULE_UNSPECIFIED` / `msg_type == 0` → `UV_EINVAL`；`trace_id` 超长 → `UV_EMSGSIZE` |
| `Validate(const v1::ModuleHeader&)` | 未知 `module` → `UV_ENOTSUP`；`MODULE_UNSPECIFIED` / 空 `msg_name` → `UV_EINVAL`；超长字符串 / `ext` 超条数或超长 → `UV_EMSGSIZE` |
| `Encode(const v1::Envelope&)`、`EncodeModulePacket(const v1::ModulePacket&)` | 先 `Validate` 再序列化；整帧 > 4 MiB → `UV_EMSGSIZE` |
| `Decode(span \| string_view)`、`DecodeModulePacket(...)` | 先查大小上限（`UV_EMSGSIZE`）→ `CodedInputStream` 限 4 MiB / 递归 8 层 → 坏字节或未消费整包 `UV_EPROTO` → 头部校验；未知字段由 protobuf-lite 保留并在再编码时原样写回 |
| `MessageRegistry::Register<Msg>(module, msg_type, name)` | 启动期登记 protobuf-lite 消息类型（`Msg` 派生 `google::protobuf::MessageLite`）；重复槽 / `msg_type == 0` / 空名 / 非法或 `UNSPECIFIED` 模块 / 超长名 → `false` |
| `MessageRegistry::Contains / Name / size` | 查询已登记槽位（`msg_type` 按模块作用域，从 1 起、退役不复用） |
| `MessageRegistry::Decode(module, msg_type, payload)` | 未登记 → `UV_ENOTSUP`；payload > 4 MiB → `UV_EMSGSIZE`；坏字节 → `UV_EPROTO`；成功返回 `shared_ptr<MessageLite>` |

失败一律 fail closed，不按猜测解码；不抛异常，全部 `Result<T>`。用例见 `tests/unit/proto/test_proto_envelope.cc`（仅 `UVPP_PROTOBUF=ON` 时编入 `uvpp_tests`）。

### 值编码：registry / config（P2，`UVPP_WIRE_PROTOBUF`，默认 ON）

控制面两个服务的 Redis 值从文本换成 `uvpp.v1` 消息。开关 `UVPP_WIRE_PROTOBUF` 默认 ON，
`UVPP_PROTOBUF=OFF` 时强制 OFF（configure 会打 STATUS），产生 `UVPP_HAS_WIRE_PROTOBUF=1/0`；
OFF 时下面两组接口整体不存在，`PlanPut()`/`RedisStore::Get()`/`RedisConfigCache` 回到 v5.78.0 的文本编码。

**registry**（`include/uvpp/registry/wire_proto.h`）— HASH 里的 `v2` 字段：

```text
HSET uvpp:registry:node:<node_id> v2 <v1::NodeRecord>
```

| 接口 | 说明 |
| --- | --- |
| `kRecordProtoField = "v2"`、`kRecordProtoMaxBytes = 16 KiB` | HASH 字段名 / 单条上限 |
| `registry::EncodeRecordProto(const NodeRecord&)` | 角色位掩码按位序展开为 `repeated NodeRole`；`Endpoint` 拆成 `host`+`port`（IPv6 不带方括号）；缺 `node_id`、`public_endpoint` 非法 → `UV_EINVAL`；超 16 KiB → `UV_EMSGSIZE` |
| `registry::DecodeRecordProto(span \| string_view)` | 坏字节/截断/未消费整包 → `UV_EPROTO`；缺 `node_id` 或 `public_endpoint` → `UV_EINVAL`；未知角色/状态枚举 → `UV_ENOTSUP`；空 `internal_endpoint` 回落为 `public_endpoint` |
| `registry::DecodeStoredRecordFields(span<const string_view>)` | 5.92.0 起 Redis 读侧唯一入口：HGETALL 扁平 field/value 序列 → `optional<NodeRecord>`。空序列 → `nullopt`；奇数长度 → `UV_EPROTO`；**有字段无 `v2`（未迁移旧行）→ `UV_EPROTO`**；有 `v2` 按 `DecodeRecordProto` 解码 |

写入**单写 `v2`**（5.88.0 起）：`PlanPut()` 的 `HSET` 只有 key + `v2` 一项；编码失败时写空 `v2` 占位（读回 `UV_EINVAL`）。
`RedisStore::Get()` 5.92.0 起只调 `DecodeStoredRecordFields()`，旧 `k=v` 回落已删除。

**config**（`include/uvpp/config/wire_proto.h`）— STRING 值带一字节前缀：

```text
SET uvpp:config:doc:<ns>:<key> <0x00 || v1::ConfigCacheValue> PX <ttl>
```

| 接口 | 说明 |
| --- | --- |
| `kProtoValuePrefix = '\x00'` | 新编码标记（旧文本值必以十进制数字开头，不会撞） |
| `config::EncodeCacheValueProto(entry, current_revision)` | `ns`/`key`/`doc` 超过 `kMaxNamespaceLength`/`kMaxKeyLength`/`kMaxDocBytes` → `UV_EMSGSIZE` |
| `config::DecodeCacheValueProto(ns, key, value)` | 无前缀 → `UV_EINVAL`；只有前缀或坏字节 → `UV_EPROTO`；值里的 `ns`/`key` 与 Redis 键不一致 → `UV_EINVAL` |
| `config::DecodeCacheStampProto(value)` | 只取"写入时当前 revision"（判新用），不构造 `ConfigEntry` |

公开的 `EncodeCacheValue`/`DecodeCacheValue` **保持旧文本契约不变**（OFF 构型仍用它们读写）；
`RedisConfigCache` 在 WIRE=ON 时改走新编码写入（编码失败跳过这次投影写）、**只认 `0x00` 前缀读取**
（5.92.0 起旧文本值判未命中：删键、回源、回填；OFF 构型仍按旧文本读写）。

用例：`tests/unit/registry/test_registry_wire_proto.cc`（7 项）、`tests/unit/config/test_config_wire_proto.cc`（6 项），
仅 `UVPP_WIRE_PROTOBUF=1` 时编入 `uvpp_tests`。

### 信令对外协议层（`include/uvpp/signaling/signaling_wire.h`，L1 v5.93.0）

namespace `uvpp::signaling::wire`：任务书 §10.2/§10.3 的两层消息（`Packet` + `TenantPacket`）
与三种传输分帧，手写 proto3 wire（不依赖 protobuf 运行时，任何构型都编入）。规范源：
`proto/signaling/v1/signaling.proto`、`proto/tenant/v1/tenant.proto`（冻结锁见 `proto/lock/`）。

| 接口 | 说明 |
| --- | --- |
| 常量 | `kProtocolVersion=1`、`kMaxFrameBytes=1 MiB`、`kMaxStringBytes=64 KiB`、`kMaxRepeatedItems=4096`、`kMaxMapEntries=256`、`kMaxNestingDepth=8`；`kHeaderFlagAckRequired/Compressed/Encrypted`、`kPayloadProtobuf/Json/Encrypted`、`kPushFlagAckRequired/Droppable` |
| 枚举 | `TransportType`（0/1/2/3）、`PacketType`（1–11、20、21）、`ErrorCode`（1001…5000）——数值与 `.proto` 一致只增不改 |
| 消息结构 | `Header/Packet`、`HandshakeRequest/Response`、`RegisterRequest/Response`、`Endpoint`、`HeartbeatRequest/Response`、`MigrateNotify`、`KickNotify`、`ConfigPush`、`Ack`、`Error`、`PushDeliver`、`TenantHeader`、`TenantPacket`；每个都有 `std::string unknown_fields` 保留未识别字段原字节 |
| `EncodeX(const X&)` / `DecodeX(string_view)` | 17 个消息各一对；编码规范 proto3（零值省略、map 按 key 升序、嵌套 header 总是写）；超限 `UV_EMSGSIZE`，畸形 `UV_EPROTO` |
| `CheckPacketVersion(const Header&)` | 0 或 `kProtocolVersionUnsupported(1001)`；只接受 `version==1 && payload_encoding==0` |
| `ParsePacketType/ParseTransportType/ParseErrorCode(value, *out)` | 判是否为已知枚举值（解码本身容忍未知值并保留原数值） |
| `EncodeTcpFrame(bytes, max)` | 4 字节大端长度前缀；空帧 `UV_EINVAL`、超限 `UV_EMSGSIZE` |
| `EncodeFramedPacket(transport, packet, max)` | TLS_TCP 加前缀；WSS/QUIC 原样（一帧/一 stream 一包）；`kUnspecified` → `UV_EINVAL` |
| `FrameDecoder(transport, max)` | `Append(span)` 喂字节、`Next()` 取帧：TCP 半包/粘包；长度 0 `UV_EPROTO`、>上限 `UV_EMSGSIZE`（只凭 4 字节前缀即拒）；失败后粘性，需 `Reset()`；WSS/QUIC 一次 `Append` 即一整帧（空帧 `UV_EPROTO`） |
| `DecodeWssFrame` / `DecodeQuicStreamFrame` | 整包便捷入口：空 → `UV_EPROTO`，> max → `UV_EMSGSIZE`，否则 `DecodeSignalingPacket` |

用例：`tests/unit/signaling/test_signaling_wire.cc`（14 项，所有构型编入）；golden：
`tests/proto_golden/signaling_v1.golden`（4 fixture，`scripts/ci/check_proto_golden.py` 共 6 fixture）。

### Access 连接面（`include/uvpp/signaling/access.h`，L2 v5.99.0）

`uvpp::signaling::AccessServer`：同一 `Loop` 上聚合 TLS/TCP 与 WSS 监听，接受外部移交的 QUIC accepted
stream，负责分帧、本地连接表、单连接发送队列背压、心跳超时、连接级限流与统计；不解析 TenantPacket
业务内容（交 L3+）。任何构型都编入（无 TLS/HTTP 时对应监听不可用返回 `UV_ENOTSUP`）。

| 接口 | 说明 |
| --- | --- |
| `SendQueueLimits` | 默认高水位 1000 条 / 2 MiB，硬水位 2000 条 / 4 MiB |
| `SendQueue::Push(frame, droppable)` | 返回 `kAccepted` / `kAcceptedWithDrop` / `kDroppedNew` / `kRejected` 与丢弃数；先丢最旧可丢弃帧，关键帧在硬水位内保留并置慢消费（带迟滞），超硬水位拒绝；`Pop` FIFO 取帧，`stats()`/`slow_consumer()` 查询 |
| `AccessConnection` | `id/transport/peer_endpoint/peer_name/peer_id/session_id/BindIdentity/last_activity_ms/open/send_queue_*/SendPacket/SendError/Close`；`SendPacket` 队列丢弃新帧 `UV_EAGAIN`、超硬水位 `UV_ENOSPC`、已关闭 `UV_EPIPE` |
| `LocalConnectionTable` | `Add/Remove/Find/FindByPeer/count(transport)/Snapshot/Clear`；连接结束时自动移除 |
| `AccessOptions` | `tls_tcp_bind`+`tls`、`wss_bind`+`wss_path="/ws"`+`wss_subprotocol="uvpp-signal"`+`wss_allowed_origins`+`wss_tls`、`max_frame_bytes=1 MiB`、`heartbeat_interval=15s`、`heartbeat_timeout=45s`、`heartbeat_check_interval=0(自动)`、`send_queue_limits`、`rate_limit{200/s, burst 400}`、`max_connections=1024`、`shutdown_grace=5s`、`on_closed`（连接退出回调） |
| `AccessPacketHandler` | `function<Task<void>(shared_ptr<AccessConnection>, wire::Packet)>`；心跳请求由 Access 直接回 `HeartbeatResponse`，其余包交 handler |
| `AccessServer` | `Create/Serve/AcceptStream(transport, stream)/Shutdown/Close`；`tls_tcp_endpoint/wss_endpoint/serving/connection_count/connections/stats/options/loop`；版本不符回 `Error{1001}` 后关闭，限流回 `Error{4001, retry_after_ms}`，超 `max_connections` 拒接 |
| `AccessStats` | `accepted/active/closed`、分传输计数、`frames/bytes in/out`、心跳 in/out/timeout、`protocol_errors/version_errors/rate_limited/unhandled_packets`、队列丢弃/拒绝/慢消费/峰值、容量与握手/升级失败计数；原子快照任意线程可读 |

用例：`tests/unit/signaling/test_access.cc`（8 项，所有构型编入）。

### Access 会话层（`include/uvpp/signaling/access_session.h`，L3 v5.100.0）

`uvpp::signaling::AccessSessionService` 作为 `AccessPacketHandler` 接入 `AccessServer`，处理
Handshake / Register / Heartbeat 三阶段；`AccessOptions::local_heartbeat=false` 时心跳也交本层。

| 接口/类型 | 说明 |
| --- | --- |
| `AccessSessionKeys` | `Session(session_id)` → `sig:session:{16 位小写 hex}` |
| `AccessSessionRecord` | peer_id/session_id/`token_hash`(SHA-256 hex)/issued/expires/revoked/租户与设备字段/观测对端 |
| `AccessSessionStore` | 异步 `Save/Load/Remove`；`MemoryAccessSessionStore` 另提供同步 `Get/Put/Contains` |
| `AccessAuthDecision` / `AccessPeerAuthenticator` | `Authenticate(RegisterRequest, Header) -> Task<AccessAuthDecision>`；`ok/peer_id/newly_allocated/error/message/retryable/retry_after_ms`；`MemoryAccessPeerAuthenticator` 支持 `AddPeer/RetirePeer/BanPeer/RateLimitPeer` |
| `AccessSessionOptions` | server_version、heartbeat_interval=15s/timeout=45s、max_frame_bytes=1MiB、supported_compressions、session_token_ttl=7d、renew_before=1d、register_idempotency_ttl=24h、endpoint_list_version/endpoints/tenant_config、keys、可注入 now_ms |
| `AccessSessionService` | `Create(loop, options, authenticator, store)`、`Handle(conn, packet)`、`Handler()`、`ForgetConnection(id)`、`Connection(id)` 快照、`stats()` |
| `AccessSessionStats` | 握手/注册/幂等/续期/签发/心跳/malformed 与 1001–2006/4001/5000 错误分项计数（原子） |
| 错误语义 | 1001 版本/编码不符（L2/L3 均可回，flush-close）；1002 未握手/握手解码失败/已注册再握手（flush-close）；2001–2004 鉴权结果；2005 token 畸形/摘要不匹配/旧 token/跨 peer；2006 会话过期/撤销；4001 限流（retryable + retry_after_ms）；20xx 错误保留连接可重试 |
| Heartbeat | 本层处理时记录 `last_seq`/`send_queue_depth`，回 `HeartbeatResponse{server_time_ms, server_seq, heartbeat_interval_sec}` |
| L2 配套 | `AccessOptions::local_heartbeat`（默认 true；false 交 handler）、`AccessConnection::CloseAfterFlush()` |

用例：`tests/unit/signaling/test_access_session.cc`（4 项：三阶段全流程、幂等与 token 轮换、过期/篡改
与凭证重注册、9 个错误码路径）。

### 客户端竞速对齐（`include/uvpp/signaling/signaling_race.h`，L5 v5.104.0）

`uvpp::signaling::RaceClient` 把客户端建连拆成两阶段竞速 + 冠军注册：传输建连
（`t1_ms`）+ Handshake（`t2_ms`）按 `race_ms = t1_ms + t2_ms` 排名，仅冠军发送 Register
（`t3_ms` 单独统计，不参与排名）。非冠军候选完成 Handshake 后不 Register 并被关闭；冠军 Register
失败时按 `race_ms` 顺序对已 Handshake 候选回退注册。

| 接口/类型 | 说明 |
| --- | --- |
| `RaceCandidate` | candidate_id / `SignalingEndpoint` / transport（仅 kQuic/kTlsTcp；kTlsWs 拒绝）/ priority（越小越优先）。`kTlsTcp` 的拨号目标是 `endpoint.tls_endpoint`、ALPN 取自 `endpoint.alpn`，`quic_endpoint` 只参与候选键不参与拨号；`kQuic` 反之 |
| `SignalingRaceCandidateKey` | 稳定熔断/质量键：endpoint server_id+quic/tls endpoint+server_name+alpn + transport |
| `RaceMetrics` | `t1_ms`（传输）、`t2_ms`（Handshake）、`t3_ms`（Register）、`race_ms=t1+t2`（排名）、`total_ms=race_ms+t3` |
| `RaceAttempt` | 每候选耗时/阶段/错误/是否 dial、handshake、register、cancelled；失败阶段 `RaceStage`（kCircuitOpen/kDial/kHandshake/kRegister） |
| `RaceResult` | 获胜 `connection`/`candidate`/`handshake`/`registration`、`metrics`、全部 `attempts`、`fallbacks_tried`（冠军失败后试过的回退数） |
| `CircuitBreaker` | 按稳定键维护失败滑动窗口（默认 5 次/30 s），`Allow/OnSuccess/OnFailure/StateOf/Reset/Clear`；Open 冷却后仅放行一个 half-open 探测；支持注入 monotonic ms，便于测试 |
| `RacePolicy` 新字段 | `handshake_timeout=3s`、`register_timeout=5s`、`race_collect_window=50ms`、`max_race_candidates=4`、`circuit_breaker_failure_threshold=5`、`circuit_breaker_window=30s`、`circuit_breaker_half_open_after=30s`、`good_horse_consecutive_wins=3`、`good_horse_improvement_ratio=0.8`、`good_horse_sample_window=16` |
| `RaceClient::Create` | 校验 loop/超时/候选上限/熔断/好马策略；dialers 全空时用 `TransportDialers::Default`，handshake/register 为空时用默认 L1 wire 实现（可经 `RaceClientOptions` 注入自定义回调与 HandshakeRequest 模板） |
| `Connect(candidates, RegisterRequest, CancelToken)` | 候选截断到 `max_race_candidates`（按 priority/candidate_id）；并发 t1+t2 竞速，收集窗口内保留已完成候选；仅冠军 Register，失败按 race_ms 回退；失败/取消关闭所有流并返回错误 |
| `ProbeGoodHorse(candidates, CancelToken)` | 只做 t1+t2 的好马探测（绝不 Register），更新滚动 P95；连续 3 次低于冠军 P95 的 80% 时 `should_switch=true` 并更新 `preferred_candidate_key()`，不中断当前连接 |
| `RaceStats` / 访问器 | races、circuit_open_rejects、circuit_half_open_probes、circuit_opens、dial/handshake/register 失败与成功、losing_streams_closed、good_horse_probes/switches；`champion_candidate_key()` / `preferred_candidate_key()` |
| 默认 wire 实现 | `DefaultHandshakeHandler` / `DefaultRegisterHandler` 通过 Stream + L1 wire 编解码收发 HandshakeRequest/Response、RegisterRequest/Response；服务端 Error 包按 `ErrorCode` 映射（2001–2006 → UV_EACCES 等） |

用例：`tests/unit/signaling/test_signaling_race.cc`（6 项：熔断阈值/滑动窗口/半开、创建与候选校验、
两阶段排名+冠军唯一注册、冠军注册失败按 race_ms 回退+全失败关流、熔断跳过+半开恢复、好马探测不注册
与三连优切换）。

### 推送链路（`include/uvpp/signaling/push_delivery.h`，L6 v5.108.0）

`uvpp::signaling::PushCoordinator` 把业务 Push 请求解析为目标 peer（单点/房间成员）→ 批量查路由 →
按 `node_id` 聚合 `PushDeliver` 批次 → 经节点流发送；断流/发送失败落 `sig:deliver:{node_id}` 兜底，
重连用 `ReplayFallback` 重放；`PushAckLedger` 按 `(peer_id, push_id)` 跟踪未 ACK 投递并在超时后以
相同 push_id/消息体重投。`LocalPushDispatcher` 在 Access 节点侧把批次写入本地连接发送队列。

| 接口/类型 | 说明 |
| --- | --- |
| `PushDeliveryKeys` | `Deliver(node_id)` → `sig:deliver:{node}`；`Route(peer_id)` → `sig:route:{peer}` |
| `PushRequest` | tenant_id/app_id/target(`kPeer`/`kRoom`，`kTag`/`kBroadcast` 预留 `UV_ENOTSUP`)/target_id/push_id/tenant_packet/seq/expire_at_ms/ack_required/droppable；空 push_id/target_id → `UV_EINVAL` |
| `PushResponse` | resolved_peers/online_targets/offline_targets/aggregated_nodes/batches_sent/deliveries_sent/fallback_queued/dropped/failed/duplicate_push_ids/fallback_used |
| `PushDeliveryOptions` | fallback_ttl=15min、fallback_limit=200、max_batch_deliveries=32、max_batch_bytes=512KiB、ack_timeout=5s、ack_max_entries=4096、keys |
| `PushRouteResolver` / `MemoryPushRouteResolver` | `ResolveBatch(peer_ids) -> map<peer, PushRoute{peer_id,node_id}>`；缺失 peer 视为离线（不报错）；房间目标必须一次批量解析 |
| `PushRoomMemberProvider` / `MemoryPushRoomMemberProvider` | `Members(room_id)`；Coordinator 对成员去重并保持首次出现顺序 |
| `PushNodeTransport` / `MemoryPushNodeTransport` | `Connected(node)`、`Send(node, vector<PushDeliver>)`；内存替身提供 `SetConnected`/`SetFailNext`/`batches()` 供测试 |
| `PushFallbackStore` / `MemoryPushFallbackStore` | `Append(node, deliver)`、`Peek(node, limit)`（非破坏）、`Remove(node, entry_ids)`、`Clear(node)`；内存实现严格上限丢最旧，entry_id 从 1 递增 |
| `PushAckLedger` | `Track(deliver, node_id, now_ms)`（同 `(peer,push_id)` 重复返回 false）、`Ack(peer, push_id)`（首次 true；重复 ACK 幂等 false 计 duplicate_acks）、`Contains`、`CollectDue(now, limit)`（过期 `expire_at_ms` 丢弃；到期条目 attempts+1、deadline 顺延）、`Remove`/`Clear`/`size()`/`stats()` |
| `PushCoordinator::Create(options, routes, rooms, transport, fallback={})` | 校验 routes/transport 非空；rooms 仅房间目标需要；fallback 可为空（断流计 failed） |
| `Push(request, now_ms=0)` | 单点/房间展开 → 批量路由 → 按 node 聚合并按条数/字节切批；成功发送记入 ACK 账本（仅 `kPushFlagAckRequired`）；断流/失败逐条落兜底（不记账，重放成功后才记账）；`kTag`/`kBroadcast` → `UV_ENOTSUP` |
| `ReplayFallback(node, now_ms=0)` | 未连接返回 `UV_ENOTCONN` 保留兜底；按批 `Send` 成功后 `Remove` 对应 entry id；返回 `PushFlushResult{replayed,batches_sent,duplicate_push_ids}` |
| `RetryUnacked(now_ms, limit=64)` | 取到期未 ACK 条目，用原 `PushDeliver`（同 push_id/body）重发；断流落兜底；返回 `PushRedeliveryReport{due,redelivered,fallback_queued,failed}` |
| `HandleAck` / `HandleAckPacket` | `HandleAck(peer, push_id)`；`HandleAckPacket(peer, Ack)` 用 `Ack.request_id` 作为 push_id；返回是否首次确认 |
| `LocalPushDispatcher` | 构造接收 `const LocalConnectionTable*`；`SetDraining`/`draining`；`DeliverBatch(deliveries)` 同步编码 `kPushDeliver` 并调 `AccessConnection::SendPacket(packet, droppable)`，返回 `LocalPushBatchResult{total,accepted,dropped_new,dropped_oldest,rejected,not_online,malformed,draining_rejected}`；收到 `UV_EAGAIN` 计 dropped_new、`UV_ENOSPC` 计 rejected、`UV_EPIPE` 计 not_online；DRAINING 拒绝全部批次 |
| `RedisPushRouteResolver`（`UVPP_HAS_REDIS=1`） | `Create(executor/client, keys={})`；按 256 个一块发送 `MGET sig:route:{peer}`，nil 视为离线，error reply → `UV_EIO` |
| `RedisPushFallbackStore`（`UVPP_HAS_REDIS=1`） | `Create(executor/client, keys={}, limit=200, ttl=15min)`；`XADD key MAXLEN limit * payload <bytes>` + `PEXPIRE ttl_ms` + `XRANGE key - + COUNT n` + `XDEL key id...` + `DEL`；Peek 跳过无法解码的坏条目 |

用例：`tests/unit/signaling/test_push_delivery.cc`（6 项：单点与校验、房间聚合与按 peer ACK、
断流兜底与重放、ACK 超时同 push_id 重投与重复 ACK 幂等、内存兜底上限/删除、
LocalPushDispatcher 背压与 DRAINING）；`tests/unit/signaling/test_push_delivery_redis.cc`（3 项，仅
`UVPP_REDIS=ON`：批量 MGET 路由、Stream MAXLEN/TTL/XRANGE/XDEL/Clear、Coordinator 经 Redis
路由+兜底端到端）。

### Access 排空与滚动升级（`include/uvpp/signaling/access_drain.h`，L7 v6.4.0）

`uvpp::signaling::AccessDrainer` 把一台 Access 节点从 ACTIVE 排到 EMPTY：摘注册 → 逐连接下发
`MigrateNotify`（随机延迟 + deadline + 首选端点）→ 轮询四条件 → EMPTY（可继续 STOPPED），
deadline 到点则强关剩余连接并如实报告残留。`AccessLifecycle` 是纯数据状态机，可在进程级单例持有。

| 接口/类型 | 说明 |
| --- | --- |
| `AccessPhase` / `AccessPhaseName` | `kRegistered`/`kActive`/`kDraining`/`kEmpty`/`kStopped`；名字为 `"REGISTERED"`…`"STOPPED"`，未知值 `"UNKNOWN"` |
| `AccessLifecycle` | `Transition(next, now_ms)`（同状态幂等 true，非法 false 计 `illegal_transitions`）、`Activate`/`BeginDrain`/`MarkEmpty`/`Stop`/`Restart`、`Reset`、`phase()`/`since_ms()`/`transitions()`/`history()`；合法边：REGISTERED→ACTIVE、REGISTERED→DRAINING、ACTIVE→DRAINING、DRAINING→EMPTY、EMPTY→STOPPED、EMPTY/STOPPED→REGISTERED |
| `AccessDrainConditions` | `connections`/`queue_frames`/`queue_bytes`/`ack_pending`/`stale_routes`；`satisfied()` 要求五项全 0 |
| `AccessRouteReconciler` | `function<Result<size_t>()>`：返回仍指向本节点的路由条数；返回错误时残留按 1 计并在报告里记 `route_reconcile_failed` |
| `EvaluateDrainConditions(access, ack_ledger, reconciler, route_error*)` | 采一次条件快照；`ack_ledger` 可为 null（视为已清），`reconciler` 为空视为对账通过 |
| `AccessDrainOptions` | `reason`、`delay_min_ms`/`delay_max_ms`（闭区间，max<min 夹成 min）、`deadline_ms`/`deadline_after`、`poll`、`preferred_endpoints`/`endpoint_provider`/`endpoint_list_version`、`on_deregister`、`ack_ledger`（非 const，强关时可 `Clear()`）、`route_reconciler`、`close_after_flush`（默认 true）、`force_close_on_deadline`（默认 true）、`discard_unacked_on_deadline`（默认 true）、`stop_after_empty`、`random_seed`、`random_between` |
| `MakeMigrateNotify(options, chosen_delay_ms)` | 组装 `MigrateNotify`；wire 上只下发区间，`chosen_delay_ms` 只用于报告/指标 |
| `AccessDrainer::Drain(access, lifecycle, options)` | 在 `AccessServer` 的 loop 线程执行；已 EMPTY/STOPPED → `UV_EINVAL`；超时不算错误（看 `timed_out`） |
| `AccessDrainReport` | `started_phase`/`final_phase`/`deregistered`/`emptied`/`stopped`/`timed_out`/`route_reconcile_failed`/`migrated`/`migrate_failed`/`forced_closed`/`unacked_discarded`/`remaining`/`route_reconcile_errors`/`waited_ms`/`deadline_ms`/`delays_ms`/`delay_min_observed`/`delay_max_observed` |
| `InstallShutdownSignals(loop, handler, include_sigint=true)` | oneshot `Signal` 接 SIGTERM（+SIGINT）；两者都失败才返回错误，`AccessShutdownSignals::armed()`/`Stop()` |

用例：`tests/unit/signaling/test_access_drain.cc`（7 项：状态机严格迁移与重启、MigrateNotify 字段与
随机延迟闭区间、四条件逐条不足都不 EMPTY、对账错误阻止 EMPTY、deadline 强关 + 放弃未 ACK、
升级后重新注册回 ACTIVE、SIGTERM 单次投递）。

### 接入点调度（`include/uvpp/signaling/endpoint_list.h`，L4 v5.102.0）

`uvpp::signaling::EndpointList` 把节点快照投影为按 region/isp 分组、版本单调、HMAC 签名的客户端
接入点列表；`EndpointListPublisher` 内容变化时生成 `ConfigPush` 并回调观察者。本模块不依赖 registry，
应用层把 `registry::NodeInfo` 映射为 `EndpointListEntry` 后调用 `Publish`。

| 接口/类型 | 说明 |
| --- | --- |
| `EndpointListKeys` | `Endpoints(region)` → `sig:endpoints:{region}` |
| `EndpointListEntry` / `EndpointListState` | node_id/region/isp/zone/host/port/transport_mask/weight/list_version/state(kReady/kDraining/kOffline) |
| `EndpointListRecord` / `EndpointListGroup` | 规范化记录与分组（region/isp 升序、组内 node_id 升序） |
| `EndpointList` | `version`/`signature`/`groups`；`FindGroup`、`Records`、`Endpoints(region, isp, mask)`、`AllEndpoints(mask)`、`Select(region, isp, random, mask)`（按 weight 加权）；展开的 `wire::Endpoint.endpoint_id` 为 `node_id:transport` |
| `SignEndpointList` / `VerifyEndpointListSignature` | HMAC-SHA256（64 hex，常量时间比较）；空 key `UV_EINVAL` / false |
| `EndpointListPublisher` | `Create(hmac_key, options)`、`Publish(entries) -> EndpointListUpdate{list, changed, config_push}`、`OnChange(callback)`、`ConfigPushFor(known_version)`、`current()`；DRAINING/OFFLINE 自动摘除；内容不变版本不变；非法输入 `UV_EINVAL` 且不改快照 |
| `EndpointListPublisherOptions` | `heartbeat_interval_sec=15`、`tenant_config`（随 ConfigPush 下发） |
| `registry::NodeInfo` 新字段 | `isp`、`transport_mask`（`kTransportFlagTlsTcp/Quic/Wss`，默认 TLS/TCP）、`weight`（1..10000，默认 100）、`list_version`；行式/proto 双编码并兼容旧记录 |

用例：`tests/unit/signaling/test_endpoint_list.cc`（5 项）、`tests/unit/registry/test_node_info.cc`（2 项）；
`tests/unit/registry/test_registry_wire_proto.cc` 增补新字段往返断言。

### 协议层落地总览

协议层 8 个 uvpp.v1 schema + 信令/租户对外协议 2 个 schema（L1，v5.93.0）、各模块接线点、三条开关矩阵（`UVPP_PROTOBUF` / `UVPP_WIRE_PROTOBUF` / `UVPP_RPC`）、
兼容与退役时间表、例外清单、加消息检查表，汇总在 [`docs/ARCH-PROTOBUF.md`](ARCH-PROTOBUF.md)。

> v5.88.0 起 `registry::PlanPut()` 的 `HSET` 只写 `v2` 一个字段（旧 `k=v` 文本字段停写）；
> 读侧仍双读，旧读路径 5.90.0 删除。

### 消息编码：signaling 外层 + rpc payload（P5，`UVPP_WIRE_PROTOBUF`）

**signaling**（`include/uvpp/signaling/signaling_wire_proto.h`）— 一帧 → `uvpp.v1.Envelope(module=MODULE_SIGNALING)`：

| 接口 | 说明 |
| --- | --- |
| `EncodeSignalingEnvelope(const Envelope&)` | `type`→`msg_type`、`seq`/`request_id` 直传；signaling 专有头字段进 `SignalingFrame`（payload）；`body` > `kDefaultMaxMessageBytes` → `UV_EMSGSIZE` |
| `DecodeSignalingEnvelope(std::string_view)` | 其它 module → `UV_ENOTSUP`；`msg_type > 0xFF` / 非 `SignalingFrame` 载荷 → `UV_EPROTO`；`seq`/`request_id`/`flags` 超 32/8 位 → `UV_EPROTO`（不静默截断）；未知 `msg_type` **保留**（交给上层回 `kUnsupported`） |
| `ToEnvelopeFlags` / `FromEnvelopeFlags` | 两张冻结位表的逐位映射；`kEncrypted=0x10` 无对应位，由 `SignalingFrame.flags` 保真 |

**rpc**（`include/uvpp/rpc/rpc_envelope.h`，需 `UVPP_RPC=ON && UVPP_WIRE_PROTOBUF=ON`）：

| 接口 | 说明 |
| --- | --- |
| `SetEnvelopePayload(Frame*, const CallEnvelope&, body)` | 把 body 封成 `Envelope` 放进 `frame.payload`；`request_id` 取 `frame.id`；响应帧自动置 `kResponse` 并把 `Frame::status` 镜像进 `header.status`；`module`/`msg_type` 缺失或 `trace_id` 超长 → `UV_EINVAL` |
| `GetEnvelopePayload(const Frame&)` | `UV_EPROTO`（坏字节）/ `UV_ENOTSUP`（版本、编码、未知 module）/ `UV_EINVAL`（头非法） |

UVR1 的 24 字节头与 `method` 字符串**不变**：前者是分帧/取消语义，后者是日志与路由坐标。

### 消息编码：deploy / heat（P4，`UVPP_WIRE_PROTOBUF`，默认 ON）

**deploy**（`include/uvpp/pcdn/resource/deploy_wire_proto.h`）— 资源面信封的 payload 值：

```text
<旧 TLV 字段…> <00FF | len u32_be | v1::DeployBlockRequest>   // 请求
<旧 TLV 字段…> <00FF | len u32_be | v1::DeployBlockResponse>  // 响应
```

| 接口 | 说明 |
| --- | --- |
| `kDeployProtoCopyMaxBytes = 64 KiB` | 副本上限（= 旧 TLV 层单字段上限） |
| `EncodeDeployRequestProto` / `DecodeDeployRequestProto` | 写侧校验同 `ValidateDeployRequest`（类型/布局常量/块号/必填）；解侧坏字节 `UV_EPROTO`、未知 `DeployType` `UV_ENOTSUP`、缺必填 `UV_EINVAL` |
| `EncodeDeployResponseProto` / `DecodeDeployResponseProto` | `succeeded`/`deploy_error_code` 用 `U32Value` 保 presence；`succeeded > 1` 或非法错误码 `UV_EPROTO` |
| `AppendDeployProtoCopy(legacy, body)` | 在旧值尾部追加副本；**副本 > 64 KiB 或总长 > 1 MiB 时原样返回旧值**（不让老读侧判超限） |

公开的 `EncodeDeployBlockRequest` / `DecodeDeployBlockRequest` / `EncodeDeployBlockResponse` /
`DecodeDeployBlockResponse` 仍是主入口：写侧自动追加副本，读侧有副本解副本、没副本解旧 TLV。

**heat**（`include/uvpp/pcdn/resource/heat_wire_proto.h`）：

| 接口 | 说明 |
| --- | --- |
| `EncodeHeatReport` / `DecodeHeatReport` | `HeatReport` 的线上编码（本批新增，此前没有字节契约）；空 `node_id`、非法 `HeatKey`、>4096 条 delta 拒 |
| `EncodeShardMetaProto` / `DecodeShardMetaProto` | Redis HASH 的 `v2` 字段（`kShardMetaProtoField`）；`initialized` 不进编码 |
| `kHeatReportMaxBytes = 4 MiB` | 单条上报上限 |

用例见 `tests/unit/pcdn/test_deploy_heat_wire_proto.cc`（9 项，仅 `UVPP_WIRE_PROTOBUF=1` 时编入）。

### 资源面控制信封：`resource_protocol.h`（P3b，`UVPP_PROTOBUF`）

`pcdn::resource` 的控制信封按构型两态，**C++ 接口不变**（`Header`/`Envelope`/`PeekHeader`/
`DecodeEnvelope`/`EncodeEnvelope`）：

| 构型 | 线上格式 |
| --- | --- |
| `UVPP_PROTOBUF=ON` | `uvpp.v1.Envelope{header{wire_version=1, module=MODULE_INDEX, msg_type, request_id, status, flags, payload_encoding=0}, payload=<裸字节>}` |
| `UVPP_PROTOBUF=OFF` | `Magic u16=0x5550 | Version u8 | Flags u8 | MessageType u16 | RequestId u64 | Status u16 | PayloadLength u32` + payload |

- `MessageType`（`0x0010`～`0x0061`）数值直传 `msg_type`，`Status`（0～18）直传 `status`；两个枚举的值不变。
- **payload 不二次封装**：块/片裸字节原样作为 `Envelope.payload`（`PLAN-PROTOBUF` §9 例外）。
- protobuf 构型下 `Envelope::payload` 指向新增的 `Envelope::owned_payload`
  （`shared_ptr<const std::string>`），与 `Envelope` 同寿命；OFF 构型仍指向输入缓冲（零拷贝）。
- `kEnvelopeHeaderBytes`：OFF 为 20，ON 为 0；`kMagic` 仅 OFF 构型上线。
- 错误：`PeekHeader` 对 `wire_version` 宽容（便于回同版本 `kUnsupported`）；`flags != 0`、
  `msg_type`/`status` 超 u16、垃圾/截断字节 → `UV_EPROTO`；超 `Limits::max_message_bytes` → `UV_EMSGSIZE`；
  `DecodeEnvelope` 另把版本不符、`module != MODULE_INDEX`、`payload_encoding != 0` 判 `UV_ENOTSUP`。

### 值编码：pcdn 资源索引（P3a，`UVPP_WIRE_PROTOBUF`，默认 ON）

`pcdn::resource` 的 Redis 索引值（`BlockEntry` / `FileMeta`）在旧 TLV 记录尾部追加一份
`uvpp.v1` protobuf 副本，读侧优先副本、缺失回落旧 TLV。开关同 P2。接口在
`include/uvpp/pcdn/resource/wire_proto.h`（已由 `<uvpp/pcdn.h>` 条件纳入）。

```text
SET <key> <旧 TLV 字段…> <tag 0x00FF | len u32_be | v1::BlockEntry>  PX <ttl>
```

| 接口 | 说明 |
| --- | --- |
| `kProtoCopyTag = 0x00FF`、`kIndexValueMaxBytes = 4 MiB` | 副本承载 tag（落在旧 tag 表空档）/ 单条值上限 |
| `EncodeBlockEntryProto(const BlockEntry&)` | 写侧自洽检查同 `EncodeBlockEntry`：`replica_count == replicas.size()`、`index_version == kIndexFormatVersion`、块号 < `BlockLayout::Count(total_size)`；`manifest_ref`/`schedule_hint` 超 1 MiB → `UV_EMSGSIZE`；其余错误 → `UV_EINVAL` |
| `DecodeBlockEntryProto(span)` | 坏字节/截断/未消费整包 → `UV_EPROTO`；`Digest` 非 32 字节、`replica_count` 与副本数不符、块号越界、`replica_count>0xFFFFFFFF` → `UV_EINVAL`；`index_version` 不是 1、未知 `BlockStatus`/`ReplicaState` → `UV_ENOTSUP` |
| `EncodeFileMetaProto(const FileMeta&)` / `DecodeFileMetaProto(span)` | 与 `EncodeFileMeta`/`DecodeFileMeta` 同口径：`block_size == kBlockSize`、`piece_size == kPieceSize`、`block_count == BlockLayout::Count(total_size)`，不符 `UV_EINVAL` |
| `AppendProtoCopy(legacy, body)` | 在旧值尾部追加 `tag|len|body`；总长超 4 MiB → `UV_EMSGSIZE`。只追加、不重排 |
| `FindProtoCopy(value)` | 扫 TLV 帧返回副本 payload 视图；**无副本 → `UV_ENOENT`**（调用方回落旧解码）；帧被截断/长度越界 → `UV_EPROTO` |

`UVPP_WIRE_PROTOBUF=OFF` 时上述接口不存在，`redis_index` 的读写字节与 v5.80.0 完全一致。
用例见 `tests/unit/pcdn/test_index_wire_proto.cc`（6 项，仅 `UVPP_WIRE_PROTOBUF=1` 时编入）。

## 平台支持

支持清单与基线策略见 [`docs/SUPPORTED_PLATFORMS.md`](SUPPORTED_PLATFORMS.md)：主线常态化 CI 验证，可选兼容仅保证可编译；系统版本对齐 2020 年前后发布版本。

| 平台 | 最低版本 / 内核基线 | 主架构 | 状态 | 构建命令 |
| --- | --- | --- | --- | --- |
| Windows x64 (MSVC) | Windows 10 20H2 (19042)，兼容 Win11 | x86_64（arm64 可选） | CI 覆盖（Debug/Release，DNS 走 `GetAddrInfoExW`） | `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` 然后 `cmake --build build --config Release` |
| macOS arm64 | macOS 11 Big Sur（XNU） | arm64（x86_64 过渡可选） | CI 覆盖（DNS 走 `CFHost`，已链 CFNetwork/CoreFoundation） | `cmake --preset macos-arm64 && cmake --build --preset macos-arm64` |
| Linux x86_64 | Kernel ≥ 5.4（推荐 ≥ 5.5）；Ubuntu 22.04 LTS / GCC 11 | x86_64 | CI 覆盖（DNS 为线程池后端） | `cmake --preset linux-x64 && cmake --build --preset linux-x64` |
| Linux arm64 (aarch64) | Kernel ≥ 5.4（推荐 ≥ 5.5）；Ubuntu 22.04 LTS / GCC 11 | aarch64 | 交叉工具链 + CI 覆盖（DNS 为线程池后端） | `cmake --preset linux-aarch64 && cmake --build --preset linux-aarch64`（需 `g++-aarch64-linux-gnu`） |
| Android arm64-v8a | Android 11（API 30） | aarch64（armv7 按需） | NDK 交叉工具链 + CI 覆盖（DNS 为线程池后端） | `ANDROID_NDK=/path/to/ndk cmake --preset android-arm64 && cmake --build --preset android-arm64` |
| iOS arm64 | iOS 14（XNU） | arm64（模拟器仅调试） | Xcode 工具链 + CI 覆盖（DNS 走 `CFHost`），需 macOS/Xcode 实编 | `cmake --preset ios-arm64 && cmake --build --preset ios-arm64` |

Apple 的 deployment target 现在由 `CMakeLists.txt` 兜底：不传 `-DCMAKE_OSX_DEPLOYMENT_TARGET` 时，macOS 取 `11.0`、iOS 取 `14.0`，不再是“跟着宿主 SDK 走”。显式传参仍然优先——上一版本只有 preset 里写了这两个数字，手写 configure 会静默生成一个要求更高系统版本的二进制。

Linux 的下限从 Ubuntu 20.04 提到了 **22.04**：20.04 默认的 GCC 9.4 既没有 `<coroutine>`（需要 GCC 10）也不支持 C++23（需要 GCC 11），协程层在它上面无法编译。想在 20.04 上用，得自己装 `gcc-11`（`ubuntu-toolchain-r` 源）再 `-DCMAKE_CXX_COMPILER=g++-11`；这条路径没有 CI 覆盖，不作为承诺。

平台差异（会在编译期或运行期明确报错，而不是静默失效）：

- **Windows**：`uv_poll` 只支持 socket（用 `Poll::FromSocket`；`Poll::FromFd` 返回 `nullptr` + `UV_ENOSYS`）；`uv_signal` 只有 `SIGINT` / `SIGBREAK` 会被真正投递，注册其它信号返回 `UV_ENOSYS`。
- **POSIX**：`Poll::FromFd` 与 `FromSocket` 都能用（socket 走 `uv_poll_init_socket`）；信号全量可用。
- **Android**：loop 跑在你自己创建的线程上，注意 JNI 线程附着与 `ALooper` 无关（libuv 用 epoll，不依赖 UI 线程）；最低 `ANDROID_PLATFORM=android-30`（Android 11）起，低于 API 30 会在 configure 阶段直接报错。工具链默认 `ANDROID_STL=c++_static`——库不该逼使用方额外打包 `libc++_shared.so`，也不该让一个 APK 里出现两份 C++ 运行时；如果宿主 App 本身用 `c++_shared`，configure 时传 `-DANDROID_STL=c++_shared` 保持一致。
- **iOS**：信号可用但应用挂起时会延迟；后台任务受系统限制，长连接/定时请结合 `BGTaskScheduler` 自行调度。
- 交叉编译（Android/iOS）默认 `UVPP_BUILD_TESTS=OFF`：测试与示例是宿主可执行文件，跑不了。

## 构建与测试

```bash
cmake -S . -B build -DUVPP_BUILD_TESTS=ON -DUVPP_BUILD_EXAMPLES=ON
# 可选外部依赖：TLS 加 -DUVPP_TLS=ON（OpenSSL ≥ 3.0）；DTLS 加 -DUVPP_TLS=ON -DUVPP_DTLS=ON（复用同一 OpenSSL）；QUIC 加 -DUVPP_NGTCP2=ON（源码为 third_party submodule，树内构建，TLS 复用同一 OpenSSL 3）
cmake --build build --config Debug          # 单配置生成器去掉 --config
./build/Debug/uvpp_tests.exe                # 或 ctest --test-dir build -C Debug
./build/Debug/uvpp_tests.exe timer           # 按名字子串过滤
```

一个开关就能起 sanitizer 构型（库、测试、示例、vendored libuv 全部插桩，缺一个都会漏掉它要抓的 bug）：

```bash
cmake -S . -B build-asan -DUVPP_BUILD_TESTS=ON -DUVPP_SANITIZE=address,undefined
cmake --build build-asan --parallel && ./build-asan/uvpp_tests
# MSVC：-DUVPP_SANITIZE=address（只有 ASan），其余取值会直接报错

# TSan：全量插桩（库 + 测试驱动），必须 0 条报告。测试自己的"回调写、主线程
# 轮询读"握手走 uvpp_test::Cell/Text/Guarded，CI 门是"报告数必须为 0"
# （见 docs/DESIGN.md §17.22）。
cmake -S . -B build-tsan -DUVPP_BUILD_TESTS=ON -DUVPP_SANITIZE=thread
cmake --build build-tsan --parallel && TSAN_OPTIONS=halt_on_error=0 ./build-tsan/uvpp_tests
```

测试是自带的轻量框架（`tests/support/test_framework.h`），当前 **1389 个用例**（221 个测试套件；可选特性开关会另行注册对应测试组），覆盖：loop 任务顺序/线程归属/同步语义/停止时延、定时器、async 合并与关闭后拒绝、poll 事件掩码切换、signal 平台限制、work 取消与对象先死的场景、DNS（localhost 解析、`AI_NUMERICHOST` 不发查询、不可解析名字、20 个并发、取消只回调一次、loop 拆除时请求还在飞、resolver 先于请求销毁、后端种类断言、反向解析与非法地址）、TCP/UDP 双角色（回显、多客户端并发、连接被拒、半关闭 EOF、关闭后写被拒、UDP 空报文与选项、内核缓冲与写队列）、管道（回显、无服务端 ENOENT、重名 bind 失败、`Adopt` 接管 fd、名字回读）、句柄逃生口（`Fileno`/`NativeSocket`，无描述符的句柄返回错误）、文件 IO（定位读写、单 fd 并发块读写、vectored IO、append、sendfile、目录树 scandir/copyfile/rename、ENOENT/EBADF/EINVAL 错误码、`File` 的 RAII 关闭、`Pending()` 计数）、协程层（惰性、嵌套 `co_await` 的返回值、跨线程 `UVPP_GO` 的线程归属、`defer` 的逆序/可撤销/在协程完成与被销毁帧上执行、`Sleep` 实际等待时长与无 loop 时立即返回、`SchedYield` 真的让出 tick、`Result`/`UVPP_TRY` 的错误传播、`JoinHandle` 的 join 与 `Cancel`、`TaskGroup`/`WhenAll`/`WhenAny`、`Deadline` 超时、`Channel` 的缓冲/无缓冲/关闭语义与取消收发、`WaitGroup`/`Event`/`Mutex`、`NextSignal` 的信号投递/超时取消/句柄关闭即失败、accept 循环与半关闭、fs 协程 `ReadFile`/`WriteFile`/`EnsureDir`/`Unlink`、`RunBlocking`、`RunUntilIdle` 的退出条件、TCP 与管道回显、连接失败以错误码返回、`Lookup` 解析 localhost、TLS 握手与回显、ALPN 服务端偏好、受信证书 + 主机名通过、不受信证书/主机名不匹配被拒、1 MiB 双向传输、`WriteShared` 越界 slice 被拒）、前向纠错（配置与符号校验、单/双擦除的全部 21 种组合、XOR 只救一个、k=2..64 的实块、任意分片切分、半块 flush 的尾部、重复符号、丢块即报洞、内存上限跳洞、参数中途变更、`Expect` 钉住起点、发送/接收账目、二项尾概率、策略随丢包单调、迟滞不抖、开销预算、EWMA 估计）、过滤器（字节计数、base64 往返与坏输入、protobuf 式 varint 序列化挂载、deflate 跨消息往返与解压上限、AEAD 往返与篡改检测、中毒后不再挂起、压缩链只对明文生效、空栈原样返回、全链在内存线与真 TCP 上的回显）、消息层（`MockStream` 的灌入/部分读/一次性错误注入/半关闭即对端 EOF/关闭打断挂起读、varint 编解码与截断拒绝、长度前缀三种前缀与两种字节序、超长报文 `UV_EMSGSIZE`、无前缀读到对端关闭、行分帧剥分隔符与长度上限、codec 在真 TCP 上跨分片重组），写路径（`ByteBuffer` 追加/消费/零填充、池的 size class 复用与上限、buffer 比池活得久、`WriteV` 合并成一次写、`WriteShared` 的所有权交接、水位把慢对端的队列压住、`Drain` 在队列空时才返回/取消/流被关停时返回 `UV_ECANCELED`），HTTP（GET/1.0/close 三种复用判定、头部预算与字段数上限、畸形头四种、Content-Length 体、chunked 重组与扩展/trailer、chunked 压过 Content-Length、close-delimited 体读到 EOF、响应头序列化、流式响应自动 chunked、1.0 退化为 close、`Content-Length` 多写/少写的错误码、自动补 `Content-Length`、头注入被拒、未读体被排空且连接作废、`TakeBuffered` 交接、真 socket 上一次连接两个请求），WebSocket（RFC 样例 Accept 键、key 校验、101 与 400 两条握手路径、掩码帧解出、分片与控制帧交织、ping 自动 pong 且不外泄、未掩码帧即协议错误并回 1002、分片控制帧被拒、非法 UTF-8 回 1007、超长消息回 1009、关闭帧浮现并回显、非法关闭码、客户端掩码帧被服务端按字节解出、关闭后写入 `UV_EPIPE`、内存线上完整握手 + 回显、错误 Accept 键被拒、真 socket 上的握手与 4 KiB 回显），HTTP/WS 高层与内容编码（路由优先级与 405/404、keep-alive 复用、重定向跟随与环路上限、HEAD 只发头、handler 不响应即 500、优雅停、TLS 握手与证书校验、ws 与 wss 两条升级路径、`Accept-Encoding` 协商矩阵（q 值/`*`/identity 作下限）、gzip 与 deflate 往返、已压缩 media type 不压、handler 自设编码不被覆盖、解压炸弹与截断、HEAD 与 GET 的 `Content-Length` 一致、`permessage-deflate` 帧层双向 256 KiB、RSV1 未协商即 1002、握手协商与"对端没要求就退化成明文"、解压后仍受 `max_message_bytes` 约束），接口枚举（快照里必有环回、掩码与地址同族、MAC 要么 17 字符要么占位符、`FindByName` 命中环回、`FindFor` 对环回走回退、非法/空地址没有接口、组播入组与退组、非组播地址与未知网卡被拒、空地址报 `UV_EINVAL`、`SetMulticastInterface` 接受地址与空串、同机组播往返), socket 选项（空批次是 no-op、no_delay/keep_alive/buffer 的写入与读回、buffer 被内核放大仍不小于请求值、linger 往返、keep-alive 三旋钮读回、`reuse_port` 在 Windows 报 `UV_ENOTSUP` 而 POSIX 成功、不支持项不中断其余项、`Summary()` 指名被拒项、非法 fd 报错、句柄在 `Bind()` 前调用 `SetOptions` 得到 `UV_EBADF`、UDP 广播与缓冲、TOS 的权限依赖），循环池（3 个 worker 的线程归属与 `IndexOfCurrentThread`、`Next()` 的轮转顺序、`Post` 在两个 worker 上均分、`Metrics` 的迭代数与空闲时间、没开 `metrics_idle_time` 时 idle 恒为 0、同端口两个 `UV_TCP_REUSEPORT` 监听而第三个无 flag 的 socket 被内核拒绝、两个 worker 同端口各自 `Serve` 且 8 个客户端全部回显），主机事实（hostname/uname、四个标准目录都是绝对路径且 exe 指向测试自身、`Chdir` 往返后进程回到原处、环境变量的设置/读取/删除与"未设置 vs 空值"、环境快照含刚设的变量、`CpuInfo` 计数器在增长且 `AvailableParallelism` 不超过逻辑核数、uptime/loadavg/rss 合理、pid/ppid、空指针与空名字一律 `UV_EINVAL`），随机数（64 字节两次抽取不同且不是全零、零长度是 no-op 且不动缓冲、空指针 `UV_EINVAL`、`RandomUInt64` 的抽取互异、hex 的长度/字符集/分块路径、协程 `RandomFill` 与两路并发、协程形式的参数校验），子进程（退出码与 `ExitStatus` 文案、stdout 读到 `UV_EOF`、`OnExit` 回调、`co_await Wait()`、替换环境 + `cwd` 生效、`Kill()` 真的杀掉在跑的子进程、不存在的程序是 `UV_ENOENT` 且 loop 仍能干净关闭、stdin 管道喂给 `cat`、`type() == kProcess` 与 `raw_handle()`），时钟与编码（单调/墙上时间、`Stopwatch`、RFC 3339 的往返与越界、hex/base64/percent 的已知向量与坏输入、CRC32/CRC64 的目录值与分段串联、`HexDump` 的列位置），链路观测与限速（RTT 分位、RFC 3550 jitter、序号缺口与重排、显式与推断丢包、滑动 goodput 的淘汰、令牌桶的补充/夹取/时间倒退/退回）、流水线顺序（Stage 表驱动判定、`OuterStage` 对非消息过滤器一律帧层、四个工厂拒绝错误嵌套、`base64(encrypt(...))` 这条真实用法不被误伤、自定义过滤器默认 `kOpaque`）、两级限速（份额按 700/250/50 切分且合计等于总预算、借用单向且后台档只能靠 `background_borrows` 越权、`Refund` 退回额度且 `served` 是净放行量、`NanosUntil` 与可达额度/速率一致、一条流的写被摊到时间上、取消时一个字节都不发且额度退回、两条流共用一个预算时总耗时受同一约束）、缓存（LRU 命中即提权且淘汰最久未用、FIFO 命中不改序且覆盖值不动位置、LFU 留住高频条目并在 `Decay` 后回到同档、SLRU 扛住 200 条全量扫描后 8 条热点全在且段配额不越界、TTL 到期即不可见且 `SweepExpired` 有界、`capacity = 0` 只按 TTL 过期、move-only 值可用且命中指针在结构变更前保持稳定；W-TinyLFU 的 window 恒为 1 条且主段未满时照收、200 条全量扫描后 8 条热点一条不少且 `protected` 恒为 7、草图宽度下限 64、被拒候选不计进 `evictions`、新热点反复访问后必须能进主段、TTL/Erase/Clear 与 move-only 值行为一致；ARC 的影子命中把条目送进 T2、`p` 随影子命中自适应、200 条扫描后 T2 一条不少、`capacity = 0` 与 move-only 值）、摘要与两级校验（XXH64 对上游 libxxhash 的 17 组长度 × 2 个 seed 逐位相等、空串锚点 `0xef46db3751d8e999` 与小端字节序、9 种分块切法与一次性结果一致、`Finish()` 后自动复位可复用、SHA-256 的三条 NIST 向量与 61 字节非对齐分块、XXH3 在无上游时如实 `UV_ENOTSUP` 且 `DigestSize` 仍如实回答、`Policy` 三种模式、`Algorithms::Validate` 拒绝 32 字节的 piece 级与 8 字节的 block 级、两级失败计数互不串味）、热度统计（`Estimate` 是上界且没见过的 key 为 0、宽度参数 1 被夹到 64、TopK 降序且同分按 key 定序、100 次热点在 5 个窗口后右移 5 位掉出 TopK、20 条 key 挤 4 个候选时 `count >= 真值` 且 `count - 真值 <= error`、快照往返保持 TopK/`epoch` 且接收方容量更小时截断、五种坏快照一律 `UV_EPROTO` 且失败不留半个状态、`window_nanos = 0` 不衰减、`Clear` 清历史、候选集为 0 时 `TopK` 空而估计照旧）、三层（`StreamServer` 回显与会话计数归零、优雅停报 graceful、`max_connections` 超出即关、`ListenPipe`/`ListenKcp` 同一生命周期、`StreamClient` 对拒绝端口重试 3 次且 `dial_count` 记账、成功只花一次、`nullptr` loop 与取消、`DatagramServer` 请求/应答、无应答 `UV_ETIMEDOUT`、在途上限丢弃并计数、`Serve` 电平触发（重复 `UV_EALREADY`、停止后 `UV_EOF`）、`ws::Client` 默认值与逐次 handshake 覆盖、`StreamClient::DialPipe`/`DialKcp` 与 `Dial` 同一个入口形状、server/listener/stream 三层 `local_endpoint()` 一致、`Stream::peer_endpoint()` 与 `connection_count()` 新旧名同值）、六个命名空间（`tcp::`/`pipe::`/`kcp::`/`udp::` 各一条端到端，外加 13 条 `is_same` 静态断言钉住别名不许变成子类）、入口点契约（`nullptr` loop 一律 `UV_EINVAL`、显式 loop 的 `Listen` 真的绑定并回读端口、`Client::Create` 的 `Result` 形态、`KcpOptions` 只有一种写法（旧别名 `KcpOptions` 已删除）、`ListenOptions` 默认 backlog）、字段编解码（tag/len 三段式的往返与顺序、`0xFF`/`0x100` 的协议/扩展分界、tag 0 在读写两侧都被拒、截断的 tag/len/value、非规范 varint（`0x80 0x00`）被拒、超 32 位 tag、字段大小上限 `UV_EMSGSIZE`、字段数上限 `UV_E2BIG`、写端总额超限时整段回滚、失败后写端粘滞、重复 tag 默认拒绝而 `allow_repeated` 放行、未知 tag 解码-再编码逐字节不变、`WriteRaw` 只接受恰好一个合法字段）、端口映射（NAT-PMP 地址查询/映射/删除的字段、拒绝码映射、回显别的 internal port 的成功应答被当成「不是我的包」而不是协议错误、重传后超时、取消；PCP 映射读到分配的地址、nonce 不匹配即忽略、结果码映射、IPv6 网关明确拒绝；默认网关查询在三平台上自洽）、信令（帧的往返与长度前缀自校验/半帧 `UV_EAGAIN`/超限先报 `UV_EMSGSIZE`/头内长度不自洽即 `UV_EPROTO`、8 种消息与未知类型的逐字节往返、雪花 ID 单调且节点号落在正确位段、HMAC 票据的签发/验签/篡改/过期/换钥、内存存储的 `EEXIST`/`ENOENT`/TTL 过期、缺 `AuthVerifier` 即 `UV_ENOTSUP`、握手+心跳+路由登记、重复 `request_id` 只执行一次副作用、离线队列按原 seq 顺序补发、跨节点迁移时的 `policy`+`bye` 与 seq 重对齐、坏版本回 `error` 后关连接、超限帧直接断开、优雅关停先 `bye` 再停、`hello` 之前只认申领与握手）、资源查询与订阅（打分器的三档偏好与钳位、未知 RTT 不等于 0 延迟、票据只能花一次、报价排序 + 票据验签 + 四个结果码 + 热度计数、订阅推送 `kAdded`/`kCorrupt` 与 `seq` 去重、租期到期后不再推送）、P2P 协商与策略（转发改写（`neg_id` 注入 / `peer` 换向 / 票据清空）、同一张票只花一次、对端不在线 / 自己被禁 / 对端被阻断三种预校验、超时回 `kTimeout` 并附中继兜底、双向撤回两边都收结论、策略拉取与紧急阻断推送、三种消息的线格式往返与"声明兜底却没给地址"被拒）、P2P 单端口复用（`p2p::Socket` 的 `:0` 绑定回读/非法选项、同一个 socket 上 STUN 2x2 探测得出 endpoint-independent、NAT-PMP 映射必须用本端口且解出回显端口/外部端口/租期、KCP dial+accept 与读写共享同一端口、会话所有权归应用（撒手即退槽）、无 server 模式的 `AcceptKcp` 立刻 `UV_EINVAL`、未知报文计入 `unknown` 而不是被吞掉）、信令走 KCP + 可达性上报（`signaling::Transport`、`Reachability` 三情形、服务端 `peer_endpoint()` 与客户端数据端口必须一致、形状不合法 `kBadRequest` 拒绝且不留记录、非 TLV 的扩展体不断链）、运维面与业务线三态（快照 26 个计数器逐一往返、未知 tag 透传、畸形 varint 必须失败而不是读成 0、`Prometheus` 文本逐行合法（标签转义/前缀/数值可解析）、`stats` 请求换回完整快照且探针计数随时间变化、关掉协议面后 `kUnsupported` 而进程内导出照旧、`Deferred()` 不被假失败抢答且收件箱无残留、`Ignored()` 一秒内失败而不是等满超时、会话迁移的 `policy`+`bye` 两条都到且 `migration_target()` 非空）、集群路由（`neg_id` 归属编码与老格式退化、`forward` 帧往返与两条坏路径、`LocalRouter` 的 `kSent`/`kQueued`/`kNotOnline` 与未知节点 `UV_ENOENT`、一帧从 A 投到挂在 B 上的客户端并带上链路质量标签、跨节点协商的应答回到发起方挂起项且四处转发记账非零、节点名含 `/` 或空白即 `UV_EINVAL`）、以及一组专门针对生命周期与 UAF 的用例（2000 个句柄批量创建销毁、句柄比 loop 活得久、快速 create/close 循环），最后是分片缓存与预读（LRU 命中提升与条数预算淘汰、字节预算下 `bytes_resident` 与 `evicted_bytes` 账目闭合、超单片上限拒收且缓存不动、按块级联删除不误伤别块同内容片、顺序访问触发满窗预读、随机访问抑制预读、在途满时预读让路且需求去重、失败不推进游标、末片预读不回绕），以及块存储（写入→封块→读回、半截块 `UV_EAGAIN` 且片不齐封块失败后仍可续写、错摘要进隔离、重开恢复半截块并补完、孤儿目录隔离、已封块丢片重开即判损坏、配额 LRU 只淘汰最久没用的已封块、显式删除、`Verify` 抓位翻转），以及取片调度（按分数挑源、只对连续片组批、在途重复需求合并、失败排除刚失败的源、P2P 全失败自动回源、每源与全局在途上限、超时收回并降权、关掉回源、注销源后在途片回到队列），资源水位（`Reserve` 到硬上限拒 `UV_EMFILE` 且 `Slot` 析构归还、move 不双释放、告警越线一次且回落半线重武装、tag 归属与 `max_tags` 有界、释放不下溢、2000 句柄创建销毁后计数回基线），CDN 出片服务（有效票据出片、缺票/坏票/错 peer/错 group/过期分类、票据一次性与重放、半截块 `UV_EAGAIN`/缺块 `UV_ENOENT`、对端与全局配额、`Registry` 名额拒绝与归还、三路独立限速、上行桶空时 `throttled` 且不计 `served`），多流复用（打开→写→Accept→读、窗口写满返回 0 且读后 `kWindow` 补额、超窗只 Reset 那流、`Reset` 不伤别流、半关可回写且读尽才回收、未知流回 `kReset(UV_ENOENT)`、六种畸形报文 `UV_EPROTO`、`max_streams` 上限），以及任务编排（提交校验：空 `file_id`/零块/块号区间回绕一律 `UV_EINVAL` 且被拒的提交不占 id、优先级大者先跑而同优先级按提交序、`max_running` 满了 `StartNext` 返空、每任务在途块上限满了 `UV_EAGAIN`、失败块放回待取集合且小号优先、重试次数用尽即 `kFailed` 并带原因、`Submit` 时扫存储把已 `kSealed` 的块直接跳过（全跳过则立即 `kSuccess` 且不占并发名额）、取消幂等而终态一律 `UV_EINVAL`、上报与任务状态解耦（取消也要能推出去）、旧 `seq` 的回执被拒、失败重发按指数退避且夹到上限），以及熔断（三条触发线各自的 `Reason`、冷却期拒且后续失败不延长、半开只放一个探测且探测成功累计达标才恢复并清窗、探测失败即刻重熔并重新计时、窗口滑动后老失败不再算账、人工阻断不动熔断状态、键按 `(peer, transport)` 分开、空键与坏配置、键表 LRU 淘汰、`OpenKeys`/`Forget`），以及 STUN 完整性与主备重传（RFC 5769 §2.1 的样例请求逐字节验签、篡改覆盖字节/摘要/密码一律 `UV_EACCES`、§2.4 的 UTF-8 用户名长期凭证用 MD5 派生密钥验过、SHA-1 与 SHA-256 的编解往返、重复签名不叠加、FINGERPRINT 被重算并用逐位 CRC 独立校验且留在尾部、畸形/缺 MI/空密钥的错误码、无 TLS 构型一律 `UV_ENOTSUP`、主备切换换到第二个服务器、同一服务器上 RTO 翻倍后重传成功、全死报 `UV_ETIMEDOUT`、空列表与零重传次数被拒），以及 TURN 客户端（401 挑战后用**同一事务号**重发并签名、方法号 4 位与类位 bit4/bit8 的全组合往返、ChannelData 分帧与四种坏输入、完整一轮 Allocate→Permission→ChannelBind→通道收发→Refresh→Deallocate 且解出的对端地址不是服务器地址、口令错误报 `UV_EACCES` 且 `last_error_code == 401`、无通道时退化为 Send indication、`turn::Allocator` 喂给 `ice::Agent::GatherRelay` 后字段齐全且 `relay_pairs_skipped == 1`），以及 ICE 中继数据面与增强（两 Agent 经真 UDP 扮演的中继五元组端到端双向收发且 `chosen.local.type == kRelay`、`checks_sent == relay_checks`、`relay_pairs_skipped == 0`、数据面计数各 1；只实现 `AllocateRelay` 的分配器 → `relay_ready()` 为假、`Connect` 返 `UV_ENOENT`、`relay_pairs_skipped == 1`；ICE-Lite 侧 `checks_sent == 0` 而 `requests_answered > 0` 且两侧 Connect 都成功；`Restart()` 换凭证、保留远程候选、重收集本地、无远程凭证返 `UV_EINVAL`；死对预算触发后二次 `Connect` 不再新增检查；`turn::Allocator` 走数据面时 `permission_requests == 1`、`indications >= 1`、`relay_pairs_skipped == 0`），以及多路径评估与迁移（`PathSet` 并行探测按 RTT/丢包/带宽/成本选主备、劣化/失效自动切换与 `auto_switch=false` 策略、`PathStream` 切换取消旧流并重试挂起读且不重复数据、`MigrationCoordinator` 保持旧连接/QUIC 钩子/ICE Restart/重连切换与超时及失败回退旧路径），以及接入控制与安全策略（CIDR IPv4/IPv6/IPv4-mapped 解析、匹配与非法输入拒收，ACL 白/黑名单与默认拒绝，每标签/总连接配额与 RAII 租约，每 IP 与全局限流及被拒时全局令牌回退，`Node::Listen` 准入拒绝与租约随处理器释放，QoS 优先级权重映射且后台流量不被饿死，按标签带宽预算/退款/不限与等待时间，TLS/mTLS 配置校验、证书轮换保留旧上下文、注入时钟的到期预警、mTLS 握手成功与无证书客户端被拒），以及通用分片传输（`Range` 字节/分片/块单位与切分、裁剪、交并、切片、HTTP Range 头生成与解析、非法/多段/不可满足错误码；`PieceSource` 分片/范围回调、校验钩子、未支持与取消语义；`PieceFetcher` 并行拉取、按在途最少选源、失败换源重试、校验失败累计自动隔离与恢复、范围拆分与并行上限、预取消与在途取消、统计计数，以及与 `pcdn::Scheduler` 分片键对齐的回归，以及 P2 插件化外围能力（`Discovery` 快照刷新/版本/校验/observer/取消与 DNS provider；`Tap` 透传/采样/字节预算截断/标签过滤/错误透传；`StreamChannel` 分帧/复用与 `DatagramChannel` UDP 收发、队满丢弃与关闭语义；`rpc::` 帧编解码与畸形拒绝、TCP 一元/通知/并发/未知方法、超时与显式取消传播到慢处理器，以及 TCP 与 P2P mux 流上的回显与取消传播），以及跨场景按 tag 观测（标签化指标注册与独立差量、`ScenarioMetrics` 直接 API/快照/比率/Registry 导出、Router/Manager/ICE 事件消费与 active 非负保护、ConnectionManager 真实接线、RPC pending 请求全生命周期），KCP 64 位 conv 核心（29B 统一头/保留位拒绝、明文密文帧与 AAD、半位分配器 CSPRNG/碰撞/reseed/fail closed 与 8 线程并发无重复、PING 幂等限速/半开超时、路径验证防放大、认证优先 demux、单帧 `KcpConn` 回环/丢包重传/篡改隔离/认证源迁移保持 conv、`KcpStream` 64 位 conv 端到端与 12B FIN），以及 KCP 迁移（64 位 conv 外层头与 LE64 AAD 绑定、密文信封篡改 fail closed、认证/重放/限流/窗口边界、明文 Tag 含 Tag 0 与关闭拒绝、真实 UDP 源端口变化后密文与明文迁移把 ACK/发送重定向到新地址、明文关闭保持主地址、按 tag 指标记账），以及统一 P2P 协商（UVNP 消息逐字节往返/未知 critical 拒绝/可选透传/截断越界与上限、能力交集与伪造 modes 拒绝、初始模式优先级与 TCP/FEC、确定性选型与 tie-break、Validate 拒绝伪造明文、状态机 happy path/重复/transcript/乱序/nonce/abort/timeout/cancel；信令缓存 TTL/key 隔离/参数校验、QUIC 竞速胜出与败者取消/缓存粘性、TLS 胜出缓存、安全失败不回落、退避重试成功、全失败轮次限制与 caller cancel、caller close、keepalive 计量/超时/取消、默认适配器编译开关），以及可定制日志模板（模板编译校验与字面量花括号、字段/别名/对齐/大小写/截断/默认值、时间戳精度与格式、消息换行转义与 UTF-8 边界截断、JSON 转义/非法字节/结构化类型/敏感键脱敏/OTel 字段、KV 单键与 JSON、上下文嵌套恢复与 trace/span 自动注入、源码位置开关、traceparent 往返与非法拒绝、Console 过滤与输出、File 滚动与保留、Async Flush/三种溢出策略/幂等关闭、Multi 扇出与错误隔离、Callback、Logger::Configure 自定义目的地、Preset/Setup/SetPattern/Add*/ResetDefault、平台 Sink 不支持错误码），以及 Go 协程对标（`Channel::Range` 同步/异步、`Len/Cap`、`Select` 接收原子性与失败分支保留值、发送/睡眠竞速、default 与关闭 channel、外层取消与显式 deadline、`SelectHandle`、随机公平、`Context` 值链/父子取消/超时/原因、`Go`/`Detach`/`Join`）。

## 安装与接入

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
cmake --install build --prefix /path/to/prefix
```

装出来的东西：

```
include/uvpp/uvpp.h              全局伞头（包含十个模块伞头与 version.h）
include/uvpp/<module>.h          模块伞头（core.h / platform.h / transport.h / ... / rpc.h）
include/uvpp/version.h           版本头（唯一版本来源，含版本宏与运行时查询）
include/uvpp/<module>/*.h        十个模块的公共头（core/platform/transport/web/p2p/
                                 signaling/pcdn/resilience/observability/rpc）
include/uvpp/<module>/detail/*.h 模块内部头，不是 API 承诺
lib/cmake/uvpp/                  uvpp-config.cmake / uvpp-targets.cmake / Findlibuv.cmake
```

> v5.0.0 起公共头按模块分目录存放，旧平铺路径不再提供转发头；旧到新 include 对照见
> [`docs/LAYOUT-MAP.md`](LAYOUT-MAP.md)。

接入方只需要：

```cmake
find_package(uvpp 5.0 REQUIRED)
target_link_libraries(app PRIVATE uvpp::uvpp)
```

按需包含的三种粒度（从大到小）：`#include <uvpp/uvpp.h>`（全部模块）、`#include <uvpp/<module>.h>`（单模块伞头，例如 `#include <uvpp/transport.h>`）、`#include <uvpp/<module>/<name>.h>`（单个头，例如 `#include <uvpp/core/loop.h>`）。注意根目录 `<uvpp/transport.h>` 是模块伞头，具体类型头分散在 `<uvpp/transport/<name>.h>`；`<uvpp/p2p.h>` 与 `<uvpp/p2p/p2p.h>` 同理。

`include/uvpp/<module>/detail/` 是装出来的实现细节，不是 API 承诺，别在业务代码里直接 include。

### 动静态组合（uvpp × 第三方依赖）

`BUILD_SHARED_LIBS`（CMake 标准变量）只决定 **uvpp 本体**的产形态，`UVPP_LINK_DEPS_SHARED` 独立决定 **第三方依赖**的链接形态（默认都 OFF，即静态 uvpp + 静态依赖），四种组合都受支持：

| `BUILD_SHARED_LIBS` | `UVPP_LINK_DEPS_SHARED` | 结果 |
| --- | --- | --- |
| OFF | OFF | `libuvpp.a` + 静态 libuv/OpenSSL/zlib |
| OFF | ON | `libuvpp.a`，运行时/最终链接依赖动态 libuv（Windows 需分发 `uv.dll`）、动态 OpenSSL/zlib |
| ON | OFF | `libuvpp.so/.dylib/.dll`，第三方静态库被编入并**隐藏符号**（ELF 用 `-fvisibility=hidden` + `-Wl,--exclude-libs,ALL`，Windows 只导出 `UVPP_API`，Mach-O 依赖 hidden visibility） |
| ON | ON | `libuvpp.so/.dylib/.dll` + 动态 libuv/OpenSSL/zlib（DT_NEEDED / DLL 依赖） |

```bash
# 例：动态 uvpp + 静态依赖（单文件交付，外部只看到 libuvpp 的符号）
cmake -S . -B build -DBUILD_SHARED_LIBS=ON -DUVPP_LINK_DEPS_SHARED=OFF
# 例：静态 uvpp + 动态 libuv
cmake -S . -B build -DBUILD_SHARED_LIBS=OFF -DUVPP_LINK_DEPS_SHARED=ON
```

平台回落规则（配置日志会打印实际生效的形态）：

- 内置/拉取的 libuv 由 `UVPP_LINK_DEPS_SHARED` 驱动 `LIBUV_BUILD_SHARED` 和 `uv`/`uv_a` 目标选择；`UVPP_LIBUV_PROVIDER=system` 时沿用系统提供的类型，请求与实得不同会给出提示。
- OpenSSL、zlib 按 `UVPP_LINK_DEPS_SHARED` 优先查找静态或动态库；找不到时自动回落到另一种并在 configure 阶段说明。
- **Apple 平台**没有 `--exclude-libs`，共享 uvpp + 静态第三方依赖无法可靠地从动态导出表剔除静态归档符号，因此自动回落为共享 OpenSSL/zlib（libuv 仍通过 hidden visibility 静态内嵌）；MSVC 只导出显式 `__declspec(dllexport)` 的符号，无需额外处理。
- 动态 uvpp 链接静态 libuv 时，libuv 的 `uv_*` 符号被隐藏，消费者即使按包配置再链接静态/动态 libuv 也不会与内嵌副本发生符号/ODR 冲突；公共头文件包含 `<uv.h>`，因此 `libuv::libuv` 仍在包接口中（消费者可直接调用 libuv API）。
- `tests/package-consumer/` 是只靠 `CMAKE_PREFIX_PATH` 就能 configure 的最小消费者，CI 的 `install-and-consume` 作业会验证安装导出。

### 共享库与符号可见性

默认构建静态库（所有符号可见、链接器丢弃未用的部分）。需要 `.so`/`.dll` 时：

```bash
cmake -S . -B build -DBUILD_SHARED_LIBS=ON
```

打开后 uvpp 走**显式导出**：公共类型在头文件里用 `UVPP_API` 标注，Windows 上是 `dllexport/dllimport`（不再用把内部符号一起导出的 `WINDOWS_EXPORT_ALL_SYMBOLS`），ELF/Mach-O 上以 `-fvisibility=hidden` 编译、只有标了 `UVPP_API` 的符号导出。这也是一道自检：漏标的函数在消费者链接时会立刻变成未定义符号。

## 统一二进制编解码工具 `util::codec`

`include/uvpp/core/util/codec.h`（`<uvpp/core.h>` / `<uvpp/uvpp.h>` 已收录）提供协议头、TLV、KCP/P2P 字段等
二进制序列化场景的统一工具，零第三方依赖、无 C++ 异常、公共头不依赖 libuv：

```cpp
#include <uvpp/core.h>

std::array<std::uint8_t, 128> buf{};
uvpp::util::codec::writer w(buf);
w.u32_be(1234).u16_le(7).string("hello").vector_be<std::int32_t>(ids);
if (!w.ok()) { /* UV_ENOBUFS / UV_EMSGSIZE / UV_E2BIG ... */ }

uvpp::util::codec::reader r(std::span<const std::uint8_t>(buf.data(), w.size()));
auto v = r.u32_be();              // Result<uint32_t>
auto s = r.string();              // Result<std::string_view>，指向输入 buffer
auto vec = r.vector_be<std::int32_t>();
```

- 命名统一为“类型/容器名在前，`_be`/`_le` 后缀”：多字节标量如 `u32_be`/`i64_le`/`f64_be`，容器如 `vector_be`/`map_le`；单字节 `u8`/`i8`、`bytes`/`raw_bytes`/`string` 不区分大小端、不带后缀；LEB128 varint 严格模式拒绝非规范编码；
- `writer` 为 sticky error；`writer::measuring()` / `measure(fn)` 只测长度不写/不分配；
- `reader` 单次读取失败回滚游标；`CodecLimits` 提供总字节、字符串、容器元素数、嵌套深度硬上限；
- 容器 `vector/set/map/unordered_set/unordered_map` 统一 `varint 元素数 + 逐元素`，带 `_be`/`_le` 后缀；
- 不做反射/schema/压缩/加密；复杂业务消息仍走 TLV 或可选 Protobuf 插件。详见 `docs/PLAN-CODEC.md`。

## 元数据存储（可选插件）

核心只定义 `store::MetadataStore`（`#include <uvpp/core/store.h>`），默认构型不链接任何数据库；`OpenStore()` 按编译进来的插件选择后端：

```cpp
#include <uvpp/core.h>
uvpp::store::StoreOptions opts;
opts.backend = uvpp::store::Backend::kMemory;  // 或 kSqlite / kSqlCipher / kAuto
auto store = uvpp::store::OpenStore(opts);     // Result<shared_ptr<MetadataStore>>
if (!store) { /* UV_ENOTSUP / UV_EINVAL ... */ }
```

- `-DUVPP_PLUGIN_STORE_SQLITE=ON`：启用 SQLite 持久化插件（编译内置 `third_party/sqlite3` 3.55.0 amalgamation，默认持久化后端）
- `-DUVPP_PLUGIN_STORE_SQLCIPHER=ON`：启用 SQLCipher 加密插件（编译内置 `third_party/sqlcipher` 4.22.0 amalgamation + OpenSSL Crypto；与 SQLite 互斥；密钥由调用方通过 `StoreOptions::encryption_key` 运行时传入，不落盘/不打印）
- `-DUVPP_PCDN_NODE_CACHE=ON`：PCDN 块缓存，需开启 `UVPP_PLUGIN_STORE_SQLITE` 或 `UVPP_PLUGIN_STORE_SQLCIPHER` 之一；`block_meta` 走同一个 `uvpp::sql` 封装
- `-DUVPP_STORE=OFF` 或各插件 `OFF`：裁剪对应实现，请求未编译后端返回 `UV_ENOTSUP`

接口为同步/线程安全，长事务请放工作线程；详见 `docs/PLAN-METADATA-STORE.md`。

## 目录结构

```
include/uvpp/     公共头按模块目录组织：uvpp.h 全局伞头、<module>.h 十个模块伞头、version.h 版本头，
                  以及 core/ platform/ transport/ web/ p2p/ signaling/ pcdn/ resilience/ observability/ rpc/ 十个模块；
                  旧 include/uvpp/<name>.h 路径在 v5.0.0 已直接迁移，不提供转发头（见 docs/LAYOUT-MAP.md）
src/              实现按同名模块目录组织，内部头在 src/<module>/detail/
tests/            unit/<module>/ 单元测试、integration/ 跨模块测试、support/ 测试夹具、package-consumer/
examples/         54 个示例按 examples/<module>/ 归位
cmake/            modules/<module>.cmake（十模块源码清单）、Findlibuv.cmake、包配置模板、toolchains/
docs/             DESIGN.md 与各模块设计/计划文档（含 LAYOUT-MAP.md 与 PLAN-PROJECT-LAYOUT.md）
benchmarks/       离线基准（cache_trace：命中率对比，`-DUVPP_BUILD_BENCHMARKS=ON`）
scripts/          build/、cross/、ci/（check_layers.py 校验模块路径与依赖方向）
CHANGELOG.md      按版本记录的变更（3.0.0 起）
```

## 明确不做的事

- 不接管子进程、终端与文件变更监听（`uv_spawn`、`uv_tty`、`uv_fs_event`）——需要这些请在 uvpp 之上再包一层，或等后续的 `uvpp_spawn` 可选模块（`uv_pipe_t` 已在 2.2 覆盖，它是 `uv_spawn` 的前置条件）。
- 不做 Promise/Future 风格的 API：`std::future` 需要线程来等待，和单线程 loop 是反的。异步表达用上面的 `co_await` 协程层，或者直接用回调 + `Cancel()`。
- 不做常驻 `StreamReader`（"后台一直读、前方走队列"）：会让"谁拥有缓冲"变成第二个生命周期问题。`Read()` 每次一块 + `ReadExactly`/`ReadUntil` 的残留缓冲已经覆盖分帧需求。`Write()` 仍是拷贝语义（libuv 的 `uv_write` 拷贝到请求里）：零拷贝版本要调用方保证缓冲活到写完，等 `Buffer`/写请求池落地再谈。
- 不做 M:N 调度器（把 N 个 loop 上的协程搬来搬去）：协程帧与句柄、loop、线程都强绑定，跨 loop 迁移就是 `uv_*` 层面的不支持，包一层也变不出来。
- 不做 `ping` / `tracert`：`uv_poll` 能等到 ICMP 原始套接字可读，但收发 ICMP、构造/校验报文、TTL 递减与路由推断都是网络诊断模块的活，不属于"libuv 的 C++ 壳"。真的需要时用 `Tcp/Udp` + `RawSocket` 的建议方案见 DESIGN §18。
- 不把日志后端绑定到核心：`log::` 只提供 `Sink` 抽象，内置输出收敛为 `ConsoleSink` 与 `FileSink`（文件输出默认启用 mmap WAL）；业务可随时替换自定义 Sink，核心不硬链日志库。
- 不做跨 loop 的句柄迁移（libuv 不支持）。
- 不隐藏线程规则：除了上表列出的接口，其余都要求 loop 线程，uvpp 用 `IsLoopThread()` 显式暴露而不是猜测。

## 已落地：分布式信令与 PCDN-P2P 能力（v3.26–v3.64）

`docs/PLAN-SIGNALING.md`、`docs/PLAN-PCDN.md` 与 `docs/PLAN-HARDENING.md` 中的计划版本均已实现并标记完成（逐版记录见 `CHANGELOG.md`）：

- **信令与组网**：`tlv::`、`signaling::`（帧/会话/目录同步/查询订阅/协商/策略/运维面/集群路由）、`p2p::Socket` 单端口复用、`stun::`（含 MESSAGE-INTEGRITY 与主备重传）、`ice::`（含 Lite、Restart、relay 数据面与候选对预算）、`turn::` 客户端、`nat::`（NAT-PMP/PCP）。
- **PCDN 与加固**：`hash::`/`verify::` 两级校验、`piece::Cache`/`Reader`、`block::Store`、`pcdn::Scheduler`/`Server`、`deploy::TaskManager`、`resource::Registry`、`p2p::Mux`、`circuit::Breaker`、`config::SnapshotStore`、`transport::Router`、`probe::`、`watchdog`/`chaos` 测试注入，以及 TLS 轮换/多证书、WFQ/pacing、Path MTU、TraceId 等生产加固能力。
- **QUIC**：`-DUVPP_NGTCP2=ON` 在树内构建 ngtcp2（+ picotls，TLS 统一 OpenSSL 3；picoquic 已于 v7.24.11 移除），实测对比见 `docs/QUIC-EVAL.md` 与 `docs/QUIC-SHARED-SOCKET.md`；关闭开关时核心零 QUIC 依赖。
- **可观测性（v3.61–v3.64）**：统一日志抽象、自研 mmap 日志插件、无依赖指标框架，以及 Router / 分片缓存 / ICE 的真实指标接线（见上文「日志与指标」）。

各版本验收条件、设计取舍与遗留限制分别见 `docs/PLAN-SIGNALING.md`、`docs/PLAN-PCDN.md`、`docs/PLAN-HARDENING.md` 与 `docs/DESIGN.md`。

### 可靠性与安全护栏（`include/uvpp/signaling/reliability.h`、`include/uvpp/signaling/guard.h`，L8 v6.7.0）

| 类型 | 用途 | 关键字段 / 方法 |
| --- | --- | --- |
| `ReliabilityKeys` | `sig:processed:{client_msg_id}` / `sig:nonce:{hex}` 键名 | `Processed()`、`Nonce()`、`prefix` |
| `IdempotencyStore` | 上行幂等接口（24 h） | `Begin()`、`Commit()`、`Abort()`、`Lookup()`、`PurgeExpired()` |
| `MemoryIdempotencyStore` | 进程内参考实现 | 三态 `kNew`/`kDuplicate`/`kInFlight`，`in_flight_ttl`、`max_entries` 淘汰 |
| `SeqWindow` | 每作用域序号窗口 / 缺口判定 | `Observe(scope, seq, now_ms)` → `SeqAdvance`；`ResetScope()`、`LastDelivered()`、`RequiresResync()` |
| `ThreeTierRateLimiter` | 服务端 / 连接 / 租户三档令牌桶 | `Allow(conn, tenant, now_ms)` → `RateDecision{allowed, tier, retry_after_ms, code}` |
| `NonceReplayGuard` | ±5 min nonce 防重放 | `Check()`、`CheckAt()` → `kFresh`/`kReplay`/`kExpired`/`kInvalid` |
| `TraceIds` | `trace_id`/`span_id` 生成、解析、格式化 | `New()`、`Parse()`（含 W3C `traceparent`）、`Format()`、`ToTraceparent()`、`Ensure()` |
| `LogRedactor` | 核心日志脱敏 | `Peer()`、`Session()`、`PacketSummary()`、`TenantPacketSummary()`（不含 payload） |
| `SignalingGuard` | 组合准入门面 | `AdmitRegister()`、`OnTenantPacket()`、`CompleteTenantPacket()`、`FailTenantPacket()`、`ResyncScope()` |

```cpp
uvpp::signaling::SignalingGuard guard;  // 默认：连接 20/s、租户 200/s、服务端 10000/s

auto admit = guard.AdmitRegister(conn_key, tenant_id, nonce, header.timestamp_ms, now_ms);
if (!admit.allowed) {
  // admit.error.code == RATE_LIMITED(4001) 时带 retry_after_ms；nonce 重放回 PEER_AUTH_FAILED(2001)
  return admit.error;
}

auto outcome = guard.OnTenantPacket(scope, tenant_packet, now_ms);
switch (outcome.seq.event) {
  case uvpp::signaling::SeqEvent::kInOrder: {
    auto result = Handle(tenant_packet);           // 业务
    guard.CompleteTenantPacket(tenant_packet.header.client_msg_id, result, now_ms);
    break;
  }
  case uvpp::signaling::SeqEvent::kDuplicate:      // 回放 outcome.idempotency.result
  case uvpp::signaling::SeqEvent::kGap:            // 按 missing_from/missing_count 补拉后重放
  case uvpp::signaling::SeqEvent::kResyncRequired: // 要求客户端全量 resync，之后 ResyncScope()
  case uvpp::signaling::SeqEvent::kInvalid:        // 回错误
    break;
}
```

### 进程外壳与健康/指标（`include/uvpp/signaling/uvppd_daemon.h`，L9 第一片 v7.4.0）

| 类型 | 用途 | 关键字段 / 方法 |
| --- | --- | --- |
| `UvppdOptions` | 一个进程的完整装配参数 | `node_id`/`region`、`tls_tcp_bind`+`tls`、`wss_bind`+`wss_path`+`wss_tls`、`max_connections`、`heartbeat_interval`/`heartbeat_timeout`、`endpoint_list_version`+`endpoints`、`rate_limit`、`drain`、`shutdown_grace`、`redaction_salt`、`install_signals`/`include_sigint` |
| `UvppdHealth` | `/healthz` 的返回体 | `status`（`starting`/`ok`/`draining`/`stopped`）、`phase`、`serving`、`connections`、`uptime_ms`、`node_id`、`version`、`healthy()` |
| `UvppdDaemon` | Access + Signaling 同进程外壳 | `Create()`、`Start()`、`Stop(reason)`（`UvppdOptions::on_drain_start` 在置 `stopping_` 后同步调一次）、`InstallSignalHandlers(bool stop_loop_after_drain = true)`、`AcceptStream()`（排空期返回 `UV_ECANCELED` 并关流）、`accepting_new_connections()`、`health()`、`MetricsText()`、`access()`/`sessions()`/`guard()`/`lifecycle()`/`options()`/`loop()`、`HandlePacket()` |

```cpp
uvpp::signaling::UvppdOptions options;
options.node_id = "sig-xa-01";
options.region  = "cn-xa";
options.tls_tcp_bind = uvpp::Endpoint::Parse("0.0.0.0:8443");
options.tls = tls_context;                       // 不传 = 不监听该传输
options.shutdown_grace = std::chrono::seconds(5);
options.install_signals = true;                  // SIGTERM/SIGINT → Stop("sigterm")

auto daemon = uvpp::signaling::UvppdDaemon::Create(loop, options, authenticator);
if (!daemon) return daemon.error();
(void)uvpp::Spawn(loop, [&]() -> uvpp::Task<void> {
  co_await daemon->Start();
  co_return;
}());

// 接入层（TCP/TLS accept、WSS upgrade、QUIC accepted stream）把 Stream 交进来：
(void)uvpp::Spawn(loop, daemon->AcceptStream(uvpp::signaling::wire::TransportType::kTlsTcp, stream));

// 探活与抓取：
auto health = daemon->health();     // health.status == "ok" → 200，否则 LB 摘流
std::string metrics = daemon->MetricsText();   // Prometheus text/plain
```

被拒帧统一回 `wire::Error{kRateLimited, retryable=true, retry_after_ms}`；`uvppd_rate_limited`、
`uvppd_guard_limited_server`、`uvppd_guard_limited_tenant`、`uvppd_guard_allowed` 四个计数可区分
「哪一档在限」。`Stop()` 幂等，二次调用回 `UV_EALREADY`；健康检查在排空期返回 `draining`。

### `uvppd` 命令行与 WSS 前端（`apps/uvppd`，L9 第二/三片 v7.8.0 / v7.9.0）

| 参数 | 作用 |
| --- | --- |
| `--node-id` / `--region` | 节点身份，进 `/healthz` 与 `uvppd_access_phase_info{node=...}` |
| `--listen <ip:port>` | 信令 TLS/TCP 监听；**必须**配 `--cert`/`--key`，否则拒绝启动 |
| `--wss-listen <ip:port>` | 浏览器 WSS 监听；复用同一份 `TlsContext`（`--cert`/`--key`） |
| `--wss-path <path>` | WebSocket 升级路径，默认 `/ws` |
| `TransportDialers::Default(loop, policy)` | 默认拨号器（竞速用） | `tls_tcp`：`Dialer` + `TlsStream::Handshake`，验 ALPN；`quic`：`UVPP_NGTCP2=ON` 时是自己一条 UDP socket + `Ngtcp2Backend`（`Connect()` → `ready()` 才算握上，ALPN 不符 `UV_EACCES`，超时取 `RacePolicy.handshake_timeout`），否则 `UV_ENOTSUP`。**`quic_endpoint` 是通配地址（`0.0.0.0`/`[::]`）时直接 `UV_EINVAL`**：当目的地发得出去，回程会被当成另一条路径丢弃 |
| `uvppload --transport tls\|quic` | 压测客户端选传输 | `tls`（默认，TLS/TCP 信令口）或 `quic`（QUIC 信令口，需 `UVPP_NGTCP2=ON`；否则退出码 2）。`--alpn` 缺省按传输取 `uvpp/1` / `uvpp-signal/1`。报告里 `connect` 在 QUIC 下是 UDP 绑定（无 RTT），建连成本全在 `tls` 列（`Connect()` → `ready()`） |
| `uvppload --race-endpoint tls://h:p` / `quic://h:p`（可重复） | 竞速模式 | 同一批候选交给 `RaceClient`（默认 dialer + 默认 L1 wire handshake/register），只报 `race_ms` p50/p95/p99、各传输胜率与输家去向（cancelled/dial/handshake/register/circuit），不跑房间/心跳场景。ALPN 缺省 `uvpp-signal/1`——`uvppd` 的 TLS/TCP 口与 QUIC 口都挂这个，写成 `uvpp/1` 会被竞速 dialer 的 ALPN 校验拒成 `UV_EACCES`；`--alpn` 才是显式覆盖 |
| `uvppload --race-hold` | 竞速冠军承载场景 | 一条连接只比一次，赢下冠军后在**冠军连接**上继续跑注册后的场景（进房/心跳/announce/保持期，时长取 `--seconds`），报告先打竞速分布再打场景报告。它证明的是"竞速选出来的连接能不能承载业务"，而不只是"谁先握手" |
| `uvppd_quic_*`（13 个） | QUIC 入口的 Prometheus 计数 | `datagrams_in/out`、`bytes_in/out`、`connections_created/ready/accepted/closed`、`rejected_over_cap/unroutable/not_initial`、`handshake_timeouts`、`send_errors`；由 `apps/uvppd` 通过 `UvppdDaemon::SetMetricsAppender` 挂进同一个 `/metrics` |
| `--quic-listen <ip:port>` | QUIC 客户端入口（一条 UDP socket，按 CID 分派到各连接）；复用 `--cert`/`--key`，需 `UVPP_NGTCP2=ON` 构建，否则拒绝启动。`accept` 走 `AcceptStream(kQuic, …)`，与另外两条入口同一个 daemon |
| `--admin-listen <ip:port>` | 运维面：`/healthz`、`/readyz`、`/metrics` |
| `--redis-url <host:port>` | 用 Redis 承载 `sig:session`/`sig:conn`；需 `UVPP_REDIS=ON` 构建，否则拒绝启动 |
| `--max-connections` / `--shutdown-grace-ms` / `--heartbeat-timeout-ms` | 装配参数透传 |
| `--config <file>` | `key = value`（`listen`/`wss_listen`/`wss_path`/`quic_listen` 等同上），命令行覆盖文件 |
| `--version` / `--help` | 版本（`UVPP_VERSION_STRING`）与用法 |

WSS 前端在 app 内自建，不进库：

```cpp
uvpp::http::ServerOptions server_options;
server_options.tls = tls;                                   // 与 --listen 同一份 TlsContext
server_options.server_header = std::string("uvppd/") + UVPP_VERSION_STRING;
server_options.websocket_options.subprotocols.push_back("uvpp-signal");   // 101 必须回显

auto listened = uvpp::http::Server::Listen(loop, Endpoint::Parse("0.0.0.0:8444"), server_options);
(*listened)->OnWebSocket("/ws", [daemon](uvpp::http::RequestContext&,
                                         std::shared_ptr<uvpp::ws::Connection> socket)
                                    -> uvpp::Task<void> {
  auto adapter = uvpp::transport::WsStreamAdapter::Create(std::move(socket));
  co_await daemon->AcceptStream(uvpp::signaling::wire::TransportType::kWss, adapter);
});
```

WSS 上「一条消息 = 一个帧」（`FrameDecoder(kWss)` 不加长度前缀），`hello`→`register`→
`tenant message` 与 TLS/TCP 面同一套状态机；`OnWebSocket` 在 101 之后才执行，握手期拒
`Origin`/子协议需走 `signaling::WssGateway` 路线，进程内不做。

### signaling Redis 介质（`include/uvpp/signaling/redis_media.h`，L9 第四片 v7.11.0）

仅在 `UVPP_HAS_REDIS=1` 时声明与编译。

| 类型 | 用途 | 关键方法 |
| --- | --- | --- |
| `SignalingMediaKeys` | 键名构造 | `prefix`（默认 `sig`）、`Session(session_id)` → `sig:session:{16hex}`、`Conn(client)` → `sig:conn:{16hex}` |
| `RedisAccessSessionStore` | `AccessSessionStore` 的 Redis 实现 | `CreateWithExecutor(exec, ttl)` / `Create(client, ttl)`、`Save/Load/Remove` |
| `RedisConnRegistry` | `sig:conn` 连接身份与 CAS 接管 | `Claim(client, identity)` → `ConnClaim`、`Touch`、`ReleaseIfOwner`、`Lookup` |
| `PlannedRedisCommand` | 拥有 argv 的命令计划 | `ToCommand(planned)`（`planned` 必须比 `Command` 活得久） |
| `SignalingRedisExecutor` | 执行端口 | `ClientSignalingRedisExecutor(client)` 为生产实现 |
| `SignalingMediaKeys::ClientIdForPeer(peer_id)` | `sig:conn` 的键：SHA-256(peer) 前 8 字节 → 16 hex | `ConnForPeer(peer_id)` 直接给键名 |
| `ConnLease` | 注册认领 / 心跳续期 / 断开按 owner 释放 / 接管踢线（L9 第五片 v7.13.0） | `Create(registry, ConnLeaseOptions)`、`OnRegistered/OnHeartbeat/OnClosed`、`stats()` |

```cpp
// 会话：一条 EVAL 完成 HSET + PEXPIRE，7 d TTL。
auto store = uvpp::signaling::RedisAccessSessionStore::Create(redis_client);
CHECK_TRUE(co_await store->Load("sig:session:00000000000000ab"));   // 缺失 → UV_ENOENT

// 连接身份：Claim 原子接管，返回前主供 KickNotify 判定。
auto conns = uvpp::signaling::RedisConnRegistry::Create(redis_client);
uvpp::signaling::ConnIdentity identity;
identity.connection_id = "c2";
identity.node = "sig-xa-01";
identity.transport = "tls";
identity.updated_ms = now_ms;
auto claim = co_await conns->Claim(client_id, identity);
if (claim && claim->taken_over) { /* 给 claim->previous_connection_id 发 KickNotify */ }

// 断开时按 owner 释放：旧连接删不掉新路由（验收点 7）。
auto removed = co_await conns->ReleaseIfOwner(client_id, "c2");   // false = 已被接管
```

`Load` 区分两种失败：`HGETALL` 空数组 → `UV_ENOENT`（键不存在，客户端应重注册）；
键存在但缺 `session_id` / 字段类型不对 → `UV_EIO`（坏值，重试无用）。

连接租约把「什么时候认领、什么时候踢人」收进一个对象，daemon 只负责在三个时机调用它：

```cpp
uvpp::signaling::ConnLeaseOptions lease_options;
lease_options.node = "sig-xa-01";           // 只踢本节点的旧连接
lease_options.kick = [&](std::string_view node, std::string_view conn) {
  if (node == "sig-xa-01") daemon->KickConnection(conn);   // KickNotify{reason="takeover"}
};
auto lease = uvpp::signaling::ConnLease::Create(conns, lease_options);

// 注册成功：Claim；返回 taken_over 且前主是本节点 → 触发 kick
co_await lease->OnRegistered(peer_id, connection_id, session_id, "tls", now_ms);

// 心跳：Touch；false = 路由已被别处接管，让该连接重注册或断开
if (!co_await lease->OnHeartbeat(peer_id, connection_id, now_ms)) { /* touch_misses++ */ }

// 断开（AccessOptions::on_closed）：只有 owner 仍是自己才删；旧连接删不掉新路由
co_await lease->OnClosed(peer_id, connection_id);
```

`ConnLease::stats()` 的 `claims`/`takeovers`/`touches`/`touch_misses`/`releases`/`release_skipped`
在 daemon 里映射为 `uvppd_conn_claims`/`uvppd_conn_takeovers`/`uvppd_conn_touch_misses`/
`uvppd_conn_release_skipped`。踢线只覆盖同节点（`UvppdDaemon::KickConnection` 走本地连接表），
跨节点接管等对端心跳 `Touch` 失败后自行重注册。

### 跨节点踢线通道（`kick_channel.h`，L9 第十片 v7.18.3）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `KickNotice` | 一条接管通知 | `node_id`（空=广播）、`connection_id`、`peer_id`、`session_id`、`reason` |
| `KickChannelName(keys)` | 频道名 | 默认 `sig:kick`；`keys.prefix` 可改前缀 |
| `EncodeKickNotice` / `DecodeKickNotice` | 二进制安全编解码 | 每字段 `"<len>:<bytes>"`；反解必须正好读完，否则 `UV_EPROTO` |
| `PlanKickPublish(notice, keys)` | `PUBLISH` 命令计划 | `command.argv = {"PUBLISH", channel, payload}` |
| `KickPublisher` | 发布端 | `Create(client, keys)` / `CreateWithExecutor(executor, keys)`、`Publish(notice)` → 订阅者数 |
| `KickSubscriber` | 订阅端 | `Create(subscriber, handler, keys)`、`Run(token)`；脏消息记 `dropped()` 后继续，`kind != kMessage` 跳过 |
| `UvppdOptions::kick_publisher` / `kick_source` | daemon 接线 | 发布端发 `sig:kick`；订阅连接由 `Create()` 包成 `KickSubscriber`，回调打本节点 `KickLocalConnection` |

指标：`uvppd_conn_cross_node_takeovers`、`uvppd_kick_published_failures`、`uvppd_kick_received`、
`uvppd_kick_channel_errors`，以及自愈相关的 `uvppd_kick_reconnects` / `uvppd_kick_dial_failures` /
`uvppd_kick_dropped`（见下节）。

`UvppdDaemon::AttachKickSource(std::shared_ptr<store::redis::Subscriber>)` → `Result<void>`
（L9 第十一片 v7.19.0）把订阅连接从"options 里给一个"改成"运行时接一根"：内部建
`KickSubscriber` 并起消费循环，空参 `UV_EINVAL`、重复接 `UV_EALREADY`。给了
`UvppdOptions::kick_source` 时 `Create()` 会自己调它；进程入口更适合用 `AttachKickSource`
——订阅连接要独占，且要在 `Start()` 之前就位。

### 断线自愈（L9 第十二片 v7.19.1）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `KickReconnectOptions` | 退避策略 | `base_delay{200ms}` / `max_delay{10s}` / `max_attempts{0=不限}` |
| `KickReconnectDelay(attempt, options)` | 第 N 次重连前的等待 | `base * 2^attempt` 封顶 `max_delay`；`base <= 0` 当 1 ms；大 attempt 不溢出 |
| `KickSubscriber::RunForever(dialer, options, token)` | 断线自愈的主循环 | 出错 → 退避 → `dialer()` → `Subscriber::Reattach()` → 继续读；`UV_ECANCELED` 直返；`dialer` 为空退化成一次 `Run()` |
| `KickSubscriber::reconnects()` / `dial_failures()` / `dropped()` | 自愈与脏帧计数 | `reconnects` 只算 `Reattach` 成功的那次 |
| `UvppdDaemon::AttachKickChannel(endpoint, conn_options, dial_options, options)` | 一行接上通道并自愈 | 空/非法 endpoint `UV_EINVAL`、已接过 `UV_EALREADY`；首次 Dial 失败也重试 |
| `scripts/dev/fake_redis_pubsub.py` | 无 Redis 时的冒烟夹具 | 回 `SUBSCRIBE` 确认 → 推一条 `message` → 掐断，用来验重连 |

```cpp
// apps/uvppd/main.cc 的形态：daemon 自己拨独占连接，断线自己接回来。
Connection::Options kick_options;              // 具名局部量：GCC 11.4 协程不接受临时量
Connection::DialOptions kick_dial;
daemon->AttachKickChannel(config.redis_url, kick_options, kick_dial);
// 之后：uvppd_kick_reconnects / uvppd_kick_dial_failures / uvppd_kick_dropped 观测自愈。
```

### 租户上行消息分发（`tenant_dispatch.h`，L9 第八片 v7.17.0）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `DecodeTenantRequest(packet)` | 把 `kTenantMessage` 的外层帧解成 `wire::TenantPacket` | 类型不对 `UV_EINVAL`，payload 解不开 `UV_EPROTO` |
| `BuildTenantReply(request, outcome, result)` | 准入结论 → 回包（`Ack` / `Error`） | `process`/`duplicate` → `Ack{code=0,message=result}`；`gap` → `Error{retryable=true}`；其余原样 `Error` |
| `UvppdOptions::on_tenant_message` | 租户包的业务处理点 | `std::function<Task<Result<std::string>>(shared_ptr<AccessConnection>, const wire::TenantPacket&)>`；返回值进 ACK 并作为幂等回放结果 |
| `UvppdOptions::idempotency`（`UVPP_HAS_REDIS`） | 异步幂等端口 | 非空时 daemon 自建 `SignalingGuardAsync`，租户包准入走协程；为空走 `SignalingGuard` 同步幂等 |
| `UvppdDaemon::DispatchTenantPacket` | 进程内的四步接线 | 解 → 准入 → 交业务 → 回包；`HandlePacket` 对 `kTenantMessage` 直接转给它，不再下沉会话层 |

```cpp
UvppdOptions options;
options.on_tenant_message = [](std::shared_ptr<AccessConnection> connection,
                               const wire::TenantPacket& tenant)
    -> Task<Result<std::string>> {
  // tenant.header.client_msg_id / tenant_seq 已由 guard 去重与排序，这里只写业务。
  co_return std::string("ok");
};
auto daemon = uvpp::signaling::UvppdDaemon::Create(loop, options, authenticator);
```

指标：`uvppd_tenant_dispatched`（交给业务并成功提交）、`uvppd_tenant_duplicate`（幂等回放）、
`uvppd_tenant_rejected`（解码失败 / 缺口 / 无业务点 / 业务失败 / 幂等提交失败）。

### 房间与进程内扇出（`room_service.h`，L9 第十五片 v7.20.0）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `IsRoomControlMsgType(type)` | `tenant_msg_type` 是否 `room.join` / `room.leave` / `room.fanout` | 命中时由进程外壳处理，不进 `on_tenant_message` |
| `RoomIdOf(packet)` | 从 `TenantHeader.ext["room_id"]` 取房间号 | 缺键返回空串（调用方据此回 `UV_EINVAL`） |
| `RoomService::Create(connections, options)` | 建服务 | `connections` 必须是 `AccessServer::connections()` 的地址，空 → `UV_EINVAL` |
| `Join(room_id, peer_id)` / `Leave(...)` | 进/退房 | 空参 `UV_EINVAL`；容量满 `UV_ENOSPC`；重复进房幂等（`join_duplicates` 计数） |
| `Announce(room_id, sender, tenant_id, app_id, tenant_packet, now_ms)` | 把上行的 `TenantPacket` **原字节**扇出给除发送者外的成员 | 空房间是成功的空操作；`max_fanout_per_message` 之外的成员只计 `over_cap` |
| `DropPeer(peer_id)` | 连接关闭时按 peer 退房 | 返回退出的房间数；幂等 |
| `RoomActionResult::Describe()` | 就是回给客户端的 `Ack.message` | `room=… members=… delivered=… dropped=… offline=… rejected=… over_cap=…` |
| `UvppdOptions::enable_rooms` / `room_options` | 让 `uvppd` 承载房间 | 关掉时 `room.*` 照旧落到业务钩子（老行为不变） |

`RoomServiceOptions`：`max_rooms=4096`、`max_members_per_room=8192`、`max_rooms_per_peer=32`、
`max_fanout_per_message=8192`、`deliver_flags=kPushFlagDroppable`、`deliver_ttl=0`。

```cpp
UvppdOptions options;
options.enable_rooms = true;                       // uvppd --rooms
options.room_options.max_members_per_room = 4096;
auto daemon = uvpp::signaling::UvppdDaemon::Create(loop, options, authenticator);
// 客户端：kTenantMessage，header.tenant_msg_type="room.join"，ext["room_id"]="room-1"
```

指标：`uvppd_rooms` / `uvppd_room_members`（gauge）、`uvppd_room_joins` / `_join_duplicates` /
`_join_rejected` / `_leaves` / `_announces` / `_fanout_frames` / `_fanout_delivered` /
`_fanout_dropped` / `_fanout_offline` / `_fanout_rejected` / `_fanout_over_cap` /
`_members_evicted`（counter）。`uvppd --rooms --room-max-members N`、
`uvppd --tenant-rate-limit N --tenant-burst N` 是配套开关。

### 跨节点房间目录与扇出（`room_directory.h` / `room_remote.h`，L9 第十六片 v7.21.0）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `RoomMemberKey(tenant, room)` | 复合房间键 `"{tenant}/{room}"`，也是 `PushCoordinator` 的 `target_id` | 空租户退化成 `"{room}"` |
| `RoomDirectoryKeys` | `sig:room:{t}/{r}` / `sig:proom:{t}/{p}` 键名 | `Room()`、`Peer()`、`Prefixed(room_key)` |
| `RoomDirectory` | 成员表权威来源，**同时是** `PushRoomMemberProvider` | `Join/Leave/RoomMembers/PeerRooms/Members` 全协程；公开层在调用点把 `string_view` 拷成拥有型参数 |
| `MemoryRoomDirectory` | 单节点实现 | `room_count()`、`peer_count()`、`member_total()`、`Clear()` |
| `RedisRoomDirectory` | `SADD/SREM/SCARD/SMEMBERS` 实现 | `Create(executor or client, keys)`；`Plan*` 系列给单测断言 argv |
| `RoomRemote` | 跨节点房间门面 | `Create(directory, push, options)`；`Join/Leave/Announce/DropPeer`（协程）；`stats()` |
| `RoomRemoteOptions` | 上限与帧属性 | `max_members_per_room=8192`、`max_fanout_per_message=8192`、`ack_required=false`、`droppable=true`、`deliver_ttl{0}` |
| `PushRequest::exclude_peers` / `max_targets` | 房间"不回给发送者" / 单次扇出上限 | 命中的分别计入 `PushResponse::excluded_targets` / `over_cap_targets` |

```cpp
// 多节点：成员表在 Redis，扇出走协调器（本节点与其他节点一视同仁）
auto directory = uvpp::signaling::RedisRoomDirectory::Create(executor);
auto rooms = *uvpp::signaling::RoomRemote::Create(directory, coordinator);
co_await rooms->Join("t1", "room-1", peer_id);
co_await rooms->Announce("t1", "room-1", peer_id, "app", tenant_packet_bytes, now_ms);
```

**注意**：任何 `Task<...>` 接口都不要直接暴露 `std::string_view` 形参——协程体在 `co_await`
之后才执行，临时量那时已经销毁。`RoomDirectory` / `RoomRemote` 的公开层都在调用点就拷贝。

### 跨节点 push 传输与收件箱（`push_node_link.h`，L9 第十七片 v7.22.0）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `PushInboxChannel(node)` | `sig:push:{node}` 频道名 | 与会话信封的 `sig:bus:{node}` 分开 |
| `EncodePushNodeBatch` / `DecodePushNodeBatch` | 批次编解码（`UVPN` 魔数 + 版本 + 条数 + 长度前缀） | 二进制安全；截断/填充/魔数/版本任一不对 → `UV_EPROTO` |
| `ClusterBusPushTransport` | `PushNodeTransport` 真实实现：一批帧 → 一条 `PUBLISH` | `Create(bus, options)`；空批次不发；超限 `UV_EMSGSIZE`；`presence` 决定 `Connected()` |
| `ClusterBusPushOptions` | 尺寸与在线判定 | `max_batch_bytes=512 KiB`、`max_batch_deliveries=4096`、`presence`（空 = 恒在线） |
| `PushNodeInbox` | 订阅本节点频道 → `LocalPushDispatcher::DeliverBatch` | `Create(bus, node, dispatcher)`、`Start()/Stop()` 幂等、`stats()` |

```cpp
// 每个 signaling 节点：自己的频道收、自己的协调器发
auto transport = *uvpp::signaling::ClusterBusPushTransport::Create(bus);
auto inbox = *uvpp::signaling::PushNodeInbox::Create(bus, node_id, &local_dispatcher);
inbox->Start();
auto coordinator = *uvpp::signaling::PushCoordinator::Create(opts, routes, directory, transport);
```

**注意**：`Connected()` 只是提示（pub/sub 没有订阅者计数），丢帧靠 `PushFallbackStore` +
`ReplayFallback` + ACK 重发兜，不要把可靠性压在传输层。

### 跨节点房间装配与 Redis 总线（`signaling_cluster.h` 的 `RedisClusterBus`、`uvppd_daemon.h` 的 `remote_rooms`，L9 第十八片 v7.23.0）

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `RedisClusterBus` | `ClusterBus` 的 Redis pub/sub 实现（`UVPP_HAS_REDIS`） | `Create(subscriber, options)`；`Publish(node, payload)` → `PUBLISH <prefix><node>`；`subscriber` 为空 = 只发不收 |
| `RedisClusterBusOptions` | 频道前缀与单帧上限 | `channel_prefix="sig:bus:"`、`max_payload_bytes=1 MiB` |
| `RedisClusterBusStats` | 发布/订阅/重连计数 | `published`、`publish_subscribers`、`frames`、`unrouted`、`reconnects`、`dial_failures`… |
| `RedisClusterBus::Run(token)` | 单泵：读帧并按**频道**分派 | 非 `kMessage` 帧跳过；未知频道计 `unrouted` |
| `RedisClusterBus::RunForever(dialer, policy)` | 断线自愈版（复用踢线退避） | 重连后 `Reattach` 重放订阅 + `EnsureSubscriptions()` 补漏 |
| `RedisClusterBus::DispatchFrame(channel, payload)` | 泵与单测共用的分派入口 | 无订阅者 → `UV_ENOENT` |
| `RedisClusterBus::AttachSubscriber(sub)` | 运行期挂订阅并立即补订阅 | 已挂过 → `UV_EALREADY` |
| `UvppdRemoteRooms` | 跨节点房间要的五件 | `bus`/`routes`/`directory`（必需）、`fallback`、`push`、`room`、`transport`（可注入替身） |
| `UvppdOptions::remote_rooms` | 打开跨节点房间 | 与 `enable_rooms` **互斥**（成员表只能有一个真相，两处都给 → `UV_EINVAL`） |
| `UvppdDaemon::remote_rooms()/push()/push_inbox()/local_push()` | 装配结果访问器 | 未配置时均为 `nullptr` |
| `UvppdDaemon::pending_room_drops()` | 还没消费掉的退房条数 | 排空期收尾与测试等待用 |

```cpp
uvpp::signaling::UvppdOptions options;
options.node_id = "sig-xa-01";
options.remote_rooms = uvpp::signaling::UvppdRemoteRooms{
    .bus = redis_bus,              // RedisClusterBus（或 MemoryBus）
    .routes = push_routes,         // RedisPushRouteResolver
    .directory = room_directory,   // RedisRoomDirectory
};                                 // 其余四项留空 = 全用默认实现
auto daemon = *uvpp::signaling::UvppdDaemon::Create(loop, std::move(options), authenticator);
// Start() 内部：push_inbox_->Start()（订阅早于监听）+ Spawn(ServeRoomDrops())
```

进程侧对应三个旗：`--push-node`（要 `--redis-url`、与 `--rooms` 互斥）、
`--push-node-max-members`、`--push-node-max-fanout`。

**生命周期契约（容易踩的坑）**：`access().Close()` 只发起关闭、**不等**连接协程收尾；
`UvppdDaemon::Stop()` 才会等排空（并且等退房队列清空）。所以销毁 daemon 前必须 `Stop()`；
测试里 `LoopThread::Stop()` 之后还要 `Join()`——`Stop()` 只是请求 loop 停，不 Join。
连接协程现在自己握住 `AccessServerImpl`（`shared_from_this()`），忘了收尾最坏是泄漏一个
impl，而不是 UAF。

**注意**：连接关闭时**只入队**退房，真正的目录写入由唯一消费协程完成；`Stop()` 会等队列排空
（受 `shutdown_grace` 约束），所以测试若不调 `Stop()` 就直接销毁 daemon，会泄漏一个 daemon
（而不是写坏内存）。

### `sig:route` 写侧（`include/uvpp/signaling/session_route.h`，L9 第十九片 v7.24.1）

`PushRouteResolver` 一直是只读的；这一片补的是"谁把 peer 写到 `sig:route:{peer_id}` 上"。

| 类型 / 函数 | 用途 | 签名要点 |
| --- | --- | --- |
| `QuicAccessListener`（`-DUVPP_NGTCP2=ON`） | 信令面 QUIC 接入：一条数据报 → 一条连接 → 一个 `Stream` | `Create(loop, QuicAccessOptions{cert_file,key_file,alpn,cc_algo,max_connections,handshake_timeout,local}, QuicSendFn)`；`Feed(from, datagram)` / `Pump()` / `SetAcceptHandler(handler)` / `Stop(reason)` / `stats()` |
| `QuicAccessListener` 的驱动 | `Create(loop, …)` 给了 `Loop` 就自带定时器 | 每条连接的 `Ngtcp2Backend` 按 ngtcp2 expiry arm 精确 timer（重传/PTO/空闲）；监听器自己起 100 ms 巡检做握手超时与回收。没有 `Loop` 时由调用方 `Pump()` |
| `QuicSendFn` 返回值 | **0 = 发出去了** | 负数 = 错误码；正数会被 `Ngtcp2Backend::WriteOne` 当成 `UV_EIO`（`Udp::TrySend()` 的字节数必须先归一化） |
| `QuicAccessListener::accept` 语义 | 握手完成且对端已开流时交一次 | handler 收到的是可读写的 `Stream` + 对端 `Endpoint`；不会重复交付，`Stop()` 后不再交付；只看 `connections_ready` 说明握好了、看 `connections_accepted` 才是真交出去了 |
| `Ngtcp2Backend::is_closed()` | 连接是否已拆（对端 CONNECTION_CLOSE / 本地 `Close()`） | 路由表判活用它，**不要**用 `stream() == nullptr`：流由对端开，握手刚成时本来就是空 |
| `Ngtcp2Backend::local_cids()` | 本端当前应答的 CID 列表 | 监听层唯一的路由依据；ngtcp2 换/retire CID 后要重新问，不要缓存 |
| `PushRouteWriter` | 最窄写端口（三个协程） | `Put(peer, node, ttl)` / `Touch(peer, node, ttl)` / `Retract(peer, node)`；后两者回 `bool` = "仍是本节点" |
| `MemoryPushRouteWriter` | 进程内实现（写 `MemoryPushRouteResolver`） | `Create(routes)`；无 TTL，`Touch` 只核对 owner |
| `RedisPushRouteWriter` | 生产实现（`UVPP_HAS_REDIS`） | `Put` = `SET key node PX ttl`；`Touch`/`Retract` 是 Lua CAS（`GET==node` → `PEXPIRE`/`DEL`） |
| `PlanRoutePut/Touch/Retract` | argv 形状（单测用，不需要真 Redis） | 回 `PlannedRedisCommand`，执行前交给 `ToCommand()` |
| `SessionRouteKeeper` | 把"注册/心跳/断开"翻译成三次写 | `Create(writer, options)`；`OnRegistered`/`OnHeartbeat`/`OnDetached`/`Sweep`/`RetractAll` |
| `SessionRouteOptions` | 节点 id + TTL + 续期间隔 | `ttl` 必须 **大于** `refresh`（默认 60 s / 20 s），否则 `Create()` 回 `nullptr` |
| `SessionRouteStats` | 记账 | `published`、`refreshed`、`reclaimed`、`retracted`、`retract_skipped`、`publish/refresh/retract_failures`、`throttled`、`sweeps` |
| `SessionRouteKeeper::live()` | 本进程认为仍在线的路由条数 | 正是 `AccessRouteReconciler`（`access_drain.h`）的口径 |
| `PushRouteWriter::Put` 失败语义 | **只降级扇出，不影响会话** | 失败必须不计入 `live()`；下一次 `OnHeartbeat`（未 tracked）会重试 `Put`，因此实现方不必自带重试队列 |
| `kSessionRouteTtl` / `kSessionRouteRefresh` | 默认 60 s / 20 s | 与 `sig:conn` 的 45 s / 15 s 刻意错开 |

```cpp
// 单机 / 单测
auto routes  = std::make_shared<uvpp::signaling::MemoryPushRouteResolver>();
auto writer  = uvpp::signaling::MemoryPushRouteWriter::Create(routes);
// 生产：与 RoomRemote / PushCoordinator 读的是同一套键
auto writer  = uvpp::signaling::RedisPushRouteWriter::Create(redis_executor);

uvpp::signaling::UvppdOptions options;
options.node_id = "sig-xa-01";
options.push_route_writer = writer;            // 非空即启用（与 remote_rooms 可共存）
options.route_ttl     = std::chrono::milliseconds{60'000};
options.route_refresh = std::chrono::milliseconds{20'000};
auto daemon = *uvpp::signaling::UvppdDaemon::Create(loop, std::move(options));
// Start() 起 ServeDeferred()：断开收尾队列 + 到点续期扫
```

行为口径（每条都有单测）：

- **注册**必写一次；写失败不记在线（对账要能看见"还没写成功"）。
- **心跳**按 `refresh` 节流；`now < last`（时钟回退）按"该续了"处理；从未注册过的 peer 心跳会
  顺手补一次写。
- **被接管**（`Touch` 回 false）→ 立刻 `Put` 抢回并计 `reclaimed`：连接还活着，路由必须指着我们。
- **断开**按 owner 删；被接管时跳过（`retract_skipped`，绝不删别人的路由）；删失败**保留**在线标记。
- **停服** `Stop()` 排空队列后 `RetractAll()`，把本节点写下的键尽力删干净。
- **指标**：`uvppd_route_{published,refreshed,reclaimed,retracted,retract_skipped,publish_failures,refresh_failures,retract_failures,throttled,sweeps,tracked}`。
- **运维手册（v7.24.6）**：信令面故障处置见 `docs/RUNBOOK-SIGNALING.md`（`sig:conn` /
  `sig:route` / 排空 / 扇出 / 接管六个场景的指标判据与动作）；PCDN 资源索引侧仍是
  `docs/RUNBOOK-PCDN.md`。
- **合并心跳（v7.24.5）**：`ConnLease::OnHeartbeat` 返回 `Result<ConnTouch>`；
  `ConnTouch{connection, route, route_merged, ok()}`。`route_merged` 为真时
  （`ConnLeaseOptions::route_key_prefix` + `route_ttl` 生效），一次心跳一条 `EVAL`
  （`PlanConnTouchWithRoute`）同时续 `sig:conn` 与 `sig:route`。上层据此二分：
  `route` 为真 → `SessionRouteKeeper::MarkRefreshed`（只记账）；为假 → `MarkReclaimed`
  （`Put` 抢回，唯一会因心跳写路由的路径）。`SessionRouteKeeper::Sweep()` 仍是路由单续。
- **合并认领（v7.24.4）**：`ConnLeaseOptions::route_key_prefix` + `route_ttl` 非空时，
  `ConnLease::OnRegistered` 走 `PlanConnClaimWithRoute`（`KEYS[1]`=`sig:conn:{client}`、
  `KEYS[2]`=`sig:route:{peer}`），一条 `EVAL` 同时认领并写路由；`route_merged()` 报告是否走
  合并路径，`Stats::route_writes` 计数。合并路径下上层必须调用
  `SessionRouteKeeper::MarkPublished(peer, now_ms)`（只对齐在线集合，**不再**发 `Set`）。
  前缀只能取自 `RedisPushRouteWriter::keys().Route("")`。
- **排空对账（v7.24.3）**：`Stop()` 自动把 `AccessDrainOptions::route_reconciler` 接成
  `SessionRouteKeeper::live()`——`stale_routes == 0` 才允许进 EMPTY。`Retract` 一直失败时
  `live()` 不归零，排空按 `deadline` 判 `timed_out`、`remaining.stale_routes >= 1`（**不会**
  假装干净）；对应指标 `uvppd_drain_stale_routes` / `uvppd_drain_route_errors`。

**协程写法坑（GCC 11）**：`co_await X({std::string(peer)})` 会让 GCC 11.4 报
`internal compiler error: in build_special_member_call, at cp/call.c:10200`（报错行还落在函数右
花括号上）。把 braced-init 落成具名容器再传即可：

```cpp
const std::vector<std::string> peers{std::string(peer_id)};
auto resolved = co_await routes->ResolveBatch(peers);
```

### signaling 异步幂等与防重放（`redis_media.h`，L9 第六片 v7.15.0）

| 类型 | 用途 | 关键方法 |
| --- | --- | --- |
| `AsyncIdempotencyStore` | 协程化幂等端口（同步 `IdempotencyStore` 在 loop 上会阻塞） | `Begin(id, now_ms)`、`Commit(id, result, now_ms)`、`Abort(id)`、`RememberNonce(hex, now_ms)` |
| `RedisIdempotencyStore` | `sig:processed` / `sig:nonce` 的 Redis 实现 | `Create(redis_client, keys, options)`、`CreateWithExecutor(...)`、`stats()` |
| `RedisReliabilityOptions` | TTL 口径 | `processed_ttl=24h`、`in_flight_ttl=30s`、`nonce_ttl=5min` |
| `PlanIdempotencyBegin/Commit/Abort`、`PlanNonceRemember` | 命令计划（单测断言 KEYS/ARGV 用） | — |

```cpp
auto idem = uvpp::signaling::RedisIdempotencyStore::Create(redis_client);

auto decision = co_await idem->Begin(client_msg_id, now_ms);
switch (decision ? decision->state : uvpp::signaling::IdempotencyState::kNew) {
  case uvpp::signaling::IdempotencyState::kNew:      // 执行业务后 Commit
    co_await idem->Commit(client_msg_id, "ack", now_ms);
    break;
  case uvpp::signaling::IdempotencyState::kDuplicate: // 直接回放 decision->result
    break;
  case uvpp::signaling::IdempotencyState::kInFlight:  // 让客户端 decision->retry_after_ms 后重试
    break;
}

// nonce 防重放：false = 窗口内已出现，直接拒。
if (!co_await idem->RememberNonce(nonce_hex, now_ms)) { /* replay */ }
```

键与 TTL：`sig:processed:{client_msg_id}`（占位 30 s、提交后 24 h）、`sig:nonce:{hex}`（5 min）。
`Begin` 是单脚本，两个并发同名请求只可能有一个拿到 `kNew`。**尚未接进 `SignalingGuard`**：
guard 的租户消息路径是同步 `IdempotencyStore&`，接本端口需先把那条路径协程化。

### 租户包准入的协程版（`include/uvpp/signaling/guard_async.h`，L9 第七片 v7.16.3）

| 类型 / 方法 | 用途 |
| --- | --- |
| `SignalingGuardAsync(guard, idempotency)` | 适配器：幂等走 `AsyncIdempotencyStore`，序号仍由 `SignalingGuard` 判 |
| `OnTenantPacket(scope, packet, now_ms)` | `Task<Result<TenantGuardOutcome>>`；Redis 故障 fail-closed |
| `CompleteTenantPacket(id, result, now_ms)` / `FailTenantPacket(id)` | 业务成功落结果 / 失败释放占位 |
| `SignalingGuard::ObserveTenantSeq(scope, seq, now_ms)` | 只跑序号窗口（同步路径与协程路径共用同一实现） |

```cpp
uvpp::signaling::SignalingGuard guard;                       // 限流 / nonce / 序号窗口
auto idem = uvpp::signaling::RedisIdempotencyStore::Create(redis_client);
uvpp::signaling::SignalingGuardAsync async(guard, idem);

auto outcome = co_await async.OnTenantPacket(scope, packet, now_ms);
if (!outcome) { /* UV_EIO：Redis 不可用 → 503，绝不放行 */ }
else if (!outcome->process) {
  // duplicate → 回放 outcome->idempotency.result；gap → 补拉；resync → 要求客户端 resync
} else {
  // 执行业务；成功 co_await async.CompleteTenantPacket(msg_id, ack, now_ms);
  // 失败可重试 co_await async.FailTenantPacket(msg_id);
}
```

## 平台

| 接口 | 说明 |
| --- | --- |
| `IgnoreSigPipe()` | 把 "对端已经走掉" 变成普通写错误（POSIX：`SIGPIPE` 置 `SIG_IGN`；Windows 空操作）。幂等、进程级、不恢复旧处置 |
| `http::Connection::Finish()` | 把已写字节真的送进 socket（`stream->Drain(0)`），幂等。**最后一个响应之后必须调一次**：`TcpStream`/`TlsStream` 会把小响应攒在 cork 缓冲里，直接放手会让它随流消失（客户端读到空 body） |
| `uvppd_connections_rejected_draining` | 排空期（`Stop()` 已开始）被拒的新连接条数；非零说明还有流量打到这条接入点，客户端应按接入点列表重试下一个入口 |
