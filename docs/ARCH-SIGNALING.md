# ARCH-SIGNALING：uvpp 信令服务架构方案

> 状态：**架构决策文档（设计输入，规划阶段；尚未按本文实现）**。
> 来源：飞书文档《ARCH_SIGNALING.md》（<https://feishu.doubao.com/drive/file/WRHhbXFU9oLbDsx9MuIcNnuvnzf>），2026-12-26 加入开发计划。
> 基线：greatdiviner/uvpp v5.4.0（当前仓库 v5.5.0；文中协议字段、接口名、CMake 开关取自该版本源码）。
> 配套：执行顺序、接口签名与验收清单见 `DESIGN_SIGNALING_MVP.md`（本文引用，尚未随文提供）。
> 库内现有 `signaling::` 帧/会话/目录/协商/策略/运维面实现见 [`PLAN-SIGNALING.md`](PLAN-SIGNALING.md)。

---

定位：这份文档回答「系统是什么、为什么这样切」，不回答「先写哪个函数」。执行顺序与验收清单见 DESIGN_SIGNALING_MVP.md。

基线：greatdiviner/uvpp v5.4.0。文中所有协议字段、接口名、CMake 开关均取自该版本源码。

## 0. 一页纸

                       ┌───────────────────────────┐
   客户端 ──TLS/443───▶ │  node-1                   │──┐
   客户端 ──QUIC/UDP──▶ │  ├ signaling::Server      │  │
                       │  ├ ClusterRouter          │  │  mTLS 全互联
                       │  └ PeerSupervisor         │  │  10 台 = 45 对
                       └───────────────────────────┘  │
                       ┌───────────────────────────┐  │
   客户端 ──WSS/443───▶ │  node-2   ...             │──┤
                       └───────────────────────────┘  │
                       ┌───────────────────────────┐  │
                       │  Redis                    │◀─┘
                       │  归属表 / 账本 / 容量租约   │   不在数据路径上
                       └───────────────────────────┘


五条核心决策

1. 一切传输皆 Stream —— TLS-TCP / QUIC / WSS / KCP 全部归一，缺的只是两个入口函数。
2. 归属表权威、投递单跳 —— 不做多跳、不做 DHT、不做中心路由节点。
3. Redis 只做「字典」，不做「邮局」 —— 查归属走它，投递走节点间直连。
4. 容量是复合分，不是连接数 —— 信令是大量空闲连接，CPU 常年闲、fd 和内存先满。
5. 重定向兜底、discover 分配、Migrate 纠偏 —— 三层各管一段，主次不能颠倒。


## 1. 定位与边界

### 1.1 只做五件事

|职责|输出|
|-|-|
|认证与上线|hello → hello_ok，ClientId 发号（按 device_hint 幂等）|
|归属登记|client → {node, session, ttl}，心跳续期|
|对等发现|query → offers（候选 peer + 打分 + 一次性 ticket）|
|打洞协商中转|negotiate / negotiate_answer / negotiate_cancel|
|状态通知|subscribe / notify（上线、下线、副本变化）|

### 1.2 明确不做

|不做|理由|
|-|-|
|媒体/分片数据转发|数据面走 P2P；只有 FallbackKind::kRelay 才经中继，且那是独立服务|
|账号体系|UserId 是 std::string，库不解释它。塞进来就把基础设施变成业务系统|
|计费 / 审计|只增不改的时序数据，属于 SQL 或 ClickHouse|
|文件目录的权威存储|信令只做索引；权威内容在对象存储/源站，客户端会重报|
|跨节点多跳转发|多跳把「投递失败」变成「延迟十秒后仍然失败」|

## 2. 三条不可违反的不变量

违反任何一条，整套设计会在规模化时崩掉。它们比任何具体实现都重要。

### 不变量一：客户端只认识一个节点，节点集合对它不可见

客户端只知道「我要连的那个地址」和「/discover 给的地址」。它不维护成员表、不参与选主、不知道集群拓扑。

