# 分布式信令与 PCDN-P2P 信令服务：实现计划

本文把《netuv 分布式信令 & PCDN-P2P 信令服务》那份需求文档落到这个库的具体形状上：**哪些进库、哪些留接口、
哪些明确不做、按什么顺序做、每版怎么验收**。它不是需求文档的复述——需求里每一条都在这张表里有归属。

状态：**3.26（`tlv::`）、3.27（`ice::`）、3.28（`signaling::` 核心）、3.29（`signaling::CatalogService`）
、3.30（`p2p::Socket` 单端口复用）、3.31（可达性注册 + 信令走 KCP）、3.32（资源查询与订阅）、3.33
（P2P 协商与策略下发）与 3.34（运维面 + 业务线三态）已实现并发布**（v3.26.0 … v3.34.0，见
`uvpp/tlv.h`、`uvpp/ice.h`、`uvpp/signaling.h`、`uvpp/signaling_catalog.h`、`uvpp/signaling_query.h`、
`uvpp/signaling_negotiate.h`、`uvpp/signaling_policy.h`、`uvpp/signaling_ops.h`、`uvpp/p2p.h`
与 DESIGN §17.34–§17.42）；3.35 起的部分仍是计划。
已实现的前置能力见 §10 的"现成"列。

> 服务端产品的集群架构（Redis 归属表/账本、PeerSupervisor、单跳转发、`/discover` 加权随机、重定向与主动 `Migrate()`、容量复合分、v1–v4 演进触发条件）见 [`ARCH-SIGNALING.md`](ARCH-SIGNALING.md)（v5.4.0 基线，2026-12-26 加入开发计划）；执行顺序与验收清单文档 `DESIGN_SIGNALING_MVP.md` 尚未提供。
>
> **产品化口径（2026-12-29 更新）**：飞书《UVPP 长连接信令服务架构与协议设计 v1.1（开发任务书）》
> （<https://my.feishu.cn/docx/LOj1dXjoQopI6TxMIzWc49WOnVh>）把服务端拆成 **Access（接入面）/ Signaling（路由面）**
> 两层、把对外协议定为 **Protobuf `Packet` + `TenantPacket`**、把建连定为**三阶段三段 RTT**
> （竞速只比 `RTT1+RTT2`）。本文 §1–§13 仍是**库内实现**口径（TLV 信封、`Envelope`、会话状态机），
> 任务书的落地批次与差异裁决见本文新增的 **§14**；`PLAN-PCDN-SERVICES.md` 的 S6/S6b 是它的前置批次。

---

## 1. 定位与边界

信令服务是**产品**，但它能拆成三层，只有前两层属于这个库：

| 层 | 内容 | 归属 |
| --- | --- | --- |
| 线格式 | 帧头、TLV 字段、消息编解码、大小上限、前向兼容 | **库**（`uvpp/tlv.h`、`signaling::Envelope`） |
| 会话 | 握手、心跳、序号/ACK/去重/续传、离线队列、优雅关停 | **库**（`signaling::Client` / `Server` / `Session`） |
| 策略 | 身份怎么鉴权、配额数字、调度打分、热点、审计落库 | **接口在库、实现在业务** |

理由和 §17.29（三层）一致：把"协议 + 会话状态机"放进库，是因为它和 `kcp::`/`http::` 一样有**唯一正确形状**；
把"UserID 怎么换 token、配额给多少、打分权重怎么调"留在业务，是因为一旦进库就变成"要么全用、要么绕过"。

需求文档 §11 的排除项全部接受，另加两条库级边界（见 §12）：不内置 MySQL/Redis 客户端、不做 TURN 服务端。

---

## 2. 命名与分层

`signal.h` / `uvpp::Signal` 已经是 `uv_signal` 的封装（POSIX/Windows 信号），再叫 `signal::` 会两个东西一个名字。
信令服务的命名空间是 **`signaling::`**。其余按 3.23 定下的规则：类名 `XxxClient`→`Client`、`Session`、`Server`
（命名空间已经说明传输/协议），访问器 snake_case，工厂与 RPC 用 PascalCase 动词。

```
signaling::ClientId        8 字节（雪花），强类型
signaling::SessionId       16 字节随机，线上 raw
signaling::Ticket          不透明字符串（base64url），一次性
signaling::Status          uint16，业务码（需求 §9），与 libuv errno 分开
signaling::Message         带类型的消息（std::variant）
signaling::Envelope        帧头 + 原始 body（转发/审计用，不需要解包）
signaling::Codec           帧编解码（长度前缀 + 头 + TLV body）
signaling::Client          拨号方：握手、心跳、续传、请求/应答配对
signaling::Server          接入节点：监听 + 会话表 + 分派到 Service
signaling::Session         服务端一侧的单连接状态机
signaling::CatalogService  资源目录同步（§4）
signaling::QueryService    资源查询 + 订阅（§5）
signaling::NegotiationService  P2P 协商（§6）
signaling::PolicyService   策略下发 / 统计上报 / 探测任务 / ACL（§7）
```

传输：**TLS over TCP**，一条连接一个会话。`signaling::Client` 内部是"一个或多个 `TlsStream`"（重连、备用节点），
`signaling::Server` 内部是 `tcp::Server` + TLS acceptor + `SessionSet`（复用 `uvpp::Serve` / `GracefulStop`，
见 `uvpp/service.h`）。要跑在 KCP/UDP 上时换的是传输，不是协议——`Codec` 只认 `Stream`。

---

## 3. 线格式 v1

### 3.0 两层：对外 Protobuf 外层，库内 TLV 信封

任务书 v1.1 要求客户端与 Access 之间走 Protobuf `Packet`（`Header` + 不透明 payload），
`TENANT_MESSAGE` 时 payload 内再套一层 `TenantPacket`。这与本文 §3 的 TLV 信封**不是二选一**，而是两层：

| 边界 | 线格式 | 谁负责 |
| --- | --- | --- |
| 客户端 ↔ Access（对外） | Protobuf `Packet` / `TenantPacket`，字段号与枚举值照任务书 §10.2/§10.3 冻结 | `signaling::` 新增 `signaling_wire.h`（见 §14 L1） |
| Access ↔ Signaling、节点 ↔ 节点（库内） | 本文 §3 的 `Envelope` + TLV（长度前缀 + 20 字节头 + TLV body） | 既有 `Codec` / `Envelope`，**不改** |

理由有三条，缺一条这套分层就不成立：

1. **回答不了的问题不放进协议**：TLV 的「未知 tag 原样保留」是节点间转发与再编码的保真能力，
   而对外要的是「字段号只增不删、枚举不复用」的 Protobuf 兼容承诺——两种兼容手段服务两种读者。
2. **已有能力不能推倒**：ACK/去重/离线队列/集群路由/`ClusterRouter`/WSS 网关全部建立在 `Envelope` 上，
   换成 Protobuf 就要重测 1200+ 条用例；反过来，Access 做一次「Protobuf ↔ Envelope」转换成本是线性的一层。
3. **P1 物理拆分不返工**：Access 与 Signaling 之间的 gRPC 消息体本身就是 Protobuf，
   转换点天然落在「Access 收包 → 内部 Envelope → SessionSink」这一处，拆进程时只是把 SessionSink 从函数调用换成流。

对外 `.proto` 与手写 wire 结构的关系、以及「不引 protoc/libprotobuf」的落地方式见 §14 L1。

### 3.1 TLV 信封本身

一条消息 = **长度前缀 + 20 字节头 + TLV body**。

```
+------------+------+------+-------+--------+--------+------------+-----------------+
| len varint | ver  | type | flags | seq u32| ack u32| request u32| TLV body        |
+------------+------+------+-------+--------+--------+------------+-----------------+
               1B     1B     1B       4B       4B        4B          len-16
```

- `len` 是 `codec::LengthPrefixedCodec` 的 varint 前缀，覆盖头 + body；`max_message_bytes` 默认 64 KiB，
  服务端可配（需求 §10.2），超限即 `UV_EMSGSIZE` 并关连接（不是跳过——跳过靠不住，边界已经乱了）。
- `ver = 1`；不是 1 就回 `Error{status=kVersionUnsupported}` 并关。
- `type`：0 `hello`、1 `hello_ok`、2 `allocate_client_id`、3 `heartbeat`、4 `ack`、5 `resume`、
  6 `catalog_delta`、7 `catalog_snapshot`、8 `catalog_status`、9 `query`、10 `offers`、
  11 `negotiate`、12 `negotiate_answer`、13 `negotiate_cancel`、14 `policy`、15 `stats`、16 `notify`、
  17 `bye`、0xFF `error`。
- `flags`：bit0 `reliable`（进离线队列）、bit1 `ack_requested`、bit2 `response`、bit3 `control`（不进队列）。
- `seq`：每个方向独立递增（u32 回绕），**每一条**消息都有；`ack` 是"我已连续收到的最大 seq"。
- `request_id`：请求/应答配对；`response` 位为 1 时回填原值。
- body 是 TLV：`tag(varint) len(varint) value`。tag < 0x100 为协议保留，≥ 0x100 给业务扩展；
  **不认识的 tag 原样保留**（`Envelope::passthrough`），转发与再编码不丢字段——这是需求 §10.5
  "新增功能不破坏现有解析"的唯一可靠落地方式（白名单式解码器做不到前向兼容，§17.32 的 STUN 属性同理）。
- 字符串一律 UTF-8；`ClientId` 8 字节大端；`SessionId` 16 字节 raw；票据是 ASCII base64url。

已定型的字段（每条消息一张表，实现在 `signaling::Message` 的 `Decode`）：

| 消息 | 关键字段 | 对应需求 |
| --- | --- | --- |
| `allocate_client_id` | `token`, `device_hint`, `labels[]` | §2.1 |
| `hello` | `client_id`, `session_hint`, `token`, `device_hint`, `caps{fec, max_p2p, push}`, `last_server_seq`, `net{type, rtt_us, jitter_us}` | §2.2 / §3.1 |
| `hello_ok` | `session_id`, `client_id`, `heartbeat_ms`, `max_message_bytes`, `stun[]`, `turn[]`, `policy`, `caps` | §2.2 |
| `heartbeat` | `rtt_us`, `jitter_us`, `load{up_bps, p2p_count}`, `ts` | §2.3 / §3.2 |
| `catalog_delta` | `base_seq`, `ops[{op(add/del/mod), file_id, block_id, hash, size, lease_s, state, quality}]` | §4.1 |
| `catalog_snapshot` | `epoch`, `entries[]`（同上，全量） | §4.2 |
| `catalog_status` | `entries[{file_id, block_id, state, lease_s, quality}]` | §4.3 |
| `query` | `file_id`, `block_id`, `prefs{lan_first, same_carrier, max_rtt_ms, avoid_metered, limit}` | §5 |
| `offers` | `status`, `candidates[{client_id, rtt_ms, score, lan, online, load, ticket, addrs[]}]` | §5 |
| `negotiate` | `p2p_session_id`, `peer_client_id`, `file_id`, `block_id`, `ticket`, `candidates[]`, `sdp?` | §6.1 |
| `negotiate_answer` | `p2p_session_id`, `state(pending/accepted/rejected/failed)`, `reason`, `candidates[]`, `sdp?` | §6.4 |
| `negotiate_cancel` | `p2p_session_id`, `reason` | §6 附加 |
| `policy` | `limits{up_bps, max_p2p}`, `share_enabled`, `acl[]`, `reconnect_to`, `block[]` | §7.2 / §7.4 / §6 紧急阻断 |
| `stats` | `p2p_session_id`, `ok`, `bytes`, `elapsed_ms`, `loss_pct`, `verify` | §7.1 |
| `notify` | `kind`, `file_id`, `block_id`, `payload` | §5 订阅 |
| `error` | `status`, `request_id`, `detail` | §9 |

### 标识类型：`file_id` 是字符串，`block_id` 是 uint32 索引

这两者都不是"随便一个数"，类型定错会让目录、查询、协商、缓存四处的语义一起歪，所以在写代码前先钉死：

| 字段 | 类型 | 语义 | 约束 |
| --- | --- | --- | --- |
| `file_id` | UTF-8 字节串（TLV `bytes` 字段） | 资源的唯一标识。典型来源是**URL 规范化**的结果：去掉 scheme / host / 固定前缀 / query / fragment，保留资源路径 | 非空；≤ `max_file_id_bytes`（默认 512）；**按字节比较相等**，库不做 Unicode 归一化 |
| `block_id` | uint32（TLV varint） | **块的索引**，0 开始（第 0 块、第 1 块……），不是字节偏移 | 块大小是部署常量，按 8 MiB 设计；`(file_id, block_id)` 唯一确定一块 |
| `hash` | 字节串（≤ 64） | 业务算好的块摘要 | 库不解释算法（§18），只做相等比较与透传 |
| `size` | uint64 | **块**的字节数（最后一块可以小于块大小） | ≤ 块大小 |

- **`file_id` 为什么不是 u64**：u64 要么来自一张外部映射表（每次查目录多一跳、多一份状态要同步），要么来自哈希（引入碰撞语义，且"URL 一变 ID 就变"，历史缓存全部作废）。直接把规范化后的 URL 当 ID 是零映射的做法——代价是 ID 长一点，收益是"任何人拿到 URL 就能算出 ID"。规范化的具体规则（大小写、末尾的 `/`、CDN 前缀）**由业务定义并保持稳定**：库只搬字节，它不知道你的前缀长什么样，也就不该假装能猜。
- **`block_id` 为什么是索引而不是字节偏移**：索引是定点、可枚举，"我有哪些块"用位图按 index 直接建；改块大小只是 `offset = index * block_bytes` 的乘法变了，不需要重新编号；目录增量比对（只发变化的块）也天然对齐。字节偏移在这些场景里每次都要做除法，还要处理"请求落在块中间"的半个块。
- **容量上界**：`2^32 × 8 MiB = 32 PiB` 是单文件的上限。超过就该走"多文件 / 分片清单"的业务逻辑，而不是把 `block_id` 升成 u64——那会让每条消息、每个位图、每个索引都变宽，为极少数文件付全局代价。
- **块大小不允许在线中途变更**：块大小决定位图与缓存键的语义，所以它随 `catalog_snapshot.epoch` 一起版本化（`hello_ok.caps` 里也带一次），换块大小 = 新 epoch，旧的块位图自动失效。

`p2p_session_id` 由发起方生成（16 字节随机），服务端只做路由不解释——多会话隔离靠它（§6 附加）。
`sdp` 字段是**不透明**的：库不解析 SDP（§18），只按字节限制大小转发。

---

## 4. 会话状态机

```
        allocate(可选)                        hello                heartbeat*
new ───────────────► id_claimed ─────► hello_sent ─────► ready ──────────► draining ─► closed
                                                  │        │
                                     status!=0 ◄──┘        └─► bye / 心跳超时 / 对端关
```

- **hello 之前只允许** `allocate` 与 `hello`；其他消息一律 `Error{kNotReady}`，不许半开。
- `hello_ok` 之后服务端把 `ClientId → SessionRecord` 写进路由（`RoutingStore::Upsert`），TTL = 2.5×心跳；
  心跳只 `Touch`，不重建记录。
- 断线：`Session` 失效，`RoutingStore::Remove(session_id)`；**ClientId 保留**（§2.2 第 5 条）。
- 迁移：服务端下发 `policy{reconnect_to=...}`，客户端用**同一个 ClientId + 新 token** 重连，
  旧会话收到 `bye{reason=migrate}`。这是"无状态接入节点"能成立的关键：会话状态只在节点内存里，
  客户端乐意被搬家。
- 优雅关停：`Server::Shutdown(grace)` → `StopAccepting` → 广播 `bye{reason=shutdown}` → `ShutdownAll` →
  等 `WaitEmpty`。复用 `uvpp::GracefulStop`，不再写第二套。

---

## 5. 可靠性模型：TCP 上为什么还要 seq/ack

TCP 保证"不丢不乱"，保证不了"断线之后我漏了什么"。信令要的是后者，所以序号不是重传机制，是**三个用途**：

1. **续传**：客户端持久 `last_server_seq`，重连时 `hello{last_server_seq}`；服务端把离线队列里
   `seq > last` 的消息按序重放（`reliable` 标记的才进队列，容量与 TTL 都可配）。
2. **去重**：客户端→服务端按 `(client_id, request_id)` 做滑动窗口（默认 256），命中回
   `Error{kDuplicate}`（需求 4001），不重复执行副作用。
3. **断点对齐**：`catalog_delta` 带 `base_seq`，服务端发现客户端位点不在当前窗口内就回
   `kResyncRequired`，客户端改走 `catalog_snapshot`（需求 §4.2 的"序列号不一致"）。

**实时类**（`reliable` 未置位：ICE 候选、邀请）不进离线队列、不重放——它们过期就没意义了。
如果将来信令跑在 KCP/UDP 上，`seq/ack` 直接交给 `kcp::` 做 ARQ，`signaling` 这一层不改。

计时全部用单调时钟（`uvpp/clock.h`），业务时间戳才用墙上时钟（需求 §10.3）。

---

## 6. 存储与集群：接口在库，实现在业务

四个纯虚接口 + 内存参考实现（内存版用来让整个服务在 CI 里可测，不需要 MySQL/Redis）：

```cpp
namespace signaling {

class ClientStore {          // 持久：client 表（需求 §8.1）
 public:
  virtual ~ClientStore() = default;
  virtual Task<Result<ClientRecord>> FindByDevice(UserId, std::string_view device_hint) = 0;
  virtual Task<Result<ClientRecord>> Find(ClientId) = 0;
  virtual Task<Result<void>> Insert(const ClientRecord&) = 0;
  virtual Task<Result<void>> SetState(ClientId, ClientState /*active|frozen|recycled*/) = 0;
};

class RoutingStore {         // 分布式缓存：路由表（需求 §8.2）
 public:
  virtual Task<Result<void>> Upsert(const SessionRecord&, std::chrono::seconds ttl) = 0;
  virtual Task<Result<SessionRecord>> Lookup(ClientId) = 0;
  virtual Task<Result<void>> Touch(SessionId, ClientId, std::chrono::seconds ttl) = 0;
  virtual Task<Result<void>> Remove(SessionId) = 0;
};

class CatalogStore {         // 持久 + 索引：resource_meta / resource_replica
 public:
  virtual Task<Result<void>> ApplyDelta(ClientId, const CatalogDelta&, Seq base_seq) = 0;
  virtual Task<Result<void>> ReplaceAll(ClientId, const CatalogSnapshot&) = 0;
  virtual Task<Result<std::vector<Replica>>> LookupBlock(FileId, BlockId, QueryPrefs) = 0;
  virtual Task<Result<void>> ExpireLeases(std::chrono::system_clock::time_point now) = 0;
};

class TicketSigner {         // 一次性访问票据
 public:
  virtual Result<std::string> Sign(const TicketClaims&) = 0;
  virtual Result<TicketClaims> Verify(std::string_view, TimePoint now) = 0;
};

}  // namespace signaling
```

- 全部返回 `Task<Result<T>>`：内存实现同步完成（一趟 `co_return`），MySQL 实现把阻塞调用丢给
  `uvpp::Work`，**调用方的代码一模一样**。
- `HmacTicketSigner`（HMAC-SHA256 + base64url，claims 含 `p2p_session_id`/双方 ClientId/资源/过期）
  只在 `UVPP_FILTER_CRYPTO=ON` 时编译；未编译时 `ServerOptions` 里没有 signer 就 `UV_ENOTSUP`，
  不提供一个"假装安全"的默认实现。密钥轮换：`Verify` 接受"当前 + 上一代"两把 key，`Sign` 只用当前。
- **跨节点投递**：`Router::Deliver(ClientId, Envelope) -> Delivered | NotOnline`。参考实现是进程内
  （`RoutingStore` + 本地会话表）；生产实现是 Redis pub/sub 或消息队列——**这是适配器，不是库**。
  契约只有一条：投递幂等，`seq` 由接收方节点补，转发方不改内容。

内存实现：`MemoryClientStore` / `MemoryRoutingStore` / `MemoryCatalogStore` / `MemoryAuditLog`，
外加 `SnowflakeIds{node_id}` 作为 `IdGenerator` 的默认实现（41 位毫秒 + 10 位节点 + 12 位序列；
墙上时钟回拨时**沿用上一个毫秒**并在同一毫秒内耗序列，绝不倒退发号）。

---

## 7. 身份与安全

| 关注点 | 做法 | 需求 |
| --- | --- | --- |
| ClientID | 只由服务端发（`allocate_client_id`），雪花全局唯一；客户端自报一律不认 | §1.1 / §1.5 |
| 会话 | `SessionId` 每次接入重新生成，16 字节 CSPRNG（`uvpp::RandomFill`） | §1.1 |
| DeviceHint | 仅作"同 User 多设备"的辅助索引，**永不作为凭据** | §1.1 |
| 鉴权 | `AuthVerifier` 接口（`Verify(token, client_id?) -> Result<UserId>`），实现归业务 | §2.1 |
| 传输 | 全部 TLS（`uvpp/tls.h`）；可选双向证书，由 `TlsOptions` 配 | §1.5 |
| 票据 | 一次性、带 `p2p_session_id` 与过期；校验在 P2P 协商与数据通路两端 | §1.5 / §5 |
| 审计 | 每次协商一条 `AuditRecord`（双方、资源、时间、结果、字节量） | §6 附加 |

