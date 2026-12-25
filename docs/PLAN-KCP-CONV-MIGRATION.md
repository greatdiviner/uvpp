# KCP 完整握手 + 会话 + 连接迁移规划（v4.03–v4.05）


> **v4.17 最终决定（已取代下文 32 位方案）**：KCP 只保留 64 位 conv 实现和接口。原 `kcp_conv.{h,cc}`、`KcpConvNegotiator`、`KcpSessionRegistry`、`DialNegotiated`、`Attach*Conv*` 与 32 位 UVKC Ping/Pong 路径已删除；`KcpMigrationState` 保留的 AEAD/PlainTag 迁移已改为 conv64 外层头。当前状态以 `docs/PLAN-CONV64.md` 与 `docs/DESIGN_KCP_V2.md` 为准，下文仅作 v4.03–v4.05 历史记录。

> 状态：**v4.03、v4.04、v4.05 全部落地（已完成）**。排期 **v4.03–v4.05**，接在下载调度计划（v3.99–v4.02）之后。
> 目标：为 uvpp 的 KCP 会话补齐 **conv 分量协商**、**Ping/Pong 一次往返握手**、**4 字节
> session_tag 绑定**，以及 **密文认证 / 明文 Tag 双路径连接迁移**；在不修改 vendored `ikcp`
> 语义的前提下，保持旧 raw KCP 兼容、所有新增能力可编译裁剪。

---

## 1. 总前提与风险声明

1. `conv = (uint32_t)a << 16 | b`
   - `a`：发起方分配，保证本方活跃 conv 的高 16 位无冲突；
   - `b`：响应方分配，保证本方活跃 conv 的低 16 位无冲突；
   - 仅规避「本机自己和自己冲突」；跨设备出现相同 conv 依靠握手阶段 `peer_id` 校验兜底。
2. **会话 Tag**：4 字节二进制，由发起方用 CSPRNG 生成，握手协商绑定到会话；仅在明文开启自动迁移时用于校验。
3. **密文路径**：载荷不携带、不校验 Tag；信任根 = AEAD / HMAC 认证通过。
4. **明文 + Tag 迁移的定位**：只防御偶然 conv 碰撞、扫描包误触发迁移；**不能抵御抓包复制 Tag、
   中间人篡改、重放攻击**。公网默认关闭该能力，仅内网受控场景显式开启。
5. **迁移不等于新建会话**：迁移复用已有 conv，不再重新走 `a` / `b` 分配流程。
6. **统一限流**：同一会话两次成功迁移之间的最小间隔默认 2000 ms。

---

## 2. 节点全局数据与配置

每个逻辑节点（`KcpListener`、`p2p::Socket` 等共享同一个 `KcpSessionRegistry`）维护：

| 数据 | 类型 | 说明 |
| --- | --- | --- |
| `active_conv_set` | `std::unordered_set<uint32_t>` | 当前活跃会话 conv 集合 |
| `active_high16` | `std::unordered_set<uint16_t>` | 活跃 conv 高 16 位集合，选 `a` 用 |
| `active_low16` | `std::unordered_set<uint16_t>` | 活跃 conv 低 16 位集合，选 `b` 用 |
| `pending_conv` | `std::unordered_set<uint32_t>` + 过期时间 | 握手占位，防并发抢占 |
| `sessions` | `unordered_map<uint32_t, shared_ptr<KcpSessionCtx>>` | `conv -> 会话上下文` |
| `next_a` / `next_b` | `uint16_t` 自增游标 | 新建连接/响应新建连接时循环自增 |

并发补充约束：`pending_conv` 保存完整 conv；尚未拿到 `b` 的发起方同时登记已选 `a` 的占位，
响应方选 `b` 时也检查握手占位，避免两个并发握手选到同一分量。所有集合读写在同一把互斥锁下完成，
锁内不做加密、I/O 或用户回调。

### 2.1 KCP 会话上下文

| 字段 | 说明 |
| --- | --- |
| `conv` | `uint32_t`，协商得到的会话标识 |
| `peer_id` | 对端长期身份（信令分配/登记） |
| `session_tag` | `uint32_t`，4 字节握手协商值（允许 `0x00`）；明文迁移校验使用，密文会话保留但不参与校验 |
| `session_key` | 报文认证密钥（由信令 token/密钥材料派生；密文路径使用） |
| `primary_remote` | 当前主地址（ip + port） |
| `rx_window` | 接收窗口、防重放记录 |
| `state` | `HANDSHAKE` / `ESTABLISHED` / `IDLE` / `CLOSING` |
| `idle_deadline` | 空闲超时时间 |
| `migrate_last_time` | 上一次成功迁移的时间戳 |

