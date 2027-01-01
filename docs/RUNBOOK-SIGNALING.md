# RUNBOOK — 信令面故障处置（`uvppd` / `sig:` 键空间）

> 面向 on-call。目标不是"把服务拉起来"，而是**不要在错误的前提下宣告成功**：这套信令面的
> 绝大多数事故不是崩，而是"看起来正常、悄无声息地丢帧"。所以每一节先写"怎么看出它正在
> 悄悄出问题"，再写动作。
>
> 范围：`uvppd` 与 `sig:conn` / `sig:route` / `sig:push` / 房间目录。PCDN 资源索引侧的运维
> 步骤见 `docs/RUNBOOK-PCDN.md`，两者不重叠。
> 配套设计见 `docs/DESIGN.md` 的 L9 各片记录，键空间见 `docs/API-REFERENCE.md`，
> 批次背景见 `docs/PLAN-SIGNALING.md` §14 L9。自 v7.24.6 起有效。

## 0. 先看这四个数

任何告警先拉 `uvppd` 的 `/metrics`，按顺序读：

| 指标 | 正常 | 它的意思 |
|---|---|---|
| `uvppd_connections_active` | 与预期在线数一致 | 本进程还挂着多少条接入连接 |
| `uvppd_route_tracked` | ≈ 本机在线 peer 数 | 本进程认为"我名下还有多少条 `sig:route`" |
| `uvppd_route_publish_failures` / `refresh_failures` | 近 1 min 为 0 | 写路由失败——**路由是加速器不是准入**，写失败不断连接，只能靠这两个数发现 |
| `uvppd_drain_stale_routes` | `0` | 上一次排空结束时仍指向本节点的路由条数 |

**关键判据**：`uvppd_route_tracked > 0` 而 `uvppd_connections_active == 0`、且进程不在
`draining`，说明有路由在"替一个已经没人接的 peer 续命"——往下看第 1 节的 TTL 兜底。

## 1. 节点被 kill -9（没有任何收尾）

**现象**：该节点从集群消失，同时 `sig:conn:{client}` 与 `sig:route:{peer}` 的键在 TTL 内还在。

**为什么不会立刻出问题**：两条键都有 TTL（`sig:conn` 45 s、`sig:route` 60 s，即
`kConnTtl` / `kSessionRouteTtl`）。崩溃残留最多活一个 TTL，不需要人工删键。

**动作**：

1. **不要**手动 `DEL sig:route:*`。手工删会与"新主已经接管"的写入竞争，删掉的是别人的路由。
2. 确认它是不是真的死了：`sig:conn` 里 `node` 字段全指向它、且 TTL 一直在被续 ⇒ 没死，
   是网络分区（见第 3 节）。
3. 让 TTL 走完。窗口内的代价是对端会往死节点扇出（`uvppd_push_frames_sent` 涨、
   对端 `uvppd_push_inbox_*` 不涨）。

**残余风险**：这一段就是为什么 `ack_required=false` 的 droppable 帧不能当可靠通道。

## 2. 滚动升级（本节点主动下线）

`Stop()` 的顺序是：`MigrateNotify` → 连接关闭 → 收尾协程按 owner 删键 → `live()` 归零
→ 才允许进 `EMPTY`。正常情况：

- `uvppd_drain_stale_routes == 0`、`uvppd_drain_route_errors == 0`、报告 `emptied == true`；
- 同一时刻**别的节点上的 peer 完全不受影响**（回归用例
  `uvppd_remote_rooms.restarting_node_a_never_disturbs_peer_on_node_b` 守着这条）。

异常判据：

| 现象 | 含义 | 动作 |
|---|---|---|
| `Stop()` 卡到 `deadline_after`，`remaining.stale_routes > 0` | `Retract` 失败（Redis 抖动/主从切换），路由删不掉 | 不要强摘节点。先看第 3 节；Redis 恢复后重试 `Stop()`，或接受"再等一个 TTL（60 s）"再摘 |
| `route_reconcile_failed == true` | 对账本身报错 | 排空会保守停在 `DRAINING`；修 Redis 连通性，别绕过 |
| `pending_peer_detach() > 0` 且不下降 | 收尾协程没在跑 | 查 `ServeDeferred` 是否被提前关掉（疑似 bug，抓栈） |

**为什么这么严**：提前进 `EMPTY` 不报错，只会让对端在这 60 s 里往一个刚下线的节点扇帧——
这种失败没有日志、只有丢包。

