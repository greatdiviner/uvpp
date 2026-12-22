# netuv / PCDN 完整功能清单：评估与排期

本文回答三个问题：这份清单**哪些已经具备、哪些要新增、哪些必须改规格**。判断依据是仓库现状
（`include/uvpp/`、`docs/DESIGN.md`、`docs/PLAN-SIGNALING.md`）与已经交付的版本（v3.37）。
优先级用 P0/P1/P2；每一版都遵循同一条纪律：**能跑、能测、能交付补丁**，退出条件写在版本上。

---

## 1. 结论先说

整体合理：模块划分（底层异步 → 传输 → 缓存/IO → 调度 → 拨测）与真实实现顺序一致，
`piece` 轻校验 + `block` 权威校验的分层是正确做法（前者防随机错误、后者防篡改，混用会
要么太慢、要么不安全）。

但有 **8 处必须修正**，其中 4 处不改会在后期返工（§2.1–§2.4），4 处是规格冲突或与既有
决策相反（§2.5–§2.8）。

---

## 2. 必须修正的 8 处

### 2.1 `piece = 8 KB` 只能作为「校验/存储粒度」，不能作为「请求粒度」

8 KB 一个 piece、每个 piece 一次 P2P 请求，在 20 ms RTT 的链路上单流吞吐上限约
`8 KB / 20 ms ≈ 400 KB/s`，要靠并发 50 条流才能跑满 20 MB/s —— 请求头、票据校验、
对端限流的成本全部乘 50。

修正：**piece 保持 8 KB**（校验粒度、缓存粒度、重传粒度三者统一，这是它正确的用法），
但 P2P 请求单位改成 **range 批次**：一次请求 16–32 个连续 piece（128–256 KB），
响应里逐 piece 带 XXH3。批次失败时只重排失败 piece，不做整批重传。
这条要写进 `pcdn` 的协议定义里，否则实现者一定会按「一 piece 一请求」写。

### 2.2 `block = 64 MB` 与之前约定的 8 MB 不一致——选 64 MB，但必须写死一处

wire 格式（`file_id` 字符串 + `block_id` uint32）对块大小不敏感，所以这不是协议冲突，
只是**部署参数**。但两处假设不同会让「热度清单 / 磁盘配额 / 上报粒度」互相打架。

修正：块大小进配置，**默认 64 MB**，同时在资源元数据里显式记录 `block_size`（不靠全局约定），
`block_id` 语义保持「块偏移 index」。磁盘配额按块数算，不按字节算（否则改块大小就换了淘汰单位）。

### 2.3 「统一 Transport 抽象，适配 TCP/UDP/pipe/HTTP/WS/KCP/QUIC」是过度统一

HTTP 是请求/响应（还带缓存语义、重定向、Range），WS 是消息通道，QUIC 是多流复用，
把它们压进同一个 `read/write/close` 接口，等于把「多路复用」和「请求-响应」都伪装成
「一条字节流」——这正是 DESIGN §18 拒绝 HTTP/2 的同一条理由，反过来做一遍不会更好。

修正：**两层抽象，不是一层**：

| 层 | 接口 | 承载 |
| --- | --- | --- |
| 字节/消息流 | 已有 `Stream`（`Read`/`Write`/`WriteV`/`ShutdownWrite`/水位/取消/超时） | TCP、pipe、TLS、KCP、QUIC 的**单条流**、WS 的**消息** |
| 数据报 | 已有 `Datagram`（`Send`/`Recv`/`peer`） | UDP、ICE 通路、STUN |
| 请求-响应 | 已有 `http::Client`（含 Range） | HTTPS 回源 |

上层「不感知协议」的正确做法不是同一个类，而是 **`transport::Router`**：按策略选一条
`Stream`（内网 → TCP/pipe，弱网 → KCP/QUIC，回源 → `http::Client` 的 Range），失败 fallback。
业务代码只依赖 `Stream` 或 Router，不依赖具体协议。

### 2.4 「可靠消息（ACK/seq/窗口重传）跑在所有 transport 上」与 KCP 重复

TCP/QUIC 自带可靠传输，再叠一层累积 ACK + 滑动窗口只会让延迟翻倍、并把「丢包」和
「拥塞」的判断搅在一起。UDP 裸通道需要可靠时才用 KCP（这是它存在的唯一理由）。

修正：可靠消息层**只用于「没有可靠传输的通道」**：

