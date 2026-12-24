# 统一 P2P 打洞建连与多传输协商规划（v4.06–v4.10）

> 状态：规划中。排期 **v4.06–v4.10**，接在 KCP conv/迁移计划（v4.03–v4.05）之后。
> 目标：在统一打洞建连协议（下称 **UVNP**，uvpp Negotiation Protocol）之上，同时支持
> **TCP / QUIC / KCP** 三种数据面与 **密文认证 / 传输原生 TLS / 明文 Tag** 安全模式；信令通道
> 与 P2P 数据面都按明确的加密传输优先级自动建连与回退，支持候选地址 Ping/Pong 探测、能力协商、
> 确定性选型、密钥/conv/tag/CID 协商以及连接迁移；策略插件化、可编译关闭，不把选路和业务偏好
> 写死进底座。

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
7. **信令并发竞速、P2P 三模式自适应、绝不自动明文**：信令通道固定把「QUIC 密文」与
   「TCP 密文」并发 Happy Eyeballs 竞速，先完成安全握手者留用、另一路立即取消，两者都失败才
   指数退避重试，不引入 WSS/KCP 常规回落；P2P 打洞后初始默认「QUIC 密文」，按丢包/抖动与
   10s 滞回在 `QUIC 密文 / KCP 密文 / KCP 密文+FEC` 三模式间协商切换；明文仅内网白名单手动
   开启，公网禁止自动选中。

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

### 2.2 信令通道：QUIC 密文 / TCP 密文并发 Happy Eyeballs 竞速（客户端 ↔ 中心服务器）

**固定候选只有两种：QUIC 密文、TCP 密文。并发竞速（Happy Eyeballs），谁先完成安全握手并
建立可用信令会话就用谁，另一路立即取消；两者都失败才按指数退避重试。不把 WSS、KCP 加入
常规回落。** 明文仅允许内网白名单显式配置，默认拒绝。

```cpp
enum class SignalingTransportKind : uint8_t { kQuic = 1, kTlsTcp = 2 };

struct SignalingEndpoint {
  Endpoint quic;                   // 可空：服务端未部署 QUIC 时仍保留 TCP 密文候选
  Endpoint tls;                    // TCP + TLS 地址；至少一个候选必须存在
  std::string server_name;         // TLS SNI / 证书主机名校验
  std::string alpn = "uvpp-signaling/1";
  std::shared_ptr<TlsContext> tls; // QUIC 与 TCP 共用信任根/证书校验策略
};

struct SignalingRacePolicy {
  std::chrono::milliseconds connect_timeout{3000};  // 单候选总超时
  std::chrono::milliseconds happy_eyeballs_delay{250}; // 粘性候选先发，另一候选错峰启动
  bool allow_plaintext = false;    // 仅内网白名单调试，默认 false
  std::chrono::milliseconds backoff_initial{500};
  std::chrono::milliseconds backoff_max{30000};
  double backoff_jitter = 0.2;
  std::chrono::milliseconds transport_cache_ttl{10min};
  int max_race_rounds = 0;         // 0 = 持续重试直到上层取消/总超时
};
```

**竞速流程**：

1. 同时准备两个候选任务：`RaceQuic`（QUIC + TLS 1.3，验证证书链/主机名/有效期/ALPN，
   可叠加 mTLS 与信令票据鉴权）与 `RaceTlsTcp`（TCP + TLS 1.2/1.3，同样的证书/主机名/ALPN
   校验与票据鉴权）。任一候选出现确定性失败（拒绝连接、TLS 校验失败、不支持）立即启动另一
   候选；否则未命中缓存时两路同时发起（Happy Eyeballs 语义下也可以按 `happy_eyeballs_delay`
   错峰，避免同时打满连接）。
2. **胜者判定**：以「TLS 安全握手完成 + 信令会话建立/鉴权成功」为准，而不只是 TCP 建连或
   UDP 可达。第一个完成者提交结果，另一个候选通过共享 `CancelSource` 立即取消；败者不再做
   业务 I/O，也不允许在后台重连。
