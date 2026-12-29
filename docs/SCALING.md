# 把一个端口铺到多核、多进程

三种形态都支持，机制是同一个：每 worker 一个监听 socket，绑 `SO_REUSEPORT`，内核把新连接哈希到
某个 worker。句柄不跨 loop，所以请求路径上没有锁、连接不迁移、也没有共享会话表。

| 形态 | 做法 | 本机验证 |
|---|---|---|
| 单进程单 loop | 一个 `Loop` 上跑 `http::Server::Serve()` | 是 |
| 单进程多 loop | `LoopPool{.workers = N}` + 每 worker `ServerOptions{.reuse_port = true}` | 是 |
| 多进程各单 loop | 每个进程同样打开这个 flag——内核跨进程哈希与跨线程一致 | 是 |
| 多进程各多 loop | 两者叠加（两套机制互不干扰） | 是 |

`examples/web/pooled_http_server.cc` 与 `examples/web/pooled_ws_server.cc` 是两种参考写法，
`benchmarks/io_path.cc --workers N` 是压测写法。表里四格用 `scripts/scale-matrix.sh` 跑过：
同一端口分别起 1×1 / 1×N / N×1 / N×N，每格复用同一客户端、32,000 个请求，**四格 `errors=0`**。

四格的 QPS 这里故意不引用。这台机器只有 2 核，压测客户端要占掉其中一核，于是第二个 worker 主要在
抢客户端的时间，数字会往下掉——那是测试宿主的性质，不是服务端的。这次跑出来能确认的是：四种形态
都能 accept、客户端经同一个端口能打到所有形态、内核哈希没有把连接全给某一个进程。真正判定扩展
斜率要 4 核以上（`docs/BENCH-E2E.md` 里两张表就停在"差一台机器"）。


## 哪些 server 有这个形态

同一个机制不是每种传输都能用，差别在"端口共享"这件事对协议意味着什么：

| server | 开关 | 现状 |
|---|---|---|
| `tcp::Server` / `StreamServer`，以及在其上的 `http::Server`（HTTP/HTTPS/WS/WSS） | `ListenOptions::reuse_port` → `UV_TCP_REUSEPORT` | 支持，四形态实测通过 |
| `Udp` | `Udp::Bind(endpoint, UV_UDP_REUSEPORT)`（调用方传标志） | 支持。分流粒度是 4 元组，所以每个"流"落到一个 socket；无连接的报文按源端口散开 |
| `KcpListener` | `SocketOptions::reuse_port` → `UV_UDP_REUSEPORT` | **本轮修正**：此前只映射成 `REUSEADDR`，第二个 bind 会成功却吞掉全部报文（见下），现在两个 listener 各得一部分会话 |
| `p2p::P2pQuicBackend` | 不自持 socket | 后端不监听端口：QUIC 报文在调用方那个共用 UDP socket 上收发，水平扩展跟随该 socket 的策略（`reuse_port` 或 accept 轮转） |
| `PipeListener`（AF_UNIX） | — | 不能。AF_UNIX 没有 `SO_REUSEPORT`，同一路径第二个 bind 直接 `EADDRINUSE` |

KCP 那条值得单独说，因为它是**静默**错的那种：Linux 上 `SO_REUSEADDR` 就允许第二个 UDP socket
绑同一个端口，于是两个 worker 都"绑定成功"、健康检查也过，但内核把该端口的所有报文只交给其中
一个 socket，另一个 worker 一条都收不到。`kcp_stream.two_listeners_share_one_port_and_both_get_sessions`
就是钉这个行为的：不修 `UV_UDP_REUSEPORT`，第二个 listener 的会话数是 0；修了之后 16 个客户端
按 4 元组分成两拨。（同一段注释也写进了 `kcp_stream.h`。）

`signaling` 的 KCP 通道早就有 `SocketOptions::reuse_port` 入口（`signaling.h` 里注明"多进程收
包时有意义"），所以这次修好的是那条路真正生效，而不是新增能力。

AF_UNIX 想多 worker 只剩两条路：一个 loop 收连接、把 accept 到的句柄用 `uv_pipe_open` 交给别的
loop（未实现，每连接一次跨 loop 交接），或者每 worker 一条路径（`/run/x.0`、`/run/x.1`，客户端
自己选，通常也够用）。

## 哪些东西是"每 worker"而不是"每服务"

这一段是生产上会踩的，写清楚些。每个 worker 持有一个 `http::Server`（或一个 listener），落在该
对象上的东西全是每 worker 的：

- **`max_connections`**：`ServerOptions::max_connections` 与该 worker 自己的活跃连接数比较，所以
  `--workers 4` 时进程实际最多扛 4 倍。你手里如果是"整服务"的预算，先除以 worker 数。超限的连接
  由接收它的那个 worker 关掉，跨 worker 没有统一准入。
