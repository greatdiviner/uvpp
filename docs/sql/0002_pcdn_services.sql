-- uvpp PCDN 控制面 · 0002：配置中心（S2）权威表。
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

COMMIT;