为什么：一旦客户端参与拓扑决策，你就把集群一致性问题的边界推到了千万台不可控设备上。客户端唯一被允许的拓扑知识是「失败了换一个」。

### 不变量二：归属表权威，投递单跳

RoutingStore 说 X 在 node-3，就去 node-3，没有第二选项、不探测、不重试到别处。

为什么：归属是事实陈述而非路由决策。一旦允许「可能不在那儿，试试别处」，你就需要环路检测、跳数限制、以及一套路由收敛协议——那是 BGP 的工作量，换来的是「延迟十秒后仍然失败」。

### 不变量三：Redis 不在数据路径上

- 正常握手：不查 Redis（容量快照在本地内存）
- 正常投递：查一次 Lookup，但不经 Redis 转发（转发走 PeerLink）
- 正常心跳：纯本地，不碰 Redis


为什么：Redis 是集群里唯一的有状态单点。凡是放进数据路径的东西，都会在它抖动时放大成全局故障。

## 3. 传输栈

### 3.1 统一抽象

|传输|类型|用途|开关|
|-|-|-|-|
|TLS over TCP|Stream（TlsStream）|信令默认，443 过任何代理|UVPP_TLS=ON|
|QUIC|Stream（quic::Session）|信令可选加速；数据面首选|UVPP_QUIC=ON|
|WebSocket over TLS|Stream（WsStreamAdapter）|浏览器 / 只放行 HTTP 的网络|UVPP_HTTP=ON（默认）+ UVPP_TRANSPORT_ADAPTERS=ON（默认）|
|KCP|Stream（KcpStream）|仅数据面；信令不用|UVPP_KCP=ON（默认）|

关键事实：quic::Session 直接继承 Stream，WsStreamAdapter 把 ws::Connection 包成 Stream。所以接一个新传输只需要 Server::AttachStream() / Client::ConnectOver() 两个入口，不需要为新传输写协议代码。

### 3.2 信令为什么不用 KCP

KCP 为「活跃流 + 高丢包」优化，信令是「大量空闲连接 + 15 秒一次心跳」，场景正好相反：

10 万连接 × 10 ms 刷新 = 1000 万次/秒定时器回调


而它省下的那 200 ms 重传延迟，在 15 秒的心跳预算里毫无意义。TCP 的队头阻塞需要多流竞争才成立，单包小流量用不上。

KCP 的位置只有两个：数据面的实时小包、没有 msquic 的构建。

### 3.3 协议演进规则（wire v1 内不换代）

|变更类型|允许做法|
|-|-|
|加字段|用 TLV 加 tag；未知 tag 必须逐字节透传（Caps::extra 已是这个语义）|
|加消息类型|业务扩展从 0x80 起；0x00–0x7F 保留给协议本体|
|加标志位|flags 的 0x20 起可用；已占 0x01–0x10，新增要在本文登记|
|改语义|不允许。要改语义就发 version 2，靠 hello 里的版本协商拒绝老客户端|

FrameReader 已经做了一件对的事：body_len 与前置 varint 总长冗余，二者不自洽即 UV_EPROTO。这类冗余自校验是新字段设计时的默认手法。

## 4. 会话生命周期

### 4.1 服务端视角

   [TCP/QUIC/WSS 接入]
          │
          ▼
   Connected ──hello{token, device_hint, client_id?}──▶
          │
          ├─ 鉴权失败 ─────────────────────────────▶ Closed(error{kTokenRejected})
          ├─ 容量硬阈值 ───────────────────────────▶ Closed(policy{reconnect_to} + bye{kMigrate})
          ▼
   Authenticated ──allocate_client_id（如需）──▶ hello_ok{client_id, node, seq}
          │
          ▼
   Active ──心跳 / 业务帧 / 推送──▶（RoutingStore.ttl 每次心跳续期）
          │
          ├─ idle_timeout (45s) ───────────────────▶ Closed(bye{kIdleTimeout})
          ├─ 节点发布 ─────────────────────────────▶ Closed(bye{kShutdown})
          ├─ 主动再平衡 ───────────────────────────▶ Closed(policy{reconnect_to} + bye{kMigrate})
          ├─ 协议违规 ─────────────────────────────▶ Closed(bye{kProtocolError})
          ▼
   Draining（等待在途帧、落离线队列）──▶ Closed