### 2.2 全局配置开关

| 配置 | 默认 | 说明 |
| --- | --- | --- |
| `kcp_plain_auto_migrate` | `false` | `true` 代表明文允许 Tag 自动迁移；公网禁止默认开启 |
| `migrate_min_interval` | `2000`（ms） | 同一会话两次成功迁移的最小间隔 |
| `payload_auth` | `true` | AEAD/HMAC 密文认证开关；公网默认加密认证路径 |

---

## 3. 握手协商流程（Ping / Pong 一次往返）

握手控制报文使用独立 magic/type，与现有 ikcp 数据报及 8 字节 FIN（`conv + "uvpp"`）区分；
控制报文不进入 ikcp 状态机。固定一次往返，不重试协商分量；失败由上层稍后重新发起新建连接。

### 3.1 发起方 A 构造 Ping

1. 循环寻找可用 `a`：候选 `a` 自增，直到 `a` 不在 `active_high16`（并检查 pending 占位）；
   遍历一整圈（65536 次）无空位 → 握手失败，返回错误码，上层稍后重试。
2. 用 **CSPRNG** 生成 4 字节 `session_tag`（原始二进制，允许 `0x00`；禁止用计数器/可预测 RNG）。
3. Ping 字段：

| 字段 | 说明 |
| --- | --- |
| `magic` | uvpp KCP 控制报文标识与版本 |
| `type` | `PING` |
| `a` | 发起方分配的 16 位高分量 |
| `session_tag` | 4 字节随机 Tag（原始二进制） |
| `peer_id` | 发起方/对端长期身份 |
| `session_token` | 可信信令下发的短期凭证 |
| `challenge` | 本次握手随机数 |
| `signature` | 信令校验存在时对上述字段的签名/认证标签 |

4. 发送 Ping，登记握手占位与超时，进入 `HANDSHAKE` 等待 Pong。

### 3.2 响应方 B 处理 Ping

1. 前置校验：magic、token、challenge、签名（如有）非法 → 直接丢弃，不分配 `b`。
2. 循环寻找可用 `b`：候选 `b` 自增，直到 `b` 不在 `active_low16`（并检查 pending 占位）；
   遍历一整圈无空位 → 返回 `PONG ACCEPT = 0`。
3. 合成 `conv = (uint32_t(a) << 16) | b`，校验
   `conv ∉ active_conv_set && conv ∉ pending_conv`。
4. 校验通过：`conv` 加入 `pending_conv`，**直接复用 A 的 `session_tag`**，登记 `HANDSHAKE` 上下文。
5. 返回 `PONG`：`type=PONG`、`b`、`ACCEPT=1`（启用信令签名校验时按同一凭证体系校验/附签名）。

### 3.3 发起方收到 PONG（ACCEPT = 1）

1. 校验 Pong 与本次握手匹配且合法；计算 `conv = (uint32_t(a) << 16) | b`；依靠 `a` 的前置约束，
   本方不会出现高 16 冲突。
2. 把 `conv` 加入本方 `pending_conv`。
3. 双方会话上下文绑定：`conv`、`peer_id`、`session_tag`。

### 3.4 握手完成 / 异常清理

- **握手成功**：双方把 `conv` 从 `pending_conv` 移入 `active_conv_set`；高 16 加入
  `active_high16`，低 16 加入 `active_low16`；状态切为 `ESTABLISHED`。
- **握手超时 / 对方拒绝（ACCEPT=0）/ 解析异常 / 取消**：清理 `pending_conv` 与占位表，
  不占用活跃集合；`session_tag` 作废、密钥材料释放。清理统一经幂等 `ReleaseConv(conv)` +
  `defer`/RAII 执行，任何路径不得泄漏 pending。

### 3.5 跨设备 conv 碰撞兜底（握手阶段）

如果合成的 `conv` 已存在于 `active_conv_set`：

- 已有会话的 `peer_id` 与本次协商 `peer_id` **不一致** → 拒绝握手；发起方上层重试新建连接；
- `peer_id` **一致** → 按业务策略处理为重连（不能仅凭 conv 相同覆盖旧会话，仍需完成本次握手校验）。