## 3. Redis 主从切换 / 抖动

**现象**：`uvppd_route_publish_failures`、`uvppd_route_refresh_failures`、
`uvppd_drain_route_errors` 同时抬头；`uvppd_route_retract_failures` 开始涨。

**行为（设计如此）**：

- 写失败不影响准入：跨节点扇出会退化成 offline，连接本身照常服务。
- 续期失败不影响连接：心跳照样回 Ack，路由可能到期（TTL 60 s）。
- 断开时删不掉：keeper **保留**在线标记（不记成"删过了"），排空对账因此不会把残留当干净。

**动作**：

1. 不要重启 `uvppd` 来"清干净"——那会踢掉正在服务的连接，而键本来会自己过期。
2. 确认从库提升后写恢复：`redis-cli PTTL sig:route:<peer>` 能看到正数即可。
3. 切换后若出现批量 offline，等一个 TTL 让路由自然过期，**不要**批量写键。

## 4. 排空卡住 / 摘不掉节点

按顺序排：

1. `uvppd_drain_stale_routes > 0` 且 `drain_route_errors == 0` ⇒ 真还有键。数一下
   `sig:route:*` 里值等于本节点 `node_id` 的条数，看它们的 TTL 是否还在被续。
2. `drain_route_errors > 0` ⇒ 对账报错，先修 Redis。
3. 都没有但就是不停 ⇒ 看 `uvppd_connections_active` 是否已归零：连接没关完，排空不会进入
   下一阶段（`shutdown_grace` 到期会强制关，检查它是否被配得过大）。

**禁止**：`kill -9` 自己来跳过排空。那会从"我删不掉"变成"没人删"，只能等 TTL。

## 5. 房间扇出异常

| 指标 | 含义 | 常见原因 |
|---|---|---|
| `uvppd_remote_room_fanout_offline` | 有成员查不到路由 | 对端节点刚崩溃/重启，或 `sig:route` 被 TTL 清掉还没重建 |
| `uvppd_remote_room_fanout_over_cap` | 目标数被 `max_targets` 截断 | 房间过大：调容量或拆房间 |
| `uvppd_push_inbox_offline` | 收到投递但本机没有该 peer 的连接 | 路由指向本机而连接已断——接管/断开的正常竞态，持续升高才是问题 |
| `uvppd_push_inbox_dropped` | 连接背压丢帧 | 客户端读得太慢；droppable 帧按设计可丢，非 droppable 丢了要查客户端 |

扇出**不回显发送者**（当前语义），排查时别把"发送者没收到"当 bug。

## 6. 单 peer 多条连接（接管）

同一 `peer_id` 的第二条连接会接管：旧连接收到 `KickNotify` 后关闭，
`uvppd_conn_takeovers` 涨，`sig:conn` 的 `connection_id` 换成新的。跨节点接管另记
`uvppd_conn_cross_node_takeovers`。

**判据**：`uvppd_conn_takeovers` 持续涨而客户端说"没收到 kick" ⇒ 查 `KickNotify` 是否被写进
了已关闭的连接（`CloseAfterFlush` 的 flush 边界）。

## 7. 变更前后必做的三件事

1. **跑两棵树**：默认树与 `UVPP_REDIS=ON` 树都要全量绿。Redis 路径的绝大部分逻辑只有第二棵
   树才编译，第一棵树绿不等于对。
2. **看六条 CI**：`check_layers` / `check_include_guards` / `check_proto_frozen` /
   `check_public_api_style` / `check_feature_macros` / `check_compose`（新增旗会改计数）。
3. **对账**：变更后第一次 `Stop()` 必须 `emptied == true` 且 `stale_routes == 0`。
   做不到就是"删不干净"，别急着上生产。

## 8. 已知未做（别指望它们）

- 注册与心跳已把 `sig:conn` + `sig:route` 合成一条 `EVAL`；**释放**（`Retract` +
  `sig:conn` 释放）仍是两条独立脚本，断开路径上有极窄的双写窗口。
- 没有 Redis 侧的房间数上限：跨节点房间成员数由目录自身把关，Redis 里没有第二道闸。
- 没有主动故障注入框架：kill -9 / 主从切换靠人工演练，自动回归只有
  `restarting_node_a_never_disturbs_peer_on_node_b` 这一格。
- QUIC 服务端后端尚未选型（§14.8），当前 QUIC 只用于客户端建连。
