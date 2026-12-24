# KCP 会话 conv 协商与连接迁移规划（v4.03–v4.05）

> 状态：规划中（未实施）。排期 **v4.03–v4.05**，接在下载调度计划（v3.99–v4.02）之后。
> 目标：在不修改 vendored `ikcp` 语义的前提下，为 uvpp 的 KCP 会话增加**一次 Ping/Pong
> 往返的 `conv` 协商**、**节点内 conv 分量分配表**、**简化的连接迁移**与**报文认证前置门槛**，
> 解决固定/随机 `conv` 撞车、并发握手抢占和 NAT 重绑定后主地址失效的问题。

---

## 1. 核心规则与边界

`conv` 为 32 位无符号整数，拆成两个 16 位分量：

```text
conv = (uint32_t(a) << 16) | b
```

- **a（高 16 位，发起方分量）**：发起新建连接时由发起方自增选择，保证本机所有活跃会话的
  `conv >> 16` 都不等于 `a`。
- **b（低 16 位，响应方分量）**：响应新建连接时由响应方自增选择，保证本机所有活跃会话的
  `conv & 0xffff` 都不等于 `b`。
- **一次 Ping / Pong 往返完成协商，不重试协商分量**；分量耗尽或校验失败直接让本次握手失败，
  上层稍后重新发起新建连接。
- **连接迁移简化校验**：`peer_id` 不变 + KCP 序列号落在接收窗口内，不额外实现
  `PATH_CHALLENGE`。
- **安全底线**：前置信令 `session_token` + 报文完整性认证（AEAD/HMAC）保留，作为第一道门槛；
  认证不通过的报文在进入 KCP 解析和迁移判断前直接丢弃。

### 1.1 能力边界（必须写进对外文档）

这套规则保证的是「**发起方、响应方各自本机活跃集合内不出现分量冲突**」，因此这一对节点协商出的
`conv` 在双方本机不会自撞。**不同节点对之间仍存在理论上的 conv 碰撞**，由握手阶段查表 +
`peer_id` 校验兜底。简化迁移去掉 `PATH_CHALLENGE` 后风险窗口存在但可控，只适用于已有可信信令
与报文认证的 P2P / 节点内业务，不是公网裸 UDP 暴露场景的安全替代品。

---

## 2. 节点维护的数据

每个逻辑节点（`KcpListener`、`p2p::Socket` 等共享同一个 `KcpSessionRegistry`）维护：

| 数据 | 类型 | 说明 |
| --- | --- | --- |
| `active_conv_set` | `unordered_set<uint32_t>` | 当前所有活跃 KCP 会话 conv 集合 |
| `active_high16` | `unordered_set<uint16_t>` | 活跃 conv 高 16 位集合，用于选 `a` |
| `active_low16` | `unordered_set<uint16_t>` | 活跃 conv 低 16 位集合，用于选 `b` |
| `pending_conv` | `unordered_set<uint32_t>` + 过期时间 | 握手进行中的占位，防止并发握手抢占 |
| `sessions` | `unordered_map<uint32_t, shared_ptr<KcpSessionCtx>>` | `conv -> session_ctx` |
| `next_a` / `next_b` | `uint16_t` 自增游标 | 每次新建连接/响应新建连接时循环自增 |

单条会话上下文 `KcpSessionCtx`：

| 字段 | 说明 |
| --- | --- |
| `conv` | 协商得到的 32 位会话标识 |
| `peer_id` | 对端长期节点 ID，绑定信任与迁移核心校验项 |
| `session_token` | 来自可信信令的短期会话凭证 |
| `session_key` | 报文认证密钥（由 token/握手密钥材料派生） |
| `primary_remote` | 当前主地址（ip+port），迁移通过后在这里原子替换 |
| `rx_window` | 接收窗口与防重放范围（基于 ikcp 的 rcv_nxt/rcv_buf 状态快照） |
| `state` | `HANDSHAKE` / `ESTABLISHED` / `IDLE` / `CLOSING` |
| `idle_deadline` | 空闲超时时间 |
| `last_migration_at` | 最近一次地址迁移时间，供 2s 限流判断 |

### 2.1 并发占位的补充约束