---

## 8. 错误模型

两套码**不混**：传输层用 libuv 负 errno（`Result<T>` 的 `error()`），业务层用 `signaling::Status`（u16）：

| Status | 值 | 含义 | 需求 |
| --- | --- | --- | --- |
| `kOk` | 0 | 成功 | 0 |
| `kClientUnknown` | 1001 | ClientID 不存在或被冻结 | 1001 |
| `kTokenRejected` | 1002 | token 校验失败 | 1002 |
| `kResourceNotFound` | 2001 | 资源不存在 | 2001 |
| `kNoReplica` | 2002 | 无可用在线副本 | 2002 |
| `kP2pDenied` | 3001 | 预校验失败/权限拒绝 | 3001 |
| `kPeerOffline` | 3002 | 对端不在线 | 3002 |
| `kCancelled` | 3003 | 协商取消 | 3003 |
| `kDuplicate` | 4001 | 去重命中 | 4001 |
| `kTimeout` | 4002 | 消息超时 | 4002 |
| `kNotReady` | 4003 | 握手未完成就发了别的 | 新增 |
| `kResyncRequired` | 4004 | 位点过期，请走全量 | 新增 |
| `kVersionUnsupported` | 4005 | 版本不支持 | 新增 |
| `kQuotaExceeded` | 4006 | 频率/容量限额 | §4 / §5 附加 |

一条消息里"业务拒绝"和"传输失败"必须能区分：拿到 `Status != kOk` 时连接还是好的；
拿到 `error() < 0` 时这条连接已经不能用了。

---

## 9. 复用与新增（按模块）

| 需求 | 现成 | 要新增 |
| --- | --- | --- |
| 帧 | `codec::LengthPrefixedCodec`（varint 前缀） | — |
| TLV | `codec::AppendVarint/DecodeVarint` | **`uvpp/tlv.h`**：`Writer`/`Reader`/`Map`（保序、未知字段透传、深度与总长上限） |
| 消息级压缩/加密 | `filter::Stack`（deflate / AES-256-GCM / ChaCha20-Poly1305） | — |
| TLS | `TlsStream` + `tcp::Server/Client` | `signaling::Server` 的 TLS acceptor 接线 |
| 会话计数与优雅关停 | `SessionSet` / `Serve` / `GracefulStop` | — |
| 心跳计时 | `Deadline`、`clock::Monotonic` | — |
| 链路质量 | `LinkQuality`（RTT/抖动/丢包/goodput） | 上报字段映射 |
| 限流 | `TokenBucket` | 按 ClientId / 按消息类型的包装 |
| 打洞 | `stun::Client`、`nat::Pmp/Pcp` | **`ice::Agent`**（下一版，见 §11） |
| 身份 | `RandomFill`、`clock` | 雪花 ID、`TicketSigner` |
| 摘要 | §18：库内不做 SHA-2/BLAKE3 | 资源哈希由业务算；`file_id` 是 UTF-8 字符串、`block_id` 是 uint32 块索引，库只搬运不解释 |

---

## 10. 版本路线图

每版都以"能跑、能测、能交付补丁"为界；括号里是退出条件。

> 3.26–3.35 是**库内**版本的已完成序列；服务端产品化的批次（Access/Signaling 两层、Protobuf 外层、
> 接入点调度、批量推送、迁移状态机）改用 L1–L9 编号，见 §14。两套编号不冲突：库内版本管"库能力"，
> L 批次管"服务形态"。

**3.26 `tlv::`**（`uvpp/tlv.h` + 用例）
`Writer`（u16/u32/u64/bytes/string/嵌套/tag 复用检测）、`Reader`（严格长度、越界即 `UV_EPROTO`）、
`Map`（解码为有序字段表，未知 tag 原样保留，再编码逐字节相同）。退出条件：往返、未知字段保真、
截断/重复 tag/超长三类拒绝各有用例。

**3.27 `ice::`**（`uvpp/ice.h`）
`Candidate`（host/srflx/prflx/relay，priority/foundation 按 RFC 8445 公式）、`Agent`
（controlling/controlled、Gather、AddRemoteCandidate、连通性检查 15ms 起倍增、nomination、consent
freshness keepalive、`SelectedPair()`、`OnStateChange`）、`RelayAllocator` 挂点（TURN 客户端不做）。
退出条件：本机两个 Agent 用 host 候选互相打通并选出 pair；srflx 候选经进程内 `stun::Responder` 采集；
打不通时状态是 `kFailed` 而不是挂着；全程可取消。

**3.28 `signaling::` 核心**（`uvpp/signaling.h` + `src/signaling.cc`）——**已实现（v3.28.0）**
`Envelope`/`Message`/`Codec`、`Client`/`Server`/`Session`、`allocate_client_id`/`hello`/`hello_ok`/
`heartbeat`/`resume`/`ack`/`bye`/`error`、seq+ack+去重+离线队列、`ClientStore`/`RoutingStore`/
`TicketSigner` 接口 + 内存实现、`SnowflakeIds`、TLS 接线、`GracefulStop`。
退出条件：进程内起两个"节点"（各自 loop）+ 一个客户端，覆盖"申领→上线→心跳→断线→续传补发→被迁移"；
重复 `request_id` 只执行一次；坏版本/超大帧被拒且连接被关。

**3.29 资源目录同步**（`uvpp/signaling_catalog.h` + `src/signaling_catalog.cc`）——**已实现（v3.29.0）**
`catalog_delta`（位点 + 重放窗口 + `kResyncRequired`）、`catalog_snapshot`、`catalog_status`、
租期与续约、按 ClientId 的同步限流（`TokenBucket`）、stale 清理，外加 `CatalogStore`/`MemoryCatalogStore`、
`CatalogService`（服务端状态机）与 `CatalogClient`（本地镜像 + 待发队列 + 自动全量 + 续租循环）。
退出条件：增量→断线→再用旧位点→被要求全量的完整链路；租期到期后副本不再出现在查询结果里。
（13 条用例，见 `tests/test_signaling_catalog.cc`；DESIGN §17.37。）

**3.30 单端口复用**（`uvpp/p2p.h` + `src/p2p.cc`）——**已实现（v3.30.0）**
`p2p::Socket` 拥有唯一的 UDP socket 与唯一的 `RecvStart`，按载荷形状把同一个端口分给 KCP（conv）、STUN
（magic cookie）与 NAT-PMP（网关 + 版本 0）；`Probe` 把"我是什么 NAT + 我的公网地址 + 有没有映射"一次算齐，
`NatReport::directly_reachable()` 只认映射不认 srflx。可达性注册与"信令走 KCP"都以它为前提：一个节点只能
有一个对外端口，STUN/NAT-PMP/KCP 必须共用它。
退出条件：2x2 备用地址面前得出 endpoint independent；NAT-PMP 映射用的是本端口；KCP dial/accept 与读写共享
同一端口；未知报文计入 `stats().unknown`。（7 条用例，见 `tests/test_p2p.cc`；DESIGN §17.38。）

**3.31 可达性注册**（`signaling::Client` 走 KCP + `ReportReachability`）——**已实现（v3.31.0）**
信令通道本身跑在 `kcp::Stream` 上（`ClientOptions::transport`），建连后立刻上报"别人怎么连到我"：

| 情形 | 上报内容 |
| --- | --- |
| 有公网 IP | `public_ip` + `tcp_port`（`Reachability::kind = kDirect`） |
| 无公网 IP | `nat_behavior` + `local_ip` + `kcp_port`（`kNatted`）；**服务端同时记录这条 KCP 连接观察到的出口 IP:port**（`Session::peer_endpoint()`，不信任客户端自述） |
| 有端口映射 | 外加 `mapped_ip`/`mapped_port`（`kMapped`，优先级高于 `kNatted`），映射端口必须等于 KCP 端口 |

三种情形的共同前提是"一个端口"：KCP、STUN、NAT-PMP 共用 `p2p::Socket` 的那一个 socket（v3.30）。
`socket` 选项允许把已有的 `p2p::Socket` 交给 `Client`，这样检测到的 NAT 类型就是数据面的 NAT 类型。
退出条件：KCP 上传三种情形各一条用例，服务端 `reachability()` 与 `peer_endpoint()` 与客户端自述可对照；
无映射时 `kMapped` 不出现；出口地址与本地地址不同（本机 loopback 下用假网关构造）。

**3.32 资源查询与订阅**（`signaling::QueryService`）——**已实现（v3.32.0）**
`query`/`offers`（`Ranker` 纯函数接口 + `DefaultRanker`：内网/同运营商/RTT/负载/避开计费）、一次性票据
签发（`TicketSigner`，台账 `TicketRegistry` 是独立服务，兑现点在 3.33）、结果码**四档**（不存在 / 无副本 /
同步中 / 正常）、订阅（`notify` 推送 + `seq` 去重 + 租约）、热点计数、`ServiceChain`（服务串成一条，顺序即
优先级）。
两处顺带的结构性修补：`CatalogService::EraseOwner`/`EraseExpired` 改为返回被删记录（否则"租期到期/节点
退出"这两种最常见的下线发不出事件，订阅推送等于缺一半），并新增 `CatalogObserver` + 快照差分通知。
退出条件：三档偏好给出不同排序；订阅后在副本下线时收到 `notify`；票据只能用一次。
（6 条用例，见 `tests/test_signaling_query.cc`；DESIGN §17.40。）

**3.33 P2P 协商与策略**（`signaling::NegotiationService` / `PolicyService`）——**已实现（v3.33.0）**

`negotiate` / `negotiate_answer` / `negotiate_cancel` 三型建模（tag `0x3E`–`0x47`、`FallbackKind`、
`negotiate_flags`）；服务端预校验顺序固定为 **限速 → 策略 → 票据 → 在线 → 配额**（票据一次性，
先扣配额再验票会让"配额满"烧掉一张票）；转发时**改写** `neg_id`（服务端注入）、`peer`（换向到
发起方）并**清空票据**；`body` 保持不透明（与"不做 SDP/trickle-ICE 线格式"的边界一致）。

异步结论靠新增的代答 API：`Session::Reply(request_id, …)` 与 `Server::DeliverReply(client,
request_id, …)`（信封带 `kResponse` + `request_id`）。超时是正常路径：自由协程 `ExpireLater`
（`SleepFor` + `ExpirePending`）与正常回答共用同一段代答代码；迟到回答只计 `stale_answers`。

撤回的**两个方向**都要有结论：发起方撤回 → 通知对端 + `DeliverReply` 结束自己那条挂起的
`Negotiate()`；对端撤回 → `DeliverReply` 结束发起方那条请求。少了"结束自己那条"，同一个客户端会
看到两个互相矛盾的结果（撤回成功 / 协商超时）。

`PolicyService` 只做**拉取与推送**（`kPolicy` 请求 → `Unknown{kPolicy, PackPolicy(...)}`，
`Push`/`Block`/`Unblock`），**不关连接**——阻断是"P2P 行为被停"，掐信令会让他连"我被封了"都收不到。
强制拒绝发生在 `NegotiationService`（共享同一个 `PolicyStore`）。`MemoryPolicyStore` 存的是
`PackPolicy` 的**协议字节**（未知 tag 原样保留），`PolicyStore::Set` 取
`const PolicyDocument&`（不把非平凡对象按值穿过协程边界，见 DESIGN §17.41 的两条踩坑记录）。

退出条件（已满足）：一张票只能换一次协商；对端不在线 / 自己被禁 / 对端被阻断都当场拒且不转发；
对端不回答时发起方在 `answer_timeout` 内拿到 `kTimeout` + `kRelay` 兜底地址；双向撤回两边都有
`kCancelled`；策略拉取读到配置、紧急阻断推送到本人。
（6 条用例，见 `tests/test_signaling_negotiate.cc`；DESIGN §17.41。）

**3.34 运维面与业务线三态**（已实现，v3.34.0）

原计划里的四项，按"能不能交付完整语义"重新排了：

1. **`signaling::ServiceReply` 三态（新增）** —— 这一项不在原计划里，但它是 3.33 的一个真 bug：
   `optional<Message>` 表达不了"我收下了，答复稍后到"，协商用 `nullopt` 表达了它，于是成功的协商
   被核心补了一个 `error{kUnsupported}`；同一个补发路径又因为不带 `kResponse`，把"没装这个服务"
   伪装成 10 秒超时。三态（`Ignored` / `Of` / `Deferred`）一次解决两件事。DESIGN §17.42.1。
2. **指标导出：`signaling::OpsService`** —— `NodeSnapshot`（`node/version/uptime/taken/sessions/
   clients/routes` + `Loop::Metrics` + `ServerStats`）、`PackSnapshot`/`ParseSnapshot`
   （畸形 varint 必须失败，不许折成 0）、`ToPrometheus`（纯函数 + 标签转义）、线上 `stats` 请求
   与进程内 `/metrics` 共用同一份快照；计数由探针从存储取，不由本节点缓存。`LinkQuality` 快照
   这一半**没做**：它没有对端标识，硬编成无标签的聚合值会在多流场景里失去意义，留到 3.35 与
   `Router` 一起设计（届时按 `node` + `peer` 两个标签出）。
3. **会话迁移** —— `Server::Migrate` 自 3.28 就有，这一版补上客户端视角的端到端用例
   （`policy{reconnect_to}` + `bye{kMigrate}` 两条都到、`migration_target()` 非空且连接已断）。
4. **压测示例** —— `examples/signaling_soak.cc`：N 条空闲连接、`--storm` 心跳压到 20ms、压测中途
   用真实客户端走线上 `stats` 取快照、收尾校验 `accepted == sessions_closed + live`（账不平即
   退出码 1）。DESIGN §17.42.3。
5. **跨节点 `Router` 契约（推迟到 3.35）** —— 只出接口不出实现是给使用者挖坑：跨节点协商还需要
   `neg_id` 编码归属节点 + 服务级转发语义（`Service::Handle` 只收真实 `Session`，伪造不了）。
   这两半必须同时到，所以整块后移。

退出条件（已满足）：`stats` 请求能换回一份可解析的快照且 26 个计数器逐一往返；`ToPrometheus`
的每一行都是合法样本（含带引号/反斜杠的节点名）；关掉协议面后调用方**一秒内**拿到
`kUnsupported`（不是 10 秒超时）；`Deferred()` 的业务线拿到的是自己的答复、收件箱无残留；
迁移的两条消息都到客户端；soak 在 `--connections 200 --seconds 3 --storm` 下账平。
（7 条用例，见 `tests/test_signaling_ops.cc`；DESIGN §17.42。）

**3.35 集群（已实现，v3.35.0）**
`uvpp/signaling_router.h`：`Router`（`Route` 给人 / `RouteToNode` 给节点）+ `LocalRouter` +
`ClusterRouter` + `PeerLink`/`ClientPeerLink` + `NodeFrameHandler`；`neg_id` 编成
`"<owner>/<16hex>"`（wire 仍是 `string`，老格式无 `/` → 退化为本节点处理，零线格式变更），
`Server::Create` 校验节点名（≤64、无 `/`、无控制字符）；`NegotiationService` 与
`PolicyService` 改走 `Router`（未挂路由器则退回 `Server::Deliver`），`NegotiationService`
同时实现 `NodeFrameHandler` 认领回到本节点的应答；`LinkQuality{node,peer,rtt_us,jitter_us,
loss_ppm,frames,failures}` 随 `NodeSnapshot` 编解码并按 `{node,peer}` 导出 5 个 Prometheus 族。
边界：节点间是受信域、只一跳、转发本身不可靠、`UV_ENOENT`（没有这个节点）≠ `kNotOnline`
（这个人不在线）。6 条用例（`tests/test_signaling_router.cc`，一个 loop 上两个节点的拓扑）。

---

## 11. 与既有设计的一处顺序调整

需求 §6 的第 5 步要求"两端收到候选后，本地 ICE 模块开始连通探测"，而需求的前置依赖把 ICE 列为"已有"。
实际状态：`stun::`（3.24）、`nat::`（3.25）、`ice::`（3.27）已有（`signaling::` 核心 3.28 也已实现）。
`ice::` 之所以排在 `signaling::` 之前，就是因为否则协商层写出来也只能测"报文转发"，测不到"真的能连"。

`ice::` 不实现：TURN 客户端（`RelayAllocator` 挂点）、多 component（只做 component 1）、
ICE restart（重建 Agent 即可）、DTLS-SRTP（§18）。

---

## 12. 明确不做（在 §18 之上新增）

| 能力 | 为什么不做 |
| --- | --- |
| 业务存储客户端（MySQL / PostgreSQL / Kafka） | 存储与消息中间件的适配器是部署选择，库内钉死一个驱动等于把版本冲突塞给使用者。四个接口 + 内存实现足够表达契约。**例外**：通用 Redis（RESP2）客户端以「默认不编译的可选插件」形式提供（`include/uvpp/store/redis/`，`UVPP_REDIS=ON`），因为它要同时服务 PCDN 索引仓库与本文 §6 的 `RoutingStore`，见 `docs/PLAN-REDIS.md` |
| TURN 服务端 | §18 已列：端口池、配额、permission 绑定是独立服务 |
| SDP / trickle-ICE 解析 | §18 已列；`negotiate` 里的 `sdp` 是不透明字节 |
| 媒体编码 / RTP / SFU | 需求 §11 已明确排除 |
| 信令通道传文件块/媒体流 | 需求 §11 已明确排除；`max_message_bytes` 就是这条的机械保证 |
| 调度算法本身 | `Ranker` 接口 + 参考打分；权重、热点窗口、付费节点表都是业务数据 |
| 多租户/计费 | 业务 |

---

## 13. 风险与未决

1. **ICE 是这一串里唯一有"算法正确性"风险的部分**（优先级公式、role conflict、nomination 时机、
   consent freshness 间隔）。计划里 3.27 单独一版就是为了让它有自己的用例集，而不是混在信令里调。
2. **票据密钥轮换**需要"两把 key 同时可验"的窗口；`TicketSigner` 接口要允许 `key_id` 前缀，
   否则轮换必然导致一批 401。这条在 3.28 定型。
3. **离线队列**容量与 TTL 是两台机器之间的取舍（内存 vs 重放完整性）。默认 1024 条 / 10 分钟，
   超限时丢最旧的 **非 control** 消息并记指标——丢之前先记，不静默。
4. **`ClientId` 回收**：需求要求能回收，但回收后旧客户端可能回来。做法是状态机（active/frozen/recycled）
   + `recycled` 永不复用同一 ID，而不是把 ID 让给新设备。
5. **时钟回拨**对雪花发号的影响已在 `SnowflakeIds` 里处理（见 §6），但跨节点时钟偏差仍会打乱
   "ID 单调递增"的假设——所以任何地方都不许把 ClientId 大小当时间用。

---

## 14. 产品化：Access / Signaling 两层落地（L1–L9）

任务书 v1.1 要的是一套「Access 连接面 + Signaling 路由面 + Protobuf 外层 + 接入点调度 + 可排空迁移」
的长连接基础设施。库内已经有的东西（会话状态机、ACK/去重、离线队列、集群路由、WSS 接入、传输竞速）
在 §1–§13 与 `PLAN-PCDN-SERVICES.md` S6/S6b 里；本节只列**还缺的四件事**：对外协议、Access 角色、
调度与批量推送、迁移状态机，以及它们的分批顺序。

### 14.1 差距盘点（任务书 → 已有件 → 缺什么）

