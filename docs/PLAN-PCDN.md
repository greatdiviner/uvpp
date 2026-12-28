# netuv / PCDN 完整功能清单：判定与开发计划

本文把《netuv 设计文档》（P0/P1/P2 清单）逐条判定为 **已有 / 采纳 / 采纳但改规格 / 不做**，
并把采纳项排进版本。判断依据是仓库现状（`include/uvpp/`、`docs/DESIGN.md`、
`docs/PLAN-SIGNALING.md`）与已交付版本（v3.37）。

纪律不变：每一版都要**能跑、能测、能交付补丁**，退出条件写在版本上。

---

## 1. 判定总表

### 1.1 底层异步基础（清单第一节）

| 清单条目 | 判定 | 说明 |
| --- | --- | --- |
| 统一异步 stream 协程封装（读写/关闭/半关闭/超时/取消） | **已有** | `stream.h` + `task.h` + `coro_io.h` + `cancel.h`；超时用 `Deadline` |
| 统一 `Transport` 适配 TCP/UDP/pipe/HTTP(s)/WS(s)/KCP/QUIC | **采纳但改规格** | 见 §2.3：不是一层接口，而是 `Stream` + `Datagram` + `http::Client` 两层 + `transport::Router` |
| 连接状态机 idle/connecting/connected/closing/closed/error | **采纳（补）** | 现在由 `StreamClient`/`Session` 的关闭语义隐式表达；补一个显式 `ConnectionState` 枚举 + `OnStateChange`（3.52） |
| 定时器池（复用 libuv 定时器） | **不做（降为 P2 待量化）** | libuv timer 是堆操作，10⁴ 以下并发无可测收益；先由 3.51 的 benchmark 量化，有数据再说 |
| 内存对象池（报文/ICE 候选/缓存条目） | **部分已有（补缓存条目）** | `buffer.h` 的 `ByteBuffer` 池已覆盖报文；3.41 的 piece 缓冲复用同一套 size class；ICE 候选是小对象，不值得单独池化 |
| 链路质量统计器（RTT/抖动/丢包/goodput/滑动窗口） | **已有** | `quality.h`：RFC 3550 jitter、显式与推断丢包、P95/P99、goodput |
| 链路质量「单向延迟 / 带宽估算 / 回调」 | **采纳（补）** | `quality.h` 是纯累加器（无回调、无带宽估计）；补 `BandwidthEstimator`（基于 send/receive 时间戳的 pair 估算）+ `OnSnapshot` 回调（3.52） |
| TLV 帧编解码 + 粘包分包 + 扩展字段 | **已有** | `tlv.h`（tag/len/value、未知字段保真）+ `codec.h`（长度前缀/行分帧） |
| 消息头 `msg_id/seq/flag/payload_len` + 去重 + 累积 ACK + 窗口重传 | **已有（仅会话层）** | `signaling` 的 `Envelope` 已有 seq/ack/dedupe/离线补发；**通用可靠消息层不叠在 TCP/QUIC 上**，见 §2.4 |
| 地址工具（IPv4/IPv6/内网判定/网卡枚举/过滤 VPN 与链路本地） | **已有** | `endpoint.h` + `interface.h`（`FindByName`/`FindFor`/组播） |
| 日志 & 指标回调钩子（事件 + 计数器） | **采纳（补）** | 现有 Prometheus 导出是「拉」；补统一 `MetricSink`（counter/gauge/histogram 回调）与事件钩子，见 §3.6 |

### 1.2 传输协议（清单第二节）

| 清单条目 | 判定 | 说明 |
| --- | --- | --- |
| TCP / UDP / pipe（P0） | **已有** | `tcp::`/`udp::`/`pipe::` + `Stream`/`Datagram`，含 `reuse_port`、socket 选项、水位 |
| HTTP/HTTPS 作为传输（Range、回源、TLS） | **已有** | `http::Client/Server` + `http_service.h`（含内容编码）；Range 已支持 |
| WS/WSS 长连接双向消息 | **已有** | `ws::Client/Server` + permessage-deflate |
| KCP（弱网、可配重传/快速重传/拥塞参数） | **已有** | `kcp.h`/`kcp_stream.h`，全参数暴露 + 链路质量上报 |
| QUIC | **已落地（v3.50.0）** | 只封装 msquic，`UVPP_HAS_QUIC` 默认关（§2.8、3.49 → 3.50）；三栈（msquic / xquic / tquic）加密+明文实测对比见 `docs/QUIC-EVAL.md`，结论维持 msquic；`quic::Client/Server/Session` 与 `tcp::` 同形状 |
| 按策略自动选传输 + 故障 fallback | **采纳（补）** | 新增 `transport::Router`（3.52）；现有 `StreamClient` 只是同协议多地址重试 |
| STUN 客户端（Binding/XOR-MAPPED/Fingerprint/多服务器/重传） | **部分已有** | Binding/XOR-MAPPED/Fingerprint 已有；**缺 MESSAGE-INTEGRITY**（`0x0008`，TURN 长期凭证的前提），多服务器主备与重传策略需补（3.47） |
| NAT 四类检测 | **已有** | `p2p::Probe` + `nat.h`（2x2 备用地址面） |
| TURN 客户端（Allocate/Refresh/Permission/ChannelData/续约） | **采纳（新增）** | 3.47；挂在 `ice::RelayAllocator` |
| ICE：候选/优先级/配对/连通检查/最优通路 | **已有** | `ice.h`（RFC 8445：Ta pacing、RTO 退避、role conflict、nomination、prflx、consent freshness） |
| ICE-Lite | **采纳（补）** | 3.49；Lite 是从属角色，只需要响应检查、不主动提名 |
| 网络切换（网卡变更）重新收集 + 通路迁移 | **采纳但改规格** | 单 `Agent` 不跨地址族、不支持重启（`ice.h` 的边界）。做法：`ice::Restart`（同 agent 重新 gather + 保留对端候选）+ 双栈用两个 `Agent` + 会话级复合，而不是把双栈塞进一个 agent（3.49） |
| 连通探测限流（防探测风暴） | **已有（补每对预算）** | Ta pacing 已是全局节奏；补「每 pair 每秒检查数」上限与失败退避（3.49） |
| P2P datagram 抽象：一条 ICE 通路多路复用多条业务流 | **采纳（新增）** | 3.44：`p2p::Mux`（stream_id 前缀 + 每流窗口 + 关流），KCP/自定义可靠/裸 UDP 都能挂 |
| P2P 请求协议（FileID+BlockID+piece_index+一次性票据） | **采纳但改规格** | 票据与幂等键已有先例（`signaling` 的 `TicketSigner`）；**请求单位是 range 批次，不是单 piece**（§2.1，3.43） |
| 单 piece 超时 / 去重 / 对端并发限流 | **采纳（新增）** | 3.43/3.44：超时与去重在调度器，对端并发上限在被请求侧（`pcdn::Server` 的 in-flight 配额） |
| P2（可选）：DTLS / SRTP | **不做** | WebRTC 互通走「对端标准栈」；我们只做候选交换（`PLAN-SIGNALING.md` §12） |

### 1.3 缓存 & IO（清单第三节）

| 清单条目 | 判定 | 说明 |
| --- | --- | --- |
| piece 缓存统一接口（lookup/insert/remove/size/capacity） | **已有（`cache.h`）+ 采纳（新增 piece 包装）** | v3.37 的四个策略已经是这个接口；3.41 加 `piece::Cache`（键编码 + 级联删除 + 统计口径） |
| P0 LRU 基准 | **已有** | `cache::Lru` |
| P1 SLRU / 衰减 LFU / W-TinyLFU（生产默认） | **部分已有（补 W-TinyLFU）** | SLRU、LFU+`Decay` 已交付（v3.37）；W-TinyLFU 作为**可选策略**新增，默认值由 trace 实测决定（§2.5、3.39） |
| P2 ARC | **采纳（可选策略）** | 3.39；不进默认路径 |
| key = FileID+BlockID+piece_index；容量按 piece 数 | **采纳（改形）** | 3.41 落地为 `piece::Key{Group, Index}`：`Group` 是 64 位**块标识**（通常是块内容哈希），`Index` 是块内序号。file_id/block_id → `Group` 的稳定映射放在 catalog/block 层做，不进缓存键——缓存不该为一次查表付一次 string 哈希。**不用分片内容哈希当唯一键**：同内容片可能出现在多个块里，按内容键删除会误删别块 |
| block 失效/磁盘淘汰时清理该 block 全部 piece | **采纳（新增）** | 3.42 → 3.41 的级联删除，必须有交叉用例（§7 风险 3） |
| 输出命中率/命中数/淘汰数 | **已有** | `cache::Stats`；3.41 保证口径是 piece 而不是条目 |
| 预读：顺序请求 N 预读 N+1..N+3；随机访问关闭；仅磁盘未命中触发 | **采纳（新增）** | 3.41：`piece::Reader` 的顺序探测 + 窗口（默认 4）+ 随机模式开关 |
| IO 并发队列 + 并发上限 | **部分采纳（拆两步）** | 3.41 的 `piece::Reader` 只做**在途计数与让路**（`max_inflight` + 需求优先 + `preread_dropped`），因为 Reader 本身不发 IO；真正的并发闸门（排队、到底让谁先发）归 3.43 `pcdn::Scheduler` 的 range 批次，避免两处各有一份队列 |
| 磁盘 block 持久缓存 + 独立元数据（哈希/状态/引用/租期/损坏） | **采纳（部分）** | 3.42：`block::Store` 已落地元数据/数据分离、状态机、配额与崩溃自愈；**引用计数与租期未做**——它们在 3.44 `pcdn::Server` 有对端配额之后才有意义（没有消费者时只是两个没人读的字段） |
| 全部 piece 到齐 + 整体校验通过才可对外共享 | **采纳（新增）** | 3.42 的状态机 `kPartial → kVerifying → kSealed / kCorrupt` |
| 磁盘配额 + 磁盘 LRU 淘汰 | **采纳但改规格** | 配额按**块数**算（§2.2）；淘汰用 `cache::Lru` 的索引而不是另写一套 |
| 损坏 block 隔离、上报、不再对外服务 | **采纳（新增）** | 3.42：隔离区 + `MetricSink` 计数 + 不再进 `pcdn` 候选集 |
| 两级校验：piece XXH3 / block BLAKE3（SHA-256 兼容） | **采纳但改规格** | 默认 **XXH64 + SHA-256**：XXH64 内置（v3.38 已实现，对上游 libxxhash 逐位一致），XXH3 需上游 libxxhash（缺则 `UV_ENOTSUP`），BLAKE3 作构建开关（§2.6、3.38） |
| `Hasher` 抽象（流式更新/摘要/重置） | **采纳（新增）** | 3.38 |
| 三种校验策略（仅 block / 双校验 / 关 piece 校验） | **采纳（新增）** | 3.38 的 `verify::Policy`，默认双校验 |
| 校验失败计数分列上报 | **采纳（新增）** | 3.38：piece 与 block 的失败含义不同（重传 vs 整块重拉 + 隔离），指标必须分开 |
| 三类流量独立限速（P2P 上行/下行/回源） | **采纳（已有构件）** | 用三个独立 `throttle::Limiter`（每路一份预算）；**三档优先级用于同一路内部**（piece 请求 vs 预读/后台），不要把它们混成一个 Limiter（3.44） |
| 按传输协议单独限速 | **采纳（已有构件）** | 每个传输一个 `Limiter`，与上面正交 |

