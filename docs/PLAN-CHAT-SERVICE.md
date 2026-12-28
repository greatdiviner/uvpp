# 一次性身份文字聊天室：开发计划（chat-service，P0–P4）

> 规格来源：[UVPP 一次性身份文字聊天室 v1.4 实现方案与分批实施计划](https://my.feishu.cn/docx/Aj5odqqL2ogTuIxhu61cmhTmnOb)（2026-12-29，v1.4）
> 对齐记录：v1.2 → v1.4 的两处口径变更已回写到下面 —— ① 消息长度**只按 UTF-8 字节上限 1200** 校验（取消字符权重 / code point / 换行数等限制）；② 「最近 20 条 / 5 分钟 List 缓冲」改为**最近消息预览窗口**（ZSet，100 条且 30 分钟双裁剪，入房默认下发 30 条，重连按 `last_seq` 尽力补缺口，**不是离线消息**）。
> 本文效力：**批次与验收以本文为准**（可勾选、可排期）；协议字段、Redis 键细节、算法口径以源文档为准，两者冲突时源文档优先，本文的偏差必须回写源文档。
> 归属：`chat-service` 是 uvpp **之上**的独立服务，不进入 uvpp 核心库；uvpp 侧只补它需要的原语（见 §2）。

---

## 0. 结论先行

- 交付物不是一个新库，而是一个**跑在 uvpp 之上的独立服务**：P0 单节点文字聊天 MVP → P1 多节点/名片/回收 → P2 运营与持久化 → P3 一对一语音 → P4 扩展。
- 三条语义是全部设计的支点，任何实现不得绕过：
  1. **一次性设备身份**：`peer_id`（公开）+ `peer_secret`（私密，只存 SHA-256 哈希）。清本地数据即永久注销，`peer_id` 回收后**永不复用**；昵称不是身份。
  2. **断线不等于退出**：成员关系绑 `peer_id`，不绑连接、不绑 `node_id`；断线只把状态改 `offline`，重连自动回房且不重复占名额。
  3. **三条回收机制互斥且有优先级**：空房宽限（5 min）→ idle（24 h 无有效互动）→ 僵尸成员（30 天无上线/无互动）；心跳与名片查询**不算**有效互动。
  4. **最近消息预览窗口不是离线消息**：只保留最近 100 条且最多 30 分钟（先到先裁），入房/重连下发快照，窗口外不补、不报错、无未读计数；房间销毁即删。
- 与 PCDN 七件套共用基础设施：`registry::`（节点发现）、`config::`（阈值/开关）、`rpc::`（跨节点转发）、`observability::`（日志/指标）。这些在 uvpp 侧已经或正在就位，chat-service 不重复造。

---

## 1. 范围（对齐源文档 §2）

**做**：注册/登录（凭证对）、昵称、创建/搜索/邀请码加入、同名房间隔离、人数上限（默认 50，可选 20/50/100，硬上限 200）、文字消息与本地+跨节点 fan-out、断线保留成员、三条回收、最近消息预览窗口（默认 100 条 / 30 分钟，入房下发 30 条）、房间名片与列表、公开/私密、限流/背压/举报封禁、单条文本 UTF-8 字节上限 1200、心跳/重连/指标/健康检查/回收重试。

**不做**：账号体系与跨设备找回、语音（P3）、图片/文件/视频（P4）、永久聊天记录、多标签订阅、端到端加密、移动推送。

---

## 2. uvpp 侧需要先具备的能力（依赖清单）

| 能力 | uvpp 现状 | 缺口 / 动作 |
| --- | --- | --- |
| EventLoop + 协程 | 已有（C++23 `Task`/`co_await`） | 无；禁止在 loop 线程做阻塞 IO 是**约束**不是功能 |
| TCP / TLS / WebSocket | 已有（`transport::`、`web::`） | 无 |
| 定时器 / 取消 | 已有（`timer`、`CancelToken`） | 补：扫描类定时器（空房/idle/僵尸）的批量与抖动用例 |
| 日志 / 指标 | 已有（`observability::log`、`metrics`） | 无；默认不打印消息正文与凭证是**约束** |
| 内部 RPC | 已有（`rpc::`） | P1 新增 `ChatForward` 接口（源文档 §10.4 结构体） |
| 节点注册发现 | 已有（`registry::`，S1 / v5.63.0） | 可直接用；也可用独立 `chat:nodes`（源文档允许二选一，建议复用 `registry::` 以省一套心跳） |
| 配置中心 | 已有（`config::`，S2 / v5.65.0） | 用 `ns=chat` 下发阈值：`empty_grace_sec`、`idle_threshold_sec`、`zombie_threshold_sec`、`max_members` 上限、限流参数；灰度用 `selector.zones/roles` |
| 存储 | `store::redis`、`store::postgres` 已有客户端 | chat-service 自己的 key/表由它自己定义（见 §4） |

---

## 3. 批次计划

排期口径与 PCDN 七件套一致（每批固定动作：实现 + 测试 + 文档 + 版本/计划记录 + 全量验证）。批次编号沿用源文档 P0–P4。

### P0 单节点文字聊天 MVP

| # | 任务 | 交付物 |
| --- | --- | --- |
| P0-1 | 工程骨架：`chat-service/{src,tests,config}`、CMake 接入、配置/日志/指标模块 | 可编译可启动的空服务 + `--check-config` |
| P0-2 | `register`：生成 `peer_id`/`peer_secret`/`tag`，写身份 Hash + secret 索引（**同一 Lua/事务**） | `identity::Registry` + 单测（哈希不落明文） |
| P0-3 | WSS 接入 + `hello` 凭证校验 + 心跳 + 连接生命周期 + 明确错误码（`PEER_AUTH_FAILED`） | `session::Gateway` + 协议编解码单测 |
| P0-4 | 昵称设置/校验/默认值（不唯一） | `identity::Nickname` |
| P0-5 | 房间创建/加入/主动退出/人数上限/本地成员表（绑 `peer_id`） | `room::Manager` + 并发加入不超限用例 |
| P0-6 | 在线/离线状态、断线保留、重连自动回房（不重复占名额） | `presence` + 重连用例 |
| P0-7 | 本地 fan-out、`seq`、`client_msg_id` 幂等、每连接发送队列背压（1000 条 / 1 MB 判慢消费者） | `fanout::Local` + 慢消费者用例 |
| P0-8 | Redis 落地：身份/凭证索引、房间 info、成员 Hash、在线/节点计数、序号、邀请码、限流、去重 | `store::ChatStore`（接口 + Redis 实现） |
| P0-9 | 空房 5 分钟宽限 → `destroying` → `room_closed` 通知 → 最终清理；邀请码随之失效 | `recycle::EmptyRoom` |
| P0-10 | 24 小时 idle 回收：服务端时间校验、回收前二次读取、CAS 状态变更 | `recycle::Idle` |
| P0-11 | 最近消息预览窗口：`chat:room:{R}:ring` ZSet（member=消息 JSON，score=ts_ms），**100 条 + 30 分钟双裁剪**（`ZREMRANGEBYRANK` + `ZREMRANGEBYSCORE`，`EXPIRE 1800` 每次写入续期）；入房下发最近 30 条（`join_snapshot_limit`）；重连按 `last_seq` 窗口内补缺口、窗口外不补不报错；非成员不能读快照 | `fanout::RingWindow` + 裁剪/快照/补缺口用例 |
| P0-12 | 敏感词；**单条文本只按 UTF-8 字节数校验**（`max_text_utf8_bytes=1200`，超限 `MESSAGE_TOO_LONG` 且不截断；非空、合法 UTF-8、除换行外普通控制字符拒绝；前端 `TextEncoder` 预校验只是体验，服务端必复验）；注册/登录/发消息限流 | `moderation`、`ratelimit` + 字节边界用例（1200 整、超 1 字节、中文/emoji 多字节、纯空白/控制字符） |
| P0-13 | 多客户端联调脚本/简易网页 | `tools/chat-smoke` |

**P0 退出条件**（逐条可测，取自源文档 §14.P0 验收）：同名房间互不干扰；并发加入不超上限；断线→offline→宽限内重连恢复且不重复占名额；超宽限销毁、超 24h idle 即使有人在线也关闭并收到 `room_closed`；心跳/名片查询不延长 idle；重复 `client_msg_id` 不产生重复消息；慢消费者不阻塞 loop；**1200 字节以内可发（中文约 400 字 / 纯 ASCII 约 1200 字符），超出返回 `MESSAGE_TOO_LONG` 且不截断，绕过前端直连同样被拒**；**窗口超 100 条淘汰最旧、超 30 分钟被时间裁剪；新成员只收快照，重连缺口窗口内可补、窗口外不补不报错**；错误凭证 → `PEER_AUTH_FAILED` 后重注册获得新身份且旧 `peer_id` 不复用；销毁后邀请码失效、同名新房新 `room_id`。

### P1 多节点、名片、身份回收、僵尸清理

| # | 任务 | 交付物 |
| --- | --- | --- |
| P1-1 | `chat:nodes` 注册/心跳/TTL/健康检查（或直接复用 `registry::`） | `cluster::NodeTable` |
| P1-2 | 节点间 `ChatForward` RPC：超时、错误码、重试、**不二次转发**（防环路） | `rpc::ChatForward` + 双节点互通用例 |
| P1-3 | 房间 owner lease、owner 接管、回收扫描分片 | `recycle::OwnerLease` |
| P1-4 | 僵尸成员 30 天清理、成员计数对账、"全移除即删房"兜底 | `recycle::Zombie` |
| P1-5 | `peer_id` 90 天 `abandoned` → 再 30 天 `retired` + 墓碑索引（旧凭证 → `PEER_ID_RETIRED`，错凭证统一 `PEER_AUTH_FAILED`） | `identity::Retire` |
| P1-6 | idle 提前 10 分钟 `idle_warning` | `recycle::Idle` 扩展 |
| P1-7 | 名片聚合（5 分钟活跃窗口、Top3、`active_5m`/`msg_5m`）、名称搜索 ZSet、排序分页、私密房不进搜索 | `card::Aggregator`、`search::ByName` |
| P1-8 | presence 限频通知、凭证轮换、可选恢复码、短期 session token、多端在线 | `session::Token` |
| P1-9 | 监控大盘、告警、回收失败重试 | `metrics::Chat` + 告警规则 |

**P1 退出条件**：两节点用户同房互通且只向有成员的节点转发；owner 崩溃后租约过期、新 owner 接管且不重复关闭、不留孤立 key；活跃房间中离线 30 天成员被移除、期间上线或发言则保留；长期不用 peer 进入 abandoned/retired 且错误语义正确；名片 15 秒内更新；私密房不出现在搜索。

### P2 运营、稳定性与持久化

- PG 保存举报/封禁/管理员操作/审计/统计结果（**房间消息与成员状态仍以 Redis/内存为准，不做永久聊天历史**）。
- 举报处理后台、封禁/解封、强制关房；更完整的内容审核接入。
- Redis 高可用、备份/恢复演练、容量规划。
- 压测：50/100 人房、1000/5000 连接、消息风暴、慢消费者、节点宕机、Redis 故障、回收批量执行。
- 安全：伪造/爆破凭证、越权加入、刷房间/邀请码、key 注入、超大消息、回收竞态。
- 移动端 SDK 重连/网络切换/后台恢复/凭证安全存储；日志留存与合规清单。

**退出条件**：形成 QPS/延迟/CPU/内存/Redis 内存/带宽基线；举报封禁闭环；Redis 主从切换可降级且计数不永久错误；备份恢复演练有 RPO/RTO 记录。

### P3 一对一语音 / P4 扩展

P3：复用聊天长连接传呼叫信令，首版接成熟 WebRTC；媒体走独立 UDP，不与文字消息共用可靠流。P4：多标签订阅、多端同步、图片文件、可选持久历史、多人语音/SFU、端到端加密、移动推送、房间管理与禁言。

---

## 4. Redis 键总表（前缀 `chat:`，与源文档 §8 一致）

| 键 | 类型 | 用途 | TTL |
| --- | --- | --- | --- |
| `chat:peer:{peer_id}` | Hash | 身份记录（`secret_hash`/`nickname`/`tag`/`status`/`last_business_ts`/`abandoned_ts`） | 180 天滚动 |
| `chat:peer:secret:{secret_hash}` | String → peer_id | 登录索引，与身份记录**同步续期** | 同上 |
| `chat:peer:retired:secret:{secret_hash}` | Hash | 回收墓碑（有界） | 90 天 |
| `chat:peer:{peer_id}:route` | Hash | 在线路由（`node_id`/`connection_id`），纯临时 | 心跳续期 |
| `chat:room:{R}:info` | Hash | 房间字段（含 `empty_since_ts`/`idle_warning_sent`/`owner_node_id`/三个阈值） | 随房间 |
| `chat:room:{R}:members` | Hash | `peer_id → 成员 JSON`（nickname/tag/joined_ts/last_seen_ts/last_business_ts/status/last_node_id/last_connection_id） | 随房间 |
| `chat:room:{R}:online_count` | String | 在线成员数（`INCR`/`DECR`） | 随房间 |
| `chat:room:{R}:nodes` | Hash | `node_id → 该节点在线成员数`，每 field 15 s（Redis 7.4+ `HEXPIRE`；低版本用 `chat:room:{R}:node:{node_id}` String + `nodes:index` ZSet 清理） | 15 s 续约 |
| `chat:room:{R}:card` | Hash | 名片（`member_count`/`online_count`/`active_5m`/`msg_5m`/`last_msg_ts`/`creator_nickname`/`top_active_json`/`card_updated_ts`） | 60 s，可重建 |
| `chat:room:{R}:lease` | String | owner_node_id | 15 s（5 s 续约） |
| `chat:room:{R}:seq` | String | 消息序号（`INCR`） | 随房间 |
| `chat:room:{R}:ring` | ZSet | 最近消息预览窗口：member=消息 JSON，score=ts_ms；**≤100 条且 ≤30 分钟**双裁剪，写入即续期 | `EXPIRE 1800` |
| `chat:rooms:by-name:{name_hash}` | ZSet | 名称搜索（member=room_id，score=活跃排序分） | 房间销毁时删 |
| `chat:invite:{invite_code}` | String → room_id | 邀请码（销毁即失效且不复用） | 随房间 |
| `chat:rl:msg:{peer_id}` / `chat:rl:join:{peer_id}` / `chat:rl:create:{peer_id}` / `chat:rl:login:{ip}` / `chat:rl:ip:{ip}:msg` | — | 用户/行为/IP 限流 | 秒/分钟级 |
| `chat:processed:{client_msg_id}` | String | `message_send` 幂等 | 24 h |

**写路径顺序**：状态机变更（CAS）→ 成员/计数 → 名片（可丢）→ 通知。身份记录与 secret 索引必须同 Lua/同事务，避免半残状态。同一房间的 key 统一用 hash tag `{R}`（Cluster 下才能用同一 Lua 原子完成「加入房间」与「最终清理」）；`HEXPIRE` 低版本兼容方案见源文档 §8.3。

---

## 5. 与 PCDN 七件套的关系

- 共用：`registry::`（S1）、`config::`（S2）、`rpc::`、`observability::`；chat 的节点心跳与 PCDN 的 `reg:node:*` 可同池（Redis **A 控制面池**），但**键前缀独立**（`chat:` vs `uvpp:{env}:reg:`），互不影响拆分阈值。
- 不共用：房间/成员/名片/缓冲是 chat 私有的高频写键，量大时独立成第 4 个池（判定阈值同 PLAN-PCDN-SERVICES §4.3：CPU>60% 或 p99>2ms、内存>50%、单前缀 QPS>40%）。
- 依赖顺序：chat P0 只需 S1+S2（均已落地）；P1 的 `ChatForward` 与 `signaling::ClusterRouter`（S6）可共用"跨节点定向投递 + 排空"的同一套经验，但不共享代码——两者消息模型不同（chat 不需要会话粘性）。

---

## 6. 验收与风险

- 验收用例落在 `chat-service/tests/`：每条 P0/P1 退出条件对应至少一个用例，回收相关用例必须能构造"时间跳跃"（注入时钟），不允许靠真实等待 24 小时。
- 主要风险（源文档 §16 同口径）：**扇出放大**（100 人 × 1 msg/s × 100 B ≈ 1 MB/s，1000 人 ≈ 800 Mbps，故人数上限+房间级限流+慢消费者三者必须同时存在）；**回收竞态**（owner 双写：靠 CAS + owner lease + 回收前二次读取）；**凭证爆破**（注册/登录分离限流 + 错凭证统一错误码，不泄露 peer 是否存在）；**ID 复用**（`peer_id`/`room_id` 均永不复用，靠墓碑索引与随机空间保证）；**窗口内存**（100 条/房间按 1.5～2 KB 估约 150～200 KB，10 万活跃房约 15～20 GB，靠双裁剪 + TTL + 销毁即删 + `chat_room_ring_bytes` 监控压住）；**合规口径**（预览窗口不是聊天记录留存，依法留存由独立审计存储承担）。

## 7. 明确不做（与本计划无关的请求）

uvpp 核心库不为 chat 增加房间/消息/昵称/审核/回收任何代码；chat 的协议、状态机、扫描器全部在 `chat-service` 内。若后续需要"聊天能力进库"，那是新模块提案，需另立批次。