| 任务书要求 | 仓库已有 | 缺什么 |
| --- | --- | --- |
| TLS/TCP、QUIC、WSS 三种加密接入 | 客户端竞速在 `signaling_transport.h`；服务端 TLS 在 `ServerOptions::tls`、WSS 在 `signaling::WssGateway`（S6b）、QUIC 服务端在 `transport` QUIC 后端 | **Access 这个连接面角色**：多监听聚合、本地连接表、发送队列/背压、连接级心跳超时与限流、DRAINING 状态机 |
| Protobuf `Packet` + `TenantPacket` | `signaling::Envelope` + `Codec`（§3）；`docs/PROTOBUF.md` 与 `p2p_wire.h` 的 proto3 wire 子集 | `Header` 11 字段、`PacketType`/`ErrorCode` 数值表、`TenantHeader`、`PushDeliver` / `MigrateNotify` / `ConfigPush` / `Endpoint` 全部消息体 |
| 三阶段 RTT，竞速只比 `RTT1+RTT2`，冠军后才 Register | `TransportDialer` 竞速到「安全通道建立」为止；`Reachability`/`ReachabilityOk`（RTT2 语义）、`AllocateClientId`+`Hello`（RTT3 语义）都在 | 竞速窗口没把 Handshake 纳入；没有「冠军 → 关败者 → 只冠军 Register」的显式口径、指标与好马竞速/熔断 |
| 接入点列表 + 版本 + 加权调度 + DRAINING 摘除 | `registry::NodeInfo`：`NodeRole::kSignaling`、`NodeStatus::kDraining`、`NodeLoad{current,max}`、双端点、租约 | `transport_mask` / `weight` / `list_version` 字段；按 region/isp 分组的 `EndpointList` 与 HMAC 签名；`ConfigPush` 版本变化推送 |
| 四类推送目标 + 按 Access 聚合批量 + ACK 重投 | `Server::Delivery{kSent,kQueued,kNotOnline}`、`Message` 的 `push_id`/`Ack`、`PolicyService`/`QueryService` 的房间与订阅能力 | 按 node 聚合的 `PushDeliver` 批、按 `push_id` 的超时重投账本、`sig:deliver:{node}` 断流兜底 |
| DRAINING → `MigrateNotify`（随机延迟）→ 排空 → 重新注册 | `ClusterDrainer::Drain`（S6）：摘注册 → 逐个 `Migrate`（`policy{reconnect_to}` + `bye{kMigrate}`）→ 轮询会话归零 | `MigrateNotify{delay_min/max, deadline, preferred_endpoints}`、`EMPTY` 判定（未 ACK 清空 / 路由对账）、SIGTERM 接线 |
| 在线路由 / 会话 / 限流 / 幂等 / nonce | `sig:route` / `sig:bus` / `sig:offline` / `sig:sess`（S6）、`registry::RedisNodeProvider`、`resilience::rate_limit`、`circuit_breaker` | `connection_id` 维度（CAS 删路由、踢线）、`sig:processed:{client_msg_id}`、`sig:nonce` |
| P0 模块化单体、P1 物理拆分 | 无 `apps/uvppd` | `PLAN-PCDN-SERVICES.md` 的 S8，与本节 L9 合并交付 |

### 14.2 口径裁决

1. **Protobuf 外层用内建 proto3 wire，不引 libprotobuf**。`signaling_wire.h` 的编解码复用
   `p2p/p2p_wire.h` 里已验证的 varint / length-delimited / 未知字段跳过逻辑，硬上限统一
   （单帧 ≤ 1 MiB、字符串 ≤ 64 KiB、repeated ≤ 4096、嵌套 ≤ 8）。`proto/signaling/v1/*.proto`、
   `proto/tenant/v1/*.proto` 只作**规范源**入库，实现是手写结构，两者用 golden 字节串双向校验；
   OFF 构建不需要 protoc，CI 也不需要 protobuf 运行时。`payload_encoding` v1 只接受 `0=Protobuf`，
   其它值回 `PROTOCOL_VERSION_UNSUPPORTED`，不回退成 JSON。
   **信令不单独立一套 proto**：全后端共用 `docs/PLAN-PROTOBUF.md` 的 `proto/uvpp/v1/` 与 `uvpp::proto`
   公共层，`Packet` 收敛为「`module = signaling` 的 `Envelope`」特例（外层 `EnvelopeHeader`
   ↔ `Header`，中层 `ModulePacket` ↔ `TenantPacket`），这样 PCDN 各服务与信令是同一套嵌套。
   运行时按 `PLAN-PROTOBUF.md` §11 分档：**客户端/移动端 ↔ 信令、Access ↔ Signaling、Signaling ↔ 业务**
   一律 `protobuf-lite`（`protoc` 生成）；**客户端与 SDK 之间的 P2P 数据面**走 `util::codec` 自定义二进制，
   信令对 P2P 报文只当不透明 bytes 转发，不解析、不重编码。
2. **竞速只按 `RTT1+RTT2`，冠军确定后才 Register**（任务书 §7.3 唯一默认实现）：
   `t1` = 传输建连，`t2` = `HandshakeRequest→Response`；败者在 Handshake 后立即关闭、不发 Register，
   因此不产生注册会话与孤儿路由。`t3` 与 `T=t1+t2+t3` 只进监控与接入点质量分，不参与排名。
   与 `experience/signaling-race-two-rtt-before-register.md` 同口径。
3. **信令 QUIC 是裸报文，P2P 共享 socket 才用两字节前缀**：信令 QUIC 客户端用独立 socket 直连服务端，
   UDP payload 就是标准 QUIC 报文，**不加任何自定义包头**；P2P 单端口复用（STUN/KCP/QUIC 共用一个 port）
   才走 2 字节前缀。代码里必须是两条入口，文档每处提 QUIC 都要写清是哪一条。
4. **离线只做「未确认可靠帧」的有界队列**：`sig:offline:{client}`（LIST，200 条 / 15 min）的语义收窄为
   token 下发、任务、系统通知这类**必须可靠投递**的帧，登录后按 `seq` 有界重放并清空；
   聊天室最近 100 条 / 30 分钟窗口归租户业务，Signaling 只回 `resync_required`。
5. **不推倒 S6 已上线的 Redis 键**：`sig:route:{client}` 保持 STRING = `node_id`（`ClusterRouter` 的
   热路径是一次 `GET`，不能变成 `HGETALL`），另加 `sig:conn:{client}` Hash 承载
   `connection_id`/`session_id`/`transport`/`endpoint_id`/时间戳，CAS 删路由与踢线都靠它的
   `connection_id` 比对；`sig:sess:*` 在 L3 改名为 `sig:session:*`（`kLegacySessionKey` 开关控制双写，默认关）。
6. **节点注册复用 `registry::NodeInfo`，不新建 `sig:node:*`**：扩 `transport_mask`（TLS_TCP/QUIC/WSS 位掩码）、
   `weight`（默认 100）、`list_version`；心跳仍是 registry 租约（10 s / 30 s TTL），
   `online_conns` 用 `NodeLoad.current_connections`。好处是 S6 的准入与 L4 的调度读**同一份**节点视图。

### 14.3 批次

与 `PLAN-PCDN-SERVICES.md` 的 S7（STUN）、S8（uvppd 外壳）并行；**L9 与 S8 合并交付**。
每批固定动作不变：OFF/ON(/Redis) 三树全量测试 + `check_layers.py` + `check_include_guards.py` +
CHANGELOG / API-REFERENCE / DESIGN / 本文件落地记录 + 版本号抬 MINOR + `fetch → rebase → 全量重跑 → push`。

| 批次 | 内容 | 交付物 | 退出条件 |
| --- | --- | --- | --- |
| **L1** ✅ 5.93.0 | 对外协议层：`Packet` / `TenantPacket` / 全部消息体；三种帧映射（TCP 4 字节大端长度前缀、WSS 一帧一包、QUIC 一 stream 一包） | `signaling/signaling_wire.h`、`src/signaling/signaling_wire.cc`、`proto/signaling/v1/signaling.proto`、`proto/tenant/v1/tenant.proto`、`tests/unit/signaling/test_signaling_wire.cc`、`docs/PROTOBUF.md` 增补 | 半包/粘包/超大帧/非法长度/未知字段透传/枚举保号全绿；golden 字节串与 `.proto` 一致；1 MiB 上限硬生效 |
| **L2** | Access 连接面：`AccessServer`（三监听同 `Loop`）、`LocalConnectionTable`、`SendQueue`（高水位 1000 条 / 2 MiB）、心跳超时、连接级限流、`AccessStats` | `signaling/access.h`、`src/signaling/access.cc`、`tests/unit/signaling/test_access.cc` | 连接表生命周期、背压丢弃计数、心跳超时关连接、三监听共存全绿；`Server::ServeStream` 一行复用、不改 |
| **L3** | 三阶段线上化：`Handshake*`/`Register*`/`Heartbeat*` 映射到 `Reachability`/`AllocateClientId`+`Hello`/`Heartbeat`；`session_token` 签发与校验（`sig:session:*`，存 SHA-256）；`client_register_id` 幂等；错误码表 | `signaling/access_session.h`、`src/signaling/access_session.cc`、`tests/unit/signaling/test_access_session.cc` | 三阶段全流程、token 续期/失效、重复 register 幂等、9 个错误码路径全绿 |
| **L4** | 接入点调度：`NodeInfo` 扩字段；`EndpointList`（按 region/isp 分组、单调版本、HMAC 签名）；`ConfigPush` 版本变化推送；DRAINING 摘除 | `registry/node_info.h`（扩）、`signaling/endpoint_list.h`、`src/signaling/endpoint_list.cc`、`tests/unit/registry/test_node_info.cc` 增补、`tests/unit/signaling/test_endpoint_list.cc` | 版本单调、签名校验、DRAINING 不进新列表、加权选择分布全绿 |
| **L5** | 客户端竞速对齐：竞速窗口含 Handshake、冠军注册、好马竞速探测、熔断（5 次/30 s）、`t1/t2/t3/race_ms` 指标 | `signaling/signaling_transport.h`（扩 `RacePolicy`）、`signaling/signaling_race.h`、`tests/unit/signaling/test_signaling_race.cc` | 两阶段排名口径、败者不 Register、冠军失败换候选、熔断半开恢复全绿 |
| **L6** | 推送链路：`PushDeliver` 按 node 聚合批量、`push_id` 重投账本、`sig:deliver:{node}` 断流兜底、房间目标批量查路由、背压/丢弃策略接线 | `signaling/push_delivery.h`、`src/signaling/push_delivery.cc`、`tests/unit/signaling/test_push_delivery*.cc` | 单点/房间目标、批量聚合、ACK 超时重投同 `push_id` 幂等、断流兜底全绿（OFF / Redis 双树） |
| **L7** | 迁移与升级：`MigrateNotify`；Access 状态机 `REGISTERED→ACTIVE→DRAINING→EMPTY→STOPPED`；排空判定（连接 0 / 队列空 / 未 ACK 清 / 路由对账）；SIGTERM 接线；复用 S6 `ClusterDrainer` | `signaling/access_drain.h`、`src/signaling/access_drain.cc`、`tests/unit/signaling/test_access_drain.cc` | 随机延迟范围、`deadline` 强关、全部条件满足才 `EMPTY`、升级后重新注册全绿 |
| **L8** | 可靠性与安全（横切）：`sig:processed` 幂等（24 h）、`last_seq` 缺口 / `resync_required`、三档限流（连接/租户/服务端）回 `RATE_LIMITED{retry_after_ms}`、nonce 防重放（±5 min）、日志脱敏（`peer_id` 哈希、禁 payload 明文）、`trace_id` 贯穿 | `signaling/reliability.h`、`signaling/guard.h`、`src/signaling/{reliability,guard}.cc`、`tests/unit/signaling/test_signaling_guard*.cc` | 重复 `client_msg_id` 单次生效、窗口内补 / 窗口外 resync、三档限流与 `retry_after`、nonce 重放拒绝 |
| **L9** | 与 S8 合并：`apps/uvppd` 承载 Access+Signaling（+ PCDN 各角色）、SIGTERM 排空、整链压测 | `apps/uvppd/`、`deploy/compose/`、`docs/DEPLOYMENT.md`、`docs/RUNBOOK-PCDN.md`、压测报告 | 任务书 §18.1 九条全过；§18.2 给出容量基线、`race_ms` P95、房间扇出、kill -9 与滚动升级零感知；聊天室 v1.4 首个租户端到端 |

依赖：L1 → L2 → L3 →（L4 与 L6 可并行）→ L5 依赖 L3 的 Handshake 线上化 →
L7 依赖 L2 的 DRAINING 与 L6 的未 ACK 账本 → L8 横切、可与 L4–L7 交错 → L9 最后。

### 14.4 数据模型增量

| 键 | 类型 | 用途 | TTL |
| --- | --- | --- | --- |
| `sig:conn:{client_hex}` | Hash | 连接身份（`connection_id`/`session_id`/`transport`/`endpoint_id`/region/时间戳），CAS 删路由与踢线 | 45 s |
| `sig:session:{session_hex}` | String | 会话（`peer_id`/`tenant`/`token_hash`/device），取代 `sig:sess:*` | 7 d |
| `sig:endpoints:{region}` | Hash | `EndpointList` 序列化体 + `list_version` + HMAC 签名 | 长期，版本化 |
| `sig:processed:{client_msg_id}` | String | 上行幂等结果占位 | 24 h |
| `sig:nonce:{hex}` | String | Register / 关键写请求的 nonce | 5 min |
| `sig:deliver:{node_id}` | Stream | gRPC 流断开时的待投递兜底（严格限长） | 15 min |

PostgreSQL：本节**不新增业务表**；仅 L9 可选落 `signaling_audit`（注册 / 鉴权失败 / 踢线 / 迁移 / 配置版本变更），
默认关闭（`UVPP_SIGNALING_AUDIT=OFF`），是否落库由部署方决定。

Redis Cluster 约束：同一 `client` 的 `sig:route` 与 `sig:conn` 必须同 slot（统一用 `{client}` hash tag），
否则 Lua 原子注册会跨槽失败——这条在 L1 定稿前先落地，别等到 L7 才发现。

### 14.5 验收映射（任务书 §18.1 九条 → 批次）

| # | 验收点 | 批次 |
| --- | --- | --- |
| 1 | 三协议（P0 至少 WSS + TLS/TCP）三阶段建连、心跳、收发、正常关闭 | L2 / L3 |
| 2 | 竞速只按 `RTT1+RTT2` 排名，败者 Handshake 后关闭且不发 Register、无孤儿会话/路由 | L5 |
| 3 | 列表下发与版本递增，DRAINING 不再被选中 | L4 |
| 4 | 滚动升级：无新连接、无新投递、随机延迟重连、排空后退、重新注册 ACTIVE | L7 |
| 5 | 单点与房间推送正确、同房间顺序、重复 `client_msg_id` 不重复 | L6 / L8 |
| 6 | 断线重连保留成员关系，`last_seq` 窗口内补齐、窗口外 `resync_required` | L8 |
| 7 | 同 peer 新连接接管：旧连接收 `KickNotify` 关闭，旧断开事件不删新路由 | L8（`sig:conn` CAS） |
| 8 | 租户隔离：A 租户消息不会被 B 租户收到，核心日志无 payload 明文 | L8 |
| 9 | 鉴权与限流：错误凭证 / 过期 token / 超频均拒绝并带 `retry_after_ms` | L3 / L8 |

非功能验收（L9）：单节点连接容量基线（内存/FD/CPU 不随连接数线性恶化）、`race_ms` P95 优于单协议固定接入、
200 人/房高频扇出、滚动升级期新连接成功率 ≥ 99.9% 且无路由残留、Redis 主从切换 / gRPC 断流 / Access 强杀下自愈、
全链指标可在大盘查看并按 `trace_id` 串起一次请求。

### 14.6 风险与不做

**风险**

1. **手写 wire 与 `.proto` 漂移**：golden 字节串 + `.proto` 规范源双向校验；新增字段先改 `.proto` 再改结构。
2. **1 MiB 帧 + TCP 队头阻塞**：大帧只出现在租户层，Access 侧单连接发送队列设高水位，超限按「丢可过期、保关键」处理。
3. **LB 连接倾斜**：长连接不能只靠 LB 健康检查，必须配合 Access 主动 DRAINING（L7）。
4. **gRPC 与 `Loop` 的桥接成本**：若 grpc-cpp 集成不可接受，P1 允许先上「UVPP 自定义 TCP + Protobuf」内部 RPC
   （任务书 §12.4 明确许可），但必须在文档里标为过渡方案，接口签名仍对齐 gRPC。

**不做（本节内）**

- 不做账号体系、离线推送（APNs/FCM）、跨机房多活、Kafka 集群、完整服务网格。
- 不做明文 `tcp://` / `ws://` 对外接入（仅测试内网可开）。
- 不在信令核心解析 `TenantPacket`；不把聊天/VoIP 字段写进 `Header`。
- 不把 DTLS 作为第四种接入协议；不给 WebTransport 提前占正式枚举号。
- 不做消息持久化与历史漫游（归租户业务）。

### 14.7 与既有批次的关系

| 既有 | 在本节中的角色 |
| --- | --- |
| S6（`ClusterRouter` / `sig:bus` / `sig:offline` / 准入 / `ClusterDrainer`，v5.77.0） | **会话内核**，L6/L7 直接复用；`policy{reconnect_to}` 在 L7 升级为 `MigrateNotify` |
| S6b（`WssGateway` / `Server::ServeStream`，v5.69.0） | Access 的 WSS 监听，L2 三监听之一，一行接入 |
| S7（`p2p::stun::Server`） | 并行无依赖；STUN 与信令 Access 不共享 UDP 端口（§14.2 第 3 条） |
| S8（`apps/uvppd`） | 与 L9 合并：uvppd 同时承载 Access + Signaling + PCDN 各角色 |
| S6 遗留压测（2000 连接 P99、kill -9 重连、排空零拒绝） | 并入 L9 整链压测 |

### 14.8 开工前决策点

1. **P0 是否物理拆分 Access/Signaling**：本节按「同进程、接口照 gRPC 签名」推进（与任务书建议一致）。
2. **QUIC 服务端后端**：~~`signaling` 侧接哪个（msquic / picoquic / XQUIC / ngtcp2）~~
   **已定（2026-01-02）：ngtcp2。** 信令面 QUIC 监听与 P2P 数据面共用同一套 ngtcp2 + picotls，
   picoquic 后端连同 `third_party/picoquic` submodule 在 v7.24.11 一起删除（见 14.9 落地记录）。
   "仓库里同时活着两套 QUIC 后端"从决策阶段的风险变成已消除的事实：一套 TCP/TLS 栈、一套 QUIC 栈。
3. **内部 RPC 形态**：P1 用 grpc-cpp，还是「UVPP 自定义 TCP + Protobuf」过渡（§14.6 风险 4）。
4. **接入点列表权威源**：P0 用 registry + Redis 自管（本节默认），P1 是否对接发布系统 / K8s Endpoints。
5. **序号体系**：`packet_id`（连接级）/ `tenant_seq`（租户级）/ `room_seq`（房间级）的分配点必须在 L8 前定稿，
   否则补拉会错。

### 14.9 落地记录

#### L1（v5.93.0，2026-12-30）对外协议层（Packet / TenantPacket / 全部消息体 + 三种分帧）

**交付物**

- **规范源 .proto**：`proto/signaling/v1/signaling.proto`（package `uvpp.signaling.v1`：`TransportType` /
  `PacketType` / `ErrorCode` 三枚举、`Header` / `Packet` 与全部 13 个消息体）与
  `proto/tenant/v1/tenant.proto`（package `uvpp.tenant.v1`：`TenantHeader` / `TenantPacket`），字段号与
  枚举值逐条照任务书 §10.2 / §10.3。两份新 schema 纳入 `scripts/ci/check_proto_frozen.py`
  （锁文件 `proto/lock/signaling_v1_signaling.lock`、`proto/lock/tenant_v1_tenant.lock`，冻结 schema
  由 8 份增至 10 份）。
- **手写 proto3 wire 实现**：`include/uvpp/signaling/signaling_wire.h` + `src/signaling/signaling_wire.cc`
  （namespace `uvpp::signaling::wire`）。不依赖 libprotobuf / protoc，OFF 构型照常编译（§14.2 裁决 1）。
  17 个消息各有 `EncodeX()` / `DecodeX()`；解码按原字节保留未知字段（`unknown_fields`），再编码追加在末尾；
  规范 proto3 编码（零值/空串/空 repeated/空 map 不写、map 按 key 升序写、repeated string 空元素照写）。
- **版本判定**：`CheckPacketVersion()`——`version != 1` 或 `payload_encoding != 0` 返回
  `ErrorCode::kProtocolVersionUnsupported`（1001）；不回落 JSON。解码本身宽容（便于先拿 `request_id` 再回
  Error 包）。`ParsePacketType/TransportType/ErrorCode()` 判已知枚举；解码遇到未知枚举值原值保留。
- **分帧**：`EncodeTcpFrame()`（4 字节大端长度前缀，空帧 `UV_EINVAL`、超限 `UV_EMSGSIZE`）、
  `EncodeFramedPacket(transport, packet)`（TLS_TCP 加前缀；WSS/QUIC 裸包，一帧/一 stream 一包）；
  `FrameDecoder(transport, max_frame_bytes)` 流式解码：TCP 任意切分（半包/粘包）+ 前缀长度 0 立即
  `UV_EPROTO`、> 上限只凭 4 字节前缀即 `UV_EMSGSIZE`，失败后粘性锁死需 `Reset()`；WSS/QUIC 一次
  `Append()` 必为一整帧（空帧 `UV_EPROTO`、超限 `UV_EMSGSIZE`）；`DecodeWssFrame()` /
  `DecodeQuicStreamFrame()` 便捷整包入口。
- **硬上限**：单帧 ≤ 1 MiB、单 string 字段 ≤ 64 KiB、单个 repeated ≤ 4096 项、map ≤ 256 项、
  嵌套深度 ≤ 8；超限一律 `UV_EMSGSIZE`，不截断；畸形 wire（截断 varint、字段号 0、group wire type、
  length 越界、10 字节溢出 varint、32 位字段超范围）一律 `UV_EPROTO`。bytes 字段（payload /
  tenant_packet / credential / nonce 等）不受 64 KiB string 上限约束，只受整帧 1 MiB 约束。