### 1.4 下载调度 / 部署（清单第四节）

| 清单条目 | 判定 | 说明 |
| --- | --- | --- |
| 多源多传输并行 piece 调度 | **采纳（新增）** | 3.43 `pcdn::Scheduler` |
| P2P 不足/打洞失败/超时 → fallback 到 HTTPS/QUIC 回源 | **采纳（新增）** | 3.43：按 `(piece → 源)` 的打分与失败计数降权，两轮失败后走 `http::Client` Range |
| 同一 piece 不重复向多源请求 | **采纳（新增）** | 3.43：在途表（`piece::Key` → 单一 owner），重复请求合并等待 |
| 失败 piece 重排 + 换传输重试 | **采纳（新增）** | 3.43：重试携带「上次失败的传输」作为排除项 |
| 任务队列/优先级/限流防风暴 | **采纳（新增）** | 3.45 `deploy::TaskManager`（并发任务上限 + 每任务在途 piece 上限） |
| 任务状态机 pending→running→success/failed/cancelled | **采纳（新增）** | 3.45，含「取消后所有关联流关闭、资源回收」的用例 |
| 进度上报（整体/block/失败原因/所用传输） | **采纳（新增）** | 3.45，走信令的资源增量同步（已有 `catalog` 通道），带 seq + 指数退避 |
| 断点优化（本地已有合法 block 直接跳过） | **采纳（新增）** | 3.45：`block::Store` 的 `Sealed` 状态即「跳过」依据 |
| 传输协议优选策略自动评估 | **采纳（新增）** | 3.51 的 `transport::Router` + 3.43 的按源打分（历史 RTT/失败率） |

### 1.5 拨测诊断（清单第五节）

| 清单条目 | 判定 | 说明 |
| --- | --- | --- |
| ICMP ping（多包采样、权限不足标记不可用） | **采纳（可选模块）** | 3.50：`probe::Icmp`，独立编译开关 + 启动能力探测，不可用 `UV_ENOTSUP` 并上报「能力不可用」（§2.7） |
| tracert / traceroute | **同上** | 3.50，与 ping 同一模块（TTL 递增 + 每跳超时） |
| TCP 拨测（connect 耗时） | **采纳（新增）** | 3.50，用 `tcp::Client` |
| UDP 拨测（自定义回包、单向/双向丢包与时延） | **采纳（新增）** | 3.50，用 `udp::` + 序列号与时间戳；也可作 KCP 基线 |
| DNS 拨测（自定义 resolver、A/AAAA、耗时） | **采纳（新增）** | 3.50，用 `resolve.h`（可指定服务器） |
| TLS 握手专项（证书校验耗时、握手耗时、异常检测） | **采纳（新增）** | 3.50，用 `tls::` + 证书链结果 |
| HTTP/HTTPS 基…（清单在此截断，按「基线测速/首包/状态码」补全） | **采纳（新增）** | 3.50：首字节时间、总耗时、状态码、TLS/连接复用命中 |
| 拨测低优先级、限速、结果上报 | **采纳（新增）** | 3.50：所有探针走 `throttle::Limiter` 的 `kBackground` 档；结果统一 `probe::Report` |

---

## 2. 必须改规格的 8 处（结论）

1. **`piece = 8 KB` 只作校验/缓存/重传粒度**；P2P 请求单位是 **128–256 KB 的 range 批次**。
   否则 20 ms RTT 下单流上限约 400 KB/s，要 50 条并发才跑满 20 MB/s。
2. **`block` 默认 64 MB 且写进资源元数据**（wire 只有 `file_id` + `block_id`，不敏感）；
   磁盘配额按块数算，不按字节。
3. **`Transport` 不是一层接口**：`Stream`（字节/消息）+ `Datagram`（报文）+ `http::Client`
   （请求-响应）+ `transport::Router`（选路与 fallback）。
4. **可靠消息层不叠在 TCP/QUIC 上**：只在 UDP 裸通道用 KCP；应用层幂等键负责去重。
5. **W-TinyLFU / ARC 作为可选策略**，默认值由同一份 trace 的实测结果决定（不靠直觉）。
6. **校验算法分层**：piece 默认 **XXH64**（v3.38 已内置，对上游 17 组向量逐位一致），
   block 默认 SHA-256（OpenSSL 已有），BLAKE3 走 `UVPP_HAS_BLAKE3`。
   **XXH3 修正为"需上游 libxxhash"**：它的规范含 192 字节官方 secret 与 SIMD 路径，
   手写实现只会在部分长度上与官方不一致（两端摘要不同、短流不复现），所以 `hash::Available(kXxh3)`
   返 false、`Create` 报 `UV_ENOTSUP`；链上 `libxxhash` 再接线即可。理由：块校验是 64 MB 一次的大活，
   SHA-256 有硬件加速且零新依赖。
7. **ICMP/tracert 与既有「不做」不冲突**：TCP/UDP/DNS/TLS/HTTP 拨测进库；ICMP/tracert
   作可选模块 + 能力探测，缺权限只标「能力不可用」。
8. **QUIC 只封装上游（msquic）**；**TURN 只做客户端**，挂 `ice::RelayAllocator`。
   （3.50 动工前用同一损伤代理实测了 msquic / xquic / tquic 三栈的加密与 1-RTT 明文模式，
   结论维持 msquic：xquic 无 Windows 支持、tquic 默认 pacing 在虚拟化定时器上吞吐塌缩且明文带 RTT 会挂起，
   详见 `docs/QUIC-EVAL.md`；v3.50.0 已按此落地。）

另：清单写 C++20，仓库地板是 C++23（`Result` 因 GCC 11 无 `std::expected`）。维持 C++23。

---

## 3. 补充进计划的新条目

以下 7 项在清单里没有单独成条，但按现有代码的边界必须补，否则上面那些条目实现时会卡住：

### 3.1 STUN `MESSAGE-INTEGRITY`（P0，3.47）
现状 `stun.h` 只有 Binding / XOR-MAPPED / FINGERPRINT。TURN 的长期凭证（`Allocate` 必须带
`MESSAGE-INTEGRITY`）没有它就无法实现；同时 STUN 认证（`USERNAME`/`REALM`/`NONCE` +
`MESSAGE-INTEGRITY-SHA256`）也依赖它。

### 3.2 链路质量的「带宽估算 + 回调」（P1，3.51）
`quality.h` 明确是纯累加器（无 loop、无回调、无分配），这很好，但调度需要两样它现在没有的东西：
`BandwidthEstimator`（pair 内 send/stall/ack 三段式估算）与 `OnSnapshot` 回调（把快照送进
`pcdn::Scheduler` 的源打分）。

### 3.3 三路限速与优先级的组合规则（P0，3.44）
「P2P 上行 / P2P 下行 / 回源」是**三个独立预算**（三个 `Limiter`），而 `throttle::Priority`
的三档是**同一预算内部**的抢占关系（piece 请求 vs 预读 vs 后台拨测）。清单把两者写在一句里，
实现者极易做成「一个大 Limiter 分三档」，结果是回源把 P2P 挤死或反之。

### 3.4 `pcdn` 服务端（被请求侧）（P0，3.44）
清单只有下载侧。没有服务端就没有「对端并发请求限流」「票据兑现」「损坏块不再提供」的落点。
形状：`pcdn::Server`（应答 piece 请求、按票据校验、按对端 in-flight 配额限流、只从 `Sealed` block 取数）。

### 3.5 `MetricSink`（P1，3.51；指标聚合框架见 3.62）
现在每个模块自带 `Stats` + 一个 Prometheus 文本导出。清单要求「日志 & 指标回调钩子」，
需要一层统一接口（counter/gauge/histogram + 事件），否则每个新模块都要再写一套导出。
v3.62 在此基础上补齐**轻量、无依赖的指标聚合框架**：`MetricSink` 只作为定时批量上报出口，
不再等于「每模块自己维护 Stats + 导出文本」；**uvpp 不引入 OpenTelemetry SDK / OTLP**。

### 3.6 `ConnectionState` 与事件钩子（P2，3.51）
显式状态枚举 + `OnStateChange`，让上层不必从「读返回 `UV_EOF`」反推连接处于什么阶段。

### 3.7 崩溃自愈（P0，3.42）
`block::Store` 的元数据与 64 MB 数据文件不是一次原子写。必须有：启动扫描（孤儿数据文件 /
`kVerifying` 未完成 / 元数据与数据哈希不一致）与处置策略（删除 / 重新校验 / 隔离）。

---

## 4. 排期（v3.38 → v3.52）