### 4.2 一条必须写死的规则

「在线」的判定是「RoutingStore 里的条目没过期」，不是「我记得他」。

SessionRecord.ttl 靠心跳续期，节点崩了不会去删条目，它自然过期。所以：

- 「查到了归属，但对方会话已不在」是正常状态，不是异常
- 投递方必须拿到明确的 kNotOnline，静默丢弃是这里唯一不能犯的错
- SessionRecord.session 字段可用于更精确的判定（台账说的还是老会话），但 forward 目前不带 session，属可选优化


### 4.3 客户端视角（三种 ByeReason 必须分开处理）

|原因|正确反应|
|-|-|
|kMigrate|立刻用 migration_target() 连新节点，不进退避|
|kKicked|停止重连并上报，不要自动重试|
|kIdleTimeout / kShutdown|按正常退避重连|
|kProtocolError|停止重连（自己的 bug，重试只会重复触发）|

## 5. 集群

### 5.1 一次跨节点投递

A 在 node-1，B 在 node-3

1. A        → node-1   negotiate{peer: B}
2. node-1    routing.Lookup(B) → {node: node-3, session: s7, ttl: 42}   ← 唯一一次 Redis 读
3. node-1    peers["node-3"].Send(forward{target: B, inner: negotiate})  ← 直连，不再过 Redis
4. node-3    Handle(forward) → 本机会话表命中 B → B.Send(negotiate)
5. B 的应答   靠 neg_id 里的归属（"node-3/9f2c..."）回程到 node-1 → A


每一步的失败形态：

|步|失败|返回|
|-|-|-|
|2|Lookup 错 / 无条目|kNotOnline（快速失败，见 §6.4）|
|3|链路断|unroutable 计数 +1 → kNotOnline|
|4|本机找不到 B（已迁走）|kNotOnline，让发起方的 request_timeout 兜|
|5|归属节点认不出 pending|按 neg_id 归属送回，落到 NodeFrameHandler|

### 5.2 节点互联

- 10 台全互联，不做分层。 45 对链路，比任何中心方案都简单也更快
- 建链走 SignalingTransportDialer（QUIC vs TLS-TCP 竞速），与客户端共用同一条代码路径
- 鉴权用 device_hint = "node:<name>"，走同一个 AuthVerifier——不开只在生产才打开的后门
- 链路「连着」≠ 节点「活着」：摘链路要靠 LinkQuality::loss_ppm（应用层失败率，不是 TCP 丢包率）


### 5.3 分区时不要污染全局状态

节点 A 连不上 B，但都连得上 Redis。此时 A 看到「B 上的 peer 在线」，forward 失败。

正确做法：只降级自己。 A 对 B 的投递直接返回 kNotOnline，让上层 fallback 到 relay/origin。

错误做法：把 B 的归属条目标记为不可达、甚至删掉。 因为 A 连不上 B 不代表 C 也连不上——A 的本地故障不能推断成全局事实。共享状态只能由事实的所有者修改。

### 5.4 Migrate() 的两种用途

|用途|触发|
|-|-|
|节点下线 / 发布|主动发 policy{reconnect_to} + bye{kMigrate}，温柔赶人而不是硬断|
|主动再平衡|本节点 load > 0.85 且集群有 load < 0.50 的节点 → 每分钟迁 200–500 条|

主动再平衡必须限速：不限速的话一次倾斜会引发连锁迁移，比倾斜本身更糟。

## 6. 容量与准入

### 6.1 容量是复合分

信令节点是大量空闲连接：10 万条闲连接占的是 fd 和内核内存，CPU 可能只有 5%。拿连接数当唯一判据，会在 CPU 还很闲时就开始赶人。

load_score = max(connections / max_connections,
                 fd_used     / fd_limit,
                 rss_bytes   / rss_budget)


谁先到顶以谁为准。三个观测项都必须有——这也是为什么 max_connections 一个数不够用。