---

## 4. 报文格式约定

- **密文业务包（AEAD / HMAC）**：载荷**不携带 `session_tag`**。校验顺序：解密/认证成功 →
  取出 KCP 原始数据；可选把 `peer_id` 作为 AEAD 的 AAD 参与认证。
- **明文业务包，`kcp_plain_auto_migrate = true`**：载荷头部固定 **4 字节 `session_tag`**，
  之后是交给 KCP 的业务数据。
- **明文业务包，`kcp_plain_auto_migrate = false`**：不携带 Tag；新地址包不会触发自动迁移。

现有 8 字节 FIN 与 ikcp 数据报格式保持兼容；控制报文、密文信封、明文 Tag 头各自有明确边界，
解析失败即丢弃并计数，不得把不明报文送入迁移判断或 `ikcp_input`。

---

## 5. 收到数据包、迁移判定主流程

前提：`conv` 匹配到一条 `ESTABLISHED` 会话，且来源地址 `from != primary_remote`。
迁移只复用已有 conv，不重新分配 `a`/`b`。

### 5.1 分支 1：密文路径（启用 AEAD / HMAC）

1. 执行解密 + 完整性认证；失败 → 直接丢弃，不迁移。可选加固：把 `peer_id` 作为 AEAD AAD。
2. 校验 KCP 序列号 `sn`：必须落在接收窗口内、不在重放区间；非法丢弃。
3. 校验限流：`now - migrate_last_time >= migrate_min_interval`；不满足丢弃并计入限流拒绝。
4. 全部通过：更新 `primary_remote = from`、更新 `migrate_last_time = now`；后续发送、重传、
   ACK 统一使用新地址。

### 5.2 分支 2：明文路径

1. 如果 `kcp_plain_auto_migrate = false`：直接终止自动迁移判定，不更新主地址；客户端换网后
   需要重新发起 Ping/Pong 握手。
2. 如果 `kcp_plain_auto_migrate = true`：
   - 读取载荷头部 4 字节 `incoming_tag`，与会话 `session_tag` 比对；不一致直接丢弃；
   - 校验 KCP 序列号 `sn`：落在接收窗口、不在重放区间；
   - 校验限流：`now - migrate_last_time >= migrate_min_interval`；
   - 全部通过：更新 `primary_remote = from`、更新 `migrate_last_time = now`。

### 5.3 极简判定汇总表

| 模式 | 自动迁移开关 | 迁移准入条件 |
| --- | --- | --- |
| 密文 AEAD/HMAC | 内置开启（认证路径） | 解密认证成功 + 序列号合法 + 限流 |
| 明文 | `kcp_plain_auto_migrate = true` | Tag 匹配 + 序列号合法 + 限流 |
| 明文 | `kcp_plain_auto_migrate = false` | 不自动迁移，换网重握手 |

> 序列号窗口、防重放逻辑对明文、密文两条路径统一生效，是迁移校验的基础门槛。

---

## 6. 会话销毁清理

会话主动关闭、空闲超时、握手失败：

1. 从 `active_conv_set` 删除 `conv`；
2. 提取高 16，从 `active_high16` 删除；提取低 16，从 `active_low16` 删除；
3. 若仍处于握手阶段，从 `pending_conv` 与占位表删除并注销超时定时器；
4. 释放会话上下文，`session_tag` 立即作废，不再接受以此 tag 尝试迁移的包；清理接口幂等。

---

## 7. 补充约束与运维建议

1. **密文优先**：公网 PCDN / P2P 业务默认走加密认证链路，迁移依靠认证结果。
2. **明文 Tag 迁移是可选开关**：上线文档必须写明安全边界，禁止默认开启。
3. **日志与指标区分**：`migrate_secure`（密文迁移成功）、`migrate_tag`（明文 Tag 迁移成功）、
   `migrate_refused_plain`（明文拒绝迁移）、`migrate_invalid_tag`（Tag 不匹配丢弃）；
   另保留握手/分配失败、限流拒绝、窗口拒绝计数。
4. 序列号窗口、防重放逻辑对明文、密文两条路径统一生效。

---

## 8. 对外接口、开关与模块关系

### 8.1 编译开关