- **golden 双向校验**：`tests/proto_golden/signaling_v1.golden`（4 个 fixture：Packet、
  RegisterRequest、RegisterResponse（含 repeated Endpoint + map）、TenantPacket）；
  `tests/unit/signaling/test_signaling_wire.cc`（14 项，C++ 手写实现逐字节编码 + 解码断言 + 再编码稳定）；
  `scripts/ci/check_proto_golden.py` 扩展为三根 schema 目录（uvpp/signaling/tenant）并把 golden 增至
  6 fixture（Protobuf python 侧独立解码校验，现跑出 6 fixture OK）。
- **测试**（14 项）：golden×4（packet / register request+response / tenant packet）、全消息往返
  （Handshake*/Register*/Heartbeat*/Endpoint/MigrateNotify/KickNotify/ConfigPush/Ack/Error/PushDeliver/
  Header）、未知字段透传（追加 field 99 后解码→再编码逐字节一致）、枚举保号+未知枚举保留+
  Parse 检查、版本判定 1001、TCP 前缀字节序、TCP 半包（逐字节 / 头部 2 字节）与粘包、
  TCP 非法长度（0 / 1 MiB+1 / 自定义 8 字节上限）、WSS/QUIC 裸帧与超限/空帧、1 MiB 硬上限（编码与解码）、
  string/repeated/map 上限、畸形输入矩阵。

**与 §14.2 裁决 / 任务书的偏差（以落地实现为准）**

- **不在 `proto/uvpp/v1/` 下建子包、也不复用 `uvpp.v1` 的 `Endpoint`/`Error`/`Ack` 名字**：任务书 §10.2
  的 `uvpp.signaling.v1` 包与 `common.proto` 已有的 `Endpoint`/`Error` 同名但字段不同，强行并进 `uvpp.v1`
  会改冻结契约；所以规范源保留 `proto/signaling/v1/signaling.proto` 与 `proto/tenant/v1/tenant.proto`
  两个独立包，`uvpp.v1.Envelope` 与 `Packet` 的外层映射仍由既有 P5 `signaling_wire_proto.h`
  提供（原 `SignalingFrame` 不动）。将来若把信令外层整体收敛成 Envelope 特例，是 L2/L3 接入层的事。
- **不直接复用 `p2p/p2p_wire.h` 的 `ProtoWriter/ProtoReader`**：它在 `UVPP_HAS_P2P_NEGOTIATION=ON`
  时才编译，L1 对外协议层必须在任何构型（含 P2P_NEGOTIATION=OFF、UVPP_PROTOBUF=OFF）可用；因此在
  `signaling_wire.cc` 内置同一套最小 proto3 wire 子集（varint/fixed/length-delimited/未知字段跳过），
  规则与上限保持一致。
- **`docs/PROTOBUF.md` 未动**：按 P6a 已定案它只讲 UVNP v2 冻结契约；L1 的 schema/接口说明落在本文件
  §14.9、`docs/ARCH-PROTOBUF.md` 与 `docs/API-REFERENCE.md`。
- **嵌套深度上限是常量 + 结构约束**：现有 17 个消息最大合法嵌套 2 层（Packet→Header /
  map entry），`kMaxNestingDepth=8` 在解码入口逐层检查（未知 length-delimited 字段只按字节跳过不递归）。

#### L2（v5.99.0，2026-12-30）Access 连接面（AccessServer / LocalConnectionTable / SendQueue / 心跳 / 限流）

**交付物**

- `include/uvpp/signaling/access.h`（纳入 `uvpp/signaling.h` 伞头）、`src/signaling/access.cc`、
  `tests/unit/signaling/test_access.cc`（8 项）。
- `SendQueue`：`SendQueueLimits` 默认高水位 1000 条 / 2 MiB、硬水位 2000 条 / 4 MiB；`Push(frame,
  droppable)` 返回 `SendQueuePushResult`（`kAccepted` / `kAcceptedWithDrop` / `kDroppedNew` /
  `kRejected` + `dropped_oldest` / `slow_consumer` / `entered_slow_consumer`）。策略：先丢最旧可丢弃帧，
  仍超限则可丢弃新帧丢弃、关键帧在硬水位内入队并置慢消费、超硬水位拒绝；`slow_consumer` 回落到高水位
  一半以下才清除。
- `AccessConnection`：`id/transport/peer_endpoint/peer_name/peer_id/session_id/BindIdentity/
  last_activity_ms/open/send_queue_depth/send_queue_bytes/send_queue_stats/SendPacket/SendError/Close`；
  `SendPacket` 编码失败原样返回，队列丢新帧 `UV_EAGAIN`、超硬水位 `UV_ENOSPC`、已关闭 `UV_EPIPE`。
- `LocalConnectionTable`：`Add/Remove/Find/FindByPeer/count(transport)/Snapshot/Clear`；连接读循环退出
  （EOF/协议错/心跳超时/Close）即从表移除并更新统计。
- `AccessServer`：`Create(loop, AccessOptions, AccessPacketHandler)`、`Serve(token)`、
  `AcceptStream(transport, shared_ptr<Stream>)`、`Shutdown(grace)`、`Close()`、`tls_tcp_endpoint()`、
  `wss_endpoint()`、`serving()`、`connection_count()`、`connections()`、`stats()`、`options()`、`loop()`。
  TLS/TCP 用 `StreamServer::Listen` + `TlsStream` 握手（`UVPP_TLS=ON`）；WSS 用
  `http::Server::OnWebSocket` + `ws::Connection` + `WsStreamAdapter`（`UVPP_HTTP && UVPP_TRANSPORT_ADAPTERS`）；
  不可用构型请求对应监听返回 `UV_ENOTSUP`。
- 协议/心跳/限流：`AccessPacketHandler = std::function<Task<void>(shared_ptr<AccessConnection>,
  wire::Packet)>`；心跳请求在 Access 内直接回 `HeartbeatResponse`（带建议间隔秒数），其余包
  （未设 handler 计 `unhandled_packets`）交 handler；`CheckPacketVersion` 失败回
  `Error{kProtocolVersionUnsupported=1001}` 后 flush-close；每连接令牌桶（`rate_per_second=200`,
  `burst=400`，rate=0 关闭），超限回 `Error{kRateLimited=4001, retryable=true, retry_after_ms}`；
  `heartbeat_timeout` 默认 45s（0 关闭检查），扫描周期默认 `timeout/4` 夹 10ms..1s；
  `max_connections` 默认 1024（三传输共用，超限计 `over_capacity_rejected`）。
- `AccessStats`：接收/活跃/关闭、分传输计数（tls_tcp/quic/wss）、帧/字节 in/out、心跳（in/out/timeout）、
  protocol_errors/version_errors/rate_limited/unhandled_packets、队列丢弃/拒绝/慢消费/最大深度与字节、
  over_capacity_rejected/tls_handshake_failed/wss_upgrade_failed；全部原子读取。
- 测试 8 项：SendQueue 背压策略、字节硬水位拒绝超大关键帧、本地连接表生命周期与身份绑定、心跳应答+
  连接级限流、心跳超时关连接、心跳续约跨超时、版本不符先回 Error 再关闭、TLS/TCP + WSS + QUIC
  MockStream 三传输同 Loop/同表/同统计共存与 Shutdown。

**与 §14.2 裁决 / 任务书的偏差（以落地实现为准）**

- **QUIC 真实服务端监听未落地**：§14.8 决策点（msquic / picoquic / XQUIC / ngtcp2）尚未拍板，L2 先提供
  `AcceptStream(kQuic, stream)` 移交入口；测试用 `MockStream::CreatePair` 模拟 QUIC accepted stream，
  验证三传输共用同一连接表、Loop 与统计。后端选定后只需在监听层把 accepted stream 交给该入口。
- **WSS 复用既有栈**：通过 `http::Server::OnWebSocket` 完成升级/Origin/子协议校验，再转成普通
  `Stream` 交给统一 Access 生命周期；`wss_tls` 为空时允许明文 `ws://`（仅测试/内网），生产必须提供
  TLS 上下文。
- **`Shutdown()` 未实现 L7 DRAINING**：当前先关监听再关闭所有连接，返回 `StopReport{active_before,
  forced}`；`grace` 参数保留，MigrateNotify/排空留待 L7。
- **`Server::ServeStream` 一行未改**：Access 是独立新入口，L3 再与旧会话层汇合。

#### L3（v5.100.0，2026-12-30）Access 会话层（Handshake / Register / Heartbeat）

**交付物**

- `include/uvpp/signaling/access_session.h`（纳入 `uvpp/signaling.h` 伞头）、
  `src/signaling/access_session.cc`、`tests/unit/signaling/test_access_session.cc`（4 项）。
- `AccessSessionKeys::Session(session_id)` = `sig:session:{16 位小写 hex session_id}`；
  `AccessSessionRecord` 包含 peer_id/session_id/`token_hash`（SHA-256 hex）/issued_at_ms/expires_at_ms/
  revoked/tenant/app/device/platform/region/isp/观测对端地址。
- `AccessSessionStore` 异步端口 + `MemoryAccessSessionStore`（`Save/Load/Remove`，测试 `Get/Put/Contains`）。
- `AccessPeerAuthenticator::Authenticate(RegisterRequest, Header)` 返回
  `AccessAuthDecision{ok, peer_id, newly_allocated, error, message, retryable, retry_after_ms}`；
  `MemoryAccessPeerAuthenticator` 实现 credential SHA-256 校验、空 peer_id 分配、`RetirePeer`/
  `BanPeer`/`RateLimitPeer`。
- `AccessSessionOptions`：server_version（默认 uvpp 版本号整数）、heartbeat_interval=15s、
  heartbeat_timeout=45s、max_frame_bytes=1 MiB、supported_compressions、session_token_ttl=7d、
  session_token_renew_before=1d、register_idempotency_ttl=24h、
  max_register_idempotency_entries=4096、endpoint_list_version/endpoints/tenant_config、keys、可注入
  now_ms。
- `AccessSessionService`：`Create(loop, options, authenticator, store)`、`Handle(conn, packet)`、
  `Handler()`（可直接传给 `AccessServer::Create`）、`ForgetConnection`、`Connection` 快照、
  `stats()`；三阶段消息编码/解码复用 L1 wire。
- **Handshake**：校验 header 版本（1001）；`HandshakeRequest` 解码失败/已注册后再握手 → 1002 并
  flush-close；成功回 `HandshakeResponse{server_version, server_time_ms, heartbeat_interval_sec,
  heartbeat_timeout_sec, max_frame_bytes, 16B server_nonce, supported_compressions,
  session_challenge}`。
- **Register**：未握手先注册 → 1002 flush-close；`client_register_id` 非空且未过期命中幂等缓存 →
  回放原响应并绑定身份、计 `idempotent_registers`；`session_token` 非空 → 解析
  `<16 hex session_id>.<64 hex secret>`、按 `sig:session:*` 读记录、SHA-256 常量时间比对、检查
  revoked/expires/peer 一致性（2005/2006）；剩余 TTL ≤ renew_before 时轮换 token 并续期；否则用
  credential 调 authenticator（映射 2001/2002/2003/2004/4001 等错误码，成功签发新 session_id +
  token）；成功写会话记录、`BindIdentity(peer_id, session_id)`、回 `RegisterResponse` 并缓存幂等项。
  错误路径 2001–2006/4001 保留连接允许客户端换个凭证/ token 重试；1001/1002 为协议级错误
  flush-close。
- **Heartbeat**：`AccessOptions::local_heartbeat=false` 时由本层处理（默认 true 仍由 L2 内联应答）。
  未注册收到心跳 → 2005；解码失败 → 1002；成功记录 `last_seq`/`send_queue_depth`，回
  `HeartbeatResponse{server_time_ms, server_seq（连接内递增）, heartbeat_interval_sec}`。
- **统计**：`AccessSessionStats` 原子快照：handshakes/handshake_failures/registers/register_failures/
  idempotent_registers/token_renewals/sessions_issued/heartbeats/malformed 与 9 类错误码分项计数。
- **测试 4 项**：三阶段全流程（响应字段、身份绑定、`sig:session:*` 键与只存 SHA-256、两次心跳
  server_seq=1/2）；重复 register 幂等 + token 轮换（旧 token 2005、新 token 可用）；篡改/畸形 token
  2005、过期 2006、credential 重新注册；9 个错误码路径 1001/1002/2001/2002/2003/2004/2005/2006/4001
  全部命中并核对 retryable/retry_after_ms。默认构型 1318 tests、vendored Protobuf 构型 1353 tests 全绿。

**与 §14.2 裁决 / 任务书的偏差（以落地实现为准）**

- **会话存储先用内存实现**：`sig:session:*` 的键名、记录结构、SHA-256 存储口径已在
  `AccessSessionKeys`/`AccessSessionRecord` 固定；Redis 实现等 PCDN Redis store 接线时按同一端口
  补上（L3 不引入 Redis 条件编译）。
- **长期 credential 鉴权走端口**：默认 `MemoryAccessPeerAuthenticator` 做进程内 peer 台账；生产接入
  业务/Auth 服务实现 `AccessPeerAuthenticator`。RegisterRequest 里的 `credential` 由端口解释（不
  规定 JWT/签名格式）。
- **Reachability 映射**：新 wire 的 Handshake/Register 不携带旧协议 `Reachability` 的本地/公网地址
  字段，L3 把 `AccessConnection` 观察到的对端地址写入 `AccessSessionRecord::observed_endpoint` /
  `observed_name`；完整端点上报与打洞配套在后续接入层补齐。
- **心跳仍可选由 L2 内联**：默认 `AccessOptions::local_heartbeat=true` 保持 L2 行为与旧测试；
  使用 `AccessSessionService` 时设 false 以走本层 `HeartbeatResponse`（集成用例已这样接）。
- **端点列表仍为静态配置**：`RegisterResponse.endpoints/endpoint_list_version` 暂取
  `AccessSessionOptions` 静态值，L4 EndpointList 服务落地后改为动态来源。
- **幂等缓存含原响应**：为原样回放 `session_token`，幂等缓存（TTL 24h、容量 4096）在内存中保存
  `RegisterResponse`；会话权威记录 `sig:session:*` 仍只存 token SHA-256。后续可改为按会话重新签发
  或加密缓存。

**L4 落地记录（v5.102.0）**

- `registry::NodeInfo` 增加 `isp` / `transport_mask` / `weight` / `list_version`：`ValidateNodeInfo` 校验
  isp ≤64 且可打印 ASCII、掩码非 0 且只含 `kTransportFlagTlsTcp/Quic/Wss`、weight 1..10000；行式
  `EncodeRecord/DecodeRecord` 与 `proto/uvpp/v1/registry.proto`（13–16）同步，旧数据缺字段补默认值
  （TLS/TCP、weight 100、list_version 0），`proto/lock/registry.lock` 已刷新。传输位掩码常量定义在
  `include/uvpp/transport/endpoint.h`，registry 与 signaling 共用，不新增模块依赖。
- 新增 `include/uvpp/signaling/endpoint_list.h` + `src/signaling/endpoint_list.cc`：
  `EndpointList` 按 region/isp 分组（组内 node_id 排序），`Endpoints/AllEndpoints` 展开
  `wire::Endpoint`，`Select(region, isp, random, transport_mask)` 按 weight 加权选择；
  `EndpointListKeys::Endpoints(region)` 给出 `sig:endpoints:{region}`。
- 签名：`SignEndpointList` / `VerifyEndpointListSignature` 用 core::hash 的 SHA-256 拼 RFC 2104
  HMAC-SHA256（不依赖 OpenSSL），覆盖 version + 分组/记录规范字节；64 位小写 hex，校验常量时间。
- `EndpointListPublisher`：`Publish(entries)` 只收 `kReady`，DRAINING/OFFLINE 摘除；内容不变时
  version 不递增、不回调、不生成 ConfigPush；内容变化 version+1、重签并生成
  `wire::ConfigPush{endpoint_list_version, endpoints, heartbeat_interval_sec, tenant_config}`，
  同步触发 `OnChange` 回调；`ConfigPushFor(known_version)` 只对版本落后的客户端返回推送。
- 退出条件验证：版本单调（1→2，重复发布不变）、签名校验（错 key/篡改 version/weight 失败）、
  DRAINING 不进新列表（含最后一个节点排空为空列表）、加权分布（300:100 在 4000 次抽样中精确
  3000:1000）全部通过；新增 7 项测试（`test_endpoint_list.cc` 5 项 + `test_node_info.cc` 2 项）。
- 偏差/后续：`EndpointListEntry` 由应用层从 `registry::NodeInfo` 投影（signaling 层不依赖 registry，
  保持模块边界）；`AccessSessionOptions` 的静态 endpoints 字段本批未强制替换为动态 Publisher，
  后续接入面集成批次再把 Publisher 快照/ConfigPush 接到 RegisterResponse 与在线连接推送；HMAC
  key 轮换暂未做（单 key，后续可加 previous key）。
- 测试：默认构型（TLS=ON、PROTOBUF=OFF）1325 tests / 0 failed；vendored Protobuf 构型
  （TLS=OFF、INTEGRATIONS=ON）1360 tests / 0 failed。

**L5 落地记录（v5.104.0）**

- `RacePolicy` 扩展 L5 策略字段：`handshake_timeout=3s`、`register_timeout=5s`、
  `race_collect_window=50ms`、`max_race_candidates=4`、熔断阈值 5 次/30 s/半开冷却 30 s、
  好马连续 3 次 P95 低于冠军 80%、P95 样本窗口 16。
- 新增 `include/uvpp/signaling/signaling_race.h` + `src/signaling/signaling_race.cc`：
  `RaceCandidate`（candidate_id/endpoint/transport/priority，稳定键
  `SignalingRaceCandidateKey` 为 endpoint 元组+transport）、`RaceMetrics`
  (`t1_ms/t2_ms/t3_ms/race_ms/total_ms`)、`RaceAttempt`、`RaceResult`、
  `RaceProbeOutcome/Result`、`CircuitBreaker`、`RaceClient`、
  `RaceStats`；默认 Handshake/Register 走 L1 wire 编解码，也可注入
  `RaceHandshakeFn`/`RaceRegisterFn`。
- 两阶段竞速：候选并发执行 `t1` 传输建连（QUIC/TLS-TCP，独立 `connect_timeout`）与 `t2`
  Handshake（独立 `handshake_timeout`），只按 `race_ms=t1+t2` 升序排名（同分按 priority、
  candidate_id）；首个成功后在 `race_collect_window` 内继续收集已完成候选作为回退池；在途败者
  取消并关闭流。`max_race_candidates` 截断按 priority/candidate_id 择优；拒绝空/重复 ID、空端点、
  `kTlsWs`（浏览器专用）。
- 冠军注册：仅排名第一候选发 RegisterRequest（`t3_ms`/`total_ms` 独立记录，不参与排名），
  其余已完成 Handshake 的败者不 Register；冠军 Register 失败（含服务端 Error 映射、超时、取消）
  关闭后按 `race_ms` 顺序切到下一个已 Handshake 候选；全部失败关闭全部流返回最后错误；调用方
  取消关闭所有已收集流返回 `UV_ECANCELED`。
- 熔断：`CircuitBreaker` 按稳定 endpoint+transport 键维护滑动窗口失败计数，默认 5 次/
  30 s；Open 后冷却 `half_open_after` 只放行一个半开探测，探测成功回 Closed、失败重新 Open；
  熔断跳过候选记录 `kCircuitOpen`/`UV_EAGAIN` 与 `circuit_open_rejects`/`circuit_half_open_probes`/
  `circuit_opens` 统计。Dial/Handshake/Register 失败都会计入候选熔断。
- 好马探测：`ProbeGoodHorse` 复制两阶段竞速但关闭所有探测流且从不调用 Register；滚动 P95
  （nearest-rank，默认窗口 16）连续 `good_horse_consecutive_wins` 次低于当前冠军 P95 的
  `good_horse_improvement_ratio` 后置 `should_switch` 并更新 `preferred_candidate_key()`，
  不打断当前冠军连接；变慢则清零连续计数。
- 退出条件验证：`test_signaling_race.cc` 6 项全绿——`ranks_t1_plus_t2_champion_only_registers`
  （3 候选 t1/t2 不同，验证仅冠军 Register、race_ms=t1+t2、败者流关闭）、
  `champion_register_failure_falls_back_in_race_order`（冠军失败按 race_ms 顺序回退、全失败关流）、
  `circuit_open_skips_candidate_and_half_open_recovers`、`circuit_breaker_threshold_window_half_open`、
  `good_horse_probe_never_registers_and_switches_after_three`、`create_and_candidate_validation`。
