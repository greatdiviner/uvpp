# PCDN v1 运维 Runbook（T9 / T11 配套）

> 对应任务书 §12–§15、§18。库内（`include/uvpp/pcdn/resource/`）交付的是**判定层与脚本化原语**；
> 真正的服务进程（`services/resource-index/`、`services/pcdn-node/`）按任务书 §14.3 在 uvpp core 之外部署，
> 本文件给出它们必须遵守的运行步骤、告警口径与灰度/回滚流程。

## 1. 信任边界（§18 第 12 条）

- **v1 没有发布方签名 Manifest**：资源完整性由「索引服务记录的 `block_sha256` + 节点多数表决确认」建立，
  客户端用 `VerifyTicket` 校验 ticket 签名，用 `CheckBlockResponse` 与整块 SHA-256 校验数据。
  部署方必须把索引服务（与 ticket 签名密钥）视为信任根；密钥由 `TicketSignerPort` 注入，库内不内置密钥。
- **默认全密文**：客户端 ↔ 索引服务用 TLS 1.3 / QUIC；节点 ↔ 索引服务用 mTLS（双向证书）或等价双向认证；
  P2P 用 QUIC 或加密 KCP，公网禁止明文（仅内网白名单 + 显式配置）。
  mTLS 证书校验由 uvpp 的 TLS / QUIC 层配置，服务侧必须开启客户端证书校验并校验证书 SAN 与节点 ID 绑定。
- **内网组件隔离**：Redis / PostgreSQL 只允许索引服务内网访问，开启认证（Redis AUTH/ACL、PG 口令 + TLS），
  不暴露公网端口。
- **日志脱敏**：日志只允许输出 `RequestLogFields`（`request_id` / `file_id_sha256` / `block_id` / `piece_id` /
  `node_id` / `detail`），由 `FormatRequestLog` 生成；原始 `file_id`、完整 URL、ticket 明文、用户凭证一律不得入库/入日志，
  敏感串经 `RedactSecret` 替换。

## 2. 指标与告警（§13）

指标名与任务书 §13 逐字一致，统一经 `metrics::MetricSink` 输出（`PcdnMetrics` 封装，见 `observability.h`）。

### 2.1 告警分类口径

| 告警类别 | 主要指标特征 | 判定方向 | 处置 |
| --- | --- | --- | --- |
| **Redis 故障** | `redis_error_total` 持续上涨、`resource_query_total{redis=miss}` 激增且回落 PG 延迟升高、`block_index_write_error_total` 上涨 | 索引层不可用/超时 | 保留 PG 兜底（Redis→PG 回落），修复 Redis；必要时走 §3.1 重建 |
| **源站错误** | `deploy_task_total` 上涨但 `deploy_confirmed_total` 不涨、`deploy_disputed_total` 不涨，节点侧 `piece_missing_total` / 下载失败 | 源站 5xx / 截断 / 内容变化 | 检查源站与 `SourceUrl` 复核；不要覆盖已确认 hash（`kConflict`） |
| **节点损坏** | 单节点 `block_sha256_mismatch_total` 上涨、`block_disputed_total` 上涨、`quarantine_total` 上涨 | 单节点 hash 与确认值不一致 | 隔离坏块（默认 `kQuarantined`，不物理删），重新部署该 block，必要时隔离节点 |
| **投票争议** | `deploy_disputed_total` / `block_disputed_total` 上涨，多数票与已确认 hash 冲突 | 多节点上报不一致 | 以严格多数且 ≥3 个独立节点的 confirmed hash 为准，其余副本隔离后重下 |
| **ticket 滥用** | `ticket_verify_fail_total{reason=replayed|rate_limited|rejected}` 上涨 | 重放 / 伪造 / 超限 | 调 `AdmitTicket` 的 `RateLimiter` 与 `NonceCache` 参数，封禁异常 client/node |

### 2.2 排查链路

任意一次失败请求必须能用 `file_id_sha256` + `block_id` + `request_id` 串起：
索引服务日志（`resource_query_total{result,version,redis}`）→ 节点日志（`block_request_total` / `block_accept_total` /
`block_reject_total` / `delete_command_total{result}`）→ 客户端日志（`block_download_total` / `block_failed_total`）。
字段由 `FormatRequestLog` 输出，不含原始 `file_id`。

## 3. 操作 Runbook

### 3.1 Redis 索引重建 / 预热（Redis 丢失或损坏）

1. 确认 PG 目录（`PgCatalog` / `docs/sql/0001_pcdn_catalog.sql`）为权威数据源。
2. 调用 `RebuildRedisIndex(catalog, index, options)`（`catalog.h`）：按 file meta → block entry 顺序回填；
   重建期间索引服务读路径走 Redis→PG 回落（`DecideMiss`），不中断查询。
3. 重建完成后用 `RedisIndex` 校验：文件 meta 与 block 条数、confirmed+ready 副本数与 PG 一致。
4. 预热：优先回填 `resource_query_total` 高热资源（`heat.Counter`）；预热只写索引不写业务数据。
5. 灰度期间重建使用带前缀的新 key 空间或停写窗口：v1 key 固定为 `file_index:v1:<hex>.<block_id>` /
   `file_meta:v1:<hex>`，旧前缀（`uvpp:file-*`）一律按 `ParseBlockKey` / `ParseFileMetaKey` 拒绝读取，
   不允许新旧 key 互相误读。