| 版本 | 内容 | 优先级 | 退出条件 |
| --- | --- | --- | --- |
| **3.38** ✅ | `uvpp/hash.h`：`hash::Hasher` 流式（**XXH64 内置**、SHA-256 走 OpenSSL、XXH3/`libxxhash` 缺失即 `UV_ENOTSUP`、BLAKE3 待接）+ `verify::Policy`/`Algorithms`/`Stats`（三模式 + 算法期校验 + 两级失败分列）——**已完成 v3.38.0**：17 组长度 × 2 seed 对上游逐位一致、9 种分块 == 一次性、534 单测全绿 | P0 | 已知向量；流式分块 == 一次性；算法不可用 `UV_ENOTSUP`；两种失败计数分列 |
| **3.39** ✅ | `cache::WTinyLfu` + `cache::Arc`（可选）+ `benchmarks/cache_trace.cc`（同一 trace 对比 SLRU）——**已完成 v3.39.0**：`Find`/`Get` 喂频率（未命中也喂、`Put` 不喂）、严格大于准入、草图宽度下限 64、`Arc` 影子命中入 T2 且 T1 命中不升段；四类 trace × 六策略命中率表进 `docs/DESIGN.md` §17.47，**默认仍为 `Slru`**（wtlfu 扫��� 11.33% vs 12.30%、漂移 67.58% vs 68.17%，未过"不劣于"的线） | P1 | 命中率对比表进文档（已进）；不劣于 SLRU 才改默认（未过，默认不动） |
| **3.40** ✅ | `uvpp/heat.h`：`heat::Counter`（count-min 上界估计 + Space-Saving `TopK` 与误差界 + epoch 惰性半衰 + 候选集快照）——**已完成 v3.40.0**：5 个窗口后 `100 → 3` 且掉出 TopK；`count >= 真值` 且 `count - 真值 <= error`；快照往返一致、坏快照一律 `UV_EPROTO`；549 单测全绿 | P1 | 衰减后旧热点掉出 TopK；误差界有界；快照可被信令下发 |
| **3.41** ✅ | `piece::Cache`（条数 + 字节双预算 LRU、按 `Group` 级联删除、超单片上限拒收）+ `piece::Reader`（顺序检测、预读窗口、在途去重、`max_inflight` 让路、随机模式退让、失败不推进游标、序号不回绕），Reader **不做 IO** 只产出 `Plan`——**已完成 v3.41.0**：`bytes_resident`/`evicted_bytes` 账目闭合；级联删除不误伤别块同内容片；随机访问零预读；末片不回绕；558 单测全绿 | P0 | 命中/淘汰/级联删除记账正确；随机访问不触发预读；缓存满由策略决定牺牲者 |
| **3.42** ✅ | `block::Store`（一块一目录、meta 尾校验 + 原子 rename、`kPartial→kSealed`、`kCorrupt` 隔离、块数/字节配额 + LRU、按需 `Verify`、**崩溃自愈**）——**已完成 v3.42.0**：meta 是唯一真相且第一片前就落盘（否则在途块全变孤儿）、片写入 rename 不 fsync（理由见 DESIGN §17.50.3）、启动只校验片数不重算摘要、已封块丢片重开即判损坏、孤儿目录进隔离、配额只淘汰最久没用的已封块且不淘汰刚写的那一块；9 条用例、567 单测全绿 | P0 | 半截 block 不可见；损坏块进隔离且不进候选集；重启后孤儿/半成品被正确处理 |
| **3.43** ✅ | `pcdn::Scheduler`（连续片组批、在途/排队去重、失败重排 + 排除刚失败的源、源打分 = base×成功率/(1+负载)、每源与全局在途上限、`Tick` 超时收回并降权、P2P 全失败自动回源）——**已完成 v3.43.0**：header-only 纯决策组件，时间由调用方传入（用例里"超时"就是一个数字）；10 条用例、577 单测全绿 | P0 | 单 piece 同时只有一个 owner；源全失败自动回源；慢源不拖住整体 |
| **3.44** ✅ | `pcdn::Server`（票据兑现、对端 in-flight 配额、只服务 `Sealed`）+ 三路独立 `Limiter` + `p2p::Mux`（一条 ICE 通路多流）——**已完成 v3.44.0**：`resource::Registry` 按"插到 3.44 前"的要求随本版先落地并接进 `Handle`；`pcdn::ServerOptions/ServerStats` 加前缀避开 `Scheduler` 的 `pcdn::Options/Stats`；`p2p::Mux` 用 `Role::kClient/kServer` 分奇偶流 id（否则两端同时 `Open` 撞号）、`kFin` 必须空 payload；23 条新用例、600 单测全绿 | P0 | 服务端只从已封块取数；三路限速互不挤压；多流共享一条通路且可单独关流 |
| **3.45** ✅ | `deploy::TaskManager`（队列/优先级/并发上限、状态机、取消回收、进度上报、断点跳过、资源增量上报带 seq+退避）——**已完成 v3.45.0**：纯决策层，时间全部入参（`NextReport(now)`/`OnReport(seq,ok,now)`），退避规则在用例里只是一个数字；断点跳过放在 `Submit` 里做（全跳过即 `kSuccess` 且不占 `max_running`）；`Registry::Reserve(kConnection)` 被拒时返空并记 `denied_resource`（**不跳队去跑低优先级**，否则饥饿在统计里看不见）；上报与任务状态解耦，`seq` 只认当前值（旧回执 `UV_EINVAL`）；11 条用例、611 单测全绿 | P0 | 取消后无泄漏；上报重试不产生重复副作用；已 `Sealed` 的块直接跳过 |
| **3.46** ✅ | `circuit::Breaker`（原 PLAN-HARDENING 3.52，按 §5 提前插入）——**已完成 v3.46.0**：键是 `(peer, transport)`（TCP 与 KCP 各记各的账）；三条触发线 = 连续失败 / 超时率 / 失败率（`min_samples` 之后才判）；窗口用样本数而非时间窗；冷却期内失败**不延长**冷却（只记 `late_feedback`）；半开只放 `half_open_probes` 个受控探测，成功累计达标即整段恢复并清窗，探测失败立刻重熔；人工阻断 `SetManual` 与熔断状态互不覆盖；键表按 `max_keys` LRU 有界；`OpenKeys()` 给剔坏连接用；14 条用例、625 单测全绿 | P0 | 连续失败达阈值后新请求立即失败并带原因；冷却后半开探测一次成功即恢复；与 `SetPeerPolicy` 的人工阻断互不覆盖 |
| **3.47** ✅ | STUN 补 `MESSAGE-INTEGRITY`（HMAC-SHA1 `0x0008` + HMAC-SHA256 `0x001C`、FINGERPRINT 重算、`LongTermSecret` 的 MD5 派生、`VerifyIntegrity` 常量时间校验）+ 多服务器主备重传 `Client::ExchangeAny`——**已完成 v3.47.0**：`Encode()` 不知道密钥、写不了自指的 length，所以签名顺序固定为"摘旧 MI/指纹 → 按含 MI 的长度算 HMAC → 追加 MI → 重算指纹并留在尾部"；校验吃**原始字节**（`Decode` 之后 length 已丢）；同一服务器先按 `backoff` 打死再换下一个，换服务器时 RTO 归零；`UV_ECANCELED` 不参与切换；无 OpenSSL 构型一律 `UV_ENOTSUP`（走 `EVP_Digest` 自拼 HMAC，不用废弃的 `HMAC()`，否则 0 警告破功）；RFC 5769 §2.1/§2.4 逐字节向量验过；10 条用例、636 单测全绿 | P0 | 篡改任一覆盖字节即 `UV_EACCES`；指纹仍在尾部且 CRC 独立可验；主挂备快时 `server_index == 1` 且不继承主服务器的退避 |
| **3.48** ✅ | `turn::Client`（Allocate/Refresh/Permission/ChannelData + 续约）挂 `ice::RelayAllocator`——从 3.47 拆出：TURN 的报文构造依赖 3.47 的完整性，但体量与 STUN 侧不是同一档，混在一版里两边都测不透——**已完成 v3.48.0**：方法号只占低 4 位（类位在 bit4/bit8，用 `0x0FFF` 会把 `0x0013` 读成 19）；401 挑战后用**同一事务号**重发并签名；`Sign()` 先摘 USERNAME/REALM/NONCE/MI 再加（防叠加）；ChannelData 4 字节头与 STUN 类型天然不重叠，`Receive()` 先按它分流、再退回 `Message::Decode`，迟到的控制响应被跳过；`BindChannel` 双向清旧映射；486/508 → `UV_ENOSPC`、5xx → `UV_EIO`、其余 4xx → `UV_EACCES`；`ice::RelayAllocator` 只收集 relay 候选，`BuildPairs` 明确跳过并计 `relay_pairs_skipped`（硬建对只会白等超时）；6 条用例、642 单测全绿（默认构型 578） | P1 | 假 TURN 服务端下四条路径（401→Allocate→Permission→ChannelBind→收发→Refresh→Deallocate）；分配失败/超时都回调；映射端口与 `p2p::Socket` 一致（留 3.49） |
| **3.49** ✅ | ICE 增强：ICE-Lite、`Restart`（同 agent 重收集 + 保留对端候选）、每 pair 检查预算与失败退避、**relay 候选的数据面接线**（用分配的 socket 收发 + permission 生命周期 + 让 relay pair 真正参与检查）——**已完成 v3.49.0**：`RelayAllocator` 三个数据面虚函数（默认 `UV_ENOTSUP`），`DoTransaction(local, …)` 在 `local.type==kRelay` 时走 `SendViaRelay` 并计 `relay_checks`；`Agent::Send` 对 `kRelay` 对走 `TrySendViaRelay`（`relay_data_sent`），`RelayReader` 协程循环 `ReceiveViaRelay` 复用 `OnDatagram`（`relay_data_received`）；`BuildPairs` 仅在分配器缺数据面时才跳过并计 `relay_pairs_skipped`；`Role::kLite` 只应答不检查（`checks_sent==0`、`requests_answered>0`）；`Restart()` 换 ufrag/password、清 pairs 与失败计数、保留远程候选、只留 relay 重收集本地（无远程凭证 `UV_EINVAL`）；`max_pair_failures`（默认 2）+ `max_checks_per_second`（默认 50，间隔 ≥ `max(ta, 1000/rate)`）；`turn::Client` 改为按形状统一分派控制面/数据面（按需启动的泵 + 事务表 + 数据收件箱）并新增 `SendNow`，`turn::Allocator` 缓存 permission；新增 `tests/test_ice_relay.cc` 5 条，`test_turn.cc` 6 条，**647 用例 / 76 组**（默认 583） | P1 | Lite 只应答不提名；Restart 后旧 pair 被丢弃且新 pair 选出；探测风暴被预算挡住；relay pair 能连通且 `relay_pairs_skipped` 归零（全部满足） |
| **3.50** ✅ | `quic::Client/Server/Session`（封装 msquic，`UVPP_HAS_QUIC` 默认关；选型见 `docs/QUIC-EVAL.md`）——**已完成 v3.50.0**：`quic::Session` 实现 `Stream`，`-DUVPP_QUIC=ON -DUVPP_MSQUIC_ROOT=<prefix>` 接 msquic（安装导出带 `msquic::msquic` IMPORTED 目标）；`Outgoing` 保活到 `SEND_COMPLETE`（msquic 不拷贝发送缓冲）；`LoopGate` 把回调 Hop 回 loop 且 loop 先死时走 teardown 内联路径，**死 gate 不按 `Loop*` 地址复用**；`Close` 在对端 FIN 后发 FIN（干净 EOF）、客户端关闭必关连接；`plaintext()` 回读两端协商结果；`Read` 错误优先 ECONNRESET、握手超时 ECANCELED→ETIMEDOUT；21 条 `quic.*` 用例 + `examples/quic_echo.cc`，**668 用例 / 77 组**（非 QUIC 构型 647，ASan `quic.*` 21/21，35 示例 exit 0） | P1 | 与 `tcp::` 同形状；关掉开关零依赖；独立 CI job；`Options::allow_plaintext` 仅基准用（21 条用例覆盖全部验收点） |
| **3.51** ✅ | `probe::`：Tcp/Udp/Dns/Tls/Http 五类 + 可选 `probe::Icmp`（能力探测）——**已完成 v3.51.0**：`probe::Prober` 统一 `Options`/`Report`/`Kind`，五类探针逐项给出耗时/丢包/状态（TLS 支持 CA/SNI、HTTP 带 status 与 body 字节），所有探测经 `throttle::Limiter` 的 `kBackground` 档；`DetectCapabilities()`/`probe::Icmp`/`Tracert` 默认返回 `UV_ENOTSUP` 并标 `capability_unavailable`；7 条 `probe.*` 用例 + `examples/probe_diag.cc`，**654 用例**（QUIC 构型 675 / 78 组，36 示例 exit 0） | P1/P2 | 五类各自给出耗时/丢包/状态；无权限只标能力不可用；全部走 `kBackground` 档（全部满足） |
| **3.52** ✅ | `transport::Router`（策略选路 + fallback）+ `MetricSink` + `ConnectionState`/`OnStateChange` + `BandwidthEstimator` + 整机联调 + 部署手册——**已完成 v3.52.0**：`transport::Router` 统一把 TCP/KCP/QUIC 拨成 `Stream`，支持 `order`/显式 `routes`、每路由重试、`fallback` 开关、`trail` 与 `stats`；`RouterStream` 在 EOF/Close 时推进 `Closing→Closed` 并上报 `MetricSink`；`metrics::MetricSink` 统一 counter/gauge/histogram/event；`ConnectionStateTracker` 显式状态机；`BandwidthEstimator` send/stall/ack 三段式估算 + `SetOnSample`；`LinkQuality::SetOnSnapshot` 推送快照；7 条 `router.*` 用例 + `examples/router_fallback.cc`；`docs/DEPLOYMENT.md` 含 systemd/ulimit/路由降级/`tc netem` 矩阵与基线记录（本机无 `CAP_NET_ADMIN`，netem 执行项标注待有权限测试机；基线/弱网口径与报告字段已固定）；**661 用例**（QUIC 682 / 79 组，37 示例 exit 0） | P0 | 同一业务消息在 TCP/KCP/QUIC 间切换不改调用方（TCP/KCP 已实测，QUIC 复用既有 Stream 用例）；netem 报告含 goodput、P95/P99、CPU、Jain（口径与手册已定义，本机权限不足未跑） |
| **3.61** ✅ | `log::Logger` 统一日志抽象 + 可选 Mars xlog 适配组件（`-DUVPP_LOG_MARS_XLOG=ON`，默认关） | P1/P2 | 统一 `log::Sink` 回调接口（级别/时间戳/线程/tag/消息，纯错误码不抛异常）；`log::MarsXlog` 复用 xlog 的 mmap 环形缓冲、压缩与崩溃保日志，支持 Windows/Linux/Android/iOS/macOS；默认关闭且核心零新增依赖；外部业务可注入自定义 `log::Sink` 替换后端而调用点不变 |
| **3.62** ✅ | `metrics::` 轻量无依赖指标统计框架：内存聚合连接 / 传输 / 缓存 / 打洞核心指标，定时批量上报；采样策略由业务层控制（不引入 OpenTelemetry） | P1 | 热路径仅预注册句柄的原子累加（无锁、无堆分配）；`metrics::Registry` 聚合四类核心指标，`metrics::Reporter` 按配置间隔批量拉取快照/差量回调业务上报口（不内置网络发送）；采样（全量/概率/按 key 上限）由业务层回调决定；零 OTel/Prometheus 第三方依赖，关闭开关零开销 |
| **3.63** ✅ | 自研 `log::MmapSink` mmap 环形缓冲日志插件（借鉴 xlog 设计思想，**零 Mars 源码/库依赖**；`-DUVPP_LOG_MMAP=ON`，默认关） | P1/P2 | 保留 `log::Sink` 抽象层与 `log::Logger` 调用点不变；独立实现 mmap 环形缓冲、日志滚动/按日切分与大小切分、崩溃后恢复未落盘日志、队列满/映射失败降级兜底；覆盖 Windows/Linux/Android/iOS/macOS；关闭开关零新增依赖/符号；独立插件可替换后端 |
| **3.64** ✅ | 核心组件真实指标接入：`metrics::BridgeSink` + `piece::Cache`/`ice::Agent` 直连核心句柄（v3.62 收尾补强） | P1 | `BridgeSink` 把 `Router` 的连接/字节事件无锁映射到预注册句柄；`Router` 补 `bytes_read`；`piece::CacheOptions::metrics` 更新命中/未命中/淘汰/驻留字节；`ice::AgentOptions::metrics` 更新 STUN 请求/候选对成功失败/检查耗时/relay 降级；关闭指标后热路径无额外分支；测试覆盖真实 Router/Cache/ICE 事件与 Registry 值一致 |

