# 补充能力清单（P0/P1/P2 共 21 条）评估与排期

> 评估对象：用户第三次提交的「补充能力清单（按优先级排序，追加到 netuv-design.md，文档外新增）」，
> 共 21 条（P0 七条、P1 七条、P2 七条）。
>
> 评估方法：先 `grep` 现有 `include/uvpp/` 与 `tests/` 实测，再判定「已有 / 采纳 / 采纳但改规格 / 不做」。
> 这一版的判定原则与 `PLAN-PCDN.md` 相同：**能复用现有构件的，绝不新造第二个**；
> 清单里描述的能力如果在本库的模型下不成立（例如无栈协程没有"栈"），就改规格，而不是照着名字实现。
>
> 前提：`PLAN-PCDN.md` 的 v3.38–v3.51（PCDN 部署分发 + 拨测 + 热度汇聚）在进行中，
> 本清单排在 **v3.53–v3.60**（v3.61 为独立可选的日志抽象 + Mars xlog 适配，v3.62 为轻量无依赖指标框架且不引入 OpenTelemetry，见 PLAN-PCDN §4）；其中两项 P0 给了"提前插入点"，理由见 §5——`resource::Registry` 已随 **v3.44.0** 落地，`circuit::Breaker` 已作为 **v3.46.0** 落地。

---

## 1. 逐条判定总表

结论分布：**已有 1 条**、**纯新增 7 条**、**采纳但改规格 11 条**、**不做 2 条**。

### P0（生产稳定性底线）

| # | 清单条目 | 现状（实测） | 判定 | 落点 |
| --- | --- | --- | --- | --- |
| 1 | 协程级联取消树 | **大部分已有**：`CancelSource::Derived(parent)` 就是 Go 的 `context.WithCancel`（子取消不影响父、可多层）；`TaskGroup::Cancel` 一次取消全组；`JoinHandle::Cancel`；`Deadline`；每个 `Stream::Read/Write/Drain` 都接 `CancelToken` | **采纳（补三处）** | 3.53 |
| 2 | 连接熔断 + 坏连接自动剔除 | **无**：`quality.h` 只有 RTT/丢包/goodput 观测，没有任何熔断；`signaling` 的 `SetPeerPolicy` 是"人工阻断"，不是"自动降权" | **采纳（已交付）** | **v3.46.0 已落地**（原计划 3.53，按 §5 提前插入）：`circuit::Breaker` |
| 3 | 分级内存池 + 引用计数链式 Buffer | **大部分已有**：`ByteBuffer` + `ByteBufferPool`（size class、每类上限、`Default()`、`Stream::SetWritePool`）、`WriteShared(shared_ptr<const ByteBuffer>)` 所有权交接、`WriteV` 合并成一次写 | **采纳但改规格** | 3.57 |
| 4 | FD/句柄水位监控 + 资源审计 | **无**：`Loop::Metrics` 只有 `loop_count/events/events_waiting/idle_time_ns`，没有句柄数、fd 数、协程帧数 | **采纳（成本真实，见 §3.2）**；四类桶/`Reserve`/告警已在 **v3.44.0** 随 `resource::Registry` 先落地并接进 `Handle`，3.53 补齐 fd 与连接的自动源头与巡检 | 3.53 |
| 5 | 协议能力协商 + 优雅降级 | **部分**：`signaling` 有线格式版本协商（`kVersionUnsupported` 回 `error` 后关连接）、`tlv::` 的未知 tag 逐字节透传 | **采纳但改规格**：用 `tlv` 承载 caps，不新造位图协议 | 3.55 |
| 6 | TLS 证书生命周期 | **部分**：`TlsContext::Create(TlsOptions)` 已含证书/私钥/`verify_peer`/SNI 名/ALPN；无热加载、无多证书、无过期预警 | **采纳但改规格**：轮换 = 换 context，不做 in-place reload | 3.56 |
| 7 | 基础流量背压 | **大部分已有**：写侧 `SetWriteHighWatermark` + `Drain()`（水位触发的等待在一又四分之一处恢复）；读侧是 **pull 模型**（不 `co_await Read()` 就不读），接收缓冲天然有界 | **采纳但改规格**：不做通用"暂停接收"API，做协议级窗口 | 3.57 |

### P1（规模化运营）

