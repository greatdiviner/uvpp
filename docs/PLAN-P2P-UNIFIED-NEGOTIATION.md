# 统一 P2P 打洞建连与多传输协商规划（v4.06–v4.10）

> 状态：**v4.06–v4.08 已落地**（v4.06：UVNP v1 消息层/能力交集/确定性选型/信令竞速；v4.07：
> 单 UDP 主套接字、UVNP v2 公共头与 proto 子集、Binder/Probe/PMTU、PathSet 排名与冷却；v4.08：
> X25519+HKDF 密钥调度、Protobuf 信令分片、KCP 数据面与内置可选 FEC；默认构型 820 tests 全绿）；
> v4.06–v4.10 已全部落地，已并入最新「PCDN-P2P 单 UDP 主套接字 + Protobuf
> 载荷 + 统一报文格式」完整方案（见 §2.3）。排期 **v4.06–v4.10**，接在 KCP conv/迁移计划
> （v4.03–v4.05）之后。**v4.11 扩展已落地**：`UVPP_P2P_MULTI_SOCKET`（默认 OFF）提供
> `P2pSocketGroup` 高隔离/多网卡多 socket 可选路径，默认单 socket 行为不变。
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
         +--- p2p::UdpMainSocket 单 UDP 主套接字 ---+
         | STUN/TURN 原生报文 | UVNP 公共头私有报文 |
         | Binder/Probe/Negotiate -> 回调分发给 KCP/QUIC |
         +------------------------------------------+