依赖：3.38 → 3.41/3.42（校验是存储前置）→ 3.43 → 3.44 → 3.45 → 3.46；
3.39/3.40 可并行；3.47 → 3.48（TURN 的报文要用 3.47 的完整性；本版只交出候选）→ 3.49（relay 数据面接线 + ICE-Lite + Restart + 检查预算，已完成）；3.50/3.51 互不依赖，可穿插。3.46（熔断）只依赖 3.45 的并发压力样本，与 3.47 之后无耦合。

**3.61 日志抽象与 Mars xlog 可选适配（✅ 已完成 v3.61.0，默认 700 用例/84 组、QUIC 721/85）**：`log::Logger` 作为 uvpp 内部唯一日志出口，核心默认只保留可注入的 `log::Sink` 回调（默认空实现，不硬链日志库）；`log::MarsXlog` 作为独立编译组件（`-DUVPP_LOG_MARS_XLOG=ON`）封装 Mars xlog，复用其 mmap 环形缓冲、日志压缩、崩溃保日志，覆盖 Windows / Linux / Android / iOS / macOS 五平台；可按需开关，关闭时核心零新增依赖；业务方可替换自定义 `log::Sink` 后端，调用方 API 不变。日志写入失败只计数/降级，不改变业务错误码；验收含五平台构建、关闭开关无 xlog 符号依赖、崩溃后最后日志可恢复、自定义 sink 替换用例。3.61 与 3.51/3.52/3.53–3.60 均不耦合，可独立穿插。

**3.62 指标统计框架（不引入 OpenTelemetry，✅ 已完成 v3.62.0，默认 705 用例/85 组、QUIC 726/86）**：uvpp 内部提供轻量、无第三方依赖的 `metrics::` 框架（自研原子计数 + 固定桶直方图，自建快照格式），不引入 OpenTelemetry SDK / OTLP 导出器。核心在内存中聚合四类指标：连接（新建/活跃/关闭/失败/超时）、传输（收发字节/包数、RTT/jitter、重传/丢包、队列深度）、缓存（命中/未命中/淘汰/驻留字节）、打洞（STUN/ICE 候选对成功失败、检查耗时、relay 降级次数）；业务可按需扩展自定义指标。热路径只做预注册 `Counter/Gauge/Histogram` 句柄的原子操作（不做 map 查找、不加全局锁、不堆分配）；`metrics::Reporter` 按配置周期批量拉取差量快照并交给业务上报回调（不内置网络发送/重试）；采样策略（全量/概率/按 key 上限/只采异常）完全由业务层控制，库不强制采样，也不改变业务错误码。验收：四类指标聚合值与真实事件一致；定时批量上报间隔与总数准确；采样开关由业务回调决定；关闭指标后热路径无额外分支/分配；高并发压测主 IO 路径 P99 开销在预算内；编译产物无 OTel/Prometheus 依赖。3.62 与 3.51/3.52/3.53–3.61 均不耦合，可独立穿插。

**3.63 自研 mmap 环形缓冲日志插件（零 Mars 依赖，✅ 已完成 v3.63.0，OFF 706 用例/86 组、ON 711/86、QUIC OFF 727/87）**：参考 xlog 的 mmap 环形缓冲 + 崩溃保日志设计思想，但在 uvpp 内独立实现，不引入 Mars 源码、头文件或库依赖；作为 `log::MmapSink`（实现 `log::Sink`）的可选编译插件（`-DUVPP_LOG_MMAP=ON`，默认关），保留 `log::Logger`/`log::Sink` 日志抽象与业务调用点不变。核心机制：日志文件数据区 `mmap` 为固定大小环形缓冲（写指针原子推进、持久化 checkpoint），后台/写入路径按块刷盘；支持按文件大小滚动、按日期滚动与保留数量/天数清理；进程异常退出后下次启动扫描 mmap 残留并恢复最后一段日志到归档文件；写满、mmap 失败、磁盘满/IO 失败时自动降级到丢弃计数或可注入的兜底 Sink，不阻塞业务线程、不改变业务错误码；纯跨平台抽象封装（Windows `CreateFileMapping`/`MapViewOfFile`，POSIX `mmap`/`msync`）覆盖 Windows / Linux / Android / iOS / macOS。验收：五平台可编译（至少 Linux 实测构建与运行，其余平台走跨平台层与 CI 矩阵）、关闭开关时无 mmap 日志符号/新增依赖、日志滚动与保留清理正确、模拟崩溃（未 `Flush` 强杀）后重启恢复最后日志、降级兜底计数正确、可替换自定义 Sink 且调用点不变；3.63 与 3.61/3.62 可独立穿插，不依赖 Mars xlog 开关。