`pending_conv` 保存已分配的完整 `conv`；另外，握手表中尚未拿到 `b` 的发起方必须同时登记已选
`a` 的占位，响应方选 `b` 时也必须检查 `pending` 握手表中的 `b`。否则两个并发的新建连接可能
选到同一个 `a` 或同一个 `b`，在握手完成后破坏「本机活跃高/低 16 位唯一」的约束。所有集合读写
都在 `KcpSessionRegistry` 的同一把互斥锁下完成；加锁区只做查表与计数更新，不执行加密、I/O 或
用户回调，避免阻塞 loop 线程。

---

## 3. 协议与线上格式

### 3.1 握手控制报文

在 KCP 端口上新增 uvpp 私有控制报文，通过在 UDP 载荷上使用独立 magic 与现有 ikcp 数据报
（>= 24 字节）以及现有 8 字节 FIN（`conv + "uvpp"`）区分；控制报文不进入 ikcp 状态机。Ping 字段：

| 字段 | 说明 |
| --- | --- |
| `magic` | uvpp KCP 控制报文标识，版本号放在扩展字段或版本字节中 |
| `type` | `PING` / `PONG` |
| `a` | 发起方选出的 16 位高分量（PONG 中回显） |
| `b` | 响应方选出的 16 位低分量（仅 PONG，ACCEPT=1 时有效） |
| `peer_id` | 对端长期节点 ID |
| `session_token` | 可信信令下发的短期凭证 |
| `challenge` | 每次握手新生成的随机数，PONG 必须回显并签名 |
| `accept` | PONG 结果，`1` 成功 / `0` 拒绝（无可用 b 或校验失败） |
| `signature` | 对上述字段的完整性认证标签（AEAD/HMAC，密钥来自 token 或会话密钥） |

Ping 固定为一次往返：发起方发出 Ping 后等待签名正确的 Pong；失败只清理 pending 并向上返回
错误码，不在协议层重试或改选分量。上层可以按既有重连策略重新发起一次全新的握手。

### 3.2 数据报文的认证信封

`payload_auth=true` 时，普通 KCP 数据报在发送前套一层认证信封：明文保留原 ikcp 数据报
（含 `conv` 与 KCP 序列号），附加 AEAD/HMAC 标签与必要的 nonce/序号绑定信息；接收端必须先按
`session_key` 校验完整性，再交给 `ikcp_input`。`conv` 匹配但认证失败的包一律丢弃，不更新任何
状态、不回 Pong、不更新 `primary_remote`。`payload_auth` 默认开启；公网或不可信网络场景强制开启，
关闭只允许在已受控内网或测试中使用。

---

## 4. 状态流转

### 4.1 发起方新建连接（选 a）

1. 在 registry 锁内将 `next_a` 自增得到候选 `a`（`uint16_t` 循环绕回）。
2. 检查 `active_high16`，并检查 pending 握手表中的发起方 `a` 占位；若已存在继续自增。
3. 最多遍历 **65536** 次；遍历完仍无空位 → 本次握手直接返回 `UV_EADDRINUSE`（上层稍后重试），
   不进入等待状态。
4. 取得可用 `a`，登记握手占位与过期时间，构造带 `magic/type=PING/a/peer_id/session_token/challenge/signature`
   的 Ping 并发送，握手状态进入 `HANDSHAKE`，等待 Pong。

### 4.2 响应方处理 Ping（选 b）

1. 前置校验：magic、版本、`session_token`、签名、`challenge` 合法；任一失败直接丢弃，不分配 `b`。
2. 在锁内将 `next_b` 自增得到候选 `b`，检查 `active_low16` 与 pending 握手表中的 `b` 占位；
   占用则继续自增。
3. 一轮 65536 次无空位 → 返回 `PONG accept=0`（签名），不创建会话，握手失败。
4. 合成 `conv = (uint32_t(a) << 16) | b`，额外检查 `conv` 不在 `active_conv_set`、不在
   `pending_conv`（并发握手保护）。
