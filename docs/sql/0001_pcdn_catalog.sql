
CREATE TABLE IF NOT EXISTS resource_catalog (
    file_id_sha256 BYTEA PRIMARY KEY,
    file_id TEXT NOT NULL,
    source_url TEXT NOT NULL,
    total_size BIGINT NOT NULL,
    block_size INTEGER NOT NULL DEFAULT 67108864,
    piece_size INTEGER NOT NULL DEFAULT 8192,
    block_count BIGINT NOT NULL,
    status SMALLINT NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS block_index_authority (
    file_id_sha256 BYTEA NOT NULL REFERENCES resource_catalog(file_id_sha256),
    block_id INTEGER NOT NULL,
    block_sha256 BYTEA NOT NULL,
    total_size BIGINT NOT NULL,
    block_length BIGINT NOT NULL,
    status SMALLINT NOT NULL,
    confirmed_at TIMESTAMPTZ,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (file_id_sha256, block_id)
);

CREATE TABLE IF NOT EXISTS deployment_task (
    task_id BYTEA PRIMARY KEY,
    file_id_sha256 BYTEA NOT NULL REFERENCES resource_catalog(file_id_sha256),
    block_id INTEGER NOT NULL,
    source_url TEXT NOT NULL,
    status SMALLINT NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS block_vote (
    id BIGSERIAL PRIMARY KEY,
    task_id BYTEA NOT NULL REFERENCES deployment_task(task_id),
    file_id_sha256 BYTEA NOT NULL,
    block_id INTEGER NOT NULL,
    node_id BYTEA NOT NULL,
    reported_hash BYTEA NOT NULL,
    actual_length BIGINT NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    UNIQUE (task_id, node_id)
);

CREATE TABLE IF NOT EXISTS block_replica (
    file_id_sha256 BYTEA NOT NULL,
    block_id INTEGER NOT NULL,
    node_id BYTEA NOT NULL,
    endpoint_ref BYTEA NOT NULL,
    state SMALLINT NOT NULL,
    reported_hash BYTEA,
    last_report_at TIMESTAMPTZ,
    load_score INTEGER,
    weight INTEGER,
    PRIMARY KEY (file_id_sha256, block_id, node_id)
);

-- 重建索引时按 file_id_sha256 顺序分页；block_id 升序分页。
CREATE INDEX IF NOT EXISTS block_index_authority_page
    ON block_index_authority (file_id_sha256, block_id);
CREATE INDEX IF NOT EXISTS block_vote_task ON block_vote (task_id);
CREATE INDEX IF NOT EXISTS block_replica_page ON block_replica (file_id_sha256, block_id);