- TCP / QUIC / TLS / pipe：直接用 `Stream`，不再加 seq/ack；
- UDP 裸通道：`kcp::Stream`（已有）或 `pcdn` 自己的请求-响应 + 超时重试；
- 应用层去重仍然需要（幂等键 = `file_id + block_id + piece_index + 票据`），但这属于业务
  语义，不是传输层重传机制。

现有的 `signaling` 在 TCP 上仍保留 seq/ack，理由已写在 `PLAN-SIGNALING.md` §5（断线续传、
离线补发、迁移对齐），那是**会话层**语义，与本条不冲突。

### 2.5 W-TinyLFU 作「生产默认」，与 v3.37 的结论相反——改成数据驱动

v3.37 明确把 ARC / W-TinyLFU 列为不做：多一份频率草图 + 窗口段，调参和调试成本高于收益，
当时的选择是 LRU/SLRU/LFU 三选一。

现在清单要求它作默认，可以接受，但要换条件：**先做出来、再在同一份 trace 上比**。
`cache::WTinyLfu`（window LRU + SLRU main + count-min 频率草图，衰减窗口）与
`cache::Arc` 作为**可选策略**加入，默认值由 `benchmarks/cache_trace.cc` 的实测结果决定，
不靠直觉。PCDN 的 piece 访问是典型的「局部顺序 + 长尾随机」，SLRU 与 W-TinyLFU 谁更好
只有量出来才知道。

### 2.6 XXH3 / BLAKE3 会推翻 v3.37 的「不做密码学摘要」——按分层接收

`cache.h` 那一版把「密码学摘要（MD5/SHA-2/BLAKE3）」明确列为不做，理由是「需要一份审计过的
实现与它的授权」。现在完整性校验是产品需求，理由变了，可以接收，但必须分层：

| 层 | 算法 | 依赖 | 理由 |
| --- | --- | --- | --- |
| piece 轻校验 | **XXH3-64** | 内含实现（xxHash，BSD-1-Clause） | 8 KB 粒度高频繁校验，必须快；非密码学，只防随机错误 |
| block 权威校验 | **SHA-256**（默认） | 已有 OpenSSL 3（TLS 依赖） | 硬件加速、无新增依赖、审计面最小 |
| 可选高强度 | **BLAKE3**（`UVPP_HAS_BLAKE3`） | 内含便携实现 | 吞吐高（produce 60 MB/s/核 以上），但要接受额外的代码体量 |
| 兼容 | CRC32/CRC64（已有 `util.h`） | 无 | 只做「传输有没有坏」的最便宜判断 |

`hash::Hasher` 统一接口（`Update`/`Final`/`Reset`/`HexDigest`），算法可插拔；
`fec`、`cache`、`pcdn` 只依赖接口。**默认组合：XXH3 + SHA-256**，BLAKE3 是构建开关。

### 2.7 ICMP ping / tracert 与 DESIGN §18 的「不做」冲突——分层保留

`ping`/`tracert` 被明确不做的理由是：原始套接字在 Windows 需管理员、Android 需
`CAP_NET_RAW`，把平台权限问题塞给使用者。

修正（既满足拨测，又不破坏那条理由）：

- **P1 进库**：`probe::Tcp`、`probe::Udp`、`probe::Dns`、`probe::Tls`、`probe::Http` ——
  全部用已有原语实现，**零新平台权限**；
- **P2 可选模块**：`probe::Icmp`（含 tracert）单独编译开关，启动时做能力探测，
  不可用就返回 `UV_ENOTSUP` 并把「能力不可用」上报给调度（这正是清单里「权限不足标记能力不可用」）；
  绝不因为缺权限而让整个拨测任务失败。

### 2.8 QUIC 只能是封装，TURN 只做客户端

- QUIC：`quic::Client/Server/Session` 封装 **msquic**（`UVPP_HAS_QUIC` 开关），
  不自研栈。工作量集中在 API 映射、证书/ALPN 接线、Windows/Linux 构建矩阵；
  xquic/tquic 作为后备评估，不在第一版同时接。
- TURN：客户端（Allocate/Refresh/CreatePermission/ChannelData + 长期凭证 + 生命周期续约）P1；
  服务端仍然不做（`PLAN-SIGNALING.md` §12 已定：端口池、配额、permission 绑定是独立服务）。
  `ice::RelayAllocator` 这个挂点正好是它的插入位置。

---

## 3. 现状映射：清单里已经具备的部分

