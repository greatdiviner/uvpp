# 统一 P2P 打洞建连与多传输协商规划（v4.06–v4.10）

> 状态：规划中。排期 **v4.06–v4.10**，接在 KCP conv/迁移计划（v4.03–v4.05）之后。
> 目标：在统一打洞建连协议（下称 **UVNP**，uvpp Negotiation Protocol）之上，同时支持
> **KCP / QUIC** 两种数据面与 **密文认证 / 明文 Tag** 两种业务安全模式，支持候选地址
> Ping/Pong 探测、能力协商、确定性选型、密钥/conv/tag/CID 协商以及连接迁移；策略插件化、
> 可编译关闭，不把选路和业务偏好写死进底座。

---

## 1. 设计原则与边界

1. **控制面统一、数据面适配**：信令交换、候选探测、能力交集、选型、密钥和迁移决策只在 UVNP
   实现一次；KCP/QUIC 通过薄适配器接入，不各自复制一套协商逻辑。
2. **信令只做搬运，不替代端到端认证**：Offer/Answer 可由信令服务转发（可记录、可中继），但
   `session_nonce`、临时公钥、候选地址和选型结果必须进入双方签名的 transcript；最终数据面
   密钥由 ECDH + HKDF 导出，信令服务器无法解密。
3. **密文默认，明文显式**：默认 `kAead`；`kPlainTag` 只在双方显式允许且路径受控时启用。
   QUIC 自带的 TLS 1.3 视为 `kTransportNative` 保护，不重复套业务信封，除非策略要求双保险。
4. **先验证、后切换**：任何迁移必须同时满足"路径认证通过 + 防重放窗口 + 限流 + 新路径
   存活探测通过"；禁止仅凭源地址变化切换主路径。
5. **可裁剪**：`UVPP_P2P_NEGOTIATION` 总开关，QUIC/KCP 子开关独立；关闭后退回现有静态候选
   或单传输行为，不新增第三方依赖（X25519/HKDF/AEAD 通过 `KcpAuthProvider` 同级的可插拔
   密码适配器接入，核心不直接依赖 OpenSSL）。
6. **统一可观测**：所有打洞/选型/迁移指标按既有 `(ConnectionTag, Kind)` 分桶，并增加
   `negotiation_phase` 固定枚举维度，禁止把候选地址/peer_id 放进标签。

---

## 2. 分层架构

```
业务 / PCDN / 信令
        |
+--------------------------------------------------------------+
| UVNP 协商层 (include/uvpp/p2p_negotiate.h)                   |
|  Offer/Answer/Confirm 状态机 | 能力交集 | 确定性选型 | 密钥调度 |
|  候选收集(Trickle) | 路径评分 | 迁移协调器(MigrationCoordinator) |
+--------------------------------------------------------------+
        | UVNP Ping/Pong (UDP, 候选地址直发)     | 数据面
+---------------------------+      +---------------------------+
| KCP Adapter               |      | QUIC Adapter              |
| conv/tag/key + migration  |      | CID/TLS/PATH_CHALLENGE    |
| 复用 v4.03/v4.04 能力      |      | msquic (可选)             |
+---------------------------+      +---------------------------+
        \                                   /
         +-------- p2p::Mux / 单端口分用 --------+
```

### 2.1 统一消息分类

| 通道 | 报文 | 说明 |
| --- | --- | --- |
| 信令通道 | `offer` / `answer` / `candidate` / `select` / `commit` / `abort` | 走现有 `signaling::` 或业务长连接；Trickle candidate 可多次发送 |
| 候选地址 UDP | `UVNP Ping` / `UVNP Pong` | 对每个候选 `(ip,port,transport)` 探测；可带 nomination |
| 数据面 UDP | `UVKC/UVKE/ikcp`（KCP）、QUIC 长/短头 | 选中后承载业务；UVNP/UVKC 与 KCP 信封按 magic 分派 |
| 迁移控制 | UVNP `PathChallenge`/`PathResponse` 或数据面原生校验 | QUIC 用 `PATH_CHALLENGE`/`PATH_RESPONSE`；KCP 复用带认证的 UVNP Ping/Pong |