**3.64 核心组件真实指标接入（v3.62 收尾补强，✅ 已完成 v3.64.0，默认 709 用例/86 组、QUIC 730/87）**：`metrics::BridgeSink` 将 `transport::Router` 的 `MetricSink` 事件映射到 `Registry::core()` 预注册句柄；`piece::CacheOptions::metrics`、`ice::AgentOptions::metrics` 可直接传 `&registry.core()`，分别在缓存命中/淘汰/驻留字节与 ICE 检查/候选对/中继结果路径更新核心句柄。三者热路径只做预注册句柄原子操作（无锁、无 map 查找、无堆分配），`UVPP_HAS_METRICS=0` 时相关代码完全消失；既有 `CacheStats`/`ice::Stats`/`Router::Stats` 不变。验收：真实 TCP Router、真实 `piece::Cache`、真实双 Agent loopback ICE 连接产生的 Registry 计数与组件事件一致；`BridgeSink` 对未知事件只计 `unmapped`；`Registry* == nullptr` 安全。

---

## 5. 不进计划

| 能力 | 原因 |
| --- | --- |
| TURN 服务端 / SDP / trickle-ICE / DTLS-SRTP | 既有边界（`PLAN-SIGNALING.md` §12、DESIGN §18） |
| OpenTelemetry SDK / OTLP 导出器 | 不引入第三方可观测 SDK；3.62 自研轻量 `metrics::` 框架 + 业务回调批量上报，需要 OTLP 时由业务侧在回调外接 |
| 自研 QUIC 栈 | 只封装上游 |
| 媒体编码 / RTP / SFU | 需求本身排除 |
| 调度权重、计费表、多租户 | `Ranker` 接口 + 参考实现；权重是业务数据 |
| 分层时间轮定时器池 | 先量化（3.51），P2 待数据 |
| 双栈塞进单个 ICE agent | 一个 agent 一个地址族是 `ice.h` 的既有边界；双栈=两个 agent + 会话级复合 |
| 通用可靠消息层（TCP 上再叠 ACK 窗口） | §2.4 |

---

## 6. 风险与验收

1. **批次化必须进协议定义**（§2.1）。否则 8 KB 粒度会被实现成「一 piece 一请求」，
   上线症状是「吞吐上不去、CPU 高、对端限流」，最难归因。
2. **两级校验的失败处置不同**：piece 失败只重传该片，block 失败整块重拉 + 隔离。
   指标必须分开，共用一个计数器会让故障定位失焦。
3. **block 淘汰必须级联清 piece**：否则内存留着「磁盘上已不存在的块」，`pcdn` 会把它们当
   可服务数据。3.41/3.42 必须有交叉用例。
4. **QUIC 的构建矩阵**：msquic 带 C 依赖 + 平台差异（Windows schannel / Linux OpenSSL），
   默认关、单独 CI，否则核心库可移植性被拖下水。
5. **W-TinyLFU 的草图内存**：count-min 位宽/深度决定误差与内存，piece 缓存（8 KB × 10⁵）
   必须单独核算，不能照抄网页缓存经验值。
6. **磁盘 fsync 与吞吐的取舍**：`Sealed` 之前的落盘策略决定「重启后有多少块要重拉」，
   默认 `kVerifying` 完成才 fsync，metadata 用追加日志而非原地改。

---

## 7. PCDN v1 资源索引缓存与数据面协议任务书加入开发计划（2026-12-26）

来源：《PCDN v1 资源索引缓存与数据面协议及实现任务书》v1.0（<https://feishu.doubao.com/docx/YSQVd0wK2onZrExaKUdcj6MQnNd>，写作时 revision 28；2026-12-26 复查为 revision 60，变更与新增批次见 §9）。
定位：此前 `pcdn` 相关条目（§3.41–3.45）只定义了「块/片缓存、调度、节点服务」的组件边界，**没有定义资源身份、字节布局、索引格式与表决规则**。本任务书补齐这一层，作为 PCDN 资源面的**权威规格**：字段、Tag、类型、字节序、常量以任务书为准，本文件只记录落地批次、与现状的差异裁决和不可协商项。

### 7.1 归属划分

| 内容 | 归属 | 理由 |
| --- | --- | --- |
| 消息信封 / TLV / `file_id` / digest / block·piece 布局 / ticket claim | `include/uvpp/pcdn/resource/` | 纯领域模型与编解码，无外部依赖，可被索引服务、节点、客户端三端共享 |
| 数据面（Block/Piece 请求、重组、校验、断点） | `include/uvpp/pcdn/data/` | 只依赖 uvpp 传输与 `core/hash.h` |
| 索引服务、资源节点、PostgreSQL 表、Redis 仓库实现 | `services/resource-index/`、`services/pcdn-node/` | 业务服务，**不进 uvpp core**（任务书 §14.5、§19.6 一致） |
| Redis / PostgreSQL 客户端 | 独立组件（RESP 最小客户端 / libpq 非阻塞） | 同上；不把存储协议混进 `pcdn::`。Redis 客户端见 `docs/PLAN-REDIS.md`（`include/uvpp/store/redis/`，`UVPP_REDIS=ON`）；PostgreSQL 客户端（libpq 异步封装）见 `docs/PLAN-POSTGRES.md`（`include/uvpp/store/postgres/`，`UVPP_POSTGRES=ON`）；P3 只依赖 `RedisCommandPort`（字节级）与 `PgCommandPort`（单语句文本端口），两者的适配器都放 `pcdn/resource/`，`store` 层不反向依赖 `pcdn` |

### 7.2 与当前仓库的差异与裁决

| 项 | 现状（v5.5.5） | 任务书要求 | 裁决 |
| --- | --- | --- | --- |
| 块身份 | `pcdn::piece::Key{Group uint64, Index uint32}`，`Group` 注释为「块内容哈希」 | 权威身份 = `file_digest(32B) + block_id(uint32)` | **权威身份上移到 `pcdn::resource::BlockKey`**；`piece::Cache` 保留为内存缓存组件，`Group` 降级为「调用方给的派生键」，由 `block::Store` 在 meta 中保存完整 `BlockKey` 以便冲突检测。派生键不得用于任何跨节点/跨进程判定 |
| 片编号 | `piece::Index` 为块内序号 | `piece_id` 为**文件范围全局编号**（`piece_id / 8192` = block_id） | 数据面统一用全局 `piece_id`；进入 `piece::Cache` 时按 `Index = piece_id % 8192` 映射，映射函数只在布局模块里写一次 |
| 常量 | 未集中定义 | `67108864` / `8192` / `8192 pieces` 永久固定 | 新增 `BlockLayout`/`PieceLayout`，常量单点定义，业务代码禁止手写乘除；加编译期断言 |
| 资源身份 | `pcdn::resource::Registry` 用 `Slot`/`Kind` 等抽象标识 | `file_id = host/path`（**不含 scheme**、不含 query/fragment/默认端口）→ `SHA256` | 新增 `FileIdBuilder` + `file_digest`；`Registry` 的键改为 `file_digest`，`file_id` 原文只存在于 `ResourceCatalog`（PG/内存），绝不进 Redis；`file_id` 里没有 scheme，实际下载用哪个 scheme 只能取自 `source_url` |
| 摘要 | `core/hash.h` 已有 `kSha256`（流式） | `SHA256(file_id)`、`SHA256(block 原始字节)` | 直接复用 `core/hash.h`，不新引密码学库；ws 的 SHA-1 实现不动 |
| 票据 | `pcdn_server.h` 的 `TicketValidator::Validate(ticket, now)` 只携带 peer/group | ticket 绑定 `file_digest`、block 范围、客户端、节点范围、权限位、nonce、签名 | 扩展 `Ticket` claim 结构（`file_digest` + block range + perms + exp + nonce），`TicketValidator` 接口签名不变，签名仍走 `signaling::TicketSigner`（HMAC-SHA256） |
| 线格式 | p2p 协商用 `uvnp_v2.proto` 的 proto3 wire（`src/p2p_wire.cc`） | 资源面统一信封 `Magic 0x5550 + Version + Flags + MessageType + RequestId + Status + PayloadLength + TLV` | **两个域并存、不互相复用**：uvnp v2 只管 p2p 协商；资源面（部署/节点列表/数据面/删除）全部走新信封。理由：proto wire 没有消息级 `Status` 与 `RequestId` 语义，混用会出现两套错误模型 |
| 编解码 | `uvpp::util::codec`（后缀式 `_be`/`_le`，TLV 已有） | 全部复用 `codec`，禁止 `memcpy` 结构体 | 直接复用；`Tag u16 / Length u32` 与现有 `tlv::` 的 `Tag+Len+Value` 一致，只补「未知 Tag 跳过」「重复关键字段 → `UV_EPROTO`」 |

### 7.3 批次划分（T0–T11 → P1–P6）