| # | 清单条目 | 现状（实测） | 判定 | 落点 |
| --- | --- | --- | --- | --- |
| 1 | 多组隔离调度器 + CPU 亲和 | **部分**：`LoopPool`（N 个独立 loop、`Post` 轮转、每 worker `Metrics`、`reuse_port` 同端口多监听）；无角色标签、无亲和 | **采纳但改规格**：亲和是"尽力而为"，不跨平台承诺 | 3.58 |
| 2 | 连接池（按对端/协议/标签） | **部分**：`http::Client` 的 keep-alive 复用 + `CloseIdle()` + `idle_timeout`；`signaling::Client` 也有长连接与重连。无按 origin 分桶上限、无预热、无优先级池 | **采纳**：`http::Pool` 薄封装，不重写 Client | 3.59 |
| 3 | 百分位指标 + 链路追踪 | **部分**：`quality.h` 已有 P95/P99、RFC 3550 jitter、显式/推断丢包、滑动 goodput；`signaling::ops` 已有 Prometheus 文本导出（标签转义、数值可解析）。无 span、无 trace-id 透传 | **采纳但改规格**：自建 `trace::TraceId`，不引 OTel SDK/OTLP；统一指标聚合归 3.62 的 `metrics::` 框架（无依赖，批量上报，业务控制采样） | 3.60（trace-id）/ 3.62（指标框架） |
| 4 | 动态配置抽象层 | **部分**：`signaling` 有 policy 拉取、紧急阻断推送、版本校验、会话迁移；没有通用配置快照/回滚 | **采纳**：`config::Snapshot` 不可变快照 + 原子换指针 | 3.55 |
| 5 | 流优先级加权队列（WFQ） | **部分**：`throttle::Limiter` 已是三档共享预算（700/250/50 份额）、单向借用、`Refund` 退额度——粗粒度优先级已成立 | **采纳（补片级加权）**：不做包级 WFQ | 3.58 |
| 6 | 自适应 MTU + PMTUD 黑洞规避 | **部分**：`kcp::Options::mtu` 固定（默认 1200，注释已说明为什么是 1200）；无探测 | **采纳但改规格**：只对 UDP 通道，探测必须限速+闲时 | 3.59 |
| 7 | 防攻击校验 | **部分**：STUN 有 magic cookie + `FINGERPRINT`(CRC32)；`p2p::Socket` 按载荷形状分派且未知报文计数；**没有** `MESSAGE-INTEGRITY`（已在 PLAN-PCDN 3.47）；不做 TURN 服务端 → 没有放大攻击面 | **采纳但改规格**：不加自定义魔术头 | 3.58 |

### P2（高阶增强）

| # | 清单条目 | 现状（实测） | 判定 | 落点 |
| --- | --- | --- | --- | --- |
| 1 | 多路径传输（MP-QUIC / 自定义） | 无；`kcp::KcpConn` 的 `OutputFn` 已允许多个出口（多路径的接线口在） | **不做** | — |
| 2 | CC 热切换（BBR/CUBIC）+ Pacing | `kcp::Options` 有 `no_congestion_control`、`cwnd`、nodelay 四元组；无 pacing、无 BBR | **采纳但改规格**：只做 pacing（用现有令牌桶），**不做 BBR** | 3.58 |
| 3 | 内置故障注入框架 | `MockStream` 已有一次性错误注入、部分读、半关闭注入（测试用）；`PLAN-PCDN` 3.51 有 netem 联调 | **采纳但改规格**：只进测试二进制 | 3.60 |
| 4 | 协程栈保护与泄漏检测 | C++20 **无栈**协程：没有独立栈 | **采纳但改规格（关键，见 §2.1）** | 3.60 |
| 5 | 流量镜像/旁路钩子 | 无；`filter::` 链可插只读旁路 | **不做** | — |
| 6 | DSCP 标记 + 租户带宽预算 | **已有**：`socket_options.h::type_of_service`（v4 `IP_TOS` / v6 `IPV6_TCLASS`）；租户预算 = 每租户一个 `throttle::Limiter` | **已有，不新增** | 文档示例 |
| 7 | 密钥定期轮转 | TLS 的密钥更新由 OpenSSL 处理；`filter::MakeCipher` 每次构造可换 key；长连接缺应用层 `kRekey` | **采纳（补 `kRekey`）** | 3.56 |

---

## 2. 必须改规格的 8 处（其余改规格见上表，理由同类）