- 偏差/后续：本批默认 QUIC 传输仍受 §14.8 服务端后端选型影响（默认 dialers.quic 返回
  `UV_ENOTSUP`），竞速逻辑本身与传输无关；好马探测结果仅记录 `preferred_candidate_key`，下一轮
  Connect 的候选排序/亲和加权与重连触发留给后续接入面集成；熔断与质量样本为进程内状态，跨进程
  共享留给监控/注册面。
- 测试：默认构型（TLS=ON、PROTOBUF=OFF）1332 tests / 0 failed；vendored Protobuf 构型
  （TLS=OFF、INTEGRATIONS=ON）1367 tests / 0 failed。

**L6 落地记录（v5.108.0）**

- 新增 `include/uvpp/signaling/push_delivery.h` + `src/signaling/push_delivery.cc`，纳入
  `uvpp/signaling.h` 伞头；CMake 加入 `UVPP_SIGNALING_SOURCES`、测试加入基础清单与
  `if(UVPP_REDIS)` 清单；`check_layers.py` signaling 模块登记 `push_delivery`。
- 目标与聚合：`PushRequest`（tenant/app/target/target_id/push_id/tenant_packet/seq/expire_at_ms/
  ack_required/droppable）支持 `kPeer` 与 `kRoom`；`kTag`/`kBroadcast` 预留回 `UV_ENOTSUP`。
  房间成员经 `PushRoomMemberProvider` 取集合、去重保序，再经 `PushRouteResolver::ResolveBatch`
  一次批量查路由（`MemoryPushRouteResolver`；Redis `RedisPushRouteResolver` 使用 256 个一块的
  `MGET sig:route:{peer}`），在线 peer 按 `node_id` 聚合，按 `max_batch_deliveries=32` /
  `max_batch_bytes=512 KiB` 切批后交给 `PushNodeTransport`。离线 peer 计 `offline_targets`。
- 断流兜底：`PushNodeTransport::Connected` 为 false 或 `Send` 失败时，批次逐条写
  `PushFallbackStore`（`sig:deliver:{node_id}`）；`PushCoordinator::ReplayFallback` 先 Peek 再按批
  Send，成功后按 entry id Remove，失败保留并返回错误（未连接 `UV_ENOTCONN`）。内存实现严格
  上限 200 丢最旧；Redis `RedisPushFallbackStore` 使用 `XADD key MAXLEN 200 * payload <bytes>` +
  `PEXPIRE 900000` + `XRANGE key - + COUNT n` + `XDEL key id...` + `DEL`，坏条目跳过。
- ACK 账本：`PushAckLedger` 以 `(peer_id, push_id)` 为键（容量 4096、默认超时 5 s），
  `CollectDue(now)` 到期条目 attempts+1 并延长 deadline；`PushCoordinator::RetryUnacked` 用同
  push_id/同消息体重发，断流时同样落兜底；`HandleAck`/`HandleAckPacket`（`Ack.request_id`）
  首次清除账本，重复 ACK 幂等并计 `duplicate_acks`；超过 `deliver.expire_at_ms` 的条目停止重投。
- 背压/丢弃接线：`LocalPushDispatcher` 在 Access loop 线程按 `LocalConnectionTable::FindByPeer`
  找连接，编码 `kPushDeliver` 包调 `AccessConnection::SendPacket(packet, droppable)`，直接复用
  L2 SendQueue 高水位丢旧可丢弃/丢新/硬水位拒绝与慢消费策略；输出 accepted、dropped_new
  （`UV_EAGAIN`）、dropped_oldest（队列丢旧可丢弃差值）、rejected（`UV_ENOSPC`）、not_online
  （`UV_EPIPE`/无连接）、malformed、draining_rejected；DRAINING 状态拒绝新推送。
- 测试结果：默认构型（TLS=ON、PROTOBUF=OFF、REDIS=OFF）1338 tests / 0 failed；Redis 构型（Release、PROTOBUF=OFF、REDIS=ON）1399 tests / 0 failed；vendored Protobuf 构型（Release、TLS=OFF、INTEGRATIONS=ON）1373 tests / 0 failed；`check_layers.py` 仅既有基线 `include/uvpp/transport/quic.h`，`check_include_guards.py` 282 headers OK，`check_proto_frozen.py` 10 schema OK。
- 附带修复：`UVPP_REDIS=ON` 且 `UVPP_WIRE_PROTOBUF=OFF` 时 `heat_redis_staging.cc` 因 `kShardMetaProtoField` 被条件编译包裹且误写为 `resource::` 命名空间而编不过；现将其定义无条件置于 `include/uvpp/pcdn/resource/heat_wire_proto.h`（含 `<string_view>`）并让 Redis 版无条件 include 与引用。
- 退出条件验证：OFF 构型 `test_push_delivery.cc` 6 项全绿（单点字段/校验、房间批量路由+按 node
  聚合+按 peer ACK、断流兜底与重连批量重放、ACK 超时同 push_id 重投+重复 ACK 幂等、内存兜底
  上限/删除、LocalPushDispatcher 背压与 DRAINING）；Redis 构型 `test_push_delivery_redis.cc`
  3 项全绿（MGET 批量路由+nil 离线+错误 UV_EIO、Stream MAXLEN/TTL/XRANGE/XDEL/Clear、Coordinator
  经 Redis 路由与兜底断流重放端到端）。
- 偏差/后续：P0 内部节点流仍是 `PushNodeTransport` 抽象端口（测试用内存替身），P1 再接
  gRPC/内部 RPC；房间成员来源当前为端口+内存实现（业务侧接入房间成员集合 Redis 介质由租户层
  注入）；同房间并发请求的严格房间级串行化与 `last_seq` 缺口补拉按 §14.5 归入 L8；P0 重投由
  调用方/定时器显式调用 `RetryUnacked(now_ms)`，loop 定时器接线留待 L7/L9 集成；`sig:conn:*`
  与 `sig:session:*` 的 Redis 介质仍按 L3/L7 决议逐步接入。

**L7 落地记录（v6.4.0）**

- 新增 `include/uvpp/signaling/access_drain.h` + `src/signaling/access_drain.cc`，纳入
  `uvpp/signaling.h` 伞头；CMake 加入 `UVPP_SIGNALING_SOURCES`、测试加入基础清单；
  `check_layers.py` signaling 模块登记 `access_drain`。
- 状态机：`AccessLifecycle` 的 `REGISTERED → ACTIVE → DRAINING → EMPTY → STOPPED` 是严格迁移，
  同状态幂等，跨状态（尤其 `DRAINING → STOPPED`）拒绝并计 `illegal_transitions`；`REGISTERED →
  DRAINING` 允许（还没 ACTIVE 就 SIGTERM）；`Restart()` 支持升级后重新注册回 REGISTERED→ACTIVE。
- `MigrateNotify` 下发：`AccessDrainOptions{reason, delay_min_ms, delay_max_ms, deadline_ms /
  deadline_after, preferred_endpoints / endpoint_provider, endpoint_list_version, on_deregister,
  ack_ledger, route_reconciler, close_after_flush, force_close_on_deadline,
  discard_unacked_on_deadline, stop_after_empty, random_seed, random_between}`；
  `MakeMigrateNotify()` 组装消息，`AccessDrainer::Drain()` 为每条在线连接在闭区间内独立取随机
  延迟并 `SendPacket(kMigrateNotify)`，默认 `CloseAfterFlush()` 保证已在队列里的帧先写出。
- 排空判定：`EvaluateDrainConditions()` / `AccessDrainConditions` 采「连接数、发送队列条数与
  字节数、L6 `PushAckLedger` 未 ACK 条数、`AccessRouteReconciler` 对账残留」五项，**全部为 0**
  才 `satisfied()`；对账返回错误时不把残留当 0（计 `route_reconcile_failed` 并保持 DRAINING）。
- deadline 强关：超时按 `force_close_on_deadline` 逐条 `Close()`，随后等连接表退场（≤ 2 s）再
  重取残留；`discard_unacked_on_deadline` 放弃未 ACK 并计 `unacked_discarded`；路由残留仍阻止
  EMPTY，报告写 `timed_out` / `remaining` / `forced_closed` / `waited_ms` / `delays_ms`。
- SIGTERM 接线：`InstallShutdownSignals(loop, handler, include_sigint)` 用 oneshot `Signal` 接
  SIGTERM/SIGINT；`AccessShutdownSignals::Stop()` 摘监听。部署层在 handler 里起一次 `Drain`
  并在完成后退出进程（L9 的 uvppd 直接复用）。
- 退出条件验证：`test_access_drain.cc` 7 项全绿——状态机合法/非法与重启、`MigrateNotify` 字段与
  6 条连接的随机延迟闭区间、四条件逐条不足都不 EMPTY（清账后才 EMPTY）、对账错误阻止 EMPTY、
  deadline 强关 3 条连接并放弃 2 条未 ACK 后 EMPTY/STOPPED、重启后重新接客回 ACTIVE、SIGTERM
  单次投递。
- 偏差/后续：P0 路由对账是注入端口（`AccessRouteReconciler`），Redis 侧 `sig:conn:{client}` 的
  CAS 删除与 `sig:route` 对账实现归 L8（本文 §14.4 的 `sig:conn`）；「排空期新连接零接入」靠
  L4 `EndpointList` 摘除 + LB 健康检查，本层只负责摘注册回调；S6 `ClusterDrainer` 仍是会话内核
  视角，P1 物理拆分 Signaling 后与本层串联（先排 Access 连接、再排会话）。
- 测试结果（6.0.0 重构后重跑）：默认构型（TLS=ON、PROTOBUF=OFF、REDIS=OFF）1323 tests / 0 failed；
  Redis 构型（Release、PROTOBUF=OFF、REDIS=ON）1410 tests / 0 failed；vendored Protobuf 构型
  （Release、TLS=OFF、INTEGRATIONS=ON）1384 tests / 0 failed。附带修复：6.0.0 把 `TlsOptions` 归位后，
  `src/store/redis/redis_connection.cc` 里未限定的 `TlsOptions` 解析成 `store::redis::TlsOptions`
  导致 Redis 构型编不过，已改为全限定 `uvpp::TlsOptions`。`check_layers.py` 仅既有基线
  `include/uvpp/transport/quic.h`，`check_include_guards.py` 283 headers OK，
  `check_proto_frozen.py` 10 schema OK。

**L8 落地记录（v6.7.0）**

- 交付：`include/uvpp/signaling/reliability.h`、`include/uvpp/signaling/guard.h`、
  `src/signaling/reliability.cc`、`src/signaling/guard.cc`、
  `tests/unit/signaling/test_signaling_guard.cc`（19 项）；两个头文件都进 `uvpp/signaling.h` 伞头，
  `check_layers.py` 的 signaling 模块清单加入 `reliability` / `guard`，CMake 走
  `cmake/modules/signaling.cmake` 单一来源。
- **`sig:processed` 幂等（24 h）**：`MemoryIdempotencyStore` 三态（`kNew` / `kDuplicate` /
  `kInFlight`）。`Begin()` 占位、`Commit()` 落结果、`Abort()` 释放；占位默认 30 s 失效（请求被
  杀也能重试）；`max_entries` 满时淘汰最早过期项。键名 `sig:processed:{client_msg_id}`。
- **`last_seq` 缺口 / `resync_required`**：`SeqWindow` 每作用域维护期望序号 + 窗口内已收集合。
  `seq == expected` 正常交付；窗口内重复 → `kDuplicate`；`expected < seq <= expected + window` →
  `kGap` 并给出 `missing_from/missing_count` 供上层补拉；早于窗口下沿、或超前超过窗口 → 置
  resync 标志并持续拒绝（即使后续序号正确），直到 `ResetScope(next_seq)`。
- **三档限流**：`ThreeTierRateLimiter` 令牌桶，顺序固定「服务端 → 连接 → 租户」——前档被拒不扣
  后档，避免级联扣减；被拒回 `RateDecision{allowed=false, tier, retry_after_ms, code=RATE_LIMITED}`，
  `retry_after_ms = ceil(缺口 / 补充速率)`（最小 1 ms）。空 key 表示该档不跟踪（`AllowServer()`
  只跑服务端档）；连接/租户桶键表超上限按最久未用淘汰。
- **nonce 防重放（±5 min）**：`NonceReplayGuard::CheckAt()` 先按请求时间戳与本地时钟的偏差判
  `kExpired`，再按 `kReplay` / `kFresh` 登记，`kReplay` 给出剩余 TTL 作为 `retry_after_ms`；
  空串或长度越界 → `kInvalid`。
- **日志脱敏 / `trace_id`**：`LogRedactor` 加盐 FNV-1a 64 哈希出 `peer#<16 hex>` / `sess#<16 hex>`；
  `PacketSummary` 只打 `type/bytes/tenant/trace_id`，`TenantPacketSummary` 打
  `tenant/type/seq/bytes/msg(哈希)`，两者都不含 payload；`TraceIds` 提供 `New/Parse/Format/ToTraceparent/Ensure`，
  `Parse` 兼容 `<trace>/<span>`、`<trace>,<span>` 与 W3C `traceparent`。
- **组合准入**：`SignalingGuard::AdmitRegister()` 先限流后 nonce（重放请求不会先打满桶），
  `OnTenantPacket()` 先幂等后序号：重复回放上次结果、缺口不执行业务等补拉、窗口外回
  `kSessionInvalid` 要求 resync；`CompleteTenantPacket()` / `FailTenantPacket()` / `ResyncScope()`
  收尾。
- 口径与后续：`sig:processed` / `sig:nonce` 本批只落内存实现，Redis 写路径与 `sig:conn` CAS 踢线
  一并在 L9（`apps/uvppd` 接线）落地；`SignalingGuard` 目前是可选门面，`AccessSession` /
  `SignalingService` 的强制接线也在 L9 做，避免本批改动既有连接状态机。
- 测试结果（6.6.0 三树全量）：默认构型（TLS=ON、PROTOBUF=OFF、REDIS=OFF）1351 tests / 0 failed
  （其中 `test_signaling_guard` 26/26）；Redis 构型（Release、REDIS=ON）1438 tests / 0 failed；
  vendored Protobuf 构型（Release、TLS=OFF、INTEGRATIONS=ON）1412 tests / 0 failed。
  `check_layers.py` 0 新增违规、`check_include_guards.py` 300 headers OK、`check_proto_frozen.py`
  10 schema OK。构建提示：本机 4 GB 内存下 `-j3` 会 `cc1plus: Killed`，重编三树统一用 `-j2`。

**L9 第一片落地记录（v7.3.0）**

- 交付：`include/uvpp/signaling/uvppd_daemon.h`、`src/signaling/uvppd_daemon.cc`、
  `tests/unit/signaling/test_uvppd_daemon.cc`（5 项）；头文件进 `uvpp/signaling.h` 伞头，
  `check_layers.py` 的 signaling 模块清单加入 `uvppd_daemon`，源文件由
  `cmake/modules/signaling.cmake` 单一来源纳入。
- **装配**：`UvppdDaemon::Create(loop, options, authenticator, store)` 内部顺序为
  `AccessLifecycle` → `SignalingGuard`（`unique_ptr` 成员，因 guard 含 `unique_ptr` 不可赋值）→
  `AccessSessionService` → `AccessServer`；`AccessOptions::local_heartbeat=false`，心跳交给 L3 会话层，
  避免 Access 与 Session 双重心跳应答。监听：`tls_tcp_bind` + `wss_bind` 可单独或同时开；
  都为空时只跑状态机，供单测「空载」路径。
- **逐帧准入**：`HandlePacket` 在交给会话层前调 `SignalingGuard::OnTenantPacket(conn_key, tenant_id,
  header, now_ms)`，`conn_key = "c" + connection_id`；被拒回 `wire::Error{kRateLimited,
  retryable=true, retry_after_ms}`（`SendPacket(reply, droppable=true)` 不占关键帧配额），
  不推进会话状态，并分别计 `rate_limited`、`guard_server_limited`、`guard_tenant_limited`；
  `trace_id` 为空时 `TraceIds::New(now_ms ^ connection_id)` 补齐。今后接 `sig:conn` CAS 踢线时，
  同一处扩展即可。
- **排空**：`Stop(reason)` 幂等（`stopping_` 原子，二次调用回 `UV_EALREADY`）：置
  `drain.reason = reason`、`drain.stop_after_empty = true`，`co_await AccessDrainer::Drain(...)`
  → `signals_.Stop()` → `co_await access_->Shutdown(shutdown_grace)`；`InstallSignalHandlers()`
  把 SIGTERM/SIGINT 转成 `Stop("sigterm")`。健康检查按 `AccessPhase` 映射
  `starting/ok/draining/stopped`。
- **观测**：`health()` 走 `AccessServer::stats()` 的原子快照，可跨线程读；`MetricsText()` 手写
  Prometheus 文本，不引 prometheus-cpp；`uvppd_up` 只在本进程 serving 时为 1，`uvppd_access_phase_info`
  带 `phase` 与 `node` 标签，负载均衡与告警都可直接消费。
- **后续切片**：`apps/uvppd` 可执行文件 + 命令行/配置文件、Redis 版 `sig:session` / `sig:processed` /
  `sig:nonce` / `sig:conn` 写路径、`deploy/compose`、整链压测与 SLO，按 §14 L9 / §S8 顺序继续。

**L9 第二片落地记录（v7.8.0）**

- 交付：`apps/uvppd/main.cc`、`apps/CMakeLists.txt`、顶层 `UVPP_BUILD_APPS`（默认 `_uvpp_default_tools`，
  交叉编译时不构建，与 examples 同口径）。可执行文件 `uvppd`，`install(... RUNTIME DESTINATION bin)`。
- **启动顺序**：解析参数（先读 `--config`，命令行覆盖）→ 读证书 → `TlsContext::Create({role=kServer,
  alpn={uvpp-signal/1}})` → `UvppdDaemon::Create` → 绑定信令监听与运维监听 → `daemon->Start()` →
  `InstallSignalHandlers()` → 两个 accept 协程 → `loop->Run()`。
- **为什么 app 只做装配**：所有护栏、排空、指标都在 `UvppdDaemon` 里，app 只负责「把证书、地址、
  信号交给它」。这样单测不需要进程、进程不需要重复实现状态机。
- **`/readyz` 与 `/healthz` 的分工**：`/healthz` 只要进程没到 `stopped` 就 200（给 systemd/k8s liveness），
  `/readyz` 只在 `serving` 时 200（给 LB readiness），排空期自然摘流。
- **踩到的坑**：`AccessPhaseName()` 返回 `std::string_view`，直接塞进 `snprintf("%s")` 是未定义行为，
  本机表现为 `/healthz` 立刻段错误；改成先构造 `std::string` 再传 `c_str()`。这类「view 进 varargs」
  在项目里应当用 `%.*s` 或先转 string，评审时值得统一扫一遍。
- **下一片**：WSS 前端（浏览器端）、`apps/uvppd` 的 Redis 会话/幂等/nonce 写路径、`deploy/compose`、
  整链压测与 SLO。

**L9 第三片落地记录（v7.9.0）**

- 交付：`apps/uvppd/main.cc` 增加 WSS 前端（`--wss-listen` / `--wss-path`，默认 `/ws`）、
  `tests/unit/signaling/test_uvppd_daemon.cc` 增第 6 项（`accept_stream_wss_transport_answers_heartbeat`）。
- **接线**：`http::Server::Listen(loop, bind, ServerOptions{.tls = 信令用 TlsContext})`
  + `OnWebSocket(path, handler)`；handler 里 `WsStreamAdapter::Create(socket)` 后
  `co_await daemon->AcceptStream(TransportType::kWss, adapter)`。WSS 与 TLS/TCP 共用同一
  `TlsContext`、同一 `UvppdDaemon`、同一套护栏与排空，不再有第二条准入路径。
- **子协议**：`ServerOptions::websocket_options.subprotocols = {"uvpp-signal"}`。浏览器端
  `new WebSocket(url, "uvpp-signal")` 在 101 不回显子协议时直接判失败（页面侧看不到任何帧），
  所以回显不是可选项。`Server:` 头固定 `uvppd/<UVPP_VERSION_STRING>`。
- **分帧**：`TransportType::kWss` 走 `FrameDecoder(kWss)`，一条 WebSocket 消息承载一个帧，
  不加长度前缀；`hello`→`register`→`tenant message` 三阶段与 TLS/TCP 面完全一致。
- **观察到的语义**：未注册就发心跳，L3 回 `kError{kSessionInvalid}`（`"heartbeat before register"`），
  这正是「帧已进到会话层」的证据；单测据此断言，而不是断言心跳成功。
- **已知边界**：`OnWebSocket` handler 在 101 之后才被调用，无法再回 4xx 拒绝 `Origin` /
  子协议；严格校验只能走 `signaling::WssGateway`（只接 `signaling::Server`，与 `UvppdDaemon`
  的 `AccessServer` 装配不兼容）。因此 WSS 面准入全靠帧内凭证（HELLO 签名 + 会话 token + guard），
  `Origin` 白名单交反代/WAF。