| 批次 | 覆盖任务 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| **P1** ✅ v5.6.0 | T0 | `resource_protocol.h`（信封/MessageType/Status）、`resource_codec.h`（TLV 编解码 + 深度与长度上限）、单测 21 项 | 无 | 全字段往返；截断/超长/非法 Length/重复关键 Tag 均返回明确错误；fuzz 不崩溃（已达成：943 单测 0 失败、ASan/UBSan 无报告） |
| **P2** ✅ v5.6.1 | T1 | `file_id.h`、`layout.h`（Block/Piece）、`uint32` 边界检查、单测 32 项 | P1 | 已达成：§17.1/17.2/17.3 全条覆盖（URL 15 / block 8 / piece 9）；`block_count`/`piece_count` 越过 `UINT32_MAX` 返回 `UV_EOVERFLOW`；975 单测 0 失败 |
| **P3** ✅ v5.6.2（key 格式与命名已由 P7 对齐 rev60，见 §9） | T2、T3 | `redis_index.h`（二进制 key、TLV value、pipeline、TTL、损坏忽略）、`catalog.h`（`ResourceCatalog` 内存实现 + PG 实现）、`RebuildRedisIndex`、单测 44 项 | P2 | 已达成格式与语义层：Redis 键/值只含 32 字节 digest 与 `block_id`，无 `file_id`/URL 明文（单测断言）；digest 含 `0x00`/`:`/`{`/`}` 可读写往返；catalog 清空后可整体重建索引。**未达成的一条**：「真连 redis-server 的 `SCAN` 全库扫描」需要客户端与本机 redis-server，随 `PLAN-REDIS` T9 一并验，不在本批声称已验收 |
| **P4** ✅ v5.6.3 | T4、T5 | `query.h`（§7 全量编解码、`block_id` 单调游标分页、节点选择与 RTT 注入、`DecideMiss`、ticket 签发/校验）、`deploy.h`（§6.2/§6.3 编解码与判定、`DeployType` 双模式、Range/`Content-Encoding` 判定、流式 SHA-256、严格多数表决与冲突）｜单测 51 项 | P3 | 已达成（判定层）：3 节点一致确认、2:1 确认、平票/票数不足不确认、已确认 hash 冲突不覆盖（`kConflict`）、忽略 Range 判 `kFullBody`/`kUnsupported` 且截断判失败、`DeployType` 2/255 拒绝且不降级、`Succeeded`×`DeployErrorCode` 自洽、分页不重不漏、ticket 篡改/过期/越权/范围/权限全部拒绝；§17.5 的 1–9 条与命令字段专项 5 条由单测钉住。**未达成（随 P5）**：绑定 loop 的 HTTP(S) 下载器、部署任务调度/重试/超时、确认后「先 PG 后 Redis」落库顺序、查询服务的异步接线（Redis→PG 回落执行、客户端认证、限流、请求日志）、§17.5 第 10–13 条（节点重新下载恢复、删除命令三条） |
| **P5** ✅ v5.6.4 | T6、T7 | `data_plane.h`（§8/§9/§10 全量编解码、`DecideBlockRequest`、`ValidatePieceRequest`、`CheckBlockResponse`、删除命令 `DecideDelete`/`DeleteSucceeded`/`ValidateDeleteResponse`）、`downloader.h`（`BlockReassembler` 乱序重组/重复幂等/缺片补请/越界拒绝/SHA-256 校验、`NodeHealthTracker` 硬/软错误熔断、确定性 ±20% 指数退避、EMA RTT、整数评分）｜单测 38 项 | P4 | 已达成（判定层）：§17.6 的 1–10、13、15 条（错误 file_id/block/hash/过期 ticket 拒绝、不存在与越界 piece 拒绝、全局 piece ID 解析、乱序重组、重复不破坏数据、缺失补请、越界写入被阻止、长度错误拒绝、同内容不同 block 不被错误接受）；§17.5 第 11–13 条与删除命令两条专项（`Succeeded`↔`Result` 映射 0/1/2/3→1、4/5/6/7→0）；端到端乱序+丢包+重复三轮收敛后 block hash 与整文件 SHA-256 一致。**未达成（随 P6）**：绑定 loop 与 QUIC/加密 KCP 的数据面服务端与连接池、piece 读取背压/限速/连接管理、断点 bitmap 与原子落盘（`fsync`/rename）、§17.6 第 14/16 条（换节点重试、断开连接，需真实对端）、§17.7 的 TSan 与慢网 RSS 实测 |
| **P6** ✅ v5.15.0 | T8、T9、T10、T11 | `security.h`（ticket nonce 防重放 + 令牌桶限流 + `AdmitTicket`；删除命令签名 / `DeleteCommandLedger` 幂等执行）、`observability.h`（§13 指标 45 个经 `MetricSink` + `RequestLogFields`/`FormatRequestLog`/`RedactSecret` 脱敏日志）、`rollout.h`（灰度分桶 + 故障熔断开关）、`docs/RUNBOOK-PCDN.md`（告警分类 / 索引重建 / block 修复 / 节点下线 / 管理接口审计 / 灰度回滚 / 信任边界）、单测 13 项 | P5 | 已达成（库内判定层）：伪造 ticket（验签失败）与重放 ticket（nonce）拒绝、伪造/篡改删除命令拒绝、重放删除命令不重复副作用且同 ID 异内容 `UV_EEXIST`、§13 全部指标名与脱敏日志单测钉住、Redis key/value 自动扫描无原始 file_id/URL、确定性变异 fuzz 在 ASan/UBSan 下无崩溃。**未达成（待环境/服务层）**：`services/` 真服务进程与 mTLS 证书联调、真 Redis/PG 故障注入与索引重建实跑、多节点端到端、独立 libFuzzer 二进制与 TSan / 慢网 RSS 实测、Prometheus 抓取与告警规则落地（runbook 已写，见 §10） |

与主线的次序：**信令 MVP（PLAN-SIGNALING）优先**。P1/P2 只依赖 `codec` 与 `hash`，可与信令并行；P4 之后才需要 Redis/PG 环境，放在信令 MVP 打通之后。

### 7.4 不可协商项（写死在实现里）

1. `BLOCK_SIZE = 67108864`、`PIECE_SIZE = 8192`、`PIECES_PER_BLOCK = 8192`，**无协商字段、无配置覆盖**；要改只能开 `v2`。
2. 所有 offset/length 计算先提升到 `uint64` 再乘，禁止 32 位乘法；`block_id`/`piece_id` 均为 `uint32`，`block_count`/`piece_count` 超界即拒绝建索引（v1 上限约 32 TiB）。
3. Redis key 一律可见 ASCII（rev60 修订，见 §9）：`file_index:v1:<file_id_sha256_hex>.<block_id>` / `file_meta:v1:<file_id_sha256_hex>`，不加 hash tag（同文件多 block 允许分散 slot）；**value 与 TLV 载荷中仍是 `SHA256(file_id)` 的 32 字节原始二进制**；key 与 value 中均不得出现 `file_id`、完整 URL、query、fragment。
4. 只有 `confirmed` 且存在 `ready` 副本的 block 可调度；`degraded` 可返回但降权。
5. 表决胜出需**严格多数**（票数 > 总票数一半），且至少 3 个独立节点；平票/不足 → `disputed`，不调度。
6. `BlockHash` 必须对**落盘原始字节**计算，不能对 HTTP 压缩数据、chunked 编码或协议封装计算。
7. 删除命令执行前必须重算本地 hash：等于 `TargetBadHash` 且不等于 `ExpectedBlockHash` 才可隔离/删除；v1 默认隔离不物理删除。
8. v1 **无发布方签名 Manifest**，多数表决不能证明「所有节点从同一个错误源站拿到同一份错误内容」——该信任边界必须写进运维文档与告警说明。
9. 主 IO 路径禁止同步阻塞 Redis / PostgreSQL / 磁盘；Redis 客户端最小集（binary bulk、pipeline、AUTH、TLS、MOVED/ASK），不做完整 Cluster 管理协议。

### 7.5 风险

1. **全局 piece_id 与现有块内 `Index` 混用**是最容易埋错的一处：一旦某条链路按块内序号发包、另一条按全局序号写盘，症状是「偶发 hash 失败、重下就好」，最难归因。布局模块必须是唯一换算入口，并有交叉用例。
2. **`piece::Cache` 的派生键**必须在 `block::Store` 侧保留完整 `BlockKey` 才能检出碰撞；否则两个不同块（不同 `file_digest` 或不同 `block_id`）可能命中同一缓存槽。
3. **Redis key 已改为可见 ASCII**（rev60，见 §9）：`KEYS *` 直接可读，但 `ParseBlockKey` 仍必须当作不可信输入做正则校验（大写 hex、前导零 `block_id`、多点、空格换行一律拒绝）；**value 仍是任意字节**，二进制安全能力不能随 key 一起删。
4. **多数表决的正确性上限**就是「源站正确」，v1 无法自证；对外表述不能说「内容绝对正确」，只能说「多节点一致且可审计」。
5. **PostgreSQL 缺席时的内存 catalog** 会丢掉 source URL 与投票历史，只能重新接入；该模式必须显式配置开启，不能是默认值。

### 7.6 不做（与任务书 §19 一致）

动态 block/piece 大小、用 xxHash 替代 SHA-256 作权威摘要、把 `file_id`/URL 写入 Redis、发布方签名 Manifest、把 Redis 当唯一权威、在 uvpp core 里实现 PCDN/Redis/PG 业务、超过 `uint32` piece 范围的文件、仅凭 hash 相同跳过 `file_digest + block_id` 位置校验。

---

## 8. 任务书内容更新（2026-12-26，revision 28）

任务书正文有实质变更（头部版本号仍写 v1.0，以本文档 revision 为准）。逐条记录变更、影响与落点，**已完成的 P1 不受影响**（P1 只涉及信封与 TLV，未触及身份与部署字段）。

### 8.1 变更清单

| # | 变更 | 影响的章节 | 落点 |
| --- | --- | --- | --- |
| 1 | `file_id = host/path`，**scheme 不再参与**；同一 host+path 的 http/https 视为同一资源、同一 `file_digest`、同一套 block 索引 | §0.1、§2.2、§17.1-7/14 | P2 `FileIdBuilder`；`file_digest` 计算；`ResourceCatalog.source_url` 决定实际 scheme |
| 2 | `DeployBlockRequest` 新增 `DeployType u8`（Tag `0x000A`）：`0`=HTTP 部署、`1`=P2P 部署；其他取值直接参数错误，不降级 | §1.3、§6.2 | P4 部署链路 |
| 3 | `DeployBlockRequest` 新增 `SourceNodeList`（Tag `0x000B`，重复 TLV：NodeId/Endpoint/BlockHash）；`DeployType=1` 时必填，`DeployType=0` 时忽略；两者皆空则拒绝 | §1.3、§6.2 | P4 |
| 4 | `DeployBlockResponse` 新增 `Succeeded u8`（`0x000C`）与 `DeployErrorCode u16`（`0x000D`）；`Succeeded=1` 时错误码必须为 0 | §6.3 | P4 |
| 5 | `DeleteBlockCommandRequest` 新增 `SourceUrl`（`0x000B`，可选）：填写时节点必须重算 `file_digest` 并与 `FileDigest` 比对，不一致直接拒绝且不得删除 | §10.1 | P5 |
| 6 | `DeleteBlockCommandResponse` 拆成 `Succeeded u8`（`0x0004`，布尔语义）+ `Result u8`（`0x0005`，细分）；其余字段 Tag 后移（`BeforeHash 0x0006`、`Message 0x0007`、`FinishedAt 0x0008`） | §10.2 | P5 |
| 7 | 新增「命令字段专项用例」6 条（`DeployType` 缺失/非法、`Succeeded`×`DeployErrorCode` 组合、删除命令 `SourceUrl` 校验、`Succeeded`↔`Result` 映射） | §17.5 | P4/P5 单测 |

### 8.2 影响与新增裁决