新增 `UVPP_KCP_CONV_MIGRATION`（默认 ON，PUBLIC 宏 `UVPP_HAS_KCP_CONV_MIGRATION`）；关闭时
协议代码不编译、不增加依赖，`KcpStream` 退回现有固定/随机 conv 行为；`UVPP_KCP=OFF` 时整个
模块随 KCP 一起裁剪。旧 raw KCP 对端通过显式 opt-in（`enable_conv_negotiation`）保持兼容。

### 8.2 拟新增/调整的公共头

- `include/uvpp/kcp_conv.h`：`KcpConvOptions`、`KcpSessionRegistry`、`KcpConvNegotiator`
  （Ping/Pong 编解码与一次往返握手）、`KcpConvStats`；
- `include/uvpp/kcp_migration.h`：`KcpMigrationOptions`（`kcp_plain_auto_migrate` 默认 false、
  `migrate_min_interval` 默认 2000ms、`payload_auth` 默认 true）、`KcpAuthProvider`（由信令
  token 派生密钥并做 AEAD/HMAC 认证的抽象）、`KcpMigrationStats`；
- `include/uvpp/kcp_stream.h` / `p2p.h`：协商模式入口、`KcpStream::primary_remote()`、
  `KcpStream::peer_id()`、`KcpListener::session_registry()`；错误纯错误码、无 C++ 异常；
  会话与资源用 `shared_ptr`/RAII/`defer`，公共接口不暴露裸指针与 `ikcpcb`。

### 8.3 与现有模块的关系

- `KcpListener` 与 `p2p::Socket::SetKcpServer/AcceptKcp` 共用节点级 `KcpSessionRegistry`；
- `signaling::` 下发 `peer_id` 与 `session_token`，KCP 层只消费凭证并验证，不反向依赖信令实现；
- `transport::ScenarioMetrics` 接入 KCP 握手/迁移事件（`tag` 与 `transport=kcp` 统计）；
  `UVPP_METRICS=OFF` 时埋点编译期裁剪。

---

## 9. 测试与验收

### 9.1 单元测试

- **分配表**：`a`/`b` 自增绕回、65536 次上限无空位返回错误、并发握手不撞分量、重复清理幂等；
- **握手**：正常 Ping/Pong 一次往返建立 `ESTABLISHED`；token/challenge/签名错误丢弃；`ACCEPT=0`；
  `session_tag` 由 CSPRNG 生成且允许全零字节；超时/拒绝/取消/析构后 `pending_conv` 为空；
- **碰撞兜底**：合成 conv 命中已有会话时不同 `peer_id` 拒绝；相同 `peer_id` 按重连策略处理；
- **密文迁移**：认证失败不迁移；可选 `peer_id` AAD 篡改失败；窗口外/重放不迁移；限流拒绝；
  合法迁移后发送/重传/ACK 全部使用新地址；载荷无 Tag；
- **明文 Tag 迁移**：`kcp_plain_auto_migrate=false` 新地址不迁移且计入 `migrate_refused_plain`；
  `true` 时 Tag 匹配 + 窗口 + 限流才迁移；Tag 不匹配丢弃并计入 `migrate_invalid_tag`；Tag 允许 `0x00`；
  会话销毁后旧 Tag 立即失效；
- **兼容与裁剪**：旧 raw KCP 对端行为不变；`UVPP_KCP_CONV_MIGRATION=OFF` 可编译且无新增符号/依赖；
  `UVPP_KCP=OFF` 随 KCP 裁剪。

### 9.2 集成与压力

- 两个 `KcpListener`/`p2p::Socket` 跨 loop 真实 UDP 握手并回显；
- 模拟 NAT 重绑定：切换源端口后分别验证密文路径迁移、明文 Tag 路径迁移与明文拒绝路径；
- 2000 次快速建连/断开/超时并发，校验 `active_conv_set`、`active_high16`、`active_low16`、
  `pending_conv` 回到基线且无泄漏；
- 全量默认/插件构型测试、Linux/Windows/Android/macOS 编译检查与动静态链接矩阵。

---

## 10. 分版本排期（v4.03–v4.05）

### v4.03 — conv 协商、会话 Tag 与节点分配表（落地，已完成）