- **实测**：见 CHANGELOG 7.9.0（curl 101 + 回显子协议；`websockets` 15.0.1 客户端握手成功并
  容忍垃圾帧后崩溃；`SIGTERM` 干净退出）。
- **下一片**：`apps/uvppd` 的 Redis 版 `sig:session` / `sig:processed` / `sig:nonce` / `sig:conn`
  写路径、`deploy/compose`、整链压测与 SLO。

**L9 第四片落地记录（v7.11.0）**

- 交付：`include/uvpp/signaling/redis_media.h`、`src/signaling/redis_media.cc`、
  `tests/unit/signaling/test_signaling_redis_media.cc`（4 项）；源文件由
  `cmake/modules/signaling.cmake` 的 `UVPP_SIGNALING_REDIS_SOURCES` 单一来源纳入，
  `CMakeLists.txt` 在 `if(UVPP_REDIS)` 内 `target_sources`，`check_layers.py` 的
  signaling 模块清单加 `redis_media`，伞头 `uvpp/signaling.h` 末尾追加。
- **命令形状**：`EVAL <script> 1 <key> <args...>`，脚本三段（会话写入 / 连接接管 / 连接续期与释放）
  全部内联，不预载 SHA（命令体量小，省掉 `SCRIPT LOAD` 与 `NOSCRIPT` 重试）。
- **键与 Cluster**：`sig:session:{16 hex}`、`sig:conn:{16 hex client}`；hex 本身就是 hash tag，
  `sig:conn` 与未来 `sig:route` 天然同槽（§14.4 的硬约束）。
- **`ENOENT` vs `EIO`**：`HGETALL` 空数组 = 键不存在；键存在但缺 `session_id` / 字段类型不对 = 坏值。
  前者让客户端重注册，后者必须让上层看见（重试无用）。
- **接管语义**：`Claim` 返回值带前主三元组；前主 == 自己（同一连接重复认领）不算接管，
  否则每次重连都会误发 `KickNotify`。`ReleaseIfOwner` 与 `Touch` 都是「owner 仍是自己才动手」。
- **测试**：`UVPP_REDIS=ON` 树 1454 tests / 0 failed（本批 +4）；默认树 1363 / 0（该用例不编译）。
  `check_layers` 0 新增、`check_include_guards` 308 头 OK、`check_public_api_style` 0 新增。
- **下一片（已完成，见第五片）**：`apps/uvppd` 的 `--redis-url` 建连与三处接线（注册 `Claim` →
  接管发 `KickNotify`、心跳 `Touch`、断开 `ReleaseIfOwner`），以及 `deploy/compose`、整链压测与 SLO。

**L9 第五片落地记录（v7.13.0）**

- 交付：`signaling/access.h` 的 `AccessOptions::on_closed`、`redis_media.h/.cc` 的
  `SignalingMediaKeys::ClientIdForPeer` / `ConnForPeer` 与 `ConnLease`（+`ConnLeaseOptions`）、
  `uvppd_daemon.h/.cc` 的 `UvppdOptions::conns` 与 claim/touch/release/kick 接线、
  `apps/uvppd` 的 `--redis-url`、`tests/unit/signaling/test_signaling_redis_media.cc` 新增 2 项。
- **身份从哪来**：`sig:conn` 的键要「客户端身份」，但库层只有 `AccessAuthDecision::peer_id`
  （`ClientId` 属应用层，见 §14.4）。本片用 `SHA-256(peer_id)` 前 8 字节派生 16 hex 作为
  `ClientId`，同一 peer 在所有节点上都映射到同一键，接管判定才成立；后续若应用层开始下发
  `ClientId`，只需把 `ConnLease` 的入参换成真实 `ClientId`，键与脚本不动。
- **退出信号必须由接入层给**：只靠 `sig:conn` 的 45 s TTL 回收，同一 peer 在 TTL 内重连会被
  判成「接管自己」（`previous_node == self` 分支），既不发踢线也不计接管，路由却已过期。
  因此 `AccessOptions::on_closed` 在连接退出路径同步回调一次，daemon 里再 `Spawn` 释放。
- **只踢本节点**：`KickConnection` 走本地连接表 `Find(id)`；`previous_node` 不是自己时只记
  `uvppd_conn_takeovers` 计数，不跨节点通知（跨节点需要节点间通道，见 §14.4 的 `sig:route`）。
  这条边界写进 DESIGN，避免误以为「接管即全集群立刻踢线」。
- **失败可观测**：`touch_misses`（心跳发现路由已被接管）与 `release_skipped`（旧连接断开时
  路由已易主）都进 `/metrics`——这两个数持续非零说明接管在频繁发生，是客户端重连风暴的前兆。
- **测试**：`UVPP_REDIS=ON` 树 1456 tests / 0 failed（本批 +2）；默认树 1363 / 0。
  `check_layers` 0 新增、`check_include_guards` 0 新增、`check_public_api_style` 0 新增。
- **下一片（异步幂等端口已完成，见第六片）**：跨节点踢线通道、`deploy/compose` 与整链压测。

**L9 第六片落地记录（v7.15.0）**

- 交付：`include/uvpp/signaling/redis_media.h` 的 `AsyncIdempotencyStore` /
  `RedisIdempotencyStore` / `RedisReliabilityOptions` / 四个 `Plan*` 纯函数，
  `src/signaling/redis_media.cc` 的四段实现，`test_signaling_redis_media.cc` 新增 2 项。
- **为什么不实现 `IdempotencyStore`**：那个接口是同步的，`Begin()` 会阻塞调用线程等 Redis 往返。
  在 loop 线程上这等于整机卡住，比"没有 Redis 幂等"更糟。所以另开协程端口，
  语义照抄（`kNew`/`kInFlight`/`kDuplicate`、`retry_after_ms`），签名改成 `Task<Result<…>>`。
- **三个动作各自一条命令**：`Begin` 用 `EVAL`（读 state → 占位/回放，单脚本原子），
  `Commit` 用 `EVAL`（写 state+result+TTL），`Abort` 用 `EVAL DEL`，nonce 用 `SET NX PX`。
  没有 `SETNX`+`EXPIRE` 两段式——中间态一旦出现就是"永久占位"，与 §14.4 的 TTL 要求冲突。
- **`kInFlight` 的退避**：返回 `in_flight_ttl/2`（默认 15 s）作为 `retry_after_ms`，让客户端
  在同一 `client_msg_id` 上等一会儿重试，而不是立刻撞第二次。
- **边界的诚实说明**：`SignalingGuard` 的租户消息路径仍是同步 `IdempotencyStore&`，
  本片**没有**把它换成 Redis 版。硬接的结果是"看着接了 Redis、实际还在同步阻塞"，
  不如把端口留在这里，下一片再把 guard 的调用点改成协程。
- **测试**：`UVPP_REDIS=ON` 树 1458 tests / 0 failed（本批 +2）；默认树 1363 / 0。
  `check_layers`/`check_include_guards`/`check_public_api_style` 0 新增。
- **下一片（已落地，见第七片）**：跨节点踢线通道、`deploy/compose` 与整链压测。

**L9 第七片落地记录（v7.16.3）**

- 交付：`include/uvpp/signaling/guard_async.h`、`src/signaling/guard_async.cc`（进
  `UVPP_SIGNALING_REDIS_SOURCES`）、`SignalingGuard::ObserveTenantSeq`、
  `tests/unit/signaling/test_signaling_guard_async.cc`（4 项）。
- **只协程化有 IO 的一段**：限流 / nonce / 序号窗口都是纯内存判定（微秒级），没有理由进协程。
  `SignalingGuardAsync` 因此是适配器而不是 `SignalingGuard` 的替代品：幂等 `Begin()` 走异步端口，
  序号判定仍然调 guard。这样"只做限流"的调用方不需要知道协程存在。
- **判定只有一份**：`ObserveTenantSeq()` 从原 `OnTenantPacket` 里提出来，同步路径改为调它，
  协程路径也调它。`kInOrder`/`kDuplicate`/`kGap`/`kResyncRequired`/`kInvalid` 五种结论
  与 `error` 字段的填法因此不会在两条路上分叉——这是本轮最容易写错的地方，用"抽函数"消掉。
- **fail-closed 是刻意的**：异步幂等的任何失败都回 `Result` 错误，绝不当"新消息"放行。
  信令机制里重复执行一条租户消息的代价（重复扣费、重复投递）远大于一次 503。
- **释放占位的位置**：序号层判死后立刻 `Abort`，且**先判定再释放**——释放失败只影响后续重试，
  不影响本次结论；占位还有 30 s TTL 兜底，不需要在失败路径上重试。
- **测试**：`UVPP_REDIS=ON` 树 1462 tests / 0 failed（本批 +4）；默认树 1363 / 0。
  `check_layers` 把 `guard_async` 登记进 signaling 模块清单，0 新增违规。
- **下一片**：`uvppd` 的租户消息分发（有了分发点才能把本适配器接进进程）、跨节点踢线通道、
  `deploy/compose` 与整链压测。

**L9 第八片落地记录（v7.17.0）**

- 交付：`include/uvpp/signaling/tenant_dispatch.h`、`src/signaling/tenant_dispatch.cc`（进
  `UVPP_SIGNALING_SOURCES`）、`UvppdOptions::on_tenant_message`、`UvppdOptions::idempotency`、
  `UvppdDaemon::DispatchTenantPacket`、三条 `uvppd_tenant_*` 指标、
  `tests/unit/signaling/test_tenant_dispatch.cc`（6 项）。
- **缺口在哪**：`AccessSessionService::Handle` 对 `kTenantMessage` 是明确的"不消费也不回包"
  （会话层只做 Handshake/Register/Heartbeat）。于是租户包进进程后一路走到会话层就被丢掉，
  客户端既拿不到 ACK 也拿不到错误——这是 L9 前半段一直没用起来的真正原因。
- **分发点做成可选回调**：`UvppdOptions::on_tenant_message`（`Task<Result<std::string>>`）。
  返回的字符串进 `Ack.message`，同时就是幂等回放的结果；返回错误 → 回可重试 `Error` 并释放占位。
  没配回调时**不静默丢**：占位立刻释放（否则 30 s 内同一 `client_msg_id` 全被判 in-flight），
  回 `Error{retryable=true}`。
- **回包形状抽成纯函数**：`DecodeTenantRequest`（类型/编码校验）与 `BuildTenantReply`
  （`process`→Ack、`duplicate`→Ack 回放、`gap`→可重试 Error、其它→原样 Error）都没有 IO，
  所以能在没有真实连接的条件下逐条断言——进程外壳只剩"解 → 准入 → 交业务 → 回包"四步接线。
- **准入走哪条路由装配决定**：配了 `idempotency`（`AsyncIdempotencyStore`）就建
  `SignalingGuardAsync`，幂等往返不占 loop 线程；没配就走同步 `SignalingGuard`。
  两条路的序号判定都是第七片抽出的 `ObserveTenantSeq`，结论一致。
- **scope 的口径**：`tenant_id|peer_id`（未注册时退化成 `tenant_id|c<connection_id>`）。
  `tenant_seq` 是 per-peer 序号，混用会把别人的序号推高窗口、造出假缺口。
- **fail-closed 两处**：幂等端口报错 → 不放行（重复执行租户消息的代价大于一次 503）；
  业务回调失败 → 释放占位后回可重试错误（客户端可用同一 `client_msg_id` 重发）。
- **测试**：默认树 1369 tests / 0 failed（本批 +6）、`UVPP_REDIS=ON` 树 1468 / 0（本批 +6）。
  `check_layers` 把 `tenant_dispatch` 登记进 signaling 模块清单，0 新增违规；
  `check_include_guards` 310 头、`check_public_api_style` 0 新增、`check_feature_macros` 46 宏全绿。
- **本片没做的**：跨节点踢线通道（`KickConnection` 仍只查本地连接表）、`deploy/compose` 与整链压测；
  租户分发的**端到端**测试（需要"握手 + 注册 + 租户包"的连接夹具，目前 `test_uvppd_daemon.cc`
  只有未注册的心跳夹具，补夹具是下一片的第一件事）。

**L9 第九片落地记录（v7.17.1）**

- 交付：`tests/unit/signaling/test_uvppd_tenant_dispatch.cc`（3 项端到端）+ `CMakeLists.txt` 接线。
  **本片只加测试，不动库代码**——第八片的接线是"编译通过但没人跑过"，这一片把它跑起来。
- **缺的是什么夹具**：`test_uvppd_daemon.cc` 里只有"未注册心跳"的客户端模板，租户包要过
  Handshake → Register 才能进业务。夹具因此做成一条 `MockStream` 上顺序四步：
  Handshake → 读 `HandshakeResponse` → Register（`credential` 换 token，token 留空）→
  读 `RegisterResponse` → 发租户包 → 读 `Ack`/`Error`。
- **三项覆盖**：① 正常分发（handler 收到 `client_msg_id`/payload，客户端拿到
  `Ack{code=0, message="processed"}`，指标 `uvppd_tenant_dispatched 1`）；
  ② 重复（同一 `client_msg_id` + 同一 `tenant_seq` 连发两次）→ 第二次走幂等回放，
  `Ack.message` 是第一次的结果、handler 只调一次、`uvppd_tenant_duplicate 1`；
  ③ 未配 handler → `Error{code=kUnspecified, retryable=true}` + `uvppd_tenant_rejected 1`。
- **顺带证明了两件容易漏的事**：租户包确实**不再**下沉到会话层（否则不会有 ACK，只有超时）；
  以及 `peer_id` 在 Register 后已填好（scope 取 `tenant-a|peer-test`，不是连接号兜底）。
- **测试**：默认树 1372 tests / 0 failed（本批 +3），`UVPP_REDIS=ON` 树 1471 / 0（+3）。
  两棵树各跑了一次全量，`log_route.*` 两条已知偶发各自单跑均绿。
- **下一片**：跨节点踢线通道（`KickConnection` 仍只查本地连接表）、`deploy/compose` 与整链压测。

**L9 第十片落地记录（v7.18.3）**

- 交付：`include/uvpp/signaling/kick_channel.h`、`src/signaling/kick_channel.cc`（进
  `UVPP_SIGNALING_REDIS_SOURCES`）、`UvppdOptions::kick_publisher` / `kick_source`、
  `UvppdDaemon::KickLocalConnection` / `PublishKick` / `ServeKickChannel`、
  四条 `uvppd_kick_*` / `uvppd_conn_cross_node_takeovers` 指标、
  `tests/unit/signaling/test_signaling_kick_channel.cc`（7 项）。
- **缺口**：`KickConnection` 面对 `previous_node != self` 时只计数——旧连接在另一台机器上，
  本地连接表里没有它，于是"接管成功"但两边都在跑同一个 peer，直到 45 s TTL 才自愈。
- **通道选 pub/sub 而不是"每节点轮询 `sig:conn`"**：轮询要让每个节点按 45 s 窗口扫描全部
  租户路由，规模上不成立；pub/sub 只在接管发生时产生一条消息，空闲零成本。代价是"没人订阅
  就丢"，这在本场景可接受——没有订阅者的节点也就没有连接可踢。
- **载荷自己编码，不用 JSON**：每个字段 `"<len>:<bytes>"` 串起来，二进制安全。这条通道最怕
  "分隔符出现在值里"（`reason` 可能带 `|`、换行甚至 NUL），长度前缀把这类事故直接从格式上消掉；
  反解还要求"正好读完"，多一个尾字节就判 `UV_EPROTO`——宁可丢一条脏消息，也不猜。
- **解码失败不终止循环**：`KickSubscriber::Run()` 遇到脏载荷记 `dropped_` 后继续读。一条坏消息
  让整节点的踢线通道停摆，是比丢一条通知严重得多的事故。
- **目标节点过滤在订阅侧**：频道是全节点共享的（一条 `sig:kick`），通知里带 `node_id`，
  订阅方只处理"自己的"或广播。若按节点分频道，节点上下线就要维护订阅表，收益不抵复杂度。
- **发布是 fire-and-forget**：`PublishKick` 单独 spawn，失败只加 `uvppd_kick_published_failures`。
  接管本身已经完成（`sig:conn` 已换主），发布失败不该阻断注册回包。
- **本片没做**：`apps/uvppd` 的命令行接线（需要一条独占订阅态连接 `store::redis::Subscriber`，
  与客户端连接的池化使用冲突，属部署层）；
  `KickSubscriber::Run()` 的断线重连（返回 `UV_EOF` 让上层决定换连接/换节点）。
- **测试**：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1478 / 0（本批 +7）；五条 CI 校验全绿。

**L9 第十一片落地记录（v7.19.0）**

- 交付：`UvppdDaemon::AttachKickSource(std::shared_ptr<store::redis::Subscriber>)`、
  `apps/uvppd/main.cc` 的 `sig:kick` 发布端装配 + `started()` 里的独占订阅连接、启动失败降级告警。
- **缺口**：第十片把通道做成了可单测的件，但进程里没有接线——`kick_publisher` / `kick_source`
  两个字段空着，`Start()` 里那半条 `Spawn(ServeKickChannel())` 没有订阅者可消费。
- **为什么订阅要一条独占连接**：`RedisAccessSessionStore` / `ConnRegistry` 用的是池化 `Client`，
  每次 `Execute` 借一条连接发一条命令就还；订阅态连接的生命周期是"整条连接一直读推送"，
  一旦被池化借走就会把别人的命令答复吃掉。所以 `started()` 单独 `Dial` 一条，不还池。
- **接线时机从 `Start()` 挪到 `AttachKickSource()`**：消费循环挂在"订阅连接到手"这个事件上，
  而不是挂在"daemon 开始服务"上。否则没配订阅连接时 `Start()` 会起一条永远 `Next()` 不到东西
  的协程，`UV_EOF` 一退还得靠计数分辨是"没接"还是"断了"。
- **启动路径的选择：降级而不是退出**。`--redis-url` 连不上时，`sig:session` / `sig:conn`
  的失败本身已经在健康检查里可见；踢线通道是可选件（第十片的设计前提就是"没人订阅就丢"），
  所以这里只告警并把语义降回 45 s TTL 自愈，不阻断单节点启动——这也让无 Redis 的开发机
  仍能跑完整进程冒烟。
- **GCC 11.4 的协程坑**：`Connection::Dial` 的 `Options` / `DialOptions` 若以临时量传入，
  协程帧里的引用会在挂起后失效，进程启动即 `free(): invalid pointer`。必须用具名局部量
  （与 `DirectDialer::Open` 里同一处绕法）。
- **测试与验证**：`uvpp_tests` 默认树 1372 / 0、`UVPP_REDIS=ON` 树 1478 / 0；
  进程冒烟覆盖"无 `--redis-url`"与"有但连不上"两条路径；五条 CI 校验全绿。
- **下一片**：`KickSubscriber::Run()` 的断线重连，或 `deploy/compose` + 整链压测（§18.1/§18.2）。

**L9 第十二片落地记录（v7.19.1）**

- 交付：`KickReconnectOptions` / `KickReconnectDelay()`、`KickSubscriber::RunForever()`、
  `UvppdDaemon::AttachKickChannel()`、三条新指标（`uvppd_kick_reconnects` / `uvppd_kick_dial_failures`
  / `uvppd_kick_dropped`）、`scripts/dev/fake_redis_pubsub.py` 冒烟夹具、
  `test_signaling_kick_channel.cc` +4 项。
- **缺口**：第十一片把通道接进了进程，但断线即退化——`KickSubscriber::Run()` 返回 `UV_EOF` 之后
  没有任何人再拨号，Redis 重启一次踢线通道就永久消失，接管只能等 45 s TTL 自愈。
- **为什么重连放在 `KickSubscriber` 而不是部署层**：它持有 `Subscriber`，而 `Subscriber` 记着
  订阅表（`channels_`），`Reattach(conn)` 能把订阅原样重放。部署层要做同样的事，得把订阅表
  抄一份出来，等于把状态复制到两个地方。
- **首次 Dial 也重试**：Redis 与 uvppd 的启动顺序不该被写死成"Redis 必须先在"。首次失败
  记 `uvppd_kick_dial_failures` 后按同一套退避继续试，进程照常 serving。
- **重连后 `SUBSCRIBE` 会发两次**：`Reattach` 重放一次，`Run()` 开头再订一次。Redis 对同频道
  重复 `SUBSCRIBE` 幂等（只回一条确认、只推一份消息），所以这里不特判——省掉一个分支，
  换来"不管从哪条路径进来，订阅一定成立"。
- **冒烟靠假服务器**：本机没有 `redis-server`，`scripts/dev/fake_redis_pubsub.py` 只做三件事
  （回 `SUBSCRIBE` 确认、推一条 `message`、掐断连接），正好把我们想验的路径串起来。
  8 s 内 `uvppd_kick_received 3` / `uvppd_kick_reconnects 2` / `uvppd_kick_dropped 0`。
  写这类假服务器最容易踩的是 RESP 帧长度按字符数写（`$7` 配 8 字节的 `sig:kick`），
  客户端会卡在解析里、指标全 0——这一点在脚本注释里标了出来。