### 3.2 单 block 修复

1. 查询索引中该 `file_id_sha256 + block_id` 的 `block_sha256` 与副本列表。
2. 对 hash 不一致的节点下发删除命令：`SignDeleteCommand` 签 `auth_context`，经可靠信令下发
   `DeleteBlockCommandRequest`（`expire_at` 短有效期）；节点侧先 `VerifyDeleteCommand` 再 `ExecuteDeleteCommand`，
   默认 `force_delete = 0`（隔离到 quarantine 区，不物理删除）。
3. 幂等保证：同 `command_id` 重放只回放上次结果、不再动数据；同 ID 内容不同返回 `UV_EEXIST`。
4. 由索引服务重新触发部署任务（`DeployBlockRequest`），按严格多数复算确认。

### 3.3 节点下线

1. 先把节点从可调度副本摘除（不再选为 ready 副本，`SelectBlockNodes` 不再返回）。
2. 保留其在 PG/Redis 的历史记录以便审计；待所有受影响 block 补齐 ≥3 个 confirmed+ready 副本后再清理。
3. 节点侧的未完成隔离区文件按保留期清理。

### 3.4 管理接口（服务侧约定）

索引服务对外（内网 + mTLS + 管理员鉴权）提供以下管理操作，**每次操作写审计记录**（操作人、动作、
`file_id_sha256`/`block_id`/`node_id` 参数摘要、结果、`request_id`，不含原始 `file_id`/URL/ticket）：

| 操作 | 参数 | 说明 |
| --- | --- | --- |
| 查询 block | `file_id_sha256` + `block_id` | 返回 `block_sha256`、状态、副本与确认时间 |
| 手动触发部署 | `file_id_sha256` + `block_id`（+ `source_url`） | 生成部署任务，按正常投票流程确认 |
| 隔离节点 | `node_id` | 停止调度到该节点；副本降级，等待补齐 |
| 重建 Redis | 无 | 触发 §3.1 重建任务，返回任务 ID |

## 4. 灰度发布与回滚（§15 T11 / §18）

库内原语（`rollout.h`）：

- **按资源灰度**：`SelectResourceTrack(file_id_sha256, GrayOptions{canary_per_10000})`，FNV-1a 确定性分桶。
  同一资源在灰度期间始终落同一版本，不会读写漂移。
- **按节点分批**：`SelectNodeTrack(node_id, GrayOptions{node_canary_per_10000})`，用于节点分批升级；
  节点侧协议版本由 `resource_protocol.h` 的 `kVersion = 1` 固定，不兼容版本直接 `UV_ENOTSUP`。
- **灰度熔断**：`GrayCircuitBreaker`（窗口 `window_ms` 内样本 ≥ `min_samples` 且错误率 > `max_error_rate` 即触发）。
  生产阈值建议：错误率 5%、最小样本 20、窗口 60s（即默认 `CircuitThresholds`）。

发布步骤：

1. 新版本服务先按 0% 灰度部署（`canary_per_10000 = 0`），只做健康检查与自检。
2. 逐步放量：节点分批（如 1% → 5% → 20% → 100%）→ 资源比例（1% → 5% → 20% → 50% → 100%），
   每档观察 `resource_query_total{result,version}`、`redis_error_total`、`deploy_disputed_total`、
   `block_sha256_mismatch_total`、`ticket_verify_fail_total` 与 `P95` 延迟对比。
3. 熔断或人工决定回滚：把 `canary_per_10000` / `node_canary_per_10000` 置 **0** 即可（`Select*Track` 全落 `kStable`）；
   回滚**不删除**任何索引（稳定版本 key 与灰度期写入的条目都保留），必要时把灰度期新建的索引条目按版本标记清理。
4. 升级失败回滚后，旧代码不读新 key 版本（v1 固定 key 格式；旧 `uvpp:file-*` 前缀被拒绝），避免新旧格式互读。

## 5. 安全与容错自检清单

- 伪造 ticket：`AdmitTicket`/`VerifyTicket` 验签失败 → `Status::kTicketInvalid`，不进入 nonce 台账。
- 重放 ticket：同 nonce 窗口内重复 → `TicketReject::kReplayed`（`Status::kPermissionDenied`）。
- 伪造/篡改删除命令：`VerifyDeleteCommand` 任一字段被改即 `false` → `DecideDelete` 返回 `kAuthError`。
- 重放删除命令：`ExecuteDeleteCommand` 命中台账直接回放，`side_effect` 不再执行；同 `command_id` 不同内容 → `UV_EEXIST`。
- 超限：`RateLimiter` 拒绝 → `Status::kRateLimited`。
- 损坏输入：`test_resource_fuzz.cc` 对 envelope / 各域编解码 / ticket / Redis value 做确定性变异 fuzz，
  解码器只返回错误码，不崩溃（在 ASan/UBSan 下运行）。