5. 通过后在 `pending_conv` 占位，登记 `HANDSHAKE` 上下文与超时清理任务；返回
   `PONG accept=1, b, signature`。发送 Pong 后按握手超时转正式会话：收到发起方首个通过认证的
   KCP 数据报（或发出 Pong 后的短确认窗口结束）时从 `pending_conv` 移入 `active_conv_set`，
   将高/低 16 位分别加入 `active_high16` / `active_low16`，状态切到 `ESTABLISHED` 并绑定 `peer_id`；
   超时未推进则彻底清理占位。

### 4.3 发起方处理 Pong（accept=1）

1. 校验签名与 `challenge`，确认 `a` 与本次握手匹配、`accept==1`；非法 Pong 丢弃并等待握手超时或
   直接失败。
2. 计算 `conv = (a << 16) | b`；因为 `a` 已保证本机没有活跃 conv 的高 16 位等于 `a`，本机不会
   自撞。
3. 把 `conv` 加入 `pending_conv`（替换本次握手占位）。
4. 握手完成：把 `conv` 从 `pending_conv` 移入 `active_conv_set`，高 16 加入 `active_high16`，
   低 16 加入 `active_low16`，状态切到 `ESTABLISHED`，绑定 `peer_id`。

### 4.4 会话销毁与清理（必须无泄漏）

会话 `Close()` / `Abort()` / 空闲超时 / 握手超时 / 认证拒绝 / 异常路径统一经由幂等的
`ReleaseConv(conv)`（RAII/`defer` 触发）：

- 从 `active_conv_set` 删除 `conv`；
- 从 `active_high16` 删除 `conv >> 16`；
- 从 `active_low16` 删除 `conv & 0xffff`；
- 若仍在握手阶段，从 `pending_conv` 与握手占位表删除，并注销超时定时器；
- 从 `sessions` 移除上下文并释放密钥材料。

清理接口必须可重复调用（重复调用不破坏其他会话的计数），并用测试锁定 `pending_conv` 在拒绝、
超时、取消、析构后为空。

---

## 5. 连接迁移校验（简化版）

触发条件：收到通过认证的 KCP 数据报，`conv` 匹配到一条 `ESTABLISHED` 会话，但来源地址
`from != primary_remote`。校验顺序固定：

1. **报文完整性校验**：AEAD/HMAC 失败 → 直接丢弃，不更新地址，不反馈任何状态。
2. **peer_id 必须完全一致**：取出会话绑定的 `peer_id`，校验本次报文对应的对端身份；
   不一致丢弃且不更新地址（`migration_peerid_check` 是硬约束，默认且不可关闭）。
3. **KCP 序列号窗口检查**：`sn` 必须落在会话接收窗口内且不在旧重放区间；非法序列号丢弃。
   （开关 `migration_window_check` 默认 true，关闭仅用于测试对照，不推荐生产关闭。）
4. **全部通过后更新** `primary_remote` 为新来源地址；后续 KCP 发送、ACK、重传统一使用新地址。
5. **限流保护**：同一会话在 `migration_min_interval`（默认 2s，可配置）内最多允许一次地址更新；
   超过窗口的迁移请求丢弃并计入 `migration_rate_limited`，防止恶意包频繁刷主地址。

迁移不实现 `PATH_CHALLENGE`，也不创建第二个会话；旧地址在迁移成功后不再作为主地址发送。若同一
`conv` 在握手表或会话表中命中不同 `peer_id`，按 §6 冲突兜底拒绝，不进入迁移流程。

---

## 6. 跨设备 / 跨节点 conv 碰撞兜底

如果其他节点对刚好算出一模一样的 `conv`，在握手阶段查表（`active_conv_set` 与 `pending_conv`）：

- 命中已有会话或占位且 `peer_id` 不同 → 拒绝握手（Pong 失败或发起方直接失败），发起方上层
  稍后重试新建连接并重新选 `a/b`；
- `peer_id` 相同 → 视为重连/迁移流程：仍需通过 token、签名、`peer_id`、接收窗口校验，身份与
  凭证通过后才复用或替换会话，不能仅凭 `conv` 相同就覆盖旧会话；
- 拒绝路径必须记录原因并清理本次 pending 占位，不能留下半开会话。

---

## 7. 对外接口与开关规划

### 7.1 配置项

