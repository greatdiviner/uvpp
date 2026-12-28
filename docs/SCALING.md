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
| `quic::Server` | 无 `reuse_port` | 不是这个机制：msquic 自己持有 UDP 监听和 worker 线程，一个进程一个 listener，扩展靠 msquic 的 worker 数 |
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

## Windows

没有 `SO_REUSEPORT`，`libuv` 在 bind 时直接返回 `UV_ENOTSUP`，所以"一个端口多 worker"是 POSIX
专属形态（Linux 与 BSD 系；BSD 系内核也做哈希）。Windows 上只有两条路：一个 loop 收连接、把
accept 到的句柄交给别的 loop（在接收方 loop 上 `uv_tcp_open`，**尚未实现**，代价是每连接一次跨
loop 交接），或者开多个端口挂外部负载均衡。

## 还缺什么，按值得做的顺序

1. **把 `max_connections` 做成整服务预算**。"除以 worker 数"是每个部署都会踩一次的算术陷阱。
   在 `LoopPool` 上加一个把总量拆到各 worker 的辅助，再在文档里注明每 worker 语义，成本很低，
   能消掉一类事故。
2. **给 Windows 补 pre-fork / 主从形态**（主进程 accept、传句柄、worker 服务）。POSIX 上
   reuseport 形态更好且已经有了，这条只为做不了那种形态的平台——顺带也解决 AF_UNIX 的多 worker
   （两边要的都是"把 accept 到的句柄交给别的 loop"）。
3. **偏斜，而非斜率**。几百条长命 keep-alive 连接时 4 元组哈希并不均匀，最忙的 worker 先撞到核
   上限。内核给了 `SO_ATTACH_REUSEPORT_EBPF` 正好治这个，按 accept 计数做 BPF 哈希约 40 行 C；
   它要 `CAP_BPF`，所以应该是选项而不是默认。
4. **跨进程汇总**。`LoopPool::TotalMetrics()` 只覆盖线程，进程之间什么都没有：一个 `/metrics`
   handler 去通过 unix socket 收兄弟进程的计数是应用层的事，但一份成文配方（每进程一页共享内存、
   单调计数器）能省掉所有人重造一遍。
5. **热重载**。`SIGHUP` 式"起新 worker、排空旧 worker、换监听"没有实现；现在是先排空再重启。

不在清单上的：工作窃取型线程池。整个设计就是一 socket 一 loop、不共享状态，在 loop 之间搬连接
只会把 `SO_REUSEPORT` 特意避开的锁再加回来。