3. **都失败**：一次竞速轮结束后按指数退避 `min(initial * 2^n, max)` + 抖动重试，受上层总
   deadline / `CancelToken` 约束；每一轮仍同时提供两个加密候选，不降级到 WSS、KCP 或明文。
4. **安全失败不绕过**：证书链/主机名/ALPN 校验失败属于安全失败，不得换另一个传输绕过；
   只有候选不可达/超时/服务端不支持时才由另一候选胜出。默认 `allow_plaintext=false`；
   明文仅内网白名单显式开启，且不进入常规选型/重试流程。
5. **传输记忆**：按 `(server_id, 解析后的端点集合)` 缓存最近一次胜出的 `SignalingTransportKind`
   （默认 TTL 10min）。下次重连把缓存类型作为粘性首选：先启动该类型，经过
   `happy_eyeballs_delay` 或它直接失败后再启动另一类型，仍然先完成安全握手者胜出；胜者更新
   缓存。缓存只影响起跑顺序，不允许跳过另一候选（除非上层配置了单候选）。服务端地址/证书
   变化时清空对应缓存。
6. **保活与失联**：QUIC 使用原生 idle timeout / keepalive 探测（msquic 的 idle/keep-alive
   配置，定时发送 PING/ACK；连续 idle timeout 触发关闭）；TCP 使用应用层 PING/PONG 心跳
   （固定间隔、连续 N 次超时判定失联）。任一传输失联都关闭当前信令会话，下一次按上述竞速
   + 缓存偏好重连，业务会话状态通过 `resume`/`seq` 重对齐恢复。
7. **指标**：按 `(tag, transport)` 记录 `signaling_race_started`、
   `signaling_race_winner{transport}`、`signaling_race_cancelled{transport}`、
   `signaling_race_failed{reason}`、`signaling_backoff_total`、`signaling_cached_preferred_hit`、
   `signaling_keepalive_timeout`、`signaling_dial_rtt_ms`；日志明确标注当前传输与是否命中缓存。

服务端同时监听 QUIC 与 TLS/TCP（或配置中心只下发其中一种，此时另一候选直接被剔除）；信令帧、
鉴权、路由与会话状态和底层传输解耦，两种传输共用同一套 `signaling::Session`。

---

## 3. 能力模型与协商字段

### 3.1 传输与安全模式