### 2.1 "协程栈保护（Guard Page / 栈溢出检测）" 在本库模型下不成立

uvpp 的协程是 **C++20 无栈协程**（`std::coroutine`），协程帧分配在堆上，
**没有独立栈**，因此：

- Guard Page、栈溢出检测、栈大小配置——这些概念属于**有栈协程**（ucontext / fiber / goroutine）。
  在这里实现"栈保护"只会得到一段永远不触发的代码。
- 真正对应的问题是另外两个：**协程帧泄漏**（`Task` 未 join 也未销毁 → 帧常驻）与
  **loop 被阻塞**（某个回调里做了同步 IO，整个 loop 停摆）。

落地：`stall::Watchdog`（心跳线程 + 每 loop 两次迭代的时间差）+ `Task` 的活跃帧计数
（`Loop::Metrics` 加一列）。这才是"hung 状态采样"在这套模型里的正确形态。

### 2.2 "接收缓冲堆积 → 通知上游降速" 大部分已由 pull 模型解决

`Stream::Read()` 是 `co_await` 拉取：调用方不挂起读请求，libuv 就不调 `uv_read_start`，
内核接收窗口自然收缩。所以"内部队列无限膨胀"在本库里构造不出来——
除非使用者在两个 `Read()` 之间把数据堆进自己的 `std::string`。

缺的是**跨节点的**窗口：P2P 里 A 从 B 拉 piece，B 的磁盘慢时 A 不知道。那是应用层
`WindowUpdate` 帧的事（PCDN 层，3.57），不是 `Stream` 的 API。

### 2.3 TLS 证书"热加载"不应该做成 in-place reload

`SSL_CTX` 换证书对**已握手**的连接没有意义（密钥已经协商完）。正确形态是：

- 新的 `TlsContext` 替换 `ServerOptions::tls` 的持有者（`shared_ptr` 原子换）；
- 新连接用新证书，老连接按自己的生命周期自然结束（或由上层在轮换窗口后主动关停）；
- `TlsContext` 增加 `NotAfter()` 与过期预警（OpenSSL `X509_get0_notAfter`）。

### 2.4 能力协商用 `tlv` 承载，不新造位图

`tlv::` 的既有约定是"未知 tag 解码-再编码逐字节不变"，这已经是天然的前向兼容。
再定义一套定长位图，等于在同一层里放两个扩展机制，谁先谁后都要解释。
做法：`signaling` 的 `hello` 里加一个 `caps` tag（值是一串 `tlv` 子字段），
协商结果落 `Session::capabilities()`；老端不认识整个 tag → 忽略 → 降级为基线能力。

### 2.5 防攻击校验不加"自定义魔术头"

清单建议"报文魔术头 + 源地址校验"。前一条会破坏互通：`p2p::Socket` 已经靠
**载荷自身形状**分派（STUN 的 magic cookie、KCP 的首字节、未知计数），再套一层
自定义头就得改 STUN/KCP 的线上格式。改规格为三条真正有效的：

1. STUN `MESSAGE-INTEGRITY`（3.47 已排期，TURN 的前置）；
2. 未知报文**速率限制**（`unknown` 计数已存在，加令牌桶）；
3. 大响应只发给**已验证 endpoint**（cookie 探测，STUN 的 Binding 已是这个形状）。

### 2.6 PMTUD 只对 UDP，且必须限速

TCP 的 PMTU 由内核管，碰它没有收益。UDP 通道（KCP / RTP 形状）需要探测，但：

- 探测本身制造丢包，必须"闲时才探"（用 `quality.h` 的 loss 做门控）；
- 黑洞回退要有阶梯（1420 → 1280 → 1200），不要一路线性降到 576；
- 结果必须可由配置覆盖（运营商/隧道环境里自动探测经常错）。

### 2.7 BBR 不做

BBR 不是"换个 cwnd 公式"：它要 pacing（按估计带宽定时发送）、带宽/最小 RTT 采样、
以及和重传逻辑的联动。在本库里自研 BBR 等于**重写一个拥塞控制**，风险远高于收益
（KCP 的 `no_congestion_control` / `cwnd` 已经能覆盖"要不要拥塞控制"的选择）。
采纳清单里唯一真正缺的一半：**pacing**——用已有的 `throttle::Limiter` 令牌桶做发送整形。

### 2.8 WFQ 只做片级，不做包级