| 配置 | 默认 | 说明 |
| --- | --- | --- |
| `KcpMigrationOptions::enable_kcp_migration` | `true` | 是否开启简化迁移（地址变化校验与主地址更新） |
| `migration_peerid_check` | `true`，不可关闭 | 迁移强制 `peer_id` 不变，代码中作为不变量，不暴露关闭接口 |
| `KcpMigrationOptions::migration_window_check` | `true` | 迁移时校验 KCP 序列号窗口 |
| `KcpMigrationOptions::payload_auth` | `true` | 报文认证开关；公网环境强制开启 |
| `KcpMigrationOptions::migration_min_interval` | `2s` | 同一会话地址更新最小间隔 |
| `KcpConvOptions::handshake_timeout` | `3s` | Ping/Pong 与 pending 占位超时 |
| `KcpConvOptions::enable_conv_negotiation` | `false`（兼容旧对端） | 显式开启新握手协议；旧 raw KCP 路径不变 |

编译开关：新增 `UVPP_KCP_CONV_MIGRATION`（默认 ON，PUBLIC 宏 `UVPP_HAS_KCP_CONV_MIGRATION`），
关闭时协议代码不编译、不增加依赖，`KcpStream` 退回现有固定/随机 conv 行为；`UVPP_KCP=OFF` 时
整个模块随 KCP 一起裁剪。

### 7.2 拟新增/调整的公共头

- `include/uvpp/kcp_conv.h`：`KcpConvOptions`、`KcpSessionRegistry`（节点级 conv 分配与查表）、
  `KcpConvNegotiator`（Ping/Pong 编解码与一次往返握手）、`KcpConvStats`；
- `include/uvpp/kcp_migration.h`：`KcpMigrationOptions`、`KcpMigrationPolicy`、
  `KcpAuthProvider`（由信令 token 派生 `session_key` 的抽象，默认提供 HMAC/AEAD 适配器）、
  `KcpMigrationStats`；
- `include/uvpp/kcp_stream.h` / `p2p.h`：增加协商模式的工厂/选项入口，
  `KcpStream::primary_remote()`、`KcpStream::peer_id()`、`KcpListener::session_registry()`；
  握手中沿用 `Result` 纯错误码，不用 C++ 异常；会话对象用 `shared_ptr` 管理，清理用 `defer`/RAII，
  公共接口不暴露裸指针和 `ikcpcb`。

### 7.3 与现有模块的关系

- `KcpListener` 与 `p2p::Socket::SetKcpServer/AcceptKcp` 共用同一个 `KcpSessionRegistry`，
  保证同一进程/节点内多个入口的活跃 conv 分量集合一致；
- `signaling::` 负责下发 `peer_id` 与 `session_token`，KCP 层只消费凭证并验证，不反向依赖信令实现；
- `transport::ScenarioMetrics` 可接入 KCP 握手/迁移事件（按 `tag` 与 `transport=kcp` 统计）。

---

## 8. 可观测性

规划指标（前缀 `uvpp.kcp.*`，低基数）：

- `conv_alloc_attempts`、`conv_alloc_failures`、`pending_sessions` gauge；
- `handshake_ping_sent`、`handshake_pong_accepted`、`handshake_failed`（分 auth/token/timeout/no_component/conflict）；
- `migration_attempts`、`migration_accepted`、`migration_rejected_auth`、
  `migration_rejected_peer`、`migration_rejected_window`、`migration_rate_limited`；
- 打点必须可在 `UVPP_METRICS=OFF` 时编译期裁剪，不进入热路径。

---

## 9. 测试与验收

### 9.1 单元测试

- **分配表**：高 16/低 16 自增绕回、65536 次上限无空位返回错误、并发握手不同 `a`/`b`、重复清理幂等；
- **握手**：正常 Ping/Pong 一次往返建立 `ESTABLISHED`；token/签名/challenge 错误丢弃；`accept=0`；
  超时、拒绝、取消、析构后 `pending_conv` 为空；握手阶段不分配重复 conv；
- **冲突兜底**：`conv` 命中已有会话时不同 `peer_id` 拒绝、相同 `peer_id` 仅凭证通过后走重连/迁移；
- **迁移**：认证失败不迁移；`peer_id` 不一致不迁移；窗口外/重放包不迁移；合法新地址更新后
  发送与重传都使用新地址；2s 内第二次地址变化被限流；