```

### 2.1 统一消息分类

| 通道 | 报文 | 说明 |
| --- | --- | --- |
| 信令通道 | `offer` / `answer` / `candidate` / `select` / `commit` / `abort` | 走现有 `signaling::` 或业务长连接；Trickle candidate 可多次发送 |
| 打洞敲门 UDP | 公共头 + `TYPE_BINDER` 固定二进制 | 单 UDP 主套接字向候选地址发极简敲门包（整包 24–64B） |
| 候选地址 UDP | 公共头 + `TYPE_PROBE_PING`（Pong 置 response 位） | 对每个候选 `(ip,port,transport)` 探测 RTT/丢包/PMTU；可带 nomination |
| 协商控制 UDP | 公共头 + `TYPE_P2P_NEGOTIATE` Protobuf | Offer/Answer/候选增量/Select/Commit/Abort，载荷 ≤1200B |
| 数据面 UDP | 公共头 + `TYPE_KCP_PAYLOAD` / `TYPE_QUIC_PAYLOAD` | 选中后承载业务；主 socket 收包后回调喂入 KCP/QUIC 后端 |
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

## 2.3 最新完整方案：PCDN-P2P 统一 UDP 主套接字与报文规范（v4.07 起）

> 总原则：面向 PCDN-P2P，优先 NAT 穿透成功率；默认全部密文，公网不自动启用明文；复用单一
> 绑定 UDP 主套接字，兼容标准 STUN/TURN；严格区分标准协议报文与私有 P2P 报文，不修改公网
> 标准服务（公共 STUN、coturn 等）。

### 2.3.1 中心信令通道（客户端 ↔ 信令服务器）

- **传输优先级**：候选固定为 `QUIC-TLS`、`TCP-TLS`，并发竞速（Happy Eyeballs）；先安全握手
  成功的保留，另一路立即关闭；全部失败执行指数退避重试。不加 WSS/KCP 作常规回落。
- **传输记忆**：缓存本次胜出的传输类型（TTL 10min），下次重连优先尝试该类型，同时仍按
  `happy_eyeballs_delay` 进入竞速；胜者刷新缓存。
- **承载内容**：ICE 候选交换、peer 身份、token 下发、调度指令、资源索引同步、保活、错误回执。
  业务数据/大文件不走信令通道。
- **报文格式**：外层固定公共头（§2.3.2 `UvnpHeader`，信令使用独立 `msg_type` 区间）+ Protobuf
  载荷；单条信令 **≤ 4KB**（`body_len <= 4096`，超限 `UV_E2BIG`，不截断）。候选/索引超过
  4KB 时按序号分片为多条信令帧，或由业务通道拉取，不接受单帧无限增长。
- **保活**：QUIC 使用原生 idle 探测；TCP 使用应用层 ping/pong 心跳（复用
  `SignalingKeepalive` 计量），连续 N 次超时关闭会话并走竞速重连。

### 2.3.2 统一私有公共头与报文分派

所有 P2P 私有报文（包括信令帧）统一使用固定 20 字节公共头 `UvnpHeader`：

| 字段 | 宽度 | 说明 |
| --- | --- | --- |
| `magic` | 4B | 固定 `"UVNP"`（`0x55 0x56 0x4E 0x50`），与 STUN/UVKC/UVKE 区分 |
| `version` | 1B | `1` = v4.06 TLV 载荷（兼容保留）；`2` = Protobuf/固定二进制载荷 |
| `msg_type` | 1B | 私有消息类型（见下表）；信令区间 `0x20..0x3F` |
| `flags` | 2B LE | bit0=`kFlagProtobuf`、bit1=`kFlagCritical`、bit2=`kFlagResponse` 等 |
| `session_id` | 8B LE | 协商/信令会话 ID；信令握手前可为 0 |
| `body_len` | 4B LE | 后续载荷字节数；UDP 协商类 ≤1200，信令帧 ≤4096 |

私有 `msg_type` 枚举（UDP 数据通道）：

| 值 | 名称 | 载荷格式 | 上限 |
| --- | --- | --- | --- |
| `0x01` | `TYPE_BINDER` | 极简固定二进制（非 Protobuf）：session_id/txid/flags/challenge 等 | 整包 **24–64B** |
| `0x02` | `TYPE_PROBE_PING` | 固定简单结构（flags bit2 表示 Pong），链路质量/PMTU 探测 | 基线载荷 **≤1200B** |
| `0x03` | `TYPE_P2P_NEGOTIATE` | 公共头 + Protobuf（Offer/Answer/Select/Commit/Abort/候选增量） | 载荷 **≤1200B** |
| `0x04` | `TYPE_KCP_PAYLOAD` | 公共头 + KCP 原始报文，喂给对应 KCP 会话 | 由 KCP/PMTU 管理 |
| `0x05` | `TYPE_QUIC_PAYLOAD` | 公共头 + QUIC 原始报文，喂给 QUIC 后端 | 由 QUIC 栈管理 |
| 其他 | — | 未知类型直接丢弃并计数 `udp_drop_unknown_type` | — |

信令通道 `msg_type`（同公共头，Protobuf 载荷）：`0x20 HELLO/REGISTER`、`0x21 CANDIDATE_EXCHANGE`、
`0x22 PEER_IDENTITY`、`0x23 TOKEN_ISSUE`、`0x24 SCHEDULE_DIRECTIVE`、
`0x25 RESOURCE_INDEX_SYNC`、`0x26 KEEPALIVE_PING/PONG`、`0x27 ERROR_RECEIPT` 等；未知类型丢弃
（信令可靠流上可回错误回执，不崩溃）。

**Unified UDP Main Socket（核心）**：

- 单个 UDP socket，`bind` 固定本地端口（地址 `0.0.0.0` / `::`，双栈按需配置），**不 `connect`**，
  统一 `recvfrom` / `sendto`；所有 P2P 业务与 STUN/TURN 客户端流量复用这一个 socket，共用同一条
  NAT 映射，最大化对称 NAT 穿透成功率。
- **端口冲突与上报**：优先绑定配置的首选端口；`EADDRINUSE`/不可用时按配置顺序自动轮换备选端口
  区间；绑定成功后把**最终本地端口**通过回调/信令上报，并作为 ICE host 候选参与交换；轮换事件
  记 `socket_port_rotated` 日志/指标。
- **发送侧规则**：发给 STUN/TURN 服务器使用原生标准 STUN/TURN 报文，**不加私有头**；发给 P2P
  对端（binder/probe/negotiate/KCP/QUIC）统一携带私有公共头（STUN/TURN 内部封装在 UDP 发送
  函数最底层，不经私有头拼装）。
- **收包识别顺序（严格）**：
  1. 基础长度校验（短于公共头/STUN 最小长度的包直接丢弃）；
  2. 判断标准 STUN：前 4 字节为 `0x2112A442` → 交给 STUN/TURN 客户端，不进入私有解析；
  3. 不是 STUN：校验私有 magic `"UVNP"`，不匹配直接丢弃；
  4. magic 合法：校验 version/flags，读取 `msg_type` 分流到私有协议处理；
  5. 所有入口统一前置风控：每源/全局令牌桶频率限流、非法包丢弃、抗 UDP 洪水；粗筛在分配会话
     状态之前完成，会话级限流在分用之后执行；未知类型/畸形包只计数不分配资源。
- **回调分层**：KCP、QUIC 采用回调模式——收包由主 UDP 入口分发后喂入（`FeedDatagram`）；
  发包由传输栈回调上层 `SendFn`，统一经主 socket `sendto` 发出。KCP/QUIC 不各自持有独立
  socket/NAT 映射（除非显式启用下述可选独立端口，且默认关闭）。
- **默认不拆分控制/数据 socket**：双 socket 需要两次打洞，对称 NAT 失败风险更高；流量隔离
  靠收包后的有界队列、按 `(tag, priority)` 的统计与限流/WFQ 实现。预留可选扩展：后续高隔离、
  高吞吐、独立网卡队列场景可新增独立 socket（编译/配置开关默认 OFF），不是默认路径。

### 2.3.3 P2P 协商与传输动态策略（与 §4 一致，落到新报文）

- 通路打通后默认 `QUIC 密文`；可选三模式 `QUIC 密文 / KCP 密文 / KCP 密文+FEC`，仅在两端能力
  交集内选择；`P2P_NEGOTIATE` Protobuf 携带能力位图、候选增量、双方传输+安全模式、最终选型。
- 链路指标滑动窗口统计 + 滞回：优质（丢包<3% 且抖动<30ms）保持/切回 QUIC；轻微（3%≤丢包<8%
  或 30–80ms）保持 QUIC；弱网（丢包≥8% 或抖动≥80ms）切 KCP 密文；恶劣（丢包≥20%）切
  KCP 密文+FEC；已在 KCP 系列必须**持续 10s 稳定优质**才允许切回 QUIC；最小驻留 5s。
- 迁移：QUIC 用原生 Connection ID + `PATH_CHALLENGE/PATH_RESPONSE`（path validation）；KCP 用
  AEAD 认证 + 序列号窗口/防重放 + 限流校验（复用 v4.04）。
- 明文：公网禁止自动选择；仅内网白名单 + 配置显式开启；不满足即 `UV_EACCES` 失败关闭。

### 2.3.4 报文格式、大小限制与 Protobuf 载荷

| 报文 | 线格式 | 大小/约束 |
| --- | --- | --- |
| Binder 打洞敲门包 | 公共头 + 固定二进制（非 Protobuf） | 整包 24–64B，不携带列表/字符串 |
| 链路探测 ping/pong | 公共头 + 固定简单结构 | 保守基线载荷上限 1200B；PMTU 阶梯试探（如 1200→1024→512，超时/丢包回落），不依赖 IP 分片 |
| P2P 协商消息 | 公共头 + Protobuf | 载荷 ≤1200B；超大候选/索引列表经中心可靠信令通道分片传输，不放大 UDP 协商帧 |
| KCP / QUIC 载荷 | 公共头 + 原始报文 | 传输栈自行管理分片、PMTU、拥塞控制，业务层不干预 |
| STUN/TURN | 标准原生报文 | 遵循 RFC，不套私有头，不修改公网标准服务 |
| 信令帧 | 公共头 + Protobuf | 单条载荷 ≤4KB，超限 `UV_E2BIG` 或由上层分片 |

**Protobuf 线协议**：不引入 `libprotobuf`/`protoc` 运行时依赖（保持零新增第三方依赖）。在
`p2p_wire` 内置最小 proto3 wire 编解码器（varint、fixed32/64、length-delimited、oneof/嵌套
message、未知字段透传），以 `docs` 中的 `.proto` 契约文件为单一事实来源并生成逐字节 golden
测试；编码顺序规范化（字段号升序、未知字段保留策略明确）用于 transcript 哈希。核心消息：

```proto
syntax = "proto3";
package uvpp.p2p.v2;

