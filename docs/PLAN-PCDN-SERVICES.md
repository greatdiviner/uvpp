# PCDN 全套服务端：设计裁决与开发计划

覆盖七个服务：**信令服务**、**资源索引更新/查询服务**、**热度汇聚计算服务**、**部署任务生成与下发服务**、**配置中心服务**、**打洞配套服务（STUN 等）**、**服务注册发现（Redis）**。

本文只写：现状盘点、归属与形态裁决、每个服务的规格（接口 / 存储 / 失败模式）、横切约束、批次排期与验收口径、不做清单。协议字节级细节、字段编号一律以代码与既有 PLAN 为准，不在此复述。

纪律不变：库内**只提供服务组件，不做业务拓扑**；每批必须能单独编译、能测、能交付，退出条件写在批次上。

关联：这些服务的**管理面（南北向）REST 接口**——配置查询、任务下发、状态与指标查询——由
`docs/PLAN-REST-API.md` 覆盖（JSON 依赖 minijson）；东西向服务间 RPC 仍走 protobuf（`PLAN-PROTOBUF`）。

---

## 0. 结论先行

| 问题 | 裁决 |
| --- | --- |
| 七个服务是一个进程还是七个 | **一个二进制 `uvppd`，七种角色**（`--role`）。共享配置/注册/指标/日志/优雅退出骨架；进程隔离靠进程数，不靠代码复制 |
| 库还是独立仓库 | **库内提供组件（`config::`/`registry::`/`pcdn::heat::Aggregator`/`pcdn::resource::Index/Planner`/`signaling::ClusterRouter`/`p2p::stun::Server`），可部署入口放 `apps/uvppd/`**；业务策略（节点准入、计费、调度权重）留在 apps |
| 存储分工 | **PostgreSQL 权威、Redis 加速与派发**。写：先 PG 事务后 Redis 投影；Redis 失败不回滚，靠 TTL + repair 扫描收敛。读：Redis 命中即回，miss 回源回填，负缓存防穿透 |
| 一致性 | **最终一致**，对外承诺窗口：索引 ≤ 2 s、热度 ≤ 10 s、任务 ≤ 2 s、配置 ≤ 1 s、注册 ≤ 1 s（租约 15 s） |
| 自研 TURN | **不**。coturn 兜底 + 已有 `p2p::turn` 客户端；自研 `turn::Server` 只有在中继占比 > 8% 且成本可算时才立项 |
| 排期 | S1–S8，从 `v5.63.0` 起顺延。版本号受共享 main 抢号影响，**以落地时实际 MINOR 为准**，本文只用 S1–S8 |

---

## 1. 现状盘点（决定“补什么”）

### 1.1 已有可复用件

| 能力 | 现有 | 位置 |
| --- | --- | --- |
| 信令协议 / 会话 / 序号 ACK / 去重 / 离线补发 | 已交付 | `signaling/`（`signal_channel.h`、`signaling.h`、`signaling_policy.h`、`signaling_ops.h`） |
| 信令节点列表与刷新 | `Discovery` + `NodeProvider`（Static/DNS/Callback） | `signaling/discovery.h` |
| token / 票据签发校验 | `signaling::TicketSigner`、`pcdn::resource::TicketSignerPort` | `signaling/`、`pcdn/resource/query.h` |
| 权威资源目录（内存 / PG 两实现） | `ResourceCatalog` / `MemoryCatalog` / `PgCatalog` / `PgPoolPort` | `pcdn/resource/catalog.h`、`pg_port.h`、`docs/sql/0001_pcdn_catalog.sql` |
| 索引 Redis 投影 | `RedisIndex` + `RedisExecutor` + `RedisCommandPort` | `pcdn/resource/redis_index.h`、`redis_executor.h` |
| 候选选择 / 票据 / 缺块上下文 | `query.h`（`SelectionOptions`、`BlockSelection`、`TicketGrant`） | `pcdn/resource/query.h` |
| 数据面（被请求侧）/ 部署执行器 / 灰度熔断 | `data_plane.h`、`deploy.h`、`TaskManager`、`rollout.h` | `pcdn/resource/`、`pcdn/deploy_task.h` |
| 热度计数（节点本地） | `pcdn::heat::Counter` + `Cell` + 键编解码 | `pcdn/heat.h` |
| Redis 客户端（连接/池/订阅/超时） | 已交付 | `store/redis/` |
| PostgreSQL 客户端（连接/池/结果/参数/超时） | 已交付 | `store/postgres/` |
| 服务间 RPC（Stream 上 24B 头） | `rpc::Client/Server` | `rpc/rpc.h` |
| HTTP 服务 / 指标导出 / trace / 日志模板 | `web::http_server`、`observability/` | `web/`、`observability/` |
| STUN 服务端（RFC 5780 双 IP 探测） | `stun::Responder` | `p2p/stun.h` |
| 服务注册（Consul 客户端） | `integrations::consul_client` | `integrations/` |
| 限流 / 熔断 / 探测 | `resilience/` | `resilience/` |

### 1.2 缺口（七个服务真正要补的东西）

| # | 缺口 | 属于 |
| --- | --- | --- |
| G1 | 注册中心：Redis 租约注册 + 变更事件 + 分片表 + 与 `NodeProvider` 对接 | `registry::`（新模块） |
| G2 | 配置中心：版本化文档 + 原子 revision 发布 + 订阅推送 + 客户端缓存 | `config::`（新模块） |
| G3 | 索引对外服务化：announce/withdraw/lookup 的事务边界、lease 清扫、负缓存、repair | `pcdn::resource::IndexService` |
| G4 | 热度汇聚：幂等上报、窗口滚动、单写者归并、TopN 投影 | `pcdn::heat::Aggregator` |
| G5 | 部署任务：生成（热度+容量+地域）、下发（push/pull）、租约与重试 | `pcdn::resource::Planner` + `pcdn::deploy::Dispatcher` |
| G6 | 信令集群化：会话路由表、跨节点投递、优雅排空 | `signaling::ClusterRouter` + `RouteStore` |
| G7 | STUN 服务化：多 worker、多 IP 绑定、限流、探测回执指标 | `p2p::stun::Server` |
| G8 | 可部署形态：`uvppd` 多角色、健康检查、优雅退出、compose/清单 | `apps/uvppd/` |
| G9 | 浏览器只能走 **WSS（443/TCP）** 接入信令（QUIC / TLS-TCP 是原生客户端通道） | `signaling::WssGateway` + `Server::ServeStream`（S6b，v5.69.0） |

**不做**：把 `pcdn::Server`（节点侧被请求者）搬进服务端；那已经是库里交付的东西。

---

## 2. 形态与分层

### 2.1 单二进制多角色

```
uvppd --role=signaling|index|heat|deploy|config|stun  [--config=path] [--node-id=...]
```

- 六个角色共用一个 `ServiceHost`：配置加载（`config::Client` 冷启动用本地文件 + 环境变量兜底）→ 注册（`registry::Member`）→ 起服务 → `/healthz`、`/metrics` → SIGTERM 排空（先摘注册，再拒新会话，等 in-flight 归零，最长 10 s）。
- 角色之间**只通过 Redis / PG / RPC 交互**，不共享内存，因此同机多进程与多机部署是同一条代码路径。
- `registry` 没有独立角色：它是所有角色的内嵌客户端 + 一个可选的 `--role=registry`（用于跑 GC/rebalance 单写者任务）。

### 2.2 模块与层

| 模块 | 依赖方向 | 备注 |
| --- | --- | --- |
| `registry` | `registry → store(redis)`, `registry → core` | 不依赖 `pcdn`/`signaling` |
| `config` | `config → store(postgres, redis)` | 不依赖业务模块 |
| `signaling` | `signaling → registry`, `signaling → store(redis)` | 只在集群化批次新增 |
| `pcdn` | `pcdn → registry/config`, `pcdn → store` | 已有 `pcdn → store` 登记 |
| `apps/uvppd` | 全依赖 | 层检查里登记为 `apps`，**只能被 apps 自己依赖** |

三件必做：`check_layers.py` 登记新模块与边；`check_include_guards.py`（`#pragma once`）；伞头（`registry.h`、`config.h`）合计入 `uvpp/uvpp.h` 的**可选分支**（`UVPP_HAS_REDIS`/`UVPP_HAS_POSTGRES` 关闭时伞头为空壳）。

---

## 3. 服务规格

### 3.1 服务注册发现（`registry::`，S1）

**语义**：租约注册（不是永久注册）、事件驱动发现、分片表、单写者维护任务。

| 项 | 规格 |
| --- | --- |
| 注册 | `SET reg:n:{node_id} <json> EX 15`（5 s 心跳刷新）；`ZADD reg:role:{role} {ts} {node_id}`；`PUBLISH reg:ev '{"t":"up|update|down","role":...,"node":...}'` |
| 发现 | 启动 `ZRANGEBYSCORE` 拉全量 → 订阅 `reg:ev` 增量 → 本地快照（`epoch` 单调）→ 去抖 50 ms 后回调 |
| 租约失效 | 单写者扫描 `ZRANGEBYSCORE reg:role:{role} -inf now-15s` → `DEL` + `PUBLISH down`。扫描周期 3 s，锁 `lock:reg:gc`（PX 10 s） |
| 分片 | 一致性哈希 256 vnode/节点；`reg:shard:{role}` HASH `shard → node`；rebalance 两阶段（先双写新映射 10 s，再删旧） |
| 客户端 API | `Member{node_id, role, zone, endpoint, capacity, meta, ver}`、`Registry::Register(Member)`、`Registry::Watch(role, cb)`、`Registry::Snapshot(role)`、`Registry::ShardOf(role, key)` |
| 与现有对接 | 新增 `registry::RedisNodeProvider : signaling::NodeProvider`，`signaling::Discovery` 不改一行即可接 Redis |
| 降级 | Redis 不可用 → 用上次快照 + 本地文件缓存（`--registry-cache=path`），注册失败则只读模式起服务并打点 `registry_degraded` |
| 失败模式 | 时钟漂移（用 Redis `TIME` 而非本地钟算租约）；脑裂（分片单写者靠锁，锁过期必须重新读全量再写） |