包级 WFQ 要和 KCP 的发送队列耦合（按包调度、再按包重传），改动面覆盖整个 ARQ。
PCDN 的实际单位是 **8 KB 的 piece**，按片加权已经能表达"信令 > 实时 > 下载 > 拨测"，
且与 `throttle::Limiter` 的预算模型同构。

---

## 3. 已有、不必新增的部分（避免重复造）

1. **取消树的主体**（P0-1）：`CancelSource::Derived` / `TaskGroup::Cancel` / `JoinHandle::Cancel` /
   `Deadline` 已构成 Go 的 context 家族。要补的只有：**取消原因**（`CancelCause`：一个 `int` code
   + 一个短字符串，随 `Cancel()` 传播）、**回收计数**（每次取消关掉多少流/定时器）、
   **孤儿巡检**（`Loop` 退出时统计未 join 的帧）。
2. **DSCP 与租户预算**（P2-6）：`type_of_service` 已有，租户预算 = 每租户一个 `Limiter`，
   只需在文档里给出组合示例（DSCP + 预算 + `Priority` 三件套）。
3. **Prometheus 导出**（P1-3 的一半）：`signaling::ops` 的文本导出已经逐行合法
   （标签转义、前缀、数值可解析），新增指标只需接进已有的 `MetricSink`（PLAN-PCDN 3.51）。

---

## 4. 排期（v3.53 → v3.60）

