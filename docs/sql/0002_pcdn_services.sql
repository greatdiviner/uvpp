-- uvpp PCDN 控制面 · 0002：配置中心（S2）与资源索引（S3）权威表。
--
-- 三条设计约束决定了这里的形状：
--
-- 1. **revision 由 `config_release` 单调分配**，`INSERT ... SELECT MAX(revision)+1`
--    在 (ns, revision) 主键上形成行锁，并发发布不会撞号；内容行与 release 行
--    同一个事务写入，读者看不到"半个版本"。
-- 2. **删除也是追加**：`config_doc_tombstone` 记一行，而不是 `DELETE FROM config_doc`。
--    没有它，`Rollback(ns, r)` 无法重建 r 时点的全集（被删掉的键已经没有历史行）。
-- 3. **覆盖的 selector 存行式文本**，不存 jsonb：库不带 JSON 解析器，
--    `node_ids=a,b` / `zones=z1` / `roles=signaling` 与 registry 的记录编码同构。

BEGIN;

CREATE TABLE IF NOT EXISTS config_release (
  ns          TEXT        NOT NULL,
  revision    BIGINT      NOT NULL,
  note        TEXT        NOT NULL DEFAULT '',
  updated_by  TEXT        NOT NULL DEFAULT '',
  created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
  PRIMARY KEY (ns, revision),
  CHECK (revision > 0),
  CHECK (length(ns) BETWEEN 1 AND 64)
);

CREATE TABLE IF NOT EXISTS config_doc (
  ns          TEXT        NOT NULL,
  key         TEXT        NOT NULL,
  revision    BIGINT      NOT NULL,
  doc         JSONB       NOT NULL,
  schema_ver  INTEGER     NOT NULL DEFAULT 1,
  updated_by  TEXT        NOT NULL DEFAULT '',
  PRIMARY KEY (ns, key, revision),
  CHECK (length(key) BETWEEN 1 AND 128),
  CHECK (length(doc::text) <= 262144)          -- kMaxDocBytes
);
CREATE INDEX IF NOT EXISTS config_doc_ns_revision_idx ON config_doc (ns, revision);

CREATE TABLE IF NOT EXISTS config_doc_tombstone (
  ns        TEXT   NOT NULL,
  key       TEXT   NOT NULL,
  revision  BIGINT NOT NULL,
  PRIMARY KEY (ns, key, revision)
);
CREATE INDEX IF NOT EXISTS config_doc_tombstone_ns_revision_idx
  ON config_doc_tombstone (ns, revision);

CREATE TABLE IF NOT EXISTS config_override (
  ns          TEXT        NOT NULL,
  key         TEXT        NOT NULL,
  selector    TEXT        NOT NULL DEFAULT '',  -- 行式：node_ids=..\nzones=..\nroles=..
  doc         JSONB       NOT NULL,
  schema_ver  INTEGER     NOT NULL DEFAULT 1,
  revision    BIGINT      NOT NULL DEFAULT 0,
  updated_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
  PRIMARY KEY (ns, key),
  CHECK (length(key) BETWEEN 1 AND 128)
);

-- ---------------------------------------------------------------------------
-- S3 资源索引（pcdn::resource::IndexService 的权威侧）
--
-- 副本行复用 0001 的 block_replica（同一张表、同一个主键），只加列不改原列：
-- `lease_expire` 是索引自己的租约列（NULL = 老目录行没有租约，读路径按"不在租"过滤，
-- 不会被误当成永不过期）；`block_sha256 / hash_algo / block_length` 是 announce
-- 带来的块自述，`endpoint_ref` 与 `state` 沿用目录口径（announce 不覆写已有的
-- endpoint_ref，见 PgIndexStore::UpsertFile 的 ON CONFLICT 子句）。
-- ---------------------------------------------------------------------------

ALTER TABLE block_replica ADD COLUMN IF NOT EXISTS lease_expire TIMESTAMPTZ;
ALTER TABLE block_replica ADD COLUMN IF NOT EXISTS block_sha256 BYTEA;
ALTER TABLE block_replica ADD COLUMN IF NOT EXISTS hash_algo SMALLINT NOT NULL DEFAULT 1;
ALTER TABLE block_replica ADD COLUMN IF NOT EXISTS block_length BIGINT NOT NULL DEFAULT 0;
CREATE INDEX IF NOT EXISTS block_replica_lease ON block_replica (lease_expire);

CREATE TABLE IF NOT EXISTS file_stat (
  file_id_sha256 BYTEA       PRIMARY KEY,
  total_size     BIGINT      NOT NULL,
  block_count    INTEGER     NOT NULL,
  created_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
  updated_at     TIMESTAMPTZ NOT NULL DEFAULT now(),
  CHECK (total_size > 0),
  CHECK (block_count > 0)
);