**验收**：注册/下线 1 s 内事件可见；杀掉一个节点 15±3 s 摘除；1000 节点快照拉取 P95 < 30 ms；Redis 断开重连后快照收敛 ≤ 3 s。

**落地记录（v5.63.0）**：本节上方表格是规划形态，实际实现按下面这几处口径收敛，后续批次以"落地记录"为准。

- 键形态：`reg:node:{node_id}` 用 **HASH**（行式 `k=v` 字段 `v/id/roles/pub/int/region/zone/ver/inst/cc/mc/status/started/updated/epoch/exp`，`EXPIRE 16s`），不是 JSON STRING；`reg:nodes`（SET）与 `reg:role:{role}`（SET）都是**成员集合**，不再兼存心跳时间（存活判定只看 `reg:node` 的 TTL 与记录里的 `exp`）；事件通道 `reg:events`。
- epoch 替代时间戳比较：`Register()` 每次加一（重复注册、旧记录已过期都加），旧 epoch 的 `Heartbeat/UpdateStatus/Deregister` 一律 `UV_EPERM`。这是"被 kill 的旧进程复活"的唯一防线。
- 过期是读时行为：`Get/List/ListByRole` 自己过滤 `lease_expire_unix_ms`；`RunMaintenance()` 只补 `kExpired` 事件与回收 `reg:nodes`/`role:*` 残留，扫描周期 3 s。理由与 `signaling::CatalogService` 一致：清扫一停，死节点就重新变活。
- 事件在锁外分发：回调可重入 `Get()`/`Unsubscribe()`，持锁分发必然自锁（有专门用例钉住）。
- `RegistryNodeProvider` 是**适配层**：按角色过滤事件，并维护本地订阅 id → 注册中心 id 映射（否则两个消费者会互相取消订阅）。
- Redis 路径通过 `RedisCommandExecutor` 端口 + 假实现验证（`-DUVPP_REDIS=ON` 独立构建树），`PlanPut/PlanErase` 是纯函数，命令形状在无 Redis 环境也可断言。
- 分片表（`reg:shard:{role}`）、单写者维护锁（`lock:reg:gc`）、快照文件降级三项**尚未落地**，留给 S6（信令集群路由）与 S8（`uvppd` 外壳）——S1 只交付"成员表 + 变更通知 + 只读视图"。

---

### 3.2 配置中心（`config::`，S2）

| 项 | 规格 |
| --- | --- |
| 权威 | PG：`config_doc(ns, key, revision, doc jsonb, schema_ver, updated_by, updated_at)` + `config_release(ns, revision, note, created_at)`；`revision` 单调 |
| 缓存 | Redis：`cfg:doc:{ns}:{key}` = `{revision, doc}`（无 TTL，靠事件失效）；`cfg:rev:{ns}` = 当前 revision；`cfg:chan:{ns}` pub/sub |
| 发布 | **原子**：单事务写多条 `config_doc` + 一条 `config_release` → 提交后 `SET cfg:rev` + `PUBLISH`。读者只认 `revision`，不认“逐条可见” |
| 订阅 | `Client::Watch(ns, cb)`：先 `GET cfg:rev` 比对本地 → 不同则全量拉差异 key（`revision > local` 的行）→ 订阅增量。断线重连走同一路径 |
| 客户端缓存 | 进程内 map + `revision`；内存 KV 用 `std::shared_ptr<const Doc>`（读不加锁，发布时整体换指针） |
| 灰度/覆盖 | `config_override(ns, key, selector, doc, revision)`，`selector` 支持 `node_id` 列表 / `zone` / `role`；解析顺序：override > 基线 |
| 类型 | 文档 = JSON（复用 `integrations::json_scan`）；强类型读取 `Get<T>(ns,key)` 用显式 `from_json`，**不做反射式魔法** |
| 密钥 | 单独 namespace `secret`，值用 `p2p::Seal`（AEAD）加密存 PG，Redis 只缓存密文，客户端用节点密钥解 |
| 失败模式 | 发布了坏配置：`Rollback(ns, revision)` 把 revision 指回旧值（PG 保留历史行，不删）；客户端未收到事件 → `revision` 轮询兜底（每 30 s） |
| 自举 | `uvppd` 启动读本地文件 + `UVPPD_*` 环境变量，起来后再用配置中心覆盖（避免“配置中心连不上就起不来”） |

**验收**：发布到全部订阅者生效 P99 < 1 s（本地 Redis）；连不上配置中心时进程仍能起（`config_degraded` 计数）；回滚 1 s 内生效；1000 key 全量拉取 P95 < 100 ms。

#### 落地记录（v5.65.0，S2）

**三处与上表不同，每一处都是被"回滚必须可审计"或"库不带 JSON 解析器"逼出来的**，改口径而不是改实现：

1. **回滚是"再发布"，不是"把 revision 指回旧值"**。`Rollback(ns, to_revision)` 读出
   `to_revision` 时点的全集，作为**新 revision** 重新发布。指针回退会让"读者只认 revision
   单调"这条前提失效（回退后 revision 会重复），也会让审计日志里出现两段同号历史。
   代价是回滚要多写一遍内容行，收益是历史只增不改、任何时刻都能重放到任意版本。
2. **删除也是追加**：`config_doc_tombstone(ns, key, revision)`。`DELETE FROM config_doc`
   会让 `Rollback` 无法重建"那时把这个键删掉了"这个事实——被删的键已经没有历史行。
3. **`selector` 存行式文本**（`node_ids=a,b` / `zones=z1` / `roles=signaling`），不存 jsonb。
   库不带 JSON 解析器，把选择器塞进 jsonb 只会让读路径再引一个解析器；行式与 registry
   的记录编码同构，未知维度整条拒（拼错的 selector 不会退化成"匹配所有人"）。

其余落地细节：

| 项 | 落地形态 |
| --- | --- |
| 语义/介质分离 | `ConfigService`（语义层，含校验、事件、统计、覆盖解析）只依赖 `ConfigStore` 端口；内存 `MemoryStore` 与 `PgConfigStore` 共用同一套语义 |
| 发布原子性 | PG 路径 `INSERT INTO config_release ... SELECT COALESCE(MAX(revision),0)+1 ... RETURNING revision` + 内容行，**同一事务**；内存路径先攒齐再提交，任何一条不合格都不留半成品 |
| 缓存键 | `cfg:rev:{ns}`（不过期，作为投影判据）、`cfg:doc:{ns}:{key}`（值 `"<revision> <schema_ver>\n<doc>"`，TTL 10 min 防冷键堆积）、`cfg:chan:{ns}`（消息体 `rev <revision> <k1,k2\|->`） |
| 缓存正确性 | 命中后仍与 `cfg:rev` 比对：文档 revision 低于当前 revision 视为**未命中**并回源（"旧文档 + 新 revision"绝不返回）；投影写失败只降级成下一次回源，不向调用方报错 |
| 订阅语义 | 只投 `revision` + 变更/删除键名，消费者自己回查——避免"事件里塞整份配置"导致的乱序覆盖 |
| 覆盖解析 | 特异性 `node_ids 4 > zones 2 > roles 1 > 空 0`，同级后写者优先；多维度非空时按 AND 匹配；`Snapshot(ns, who)` = 基线 + 覆盖 |
| 校验 | 空批次 / 重复键 / 控制字符 / 超长 ns(64)、key(128)、doc(256 KiB) 一律报错（`UV_EINVAL` / `UV_EMSGSIZE`），不静默截断 |
| 判据 | OFF 树 1221 项、ON 树 1442 项全绿；`check_layers.py` 登记 `config` 模块（依赖 `core` + `store`） |

**留到后续批次**：`secret` 命名空间的 AEAD 加密（等 S8 的节点密钥下发就位）、客户端
`revision` 轮询兜底（随 `apps/uvppd` 的自举与降级路径一起做）、pg 通知进 Redis 的进程内桥
（现在 PG 发布方自己刷投影；多写者场景需要 `LISTEN/NOTIFY`，S8 一起）。

---

### 3.3 资源索引更新/查询服务（`pcdn::resource::IndexService`，S3）

写多读更多、租约制、必须能扛 announce 风暴。

**写入路径（announce）**

1. 校验：节点已在 `registry` 且租约有效；`file_id` 规范（`file_id.h`）；块清单 ≤ 512 条/请求，超出分片提交；块哈希算法白名单（`sha256` / `blake3`，`PLAN-PCDN` §2.6）。
2. PG 事务：`INSERT ... ON CONFLICT DO UPDATE` 写 `block_replica(file_id, block_idx, node_id, lease_expire)`，同事务 upsert `file` / `block`（`docs/sql/0001_pcdn_catalog.sql` 已建表，本批加 `0002_pcdn_services.sql` 增 `file_stat`、`node_load`）。
3. Redis 投影（提交后、可失败）：`SADD idx:b:{group} node_id`、`HSET idx:bf:{file} block_idx group`、`ZADD idx:lease:{node} {expire_ms} "file:block"`。
4. 返回 `RegistrationResult{accepted, rejected[], lease_expire}`；被拒原因逐条回。

**读取路径（lookup）**

```
Lookup(file_id, block_range, need) →
  1) 负缓存 idx:miss:{file} （TTL 1 s）
  2) idx:bf:{file} → groups ；每 group SSCAN idx:b:{group} 取候选（≤ need*3）
  3) 候选打分：RTT hint（query.h 的 RttHint）× 节点负载（node_load）× 地域亲和 × 热度权重
  4) 返回 BlockSelection + 由 TicketSignerPort 签票据
```
Redis 未命中 → 回源 PG（`block_replica` + `lease_expire > now`）→ 回填 Redis（TTL = 剩余租约，最长 5 min）。