- **测试**：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1482 / 0（本批 +4）；五条 CI 校验全绿。
- **下一片**：`deploy/compose` 编排（redis + postgres + 双 uvppd）与整链压测（§18.1 / §18.2）。

**L9 第十三片落地记录（v7.19.3）**

- 交付：`deploy/compose/docker-compose.yml`、`deploy/compose/Dockerfile`、
  `deploy/compose/gen-certs.sh`、`scripts/ci/check_compose.py` + CI job `compose-orchestration`、
  `docs/DEPLOYMENT.md` §12（启动/端口表、跨节点接管验证、踢线自愈验证、镜像构建开关）。
- **缺口**：L9 的交付清单要求 `deploy/compose/` 与 `docs/DEPLOYMENT.md`，而在此之前仓库里连
  "两个节点 + 一个 Redis"的拓扑都没有——跨节点接管与 `sig:kick` 只能靠单测和假服务器验，
  真起两台进程的路径没人走过。
- **拓扑就是断言**：两个节点必须共享同一套 `sig:*`，否则它们只是两台互不相干的机器，而故障现象
  是"接管从来不发生"——没有报错、没有指标、只有行为不对。所以 `check_compose.py` 直接把
  "各节点 `--redis-url` 一致"钉成 CI 失败条件。
- **CI 不装 docker，就做静态校验**：这台 CI 没有 docker，`docker compose config` 跑不了。改成从
  `apps/uvppd/main.cc` 扒出它认识的全部 `--flag`，再逐条核对 compose 的命令行——拼错一个字符
  （`--admin-lisen`）当场红，比"部署时发现进程起不来"便宜得多。同时校验 `dockerfile:` 是相对
  构建上下文解析的（写成相对 compose 文件会解析到 `deploy/compose/deploy/compose/`）。
- **healthcheck 打 `/healthz` 而不是 `/readyz`**：排空期 `/healthz` 返回 `draining` 且仍是 200，
  编排不该在优雅排空时把容器标成 unhealthy 然后并发重启——那会把"排空零拒绝"直接毁掉。
- **Redis 不持久化**：`sig:session` / `sig:conn` 都是带 TTL 的路由表，丢了靠客户端重注册自愈；
  给它开 AOF 只会让本机联调多一份要清理的状态。
- **本片不动 C++ 逻辑**（仅 `version.h`）：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1482 / 0 复跑通过；
  六条 CI 校验全绿。
- **下一片**：整链压测（§18.1 九条 + §18.2 容量基线 / `race_ms` P95 / kill -9 与滚动升级零感知）
  与 `docs/RUNBOOK-PCDN.md`。

**L9 第十四片落地记录（v7.19.4）**

- 交付：`apps/uvppload/main.cc`（TLS 信令压测客户端）、`docs/BENCH-SIGNALING-E2E.md`
  （20/200/500/1000 连接实测 + 资源占用 + 覆盖面声明）、`apps/CMakeLists.txt` 接线。
- **缺口**：§18.2 要求单节点容量基线与 `race_ms` P95，但此前没有任何工具能对着真 `uvppd` 开连接——
  所有信令测试都在 `MockStream` 上跑，量不到 TLS、量不到 FD、量不到真准入路径。
- **为什么压测工具要自己写而不蹭 `benchmarks/`**：`benchmarks/` 里都是进程内场景（IO 路径、协议编解码），
  而这一片要的是"跨进程、跨 TLS、真握手"的数字；两者的噪声来源完全不同（前者是 CPU/cache，
  后者是 SYN 队列、握手上下文、accept 节奏）。
- **`--batch` 是核心旋钮**：一次性铺满 1000 条会先打爆内核 SYN 队列，量到的是丢弃率。分批建连
  才能让"同时在建"稳定在 batch 附近，这也是为什么 `register_ms` 在高连接数下仍保持常数级。
- **结论**：`register_ms` p95 在 20→1000 连接区间稳定 ~2.6 ms（准入路径不随连接数劣化）；
  `tls_ms` p50 5.85→69.6 ms（RSA-2048 的 CPU 代价，生产上换 ECDSA 或开 TLS 会话复用）；
  RSS ≈ 118 KB/连接、FD = 1/连接、线程数恒定 2。
- **口径对齐**：任务书 §18.2 的 `race_ms` 就是"`RTT1+RTT2`"，即本工具的 `register_ms`。
  于是本片给出的就是回环环境下 `race_ms` 的 P95 基线；跨网段数字要等跨机压测。
- **本片不动库代码**：默认树 1372 / 0、`UVPP_REDIS=ON` 树 1482 / 0；六条 CI 校验全绿。
- **下一片**：房间扇出压测（需要 `uvppload` 支持上行 `kTenantMessage`）、故障注入矩阵
  （kill -9 / Redis 主从切换 / 滚动升级）、`docs/RUNBOOK-PCDN.md`。

**L9 第十五片落地记录（v7.20.0）**

- 交付：`room_service.{h,cc}`（成员表 + 扇出）、`uvppd --rooms` 接线与 13 项指标、
  `uvppload --room-size/--announces` 房间压测模式、`docs/BENCH-SIGNALING-E2E.md` §6。
- **缺口**：§14 L9 写着"房间扇出压测"，但进程外壳里没有房间：`push_delivery.h` 有按房间展开
  目标的协调器与 `LocalPushDispatcher`，却没有"谁在哪个房间"的成员表，也没有任何上行消息能
  触发扇出。压测工具因此无从下手——这一片补的是这条**接线**，不是新协议。
- **为什么房间号放 `TenantHeader.ext["room_id"]`**：`tenant_id`/`app_id` 是租户维度，一个租户下
  可以有任意多房间；放 ext 不占协议字段号、不动 `proto/signaling/v1` 的冻结 schema。
- **为什么 `room.*` 不进 `on_tenant_message`**：业务钩子是"租户自己的消息"，房间进/退/扇出是
  平台能力。混在一起的后果是每个业务实现都得再写一遍房间逻辑，而且 `Ack.message` 的语义会被
  业务结果占掉。
- **扇出复用 `LocalPushDispatcher`**：`PushDeliver` 帧的编码、`kPushFlagDroppable`、发送队列
  高位丢弃、离线判定都是既有口径——新写一条"房间专用发送"等于把背压策略实现两遍。
- **压测口径（关键）**：`delivered == announces × (S-1)`。第一版跑出来 `delivered=0`，根因不是
  扇出坏了，而是压测客户端自己的两个 bug（读侧阻塞导致心跳 45 s 超时、跨轮次复用
  `client_msg_id`/`client_register_id` 撞上服务端的幂等窗口与序号窗口）。这类"工具坏了看着像
  系统坏了"的坑，必须先在工具侧修干净再报数字。
- **默认限流会先打满**：`tenant` 档 200/s、突发 400；一次铺 1000 条 join 会被拒 416 帧。
  测"服务端能力"时用 `--tenant-rate-limit/--tenant-burst` 放宽并在文档里标明口径，别把限流
  当成容量。
- **下一片**：跨节点房间（成员表 Redis 化 + 按节点分组投递）、故障注入矩阵
  （kill -9 / Redis 主从切换 / 滚动升级零感知）、`docs/RUNBOOK-PCDN.md`、跨机 `race_ms`。

**L9 第十六片落地记录（v7.21.0）**

- 交付：`room_directory.{h,cc}`（`RoomDirectory` + 内存/Redis 两实现 + `Plan*` 命令计划）、
  `room_remote.{h,cc}`（跨节点房间门面）、`PushRequest::exclude_peers` / `max_targets`。
- **缺口**：第十五片的房间成员表在进程内存里，多节点下 B 节点扇出看不见 A 节点的成员。这一片
  把成员表换成目录（`sig:room:{tenant}/{room}`），扇出交给 `PushCoordinator`——它本来就干
  "展开成员 → 批量解析 peer→node → 按节点聚合 → 失败落 fallback"这四步。
- **为什么不给 `RoomService` 加一个 redis 分支**：`RoomService` 是同步、零 I/O、扇出 ~2 ms 的
  单节点快路径；给它塞进协程会让这条快路径多一层状态机，还会让"本地内存表 + 远端 Redis"两个
  真相同时存在。跨节点是另一条路径（`RoomRemote`），代价明确：每 join 一次往返、每 announce
  一次 `SMEMBERS` + 一次 `MGET`。
- **复合键**：`PushRoomMemberProvider::Members(room_id)` 只有房间号没有租户，所以 `target_id`
  用 `RoomMemberKey(tenant, room)` = `"{tenant}/{room}"`。这让同一个 provider 天然按租户隔离，
  不用改 `push_delivery` 的接口。
- **上限是写入后复查**：目录是存储不是策略。`RoomRemote::Join` 拿到成员数后再判断，超了立刻
  回滚退房。并发进房可能瞬时超出，这是跨节点无全局锁的必然代价，写进 DESIGN 而不是假装没有。
- **踩坑（这一片最有价值的一条）**：`Task<...>` 协程体在 `co_await` 之后才跑，`string_view` 实参
  指向的临时量在调用语句结束时就没了。第一版 `Members(std::string_view)` 直接是协程，传
  `RoomMemberKey()` 临时键进来后稳定返回空成员表。修法是公开层在调用点拷贝、协程只收
  `std::string`。**以后任何"协程 + string_view 参数"的接口都要按这个套路写。**
- **下一片**：`uvppd`↔`uvppd` 的 push 节点流（`PushNodeTransport` 的真实现）+ 跨节点房间接线、
  Redis 侧房间数/单 peer 房间数上限、故障注入矩阵（kill -9 / Redis 主从切换 / 滚动升级）、
  `docs/RUNBOOK-PCDN.md`、跨机 `race_ms`。

**L9 第十七片落地记录（v7.22.0）**

- 交付：`push_node_link.{h,cc}`（批次编解码 + `ClusterBusPushTransport` + `PushNodeInbox`）。
- **缺口**：`PushNodeTransport` 只有 `MemoryPushNodeTransport`，所以第十六片的跨节点房间在真集群里
  根本出不了进程。这一片把 `sig:push:{node}` 频道接上，帧经 `ClusterBus`（Redis pub/sub 或
  内存总线）到对端，对端用**同一个 `LocalPushDispatcher`** 落到连接队列。
- **为什么频道要单独开一条**：`sig:bus:{node}` 上跑的是会话 `Envelope`，由 `ClusterBusInbox`
  喂给 `ClusterRouter`。房间扇出的 `PushDeliver` 批次混进去，要么污染路由收件箱，要么让
  `ClusterBusInbox` 把批次判成坏帧。两条语义不同的流量各走一条频道，是这里唯一正确的选择。
- **编排方式是"一层只做一件事"**：传输层（PUBLISH / 报错 / 尺寸上限）→ 可靠层
  （`sig:deliver:{node}` 兜底 + `ReplayFallback` + ACK 重发）→ 投递层（`LocalPushDispatcher`
  背压与离线判定）。pub/sub 会丢是事实，靠上面两层兜，不靠传输层假装可靠。
- **`Connected()` 是提示**：pub/sub 拿不到订阅者计数。默认恒真（帧照发，丢的重连时补），
  想更准就注入 `presence`。协调器只用它决定"要不要白等一次 ACK 超时"。
- **编解码的严格性**：末尾多余字节判 `UV_EPROTO`。宽松解析在集群里是灾难——发送方编码错了
  却"看起来能跑"，等到某天扩容才炸。
- **下一片**：`uvppd` 装配（`--push-node` 开关：本节点频道 + 本地 dispatcher + 协调器 +
  `RoomRemote`），然后才是 §14 L9 剩下的故障注入矩阵（kill -9 / Redis 主从切换 / 滚动升级）
  与 `docs/RUNBOOK-PCDN.md`。

**L9 第十八片落地记录（v7.23.0）**

- 交付：`RedisClusterBus`（`signaling_cluster.h/.cc`）、`UvppdRemoteRooms` 与 daemon 装配、
  `apps/uvppd` 的 `--push-node*` 三旗与 `ServePushChannel`。
- **为什么装配点放在 daemon 里**：五个件（dispatcher → transport → coordinator → room_remote →
  inbox）之间有严格顺序与所有权关系（inbox 的 `dispatcher_` 指向 dispatcher，coordinator 与
  room_remote 共用 directory/routes），散在 `main.cc` 里必然写错一次。`Create()` 一并校验
  "房间成员表只能有一个真相"（`enable_rooms` 与 `remote_rooms` 互斥），把错误挡在进程启动时。
- **为什么 `RedisClusterBus` 允许"只发不收"**：发布端只想 `PUBLISH sig:push:{node}`，不需要
  `SUBSCRIBE` 自己的频道。`subscriber` 为空即发布端 only，`Run`/`RunForever` 直接报
  `UV_EINVAL`——"没订阅能力的对象不该被当成泵"。
- **为什么退房要队列化**：连接关闭是同步回调（`on_closed`），而目录退房要读 Redis。第一版在回调里
  `Spawn` 协程，结果是协程活过 loop 的停止、定时器在收尾时复活并写坏已释放的 `deque`——崩点还
  落在**下一个无关用例**里（SIGBUS/SIGSEGV 交替，栈停在 `OnAccessClosed` 的 free）。现在：
  `on_closed` 只入队（有上限，超了丢最老并计 `room_drop_overflow_`），消费由 `Start()` 起的唯一
  协程 `ServeRoomDrops()` 负责，`Stop()` 置关闭标记并等队列排空（受 `shutdown_grace` 约束）。
- **为什么消费协程要持有 `shared_ptr<UvppdDaemon>`**：它 `co_await SleepFor` 挂在 loop 上，
  调用方忘了 `Stop()` 就销毁 daemon 时裸 `this` 必炸。持有 `self` 的代价是"忘记 Stop 泄漏一个
  daemon"，比 UB 好得多；正常路径 `Stop()` 让它退出并释放。
- **下一片**：`sig:route:{peer_id}` 的路由表写入（与 `sig:conn` 注册事务、TTL 刷新、崩溃残留
  一起做；注意 `signaling_cluster.h` 里的 `sig:route:{client_hex}` 是另一套键空间），然后才是
  §14 L9 剩下的故障注入矩阵与 `docs/RUNBOOK-PCDN.md`。

**L9 第十九片落地记录（v7.24.1）**

- 交付：`session_route.h/.cc`（`PushRouteWriter` / 内存与 Redis 两个实现 / `PlanRoute*` /
  `SessionRouteKeeper`）、`UvppdOptions::push_route_writer` 与 `route_ttl` / `route_refresh`、
  daemon 的 `AfterSessionPacket` 路由喂入 + `ServeDeferred` 续期扫 + 停服 `RetractAll`、
  11 项 `session_route` 单测与 1 项 `uvppd_rooms` 端到端用例、11 条 `uvppd_route_*` 指标。
- **为什么写侧要独立成一层**：写有三条完全不同的语义（注册覆盖 / 续期 CAS / 释放 CAS），
  而且它们的"该不该动手"判断全在 owner 上。把它塞进 `AccessSessionService` 会让会话层知道
  Redis；塞进 `PushCoordinator` 又让读侧重写自己。`PushRouteWriter` 三个协程就是这条边界，
  `SessionRouteKeeper` 只做"从连接事件到三次写"的翻译与记账，没有任何存储细节。
- **TTL + 续期，而不是"显式清理为准"**：节点被 `kill -9` 时没人能删自己的键。TTL（60 s）
  + 周期续期（20 s）保证崩溃残留最多活一个 TTL；`Retract` 只是把窗口压到 0，不是正确性的
  唯一依赖。`Refresh` 刻意比 TTL 小 3 倍、且与 `sig:conn` 的 45 s/15 s 错开，避免一次 Redis
  抖动同时打穿两套键。
- **抢回（reclaim）为什么是正确行为**：`Touch` 回 false 意味着"这个 peer 的路由现在指着别的
  节点"，但触发续期的连接还活在本节点上——两个节点各有一条活连接的场景在真集群里只有一种解：
  后写的赢（客户端会重新注册，旧连接随后超时断开）。所以 `OnHeartbeat` 立刻 `Put` 抢回并计
  `reclaimed`；否则扇出会一直飘到已经断掉的那一侧。
- **`Sweep` 是必需的**：空闲连接没有上行包，续期只能靠定时扫。`ServeDeferred()` 一条协程做
  两件事（先清空断开收尾队列，再按 `route_refresh` 到点扫），而不是两条——每多一条常驻协程
  就多一处"忘记 `Stop()` 就在收尾写坏内存"的机会，这条教训第十八片付过一次代价。
- **失败的口径**：注册写失败 → `publish_failures` 且**不**记在线；续期失败 → `refresh_failures`
  且**保留**在线；释放失败 → `retract_failures` 且**保留**在线。三处都不重试（下个心跳/下一轮
  扫自然重试），但都要让"本进程还认为在线的条数"（`live()`）如实反映残留，因为
  `AccessRouteReconciler` 就是靠它判断"能不能安全摘掉本节点"。
- **踩坑（GCC 11 编译器 bug）**：协程里 `co_await X({std::string(peer)})` 会
  `internal compiler error: in build_special_member_call`，报错行落在函数右花括号上。实参必须
  先落成具名容器再传。这条只影响写法，不影响语义，但排查时会把人往"返回值转换"上带。
- **下一片**：`sig:route` 与 `sig:conn` 的注册是否合成一次 pipeline/MULTI（两条独立命令 +
  各自 TTL 会有"路由生效但租约没生效"的窗口），然后才是 §14 L9 剩下的故障注入矩阵
  （kill -9 / Redis 主从切换 / 滚动升级零感知）、跨机 `race_ms` 与 `docs/RUNBOOK-PCDN.md`；
  §14.8 的 QUIC 服务端后端选型仍待拍板。

**L9 第二十片落地记录（v7.24.3）**

- 交付：`Stop()` 给 `AccessDrainOptions::route_reconciler` 注入 `SessionRouteKeeper::live()`；
  两条指标 `uvppd_drain_stale_routes` / `uvppd_drain_route_errors`；2 项排空对账用例。
- **为什么必须接这一条**：排空四条件里 `connections` / `queue_*` / `ack_pending` 都是**本地**
  事实，只有 `stale_routes` 是**集群**事实。不接它，"排空完成"只证明本进程没连接了，不证明
  别的节点不会继续把帧扇给这个已经不在的 peer——第十九片的 TTL（60 s）正是这个窗口的长度。
- **为什么删不掉要判超时而不是跳过**：`Retract` 失败意味着键还在，`live()` 不会归零。此时若
  直接进 EMPTY，滚动升级会在"路由表还有我们的地址"的情况下摘掉节点，对端的扇出会静默落到
  空处。宁可 `timed_out` + 指标报警，让人工决定是重试还是强摘——这也是 `AccessDrainReport`
  里 `timed_out` / `remaining` / `route_reconcile_errors` 三个字段存在的意义。
- **`RetractAll()` 降级为兜底**：正常路径现在由 `OnDetached` 逐条按 owner 删，`RetractAll()`
  只处理"连接被新连接接管后旧断开事件被跳过"这类边角。两者都在 `Stop()` 里，且都在
  `peer_detach_closed_` 之后。
- **下一片**：`sig:route` 与 `sig:conn` 的注册合成一次 pipeline/MULTI（把"路由生效但租约没
  生效"的窗口压到 0），然后才是故障注入矩阵（kill -9 / 主从切换 / 滚动升级零感知）、跨机
  `race_ms`、`docs/RUNBOOK-PCDN.md`；§14.8 QUIC 后端选型仍待拍板。

**L9 第二十一片落地记录（v7.24.4）**

- 交付：`PlanConnClaimWithRoute` / `RedisConnRegistry::ClaimWithRoute` /
  `ConnLeaseOptions::{route_key_prefix,route_ttl}` / `ConnLease::route_merged()` /
  `Stats::route_writes` / `SessionRouteKeeper::MarkPublished`；daemon 侧把 keeper 提前装配，
  注册时只发一条命令。3 项新用例（argv 形状、合并认领、MarkPublished 口径）。
- **为什么这一步不能靠"写失败就重试"兜住**：注册路径是**两条独立命令**，它的窗口不是"失败"
  而是"一半成功"，而一半成功不会返回任何错误码——路由那条成功了、租约那条还没发，两边都
  是"成功"。只有把两条键放进同一条 Lua，才存在"要么都写、要么都不写"的前提（Redis 脚本
  报错也不会回滚已执行的写，但调用方拿到错误就当整段没成功，语义上是一致的）。
- **为什么路由键前缀必须来自写侧**：`PushDeliveryKeys` 的 `prefix` 是可配置的（多环境共用
  一个 Redis 集群靠它隔离）。如果租约自己拼 `"sig:route:"`，一旦前缀被改就会写到两处不同的
  键上——读侧只认一处，另一处静默变成垃圾。所以前缀只能从 `RedisPushRouteWriter::keys()` 取，
  内存写侧不合并。