CREATE TABLE IF NOT EXISTS node_load (
  node_id    TEXT        PRIMARY KEY,
  zone       TEXT        NOT NULL DEFAULT '',
  load       INTEGER     NOT NULL DEFAULT 0,
  priority   INTEGER     NOT NULL DEFAULT 0,
  weight     INTEGER     NOT NULL DEFAULT 0,
  heat       INTEGER     NOT NULL DEFAULT 0,
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- ---------------------------------------------------------------------------
-- S4 热度汇聚（pcdn::heat::Aggregator 的权威侧）
--
-- heat_rollup：每 5 分钟桶的 TopN 快照（每分片 2000 行）。`score` 是该桶 z300 窗口的
-- 已衰减定点分数（1 hit = 1000 分，整数）；`bytes` 是该桶内该 key 的字节累计（不衰减，
-- 只回答"这个桶传了多少字节"）。主键含 bucket_ts 才支持按天分区的后续拆分；当前单表 +
-- (kind, bucket_ts desc) 索引。
--
-- heat_delta：原始上报的审计表（可选落盘）。热路径（Report）不写它——每条上报都写一行
-- 会把 5 s 一条的增量放大成 PG 写压力，去重与暂存都在 Redis（heat:in / heat:dedup）里做。
-- ---------------------------------------------------------------------------

CREATE TABLE IF NOT EXISTS heat_rollup (
  bucket_ts  TIMESTAMPTZ NOT NULL,
  kind       SMALLINT    NOT NULL,          -- 1 = piece, 2 = file
  key        TEXT        NOT NULL,          -- 规范热度键文本 p:<16hex>:<idx> / f:<64hex>
  score      BIGINT      NOT NULL DEFAULT 0,
  bytes      BIGINT      NOT NULL DEFAULT 0,
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  PRIMARY KEY (bucket_ts, kind, key),
  CHECK (kind IN (1, 2)),
  CHECK (score >= 0),
  CHECK (bytes >= 0)
);
CREATE INDEX IF NOT EXISTS heat_rollup_kind_bucket_score_idx
  ON heat_rollup (kind, bucket_ts DESC, score DESC);

CREATE TABLE IF NOT EXISTS heat_delta (
  node_id TEXT        NOT NULL,
  epoch   BIGINT      NOT NULL,
  seq     BIGINT      NOT NULL,
  ts      TIMESTAMPTZ NOT NULL DEFAULT now(),
  payload JSONB       NOT NULL DEFAULT '{}'::jsonb,
  PRIMARY KEY (node_id, epoch, seq)
);

-- ---------------------------------------------------------------------------
-- S5 部署任务规划与下发（pcdn::deploy::Dispatcher / PgTaskStore）
--
-- task：每条 DeployTask 一行。`state`：0 pending / 1 dispatched / 2 running /
-- 3 done / 4 failed / 5 expired。`group_hash` 是 block::Group（XXH64 原值，BIGINT）。
-- `spec` 是 jsonb，但本库不带 JSON 解析器，只存固定形状 {"source_nodes":["a","b"]}
-- （编码/解码在 pcdn::deploy::EncodeTaskSpec / DecodeTaskSpec），其余字段各占一列。
-- `attempts` 是已重派次数，`lease_misses` 是当前连续租约失效次数。
--
-- task_event：状态迁移审计（created/dispatched/ack/pulled/lease_miss/retry/expired/
-- done/failed/dead_letter），detail 只放路由/原因的 JSON。
--
-- task_dead_letter：重派耗尽（attempts > 3）的任务，与 task.state = 4 同步写。
-- ---------------------------------------------------------------------------

CREATE TABLE IF NOT EXISTS task (
  task_id      TEXT        PRIMARY KEY,
  target_node  TEXT        NOT NULL,
  group_hash   BIGINT      NOT NULL,
  spec         JSONB       NOT NULL DEFAULT '{}'::jsonb,
  state        SMALLINT    NOT NULL DEFAULT 0,
  priority     INTEGER     NOT NULL DEFAULT 0,
  deadline     TIMESTAMPTZ,
  attempts     INTEGER     NOT NULL DEFAULT 0,
  lease_misses INTEGER     NOT NULL DEFAULT 0,
  detail       TEXT        NOT NULL DEFAULT '',
  created_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
  updated_at   TIMESTAMPTZ NOT NULL DEFAULT now(),
  CHECK (state BETWEEN 0 AND 5),
  CHECK (attempts >= 0),
  CHECK (lease_misses >= 0)
);
CREATE INDEX IF NOT EXISTS task_state_deadline_idx ON task (state, deadline);
CREATE INDEX IF NOT EXISTS task_active_order_idx
  ON task (priority DESC, created_at ASC) WHERE state IN (1, 2);

CREATE TABLE IF NOT EXISTS task_event (
  task_id TEXT        NOT NULL,
  ts      TIMESTAMPTZ NOT NULL DEFAULT now(),
  kind    TEXT        NOT NULL,
  detail  JSONB       NOT NULL DEFAULT '{}'::jsonb,
  PRIMARY KEY (task_id, ts, kind)
);

CREATE TABLE IF NOT EXISTS task_dead_letter (
  task_id  TEXT        PRIMARY KEY,
  reason   TEXT        NOT NULL,
  moved_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

COMMIT;