---

## 3. 能力模型与协商字段

### 3.1 传输与安全模式

```cpp
enum class P2pTransport : uint8_t { kKcp = 1, kQuic = 2 };

enum class P2pSecurityMode : uint8_t {
  kAead = 1,            // 业务层 AEAD/HMAC 信封（KCP 默认；QUIC 可选双保险）
  kTransportNative = 2, // 仅 QUIC：TLS 1.3 传输保护，业务层不套信封
  kPlainTag = 3,        // KCP 明文 + 4 字节 session_tag（受控内网）
  kPlain = 4,           // 无认证明文（仅显式 loopback/调试，公网策略默认拒绝）
};

struct P2pCapability {
  P2pTransport transport;
  P2pSecurityMode security;
  bool supports_migration;   // QUIC CID 迁移 / KCP secure-or-tag 迁移
  bool supports_relay;       // 是否可经 TURN/中继降级
  uint8_t preference;        // 本端偏好 0..255，越高越优先
};
```

`CapabilitySet` 是 `P2pCapability` 的固定上限数组（最多 8 项，禁止无界 vector），并带 schema
版本和能力位图。双方交换的每一项必须同时声明"传输 + 安全模式"，避免出现"选了 QUIC 但要求
KCP Tag"这种非法组合。

### 3.2 Offer / Answer 关键字段

```cpp
struct P2pOffer {
  uint64_t session_id;       // 发起方 CSPRNG/雪花，防重放
  uint64_t nonce;            // 本次握手随机数
  uint8_t tie_breaker;       // 发起方/响应方角色与平局权重
  CapabilitySet local_caps;  // 本端全部 (transport, security) 能力
  std::string local_peer_id;
  std::string signaling_ticket; // 短期票据，用于信令鉴权与 PSK 绑定
  std::string key_share;     // X25519 临时公钥（32 字节）
  std::vector<P2pCandidate> candidates; // reflection/host/relay + cost + transport mask
  uint32_t preferred_order;  // 可选业务策略 ID（如低延迟/省电/高吞吐）
  uint64_t expires_ms;
};
```

`P2pAnswer` 携带响应方 `session_id` 回显、`nonce`、`local_caps`、`key_share`、
`candidates`、可接受的 `selected_by_offerer` 候选集合与错误码。`P2pCandidate` 统一抽象
host/srflx/relay，地址字段复用 `Endpoint`，并用 `transport_mask` 标明该候选支持 KCP/QUIC：
同一个 UDP 候选可被两套传输复用，避免重复打洞。

### 3.3 版本与兼容

- 所有 UVNP 结构带 `uint8_t version` 与 `flags`；未知可选 TLV 字段必须保留/忽略，未知必选位
  拒绝并回 `kUnsupportedSuite`。
- 旧 peer 未携带 UVNP 能力时，按现有 raw KCP/静态配置路径处理，不触发自动升级。

---

## 4. 确定性选型算法（双方独立计算，结果必须一致）

输入：`offer_caps × answer_caps` 交集、候选路径探测结果（RTT/丢包/路径类型）、双方偏好、
业务策略（`require_secure`、`allow_plain_tag`、`allowed_transports`、`max_latency_ms`）、
`tie_breaker` 与 `session_id`。

步骤：

1. **硬过滤**：剔除策略不允许的 transport/security 组合；`kPlain` 默认全局拒绝；
   `kPlainTag` 仅当双方都声明且策略允许；`kAead` / `kTransportNative` 始终优先。
   `require_secure=true` 时只保留认证模式。
2. **路径过滤**：只用已验证路径（UVNP Pong 或 QUIC 握手成功）；直连优先，中继仅在直连
   失败或策略允许时参与。