### 6.2 四层防线

|层|机制|时机|成本|
|-|-|-|-|
|① 分配|/discover 加权随机|连接之前|一次轻量 RTT|
|② 软阈值|load > 0.80 → 自我摘除，不再被优先选中|持续|零|
|③ 硬阈值|回 policy{reconnect_to} + bye{kMigrate}，最多一跳|连接时|三倍握手成本|
|④ 绝对上限|bye{kKicked} + error{kQuotaExceeded} + 建议重试时间|重定向仍失败|一次拒绝|

④ 是必须存在的。 全集群满时，最后一次必须是明确拒绝——没有它，全满场景会转成无限重定向环。

### 6.3 /discover：加权随机，不是取最小

candidates = [n for n in nodes if load(n) < 0.80]
w(n) = (1 - load(n)) ** 2
node = weighted_random_choice(candidates, w)   # ±10% 抖动


- 不能取最小：所有客户端会同时涌向同一个最空节点，且 load 本身是 2–5 秒旧的快照
- 为什么平方：让 0.2 的节点权重是 0.6 的 4 倍，明显偏好但不垄断
- 客户端缓存 60 秒；kMigrate / 被重定向 / kQuotaExceeded → 立即失效


缓存的量级论证：1M 客户端 ÷ 30 分钟 ≈ 555 QPS，峰值 ×3 ≈ 1600 QPS，3 个端点各 500 QPS。但节点重启会让 10 万客户端同时重连——这一个场景就否定了「不缓存」的方案。

### 6.4 Redis 故障时的行为

Lookup 失败 → 直接 kNotOnline（快速失败）。

- 最坏结果：跨节点协商不可用
- 而不是：投递到错误节点、产生幽灵会话
- 本节点内 A↔B 打洞完全不经过 Redis，这条主路径不受影响


这个决策决定了 Router::Route 的 Err 语义，而 Route 是所有业务线的公共依赖，必须先定。

### 6.5 三层负载均衡的分工

|层|解决|手段|副作用|
|-|-|-|-|
|准入|新连接去哪|/discover 加权随机|一次 RTT|
|兜底|分配看到的快照过期|重定向（最多一跳）|三倍握手成本|
|纠偏|存量连接永不迁移|主动 Migrate()|必须限速|

第三层是长连接场景特有的。 轮询/加权只对「建立那一刻」公平，连接活几小时后负载会永久倾斜。倾斜只能靠主动赶人或等客户端自然重连漂移。

## 7. 存储分层

四类数据，四种后端。合成一个存储接口是这个规模上最先崩的地方。

|数据|生命周期|丢失后果|MVP|1e6|1e8|
|-|-|-|-|-|-|
|账本（client_id ↔ device）|永久|设备换 ID → 目录副本归属错乱|Redis Hash|Redis 主从|SQL 分区表 + 缓存|
|运行态（RoutingStore）|TTL 45s|无所谓，本来就该过期|Redis|Redis Cluster 分片|Cluster + 边缘聚合，不持久|
|目录（catalog 副本声明）|声明式|客户端会重报|Redis|Redis + 热窗口|磁盘 KV + 热窗口 + file_id 哈希化|
|离线队列|10 分钟|丢待推送消息|Redis List|Redis|Redis / 专用队列|
|容量快照|5 秒|用旧值，无害|本地内存|本地内存 + 租约|同左|

### 7.1 账本为什么 MVP 可以用 Redis

五字段键值映射：无 JOIN、无范围查询、无聚合，写入量是每台新设备一行。1 亿设备 × 400 B ≈ 40 GB，主从装得下。

该上 SQL 的信号有三个，出现任意一个就迁：需要按用户查设备（Redis 只能 SCAN）、需要审计流水、信令要托管账号体系（这一条应该拒绝）。

### 7.2 雪花发号：段分配

启动   INCRBY sig:seq:{node} 1000  → 拿到 [n, n+1000)
发完   再要下一段
重启   丢弃当前段剩余，直接要新段