| 清单条目 | 现状 | 位置 |
| --- | --- | --- |
| 协程 `co_await` + 取消令牌 + 超时 | 已有 | `task.h` / `coro_io.h` / `cancel.h` |
| 统一 stream 抽象（读/写/半关闭/水位/取消） | 已有 | `stream.h` |
| 数据报抽象 | 已有 | `datagram.h` |
| 六个传输命名空间（`tcp/udp/pipe/kcp/http/ws` 的 `Client/Server/Session`） | 已有（v3.23+） | `transports.h` |
| TLS（ALPN、证书校验、握手超时） | 已有 | `tls.h` |
| KCP 全参数 + 弱网调优 | 已有 | `kcp.h` / `kcp_stream.h` |
| TLV 编解码 + varint + 未知字段保真 | 已有 | `tlv.h` |
| 分帧 / 长度前缀 / 行分帧 / base64 | 已有 | `codec.h` / `filter.h` |
| 过滤器链（帧/压缩/AEAD/序列化，含顺序校验） | 已有（v3.36） | `filter.h` |
| FEC（RS，按丢包自适应） | 已有 | `fec.h` |
| 链路质量统计（RTT 分位/抖动/丢包/goodput/重传） | 已有 | `quality.h` |
| 令牌桶 + 三档优先级共享预算限速 | 已有（v3.36） | `rate_limit.h` / `throttle.h` |
| 有界缓存（LRU/FIFO/LFU/SLRU + TTL + 统计） | 已有（v3.37） | `cache.h` |
| STUN 客户端（Binding/XOR-MAPPED/Integrity/Fingerprint/多服务器） | 已有 | `stun.h` |
| NAT 类型检测（四类）+ 单端口复用 | 已有 | `p2p.h` / `nat.h` |
| ICE（候选/配对/连通检查/nomination/consent/状态机） | 已有（v3.27） | `ice.h` |
| 地址工具（解析/网卡枚举/内网判定/组播） | 已有 | `endpoint.h` / `interface.h` |
| 信令（会话、seq/ack、离线补发、集群路由、资源目录、查询/协商/策略/运维） | 已有（v3.28–v3.35） | `signaling*.h` |
| 指标导出（Prometheus 文本、快照） | 已有 | `signaling_ops.h` |
| 对象池 / 写请求池 | 已有 | `buffer.h` |

**真正缺的**（本文 §4 的排期对象）：`hash::`、`piece::` 缓存与预读、`block::` 磁盘层、
`pcdn::` 调度、`deploy::` 任务、`heat::` 热度汇聚、`turn::` 客户端、`quic::`、`probe::`、
`cache::WTinyLfu/Arc`、统一的 `MetricSink`、`transport::Router`。

---

## 4. 排期（v3.38 → v3.49）