- **为什么 `MarkPublished` 不能省**：合并路径下 keeper 没有发过 `SET`，它不知道这条路由已在
  Redis 里。如果不同步在线集合，`live()` 会少算一条，第二十片刚修好的排空对账立刻重新出现
  "以为干净了其实还有键"的洞。
- **下一片**：把心跳续期也合起来（两条 TTL 不同，需要协商成"同一脚本里的两段 CAS"），
  然后是 `Retract` + `sig:conn` 释放同脚本、故障注入矩阵（kill -9 / 主从切换 / 滚动升级零
  感知）、跨机 `race_ms`、`docs/RUNBOOK-PCDN.md`；§14.8 QUIC 后端选型仍待拍板。

**L9 第二十二片落地记录（v7.24.5）**

- 交付：`ConnTouch` / `PlanConnTouchWithRoute` / `RedisConnRegistry::TouchWithRoute` /
  `SessionRouteKeeper::{MarkRefreshed, MarkReclaimed}`；`ConnLease::OnHeartbeat` 改返回
  `ConnTouch`；daemon 心跳分支按两个位分别处理。3 项新用例 + `FakeRedis` 支持合并脚本。
- **为什么心跳更值得合并**：注册一辈子一次，心跳是每 45 s 一次、每条连接一份。两条命令
  意味着连接数 × 2 的 RTT，也意味着**两个 CAS 的结论来自不同时刻** —— 连接刚被接管、
  路由却按"旧结论"续了一个 TTL，等于替别人的连接续命。合并之后两个结论同源。
- **为什么 `Sweep()` 不合并**：keeper 手上只有 `peer_id`，没有 `connection_id`；为了合并
  去反查连接表，会把"安全网"变成"另一个依赖"，而且心跳缺席时本来就该只管路。单续的代价
  是每个 `refresh` 周期每条路由多一次 `PEXPIRE`，这正是它存在的理由。
- **为什么 `MarkReclaimed` 要单独存在**：合并心跳只能告诉上层"路由没续上"，不能自己写回
  （它没有写侧）。让它复用 `OnHeartbeat` 会多一次无用 `Touch`、而且记账会落进 `refreshed`
  而不是 `reclaimed`——回收次数是排查"路由被抢"的唯一指标，不能糊。
- **下一片**：`Retract` + `sig:conn` 释放的合并（要先把"按连接释放"与"按 peer 删路由且避开
  接管"的判定顺序定清楚），然后故障注入矩阵（kill -9 / 主从切换 / 滚动升级零感知）、跨机
  `race_ms`、`docs/RUNBOOK-PCDN.md`；§14.8 QUIC 后端选型仍待拍板。

**L9 第二十三片落地记录（v7.24.6）**

- 交付：`docs/RUNBOOK-SIGNALING.md`（信令面故障处置手册，与 PCDN 资源索引侧分册）+
  回归用例 `uvppd_remote_rooms.restarting_node_a_never_disturbs_peer_on_node_b`。
- **为什么这一格先做**：故障注入矩阵里"kill -9 / 主从切换"都要求能在两个节点之间观察，
  而"滚动重启"是最容易做真、也最容易在现实里出事的那个：它检验的是**排空干净**与
  **对端不被打断**这两条同时成立。先把它固定下来，后两格才有可复用的脚手架。
- **这一格真的抓到了什么**：写完首轮是失败的——不是产品问题，而是用例自己漏了
  `WaitForDeliver` 的 `joined` 门（那条协程会等"被观察的连接已入房"）。之所以记下来，是因为
  "等待门没打开"和"投递真的丢了"在日志上完全一样，只有把门显式打开才能区分。
- **下一片**：kill -9 的自动化注入（用一个"永不删键的写侧"模拟残留 + 按 TTL 让它过期，
  断言对端在窗口内走 offline 而不是卡住）、Redis 主从切换的假件化（写侧在 N 秒内全失败，
  断言排空判 `timed_out` 且指标如实），然后跨机 `race_ms`、§14.8 QUIC 选型。

**L9 第二十四片落地记录（v7.24.7）**

- 交付：两格用例——`uvppd_rooms.route_write_failure_degrades_routing_but_keeps_the_session`、
  `uvppd_remote_rooms.announce_to_a_member_without_route_reports_offline`。
- **为什么这两格放一起**：它们分别是"写侧失败"和"读侧缺失"，共同守住同一句契约
  （路由是加速器不是准入）。只做其中一格，很容易写成"失败了就报错/就断开"——
  那是一半正确：写不进去该降级，读不到该静默跳过，两者都不该让发送方看见错误。
- **这一片真的抓到了什么**：第一格的写法逼出一个顺序问题——`fail_put` 只能让 `Put` 失败，
  不能顺手把 `live()` 记上去。于是用例显式断言 `live() == 0` 与 `uvppd_route_tracked 0`，
  **同时**断言 `connections_active == 1`：把"失败当成功记账"和"失败就踢线"两种错法一次挡住。
- **下一片**：kill -9 的真进程级注入（起真 `uvppd` 子进程、`SIGKILL` 它、观察对端在
  TTL 窗口内走 offline），补上本片用假件替代的那部分；然后是 `Retract` + `sig:conn`
  释放合成一条脚本、跨机 `race_ms`、§14.8 QUIC 后端选型（仍待拍板）。

**L9 决策落地：QUIC 后端定为 ngtcp2，picoquic 删除（v7.24.11）**

- 交付：删除 picoquic 后端（头/源/测试/`UVPP_PICOQUIC` 选项/in-tree 与 prebuilt 两条 CMake 分支/
  `UVPP_HAS_PICOQUIC` 宏/bench 分支）、删除 `third_party/picoquic` submodule；picotls 从
  picoquic 的 `FetchContent` 改为 `add_subdirectory(third_party/picotls)`。
- **为什么是删而不是加开关**：`QuicBackend` 这层薄端口让"多留一个后端"看起来便宜，实际上要多维护
  两套 TLS 接线（picoquic 直吃 picotls、ngtcp2 经 `libngtcp2_crypto_picotls` 吃同一份 picotls——
  本就没有能力差）、两套只有实际跑的那一个才会暴露的 bug，以及四条 CMake 发现路径里三条 CI
  永不经过。横评结论是 ngtcp2 CPU 约为 picoquic 的 1/1.74，且有 Reno/CUBIC/BBR/BBRv2 可选。
- **验证方式**：`-DUVPP_NGTCP2=ON` 才会编到 picotls 的 `add_subdirectory` 与 ngtcp2 链接，所以这一片
  额外把 `third_party/{picotls,ngtcp2}` 的 submodule 真正 check out、从零配置一棵新树跑全量，
  三棵树的绿灯都来自本提交的二进制。
- **下一片**：信令面 QUIC **监听**（`AcceptStream(kQuic, stream)` 已有移交入口，监听层要自己用 ngtcp2
  起 conn 并喂数据报）；然后是 `Retract` + `sig:conn` 释放合成一条脚本、跨机 `race_ms`。

**L9 第二十五片：QUIC 监听层（v7.24.12）**

- 交付：`QuicAccessListener`（`include/uvpp/signaling/quic_access.h` + 实现 + 4 条用例）+
  `Ngtcp2Backend::local_cids()`。
- **为什么监听层必须单独存在**：`AcceptStream(kQuic, stream)` 那一步假设"stream 已经有了"，
  而 QUIC 的 stream 只有在连接建立之后才存在。于是"谁负责把一条数据报变成一个连接"这个问题
  在 L2 里被留成了空缺——本片补的就是它。
- **CID 是唯一的路由依据**：short header 只带 DCID（RFC 9000 §17.3），所以没有 CID 表就无法
  回答"这条数据报属于谁"。反过来，**用对端地址做路由是错的**：QUIC 的连接迁移就是要换地址，
  按地址粘会让合法迁移变成"查无此连接"。
- **accept 要等"握手完成 + 对端已开流"**：QUIC 的流由对端开，服务端在收到客户端第一个 STREAM
  帧之前手里没有流。所以门是两道（`ready()` 与 `stream() != nullptr`），只交一次。`stats` 分两档
  记账：`connections_ready` 与 `connections_accepted`。这条同时决定了上层的用法——
  `UvppdDaemon::AcceptStream` 收到就要投协程，不会再有第二次机会。
- **判活不能用"有没有流"**：本片踩过一次——用 `stream() == nullptr` 当"连接已关"，握手中的连接
  会被摘出路由表，之后每条合法报文都查不到 CID。现在靠 `Ngtcp2Backend::is_closed()` 判活。
- **下一片**：把监听器挂到 `uvppd`（`--quic-listen`，与 WSS 并列的第三种客户端入口），
  然后是 QUIC 侧的准入压测与 `uvppload` 上行。

**L9 第二十六片：`--quic-listen` 进程装配（v7.24.14）**

- 交付：`uvppd --quic-listen <ip:port>`（`--config` 里是 `quic_listen`）+ 真 socket 端到端用例
  + 定时器归属修正 + `QuicSendFn` 返回值约定的坑。
- **一条 UDP socket 收所有连接**：QUIC 的连接身份在 CID 里、不在端口上，所以"每连接一条 socket"
  是错的（那还得让对端换端口）。进程里只有一条 socket，分派归监听层。
- **定时器分两层**：每条连接的 `Ngtcp2Backend` 按 ngtcp2 的 expiry arm 精确 timer（重传/PTO/空闲），
  监听层只起一个 100 ms 巡检做握手超时与回收。少了前者，进程里丢一个包就再也不会重传。
- **`QuicSendFn` 回 0 才算成功**：正数是"写了多少字节"，后端判成 `UV_EIO`。`Udp::TrySend()` 的
  返回值必须在这里归一化。
- **下一片**：QUIC 侧准入压测与 `uvppload` 上行；再往后是信令面的 `race_ms`（客户端并发抢
  TCP/QUIC，取先到者）在真 socket 上的验证。

**L9 第二十七片：QUIC 可观测 + 准入压测（v7.24.15）**

- 交付：`UvppdDaemon::SetMetricsAppender`、`uvppd` 的 13 个 `uvppd_quic_*` 计数、
  `uvpp_bench_quic_acceptance` 压测工具、1 条用例。
- **appender 而不是接口**：daemon 与监听层的编译开关不同（`UVPP_NGTCP2` 可关），反向依赖会让
  没有 QUIC 的构建带上空接口。appender 是一行 `std::function`，关掉时它根本不存在。
- **`ready` 与 `accepted` 要分开看**：前者是 TLS 1.3 完成，后者是真把流交出去。两者之差 = 正在
  等对端开口的连接；`rejected_*` 三档分别对应"到顶/查不到 CID/不是 Initial"，运维一眼能分出
  "容量到顶"和"有人在扫端口"。
- **压测工具的拓扑必须与进程同构**：一条服务端 UDP socket + 监听层，客户端每连接一条 socket。
  用"两个引擎互相喂"的写法省事，但量到的是内核对齐后的理想值，没有意义。
- **下一片**：`race_ms`（客户端同时抢 TCP 与 QUIC、取先到者）在真 socket 上的验证。

**L9 第二十八片：`uvppload --transport quic`（v7.24.16）**

- 交付：`Link` / `OpenLink()` 抽象、`--transport tls|quic`、`--alpn`、失败三档分类。
- **只抽两处分叉**：`RunOne` 里 Handshake/Register/心跳/房间全部共用，分叉只在"已加密字节流的
  来源"与"帧要不要长度前缀"。抽多了会把压测工具写成第二个客户端实现，两边行为一漂移，量到的
  东西就没有可比性。
- **口径随传输变，必须在报告里说清楚**：`connect` 在 QUIC 下是 UDP 绑定（无 RTT），QUIC 的建连
  成本全在 `tls` 那一段（`Connect()` → `ready()`）。拿 TLS/TCP 的列名套 QUIC 会得出"QUIC 建连
  0.07 ms、快 5 倍"这种假结论。
- **失败要分档**：建连 / 握手 / 配置三档指向内核、密码学、参数三件完全不同的事，压测报告只给
  一个 `failed` 等于把定位工作留给下一个人。
- 实测（环回、8 连接、同进程双入口）：TLS/TCP 握手 p50 4.44 ms、QUIC 12.37 ms；房间扇出在
  QUIC 上 8 连接 / 4 人房 × 3 条 announce → 18 帧、p50 0.35 ms，与 TLS 侧语义一致。
- **下一片**：跨传输竞速用例（TLS/TCP 与 QUIC 同场）+ `race_ms` 分布统计。

**L9 第二十九片：QUIC 在竞速里真的参赛（v7.24.17）**

- 交付：`TransportDialers::Default().quic` 接 ngtcp2、内部 `DialedQuicStream`（流/连接/socket
  同寿命）、通配地址当目的地直接拒绝、两条真 socket 用例。
- **修的是一个"测不出来的洞"**：`quic` 分支回 `UV_ENOTSUP` 时，所有竞速单测仍全绿——因为它们
  注入 mock dialer。这类"默认实现是弃权、测试又绕开默认实现"的地方，必须有一条走默认 dialer
  的用例，否则功能下线可以毫无征兆。
- **两条真 socket 用例的形状**：①拨通 + 双向字节 + 关流后服务端记账；②`RaceClient` 在活端点与
  死端口之间选冠军，死候选必须留痕且不可能是 Register。
- **踩到的坑（值得记住）**：把 `0.0.0.0:port` 当拨号目标时，发包成功、回程被 ngtcp2 当"另一条
  路径"丢弃，症状是 3 s 后 ETIMEDOUT、服务端 `created` 一路涨而 `ready` 恒为 0。这类"地址语义"
  问题在超时里完全不可见，所以在 dialer 入口直接 `UV_EINVAL`。
- **下一片**：跨传输（TLS/TCP vs QUIC）同场竞速 —— 两条 dialer 都已经是真的，缺的是一个会说
  wire Handshake 的 TLS 服务端夹具；以及 `race_ms` 的 P50/P95 分布统计进压测报告。

**L9 第三十片：跨传输同场竞速（v7.24.18）**

- 交付：`EchoTlsServer` 夹具（真 TCP + 真 TLS 1.3 + 可调延迟）、用例
  `cross_transport_race_prefers_the_low_latency_entry`。
- **"能拨通"不等于"能参赛"**：上一片证明 `quic` dialer 可拨，但排序结论要求两条 dialer 打
  同一个 `race_ms`。所以这条用例一次交两条候选、走默认 `TransportDialers`，慢的 40 ms 必须输。
- **夹具要能把一条路做慢**：两边都快时"谁赢"取决于毫秒级抖动，用例会变成 flaky。给 TLS 侧加
  40 ms 固定延迟，差距压过噪声，断言才有意义。
- **断言要绑住两条候选**：只看"冠军是 quic"不足以说明跨传输真的发生（QUIC 单独也能赢），
  必须同时要求 TLS 候选出现在 `attempts` 里且 `dial_ok || cancelled`。
- **下一片**：把 Handshake/Register 从 `uvppload::RunOne` 抽成可复用段，加 `--race` 模式，
  让 `race_ms` 的 P50/P95 第一次由真进程产出。

**L9 第三十一片：`race_ms` 由真进程产出 + SIGPIPE 修复（v7.24.19）**

- 交付：`uvppload --race-endpoint`（竞速模式）、`uvpp::IgnoreSigPipe()`、`uvppd`/`uvppload`
  启动时调用、用例 `os.ignore_sig_pipe_turns_a_dead_peer_into_an_error`。
- **工具的价值不在报告，在于它第一次让某个路径可观测**：`race_ms` 之前只有单测数字；一旦有
  真进程反复跑"两条候选抢冠军"，`uvppd` 的 SIGPIPE 死法立刻暴露——同一份代码，`--transport
  quic` 跑 12 轮都看不出来，因为那条路上没有 TCP 写。
- **竞速模式的口径**：只报 `race_ms`（排序分）与胜负/输家去向，不跑场景。混进 Register 之后
  的成本，就把"先拿到哪条连接"这个问题糊掉了。
- **按 attempt 记而不是按冠军记**：冠军只有一个，按冠军记的话输的那列恒 `n=0`，最该看的
  "慢多少"反而没了。
- 实测（环回、2 vCPU、单 uvppd）：1 并发 quic 5 / tls 6 ms，TLS 胜 60.7%；4 并发 quic 6 /
  **tls 17 ms**（p95 22），QUIC 胜 99.7%。TLS/TCP 在并发下退化约 3 倍——单 loop 上 TCP accept
  与 OpenSSL 握手是串行的，QUIC 的握手不占这条队列。
- SIGPIPE 修法：`SIG_IGN`（POSIX）/ 空操作（Windows），在 `InstallSignalHandlers()` 第一步。
  放在库的 `Loop::Create` 里自动做是不对的——那是进程级处置，库不该替应用决定。
- **下一片**：`uvppload --race-endpoint` 与房间场景串起来（在冠军连接上继续 Handshake 之后的
  场景，需要把 `RaceResult.connection` 接到 `RunOne` 的 `Link` 上）；以及 `uvppd` 侧
  `uvppd_quic_*` 在竞速压测下的准入/关闭计数核对。

**L9 第三十二片：竞速冠军承载场景 + 服务端计数对账（v7.24.20）**

- 交付：`RunRegisteredSession` 抽取、`MakeChampionLink`、`--race-hold`、计数对账结论。
- **"比完就关"回答不了真问题**：竞速的意义是"选一条能用的连接"，所以必须让冠军继续跑进房/
  心跳/announce。否则竞速只是个排行榜。
- **抽协程而不是复制代码**：直连与竞速冠军必须跑同一段会话代码，否则两边的房间/扇出数字不可比。
  `RunOne` 现在只剩前半段，尾巴一句 `co_await RunRegisteredSession(...)`。
- **冠军 → `Link` 要搬三件一起走**：流、帧格式（`kind` 决定）、收尾顺序（先停 Keepalive 再关流）。
  少任一件，要么帧解析错位，要么 keepalive 把"自己关的"记成超时。
- **对账结果**：4 条竞速 = 服务端 `created 4 / ready 4 / accepted 4 / closed 4`，`rejected_* 0`；
  冠军上 4/4 进房、9 帧扇出、`decode failed 0`、`fanout p50 0.66 ms`。
- **发现的口径坑**：`room_leaves` 恒 0（断开清理走连接关闭，不是显式退房），所以
  `room_joins - room_leaves` 不是在线人数。已写进 BENCH 文档，避免运维拿它做告警。
- **下一片**：`kill -9` 真进程级注入（长尾：进程被强杀后 Redis 里的 `sig:conn`/房间成员多久清干净），
  以及竞速模式下的 0-RTT 复用（现在每条竞速都是全新握手）。

**L9 第三十三片：排空期必须"看得见、拒得住、退得掉"（v7.24.21）**

- 交付：`Connection::Finish()`、`UvppdDaemon::SignalShutdown()`、
  `InstallSignalHandlers(bool stop_loop_after_drain = true)`、`AcceptStream` 排空期拒绝
  （`UV_ECANCELED` + 关流）、`accepting_new_connections()`、`uvppd_connections_rejected_draining`、
  `UvppdOptions::on_drain_start`（`uvppd` 据此打 `uvppd: draining`）、两条用例。
- **一个"没响应"是三层叠出来的**：客户端侧看到 `/healthz` 空 body，读起来像"admin 挂了"；
  实际是 admin 的最后一个响应被 `TcpStream` 的 cork 缓冲带走，进程又没退出（没人 `Loop::Stop()`），
  而 `Stop()` 已经把 SIGTERM 处理器摘掉——所以第二枪 SIGTERM 直接 143。三层里任何一层单独修，
  剩下两层都会把现场伪装成"另一个问题"。
- **`Finish()` 是层缺失，不是 app 的锅**：`http::Server` 早就在收尾 `Drain(0)`，说明这是
  `Connection` 的契约缺口，只是"手写循环"这类调用方没人替它补。补成公开动作之后，
  `apps/uvppd` 的 `ServeAdmin` 只是"所有出口收敛到一个 `break` + 一次 `Finish()`"。
- **排空期拒新连接的理由要写进代码**：收了会把 `sig:route` 写回去，`Drain` 的 `live()==0`
  永远不成立——排空自己拆自己。拒绝放在 `AcceptStream`（TLS/TCP、QUIC、WSS 三个入口共用一处），
  `accepting_new_connections()` 只是给监听层省一次握手。
- **退出时机是应用的决定，默认值要能表达这一层**：`InstallSignalHandlers(true)` 表示"我是
  进程外壳，排空完就退"；`false` 给测试/宿主进程。`Stop()` 本身保持"只排空、不退出"。
- 真跑：修前 `SIGTERM → 存活 17 s + 三端点 0 字节 + 第二枪 EXIT=143`；修后
  `SIGTERM → draining → bye → EXIT=0`，排空期 `/healthz` 503（254 B，`serving:false`）、
  `/readyz` 503、`/metrics` 200（4873 B）。
- **下一片**：`kill -9` 真进程级注入（本机无 Redis，先做"进程被强杀后本机计数与目录残留"的
  等价物）、`Retract`+`sig:conn` 释放合成一条脚本、跨机 `race_ms`。