- **认证信封**：AEAD/HMAC 篡改检测、缺密钥 fail closed、`payload_auth=false` 对照；
- **兼容与裁剪**：旧 raw KCP 对端行为不变；`UVPP_KCP_CONV_MIGRATION=OFF` 编译通过且符号/依赖不出现；
  `UVPP_KCP=OFF` 随 KCP 裁剪。

### 9.2 集成与压力

- 两个 `KcpListener`/`p2p::Socket` 跨 loop 真实 UDP 握手并回显；
- 模拟 NAT 重绑定：切换客户端源端口后发送带正确认证与窗口内序列号的包，服务端迁移并继续回包；
- 2000 次快速建连/断开/超时并发，校验 `active_conv_set`、`active_high16`、`active_low16`、
  `pending_conv` 回到基线且无泄漏；
- 全量默认/插件构型测试、Linux/Windows/Android/macOS 基础编译检查与动静态链接矩阵。

---

## 10. 分版本排期（v4.03–v4.05）

### v4.03 — conv 协商协议与节点分配表

- 新增 `KcpSessionRegistry`（active/pending 集合、`next_a`/`next_b`、分量扫描上限 65536、
  会话清理 `ReleaseConv`、握手超时回收）；
- 实现 `Ping/Pong` 控制报文编解码、一次往返协商、响应方 `accept=0` 与冲突兜底；
- 接入 `KcpListener`/`p2p::Socket` 的协商入口与旧 raw KCP 兼容分支；
- 单元测试覆盖分配表、并发握手、pending 清理与冲突拒绝；
- **验收**：一次 Ping/Pong 成功建立正确 `conv`；无空位/非法签名/超时不泄漏 pending；
  旧 raw KCP 用例全绿。

### v4.04 — 报文认证与简化连接迁移

- 增加 `KcpAuthProvider` 与数据报认证信封（AEAD/HMAC），`payload_auth` 默认开启且公网强制；
- 实现迁移校验顺序：认证 → `peer_id` 不可变 → KCP 序列号窗口/防重放 → 更新 `primary_remote`
  → 2s 限流；发送/重传/ACK 统一读取新主地址；
- `KcpMigrationOptions` 提供 `enable_kcp_migration`、`migration_window_check` 等配置，
  `migration_peerid_check` 固定不可关闭；
- 接入 `ScenarioMetrics` 指标与 `KcpStream::primary_remote()`/`peer_id()`；
- **验收**：认证失败/错 peer/窗口外不迁移；合法源地址切换后双向流量恢复；限流生效；
  `UVPP_KCP_CONV_MIGRATION=OFF` 可编译。

### v4.05 — 集成、示例与全矩阵收口

- `examples/kcp_conv_migration.cc` 演示协商、地址切换、冲突与拒绝统计；
- 与信令 token 下发、P2P 单端口复用、transport 观测接线联调；
- 文档更新 README/CHANGELOG/DESIGN/本计划，补全开关表与安全边界说明；
- 全量单测、压力用例、动静态链接矩阵、Windows/Android/macOS 编译检查；
- **验收**：默认/插件构型全绿，跨平台对象编译通过，清理账目闭合，计划标记「落地，已完成」。

---

## 11. 风险与缓解

| 风险 | 缓解 |
| --- | --- |
| 去掉 `PATH_CHALLENGE` 后地址更新可被伪造包诱导 | 强制 AEAD/HMAC 认证 + `peer_id` 不可变 + 窗口校验 + 2s 限流；公网强制 `payload_auth`，无凭证 fail closed |
| 并发握手选到同一分量 | 分配表统一加锁；pending 握手同时占位 `a`/`b` 与完整 `conv`；65536 上限保护 |
| 握手异常路径留下 pending 占位 | `defer`/RAII 统一 `ReleaseConv`，超时定时器，测试锁定拒绝/取消/析构后集合为空 |
| 跨节点 conv 碰撞覆盖已有会话 | 握手查表按 `peer_id` 分流：不同拒绝、相同仅认证通过后重连/迁移 |
| 旧 KCP 对端不兼容 | 新协议显式 opt-in（`enable_conv_negotiation`），旧 raw 路径默认保持；编译开关可完全关闭模块 |