message Endpoint { uint32 family = 1; uint32 port = 2; bytes addr = 3; string host = 4; }
message Candidate {
  uint32 id = 1; Endpoint endpoint = 2; uint32 priority = 3;
  uint32 transport_mask = 4; uint32 reachability = 5;
  bool direct_public = 6; uint32 relay_cost = 7;
}
message Capability {
  uint32 data_mode_mask = 1; uint32 security_mask = 2;
  bool migration = 3; bool relay = 4; bool fec = 5;
  uint32 preference = 6; uint32 protocol_version = 7;
}
message Offer {
  uint64 session_id = 1; uint64 nonce = 2; bytes key_share = 3;
  string peer_id = 4; string signaling_ticket = 5; Capability caps = 6;
  repeated Candidate candidates = 7; uint32 preferred_order = 8;
  uint64 expires_ms = 9; uint32 tie_breaker = 10;
}
message Answer {
  uint64 session_id = 1; uint64 nonce = 2; bytes key_share = 3;
  Capability caps = 4; repeated Candidate candidates = 5;
  repeated uint32 accepted_candidate_ids = 6; uint32 error = 7;
}
message Select { uint64 session_id = 1; uint32 path_id = 2; uint32 data_mode = 3;
  uint32 security_mode = 4; bytes transcript_hash = 5; bytes confirm_mac = 6; }
message Commit { uint64 session_id = 1; uint32 path_id = 2; uint32 data_mode = 3;
  uint32 error = 4; bytes confirm_mac = 5; }