- **指标**：`Server` 的请求数、字节数、错误数是每 worker 的。`LoopPool::Metrics()` 返回每个 worker
  一份快照，`LoopPool::TotalMetrics()` 求和——要全服务数字用后者，别为了它往请求路径上塞一个进程级
  atomic。
- **TLS 状态**：会话缓存与 session ticket 密钥都在 `TlsContext` 里。`ServerOptions::tls` 是
  `shared_ptr`，所以**给所有 worker 传同一个上下文**既合法也是正确默认：连接复用在跨 worker 时
  仍然成立，票据密钥只生成一份。（每 worker 各建一份也能跑，只是重连落到另一个 worker 的客户端
  会走完整握手。）
- **日志与限流**：handler 里挂在 server、service 或 thread_local 上的状态都是每 worker 的。
  `std::atomic` 成员没问题；每请求抢一把 mutex，正是加第二个 worker 想消掉的东西。

## 停机

`LoopPool::Stop()` 是在还开着的连接底下把 loop 拆掉——压测可以，上线不行。优雅路径是每 worker
各做一遍，因为会话在 worker 里：

```cpp
// 投递到该 worker 自己的 loop
co_await server->Shutdown(grace);   // 停 accept、半关连接、等最后一个 handler
loop->Stop();                        // 到这里才允许这个 loop 结束
```

两个池化示例现在都在 `SIGINT`/`SIGTERM` 上这么做，并打印结果（`--grace-ms` 设截止，HTTP 默认
5 秒、WS 默认 1 秒）：

```
$ kill -TERM <pid>        # 16 条 keep-alive 连接，2 worker，grace 1500 ms
[drain] 6 live, 0 forced
[drain] 10 live, 0 forced
pooled http: stopped      # 62 ms 后退出码 0
```

换成一条连上就不吭声的客户端：

```
$ kill -TERM <pid>        # 1 条连接，grace 400 ms
[drain] 1 live, 1 forced
pooled http: stopped      # 443 ms 退出码 0——就是 grace 到点，不是卡住
```

WebSocket 示例没有 `ws::Server` 可以排空，所以它自己走会话表：停 accept、给每个活会话发 close
`1001`（`going away`）、等满 grace、再把剩下的关掉。输出同形：`[drain] 7 going away, 0 forced`。


## 少连接时的偏斜（实测）

哈希是均匀的，但均匀不等于平衡：连接数少的时候，"均匀"意味着**随机**。两个池化示例现在都在
`SIGUSR1` 上打印每个 worker 的活跃连接数（HTTP 用 `connection_count()`，WS 数自己的会话表），
4 worker 上的实测：

| 连接数 | 每 worker 活跃连接 | 结论 |
|---|---|---|
| 4 | HTTP 1/1/1/1，WS 8 条时 2/2/2/2 | 连接数与 worker 数同量级、且又多又短时够用 |
| 8 | HTTP 5/1/2/0 | 已有一核闲置，最忙的一核扛 63% |
| 2 | HTTP 0/0/2/0，WS 0/2/0/0 | 4 核里 3 个核完全闲，吞吐上限就是一个核 |

这就是"长命 keep-alive 连接少"的真实处境：连接建立时 4 元组哈希定了终身，HTTP/1.1 的
keep-alive 又把一条连接复用到几十万次请求，于是最忙的 worker 先撞到核上限，其他核在看。
nginx 的默认形态（accept mutex + 轮转分发）不会这样，它按连接轮转，不依赖哈希。

两条修法，代价不同：

1. **`SO_ATTACH_REUSEPORT_EBPF`**：给 reuseport 组挂一个 BPF 程序，按 accept 计数选 listener，
   连接仍由内核直接交给目标 socket，没有交接成本。要 `CAP_BPF`/root，只能 Linux。
2. **一个 loop accept + 轮转交接**：接收方 `dup()` 描述符，`Loop::Post` 到目标 worker，
   那边 `uv_tcp_open()` 接管（uvpp 还缺一个 `TcpStream::Adopt(Loop*, int fd)` 与"不监听只服务"
   的 `http::Server` 构造）。每条连接多一次 `dup`+`close`+`open`（几 µs），在 keep-alive 上被
   几十万次请求摊薄；不需要任何权限，Windows 与 AF_UNIX 也能用——它们本来就没有 reuseport。

对多数长连接业务（WS、gRPC、消息推送）第 2 条是唯一可移植的答案，**它现在已经实现**（下一节）；
第 1 条仍是 Linux 独有的加分项，没做。

## 已实现：一个 loop accept + 轮转交接

`examples/web/distributed_http_server.cc` 就是第 2 条修法：**一个监听 socket、一个 accept
loop、N 个只服务的 loop**，连接按 `next++ % N` 轮转交接，与 4 元组无关。