1. **scheme 不进身份，是这一版最重要的语义变化**：它让「http 与 https 同一路径」合并为一份索引，省掉重复部署；代价是**正确性前提从协议转移到了接入层**——两种 scheme 必须返回同一份文件字节。裁决：
   - `FileIdBuilder` 只接受 `http://` / `https://` 做合法性校验与默认端口判断，**输出不含 scheme**；
   - `file_digest = SHA256(host + path)`，`http`/`https` 必须得到相同 digest（§17.1-14 改为「生成相同 digest」，P2 单测按新语义写）；
   - 接入层要么保证两 scheme 内容一致，要么只允许其中一种；`source_url`（含 scheme、必要 query）只进 `ResourceCatalog`，不参与身份；
   - 任何「从 `file_id` 反推 scheme」的实现都是错的：`file_id` 里根本没有这个信息。
2. **`DeployType=1`（P2P 部署）把数据面变成了部署的输入**：块修复/扩容不再只能回源站。安全约束必须写死在本节点侧：**从源节点拿到的字节必须本地重算 SHA-256**，结果作为 `BlockHash` 参与表决；与 `SourceNodeList` 里声明的 `BlockHash` 不一致 → 立刻换下一个候选节点并记录该源节点异常。**绝不采信源节点上报的 hash**，否则一个坏节点就能污染多数表决。
3. **`Succeeded` + 细分码的双字段模式要统一口径**：`DeployBlockResponse` 与 `DeleteBlockCommandResponse` 都按「`Succeeded` 判成败、`Result`/`DeployErrorCode` 查原因」使用。调用方只读布尔字段，避免出现"两处判断不一致"的经典 bug（例如 `Result=2`（数据不存在）在布尔语义下是**成功**：命令目标已达成）。
4. **Tag 后移是线上兼容风险**：`DeleteBlockCommandResponse` 的 `BeforeHash`/`Message`/`FinishedAt` 从 `0x0005/0x0006/0x0007` 移到 `0x0006/0x0007/0x0008`，`0x0005` 被 `Result` 占用。v1 尚未发布，直接按新表实现即可；但要记住**这类改动一旦有线上节点就必须走版本号**，不能靠"两边一起改"。

### 8.3 批次调整

- P1（T0，已完成 v5.6.0）：无影响。
- P2（T1）：§17.1 用例 14 改为「http/https 同 host+path 生成相同 digest」，并新增「file_id 不含 scheme 前缀」断言。
- P4（T4/T5）：增加 `DeployType`/`SourceNodeList`/`Succeeded`/`DeployErrorCode` 的编解码与语义校验，以及 §17.5 的 6 条命令字段用例。
- P5（T6/T7）：增加删除命令的 `SourceUrl` 复核与 `Succeeded`/`Result` 映射单测。

---

## 9. 任务书内容更新（2026-12-26，revision 28 → 60）与新增批次 P7

线上版本已到 revision 60（源 docx `YSQVd0wK2onZrExaKUdcj6MQnNd`）。从 rev28 到 rev60 之间有两次实质变更（一次 key 格式重定、一次全局命名回流），其余为 markdown 排版丢失造成的噪声。

### 9.1 变更清单

| # | 变更 | 影响章节 | 对已交付代码的影响 |
| --- | --- | --- | --- |
| 1 | **Redis key 改为可见 ASCII**：块 key `file_index:v1:<file_id_sha256_hex>.<block_id>`（64 位小写 hex + `.` + 无前导零十进制），文件 meta key `file_meta:v1:<file_id_sha256_hex>`；去掉 `uvpp:` 前缀；撤销「客户端必须支持二进制 key、不得转 hex」的旧规；value 仍是二进制 TLV，`file_id_sha256` 在 TLV 与内存里仍是 32 字节原始值，只在拼 key 时转 hex（转换点唯一） | §2、§4.1、§4.2、§4.6、§16.2 | **P3 需改**：`redis_index.h` 的 `kBlockKeyPrefix = "uvpp:file-index:v1:"` / `kFileMetaKeyPrefix = "uvpp:file-meta:v1:"` 与 `BlockKey()`/`FileMetaKey()` 仍按「32 字节原始摘要 + 冒号」拼 key；`test_redis_index.cc` 仍测二进制 key 与「digest 含 `0x00`/`:`/`{`/`}` 往返」 |
| 2 | **全局命名回流**：`file_digest` → `file_id_sha256`（32 字节二进制），`file_id_sha256_hex` 为它的 64 位小写 hex；`block_hash` → `block_sha256`；TLV 标签文字 `0x0002 FileDigest` → `FileIdSha256`、`0x0005 BlockHash` → `BlockSha256`（tag 号、长度、value 编码全不变，wire 字节零变化）；指标名 `block_hash_verify_total` → `block_sha256_verify_total`、`block_hash_mismatch_total` → `block_sha256_mismatch_total`；§14.1 取消从未存在的 `file_digest.h`，统一写 `file_id.h`；§5 PostgreSQL 列名改为 `file_id_sha256 BYTEA`、`block_sha256 BYTEA` | §0、§1、§2.2、§4、§5、§6.4、§7、§8.1、§9.3、§10、§13、§14.1、§17.6、T3/T4/T9、§18、§19 | **P2–P5 需改**：`FileDigest()` 自由函数（`file_id.h/.cc`）、`BlockEntry::file_digest` / `block_hash` 等结构体字段、`PgSchemaSql()` 列名与所有单测仍在用旧名（仓库实测：`FileDigest|file_digest` 约 267 处、`BlockHash|block_hash` 约 93 处，分布在 `pcdn/resource/` 6 个实现与 7 个测试文件） |

**不变的部分**：信封 `Magic 0x5550`、`Status 0–18`、`BLOCK_SIZE/PIECE_SIZE/PIECES_PER_BLOCK`、`file_id = host/path`（无 scheme）、`DeployType`/`SourceNodeList`/`Succeeded`/`DeployErrorCode`、删除命令 `SourceUrl` 与 `Succeeded`/`Result` 映射、`uint32` 边界、`MGET` 禁用与不加 hash tag、归档在 §7.4 的其余不可协商项——全部继续有效。

### 9.2 新增批次：P7 规格回流对齐（命名 + Redis key）

放在 P6 之前（P7 改的是已交付层，越早做越好，避免 P6 与 PG6 在旧名上继续堆代码；P6 的未开工项直接按 rev60 的名字与 key 口径写）。

| 批次 | 覆盖 | 交付物 | 依赖 | 完成判据 |
| --- | --- | --- | --- | --- |
| **P7** ✅ v5.7.0 | rev60 变更 #1、#2 | ① `pcdn/resource/` 全量改名：`FileDigest` → `FileIdSha256`；结构体字段 `file_digest` → `file_id_sha256`、`block_hash` → `block_sha256`；`PgSchemaSql()` 与 SQL 列改名（`file_id_sha256 BYTEA` / `block_sha256 BYTEA`，外键与索引同步）；指标名改 `block_sha256_*`；TLV 字段标签注释改 `FileIdSha256`/`BlockSha256`（字节与 tag 不变）② `redis_index.{h,cc}` 换新 key：`kBlockKeyPrefix = "file_index:v1:"`、`kFileMetaKeyPrefix = "file_meta:v1:"`；`BlockKey()` 拼 64 位小写 hex + `.` + `block_id`，`FileMetaKey()` 拼 hex；TLV value 保持 32 字节原始摘要 ③ 测试同步：`test_redis_index.cc` 的 key 断言改可见 ASCII；安全用例改为「合法 key 往返 + 大写 hex / 前导零 `block_id` / 多一个点号 / 含空格或换行拒绝」，另保留「value 含 `0x00` 与 `\r\n` 往返」的二进制安全用例；其余 7 个资源面测试文件随改名逐处对齐 | P1–P5（已完成） | `grep -rnE "FileDigest|file_digest|block_hash|BlockHash" include src tests` 零命中（`CHANGELOG.md` 与历史文档除外）；`grep -rn "uvpp:file-" include src tests` 零命中；ON+TLS 与 OFF 双构型全量单测 0 失败；`check_layers.py` 0 new violation；wire 字节往返测试不变且全绿（证明改名没动协议）；PostgreSQL 侧 `docs/sql/0001_pcdn_catalog.sql`（PG6 交付）使用新列名 |

版本：P7 改了公共头里的函数名与结构体字段名（源码不兼容），并换了 Redis key 文本格式（旧 key 不再读取，v1 未上线无需迁移脚本，清空重建即可），已作为 **v5.7.0** 单独发布；`PLAN-NODE-BLOCK-CACHE` 的存储布局破坏性变更顺延到下一个次版本 **v5.8.0**。

### 9.4 P7 落地记录（v5.7.0）

- 改名：`include/`、`src/`、`tests/` 共 18 个文件、401 处替换——`FileDigest`→`FileIdSha256`（含 `SmallFileDigest`→`SmallFileIdSha256`）、`file_digest`→`file_id_sha256`、`block_hash`→`block_sha256`、`BlockHash`→`BlockSha256`（含 `ExpectedBlockHash`、`kBlockHash`）。`file_id.h/.cc` 的函数签名变为 `Result<Digest> FileIdSha256(std::string_view file_id)`；`PgSchemaSql()` 列名与外键同步改完。指标名 `block_hash_verify_total`/`block_hash_mismatch_total` 在 PCDN 侧尚无实现（指标属 P6），P6 直接按 `block_sha256_*` 新名写。
- Redis key：`redis_index.{h,cc}` 新增 `kKeyHexDigestSize` 与内部 `DecodeLowerHex()`；`BlockKey`/`FileMetaKey` 改为可见 ASCII 拼接；`ParseBlockKey`/`ParseFileMetaKey` 严格校验；头注释同步改成「key 可见 ASCII、value 仍任意字节」。
- 验收实测：`grep -rnE "FileDigest|file_digest|block_hash|BlockHash" include src tests` 为 0，`grep -rn "uvpp:file-" include src tests` 仅剩测试里两条**拒绝旧前缀**的负例（`uvpp:file-index:v1:…`、`uvpp:file-meta:v1:…`）；ON+TLS 构型 1171 项 0 失败；wire 往返（TLV 编解码、data_plane、deploy、query）用例未改语义全部通过，证明改名与换 key 未动协议字节；`docs/sql/0001_pcdn_catalog.sql` 属 PG6 交付，尚未生成，PG6 按新列名导出。

### 9.3 裁决与风险