- [x] 新增 `include/uvpp/kcp_conv.h` + `src/kcp_conv.cc`（`UVPP_KCP && UVPP_KCP_CONV_MIGRATION`，默认 ON，
  PUBLIC 宏 `UVPP_HAS_KCP_CONV_MIGRATION`）：`KcpSessionRegistry` 维护 active/pending 集合、活跃高/低 16 位
  位图、`next_a`/`next_b` 游标，65536 扫描上限耗尽返回 `UV_EADDRINUSE`；提供 `AllocateInitiator`/
  `ReleaseInitiator`/`ConfirmInitiator`/`OfferResponder`/`Activate`/`ReleaseConv`/`ReleaseAll`/`SweepExpired`、
  `FindActive` 与 `KcpConvStats`；既有 active conv 按 `peer_id` 分流为 `kReconnectSamePeer`/`kConflictPeer`/`kPending`。
- [x] 实现 UVKC Ping/Pong 控制报文 `KcpControlMessage`/`IsKcpControl`/`EncodeKcpControl`/`DecodeKcpControl`：
  4 字节 magic `UVKC` + version + type + accept 位 + reserved + a/b（LE16）+ tag（LE32）+ challenge（LE64）
  共 24 字节头，后接 LE16 长度前缀的 `peer_id`/`session_token`/`signature`；单字段 ≤4096、总包 ≤16384，
  非法版本/标志/类型/截断/尾随字节一律 `UV_EPROTO`。
- [x] 实现 `KcpControlAuthenticator`（`Sign`/`Verify`，为空沿用旧无签名路径）与 `KcpConvNegotiator`：
  `BeginInitiator(peer_id, token, now_ms)` 用 CSPRNG 生成 4 字节 tag 与 8 字节 challenge，分配 `a` 并编码/可选签名 Ping；
  `HandleControl(datagram, now_ms)` 处理 Ping（`OfferResponder`→`Activate`→PONG ACCEPT=1；重连/冲突/耗尽回 ACCEPT=0）
  与 Pong（校验 challenge/a/tag/peer_id，成功 `ConfirmInitiator`+`Activate`，拒绝或超时释放 pending）；
  `SweepExpired(now_ms)` 回收超时 pending；认证失败丢弃控制包且不产生 active 状态。
- [x] 接入 `KcpListener::AttachConvNegotiator`/`conv_registry()` 与 `p2p::Socket::AttachKcpConvNegotiator`：
  收包入口优先分派控制报文并回发应答；listener 协商模式仅接纳 registry 中 active 的 conv，会话关闭/过期时释放 conv；
  未挂载 negotiator 时旧 raw KCP 路径保持兼容，既有 `kcp_stream.` 7 用例与 `p2p.` 9 用例全绿。
- [x] 新增 `tests/test_kcp_conv.cc` 8 用例：控制报文往返/畸形、分配复用、65536 耗尽、Ping/Pong 绑定 tag 与激活、
  拒绝与超时清理、认证失败不泄漏、8 线程并发分配无重复、listener attach 校验。
- **验收**：`./build/uvpp_tests kcp_conv.` 8/8 通过；默认全量 **767 tests / 0 failed**，插件全开构型 **777 tests / 0 failed**；
  `UVPP_KCP_CONV_MIGRATION=OFF` 可构建且宏为 0；v4.03 新增源文件在 Windows/Android/macOS 目标下对象编译通过。
- **待后续版本**：`KcpStream` 客户端自动协商标定 conv 的 `DialNegotiated` 入口、协商后 `primary_remote`/`peer_id`/
  `session_tag` 公共访问器、真实 UDP `Migrate` 与指标归入 v4.04/v4.05。

### v4.04 — 密文认证迁移与明文 Tag 可选迁移双路径（已落地，已完成）

- **已实现**：新增 `kcp_migration.h/.cc`，`KcpAuthProvider` 负责会话密钥派生与 AEAD/HMAC 加解密；
  密文信封 `conv(4) + "UVKE"(4) + version(1) + flags(1) + reserved(2) + sealed`，AAD 绑定版本/flags/conv
  与可选 `peer_id`，密文载荷不携带 Tag；缺 provider、空 token 或空派生密钥一律 fail closed。
- **已实现**：`KcpSequenceWindow`（窗口 64..65536 clamp、支持 uint32 回绕）与 `KcpMigrationState`；
  主地址包只 `Observe` 以兼容 KCP 重传，新地址包必须认证成功且序号 `kFresh`，再经
  `migrate_min_interval`（默认 2000ms）限流后才更新 `primary_remote`/`migrate_last_time`。