message Abort  { uint64 session_id = 1; uint32 error = 2; string reason = 3; }
```

信令 Protobuf 载荷另含 `SignalingEnvelope`（`oneof` 上述控制/候选/身份/token/调度/索引同步/
保活/错误回执），单帧 body ≤4KB，分片字段 `part_index/part_count/message_id`；资源索引大列表
只走信令分片或业务通道。

**与 v4.06 已实现线格式的兼容演进**：v4.06 的 `UVNP` 固定 20B 信封 + TLV body（`version=1`）
保留解码器；v4.07 起新增 `version=2` 且 `flags` 置 `kFlagProtobuf`，body 为 Protobuf（上述
message）；`PeekP2pMessageType` 同时理解 v1/v2；v1→v2 字段一一映射并保留 golden 互通测试。
`UVPP_P2P_PROTOBUF_WIRE`（默认 ON）控制 v2 编解码；关闭时 encoder 退回 v1 TLV，decoder 仅接受
v1。未知版本/未知 critical 字段/未知 msg_type 一律拒绝或丢弃，绝不按猜测解析。

### 2.3.5 FEC 与分层约定

- FEC 是 **KCP 内置可选组件**，与 KCP 重传逻辑协同；不实现为全局 UDP 下层过滤器，避免干扰
  QUIC 拥塞控制判断。`KCP 密文+FEC` 只在 KCP 会话内启用；密文认证失败的分片在进入 KCP/FEC
  解码前丢弃。
- QUIC 不默认附加底层 FEC；若业务需要冗余纠错，放在 QUIC 上层应用层实现。
- KCP、QUIC 收包走主 UDP 入口回调分发，发包回调统一 `sendto`；`UVPP_KCP_FEC` 编译默认 ON
  （运行时由 `P2pKcpFecOptions.enabled` opt-in），未启用该编译开关的构建拒绝该模式并回退
  `KCP 密文`。

### 2.3.6 架构取舍、扩展与可观测性

- 默认单 UDP 主 socket；不采用“控制 socket + 数据 socket 分离”（两次打洞、对称 NAT 失败风险
  高）。流量隔离靠收包后有界队列、按 tag/priority 的 WFQ/限流、指标分桶。
- 预留高隔离/高吞吐/独立网卡队列的独立 socket 扩展配置（默认 OFF，且必须显式配置才启用）；
  QUIC 后端若无法共享外部 socket，不得静默切换双端口：仅允许显式 opt-in 的专用端口模式并
  在候选中明确广告端口族，默认构型要求 QUIC 支持回调收发包。
- 日志/指标：`stun_result`、`binder_tx/rx`、`punch_result`、`path_probe_rtt/loss`、
  `negotiate_selected_mode`、`mode_switch`、`migrate_*`、`socket_bind_port`、
  `socket_port_rotated`、`udp_drop_reason`、`negotiation_phase`；全部协商切换/链路指标/STUN 结果/
  打洞结果埋结构化日志，便于调参和排障；指标标签不得包含原始 IP/peer_id 等高基数字段。

### 2.3.7 整体流程顺序

1. 客户端建立信令通道（QUIC/TCP 并发竞速，胜者留用 + 缓存）；
2. 信令交换 ICE 候选，同时主 UDP socket 跑 STUN，拿到反射公网地址与最终绑定端口；
3. 发起 P2P binder 打洞（主 UDP socket，私有头 + 固定二进制 binder 包）；
4. 通路连通后，主 socket 上链路 ping/pong 探测，评估 RTT/丢包/抖动与 PMTU；
5. 两端通过 Protobuf `P2P_NEGOTIATE` 协商，选定传输模式（QUIC 密文 / KCP 密文 / KCP 密文+FEC）；
6. 业务传输持续采样链路指标，按丢包/抖动 + 滞回按需重协商切换模式；
7. 全程保活、链路校验、异常回落（不降级公网明文，不静默绕过安全失败）。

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
- 同一 UDP 节点**默认且优先**使用单一主套接字（§2.3.2）：先按前 4 字节识别标准 STUN
  (`0x2112A442`)，再按 `"UVNP"` 公共头 + `msg_type` 分派 Binder/Probe/Negotiate/KCP/QUIC；
  KCP/QUIC 采用回调收发，共用同一 NAT 映射。**不得静默为 QUIC 另开数据端口**：msquic 等
  后端若不能注入外部 socket，v4.09 只允许显式 opt-in 的专用端口模式
  （`UVPP_P2P_QUIC_DEDICATED_SOCKET`，默认 OFF），并在 `P2pCandidate` 显式广告端口族；
  默认构型只启用支持回调收发的 QUIC 后端，否则 QUIC 候选不可用并回退 KCP 密文。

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

### 6.1 报文格式（公共头之后固定 body；单包 ≤ 1200B 基线）

> v4.07 收口：`magic/version/type/flags/session_id` 由 §2.3.2 统一 20B `UvnpHeader` 承载
> （`msg_type=TYPE_PROBE_PING`，Pong 用 `flags` response 位），下表去掉重复字段后作为固定
> body 布局；旧 v4.06 草案仅作字段语义参考，不与最终线格式并存两套定义。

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
- `include/uvpp/p2p_wire.h`：`UvnpHeader` 固定 20B 编解码、私有 `msg_type` 枚举、Binder/Probe
  固定二进制结构、内置最小 proto3 wire 编解码器与全部 Protobuf 消息类型（无 libprotobuf 依赖）。
- `include/uvpp/p2p_udp.h`：`UdpMainSocket` 单 UDP 主套接字（固定端口优先/冲突轮换/最终端口
  上报、不 `connect`、`recvfrom/sendto`）、STUN/TURN 原生透传、严格收包识别与前置限流、
  `IRawDatagramSink` 回调分发（Binder/Probe/Negotiate/KCP/QUIC）与统一 `SendFn` 发包回调、
  可观测事件/计数。

编译开关：

- `UVPP_P2P_NEGOTIATION`（默认 ON）：UVNP 编解码、状态机、选型、路径探测，以及信令通道
  `SignalingTransportDialer`（QUIC → TLS/TCP 并发竞速）；实际 QUIC 协议依赖 `UVPP_QUIC`；
- `UVPP_P2P_UDP`（v4.07 新增，默认 ON，依赖 `UVPP_P2P_NEGOTIATION`）：单 UDP 主套接字、
  STUN/TURN 透传、私有公共头分用、Binder/Probe 回调收发；关闭时退回各自独立传输路径；
- `UVPP_P2P_PROTOBUF_WIRE`（v4.07 新增，默认 ON）：启用 `version=2` Protobuf 载荷编解码
  （内置最小 wire 实现，不引入 libprotobuf）；关闭时 encoder 回退 v1 TLV、decoder 仅收 v1；
- `UVPP_P2P_QUIC_DEDICATED_SOCKET`（v4.09 新增，默认 OFF）：显式允许无法共享主 socket 的
  QUIC 后端使用专用端口；开启才在候选广告端口族，绝不静默启用；
- `UVPP_P2P_MULTI_SOCKET`（v4.11 新增，默认 OFF，依赖 `UVPP_P2P_UDP`）：高隔离/多网卡场景可选独立数据 socket，
  `P2pSocketGroup` 管理唯一 `kControl` + 多个 `kData`/`kAux`，组内端点冲突/重名/控制 socket 保护全部 fail closed；
- `UVPP_P2P_QUIC`（默认 OFF，依赖 `UVPP_QUIC`）：QUIC 密文数据面适配器（初始默认模式）；
- `UVPP_P2P_TCP`（默认 ON，依赖 `UVPP_TLS`）：可选公网直连 TCP/TLS 快速路径（打洞前）；
- `UVPP_P2P_CRYPTO`（默认 ON，需 `UVPP_TLS || UVPP_FILTER_CRYPTO`）：X25519+HKDF-SHA256 密钥调度与 AES-256-GCM KCP provider；
- `UVPP_P2P_KCP`（默认 ON，依赖 `UVPP_P2P_UDP`/`UVPP_KCP`/`UVPP_KCP_CONV_MIGRATION`）：KCP 数据面接入 `UdpMainSocket`；
- `UVPP_KCP_FEC`（编译默认 ON，运行时可关，随 KCP 内置可选 FEC 启用）：`KCP 密文 + FEC` 模式；由 KCP 数据面内置 XOR-FEC 提供，不依赖 uvpp 独立应用层 `fec::` 模块；
- `UVPP_KCP_CONV_MIGRATION`（已有）：KCP 侧 conv/Tag/迁移；
- `UVPP_P2P_RELAY`（默认 OFF）：中继候选与 TURN 回落。

所有配置有验证：非法能力组合、缺失 X25519 适配器、`require_secure` 与 `kPlain` 冲突、
`max_pairs=0` 等一律 `UV_EINVAL`/`UV_ENOTSUP` 并 fail closed。

---

## 10. 分版本排期（v4.06–v4.10）

### v4.06 — UVNP 消息层、能力交集、确定性选型与信令通道优先级（✅ 已完成）
- 新增 `p2p_negotiate.h/.cc`：UVNP v1 固定 20B 信封 + TLV body，Offer/Answer/Candidate/Select/
  Commit/Abort 编解码、固定上限、version/flags、未知 critical TLV 拒绝/可选 TLV 透传、canonical
  transcript；能力交集、整数评分与 tie-break 选型、`P2pSelectionPolicy` 默认权重、T0 公网
  TCP/TLS → T1 QUIC → T2 KCP+AEAD 选型与明文拒绝；协商状态机（重复/乱序/nonce/超时/abort/cancel）；
- 新增 `signaling_transport.h/.cc`：QUIC 密文与 TCP/TLS 密文 Happy Eyeballs 竞速、胜者留用
  败者取消、安全失败不回落、指数退避+jitter、胜者类型 TTL 缓存粘性、QUIC idle/TCP 应用层告警
  计量、默认适配器编译开关；内部候选协程使用命名自由函数避免临时 lambda 协程帧悬空；
- 实测：默认构型 798 tests 全绿（含 `p2p_negotiate` 9 项 + `signaling_transport` 9 项）；
  `UVPP_P2P_NEGOTIATION=OFF` 构型可构建。已落地为 v4.6.0。

### v4.07 — 单 UDP 主套接字、统一报文头、Binder/Ping-Pong 与 PathSet（✅ 已完成）
- 新增 `p2p_wire.h/.cc`：`UvnpHeader` 固定 20B 编解码与私有 `msg_type` 枚举；
  `TYPE_BINDER` 24–64B 固定二进制；`TYPE_PROBE_PING/PONG` 固定简单结构 ≤1200B；内置最小
  proto3 wire 编解码器（varint/fixed/length-delimited/未知字段策略，**不引入 libprotobuf**），
  为 v2 `TYPE_P2P_NEGOTIATE` Protobuf 与信令 Protobuf 提供基础；`v1 TLV` 解码保留，
  `PeekP2pMessageType` 兼容 v1/v2，未知版本/critical 字段 fail closed；
- 新增 `p2p_udp.h/.cc`：`UdpMainSocket` 单 UDP socket（`0.0.0.0`/`::` 可配、固定首选端口 +
  `EADDRINUSE` 自动轮换备选端口、最终端口上报回调、不 `connect`、`recvfrom/sendto`）；
  发送侧 STUN/TURN 原生报文不带私有头、P2P 私有报文统一带公共头；
  收包严格顺序：长度 → STUN magic `0x2112A442` 透传 → 私有 magic → version/flags/msg_type
  分派 → 未知丢弃；入口每源/全局令牌桶前置限流、畸形包计数、抗 UDP 洪水；回调分发接口
  `IRawDatagramSink`（Binder/Probe/Negotiate/KCP/QUIC）与统一 `SendFn` 发包回调；
- 新增 `p2p_path.h/.cc`：Binder 打洞、候选 pair 并发探测（200ms×3、3s 预算、最大 64 pair）、
  PMTU 阶梯试探（1200 基线、逐级回落、不依赖 IP 分片）、`PathSet` 统计 RTT/丢包/直连/中继、
  `k_path` MAC/cookie/防放大（Pong ≤ Ping+64B）、失败 pair 冷却、Trickle candidate 增量；
- `p2p_negotiate` 编码切换到 v2 Protobuf `TYPE_P2P_NEGOTIATE`（载荷 ≤1200B；超限 `UV_E2BIG`，
  超大候选列表改走信令分片），保留 v1 TLV 互通 golden 测试；`UVPP_P2P_UDP`、
  `UVPP_P2P_PROTOBUF_WIRE` 编译开关（默认 ON，可关）；
- 测试：公共头/msg_type/Binder/Probe 逐字节往返与截断越界、STUN 原生透传与并发收包、
  私有 magic 冲突丢弃、端口占用自动轮换与最终端口上报、限流/畸形包/未知类型计数、
  回环 UDP 双端打洞 + Binder + Probe + PathSet + PMTU 回落、Protobuf v1/v2 互通与 fuzz 基础用例。
- **落地结果（v4.7.0）**：新增 `p2p_wire.h/.cc`、`p2p_udp.h/.cc`、`p2p_path.h/.cc` 与
  `docs/PROTOBUF.md` + `docs/uvnp_v2.proto` 冻结契约；`UdpMainSocket` 单 socket 端口轮换/
  STUN 透传/全局+每源令牌桶/严格分派顺序/统计；`NegotiateEnvelope` 六类消息 proto3 子集往返、
  v1/v2 双版本入口与 critical TLV fail closed；`PathProbe` 并发探测/MAC 校验/防放大/PMTU
  `{1200,1024,512}`，`PathSet` 直连优先排名、丢包统计与失败冷却，局部指标不覆盖候选元数据。
  默认构型 810 tests / 0 failed（新增 `test_p2p_wire` 5、`test_p2p_udp` 3、`test_p2p_path` 4）；
  插件全开 820 tests / 0 failed；`UVPP_P2P_NEGOTIATION=OFF` 780 tests / 0 failed；新增 6 个
  源码/测试文件在 Windows x64、macOS arm64、Android arm64 目标对象编译通过。§9 中 v4.07
  开关语义按实际落地：`UVPP_P2P_PROTOBUF_WIRE=OFF` 时提供 Binder/Probe 与 v1 解码、不提供
  v2 编码入口（而非编码回退 v1），`UVPP_P2P_UDP=OFF` 同时裁剪 `p2p_udp.cc`/`p2p_path.cc`。

### v4.08 — 密钥调度、Protobuf 协商闭环与 KCP 数据面统一接入（已落地）
- 新增 `KcpAuthProvider` 的 X25519+HKDF-SHA256 适配器（或可插拔密码适配器接口）；
  transcript hash、角色方向密钥、`k_path/k_migrate/k_cookie/k_confirm` 派生；
- P2P `Offer/Answer/Candidate/Select/Commit/Abort` 全部切到 Protobuf 载荷并走
  `TYPE_P2P_NEGOTIATE`（≤1200B），启动信令通道 Protobuf 消息映射（候选/身份/token/调度/
  资源索引同步，外层公共头 + Protobuf，单条载荷 ≤4KB，超限分片）；
- KCP 适配器：用 UVNP commit 的 conv/a/b/tag/token 激活 `KcpSessionRegistry`，调用
  `KcpStream::ConfigureMigration`/`KcpListener::ConfigureMigration`；收包由 `UdpMainSocket`
  分派 `TYPE_KCP_PAYLOAD` 回调喂入、发包回调统一 `sendto`；支持 KCP AEAD 与 PlainTag；
  接入 `KCP 密文 + FEC`（启用 KCP 内置可选 FEC，按能力协商与 `UVPP_KCP_FEC` 控制）；
  UVKC 作为 legacy 保留；
- 测试：双方密钥一致、篡改 Offer/Answer/候选/选型导致密钥不一致并关闭、PSK 错误失败、
  KCP AEAD/Tag 端到端收发与迁移、KCP 内置可选 FEC 的丢包恢复、篡改包不进入 FEC 解码器、
  旧 raw 兼容、Protobuf 信令分片/4KB 超限拒绝、候选列表经信令补全。
- 落地结果：新增 `p2p_crypto`、`p2p_signaling_wire`、`p2p_kcp` 与 `KcpStream::AdoptDatagramTransport`/
  `KcpSessionRegistry::ActivateNegotiated`；因 vendored ikcp 无原生 FEC 钩子，`KCP 密文 + FEC`
  以 KCP 数据面内置 XOR-FEC 实现（每分片独立 AES-GCM、先认证后解码），不是 UDP 全局 FEC；
  `UVPP_KCP_FEC` 编译默认 ON、运行时 opt-in。默认构型 820 tests / 0 failed（crypto 2、signaling 3、
  KCP 5），插件全开 835、`UVPP_P2P_NEGOTIATION=OFF` 765、`UVPP_KCP_FEC=OFF` 820、无 OpenSSL
  739 均 0 failed；21 个新增/修改对象在 Windows x64/macOS arm64/Android arm64 编译通过。

### v4.09（已完成）— QUIC/TCP 适配器、单 socket 回调、三模式自适应切换与迁移
- `p2p_transport.h` 定义 `P2pDataTransport`；KCP/QUIC 适配器与可选公网直连 TCP/TLS
  快速路径；QUIC 后端实现回调式 `FeedDatagram`/`SendFn` 接入 `UdpMainSocket`
  （`TYPE_QUIC_PAYLOAD` 收发，默认单 socket 共享 NAT 映射）；如需 msquic，先评估其外部
  socket 注入能力，无法共享时仅允许 `UVPP_P2P_QUIC_DEDICATED_SOCKET=ON` 显式专用端口并
  在候选中广告端口族，默认构型不静默启用；支持 `QUIC+kTransportNative` 与 `QUIC+kAead`、
  CID/SCID/重置 token、TLS 1.3 校验、`UVNP select/commit` 后建连、原生 PATH_CHALLENGE 迁移与回滚；
- 实现链路质量监控与模式切换状态机：默认 QUIC 密文起步；丢包/抖动四档阈值、弱网切 KCP 密文、
  恶劣切 KCP 密文+FEC、KCP 系列持续 10s 优质才回 QUIC、FEC 退档滞回、5s 最小驻留、能力交集
  跳过与 offerer 单方 `mode_switch` 协调；
- 选型测试：三模式能力矩阵、丢包/抖动注入驱动切换与防乒乓滞回、QUIC 不可用回退 KCP、
  KCP+FEC 模式切换与失败回滚、可选 TCP 直连失败后进入打洞流程、单 socket 收发 QUIC/KCP 分派、
  QUIC 迁移与回滚。

### v4.10 — 信令 Protobuf 收口、集成示例、可观测性与全矩阵收口（已落地）
- ✅ 信令通道 Protobuf `SignalingEnvelope`（20B 公共头 + Protobuf，整包 ≤4KB，超长逻辑消息自动分片，
  ≤1MiB/256 片走 `P2pSignalingReassembler` 重组）、`P2pSignalingChannel` 流式 Send/Receive/自动回 Pong、
  错误回执 `"UVSE"` 12B 固定头 + ≤512B detail、保活 `"UVKA"` 16B Ping/Pong 映射 `SignalingKeepalive`；
  信令仍只做 QUIC-TLS/TCP-TLS 并发竞速与胜者缓存；
- ✅ 新增 `examples/p2p_negotiate.cc` 全流程示例（信令竞速 → 通道分片/错误/保活 → 本地 STUN 绑定 →
  单 UDP 主 socket Binder 打洞 → 签名 Probe/PathSet → 能力交集/确定性选型/协商状态机 transcript →
  三模式滞回与协调 `mode_switch`/拒绝 → `ScenarioMetrics` 汇总）；`deploy_scenarios` 增加打洞协商观测路径；
- ✅ 接入 `ScenarioMetrics`：新增 `p2p_metrics.h` / `p2p_scenario_metrics.h/.cc` 与低基数事件回调，
  补齐 `stun_*`、`binder_tx/rx`、`punch_*`、`path_probe_*`、`negotiate_selected_modes`、`mode_switch_*`、
  `migrate_*`、`socket_port_rotated`、`udp_drops`、`negotiation_phases` 快照字段、Record API 与
  `OnCounter/OnHistogram` 映射（固定 tag 分桶，无 IP/peer_id 标签）；`p2p::Socket` 单端口分用沿用既有路径；
- ✅ 新增 `tests/test_p2p_v410.cc`：错误/保活载荷 fail-closed、流式通道分片/Ping/Pong/错误回执、
  `ScenarioMetrics` 桥接字段、2000 次畸形报文 fuzz 预算、2000 次并发协商/取消/超时/端口轮换泄漏预算；
- ✅ 默认/插件全开构型编译测试、Windows/macOS/Android 目标对象编译与裁剪构型验证见交付记录；
  README/CHANGELOG/DESIGN/PROTOBUF/uvnp_v2.proto/本计划已同步。

---

### v4.11 — 多 UDP socket 可选扩展（✅ 已完成）
- 新增 `P2pSocketGroup`：默认空配置等价单 `control` socket；显式配置必须恰好一个 `kControl`，
  可附加多个 `kData`/`kAux`；默认端口 0 由 OS 分配，固定端口冲突仍走 `fallback_port_count` 轮换；
  组内相同本地地址+端口在绑定后校验并拒绝（`UV_EADDRINUSE`），失败前不触发端口选择回调。
- `UVPP_P2P_MULTI_SOCKET` 默认 OFF：关闭时 `p2p_socket_group.h` 为空壳、无新增源文件编译；
  开启时可运行时 `AddSocket`/`RemoveSocket`、按名字设置 sink/发送、聚合 `UdpMainSocketStats`，
  并把专用 `kData` socket 交给 `P2pKcpHub`/QUIC 后端实现控制/数据端口隔离。
- 测试 `tests/test_p2p_v411.cc` 4 项覆盖配置校验、动态增删、端点冲突、回调、双 socket 收包隔离
  与统计聚合；`UVPP_P2P_MULTI_SOCKET=ON` 全库编译与测试对象编译通过。

## 11. 风险与缓解

| 风险 | 缓解 |
| --- | --- |
| 信令通道被劫持篡改 Offer/Answer/选型 | ECDH 密钥绑定 transcript，select/commit 带 `k_confirm` MAC；PSK/签名票据可选；校验失败 fail closed |
| 打洞反射/放大攻击 | UVNP Ping 固定小包 + cookie 挑战；每会话/每源令牌桶；Pong 不大于 Ping+64B；未知 session 限速 |
| 两端选型结果不一致 | 固定整数权重、明确 tie-break、offerer `select` 锁定 + answerer `commit`；不一致 abort |
| 迁移被伪造包触发 | 密文先认证、明文 Tag 先匹配 + 序列号窗口 + 限流；QUIC 用 PATH_CHALLENGE；只允许单角色发起 |
| 迁移丢数据/长时间中断 | 保留旧路径与未确认队列；新路径验证通过后原子切换；失败回滚；连续失败进入 MIGRATION_HOLD 重新协商 |
| 单 UDP 主 socket 与 QUIC 后端共享 | 定义 `FeedDatagram`/`SendFn` 回调接口，默认只启用可共享主 socket 的 QUIC 后端；msquic 无外部 socket 注入时仅允许显式 `UVPP_P2P_QUIC_DEDICATED_SOCKET=ON` 并广告端口族，默认不静默开双端口（v4.09 验证适配） |
| UDP 洪水/放大/畸形包 | 收包先长度/STUN/私有 magic 快速过滤，每源+全局令牌桶前置限流，未知类型直接丢弃；Binder 固定 24–64B、Probe Pong ≤ Ping+64B、未知 session cookie 挑战；全路径计数与 fuzz 测试 |
| 内置 Protobuf wire 解析缺陷 | 仅实现受控 proto3 子集，所有长度/嵌套/varint 有硬上限并防溢出；未知字段按规则透传/拒绝；`.proto` 契约 + golden 向量 + diff/fuzz；不引入 libprotobuf 运行时依赖 |
| 端口冲突轮换导致候选失效 | 绑定成功后上报最终端口并重新生成 host 候选参与信令交换；旧候选按 TTL 淘汰；`socket_port_rotated` 日志/指标与重试退避 |
| v1 TLV 与 v2 Protobuf 双格式分裂 | version + flags 显式分派，decoder 双版本并存；v1↔v2 golden 互通测试；未知 critical 字段 fail closed；`UVPP_P2P_PROTOBUF_WIRE=OFF` 明确只走 v1 |
| 单 socket 队头阻塞/QoS 竞争 | 收包后按 `(tag, priority)` 有界队列 + 限流/WFQ 调度，超限按优先级丢弃并计数；高隔离/多网卡场景由 v4.11 默认 OFF 的 `UVPP_P2P_MULTI_SOCKET` / `P2pSocketGroup` 提供独立 socket 扩展 |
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
| UDP 主套接字 | 单个未 `connect` 的 UDP socket 复用 STUN/TURN 与全部 P2P 业务，共用 NAT 映射；固定首选端口冲突自动轮换并上报最终端口；严格顺序识别 STUN/私有 magic/msg_type；前置限流；默认不拆控制/数据 socket |
| 报文格式 | 私有公共头 20B `"UVNP"` + 业务 Protobuf（内置最小 wire，无 libprotobuf）；Binder 固定 24–64B、Probe ≤1200B、P2P negotiate ≤1200B、信令 ≤4KB；STUN/TURN 原生不改；v4.06 TLV 保留 v1 兼容 |
| 分层回调 | 主 UDP 入口分发 KCP/QUIC 收包，发包经统一 `sendto` 回调；FEC 仅作 KCP 内置可选组件，QUIC 不默认底层 FEC，业务冗余放应用层 |