| 版本 | 内容 | 优先级 | 退出条件 |
| --- | --- | --- | --- |
| **3.53** ✅ | `CancelCause`（reason code + 传播）+ 回收计数 + 孤儿巡检；`resource::Registry`（句柄/fd/协程帧/连接四类计数、tag 归属、阈值拒绝新建）——**已完成 v3.53.0**：`CancelCause{reason,text}` 随父取消原样传播、首次原因获胜、`Cancel()` 默认 `UV_ECANCELED`，并修复无 loop 的取消源不执行 hooks 导致子源收不到取消的问题；`Deadline` 置 `UV_ETIMEDOUT/"deadline"`、`ErrGroup` 首个失败传播真实错误码；`resource::Registry` 增加 `acquired/released` 计数、`LiveTags()` 与 `Inspect()` 孤儿巡检；`Loop::RegisterCoroutine/UnregisterCoroutine` 自动计入/归还 `kCoroutine`（销毁清场路径同步扣账）；新增 6 条用例、**667 用例 / 79 组**（默认构型） | P0 | 取消根任务后子流/定时器全部关闭且计数归零；超阈值时 `Reserve` 返 `UV_EMFILE` 而不是继续吃 fd（全部满足） |
| ~~3.54~~ | `circuit::Breaker`——**已提前到 v3.46.0 交付**（按 `(peer, transport)` 样本窗失败率/超时率/连续失败三条线、冷却不延长、半开受控探测、恢复清窗、人工阻断互不覆盖、键表 LRU 有界、14 条用例） | P0 | 已满足：熔断后新请求立刻失败并带 `Reason`；冷却后半开一次成功即恢复；与 `SetPeerPolicy` 互不覆盖 |
| **3.55** ✅ | `signaling` caps（`tlv` 子字段）+ `Session::capabilities()`；`config::Snapshot`（不可变 + 版本 + 校验和 + 原子换指针 + 回滚 + 灰度 tag 表达式）——**已完成 v3.55.0**：`kCapsTlv` 嵌套 TLV 子字段（fec/push/quic/metrics），保留 legacy 位图使老端忽略未知 tag 自动降级；未知 caps 子字段经 `Caps::extra` 逐字节透传；服务端按交集协商并经 `Session::capabilities()` 暴露；`config::SnapshotStore` 校验和/版本递增校验/原子替换/历史回滚/灰度表达式（`!`/`&&`/`||`/括号/`key=value`）落地；新增 5 条用例、**672 用例 / 79 组**（默认构型），`examples/config_rollout.cc` 通过 | P0/P1 | 已满足：老端断开新 tag 后仅保留 legacy 能力；坏快照被校验和拒绝且当前版本不变；回滚恢复上一版 |
| **3.56** ✅ | TLS context 轮换（`NotAfter()` + 过期预警 + 多证书 SNI + 套件白名单）；`signaling` `kRekey`——**已完成 v3.56.0**：`NotAfterUnix/ExpiresWithin/ExpiringSoon`、`AddCertificatePem` 精确/`*.` SNI、`cipher_list/ciphersuites` 非法即 `UV_EPROTO` 且 `Create` 返回空；轮换换 context，老连接持有旧 context 持续收发；`cipher_key` 启用 AES-256-GCM 帧加密与 `kRekey`，过渡期旧 key 仅解密在途帧、收到 ack 即丢弃；新增 6 条用例、**678 用例 / 79 组**（默认构型），`examples/tls_rotation.cc` 通过 | P0 | 已满足：轮换后新连接用新证书、老连接不断；过期前 N 天 `ExpiringSoon` 为真；连续两次 rekey 后双方用新 key 收发；密钥不匹配连接被拒 |
| **3.57** ✅ | `BufferChain`（iovec 视图）+ pool 水位统计；PCDN `WindowUpdate`（接收窗口 + 上游降速）——**已完成 v3.57.0**：`BufferChain` 零拷贝分段视图/`BuildIoVec`/`Views`/`Consume`/`CopyTo`/`Flatten` 与 `Stream::WriteChain`（逐段 `WriteShared`）；`ByteBufferPool` 活跃/峰值/缓存字节账 + `SetWatermark(high, low)`/`OverWatermark()`/`watermark_events`；`p2p::Mux` `PauseReceive`/`ResumeReceive`/`PendingWindow` 暂停补 `kWindow` 使对端 `Write()` 返回 0 停发片，恢复一次补发并记录 window update 计数；新增 4 条用例、**682 用例 / 79 组**（默认构型），`examples/buffer_chain.cc` 通过 | P0/P1 | 已满足：链式写与逐段写字节等价；pool 超过水位时 `watermark_events` 非零且回落 low 才复位；窗口为 0 时对端停止发片、恢复后继续 |
| **3.58** ✅ | `throttle::WeightedQueue`（片级加权）+ 发送 pacing；未知报文限速 + 大响应 cookie 探测；`LoopPool` 角色标签与可选亲和——**已完成 v3.58.0**：WFQ 虚拟完成时间三档加权（默认 4:1:1，低优不饿死）、队列字节硬上限与 `UV_ENOBUFS`、可选 `TokenBucket` pacing 与 `NanosUntilNext`；`p2p::Socket` 独立令牌桶限制未知/拒收报文并新增 `unknown_rate_limited`（合法 STUN/NAT/KCP 不受影响）；`p2p::CookieGuard` 无状态地址+时间窗 cookie 与 `RequiresProbe` 放大阈值；`LoopPool` `LoopRole` 角色标签与可选 `uv_thread_setaffinity`，失败只累计 `AffinityReport` 告警；新增 5 条用例、**687 用例 / 79 组**（默认构型），`examples/weighted_queue.cc` 通过 | P1 | 已满足：权重 4:1 时各档按比例出队且低优不被饿死；未知报文洪水被限速且不影响合法流；亲和失败只告警不报错 |
| **3.59** ✅ | `http::Pool`（按 origin 分桶 + 上限 + 预热 + `CloseIdle`）；`net::PathMtu`（DF 探测 + 阶梯回退 + 闲时门控）——**已完成 v3.59.0**：`http::Pool` 按 origin/全局双信号量限制在途请求并 FIFO 排队，支持 `Prewarm`/`CloseIdle`/`Origins` 与 `reused/queued_waits/new_connections` 统计，底层 `Client` 新增 `Prewarm`/`ConnectionsCreated`；`net::PathMtu` 失败按 `step` 阶梯回退（1500→1480→…→1420）、空闲门控与探测间隔、`Apply` 写入 `KcpStream::SetMtu`（动态 ikcp mtu）、`SetDontFragment` 设置 DF；新增 4 条用例、**691 用例 / 79 组**（默认构型），`examples/http_pool.cc` 通过 | P1 | 已满足：复用率与新建连接数可观测；池满排队且并发受上限约束；MTU 1500 回退到 1420 后 KCP MTU 不再超过 1420 |
| **3.60** ✅ | 已完成 v3.60.0：`trace::TraceId`（128-bit）+ `Recorder`/`Scope`/HTTP 头 `x-uvpp-trace-id`/TLV tag `0x7F` 跨节点透传（不含 OTLP，不引 OpenTelemetry）；`stall::Watchdog` + `Loop::Metrics::live_coroutines` 协程帧计数；`tests/chaos.h` 确定性故障注入（仅测试二进制）+ 新增 5 条用例 + **696 用例 / 83 组**（默认构型） + 示例 `trace_watchdog`；trace-id 在 A→B→C 三段一致、阻塞 loop 触发报警、chaos 不入库，退出条件已满足 | P1/P2 | trace-id 在 A→B→C 三段日志里一致；人为阻塞 loop 时 watchdog 在阈值内报警；chaos 注入不影响库二进制 |