- **已实现**：明文 Tag 路径 `conv(4) + session_tag(4) + ikcp`，`kcp_plain_auto_migrate` 默认 false；
  开启时逐会话比对 4 字节 Tag（Tag 0 合法），关闭时来自新地址的 raw 包拒绝且主地址 raw 包保持兼容。
- **已实现**：`KcpSessionRegistry` 记录并下发 `session_token`；`KcpStream::ConfigureMigration`、
  `KcpListener::ConfigureMigration`、`p2p::Socket::ConfigureKcpMigration` 完成数据面接线，迁移后
  ACK/重传/新发送改用新地址；`ScenarioMetrics` 新增密文/Tag 迁移及两类拒绝的按标签指标。
- **验收**：`tests/test_kcp_migration.cc` 9 个用例全绿（序列窗口/密文信封/密文迁移/明文 Tag/配置/
  UDP 密文重定向/UDP 明文重定向/明文关闭/指标）；默认构型 776 tests、插件全开 786 tests 全绿；
  `UVPP_KCP_CONV_MIGRATION=OFF` 构建通过且不编译迁移源文件；新源在 Windows/macOS/Android 目标对象编译通过。
- **剩余（v4.05）**：发起方自动完成 UVKC Ping/Pong 的高层便捷入口、示例与信令 token 下发联调、
  动静态链接矩阵与最终收口文档。

### v4.05 — 集成、示例与全矩阵收口（已落地，已完成）

- **已实现**：`KcpStream::DialNegotiated(loop, remote, KcpNegotiatedDialOptions, token)` 与
  `p2p::Socket::DialKcpNegotiated(peer, KcpNegotiatedDialOptions, token)` 协程便捷入口：自动
  UVKC Ping/Pong、200ms 重试、`handshake_timeout` 总限时、`CancelToken` 取消、协商 conv/tag
  后自动装配 `KcpAuthProvider`/迁移策略；无 provider、认证失败、拒绝、超时均 fail closed。
- **已实现**：`KcpConvNegotiator::CancelInitiator(a)` 清理取消/超时/失败握手并释放 pending；
  `KcpStream::AttachConvRegistry` 在会话关闭与 loop 拆除时幂等释放 active conv；p2p 单端口
  Pong 按 `a` 分发到等待协程，被动接纳失败路径补齐 `Abort()` 与 registry 绑定。
- **已实现**：`examples/kcp_conv_migration.cc` 演示信令 token 下发、密文协商回显与明文 Tag
  显式路径；`tests/test_kcp_dial.cc` 4 个用例覆盖 KcpStream/P2P 协商、PlainTag 显式 opt-in、
  缺 provider/取消/超时/token 拒绝与 conv 归零。
- **验收**：默认构型 780 tests / 0 failed；插件全开 790 tests / 0 failed；
  `UVPP_KCP_CONV_MIGRATION=OFF` 构建通过且不编译 `kcp_migration.cc`/`kcp_conv.cc`；
  新测试与迁移源文件在 Windows x64/macOS arm64/Android arm64 目标对象编译通过；计划标记落地。

---

## 11. 风险与缓解

| 风险 | 缓解 |
| --- | --- |
| 明文 Tag 被复制、篡改或重放 | 明文 Tag 迁移默认关闭，仅内网受控场景显式开启；文档写明不抵御抓包复制/中间人/重放；公网默认走 AEAD/HMAC 密文认证路径 |
| 去掉 PATH_CHALLENGE 后伪造包诱导迁移 | 密文路径必须先认证成功；序列号窗口/防重放 + 2s 限流；可选 `peer_id` AAD；无密钥 fail closed |
| `session_tag` 可预测或被复用 | 仅由 CSPRNG 生成 4 字节；握手绑定，会话销毁立即作废；允许 `0x00`，按完整 32 位值比较 |
| 并发握手选到同一分量或泄漏 pending | 统一锁 + pending 握手占位 `a`/`b`/`conv`；65536 上限；超时定时器；`defer`/RAII `ReleaseConv` |
| 跨节点 conv 碰撞覆盖旧会话 | 握手查表按 `peer_id` 分流：不同拒绝；相同按重连策略，完成校验后才替换 |
| 旧 KCP 对端不兼容 | 协商模式显式 opt-in；旧 raw 路径默认保持；`UVPP_KCP_CONV_MIGRATION=OFF` 完整裁剪 |