3. **评分**（固定整数运算，避免浮点端差异）：
   ```
   score = security_weight * 100000
         + migration_bonus * 10000
         + preference_local * 1000 + preference_remote * 1000
         + latency_bucket * 200
         + loss_bucket * 100
         - relay_cost
   ```
   默认 `security_weight`：`kAead/kTransportNative` = 3，`kPlainTag` = 1，`kPlain` = 0；
   `latency_bucket` 由 RTT 分桶（<20ms: 5，<80: 4，<200: 3，其余 1）。所有参数带版本号，
   双方使用同一份默认权重表；策略可覆盖权重但必须随 Offer 下发。
4. **排序**：`score` 降序；平局时优先 `preferred_order` 列表中的靠前项，再按
   `(tie_breaker 较大一方偏好的 transport, transport enum, security enum)` 决定，确保双方
   独立计算得到同一结果。
5. **锁定**：发起方发送 `select`（含 `selected_transport/security/path_id/session_id` 与
   transcript hash），响应方校验后回 `commit`；双方在 `CONNECTED` 前收到 `commit` 才启用数据面。
   任一侧对 `select` 不接受可回 `abort(kNoCommonSuite)`，绝不"各选各的"。

**默认优先级**（仅在没有探测结果时的兜底）：
`QUIC+kTransportNative`（或 `QUIC+kAead` 双保险） > `KCP+kAead` > `QUIC+kPlainTag`（若允许）
> `KCP+kPlainTag` > `QUIC+kPlain` / `KCP+kPlain`。有实测路径 RTT/丢包时评分覆盖默认顺序。

---

## 5. 密钥、conv、CID 与 Tag 协商

### 5.1 密钥调度

- 双方各生成一次性 X25519 临时密钥对；`shared = X25519(priv, peer_pub)`；用
  `HKDF-SHA256(salt=session_id || nonce, ikm=shared || signaling_ticket)` 派生：
  `k_path`（UVNP Ping/Pong 签名）、`k_offer`/`k_answer`（信令消息 MAC，可选）、
  `k_c2s`/`k_s2c`（数据面 AEAD 密钥，按角色分离）、`k_confirm`（commit 确认）、
  `k_migrate`（迁移校验）、`k_cookie`（防放大 cookie）。
- `transcript = canonical(offer || answer || selected_paths || selected_suite || tie_breaker)`；
  所有派生输入包含 `transcript_hash`，任何字段被中间人改写都会导致两端密钥不一致并失败关闭。
- 信令服务器只能转发密文公钥/能力/候选；不能伪造 `select/commit`。可选 PSK
  （`signaling_ticket` 作为 HKDF salt/IKM 混合）抵御信令层冒充。
- 密码套件协商：`X25519_HKDF_SHA256` 必选，未来可加 `X25519MLKEM768`；AEAD 由
  `KcpAuthProvider` 适配器声明支持列表（AES-128-GCM / ChaCha20-Poly1305），双方取字典序
  交集第一个；无交集回 `kNoCommonSuite`，不降级到明文。

### 5.2 KCP conv 与 session_tag

- 复用 v4.03 `KcpSessionRegistry`：发起方高位 `a`、响应方低位 `b`，在 `offer`/`answer`
  阶段各带候选分量，`confirm/commit` 后生成 `conv = (a << 16) | b` 并 `Activate`。
  registry 中保存 `peer_id`、`session_token`，供 `ConfigureMigration` 使用。
- `session_tag = LE32(HKDF(k_migrate, "kcp-tag" || conv)[0..4])`（或独立 CSPRNG 后经加密通道
  绑定），写入会话上下文；密文模式不在线上携带，`kPlainTag` 模式才写入 4 字节头。
- 过渡兼容：旧节点仍可走 UVKC Ping/Pong；新节点在 UVNP `commit` 成功后直接用协商结果
  激活 `KcpSessionRegistry`，避免二次握手。UVKC 保留为 legacy/独立探测。

### 5.3 QUIC 连接标识与迁移能力

- 客户端生成 8–16 字节随机 `initial_scid`/`dcid`，`answer` 返回服务器 `scid` 与
  `stateless_reset_token`；所有 CID 由 `k_c2s`/`k_s2c` 派生校验或绑定到 transcript，避免
  跨会话复用。