三个新部件（都在库里，不在示例里）：

| 部件 | 作用 |
|---|---|
| `TcpStream::Adopt(Loop*, int fd)` | 在一个 loop 上接管已连接的描述符（`uv_tcp_open` + `TCP_NODELAY`）。失败时描述符**不归任何人**，调用方负责关。它会先 `getsockopt` 确认是 `SOCK_STREAM` 且地址族是 INET/INET6——`uv_tcp_open` 自己什么都收，普通文件或 AF_UNIX 会被它接下去，然后在 poll 时才出问题 |
| `http::Server::Attach(Loop*, ServerOptions)` | 造一个**没有监听器**的 server：路由、TLS 包装、会话表、`Shutdown` 都在，只是不由它 accept。`Serve()` 在它上面只等取消令牌 |
| `Server::HandleConnection(shared_ptr<Stream>)` | 原来私有的单连接服务循环，现在公开：把一个已经 accept 的流交给这个 server。自定义前端（本文这个形态、或 AF_UNIX/poll 自己收的连接）都走它 |

交接一次的成本：`dup` + `close` + `uv_tcp_open` + 一次跨 loop post，几微秒，**每条连接一次**。
HTTP/1.1 keep-alive 上一条连接扛几千个请求，摊薄到不可见；每消息一条连接的协议上就不划算，
所以 `SO_REUSEPORT`（零交接）仍是默认形态。

实测（4 个 serving loop）：

- 4 条 keep-alive 连接 → 每个 worker 1 条（`/health` 回 `ok worker=0..3` 各一次）；
- 8 条 → 2/2/2/2；
- 同负载与 reuseport 形态交替对比（16 连接 × 6000 请求，3 轮）：**102.4k / 102.6k / 100.9k 对
  99.8k / 101.9k / 97.0k qps** —— 稳态吞吐没有差别，交接成本只落在连接建立时。

`HandleConnection` 会自己登记/注销会话，所以 attached server 的 `connection_count()`、
`max_connections` 与 `Shutdown()` 和监听形态完全一致（`Serve()` 那条路已经由 `uvpp::Serve`
登记过，因此内部改走不登记的 `ServeConnection`，不会重复计数）。实测 8 条 keep-alive 连接进来，
4 个 serving loop 各 2 条；`SIGTERM` 后 46 ms 全部排空、退出码 0，四个 worker 各打印
`[drain] 2 live, 0 forced`。

要选哪个形态，一句话：**连接多而短（HTTP 短连接、压测）用 `reuse_port`；连接少而长（WS、gRPC、
消息推送、TLS 长连接）用 accept + 轮转交接。**

## Windows

没有 `SO_REUSEPORT`，`libuv` 在 bind 时直接返回 `UV_ENOTSUP`，所以"一个端口多 worker"是 POSIX
专属形态（Linux 与 BSD 系；BSD 系内核也做哈希）。Windows 上只有两条路：一个 loop 收连接、把
accept 到的句柄交给别的 loop（在接收方 loop 上 `uv_tcp_open`，**尚未实现**，代价是每连接一次跨
loop 交接），或者开多个端口挂外部负载均衡。

## 还缺什么，按值得做的顺序

1. **把 `max_connections` 做成整服务预算**。"除以 worker 数"是每个部署都会踩一次的算术陷阱。
   在 `LoopPool` 上加一个把总量拆到各 worker 的辅助，再在文档里注明每 worker 语义，成本很低，
   能消掉一类事故。
2. **跨进程的 pre-fork / 主从**（主进程 accept、把句柄传给子进程的 worker）。进程内的那条路
   已经由 `TcpStream::Adopt` + 轮转交接覆盖（Windows 与 AF_UNIX 因此可用）；跨进程还缺 `fork`
   后的 fd 继承、子进程重启与指标回收。
3. **偏斜，而非斜率**。几百条长命 keep-alive 连接时 4 元组哈希并不均匀，最忙的 worker 先撞到核
   上限。内核给了 `SO_ATTACH_REUSEPORT_EBPF` 正好治这个，按 accept 计数做 BPF 哈希约 40 行 C；
   它要 `CAP_BPF`，所以应该是选项而不是默认。
4. **跨进程汇总**。`LoopPool::TotalMetrics()` 只覆盖线程，进程之间什么都没有：一个 `/metrics`
   handler 去通过 unix socket 收兄弟进程的计数是应用层的事，但一份成文配方（每进程一页共享内存、
   单调计数器）能省掉所有人重造一遍。
5. **热重载**。`SIGHUP` 式"起新 worker、排空旧 worker、换监听"没有实现；现在是先排空再重启。

不在清单上的：工作窃取型线程池。整个设计就是一 socket 一 loop、不共享状态，在 loop 之间搬连接
只会把 `SO_REUSEPORT` 特意避开的锁再加回来。