```cpp
enum class P2pTransport : uint8_t { kKcp = 1, kQuic = 2, kTcp = 3 };

enum class P2pSecurityMode : uint8_t {
  kAead = 1,            // 业务层 AEAD/HMAC 信封（KCP 默认；QUIC/TCP 可选双保险）
  kTransportNative = 2, // QUIC TLS 1.3 或 TCP TLS 1.2/1.3 传输保护，业务层不套信封
  kPlainTag = 3,        // KCP 明文 + 4 字节 session_tag（受控内网，仅显式允许）
  kPlain = 4,           // 无认证明文（仅显式 loopback/调试，公网策略默认拒绝）
};

enum class P2pDataMode : uint8_t {
  kQuicCipher = 1,   // 初始默认：QUIC + TLS 1.3（或叠加业务 AEAD）
  kKcpCipher = 2,    // 弱网兜底：KCP + 密文认证
  kKcpCipherFec = 3, // 恶劣链路：KCP 密文 + KCP 内置可选 FEC
};

struct P2pCapability {
  P2pTransport transport;    // kTcp 仅用于可选公网直连快速路径，不作为 UDP 打洞后常规回落
  P2pSecurityMode security;
  bool supports_migration;   // QUIC CID 迁移 / KCP secure-or-tag 迁移
  bool supports_relay;       // 是否可经 TURN/中继降级
  bool supports_fec;         // 是否支持 KCP 内置可选 FEC（密文 + FEC 模式）
  uint8_t preference;        // 本端偏好 0..255，越高越优先（只在同层/同模式内比较）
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
host/srflx/relay 并新增 `reachability`（`kDirectPublic`/`kReflexive`/`kRelay`）与
`direct_public` 标志：

- `kTcp` 只允许绑定在 `reachability == kDirectPublic` 且探测确认可从对端直接访问的候选上
  （全局单播公网 IP 或双方确认的直连地址），避免对私网/中继地址做无意义 TCP 尝试；
- 同一个 UDP 候选可经 `transport_mask` 同时支持 KCP/QUIC，避免重复打洞；`kTcp` 使用独立
  TCP 端口候选，由 Offer/Answer 明确列出 `quic/tcp/kcp` 端口族；
- 公网直连判定不能只看字符串：必须结合 `Endpoint::IsPublicUnicast()` 语义 + STUN/TURN
  映射证据或对端信令声明 + 实际 TCP/TLS 握手结果，未验证的候选不进入 `kDirectPublic`。

### 3.3 版本与兼容

- 所有 UVNP 结构带 `uint8_t version` 与 `flags`；未知可选 TLV 字段必须保留/忽略，未知必选位
  拒绝并回 `kUnsupportedSuite`。
- 旧 peer 未携带 UVNP 能力时，按现有 raw KCP/静态配置路径处理，不触发自动升级。

---

## 4. P2P 数据通道：起步模式、链路自适应与滞回

**P2P 打洞打通后（UDP 数据面）只有三种可选模式：`QUIC 密文`、`KCP 密文`、`KCP 密文 + FEC`。
初始默认 `QUIC 密文`；公网禁止自动选择明文。** 公网直连 TCP/TLS 属于打洞前的可选快速
路径（见 §5.4），不是打洞后三模式之一，也不作为三模式的常规回落。

### 4.1 模式能力交集与起步

1. 双方在 Offer/Answer 中声明 `P2pDataMode` 支持位图（含 `supports_fec`）。取交集：
   `QUIC 密文`要求 `UVPP_QUIC` 可用且双方支持 `kTransportNative`/`kAead`；
   `KCP 密文+FEC`要求双方都开启/支持 KCP 内置 FEC；`KCP 密文`是加密兜底。
2. 起步优先顺序：`QUIC 密文` →（若 QUIC 不可用/握手失败）`KCP 密文`；
   若起始测量已处于恶劣链路（丢包 ≥20%）且双方支持 FEC，则直接进入 `KCP 密文+FEC`。
   任一步目标模式不在交集内就跳到下一个可用模式，不协商未声明模式。
3. 同一模式内的候选路径按固定整数评分选主备（RTT、丢包、中继成本、偏好），
   平局按 `preferred_order`、`tie_breaker`、枚举序决定，确保双方独立计算结果一致：
   ```
   score = migration_bonus * 10000
         + preference_local * 1000 + preference_remote * 1000
         + latency_bucket * 200 + loss_bucket * 100 - relay_cost
   ```
4. 发起方发 `select` 锁定 `(mode, path_id, security)`，响应方校验能力交集后回 `commit`；
   不一致或目标模式不支持则 `abort(kUnsupportedMode)`，不启用数据面。

### 4.2 链路质量自适应切换（带滞回，防乒乓）

链路质量使用短窗口（如 2s）EWMA/滑动统计：`loss` 为丢包率，`jitter_ms` 为 RFC 3550
抖动；由 offerer/client 单方发起 `mode_switch`，answerer 校验目标模式能力后 ACK，双方按
同一 ACK 切模式，避免两端同时决策造成抖动。

| 链路档位 | 判定条件（满足其一） | 动作（当前为 QUIC 密文时） |
| --- | --- | --- |
| 优质 | `loss < 3%` 且 `jitter < 30ms` | 保持 QUIC 密文；若已在 KCP 系列，见下方 10s 滞回 |
| 中等弱网 | `3% ≤ loss < 8%` 或 `30ms ≤ jitter < 80ms` | 保持 QUIC 密文（不因短时波动切换） |
| 弱网 | `loss ≥ 8%` 或 `jitter ≥ 80ms` | 切 `KCP 密文`（双方不支持则保持当前可用模式） |
| 恶劣链路 | `loss ≥ 20%` | 切 `KCP 密文 + FEC`（双方支持 FEC；否则 `KCP 密文`） |

- **切回 QUIC 的强滞回**：当前已在 `KCP 密文` 或 `KCP 密文+FEC` 时，必须**持续 10s** 稳定
  满足优质指标（`loss < 3%` 且 `jitter < 30ms`）才允许发起切回 `QUIC 密文`；中途任一窗口
  不满足即重置 10s 计时。目标模式必须在双方能力交集内，不支持则跳过保持现状。
- **FEC 退档滞回**：从 `KCP 密文+FEC` 降到 `KCP 密文` 不应由单窗口触发；默认要求丢包连续
  10s 低于 12%（可配置）且无恶化趋势；随后仍须再满足 10s 优质指标才可回 QUIC。
- **最小驻留时间**：任何模式切换后至少驻留 5s 才评估下一次升级/降级，避免刚切就回切；
  所有阈值/窗口/驻留时间都随 Offer 下发并版本化，两端一致。
- **切换步骤**：发送 `mode_switch` → 对端校验能力并回 `mode_switch_ack` → 新模式下确认
  可达（QUIC 完成路径验证 / KCP 完成认证首包）→ 原子切换主数据通道，旧通道保留短暂 standby
  以便失败回滚 → 释放旧模式资源；切换期间不丢已提交数据（未确认队列迁移或重放）。
- **迁移与安全**：QUIC 模式迁移使用原生 `PATH_CHALLENGE/PATH_RESPONSE`；KCP 模式迁移复用
  v4.04 认证 + 序列号窗口/防重放 + 限流逻辑。三种自动模式都要求加密；明文只允许内网白名单
  配置手动开启，公网自动流程禁止选择。

### 4.3 可选：公网直连 TCP/TLS 快速路径（打洞前）

- 若策略显式开启 `prefer_direct_public_tcp=true`，且 Offer/Answer 证明对端 address 是
  **已验证的可直接连公网单播 IP**（`kTcp + kTransportNative` 在能力交集内），可在 UDP 打洞
  之前先尝试 TCP+TLS/mTLS 直连；成功即建立 P2P 数据通道，使用统一 `Stream`/安全策略。
- 直连 TCP 失败（拒绝/TLS 校验失败/超时）只记为候选失败，随后进入 UVNP 打洞与上面的
  `QUIC 密文 → KCP 密文 → KCP 密文+FEC` 流程；TCP 不在打洞后的三模式内做常规回落。
- 对私网/反射/NAT 后地址不生成 `kTcp` 候选；证书校验失败不得无 TLS 直连。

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

### 5.4 可选公网直连 TCP/TLS（打洞前快速路径）

- `kTcp` 候选仅在 `kDirectPublic` 且策略 `prefer_direct_public_tcp=true` 下参与；客户端与
  服务端复用 uvpp 现有 `TcpStream` + `TlsStream`，ALPN 建议 `uvpp-p2p/1`。默认验证服务端
  证书/主机名；双向认证（mTLS）由策略 `require_mtls` 控制。证书校验失败直接判该 TCP 候选
  失败并回退 UDP 打洞 + QUIC/KCP 三模式流程，不得无 TLS 直连。
- TCP 数据面也接入统一 `Stream` 抽象与 `P2pDataTransport` 适配器；取消/超时/限速/指标与
  QUIC/KCP 一致。TCP 的「加密」可以是传输层 TLS，也可以叠加业务层 `kAead`（由能力协商
  决定）；默认至少有一层认证加密。
- 若对端只有私网/反射地址（NAT 后不可直接入站），不生成 `kTcp` 候选，直接进入 UDP 打洞与
  `QUIC 密文 → KCP 密文 → KCP 密文+FEC` 流程。

### 5.5 KCP 密文 + FEC 模式（FEC 为 KCP 内置可选功能）

- **FEC 是 KCP 协议栈内置的可选功能，不是 uvpp 应用层的独立 `fec::` 编解码外挂。**
  `KCP 密文 + FEC` 模式在 KCP 会话内部启用其可选 FEC（与 KCP 分片/重传/拥塞控制同层协作），
  业务层仍然只看到统一 `KcpStream`；密文认证信封位于 KCP 数据报之外，先由 KCP 内置 FEC
  生成/恢复数据与校验分片，再对需上线的数据报做密文认证。不要把它实现成「在密文里再做一遍
  应用层 FEC」或绕过 KCP 自身的 ARQ。
- 运行时通过 `KcpOptions` 的可选 FEC 配置开关启用（默认关闭；参数如 `(data, parity)` 随
  UVNP 能力协商下发，建议默认 10:2、开销上限 30%）；当前 vendored KCP 若未编译内置 FEC，
  由 v4.08 在 KCP 适配层以编译开关接入其内置可选 FEC，不支持的构建直接拒绝该模式。
- 仅在双方 `supports_fec` 且处于恶劣链路（丢包 ≥20%）时自动启用；中等丢包稳定后按 §4.2
  滞回退出。旧对端或未启用 KCP 内置 FEC 的构建保持 `KCP 密文`，不发送 FEC 格式包；密文认证
  失败的分片在进入 KCP/FEC 恢复前即被丢弃，不得用伪造分片污染 FEC 解码状态。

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

- `UVPP_P2P_NEGOTIATION`（默认 ON）：UVNP 编解码、状态机、选型、路径探测，以及信令通道
  `SignalingTransportDialer`（QUIC → TLS/TCP 优先级）；实际 QUIC 协议依赖 `UVPP_QUIC`；
- `UVPP_P2P_QUIC`（默认 OFF，依赖 `UVPP_QUIC`）：QUIC 密文数据面适配器（初始默认模式）；
- `UVPP_P2P_TCP`（默认 ON，依赖 `UVPP_TLS`）：可选公网直连 TCP/TLS 快速路径（打洞前）；
- `UVPP_KCP_FEC`（默认 OFF，随 KCP 内置可选 FEC 启用）：`KCP 密文 + FEC` 模式；由 KCP 内置 FEC 提供，不依赖 uvpp 独立应用层 `fec::` 模块；
- `UVPP_KCP_CONV_MIGRATION`（已有）：KCP 侧 conv/Tag/迁移；
- `UVPP_P2P_RELAY`（默认 OFF）：中继候选与 TURN 回落。

所有配置有验证：非法能力组合、缺失 X25519 适配器、`require_secure` 与 `kPlain` 冲突、
`max_pairs=0` 等一律 `UV_EINVAL`/`UV_ENOTSUP` 并 fail closed。

---

## 10. 分版本排期（v4.06–v4.10）

### v4.06 — UVNP 消息层、能力交集、确定性选型与信令通道优先级
- 新增 `p2p_negotiate.h/.cc`：Offer/Answer/Candidate/Select/Commit 编解码（固定上限、
  version/flags、未知可选 TLV 透传）、规范序列化（canonical transcript）；
- 实现能力交集、策略过滤、整数评分与 tie-break 选型；`P2pSelectionPolicy` 与默认权重表；
  按 T0 公网 TCP/TLS → T1 QUIC（TLS/AEAD）→ T2 KCP+AEAD → T3 PlainTag 分层选型；
- 新增 `signaling_transport.h/.cc` 的并发竞速拨号器：QUIC 密文与 TCP/TLS 密文 Happy Eyeballs
  竞速，先完成安全握手者留用、另一路立即取消；都失败指数退避；成功类型缓存为下次粘性首选；
  QUIC 原生 idle 探测与 TCP 应用层 PING/PONG 保活；不加入 WSS/KCP 常规回落；
- 单元测试：每类报文逐字节往返/截断/越界/未知版本、P2P 三模式能力交集与起步选型、双方独立
  计算一致、无公共套件/require_secure 失败关闭、乱序/重复/超时清理；信令竞速胜者唯一、
  败者取消、单候选失败不等待超时、双失败退避、缓存粘性、保活超时重连、无明文默认回退。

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
  PlainTag 两条路径；接入 `KCP 密文 + FEC`（启用 KCP 内置可选 FEC，按模式能力协商与编译开关控制）；
  UVKC 作为 legacy 保留；
- 测试：双方密钥一致、篡改 Offer/Answer/候选/选型导致密钥不一致并关闭、PSK 错误失败、
  KCP AEAD/Tag 端到端收发与迁移、KCP 内置可选 FEC 的丢包恢复、篡改包不进入 FEC 解码器、旧 raw 兼容。

### v4.09 — QUIC/可选 TCP 适配器、三模式自适应切换与迁移
- `p2p_transport.h` 定义 `P2pDataTransport`；KCP/QUIC 适配器与可选公网直连 TCP/TLS
  快速路径；QUIC 使用 msquic（`UVPP_QUIC` + `UVPP_P2P_QUIC`）：
  - 协商 CID/SCID/重置 token，TLS 1.3 验证，`UVNP select/commit` 后建连；
  - 支持 `QUIC+kTransportNative` 与 `QUIC+kAead` 双模式（若适配器可提供 payload 信封）；
  - QUIC 路径验证/迁移：UVNP PathChallenge 或原生 PATH_CHALLENGE，失败回滚旧路径；
- 实现链路质量监控与模式切换状态机：默认 QUIC 密文起步；丢包/抖动四档阈值、弱网切 KCP 密文、
  恶劣切 KCP 密文+FEC、KCP 系列持续 10s 优质才回 QUIC、FEC 退档滞回、能力交集跳过与
  offerer 单方 `mode_switch` 协调；
- 选型测试：三模式能力矩阵、丢包/抖动注入驱动切换与防乒乓滞回、QUIC 不可用回退 KCP、
  KCP+FEC 模式切换与失败回滚、可选 TCP 直连失败后进入打洞流程、QUIC 迁移与回滚。

### v4.10 — 集成、示例、全矩阵收口
- 新增 `examples/p2p_negotiate.cc`：信令模拟（QUIC/TCP 密文并发竞速与胜者缓存）+ 多候选
  Ping/Pong + 能力协商 + P2P 三模式（QUIC 密文 / KCP 密文 / KCP 密文+FEC）与滞回切换 +
  迁移/拒绝统计；
  `deploy_scenarios` 增加打洞建连路径；
- 接入 `p2p::Socket` 单端口分用与 `transport::ConnectionManager`/`ScenarioMetrics`
  （`signaling_fallback_total`/`migrate_quic`/`migrate_rollback`/`path_probe_*`）；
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
| QUIC 被墙/超时导致信令建连慢 | QUIC/TCP 密文并发 Happy Eyeballs 竞速（先握手成功者留用，另一路立即取消），不串行等待；成功类型缓存为下次粘性首选；都失败指数退避；绝不降级明文/WSS/KCP |
| 链路抖动导致模式乒乓 | 固定 5s 最小驻留；KCP 系列必须持续 10s 满足优质指标才允许回 QUIC；FEC 退档需连续 10s 低于 12% 丢包；阈值版本化随 Offer 下发并双端一致执行 |
| 对私网候选误用 TCP 直连 | 可选公网直连快速路径只对 `kDirectPublic` 且策略显式开启的候选生成 `kTcp`；失败进入 UDP 打洞后的三模式流程，不作为打洞后回落模式 |

---

## 12. 一句话总表

| 通道 | 策略 |
| --- | --- |
| 信令（客户端 ↔ 中心服务器） | QUIC 密文、TCP 密文并发 Happy Eyeballs 竞速，先安全握手成功者留用、另一路立即取消；都失败指数退避；成功类型缓存为下次粘性首选；QUIC 原生 idle 探测、TCP 应用层 ping；不加入 WSS/KCP 常规回落 |
| P2P（UDP 打洞后） | 初始默认 QUIC 密文；在 `QUIC 密文 / KCP 密文 / KCP 密文 + FEC` 三模式间按丢包/抖动与滞回协商切换：优质/中等保持 QUIC，弱网（丢包 ≥8% 或抖动 ≥80ms）切 KCP 密文，恶劣（丢包 ≥20%）切 KCP 密文+FEC（FEC 使用 KCP 内置可选功能）；已在 KCP 系列须持续 10s 优质才回 QUIC；目标模式必须两端能力交集支持，否则跳过 |
| 迁移 | QUIC 原生 path validation；KCP 复用认证信封 + 序列号窗口/防重放 + 2s 限流 |
| 明文边界 | 公网禁止自动选型；仅内网白名单配置手动开启 |