- QUIC 原生承担 TLS 1.3、丢包恢复与 `PATH_CHALLENGE/PATH_RESPONSE` 路径验证；UVNP 只负责
  "选 QUIC 还是 KCP、选哪条候选路径、何时迁移"的业务决策，不重复实现 QUIC 的拥塞控制。
- 同一 UDP 节点优先单端口复用：按包首字节/signature 分派 STUN、UVNP、UVKC、KCP/UVKE 与
  QUIC 长/短头；若 msquic 适配器无法共享外部 socket，则规划阶段允许 QUIC 使用独立端口，
  `P2pCandidate` 同时广告 KCP port 与 QUIC port，并在 `offer` 中显式标注端口族。

---

## 6. 候选探测：UVNP Ping/Pong 流程

### 6.1 报文格式（固定头 ≤ 96 字节）

| 字段 | 宽度 | 说明 |
| --- | --- | --- |
| `magic` | 4B `"UVNP"` | 与 STUN/UVKC/UVKE 区分 |
| `version` | 1B | 1 |
| `type` | 1B | `kPing=1` / `kPong=2` / `kPathChallenge=3` / `kPathResponse=4` |
| `flags` | 2B | nomination、relay、trickle 等 |
| `session_id` | 8B LE | 协商会话 |
| `path_id` | 4B LE | 候选对编号 |
| `txid` | 8B LE | 每次探测唯一，Pong 原样回显 |
| `challenge` | 8B LE | CSPRNG，Pong 原样回显并参与 MAC |
| `priority` | 4B LE | 候选优先级（host > srflx > relay） |
| `ttl_ms` | 4B LE | 最大存活/应答窗口 |
| `payload_len` | 2B LE | 附加 TLV（如 measured RTT） |
| `mac` | 16B | HMAC/AEAD 标签，使用 `k_path`，绑定以上全部字段与 `session_id` |

Ping 只带固定头+可选 TLV；Pong 大小不超过 Ping+64 字节，防止放大。收到无 cookie 的首包可
回 `COOKIE_CHALLENGE`（由 `k_cookie` 计算）或限速丢弃，未通过前不分配候选状态。

### 6.2 流程

1. 收到 Offer/Answer 后，双方按其候选列表做笛卡尔积（最多 `max_pairs=64`），按
   `(priority, transport_mask)` 排序；对每个 pair 并行发 Ping（同一 pair 200ms 重试，最多
   3 次，总预算 `check_timeout_ms=3000`）。
2. 验证 `mac`、`session_id`、`txid`、TTL；通过后记录 `rtt_ms`、`loss`、`from` 实际反射地址
   （NAT 映射后的地址），回 Pong；若对端为 controlled/answerer 且需要 nomination，带
   nomination flag。
3. 双方各自得到 `PathSet`（verified/direct/relay/RTT/丢包），用第 4 节算法选主路径。主路径
   必须在双方 PathSet 中一致；不一致时以 offerer 的 `select` 为准，answerer 不接受则 abort。
4. 选中的 pair 在数据面开始前再做一次带 `k_migrate` 的轻量确认（或直接由 KCP 首包密文认证 /
   QUIC 握手成功确认），进入 `ESTABLISHED`。
5. 探测期间只发固定大小 Ping，不建立应用连接；每 `(session_id, remote)` 设置令牌桶（如
   100 pps / 32KB 突发），失败 pair 进入 30s 冷却避免打洞风暴。

### 6.3 NAT 与 relay 回落

- host/srflx 候选同时用于直连探测；若直连全部失败、双方允许 relay 且存在 TURN/中继候选，
  以 `flags=relay` 探测中继地址，按额外 `relay_cost` 降低评分；中继不可用则回
  `kNoViablePath`，不退回未认证明文。
- 探测包与数据包共享 UDP socket，源地址变化时先以 UVNP Ping 验证新路径，不直接把业务
  数据迁过去。

---