依赖：3.53（资源计数）→ 熔断已在 **v3.46.0** 提前落地 → 3.55/3.56（配置与轮换都靠快照换指针）
→ 3.57 → 3.58 → 3.59 → 3.60。

---

## 5. 提前插入点（如果 PCDN 要更早上线）

只有两项值得打断 3.38–3.51 的节奏，其余提前做没有意义：

1. **`resource::Registry`（3.53 的一半）→ 插到 3.44 之前**。理由：`pcdn::Server` 一旦开始接
   外部 peer 的请求，fd 与在途请求就是攻击面；没有"到上限就拒绝"的能力，一个坏 peer 就能把进程
   拖到 `EMFILE`，而那个时候的错误表现（`accept` 失败循环）极难归因。
2. **`circuit::Breaker`（原 3.54，再编号前 3.52）→ 已在 v3.46.0 插到 3.45 之后落地**。理由：它需要真实的失败样本才能验证阈值，
   而在 `deploy::TaskManager`（3.45）之前没有"多任务并发压同一个源"的场景，提前做等于空跑。

其余条目（能力协商、TLS 轮换、加权队列、PMTUD、trace）都需要先有"多客户端、跨节点"的
真实拓扑，否则只能测出"代码跑通了"，测不出"设计对不对"。

---

## 6. 不进计划（以及为什么）

| 条目 | 为什么不做 |
| --- | --- |
| 多路径传输（MP-QUIC / 自定义） | 与 `PLAN-PCDN` 的既有结论一致：多路径要的是"连接 = 多条链路"的传输模型，而 `Stream` 是"一条流 = 一条连接"。`KcpConn::OutputFn` 已允许多出口，真要聚合由业务决定何时切换、按什么成本切换——那是产品决策，不是传输设施 |
| 流量镜像/旁路钩子 | 镜像意味着**复制业务字节**：合规上要脱敏、性能上要双份带宽、语义上要回答"镜像失败算不算主路径失败"。`filter::` 链已经能插一个只读旁路，业务层做更合适 |
| BBR / CUBIC 自研 | 见 §2.7 |
| 协程 Guard Page | 见 §2.1：无栈协程没有栈 |
| 连接池的"预热"做到库内 | 预热是"什么时候该预先建连"的策略，取决于业务流量形状。`http::Pool` 只提供 `Prepare(n)` 这个动作，什么时候调由使用者决定 |

---

## 7. 风险

1. **资源埋点要动 `Handle` 基类**：`resource::Registry` 需要在每个句柄构造/析构处加减计数，
   而 `Handle` 是全部句柄的基类——改动面大，必须有"计数守恒"的用例（创建 2000 个再全销毁，归零）。
2. **熔断的阈值是经验值**：`circuit::Breaker`（3.46）的默认阈值（20 样本 / 50% 失败率 / 30% 超时率 / 5 次连续失败 / 5s 冷却）必须由 trace 决定（与 3.39 的缓存基准同一思路），
   不要凭直觉写 50%/30s。
3. **TLS 轮换与长连接的交互**：轮换窗口内新老 context 并存，`shared_ptr` 生命周期必须保证
   老连接的 `TlsStream` 仍持有老 context（否则证书对象先死）。
4. **PMTUD 会制造丢包**：探测包在坏路径上被丢弃会被 KCP 当成拥塞信号，必须在探测期间
   暂停 CC 的窗口调整（或只在 idle 时探测）。
5. **trace 透传要防伪造**：跨节点 trace-id 只能作为**诊断标签**，不能当鉴权依据；
   `signaling` 的 HMAC 票据边界不变。
6. **加权队列的饿死问题**：片级 WFQ 在低优档权重极小时会饿死；必须有"最小服务量"
   （deficit round robin 的下限），并用"低优档在 N 秒内至少拿到一帧"的用例钉住。