1. **wire 标签只是文字改名**：`0x0002`/`0x0005` 的 tag 号、长度、value 编码不变，对端已按旧标签名抓包/看日志的，只看字段值不变；代码注释与日志文字同步改新名，不新增兼容别名。
2. **Redis key 从二进制换 hex 是破坏性的**：上线前已写入的旧 key 不会被新代码读到。v1 未上线，处理方式是与节点块缓存一样「清空索引重建」；如已有共享 Redis，用 `SCAN MATCH uvpp:file-*` 清理，不做双读兼容。
3. **不要顺手把 value 也改成 ASCII**：`file_id_sha256` 在 TLV 与 `BlockEntry` 里必须仍是 32 字节原始值（§4.6、§2），只在拼 key 的一处转 hex；若把结构体字段也换成 hex 字符串，所有摘要比较与 `RedisIndex` 一致性校验都会失效。
4. **与 `PLAN-NODE-BLOCK-CACHE` 的三方对齐**：节点块缓存 §9、本任务书 §4、Redis 任务书 §16.2 已经在线上对齐为同一套 key；三份中任何一份再改 key 都必须在同一次提交里改另外两份，否则执行方会照旧文档写出混合格式。

## 10. P6 落地记录（v5.15.0）

### 10.1 交付物

| 项 | 落地 |
| --- | --- |
| T8 ticket 防重放 | `security.h`：`NonceCache`（`NonceCacheOptions{max_entries=4096, max_nonce_bytes=128}`，`Check(nonce, now_unix, expires_at)` → `kFresh/kReplay/kExpired/kInvalid`，容量满淘汰 `expires_at` 最早条目，`Forget/Prune/Size/Clear`） |
| T8 限流 | `RateLimiter`（`RateLimitOptions{burst=100, per_second=50, max_keys=4096}`，每 key 令牌桶 + LRU 淘汰 key，非法配置 fail-closed，`cost<=0` 放行） |
| T8 ticket 准入 | `AdmitTicket(ticket, signer, now_unix, check, nonces, limiter, rate_key)` → `TicketAdmission{allowed, status, reject, grant}`；顺序 限流（`kRateLimited`=17）→ `VerifyTicket`（验签/过期/权限）→ nonce 去重（`kReplayed`→11）；新增 `DecodeTicket(ticket)`（`query.h/.cc`）只解析容器用于拒绝原因分类，伪造票据不污染 nonce 台账 |
| T8 删除命令签名 | `SignDeleteCommand(request, signer)`（清空 `auth_context` 后的 `EncodeDeleteBlockCommandRequest` 规范字节）、`VerifyDeleteCommand(request, signer)` 返回 `Result<bool>`（空 `auth_context` = false）、`DeleteResultName` |
| T8 删除命令幂等 | `DeleteCommandLedger{Find, Record, Size, Capacity, Clear}` + `ExecuteDeleteCommand(request, local, auth_ok, now_unix, ledger, side_effect)`：同 ID 同指纹回放响应且不调用 `side_effect`；同 ID 异指纹 `UV_EEXIST`；仅 `kQuarantined/kDeleted` 调副作用、副作用失败报 `kInternalError` 不写台账可重试；`DeleteSucceeded` 为真的结果写台账；`kAuthError/kHashMismatch/kExpired` 不写 |
| T9 指标 | `observability.h/.cc`：`metric_names::*` 45 个常量与任务书 §13 逐字一致；`PcdnMetrics` 经 `metrics::MetricSink` 上报，含 `resource_query_total{result,version,redis}`、`ticket_verify_fail_total{reason}`、`delete_command_total{result}` + `quarantine_total`/`delete_total` 联动、`node_list_response_blocks`/`node_list_p95_latency_us`，字节/延迟带单位 |
| T8/T9 日志脱敏 | `RequestLogFields`（白名单：request_id / file_id_sha256_hex / block_id / piece_id / node_id / detail）+ `FormatRequestLog`（单行 key=value，压平换行空格防注入）+ `RedactSecret`（非空统一 `<redacted>`） |
| T11 灰度/回滚 | `rollout.h/.cc`：`GrayOptions{canary_per_10000, node_canary_per_10000}`、FNV-1a 确定性分桶 `HashBucket10000`/`DigestBucket10000`、`SelectResourceTrack`/`SelectNodeTrack`（0=全稳定回滚，10000=全灰度）、`GrayCircuitBreaker`（`window_ms` 滑窗、样本≥`min_samples` 且错误率>`max_error_rate` 锁存熔断） |
| T9/T11 runbook | `docs/RUNBOOK-PCDN.md`：信任边界（v1 无发布方签名 Manifest、全密文、mTLS 部署要求、Redis/PG 内网隔离）、告警分类（Redis 故障/源站错误/节点损坏/投票争议/ticket 滥用）、索引重建预热、单 block 修复、节点下线、管理接口与审计字段、灰度放量/回滚步骤、自检清单 |
| 测试 | `tests/unit/pcdn/test_security.cc` 5 条、`test_observability.cc` 3 条、`test_rollout.cc` 3 条、`test_resource_fuzz.cc` 2 条（共 13 条），接入 `CMakeLists.txt` `uvpp_tests` |

### 10.2 测试清单

- `test_security.cc`：`pcdn_security.nonce_cache_accepts_first_and_rejects_replay`、`rate_limiter_token_bucket_and_lru_eviction`、`admit_ticket_uses_fresh_nonce_and_maps_rejects`、`delete_command_signature_rejects_field_tampering`、`execute_delete_command_is_idempotent_and_rejects_id_reuse`。
- `test_observability.cc`：`pcdn_observability.metrics_emit_all_section13_names_and_labels`、`request_log_never_contains_raw_file_id_url_or_ticket`、`redis_key_and_value_scan_has_no_raw_file_id_or_url`。
- `test_rollout.cc`：`pcdn_rollout.gray_buckets_are_deterministic_and_monotonic`、`node_track_canary_and_rollback`、`circuit_breaker_window_threshold_and_latch`。
- `test_resource_fuzz.cc`：`pcdn_fuzz.envelope_decoder_survives_mutation`、`domain_decoders_survive_mutation_and_random_bytes`。

### 10.3 实测（本机 Linux x86_64 / g++ 11.4 / C++23 / 2 核）

- ON 构型（带 postgres/libpq）：**1282 项 0 失败**（1269 + 13 新增，2 条 `PGTEST_DSN` SKIP）。
- 默认 OFF 构型：**1118 项 0 失败**（1105 + 13）。
- ASan + UBSan 独立小二进制（4 个新测试源 + `security.cc`/`observability.cc`/`rollout.cc`/`query.cc`/`data_plane.cc`/`resource_codec.cc`/`resource_protocol.cc`/`file_id.cc`/`layout.cc`/`redis_index.cc`/`deploy.cc`）：**13 项 0 失败，无 ASan/UBSan 报告**（`ASAN_OPTIONS=detect_leaks=0`）。
- `check_layers.py`：OK（0 new violations, 42 grandfathered）；`check_include_guards.py`：**216 头全 `#pragma once`**；OFF `nm build/libuvpp.a` 无 `uvpp::store::postgres`/`PQconnect`，`build.ninja` 无 `-lpq`；`strings build-pg/libuvpp.a` 含 `5.15.0`。
- 未完成 / 待环境（显式列出）：任务书 §14.3 的 `services/resource-index/`、`services/pcdn-node/` 真服务进程仍不在本仓库（本批沿用 P4/P5 落点，只交付库内判定层与指标/日志/灰度原语）；mTLS 证书签发与真实双向认证联调、真 Redis / PG 故障注入与索引重建脚本实跑、多节点端到端、独立 libFuzzer 二进制、TSan、慢网 RSS、Prometheus 抓取与告警规则落地均 **未实跑**；P4/P5 遗留的绑定 loop 与 QUIC/加密 KCP 数据面服务端、断点 bitmap 与原子落盘同样仍待服务层实现。

### 10.4 任务书 §18 十二条验收对照

| # | 验收项 | 状态 |
| --- | --- | --- |
| 1 | 协议字段/Tag/类型/字节序/消息类型一致 | ✅ P1/P4/P5 单测覆盖；本批未改 wire，全量回归通过 |
| 2 | file_id / file_id_sha256 / block / piece 布局统一模块生成 | ✅ P2 `file_id.h` / `layout.h` |
| 3 | Redis key/value 无原始 file_id/URL 且有自动化扫描测试 | ✅ P3 + 本批 `redis_key_and_value_scan_has_no_raw_file_id_or_url` |
| 4 | block 部署/多数表决/争议/删除隔离可演示 | 🟡 判定层单测覆盖；真实服务联调待 `services/` |
| 5 | 节点列表每个可调度 block 都有 confirmed hash 和 ready 副本 | ✅ P4 `SelectBlockNodes` 判定单测 |
| 6 | 客户端 block/piece 请求、乱序重组、长度校验、SHA-256 校验 | ✅ P5 `downloader.h` / `data_plane.h` 单测 |
| 7 | 错误资源/block/hash/伪造 ticket/重放命令均被拒绝 | ✅ P4/P5 + 本批 `AdmitTicket`（重放 ticket）与 `VerifyDeleteCommand`/`ExecuteDeleteCommand`（伪造/重放删除命令） |
| 8 | Redis 丢失后可从 PG 或重新部署恢复 | 🟡 P3 `RebuildRedisIndex` 内存/假端口单测通过；真 Redis/PG 故障注入实跑待环境 |
| 9 | 所有 P0 单测/集成/端到端通过 | 🟡 单测 1282/1118 全绿；端到端需真服务/真 Redis/PG |
| 10 | ASan/TSan/fuzz 与关键故障注入通过 | 🟡 ASan/UBSan 子集 13 项通过 + 确定性变异 fuzz 通过；TSan / 独立 libFuzzer / 真故障注入待环境 |
| 11 | 指标/日志/告警可支持线上排查 | 🟡 指标埋点 + 脱敏日志 + runbook 告警分类已交付；Prometheus 抓取与告警规则落地待服务层 |
| 12 | 文档明确标注 v1 无发布方签名 Manifest 信任边界 | ✅ `docs/RUNBOOK-PCDN.md` §1 + 本计划 §7.4 |

---

## 11. 服务端七件套（2026-12-29）

数据面与节点侧能力已交付，集群侧另立计划：信令服务集群化、资源索引更新/查询服务、热度汇聚计算服务、
部署任务生成与下发服务、配置中心、打洞配套（STUN 等）、服务注册发现（Redis）。

归属、形态（单二进制多角色 `uvppd`）、Redis/PG 分工、数据模型与 S1–S8 排期见
[`docs/PLAN-PCDN-SERVICES.md`](PLAN-PCDN-SERVICES.md)；本文 §7–§10 的资源索引与数据面协议不受影响。