## 7. 连接迁移协议

### 7.1 触发条件

- 收到已认证数据包来自新 `from` 地址（KCP 密文：认证通过；KCP 明文：Tag 匹配；QUIC：
  原生迁移帧/源地址变化）；
- 业务层 hint（Wi-Fi/蜂窝切换）或路径质量劣化（RTT 连续 3 个窗口升高 >50%、丢包 >10%）；
- 仅允许一个"迁移发起角色"（默认 offerer/client）同时发起，避免双向竞争；answerer 只能在
  收到带认证的 PathChallenge 后响应。

### 7.2 KCP 迁移

直接复用 v4.04：
- 密文：AEAD 认证成功 → KCP 序列号窗口/防重放（`KcpSequenceWindow`）→ 2s 限流 →
  更新 `primary_remote`；后续发送/重传/ACK 使用新地址。
- 明文 Tag：`kcp_plain_auto_migrate=true` 时 Tag 匹配 + 窗口 + 限流才迁移；关闭时拒绝并
  计数 `migrate_refused_plain`；Tag 错误计 `migrate_invalid_tag`。
- 数据面首包/FIN 兼容边界保持不变；新地址必须先通过 UVNP PathChallenge 或同一认证路径。

### 7.3 QUIC 迁移

- 适配器暴露 `quic::Connection::ValidatePath(Endpoint, token)` 与 `Migrate(Endpoint)`；
  优先使用 msquic 原生 `PATH_CHALLENGE/PATH_RESPONSE` 和 CID 轮换，不在 uvpp 重复实现 QUIC
  加密/拥塞控制。
- 迁移前若 msquic 需要先探测：发送 UVNP `PathChallenge`，对端回 `PathResponse` 后再调用
  `Migrate`；迁移期间旧路径保留 `keepalive/standby` 窗口，连续失败回退旧路径并记录
  `migration_rollback`。
- 新 CID 绑定 `k_migrate` 派生值；`stateless_reset_token` 随 CID 轮换更新。

### 7.4 统一约束

- 同一会话最小迁移间隔默认 2000ms；单会话每 10s 最多 3 次迁移；超过进入 `MIGRATION_HOLD`
  并回退全量重新协商。
- 切换原子性：`primary_remote`/QUIC 路径/拥塞窗口/重传队列一次性切换到新路径；旧的
  KCP 未确认队列保留并在新路径重传，不丢数据。
- 指标：`migrate_secure`/`migrate_tag`/`migrate_refused_plain`/`migrate_invalid_tag`
  （KCP，已有 `ScenarioMetrics` 字段） + `migrate_quic`/`migrate_rollback`/
  `path_probe_rtt_ms`/`path_probe_loss`；全部按 `(tag, transport)` 桶。
- 安全：未认证/明文关闭/Tag 错/窗口外/重放/限流全部 drop 并计数；迁移失败不能降级到
  `kPlain`，只能回退旧路径或重新协商。

---

## 8. 状态机

```
IDLE -> OFFER_SENT -> OFFER_RECEIVED -> ANSWER_SENT
     -> CANDIDATES_READY -> CHECKING (parallel UVNP Ping/Pong)
     -> SECURED (ECDH/HKDF) -> SELECTED -> COMMITTING
     -> ESTABLISHING (KCP Adopt / QUIC handshake) -> CONNECTED
CONNECTED -> MIGRATING (path validate) -> CONNECTED | MIGRATION_HOLD -> CONNECTED
任意状态 -> FAILED / ABORTED / CLOSED (取消/超时/鉴权失败/无公共套件)
```

超时：Offer/Answer 5s，单 pair Ping 200ms×3，全体 CHECKING 3s，COMMITTING 2s，总握手 15s
（可配置）；所有 timer 用 `Loop` 内 `Timer`/`SleepFor`，取消统一走 `CancelToken` 与
`defer`/RAII 清理，禁止泄漏候选会话与 key。

---

## 9. 对外 API 与编译开关

拟新增头文件：