- 不是每号一次 RTT，是每千号一次
- Redis 挂一小时不影响发号（有缓存段）
- 重启绝不可能重复——新段与旧段不相交


代价是重启浪费段内未用的号。宁可浪费一千个 ID，不可重复一个：重复 ID 会让两台设备共用一份副本归属，现场几乎无法定位。

### 7.3 目录的天花板

2.5e9 条副本 × 200 字节 ≈ 500 GB。这段数据不能全放内存。

还有一个真实隐患：file_id 是规范化 URL 字符串（按字节比较）。2.5e9 条里反复存、反复 memcmp，光 file_id 就吃掉 250 GB。这个量级要加一层 file_id → 128 位内容哈希 的驻留映射，目录里只存哈希。

库现在没错——URL 字符串在中小规模下可读性更好、调试友好——但 1e8 时要换。

## 8. 安全

### 8.1 三条信任边界

|边界|规则|
|-|-|
|客户端 ↔ 节点|完全不可信。AuthVerifier 必须校验「token 的 user 拥有这个 client_id」|
|节点 ↔ 节点|受信。一条 forward 进来等同兄弟节点说的，不再校验身份 → 该端口绝不能暴露公网|
|节点 ↔ Redis|与节点间链路同一信任域。能改台账的人本来就能投毒|

### 8.2 数据面的身份锚在 ticket 上

P2P 没有 PKI——没有 CA 会给家用电脑签证书。所以对端身份只能来自信令层：

A query → offers{peer, ticket}
ticket = TicketSigner 签的 {p2p_session_id, peer, file_id, block_id, expires_unix}
A 拿 ticket 连 B → B 验签 → 双方用 ticket 派生会话密钥 → 加密 KCP/QUIC 建起来


这就是 TicketSigner 是 negotiate 硬前提的原因——它不是一个鉴权装饰，它是数据面加密的密钥来源。没有它，加密 KCP 根本无从谈起。

ticket 有效期 60–120 秒：太短会在打洞重试时过期，太长会扩大重放窗口。转发方向清空 ticket（对端不该看到可重放的串）。

### 8.3 密钥轮转

|层|机制|周期|
|-|-|-|
|传输层|TLS 会话票据 / QUIC 0-RTT|由库管理|
|应用层帧|Rekey{key_id, key, ack} + flags::kEncrypted|建议 1 小时，双密钥窗口（新旧并存一个周期）|
|数据面|ticket 短有效期，天然轮转|每次协商|

### 8.4 三条禁令

- 信令 allow_plaintext = false，任何构型都不许打开
- KCP PlainTag 只允许内网/调试，公网必须密文认证
- 加密不等于完整性：block/piece 两级 hash 校验仍然必须做


## 9. 故障模型

这一节是「完整」与「任务清单」的分界线。 每个故障都要先想清楚「表现成什么」，否则告警会指向错误的地方。

|故障|表面现象|真实影响|降级 / 恢复|
|-|-|-|-|
|单节点进程崩溃|该节点连接全部断开|归属条目 45s 后自然过期|客户端重连 → 缓存的 discover 可能指向死节点 → 连不上必须重新 discover（不能死抱缓存）；45s 内收敛|
|Redis 全挂|跨节点投递全部 kNotOnline|本节点内打洞不受影响；发号靠段缓存可撑 1 小时|快速失败，不降级到猜测；Redis 回来后归属表靠客户端重连重新 Upsert 自然重建，无需补偿任务|
|网络分区（A↔B 断，都连 Redis）|A 上 unroutable 飙升|A 无法投递给 B 上的 peer|只降级自己，不改共享状态（§5.3）；上层 fallback relay/origin|
|时钟漂移|ticket 提前过期 / 延后失效|TTL 用 Redis 时钟（一致）；ticket 用签发方时钟（不一致）|节点间 NTP 误差 < 1s；ticket 有效期留 30s 余量|
|磁盘满（日志）|无现象，日志丢失|若日志阻塞主循环则雪崩|日志必须 drop-on-full，永不反压 IO 路径|
|证书过期|全体握手失败|最致命的单点|到期前 30 天告警；支持热加载（examples/transport/tls_rotation.cc 是参考）|
|容量快照陈旧|重定向到已满节点|二次被拒|客户端必须能承受「转过去也满了」并落到 kQuotaExceeded|