| 版本 | 内容 | 优先级 | 退出条件 |
| --- | --- | --- | --- |
| **3.38** | `uvpp/hash.h`：`hash::Hasher` + XXH3-64 + SHA-256(OpenSSL) + 可选 BLAKE3；`piece`/`block` 两级校验策略装配 | P0 | 已知向量往返；流式分块与一次性结果一致；算法不可用时报 `UV_ENOTSUP` |
| **3.39** | `cache::WTinyLfu` + `cache::Arc`（可选策略）+ `benchmarks/cache_trace.cc`，用同一份 trace 与 SLRU 对比后**定默认值** | P1 | 命中率对比表进文档；W-TinyLFU 的窗口/草图参数可配；不劣于 SLRU 才改默认 |
| **3.40** | `uvpp/heat.h`：`heat::Counter`（count-min + 衰减窗口 + `TopK`）+ 快照格式，供热度汇聚服务产出预热清单 | P1 | 衰减后旧热点确实掉出 TopK；误差界有界；快照可被信令下发复用 |
| **3.41** | `piece::Cache`：key = `file_id + block_id + piece_index`，8 KB 粒度、可插拔策略、按 block 级联删除 + 预读窗口（默认 4）+ IO 并发上限 | P0 | 命中/淘汰/级联删除记账正确；预读不污染随机访问；缓存满时由策略决定牺牲者 |
| **3.42** | `block::Store`：磁盘 block + 独立元数据（哈希/状态/引用计数/租期/损坏）、整体校验通过才对外共享、磁盘配额 + LRU 回收、损坏隔离上报 | P0 | 半截 block 不对外可见；损坏块进隔离区且不再被调度；配额到点回收最冷块 |
| **3.43** | `pcdn::Scheduler`：多源并行 range 请求（§2.1 的批次）、去重、失败重排、P2P→回源 fallback、每源在途上限 | P0 | 单 piece 只向一个源在飞；源全失败后自动走 HTTPS Range；任一源慢不拖住整体 |
| **3.44** | `deploy::TaskManager`：任务队列/优先级/限流、`pending→running→success/failed/cancelled`、取消回收、进度与所用传输上报、完成后带 seq+退避的资源增量上报 | P0 | 取消后所有关联流关闭且无泄漏；上报失败重试且不重复副作用 |
| **3.45** | `turn::Client`（Allocate/Refresh/CreatePermission/ChannelData + 长期凭证 + 续约）挂进 `ice::RelayAllocator` | P1 | 假 TURN 服务端下分配/续约/权限/通道四条路径；分配失败与超时都回调 |
| **3.46** | `quic::Client/Server/Session`（封装 msquic，`UVPP_HAS_QUIC`） | P1 | 与 `tcp::` 同形状；0-RTT/多流/迁移能力按上游能力映射；关闭构建开关时零依赖 |
| **3.47** | `probe::`：Tcp/Udp/Dns/Tls/Http 拨测（低优先级、限速、结果上报）；ICMP/tracert 作为可选 `probe::Icmp`（能力探测 + `UV_ENOTSUP`） | P1/P2 | 五类拨测各自给出耗时/丢包；无权限时标记能力不可用而不是任务失败 |
| **3.48** | `transport::Router`（按策略选传输 + fallback）+ 统一 `MetricSink`（counter/gauge/histogram 回调） | P1 | 策略命中与 fallback 各有用例；同一业务消息可在 TCP/KCP/QUIC 间切换而不改调用方 |
| **3.49** | 整机联调 + `benchmarks/`（netem：RTT/带宽/丢包/突发）+ 部署手册 | P0 | 一份可复现的端到端报告：goodput、P95/P99、CPU、Jain 公平指数 |

依赖关系：3.38 → 3.41/3.42（校验是存储的前置）；3.41+3.42 → 3.43 → 3.44；
3.39/3.40 可并行；3.45/3.46/3.47 互不依赖，可穿插。

---

## 5. 不进计划（与既有边界一致）

| 能力 | 原因 |
| --- | --- |
| TURN 服务端、SDP/trickle-ICE 解析、DTLS/SRTP | `PLAN-SIGNALING.md` §12、DESIGN §18 已定；WebRTC 互通走「对端标准栈 + 我们只做候选交换」 |
| 自研 QUIC 栈 | 只封装上游（§2.8） |
| 媒体编码 / RTP / SFU | 需求本身排除 |
| 调度算法本身（权重、计费表） | `Ranker` 接口 + 参考实现；权重是业务数据 |
| 定时器池（分层时间轮） | libuv 的 timer 是堆操作，10⁴ 以下并发没有可测收益。先量化（3.49 的 benchmark），有数据再决定，P2 |
| 按键率自适应的 `Channel` select | 见 DESIGN §16.6（Go 的 select 语义在这里表达不了） |
| 完整 App 打包 / UI / 商店签名 | 交付物是库 |

---

## 6. 风险

1. **piece 批次化（§2.1）必须落到协议定义**，否则 8 KB 粒度会被实现成「一 piece 一请求」，
   上线后表现为「P2P 吞吐上不去、CPU 高、对端限流触发」——这类问题最难归因。
2. **两级校验的失败处置不同**：piece 失败只重传该 piece，block 失败要整块重拉并隔离。
   两者共用一个「失败计数」指标会让故障定位失焦，指标必须分开（已有 `Stats` 的写法可照抄）。
3. **`block::Store` 与 `piece::Cache` 的一致性**：block 被磁盘淘汰时必须级联删除 piece，
   否则内存缓存会留着「磁盘上已经不存在的块」的副本，`pcdn` 会把它们当可服务数据 ——
   3.41/3.42 的用例里必须有一条覆盖这个交叉。
4. **QUIC 的构建矩阵**：msquic 带 C 依赖 + 平台差异（Windows schannel / Linux openssl），
   必须默认关闭、单独 CI job，否则核心库的可移植性会被它拖下水。
5. **W-TinyLFU 的草图内存**：count-min 的位宽与深度决定误差与内存（经验值：每 entry 4 bit、
   宽度取容量 10 倍），在 piece 缓存（8 KB × 10⁵）上要单独核算，不能照抄网页缓存的经验值。