- `include/uvpp/p2p_negotiate.h`：`P2pTransport`、`P2pSecurityMode`、`P2pCapability`、
  `P2pCandidate`、`P2pOffer/P2pAnswer/P2pSelect`、`P2pSelectionPolicy`、
  `P2pNegotiationOptions`、`P2pNegotiationSession`（协程化 `Start/HandleSignal/Accept/
  Select/Commit/Migrate/Cancel`，纯错误码，无裸指针）。
- `include/uvpp/p2p_path.h`：`CandidatePair`、`PathSet`、`PathProbe`（UVNP Ping/Pong 编解码与
  评分）、`PathManager`（迁移协调、降级/回滚）。
- `include/uvpp/p2p_transport.h`：`P2pDataTransport` 抽象（`DialKcp`/`DialQuic`/`Migrate`/
  `Send/Recv`），KCP/QUIC 两个适配器；`KcpAuthProvider` 复用 v4.04。

编译开关：

- `UVPP_P2P_NEGOTIATION`（默认 ON）：UVNP 编解码、状态机、选型、路径探测；
- `UVPP_P2P_QUIC`（默认 OFF，依赖 `UVPP_QUIC`）：QUIC 数据面适配器；
- `UVPP_KCP_CONV_MIGRATION`（已有）：KCP 侧 conv/Tag/迁移；
- `UVPP_P2P_RELAY`（默认 OFF）：中继候选与 TURN 回落。

所有配置有验证：非法能力组合、缺失 X25519 适配器、`require_secure` 与 `kPlain` 冲突、
`max_pairs=0` 等一律 `UV_EINVAL`/`UV_ENOTSUP` 并 fail closed。

---

## 10. 分版本排期（v4.06–v4.10）

### v4.06 — UVNP 消息层、能力交集与确定性选型
- 新增 `p2p_negotiate.h/.cc`：Offer/Answer/Candidate/Select/Commit 编解码（固定上限、
  version/flags、未知可选 TLV 透传）、规范序列化（canonical transcript）；
- 实现能力交集、策略过滤、整数评分与 tie-break 选型；`P2pSelectionPolicy` 与默认权重表；
- 单元测试：每类报文逐字节往返/截断/越界/未知版本、选型矩阵（QUIC/KCP × AEAD/Tag/Plain）、
  双方独立计算一致、无公共套件/require_secure 失败关闭、乱序/重复/超时清理。

### v4.07 — UVNP Ping/Pong 候选探测与 PathSet
- 新增 `p2p_path.h/.cc`：固定头 UVNP Ping/Pong/PathChallenge/PathResponse、`k_path` MAC、
  cookie/防放大、令牌桶、并发 pair 探测（200ms×3，3s 预算）；
- `PathSet` 统计 RTT/丢包/直连/中继/transport_mask；按评分选主备路径；Trickle candidates；
- 单元 + 回环 UDP 集成：同一 socket 多候选探测、NAT 映射回显地址、失败 pair 冷却、
  无可行路径 `kNoViablePath`、放大量/速率限制；
- 真实双 `p2p::Socket` 跨 loop 打洞并回显测试（KCP 候选）。

### v4.08 — 密钥调度与 KCP 数据面统一接入
- 新增 `KcpAuthProvider` 的 X25519+HKDF-SHA256 适配器（或可插拔密码适配器接口）；
  transcript hash、角色方向密钥、`k_path/k_migrate/k_cookie/k_confirm` 派生；
- KCP 适配器：用 UVNP commit 的 conv/a/b/tag/token 激活 `KcpSessionRegistry`，调用
  `KcpStream::ConfigureMigration`/`KcpListener::ConfigureMigration`，支持 KCP AEAD 与
  PlainTag 两条路径；UVKC 作为 legacy 保留；
- 测试：双方密钥一致、篡改 Offer/Answer/候选/选型导致密钥不一致并关闭、PSK 错误失败、
  KCP AEAD/Tag 端到端收发与迁移、旧 raw 兼容。