### 9.1 一条贯穿所有故障的原则

本地观测到的故障，不能用来修改共享状态。

A 连不上 B、A 的时钟不准、A 觉得某节点满了——这些都只是 A 的视角。把 A 的视角写进 Redis，就是拿一台机器的局部故障去污染全集群的决策。

共享状态只能由事实的所有者修改：

- 归属条目：由持有该会话的节点写，或由 TTL 自然过期
- 容量快照：由节点自己写自己的
- 账本：由发号节点写


## 10. SLO 与容量规划

### 10.1 目标（待实测校准）

|指标|目标|
|-|-|
|握手完成 P99（同区）|< 150 ms|
|跨节点投递 P99|< 20 ms|
|unroutable 比率（稳态）|< 0.01%|
|被重定向客户端 / 总握手|< 1%（稳态）|
|节点故障后客户端收敛|< 45 s（= idle_timeout）|
|重连成功率|> 99.9%|

### 10.2 单节点资源

|项|每 10 万连接|
|-|-|
|fd|10 万（ulimit -n 至少 20 万）|
|内核 + 应用内存|~500 MB（按 5 KB/连接估）|
|心跳处理|约 6700 帧/秒|
|CPU|通常 < 2%（空闲连接）|

结论：单节点上限由 fd 和内存决定，不由 CPU 决定。 这就是 §6.1 那个复合分的来历。

### 10.3 集群规模

|并发在线|节点数|全互联链路|归属表内存/节点|
|-|-|-|-|
|1e5|1–2|0–1|~4 MB|
|1e6|10|45|~40 MB|
|1e7|100+|需改拓扑|~400 MB|

100 台以上全互联是 4950 条链路——这时才需要拓扑分层，且必须改库（加环路检测与跳数限制）。10 台不要提前做这件事。

## 11. 演进路线

每一版都由指标触发升级，不由时间触发。

|版本|内容|升级触发条件|
|-|-|-|
|v1 单机|TLS-TCP / 鉴权 / 票据 / 进程外壳 / 限流 / 端到端测试|——|
|v2 集群|Redis Store / PeerSupervisor / 成员表 / 单跳转发 / 集群测试|单节点 fd 或内存 > 70%|
|v3 接入形态|AttachStream + ConnectOver + QUIC + WSS|需要浏览器接入，或需要 QUIC 加速|
|v4 规模化|discover + 重定向 + 主动再平衡 + SQL 账本|被重定向比率 > 1%，或节点数 > 20|

### 11.1 为什么 AttachStream 排在 v3 而不是 v1

它本身只要 1 周，但它解锁的是「多种接入形态」，不是「核心能力」。而 v1 用 TLS-TCP 已经把「加密 + 可达」覆盖了。

先做它会得到三种传输、零个生产环境——顺序不对。

## 12. 明确不做（含理由）

|不做|理由|
|-|-|
|多跳转发 / 环路检测|多跳把「投递失败」变成「延迟十秒后仍然失败」；需要 BGP 级工作量|
|DHT / 一致性哈希定位 peer|归属是事实，不是可计算的哈希。客户端可以连任意节点，映射必须查表|
|中心路由节点|10 台全互联 45 条链路，加中心只是多一次排队、多一个瓶颈、多一个单点|
|信令用 KCP|场景相反：KCP 为活跃流优化，信令是空闲连接（§3.2）|
|客户端参与拓扑决策|把一致性问题推到千万台不可控设备上（不变量一）|
|把账号体系塞进信令|会让每加一个业务字段都要改信令库|
|Redis 做路由转发|Redis 只做字典。让它做邮局就是给数据路径加一个有状态单点|
|数据面运行时切换传输|换传输 = 重建拥塞窗口 + 重建分片状态，损失大于收益|
|为 100 台提前分层|10 台用不上，且要改库|
|自研 MySQL 客户端|无异步 API，5–6 周成本换一个大概率不用的库|