**清扫与修复**

- 租约过期：单写者按 `idx:lease:{node}` 的 ZSET 范围 `ZRANGEBYSCORE -inf now` 逐个 `SREM`（pipeline，按 200/批）；PG 侧由 `deploy` 角色的每日任务 `DELETE ... WHERE lease_expire < now`。
- repair 扫描：对比 Redis 与 PG 的抽样（每 10 min，随机 1000 个 file），差异数 > 0.1% 打点 `index_repair_divergence` 并整 key 重投影。

**不可协商项**：单条 announce ≤ 512 块；查询返回候选 ≤ `need*3`；**Redis 只做投影，任何读都不能只信 Redis 就跳过租约判断**（Redis 里的 lease 分数可能比 PG 新，也可能旧）。

**验收**：单节点 5 万块 announce 全量 30 s 内完成且 PG 无死锁；lookup P99 < 8 ms（本地 Redis/PG）；租约到期 30 s 内不再出现在候选；Redis 清空后重投影 60 s 内恢复到 PG 口径。

---

#### 落地记录（v5.68.0，S3）

**两处与上表不同**，都是被"投影不能被误信 / b: 组被所有文件共用"逼出来的：

1. **Redis 键不加 `{file_id}` hash tag**，用 `uvpp:index:b:{group}` / `bf:{file}` /
   `lease:{node}` / `miss:{file}`（前缀 `IndexOptions::key_prefix` 可配）。`b:{group}` 被
   不同文件的块共用，`{file}` 会把同一个副本集按文件撕开；批量一律逐 key pipeline，
   不需要同 slot。`b:` SET 不设 TTL（成员靠 `ZRANGEBYSCORE` 清扫），`bf:` 用 `PEXPIRE`
   （TTL = min(剩余租约, `file_index_ttl_max_ms`=5 min）），`lease:` score = 到期 ms。
2. **`group` 与 `block::GroupOf(bid)` 同算法同输入**：`XXH64("<64 位小写 hex file>.<block_id>")`
   的 16 位小写 hex（= `block::BlockKey::ToBid()` 文本的 XXH64），不再另起一套 hash 输入。

其余落地细节：

| 项 | 落地形态 |
| --- | --- |
| 语义/介质分离 | `IndexService`（语义层）只依赖 `IndexStore` / `IndexCache` / `NodeLeasePort` 三个端口；`MemoryIndexStore`+`MemoryIndexCache`、`PgIndexStore`、`RedisIndexCache` 共用同一套校验/打分/票据/统计 |
| 公告 | `Announce` 整请求错：`UV_EINVAL`（空 node_id/空摘要/total_size=0/显式过期租约）、`UV_EMSGSIZE`（> 512 块）、`UV_EPERM`（`NodeLeasePort` 说不在租）；逐块拒因 `unsupported_hash_algo / zero_hash / block_id_out_of_range / duplicate_block`，其余块照常接收；`file_stat` + 全部副本同事务（`PgIndexStore::UpsertFile`） |
| 投影写入 | 提交后写，失败只置 `AnnounceResult::projected=false` 计 `cache_failures`，announce 仍成功；TTL = min(剩余租约, 5 min) |
| 查询 | 负缓存 `miss:{file}`（1 s，仅"权威也没有在租副本"时写）→ 投影（`bf`→`b`→`ZSCORE>now`；**任一块拿不到在租候选即整单回源**）→ 权威（`FILE_STAT` + `block_replica` 过滤 `lease_expire > now`）→ 回填投影（`backfills++`）；权威没有该文件 → `UV_ENOENT`；`block_ids` 空 = 全部块，超过 `max_lookup_blocks` → `UV_EMSGSIZE` |
| 候选与打分 | 每块候选 ≤ `need*3`、返回 ≤ `need`；`ScoreCandidate` 全整数 0..1000 桶加权（rtt `/500`、load 反比、zone 同区、heat/priority 截顶）；`RankCandidates` 终结于 `node_id` 升序（同分顺序两次查询一致） |
| 票据 | 有 `signer` 且有 ≥1 可调度块时 `IssueTicket`（`block_ids` 只含可调度块、`client_id` 透传、`issuer="pcdn-index"`、`expires_at = now + ticket_ttl_sec`）；无签名器则 `ticket` 为空 |
| 清扫 | `SweepExpiredLeases(node, now, batch)` 只清投影（`ZRANGEBYSCORE ... LIMIT` → `SREM`+`ZREM`）；权威侧过期由 `IndexStore::DeleteExpired` 删；`lease_expire IS NULL` 的目录老行按"不在租"读回（`COALESCE(...,0)`） |
| 修补 | `Repair(sample_size, now)`：`SampleFiles` → 按 lookup 同规则读投影与权威 → 不一致整份 `Reproject`；`divergent*1000 > sampled*repair_threshold_permille` 置 `threshold_exceeded`；无投影层 → `UV_EINVAL` |
| PG 表 | `docs/sql/0002_pcdn_services.sql` 追加：`block_replica` 增列 `lease_expire / block_sha256 / hash_algo / block_length` + `lease_expire` 索引；新表 `file_stat(file_id_sha256 pk, total_size, block_count, ...)`、`node_load(node_id pk, zone, load, priority, weight, heat, updated_at)`；`ON CONFLICT` **不覆写** `endpoint_ref`/`state` |
| 判据 | OFF 树 + PG 树 + Redis 树全绿；`test_index_service.cc` 14 项、`test_index_redis_cache.cc` 3 项（假 `IndexRedisExecutor`）、`test_index_pg_store.cc` 4 项（假 PG 服务端）；层检查与 header guard 不变（pcdn 依赖表未动：`store` 已含 postgres/redis 客户端） |

**留到后续批次**：`index_registry.h` 适配（把 `registry::Registry` 包装成 `NodeLeasePort`，随 S8 节点服务装配一起做）；`b:{group}` 超大规模集合的 `SSCAN` 分页取候选（当前 `SMEMBERS` + 服务层 `need*3` 截断）；跨 Redis 集群的多 key 原子性（当前逐 key pipeline，不做事务）。

---

### 3.4 热度汇聚（`pcdn::heat::Aggregator`，S4）

| 项 | 规格 |
| --- | --- |
| 上报 | 节点每 5 s 发增量：`{node_id, epoch, seq, deltas[{key, hits, bytes}]}`；`seq` 单调 |
| 幂等 | 键 `(node_id, epoch, seq)`：`SADD heat:dedup:{node}:{epoch} seq`（TTL 300 s），重复直接 200 |
| 暂存 | `HINCRBY heat:in:{key} hits/bytes`（按 key 聚合，不按节点） |
| 归并 | 单写者（锁 `lock:heat:{shard}` PX 10 s）每 10 s 把 `heat:in:*` 扫成 `heat:z:60s`；每 60 s 滚入 `heat:z:300s`；每 300 s 滚入 `heat:z:3600s`；滚动公式统一：`score = Σ w_i * 2^(-age/half_life)`，`half_life` 60 s/300 s/3600 s |
| 落库 | 每 5 min 把 `heat:z:300s` TopN（每分片 2000）+ 全量聚合值写 PG `heat_rollup(bucket_ts, key, kind, score)`（按天分区） |
| 投影 | TopN 写 `heat:top:{shard}`（ZSET，容量 2000）供索引打分与部署规划读 |
| 归属 | 键口径与服务端必须唯一：`heat::Key = pcdn::piece::Key`（`Group`+`Index`）与 `file_id` 两种 kind，**不新增第三种** |
| 失败模式 | 节点重启 `epoch` 变 → 旧 epoch 的 dedup 键自然过期；写者挂了 → 锁过期后新写者重扫（窗口可重复扣减但衰减公式保证收敛，且 `heat_rollup` 只存聚合值不存增量） |

**验收**：10 万 key × 200 节点/分钟的增量，单写者 CPU < 30%；重复上报 3 次不改变分数；窗口滚动 1 h 后冷 key 分数衰减到 1/2；TopN 与 PG 5 min 聚合值抽样误差 < 0.5%。

#### 落地记录（v5.71.0，S4）

**与上表不同的六处**（都是把「可精确断言 / 单写者按分片推进 / 防重复计数」落到整数实现的结果）：

1. **分数是整数定点**：1 hit = `kScoreScale = 1000` 分，窗口分数是 `uint64`，衰减就是
   `score >> ticks`（`ticks ≥ 63` 为 0）。内存实现与 Redis 实现逐位一致，测试断言精确值，
   不依赖浮点舍入；`bytes` 独立累计，不混进分数。
2. **三个窗口是「质量守恒的阶梯半衰」，不是三个独立连续衰减器**：`z60` 每 60 s 减半，
   减半流出的那一半 `ZINCRBY` 进 `z300`；`z300` 每 300 s 减半，流出的一半进 `z3600`；
   `z3600` 每 3600 s 减半（不再下滚）。同一份热度在任一时刻只在一个窗口承担衰减，
   不重复计数；新到增量在衰减之后排空，进 `z60` 时不立刻打折；单次滚动跳拍
   （`elapsed / period > 1`）时一次补 `ticks` 个半衰（一次右移 `ticks` 位）。
   与 `Σ w_i * 2^(-age/half_life)` 的误差来自 tick 粒度量化（60 s / 300 s 一阶），
   1 h 冷 key 在 `z3600` 上恰为 1/2，「1 h 衰减到 1/2」的验收口径一致。
3. **暂存键按分片带前缀**：`<p>:in:{s}:{key}`（HASH `hits/bytes`，`PEXPIRE staging_ttl_ms`）
   + 索引 `<p>:ink:{s}`（SET，`SADD` key 文本），而不是 `heat:in:{key}`。分片锁
   `lock:heat:{s}`（`SET 1 NX PX lock_ttl_ms` = 10 s）是分片作用域，写者按分片推进，
   暂存键带分片号才与锁的作用域一致；`Drain` 时 `SMEMBERS ink` → pipeline `HGETALL` + `DEL`
   → `DEL ink`。
4. **分片与时钟元数据**：默认 `shard_count = 16`，`shard = FNV-1a64(规范键文本) % shard_count`；
   每分片一个 `<p>:meta:{s}` HASH（`t60/t300/t3600/top/rollup` 五个时钟，ms），用来跳拍补
   衰减与节流投影/落库；首次滚动把五个时钟置为 `now`（首拍只排空不衰减）。
   `Roll` 逐分片 `TryLock`，拿不到就 `shards_locked_out++` 跳过（不是错误）；
   `RollResult` 的 `ticks_* / drained_deltas / ...` 是本次调用跨分片的合计。
5. **键文本是唯一口径**：`p:<16 位小写 hex group>:<十进制 index>` 与 `f:<64 位小写 hex 摘要>`，
   `ParseHeatKey` 严格（大写、前导零、越界、未知前缀一律 `UV_EINVAL`）；内存与 Redis 存
   的都是这段文本，不存二进制结构。
6. **落库**：`heat_rollup(bucket_ts, kind, key, score, bytes, updated_at, pk(bucket_ts, kind, key))`，
   `kind` 存 SMALLINT 枚举（1 piece / 2 file）；`bucket_ts = now - now % rollup_period_ms`
   （默认 300 s）；每桶一个事务逐行 `INSERT ... ON CONFLICT (bucket_ts, kind, key) DO UPDATE
   SET score = EXCLUDED.score, bytes = EXCLUDED.bytes, updated_at = now()`（重试/双写幂等）；
   `bytes` 取自分片桶表 `<p>:bkt:{s}`（HASH，`AddBucketBytes` → `HGETALL` + `DEL` 的
   `TakeBucketBytes`）；`heat_delta` 表已建但热路径不写（审计留到需要回放/对账时）；
   **按天分区留后续**（当前普通表，主键含 `bucket_ts`，后续 `PARTITION BY RANGE (bucket_ts)`）。

| 项 | 落地形态 |
| --- | --- |
| 文件 | `include/uvpp/pcdn/resource/heat_aggregate.h` + `src/.../heat_aggregate.cc`（语义层 `Aggregator`、端口 `HeatStaging`/`HeatRollupStore`、`MemoryHeatStaging`/`MemoryHeatRollup`）；`heat_redis_staging.h/.cc`（`UVPP_HAS_REDIS`）；`heat_pg_rollup.h/.cc`（`UVPP_HAS_POSTGRES`）；伞头 `uvpp/pcdn.h` 三个分支接入 |
| `Report` | 空 `node_id` / 某 delta `hits==0 && bytes==0` → `UV_EINVAL`；`deltas.size() > max_deltas_per_report`(4096) → `UV_EMSGSIZE`；去重 `MarkReport(node, epoch, seq)` 为 false → `duplicate=true, accepted=0`；按分片 `Stage`，任一分片失败则 `UnmarkReport` 回滚去重键并 `stage_failures++` 后返回错误（同 seq 重试仍可接收） |
| `Roll(now)` | 逐分片：z3600 tick → z300 tick（流出进 z3600）→ z60 tick（流出进 z300）→ `Drain` 进 z60（`hits*1000`）+ 有 `rollup` 时 `AddBucketBytes` → TopN 投影（`now - top_projected_at >= top_project_interval_ms`，读 z300 排序截断到 `top_n_per_shard` 写 `SetTop`）→ 落库（`now - rollup_flushed_at >= rollup_period_ms`，读 z300 TopN + `TakeBucketBytes` 组装 `RollupRecord` 调 `WriteBucket`）→ `SetMeta` |
| `Top(limit)` | 逐分片 `GetTop`（`ZRANGE top 0 -1 WITHSCORES`）→ 合并按 `score 降, 键文本升` 排序 → 截断；非法键文本跳过 |
| Redis 键 | `<p>:dedup:{node}:{epoch}` / `in:{s}:{key}` / `ink:{s}` / `z:{60s|300s|3600s}:{s}` / `meta:{s}` / `top:{s}` / `bkt:{s}` / `<lp>:{s}`（`key_prefix` 默认 `uvpp:heat`，`lock_prefix` 默认 `lock:heat`，尾部冒号自动剥掉）；`Pipeline` 走 `RunChecked`（条数不符 `UV_EPROTO`，单条 `outcome.error` 或错误回复 → `UV_EIO`） |
| PG | `PgHeatRollup(pool)`：`WriteBucket` 单事务（空 rows 直接返回不发 SQL；出错 `ROLLBACK` 并返回错误）、`TopAt`（`bucket_ts = to_timestamp($1/1000.0) AND kind=$2 ORDER BY score DESC, key ASC LIMIT $3`）、`History`（`EXTRACT(EPOCH FROM bucket_ts)*1000` 起、闭区间 `[from, to]`、`ORDER BY bucket_ts`） |
| 测试 | `tests/unit/pcdn/test_heat_aggregate.cc` 6 项（OFF）：键/分片/衰减纯函数、上报校验+去重+暂存失败回滚、逐拍精确衰减+投影+落库、TopN 容量+锁互斥/过期+空滚动、内存 `MemoryHeatRollup` upsert/History 边界、Create 校验；`test_heat_redis_staging.cc` 3 项（Redis 树，假 `HeatRedisExecutor` 覆盖 13 个命令）；`test_heat_pg_rollup.cc` 4 项（PG 树，假 PG 服务端：单事务/ON CONFLICT/回滚/空 rows 不发 SQL/TopAt 与 History 解码） |
| 验收对照 | 重复上报不变分（含 Redis 端到端）；衰减逐拍精确断言（z60 100000→50000→…→3125，z300→50000，z3600 46875，跳 5 拍 3125→97、z300→28028、z3600→71875）；TopN 与 PG 落库同源（同一 `z300` 快照，无抽样误差）；**10 万 key × 200 节点/分钟 CPU 基准未在本批做**（随 S8 压测） |

**留到后续**：`heat_rollup` 按天分区与冷数据归档；`heat_delta` 审计写入策略（当前不写）与回放工具；
多写者窗口重复扣减的收敛性压力测试（锁过期后新写者重扫场景）；`apps/uvppd` 的汇聚 worker 调度
（本批只给 `Aggregator`，不含「每 5 s 收报 / 每 10 s 滚动」的定时环）；TopN 供 `IndexService`
打分与 `Planner` 读取的接线（随 S5/S8）。

---

### 3.5 部署任务生成与下发（`Planner` + `Dispatcher`，S5）

**规划**（`pcdn::resource::Planner`，纯函数，无 IO）：

```
输入：TopN 热度块 + 现有副本（PG）+ 节点容量/地域/在网质量（registry + node_load）+ 目标冗余度 R
输出：DeployTask{ task_id, target_node, group, source_nodes[], priority, deadline }
约束：同 zone 优先源；跨 zone ≤ 30%；单节点并发任务 ≤ 4；单块副本数不超 R+1
```
- `task_id = H(group, target_node, 规划轮次)`，**确定性**：重复规划同一轮得到同一 id，天然幂等。

**下发**（`pcdn::deploy::Dispatcher`）：
- 双通道：**push** 走已建立的信令会话（`signaling::ClusterRouter` 定向投递）；不在线则落 `task:pull:{node}`（Redis LIST，TTL 10 min），节点下次 `deploy::Pull` 取走。
- 租约：`task:lease:{task_id}`（SET NX PX 60 s），节点需 `Ack` 续租；3 次续租失败 → 回收重派（≤ 3 次）→ 记节点信誉。
- 状态机：`pending → dispatched → running → done|failed|expired`，全部落 PG `task` / `task_event`。
- 与节点侧衔接：节点上的执行器就是已有 `pcdn::deploy::TaskManager`（`Submit/NextBlock/OnBlock/Query`），服务端只发 `TaskSpec`，不改节点侧 API。

**验收**：规划 1 万块 < 200 ms（单核）；push 到节点执行 P95 < 2 s；节点离线 10 min 后任务自动转 pull；重复下发同一 task_id 节点侧只执行一次；失败重派 3 次后进 `task_dead_letter`。

#### 落地记录（v5.75.0，S5）

**与上表不同的六处**（把「确定性规划 / 双通道不丢 / 租约可验证 / 死信可审计」落到可单测的实现）：

1. **规划输入输出是值类型，不读任何外部状态**：`PlanInput{candidates, replicas, nodes,
   redundancy, round, now_unix_ms, max_tasks_per_node, cross_zone_percent, deadline_ms,
   max_tasks}` → `PlanResult{tasks, stats}`。时间由调用方传入（只用于 `deadline = now +
   deadline_ms`），不读时钟、不碰 PG/Redis；`Planner` 因此是一个函数 `Plan(input)` 而不是类。
2. **目标节点选择多了两级规则**：先比「当前并发占用（`inflight_tasks` + 本轮已派）」少
   （同节点上均摊，避免 4 个任务全压到排序第一的节点），再按 `load 升 → priority 降 →
   rtt 升（0 未知排最后）→ node_id 升`；同 zone 优先只在「已有副本所在 zone 有可用节点」
   时生效，否则全场挑。单节点并发上限默认 `max_tasks_per_node = 4`，节点 `max_tasks` 可覆盖
   （0 = 用输入值，输入也是 0 = 不限）。`capacity_blocks != 0 && used_blocks >= capacity_blocks`
   的节点跳过。
3. **跨 zone 配额按「同 zone 源实有数」折算**：`C ≤ floor(S * pct / (100 - pct))`
   （`S` = 与目标同 zone 的已有副本数，`C` = 允许带上的跨 zone 源数），默认 30% 下
   `S=1→0、S=3→1、S=6→2`；`pct >= 100` 不限。`source_nodes` 只取**已有副本**（不把本轮其它目标
   当源）；不在节点表里的副本按 zone 未知归到跨 zone。`pct = 0` 时只给同 zone 源。
4. **`task_id` 是 XXH64 的 16 位小写 hex**：`XXH64("<group>:<target_node>:<round>")`（`uvpp::hash::
   Xxh64Sum`），不是抽象 `H(...)`；同 group/target/round 重复规划得到同 id，`Dispatcher::Dispatch`
   靠 `TaskStore::Insert` 的 `ON CONFLICT DO NOTHING` 幂等返回。`priority = min(score/1000, 1000)`
   （score 是定点 1 hit = 1000 分）。
5. **push 通道是端口 `TaskPushChannel`**（S6 `signaling::ClusterRouter` 未建，本批不依赖信令
   会话）：`Push` 返回 true 才算 push 成功；返回 false 或通道报错**同等退回** pull 队列
   （`PushPull`），不丢任务、不区分对待。`DispatcherDeps::push` 可空（全走 pull）。
   租约：`Dispatch` 时先 `TryLease`（服务端拿租约，节点 `Ack` 在 60 s 内 `SET XX PX` 续租即续命）；
   `Ack` 续租失败记一次 `lease_misses`，连续 3 次触发回收（`attempts+1`，重新 push/pull + 换租约
   + `lease_misses` 清零），`attempts > 3`（第 4 次）写 `task_dead_letter` 并置 `state = failed`。
   `Sweep` 对 `dispatched/pending` 且 `now >= deadline` 的任务置 `expired`（`running` 不按 deadline
   过期，交给租约失效）；`Pull(node)` 取到单后校验 `target_node` 与 `state == dispatched`，
   跳过陈旧条目，换租约进 `running`。
6. **`spec` 是 jsonb 但只存固定形状** `{"source_nodes":["a","b"]}`：库内不带 JSON 解析器（与
   `config` 的 selector 存行式文本同理），`PgTaskStore` 自带成对最小编解码 `EncodeTaskSpec /
   DecodeTaskSpec`（只处理 `"` 与 `\` 转义，坏输入 `UV_EPROTO`）；`group_hash(M BIGINT) /
   priority / deadline / attempts / lease_misses / detail / state` 各占一列。每条 SQL 一个事务，
   失败回滚；`task_event` 主键 `(task_id, ts, kind)` 冲突 `DO NOTHING`；`ListActive` 取
   `state IN (1, 2)`、`ORDER BY priority DESC, created_at ASC, task_id ASC`、`LIMIT $1`。

| 项 | 落地形态 |
| --- | --- |
| 文件 | `include/uvpp/pcdn/resource/planner.h` + `src/pcdn/resource/planner.cc`；`include/uvpp/pcdn/deploy_dispatcher.h` + `src/pcdn/deploy_dispatcher.cc`；`include/uvpp/pcdn/task_redis_queue.h` + `src/pcdn/task_redis_queue.cc`（`UVPP_HAS_REDIS`）；`include/uvpp/pcdn/task_pg_store.h` + `src/pcdn/task_pg_store.cc`（`UVPP_HAS_POSTGRES`）；伞头 `uvpp/pcdn.h` 三段接入 |
| 规划 | `PlanTaskId` / `Plan`：候选去重（`duplicate_groups`）、`already_satisfied`、`no_eligible_node`；`max_tasks` 截断输出条数；空输入/无节点返回空结果不报错 |
| 下发 | `Dispatcher::Dispatch / Ack / Complete / Sweep / Pull / Stats`；`MemoryTaskStore` / `MemoryTaskQueue` 为进程内实现（`records / events / dead_letters / pull_lists / lease_expire_ms` 公开便于断言） |
| Redis 键 | `TaskPullKey = "<p>:pull:<node>"`（LPUSH + PEXPIRE + LTRIM 0 255 / RPOP）、`TaskLeaseKey = "<p>:lease:<task_id>"`（SET NX PX / SET XX PX / EXISTS / DEL），`key_prefix` 默认 `"task"` |
| PG | `PgTaskStore` + `0002_pcdn_services.sql` S5 段落 `task / task_event / task_dead_letter`；`EncodeTaskSpec / DecodeTaskSpec` 公开导出 |
| 测试 | `tests/unit/pcdn/test_planner.cc` 7 项（OFF）：task_id/乱序同结果+去重、R 跳过与 R+1、同 zone 源与跨 zone 30% 配额、节点排序/均摊/并发 4/容量/离线/priority 截断、1 万块 × 200 节点 < 200 ms、空输入；`test_dispatcher.cc` 7 项（OFF，内存）：push→ack→done 事件序、离线/报错转 pull→Pull→failed、重复 Dispatch 幂等、终态/缺失错误码、Sweep 过期、3 次 miss 重派 ×3 → 第 4 次死信、Ack 过期记 miss；`test_task_redis_queue.cc` 3 项（Redis 树，假 executor 覆盖 8 个命令）：键计划、队列 FIFO 与租约 NX/XX/过期/释放、Dispatcher 端到端；`test_task_pg_store.cc` 4 项（PG 树，假服务端）：spec 编解码、Insert 单事务 + ON CONFLICT、Get/ListActive 解码、Save/Event/DeadLetter + ROLLBACK |
| 验收对照 | 规划确定性（同轮同 id、乱序同结果）与 1 万块 < 200 ms 已测；重复下发同一 task_id 节点侧只执行一次（幂等返回，不重入队列/不重 push）已测；节点离线落 pull 队列、Pull 领取已测（**`task:pull:{node}` 10 min TTL 的 Redis 过期语义**在假 executor 里由 `PEXPIRE pull_ttl_ms` 断言，真实 Redis 过期由部署侧保证）；失败重派 3 次后进 `task_dead_letter` 已测；**push 到节点执行 P95 < 2 s 未在本批做**（需 S6 信令会话 + S8 整链压测） |

**留到后续**：`TaskPushChannel` 的生产实现（S6 `ClusterRouter` 定向投递 + 回执）、`Planner` 读
`heat::Aggregator::Top()` 与 `IndexService` 现有副本/PG `block_replica` 的接线、`Dispatcher` 的
定时 `Sweep` 环与 `task_event` 按天分区/归档、`apps/uvppd` 的部署 worker 调度（随 S8）、节点侧
`TaskManager` 的 `TaskSpec` 组装与回传（服务端只发 `DeployTask`，节点执行器不改）、
真实 PG/Redis 集成用例（`PGTEST_DSN` / `REDIS_TEST_*` 门控，当前四条测试均为假服务端/内存介质）。

---

### 3.6 信令服务集群化（`signaling::ClusterRouter`，S6）

| 项 | 规格 |
| --- | --- |
| 会话路由 | `sig:route:{client_id}` = `node_id`（TTL 60 s，会话活跃每 20 s 刷新）；客户端 token 内带 `node_hint`，重连优先打回原节点 |
| 跨节点投递 | `PUBLISH sig:bus:{node_id}`（payload = 既有 `Envelope` 原样字节）；订阅端收到即注入 `Session`；pub/sub 不可靠 → 关键消息（token 下发、任务）走 RPC 兜底 + 客户端重试 |
| 离线 | `sig:offline:{client_id}` LIST，上限 200 条，TTL 15 min，登录后按 seq 有界重放（复用现有 dedupe） |
| 容量准入 | 沿用既有“超限重定向未超限节点”策略（`registry` 提供各节点连接数与容量），**不新增直接拒绝路径** |
| 优雅排空 | SIGTERM：摘注册 → 停止接新连接 → 给客户端发 `Redirect(node)` → 等 in-flight 归零（≤ 10 s）→ 退出 |
| 一致性 | 路由表是**提示不是权威**：投递失败（节点无此会话）则回 `SessionMoved`，客户端按 `registry` 重连 |

**验收**：两节点 2000 连接，跨节点投递 P99 < 15 ms；kill -9 一个节点，客户端 5 s 内重连到另一节点且离线消息不丢（≤ 200 条内）；排空期间新连接 0 个被拒（全部重定向成功）。

#### 落地记录（v5.77.0，S6）

- 交付文件：`include/uvpp/signaling/signaling_cluster.h`、`src/signaling/signaling_cluster.cc`、
  `tests/unit/signaling/test_signaling_cluster.cc`（7 项，OFF 树）、
  `tests/unit/signaling/test_signaling_cluster_redis.cc`（3 项，Redis 树）；`signaling.h` 增加
  `Status::kSessionMoved(4009)`、`OfflineStore` 端口、`ServerDependencies::offline`、`Server::Clients()`；
  `signaling.cc` 接入共享离线队列（无活会话可靠帧落队、`Greet` 按 seq 有界重放并清空、`Clients()` 枚举）；
  `scripts/ci/check_layers.py` 登记 `signaling_cluster` 并允许 `signaling → store`。
- 落地口径：`ClusterKeys` = `sig:route:{client}`（STRING = node_id，TTL 60 s）/
  `sig:bus:{node}`（PUBLISH Envelope 原样字节）/ `sig:offline:{client}`（LIST，200 条 / 15 min）/
  `sig:sess:{session}`（清理索引）；`MemoryBus` + `MemoryBusLink` + `ClusterBusInbox` 覆盖
  总线注入；`RedisRoutingStore` / `RedisOfflineStore` / `RedisBusLink` 走窄执行器端口；
  `Hello::node` 复用为 `node_hint`（既有跨节点 seq 归零逻辑）；排空 `ClusterDrainer::Drain`
  发 `policy{reconnect_to}` + `bye{kMigrate}` 并等会话归零；`SelectAdmissionTarget` 只选未满
  最低利用率节点，不新增拒绝路径。
- 验收对照：单进程双节点语义链（路由/总线注入/离线重放/排空重定向）已测；**两节点 2000 连接
  跨节点 P99 < 15 ms、kill -9 重连与排空期新连接零拒绝的整链压测未在本批做**（需 S8 `uvppd`
  外壳 + 真实 Redis 多进程；当前 Redis 命令用假执行器验证，总线订阅泵依赖真实
  `store::redis::Subscriber`）；关键消息（token/任务）RPC 兜底通道留到 S8 与 S5 `TaskPushChannel`
  生产实现一起接。

---

### 3.7 打洞配套服务（`p2p::stun::Server`，S7）

- **STUN 服务**：在已有 `stun::Responder` 之上补齐服务化外壳：多 worker（每核一个 `Loop`，`SO_REUSEPORT`）、多地址监听（公网 IP + 内网 IP 双绑定，RFC 5780 行为探测需要）、每 IP 每秒限流（`resilience::rate_limit`，默认 2000 pps，超出静默丢弃并计数）、`MESSAGE-INTEGRITY` 可选（用于受控探测）、`/metrics` 暴露 `stun_binding_total{mapped_family,behavior}`。
- **打洞配套**：
  - NAT 行为探测服务：复用 `p2p::nat` + `Responder` 的 2×2 地址面，输出 `NatProfile`，写 Redis `nat:prof:{node}`（TTL 1 h）供调度择优。
  - 端口映射辅助：`port_mapper` 已是库内能力，服务端只提供**网关能力清单**（哪些网关支持 PCP/UPnP/IGDv2）的汇聚视图，不做集中映射。
  - 中继：不实现 TURN 服务端，配置项直接指向 coturn；`ice::RelayAllocator` 已有客户端。
- **部署要求**：STUN 必须独立公网 IP（双 IP 更好），不得与 PCDN 数据面共享端口；UDP 3478 打出 `--stun-port` 可配。

**验收**：单核 5 万 pps Binding 无丢包（`stun_binding_total` 与发包数一致）；NAT 行为判定与 `nat::` 单测口径一致；限流触发时不产生放大回包。

#### 落地记录（v5.91.0，S7）

- **类名 `uvpp::stun::Service`（`include/uvpp/p2p/stun_server.h`）**：`stun::Server` 这个名字自客户端落地起就是
  「2x2 地址坐标集」（`primary/alternate_ip/alternate_port/primary_alternate_port`），重命名是破坏性 API 变更；
  多 worker 监听器另取名。`p2p.h` 伞头已收录。
- **多 worker**：`ServiceOptions::workers`（0 = `hardware_concurrency()`，clamp 到 [1, 64]；Windows 无
  `SO_REUSEPORT`，>1 时 `Listen` 返回 `UV_ENOTSUP`）。worker 0 先绑（`:0` 端口在这一步定死），其余 worker
  复用 worker 0 实测的 bound spec 并带 `UV_UDP_REUSEADDR`（Linux 上 libuv 同时置 `SO_REUSEPORT`）——
  `Service::spec()` 报的是内核实际分到的地址端口，所有 worker 共享同一组端口。
- **`ResponderOptions` 新增两项**：`reuse_addr`（绑定期 `UV_UDP_REUSEADDR`，默认关）与
  `integrity_secret`（非空即要求 MESSAGE-INTEGRITY：请求在**解析前**用 `VerifyIntegrity` 验原始字节，
  缺失/不匹配静默丢弃、计 `unauthorized()`，回包用请求验过的算法签名；无 OpenSSL 构型 `Listen` 返回 `UV_ENOTSUP`）。
  `Responder` 新增计数器 `rate_limited()/unauthorized()/answered_ipv4()/answered_ipv6()`；
  限流仍是 `resilience::rate_limit.h` 的 `TokenBucket`（`responder.hpp` 里已有的那套）。
- **默认准入**：`ServiceOptions` 构造即 `per_source_pps=2000 / burst=4000 / global_pps=0`（`ResponderOptions`
  自己的 50 pps 是单机测试保护口径，公网服务不适用）。超出静默丢弃且不回包（防反射放大），计入 `rate_limited()`。
- **统计与 `/metrics` 文本**：`ServiceStats` 是各 worker 计数之和；`Close()` 前先拍快照，Close 之后 `stats()`
  不归零。`PrometheusMetrics()` 渲染 `stun_binding_total{mapped_family="ipv4|ipv6",behavior="unknown"}`
  以及 `stun_requests_total / stun_malformed_total / stun_rate_limited_total / stun_unauthorized_total`。
- **压测工具**：`benchmarks/stun_server_load.cc` → `uvpp_bench_stun_server`（`--workers/--seconds/--sockets/--burst/--per-source-pps`，
  关 dedup 测解析+应答路径）。本机（2 核 VM，客户端与服务端同机，loopback，3 s）：

  | 配置 | offered | replies = service answered | rate_limited |
  | --- | --- | --- | --- |
  | workers=1，8 sockets，不限流 | 498859 /s | **115075 /s**（345224 次，0 malformed） | 0 |
  | workers=2，8 sockets，不限流 | 509952 /s | 132204 /s（396611 次） | 0 |
  | workers=2，8 sockets，默认限流（2000 pps/源） | 510293 /s | 26647 /s（79941 次） | 407807 |

  单核 115k pps > 5 万 pps 目标（且客户端与服务端抢同 2 核，这是偏保守的数）；`replies == service answered`
  一致，无丢包；限流触发时 `replies == answered`（被限流的报文一个回包都没有）。
- 测试 `tests/unit/p2p/test_stun_server.cc`（6 项）：单 worker 计数与指标文本、3 worker 共享端口全量应答、
  每源限流静默丢弃（4 答 8 丢、客户端只收到 4 个回包）、MESSAGE-INTEGRITY（无签名丢弃/签名请求回包带签名
  且验签通过，TLS 构型才编）、`Close` 幂等 + 统计冻结 + 端口释放、非法 spec `EINVAL` + 默认值守则。

**与 §3.7 规划的偏差（以落地实现为准）**

- **NAT 行为探测写 `nat:prof:{node}`、`/metrics` 的 HTTP 端点、`--stun-port` 命令行开关**归 S8 `uvppd`：
  它们需要 store::redis 接入与节点身份、HTTP 服务、命令行入口，库这一层只交 `Service`（传输侧）与
  `PrometheusMetrics()` 文本。
- **`behavior` 标签固定 `"unknown"`**：单个 Binding 报文判不出 NAT 行为（那是 2x2 `Discover` 的结果），
  由探测服务在写 `nat:prof` 时填；这里不假装知道。
- **多地址监听不是"公网 IP + 内网 IP 双绑"**：沿用 `ResponderSpec` 的 2x2 坐标语义（主/备 IP、主/备端口），
  “内网地址”若需要作为附加监听面，应由部署方再起一个 `Service` 或等价配置，不混进 RFC 5780 的坐标。
- **`/metrics` 的 `stun_binding_total` 与发包数一致**的口径：以 `ServiceStats::answered`（等于 `answered_ipv4+ipv6`）
  为准，压测工具里同时报告客户端收到的 replies。

---

### 3.8 浏览器端 WSS 接入（`signaling::WssGateway`，S6b）

**现状与角色划分**：原生客户端信令通道走 `TransportDialer`（QUIC / TLS-TCP 竞争，已有）。
浏览器既打不了 QUIC，也开不了裸 TLS-TCP，只能在 443/TCP 上 `new WebSocket("wss://host/ws", "uvpp-signal")`。
所以 WSS 的定位是**浏览器端接入**，**不进**原生客户端的传输竞争：`SignalingEndpoint` /
`TransportDialer` / `TransportCache` 一字不改；服务端在同一条信令 `Server`
旁边再开一个 WebSocket 入口，把浏览器 Upgrade 后的连接注入同一个会话层——
帧编码、`Envelope`、`allocate_client_id`/`hello`、ACK、去重、离线队列全部复用。

| 项 | 规格 |
| --- | --- |
| 枚举 | `TransportKind` 增 `kTlsWs = 3`：只作为「浏览器会话」的种类/观测标记，不参与 `SignalingEndpoint` 与竞争候选 |
| 服务端接入 | `signaling::WssGateway`（`signaling_wss.h` / `signaling_wss.cc`）：自带一个 `http::Server`（与信令 `Server` 同一个 `Loop`，不新增线程），在 `path`（默认 `/ws`）上 `OnWebSocket` Upgrade；成功后 `transport::WsStreamAdapter` 把 `ws::Connection` 包成 `Stream` 交给 `Server::ServeStream()` |
| 会话层接入 | `signaling::Server::ServeStream(std::shared_ptr<Stream>)`：接管一条已完成传输层安全（TLS 已由调用方终结）的字节流，跑完整信令会话（跳过 `ServerOptions::tls`）；计入 `stats().accepted`；`Shutdown()` 时同其他会话一起收 `bye`，宽限期到后被强关 |
| TLS | `WssOptions::tls` 交给 `http::Server` 终结 TLS（`wss://`，SNI/验链由 `TlsContext` 配置）；空 = 明文 `ws://`（内网 / 测试） |
| 子协议 | `ws::Options::subprotocols`（服务端接受列表，按客户端提议顺序选第一个精确命中的、原样回在 101；一个都不命中 → 101 之前回 400 `UV_EPROTO`）、`ws::Connection::subprotocol()`、`ws::HandshakeOptions::require_subprotocol`（浏览器语义：101 没回执即 `UV_EPROTO`）。`WssOptions::subprotocol` 默认 `uvpp-signal` |
| Origin | `WssOptions::allowed_origins` → `ws::Options::allowed_origins`：非空时未列出（或缺失）的 Origin 回 403；默认空 = 不限制（开发 / 内网），生产必须配 |
| 凭证 | 不放 URL query：沿用 `allocate_client_id` / `hello` 首条消息里的 token，与 chat-service 的 `hello` 约定一致 |
| 帧映射 | 一条信令帧 = 一条 binary WebSocket 消息（`WsStreamAdapter`：每次写一条 binary、每次读一条消息负载跳过控制帧）；`EncodeFrame`/`FrameReader`/`Envelope`/ACK/去重全复用，不另写协议 |
| 可观测 | `WssGatewayStats{accepted, active, closed, upgrade_failed_origin, upgrade_failed_subprotocol, upgrade_failed_handshake}`；拒绝计数由 `ws::Options::on_reject` 在 4xx 写出前打点 |
| 降级 | `UVPP_HTTP=OFF` 或 `UVPP_TRANSPORT_ADAPTERS=OFF`：`WssGateway` 头整体 `#if` 不声明、源不编译；`UVPP_TLS=OFF`：只能明文 `ws://` |

**验收**：浏览器形状的会话（allocate → hello → 业务请求回显 → 重复 request_id 去重 → close）
在 `ws://` 与 `wss://`（TLS）两条路径上都跑通；子协议不符 / Origin 不符在 101 之前被拒并计数；
原有 signaling / ws_client 用例一条不改全绿。

**不做**：不把 WSS 加进客户端传输竞争；不改 `SignalingEndpoint` 与 `TransportDialer`；
不扩 HTTP/2、不做 `permessage-deflate`（信令帧很小）；不改信令协议本身。

#### 落地记录（v5.69.0，S6b）

| 项 | 落地形态 |
| --- | --- |
| `ws::Options` | 增 `subprotocols`（服务端接受列表）与 `on_reject(reason)`（拒绝前回调）；`Accept()` 按客户端 `Sec-WebSocket-Protocol` 列表顺序选第一个命中的精确值回在 101，未命中回 400 `subprotocol not offered`；`Connection::subprotocol()` 暴露协商结果 |
| `ws::HandshakeOptions` | 增 `require_subprotocol`（默认 false，兼容「服务端没实现子协议协商、不回该头」的老行为）；101 回了别的协议值一律 `UV_EPROTO` |
| `signaling::Server` | 增 `ServeStream(stream)`：`Handle(stream, wrap_tls=false)`，`attached` 弱引用表在 `Shutdown()` 宽限期到/`Close()` 时强关；`TransportKind` 增 `kTlsWs = 3`（仅标记） |
| `signaling::WssGateway` | `Create(loop, WssOptions, target)` → 自带 `http::Server::Listen`（`tls`/`websocket_options.subprotocols`/`allowed_origins`/`max_message_bytes`/`on_reject`），`OnWebSocket(path)` → `RunUpgrade` → `WsStreamAdapter` → `target->ServeStream`；`Serve/Shutdown/Close/local_endpoint/stats` |
| 分层 | `signaling` 模块依赖表增 `web`（`signaling_wss.cc` 直接使用 `http::Server`/`ws`）；`MODULES['signaling']` 增 `signaling_wss`；CMake `UVPP_HTTP AND UVPP_TRANSPORT_ADAPTERS` 时编译 `UVPP_SIGNALING_WSS_SOURCES` |
| 测试 | 新增 `tests/unit/signaling/test_signaling_wss.cc` 5 项：ws 全流程、子协议不符两次均拒、Origin 白名单拦/放、TLS(WSS) 全流程、Create 参数校验；OFF 树全量 1241 / 0 failed |

**留到后续**：浏览器端 JS 参考实现（当前以 `ws::Dial` + 手动帧的测试代替）；每 IP 连接限流 / 单 Origin 连接上限（接入 S8 `uvppd` 时按 `resilience::rate_limit` 挂）；WSS 会话的 `peer_endpoint` 仍是 TCP 对端地址（浏览器真实 IP 经代理时需信任 `X-Forwarded-For`，随部署反代配置一起做）。

---

## 4. 数据模型（新增部分）

### 4.1 Redis 键（前缀 `uvpp:{env}:`）

| 键 | 类型 | TTL | 用途 |
| --- | --- | --- | --- |
| `reg:n:{node_id}` | STRING(json) | 15 s | 注册租约 |
| `reg:role:{role}` | ZSET | — | 角色成员 + 心跳时间 |
| `reg:shard:{role}` | HASH | — | 分片 → 节点 |
| `reg:ev` | pub/sub | — | 成员变更事件 |
| `cfg:doc:{ns}:{key}` | STRING(json) | — | 配置缓存 |
| `cfg:rev:{ns}` / `cfg:chan:{ns}` | STRING / pub/sub | — | revision 与失效通知 |
| `idx:b:{group}` | SET | — | 块的副本节点集 |
| `idx:bf:{file_id}` | HASH | — | 文件块 → group |
| `idx:lease:{node_id}` | ZSET | — | 节点租约清扫索引 |
| `idx:miss:{file_id}` | STRING | 1 s | 负缓存 |
| `heat:in:{key}` / `heat:z:{w}` / `heat:top:{shard}` | HASH / ZSET / ZSET | 300 s / — / — | 热度暂存、窗口、TopN |
| `heat:dedup:{node}:{epoch}` | SET | 300 s | 上报幂等 |
| `task:pull:{node_id}` / `task:lease:{task_id}` | LIST / STRING | 10 min / 60 s | 拉取队列与租约 |
| `sig:route:{client}` / `sig:offline:{client}` | STRING / LIST | 60 s / 15 min | 会话路由（node_id）与离线（200 条） |
| `sig:bus:{node}` / `sig:sess:{session}` | pub/sub / STRING | — / 60 s | 跨节点投递频道（Envelope 原样字节）/ 会话清理索引 |
| `nat:prof:{node}` | STRING | 1 h | NAT 行为画像 |
| `lock:*` | STRING(PX) | 10 s | 单写者锁 |

**跨 slot 纪律**：同文件的键用 hash tag `{file_id}` 保证同 slot（`idx:b:{fid}:{group}` 里把 file 放 tag、group 放后缀）；**不用 `MGET`/`SUNION` 跨 slot**，批量一律 pipeline 逐 key（沿用 `PLAN-REDIS` §2-3 先例）。

### 4.2 PostgreSQL（`docs/sql/0002_pcdn_services.sql`）

```sql
node(node_id pk, role, zone, endpoint, ver, capacity, first_seen, last_seen, state)
file_stat(file_id pk, size, block_count, created_at, state)
config_doc(ns, key, revision, doc jsonb, schema_ver, updated_by, updated_at, pk(ns,key,revision))
config_release(ns, revision, note, created_at, pk(ns,revision))
config_override(ns, key, selector jsonb, doc jsonb, revision, pk(ns,key,revision))
heat_rollup(bucket_ts, kind, key, score, pk(bucket_ts,kind,key))       -- 按天分区
heat_delta(node_id, epoch, seq, ts, payload jsonb, pk(node_id,epoch,seq))
task(task_id pk, target_node, group_hash, spec jsonb, state, priority,
     created_at, deadline, attempts)
task_event(task_id, ts, kind, detail jsonb, pk(task_id, ts, kind))
task_dead_letter(task_id pk, reason, moved_at)
registry_audit(node_id, event, ts)
```

索引：`task(state, deadline)`、`heat_rollup(kind, bucket_ts desc)`、`config_doc(ns, revision)`、`node(role, state)`。

### 4.3 Redis 怎么分实例：三池，不是"一套"也不是"七套"

两个都不选：**全后端一套**会让索引的大集合与热度的 ZSET 重写挤掉心跳与配置的小命令（Redis 单线程，没有实例内资源隔离，一个慢命令拖死全部前缀）；**每个服务各一套**则要运维七套主从 + 七套 AOF，而签名、配置、任务这些"小键、低频、失败可重试"的数据根本不需要独立故障域。按数据特征分三池：

| 池 | 承载键 | 为什么放一起 |
| --- | --- | --- |
| **A 控制面** | `reg:*`、`cfg:*`、`sig:*`、`task:*`、`nat:*`、`lock:*` | 都是小键、高频、可重试；共享一套不影响故障域，省一半连接与运维 |
| **B 索引投影** | `idx:*` | 大集合、返回集大、`SSCAN`/`SET` 基数高，必须与控制面隔开 |
| **C 热度** | `heat:*` | 写放大最高（窗口整 ZSET 重写、TopN 收缩），最容易拖慢别的命令 |

纪律：**同一服务的多个实例必须共享同一池**（否则 `sig:route` 与 `reg:node` 在实例间不可见）；不同池之间不共享键、不做跨池事务。

**什么时候拆**（命中任一即把该池独立出去）：

1. 实例稳态 CPU > 60%，或 p99 命令延迟 > 2 ms；
2. AOF rewrite / 主从切换期间 `reg:*` 心跳失败率 > 0.5%；
3. 内存使用率 > 50%（`maxmemory` 之上要给 COW 与 AOF buffer 留余量）；
4. 单前缀占全实例 QPS > 40%（说明它已经在独占）。

拆分顺序 **C → B → A**：热度最先爆、影响面最小；索引次之（可回源 PG 兜底）；控制面最后动（一动全集群心跳与配置都抖）。起始形态是 1 套，别提前拆。

两条配套：**不要用 `SELECT db` 当隔离**（CPU、内存、输出缓冲仍共享，只是命名空间变了）；**Cluster 下 Pub/Sub 是全节点广播**，规模上来后改 Redis 7 sharded pub/sub（`SPUBLISH`/`SSUBSCRIBE`），channel 名已带服务前缀（`reg:events`、`cfg:chan:{ns}`、`sig:bus:{node}`），迁移时不用改业务代码。

---

## 5. 横切约束

| 主题 | 规定 |
| --- | --- |
| 鉴权 | 节点侧 HMAC token（`signaling::TicketSigner` 同源），控制面 RPC 走 mTLS 或 token；`config` 的 `secret` namespace 单独密钥 |
| 可观测 | 每角色 `/metrics`（`observability::metrics`）+ `prom_remote_write`；trace 贯穿 `client_id / node_id / task_id / revision` 四个 id；日志用 `PLAN-LOG-TEMPLATE` 的模板（`trace_id`/`span_id`/`file:line`） |
| 限流 | 所有对外入口前置 `resilience::rate_limit`（按 IP + 按 node_id 双桶）；announce/heartbeat 风暴优先限流不丢状态 |
| 超时 | 所有存储调用带超时（`store::redis::Timeout` / `pg_timeout.h`），超时即废弃连接（既有约定） |
| 优雅退出 | SIGTERM → 摘注册 → 拒新 → 排空 ≤ 10 s → 退；注册清理必须成功（失败重试 3 次后强制退出并打点） |
| 多环境 | 一套二进制、`--env` 决定 Redis/PG 前缀与 k8s namespace；**不同 env 不得共享 Redis 实例前缀** |
| 构建 | `UVPP_REDIS`/`UVPP_POSTGRES` 仍默认 OFF；`apps/uvppd` 只在两者 ON 时构建（CMake 里 `if(UVPP_REDIS AND UVPP_POSTGRES)`） |
| 协议 | **控制面全后端共用一套 Protobuf**（`protobuf-lite`，`protoc` 生成；P2P 数据面走 `util::codec` 自定义二进制）：`proto/uvpp/v1/` 一棵树 + `uvpp::proto` 编解码层 + 三级嵌套信封
（`Envelope` / `ModulePacket` / 业务消息，照信令口径），不按服务各写一套、不引 libprotobuf；
服务只提供自己的消息集与 `msg_type`。细则、运行时分档（控制面 lite / 数据面 codec）与迁移批次见 `docs/PLAN-PROTOBUF.md`（P1–P6、§11）；
例外：STUN/TURN/ICE、TLS/HTTP/WS/QUIC、UVNP Binder/Probe、KCP 内部头、Redis RESP、PG wire、piece 裸负载不换 |

---

## 6. 批次排期（S1–S8，含插入批次 S6b）

| 批次 | 内容 | 交付物 | 退出条件 |
| --- | --- | --- | --- |
| **S1** | `registry::`：租约注册、事件发现、分片表、`RedisNodeProvider` | `include/uvpp/registry/*`、`src/registry/*`、`tests/unit/registry/*`、`docs/PLAN-PCDN-SERVICES.md` §3.1 落地记录 | 单测 + 假 Redis（`MockStream` 驱动 RESP）全绿；1000 节点快照/事件用例；层检查登记 `registry` |
| **S2** ✅ 5.65.0 | `config::`：PG 权威 + Redis 缓存 + revision 发布/回滚 + `Watch` | `config/*`、`0002_pcdn_services.sql` 的 config 四表、单测 | 发布/回滚/投影落后/灰度覆盖用例全绿；见 §3.2 落地记录 |
| **S3** ✅ 5.68.0 | `pcdn::resource::IndexService`：announce/withdraw/lookup + 清扫 + repair | `pcdn/resource/index_service.h`、`index_redis_cache.h`、`index_pg_store.h`；`tests/unit/pcdn/test_index_*.cc` | 14 + 3 + 4 项全绿（OFF/PG/Redis 三树）；见 §3.3 落地记录 |
| **S4** ✅ 5.71.0 | `pcdn::heat::Aggregator`：幂等上报 + 三窗口 + TopN + PG 落库 | `pcdn/resource/heat_aggregate.h`、`heat_redis_staging.h`、`heat_pg_rollup.h`、`0002` heat 两表、`tests/unit/pcdn/test_heat_*.cc` | 6 + 3 + 4 项全绿（OFF/PG/Redis 三树）；见 §3.4 落地记录 |
| **S5** ✅ 5.75.0 | `Planner` + `Dispatcher`：规划、push/pull、租约、死信 | `pcdn/resource/planner.h`、`pcdn/deploy_dispatcher.h`、`pcdn/task_pg_store.h`、`pcdn/task_redis_queue.h`、`0002` task 三表、`tests/unit/pcdn/test_planner.cc` / `test_dispatcher.cc` / `test_task_redis_queue.cc` / `test_task_pg_store.cc` | 7 + 7 + 3 + 4 项全绿（OFF/PG/Redis 三树）；规划确定性、重派 3 次进死信、离线转 pull 已测；见 §3.5 落地记录 |
| **S6** ✅ 5.77.0 | `signaling::ClusterRouter` 集群化：路由表 / 总线 / 共享离线 / 准入 / 排空 | `signaling/signaling_cluster.h`、`tests/unit/signaling/test_signaling_cluster*.cc` | 10 项全绿（内存总线注入/离线重放/准入/排空 + Redis 命令语义）；2000 连接 P99、kill -9 重连留 S8 整链 |
| **S6b** ✅ 5.69.0 | 浏览器端 WSS 接入：`signaling::WssGateway`（`http::Server` Upgrade → `WsStreamAdapter` → `Server::ServeStream`）、`ws::Options` 子协议协商、`ServeStream`（§3.8） | `signaling/signaling_wss.h`、`signaling/signaling.h`（`ServeStream`）、`web/websocket.h`（`subprotocols`）、`tests/unit/signaling/test_signaling_wss.cc` | 5 项全绿（ws 全流程 / 子协议 / Origin / TLS-WSS / 参数校验）；OFF 全量 1241 / 0 failed |
| **S7** ✅ 5.91.0 | `stun::Service`（`p2p/stun_server.h`）：多 worker + SO_REUSEPORT、2x2 多地址、每源限流、可选 MESSAGE-INTEGRITY、Prometheus 文本 | `include/uvpp/p2p/stun_server.h`、`src/p2p/stun_server.cc`、`tests/unit/p2p/test_stun_server.cc`、`benchmarks/stun_server_load.cc` | 6 项全绿；本机单核 115k pps、replies==answered、限流触发零回包；NAT 画像/HTTP 端点归 S8（见 §3.7 落地记录） |
| **S8** | `apps/uvppd`：多角色入口、健康检查、compose 端到端 | `apps/uvppd/`、`deploy/compose/`、`docs/DEPLOYMENT.md` 增补、`RUNBOOK-PCDN.md` 增补 | compose 起 6 角色 + Redis + PG，跑通「节点注册 → 索引 announce → 热度上报 → 规划下发 → 节点执行 → 查询命中」全链路 |

每批固定动作（不变）：ON/OFF 双构建 + 全量测试 + `check_layers.py` + `check_include_guards.py` + 文档（CHANGELOG、API-REFERENCE、DESIGN、本文件落地记录）+ 版本号抬 MINOR + `fetch → rebase → 全量重跑 → push`。

**协议统一（P1–P6）也不在本表内**：它横切 S1–S5 已交付服务的值编码与后续 L1–L9，
批次与迁移矩阵见 `docs/PLAN-PROTOBUF.md`；P6 与 L9 / S8 合并交付 `uvppd`。

**信令产品化不在本表内**：任务书 v1.1 要的 Access / Signaling 两层、Protobuf `Packet` 外层、
接入点列表调度、`PushDeliver` 批量投递与 `MigrateNotify` 迁移状态机，批次编号为 **L1–L9**，
排在 `docs/PLAN-SIGNALING.md` §14。S6/S6b 是它的**前置批次**（会话内核 + WSS 入口）；
S7 与 L1–L8 并行无依赖；**S8 与 L9 合并交付**（`uvppd` 同时承载 Access + Signaling + PCDN 各角色）。

---

## 7. 验收与压测口径

| 场景 | 口径 |
| --- | --- |
| 注册收敛 | 1000 节点，全量 + 增量，事件可见 P95 < 1 s |
| 索引查询 | 单实例 5000 QPS（本地 Redis/PG），P99 < 8 ms，候选正确率 100%（与 PG 口径抽样比对） |
| 索引写入 | 200 节点 × 每 30 s 全量 announce（各 5 万块），PG 无锁等待 > 50 ms 的语句 |
| 热度 | 200 万 key/小时增量，单写者 CPU < 30%，TopN 与 PG 抽样误差 < 0.5% |
| 任务 | 1 万任务下发，端到端（生成 → 节点执行完成）P95 < 30 s（同城） |
| 信令 | 两节点 2000 连接 + 200 msg/s，跨节点投递 P99 < 15 ms |
| STUN | 5 万 pps Binding，回包率 100%，CPU 单核 ≤ 60% |
| 故障演练 | Redis 主从切换、PG 重启、节点 kill -9、配置误发布回滚，各一次，全部在承诺窗口内收敛 |

---

## 8. 风险

| # | 风险 | 缓解 |
| --- | --- | --- |
| 1 | PG 与 Redis 双写不一致 | 写路径固定“PG 先、Redis 后”；Redis 失败只打点；TTL 上限 + repair 抽样扫描；**读路径永远校验租约** |
| 2 | Redis 单点/抖动 | 主从 + 客户端本地快照降级；`registry` 只读模式；索引查询 miss 直接回源 PG（慢但不挂） |
| 3 | 热度窗口风暴 | 上报限流 + 幂等 + 单写者；窗口滚动与衰减解耦（滚动只重算分数，不重扫全量） |
| 4 | 信令会话迁移丢消息 | 离线 LIST 有界 + 按 seq 重放 + 客户端 dedupe（已有）；`SessionMoved` 让客户端主动重连 |
| 5 | 配置误发布 | revision 原子 + 灰度 override + 一键回滚 + 客户端轮询兜底 |
| 6 | 版本号被抢（共享 main 常态） | 每批 `fetch` → rebase → 抬 MINOR → 全量重跑，不沿用旧号测试 |
| 7 | 服务端代码渗进库 | `check_layers.py` 登记 `apps` 只能被 apps 依赖；`pcdn`/`signaling` 不得 include `apps/*` |
| 8 | 自研 TURN 的诱惑 | 明确不做；只有中继占比 > 8% 且成本可算时单独立项（届时另开 PLAN） |

---

## 9. 明确不做

- 自研 TURN 服务端（用 coturn）。
- Redis Cluster 客户端（单实例/主从/哨兵足够；集群模式另立项）。
- 分布式事务 / 两阶段提交（一律最终一致 + 幂等）。
- 多地域全局调度（先单 region + zone 权重；跨 region 另立项）。
- Kubernetes Operator / 自定义 CRD（只交 compose 与清单骨架）。
- 计费、鉴权平台、运营后台（业务侧，不进库）。
- 把 `pcdn::Server`（节点侧）搬进服务端。