### v4.09 — QUIC 适配器、选型落地与 QUIC 迁移
- `p2p_transport.h` 定义 `P2pDataTransport`；KCP/QUIC 适配器；QUIC 使用 msquic
  （`UVPP_QUIC` + `UVPP_P2P_QUIC`）：
  - 协商 CID/SCID/重置 token，TLS 1.3 验证，`UVNP select/commit` 后建连；
  - 支持 `QUIC+kTransportNative` 与 `QUIC+kAead` 双模式（若适配器可提供 payload 信封）；
  - QUIC 路径验证/迁移：UVNP PathChallenge 或原生 PATH_CHALLENGE，失败回滚旧路径；
- 选型测试：Offer/Answer 能力矩阵、路径 RTT/丢包注入后的选型变化、QUIC 失败回退 KCP、
  KCP 失败回退 QUIC（策略允许时）、QUIC 迁移与回滚。

### v4.10 — 集成、示例、全矩阵收口
- 新增 `examples/p2p_negotiate.cc`：信令模拟 + 多候选 Ping/Pong + 能力协商 + KCP/QUIC
  选型 + 迁移/拒绝统计；`deploy_scenarios` 增加打洞建连路径；
- 接入 `p2p::Socket` 单端口分用与 `transport::ConnectionManager`/`ScenarioMetrics`
  （`migrate_quic`/`migrate_rollback`/`path_probe_*`）；
- fuzz/畸形报文预算（固定头解析、unknown TLV）、2000 次并发协商/取消/超时泄漏检查；
- 默认/插件构型全量测试、Windows/Android/macOS 对象编译、四种链接矩阵、无 QUIC/无 OpenSSL
  构型编译；更新 README/CHANGELOG/DESIGN/本计划并标记落地。

---

## 11. 风险与缓解

| 风险 | 缓解 |
| --- | --- |
| 信令通道被劫持篡改 Offer/Answer/选型 | ECDH 密钥绑定 transcript，select/commit 带 `k_confirm` MAC；PSK/签名票据可选；校验失败 fail closed |
| 打洞反射/放大攻击 | UVNP Ping 固定小包 + cookie 挑战；每会话/每源令牌桶；Pong 不大于 Ping+64B；未知 session 限速 |
| 两端选型结果不一致 | 固定整数权重、明确 tie-break、offerer `select` 锁定 + answerer `commit`；不一致 abort |
| 迁移被伪造包触发 | 密文先认证、明文 Tag 先匹配 + 序列号窗口 + 限流；QUIC 用 PATH_CHALLENGE；只允许单角色发起 |
| 迁移丢数据/长时间中断 | 保留旧路径与未确认队列；新路径验证通过后原子切换；失败回滚；连续失败进入 MIGRATION_HOLD 重新协商 |
| QUIC 与 KCP 共用端口/双栈兼容 | 先支持独立端口候选并显式广告；单端口分用按 magic/QUIC 头位分派；msquic 无法共享 socket 时允许双端口配置 |
| 明文 Tag 被误解为认证 | 默认 `kAead`/`kTransportNative`；`kPlainTag` 仅显式允许 + 文档标明安全边界 + 指标区分 refused/invalid |
| 复杂状态机泄漏候选/密钥 | 统一 `CancelToken` + `defer`/RAII + 超时器；每个状态限制候选数、pair 数、TTL；泄漏检查用例 |

---

## 12. 一句话计划

uvpp 以 UVNP 为统一控制面：Offer/Answer 交换能力（KCP/QUIC × AEAD/原生TLS/PlainTag/Plain）、
候选（host/srflx/relay）、X25519 公钥与业务策略；候选地址用带 MAC 的 Ping/Pong 并行探测并由
固定整数评分选出唯一 `(transport, security, path)`；transcript 绑定 ECDH/HKDF 派生密钥、KCP
conv/tag 或 QUIC CID；commit 后分别交给 KCP/QUIC 适配器承载；连接迁移先验证新路径再原子切换，
保留旧路径回滚，所有能力可编译关闭、按 tag 观测。