## 13. 决策记录

|#|决策|一句话理由|
|-|-|-|
|1|一切传输皆 Stream|新传输零协议成本，只补两个入口函数|
|2|归属表权威、投递单跳|避免路由收敛协议这个复杂度黑洞|
|3|Redis 只做字典|单点不进数据路径|
|4|容量用复合分|信令是 fd/内存受限，不是 CPU 受限|
|5|重定向最多一跳|没有上限就是无限重定向环|
|6|全集群满时明确拒绝|必须给客户端「多久再来」的信号|
|7|discover 加权随机不取最小|取最小 = 羊群效应 + 观测陈旧|
|8|客户端缓存 discover 60s|节点重启会让 10 万客户端同时打 discover|
|9|/discover 主路径、redirect 兜底|重定向只搬队列，不增加集群容量|
|10|主动 Migrate() 纠偏|长连接存量永不迁移，倾斜不可逆|
|11|重定向路径不查 Redis|超限已是最脆弱时刻|
|12|本地故障不修改共享状态|拿一台机器的视角污染全局决策|
|13|账本 / 运行态 / 目录分开|合成一个存储接口是这个规模最先崩的地方|
|14|雪花段分配|宁可浪费一千个 ID，不可重复一个|
|15|ticket 是数据面密钥来源|P2P 没有 PKI，身份只能锚在信令层|
|16|信令不用 KCP|场景相反：活跃流 vs 空闲连接|
|17|10 台不分层|代码只支持单跳，分层意味着两跳|
|18|AttachStream 排 v3|它解锁的是接入形态，不是核心能力|

基线版本 uvpp v5.4.0。执行顺序、接口签名、验收清单见 DESIGN_SIGNALING_MVP.md。

---

## 附：纳入 uvpp 开发计划的落地映射

本节把架构文档的结论映射到仓库现有落点与版本路线，避免另起平行框架。

| 架构阶段 | 内容 | 仓库落点 / 依赖 | 触发条件 |
|---|---|---|---|
| v1 单机 | TLS-TCP 接入、鉴权、票据、进程外壳、限流、端到端测试 | `signaling::Server` / `Session` / `Client`（已实现）+ `AuthVerifier`、`TicketSigner` 业务接口 | —— |
| v2 集群 | Redis Store（归属表/账本）、PeerSupervisor、成员表、单跳 `forward`、集群测试 | `signaling::` 新增 `RoutingStore` 抽象 + Redis 插件（核心零 Redis 依赖，遵守 `PLAN-METADATA-STORE` 插件模式）；节点间链路走 `SignalingTransportDialer` | 单节点 fd 或内存 > 70% |
| v3 接入形态 | `Server::AttachStream()` + `Client::ConnectOver()`、QUIC、WSS、`WsStreamAdapter` | `transport/` 统一 Stream 入口（`PLAN-UNIFIED-TRANSPORT`）；`quic::Session` 已继承 `Stream`，`ws::Connection` 需补 `WsStreamAdapter` | 需要浏览器接入或 QUIC 加速 |
| v4 规模化 | `/discover` 加权随机、重定向、主动再平衡、SQL 账本 | 业务层 HTTP 入口 + `signaling::` 容量复合分与 `Migrate()` | 被重定向比率 > 1% 或节点数 > 20 |

必须随实现一起落地的约束（来自正文 §2、§6、§8、§9）：

- 三条不变量：客户端只认识一个节点；归属表权威、投递单跳；Redis 不在数据路径上。
- 容量用复合分 `max(connections, fd_used/fd_limit, rss/rss_budget)`，四层防线（discover / 软阈值 / 重定向 / 绝对拒绝）缺一不可。
- 信令 `allow_plaintext == false`；KCP PlainTag 仅内网调试；ticket 60–120 s、转发方向清空；数据面两层 hash 校验仍必须保留。
- 本地观测不修改共享状态；Redis 故障时 `Lookup` 快速失败返回 `kNotOnline`。

