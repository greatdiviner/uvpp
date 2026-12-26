// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/catalog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

std::string DigestKey(const Digest& digest) {
  return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

Digest FromKey(const std::string& key) {
  Digest digest{};
  if (key.size() == digest.size()) {
    std::memcpy(digest.data(), key.data(), digest.size());
  }
  return digest;
}

std::string ToText(std::uint64_t value) { return std::to_string(value); }

/// 解析 PG 返回的十进制整数（bigint/int/smallint 的文本格式）。
Result<std::uint64_t> ParseU64(std::string_view text) {
  if (text.empty() || text.size() > 20) {
    return Error(UV_EPROTO);
  }
  std::uint64_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return Error(UV_EPROTO);
    }
    const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
      return Error(UV_EOVERFLOW);
    }
    value = value * 10 + digit;
  }
  return Result<std::uint64_t>(value);
}

/// 取一列；越界或 NULL 返回 `UV_EPROTO`（行结构不符预期）。
Result<std::string_view> Column(const std::vector<std::optional<std::string>>& row,
                               std::size_t index) {
  if (index >= row.size() || !row[index]) {
    return Error(UV_EPROTO);
  }
  return Result<std::string_view>(*row[index]);
}

Result<std::uint64_t> ColumnU64(const std::vector<std::optional<std::string>>& row,
                               std::size_t index) {
  auto text = Column(row, index);
  if (!text) {
    return Error(text.error());
  }
  return ParseU64(*text);
}

/// 小整数列（smallint）→ 枚举；越界即协议错误，不猜。
template <class E>
Result<E> ColumnEnum(const std::vector<std::optional<std::string>>& row, std::size_t index,
                     bool (*valid)(std::uint8_t)) {
  auto value = ColumnU64(row, index);
  if (!value) {
    return Error(value.error());
  }
  if (*value > 255 || !valid(static_cast<std::uint8_t>(*value))) {
    return Error(UV_EPROTO);
  }
  return Result<E>(static_cast<E>(*value));
}

}  // namespace

// ---------------------------------------------------------------------------
// 通用
// ---------------------------------------------------------------------------

ResourceCatalog::~ResourceCatalog() = default;
PgCommandPort::~PgCommandPort() = default;

std::string PgEncodeBytea(std::span<const std::uint8_t> bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(2 + bytes.size() * 2);
  out.append("\\x");
  for (const std::uint8_t byte : bytes) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

Result<std::string> PgEncodeBytea(const Digest& digest) {
  return Result<std::string>(
      PgEncodeBytea(std::span<const std::uint8_t>(digest.data(), digest.size())));
}

Result<std::string> PgDecodeBytea(std::string_view text) {
  if (text.size() >= 2 && text[0] == '\\' && text[1] == 'x') {
    const std::string_view hex = text.substr(2);
    if (hex.size() % 2 != 0) {
      return Error(UV_EPROTO);
    }
    std::string out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
      const int hi = nibble(hex[i]);
      const int lo = nibble(hex[i + 1]);
      if (hi < 0 || lo < 0) {
        return Error(UV_EPROTO);
      }
      out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return Result<std::string>(std::move(out));
  }
  return Result<std::string>(std::string(text));
}

Result<Digest> PgDecodeDigest(std::string_view text) {
  auto raw = PgDecodeBytea(text);
  if (!raw) {
    return Error(raw.error());
  }
  if (raw->size() != kDigestBytes) {
    return Error(UV_EPROTO);
  }
  Digest digest{};
  std::memcpy(digest.data(), raw->data(), kDigestBytes);
  return Result<Digest>(digest);
}

std::string_view PgSchemaSql() {
  return R"sql(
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
)sql";
}

// ---------------------------------------------------------------------------
// 内存实现
// ---------------------------------------------------------------------------

MemoryCatalog::MemoryCatalog() = default;
MemoryCatalog::~MemoryCatalog() = default;

Task<Result<RegistrationResult>> MemoryCatalog::RegisterResource(ResourceRegistration registration,
                                                                std::uint64_t now) {
  auto identity = BuildFileId(registration.source_url);
  if (!identity) {
    co_return Error(identity.error());
  }
  if (registration.total_size == 0) {
    co_return Error(UV_EINVAL);
  }
  auto blocks = BlockLayout::Count(registration.total_size);
  if (!blocks) {
    co_return Error(blocks.error());
  }
  CatalogEntry entry;
  entry.file_id_sha256 = identity->digest;
  entry.file_id = identity->file_id;
  entry.source_url = std::move(registration.source_url);
  entry.total_size = registration.total_size;
  entry.block_count = *blocks;
  entry.status = FileStatus::kPending;
  entry.created_at = now;
  entry.updated_at = now;

  const auto key = DigestKey(entry.file_id_sha256);
  auto it = resources_.find(key);
  if (it == resources_.end()) {
    resources_.emplace(key, entry);
    co_return Result<RegistrationResult>(RegistrationResult{std::move(entry), true});
  }
  if (it->second.total_size != entry.total_size) {
    // 同一 file_id 指向不同长度：要么源站换了内容，要么接入参数错了。
    // 两种都不能自动接受——索引里的 block_sha256 全部作废。
    co_return Error(UV_EINVAL);
  }
  it->second.source_url = entry.source_url;
  it->second.updated_at = now;
  co_return Result<RegistrationResult>(RegistrationResult{it->second, false});
}

Task<Result<std::optional<CatalogEntry>>> MemoryCatalog::FindResource(const Digest& file_id_sha256) {
  auto it = resources_.find(DigestKey(file_id_sha256));
  if (it == resources_.end()) {
    co_return Result<std::optional<CatalogEntry>>(std::nullopt);
  }
  co_return Result<std::optional<CatalogEntry>>(it->second);
}

Task<Result<std::vector<CatalogEntry>>> MemoryCatalog::ListResources(std::uint64_t offset,
                                                                    std::uint64_t limit) {
  std::vector<CatalogEntry> out;
  std::uint64_t skipped = 0;
  for (const auto& item : resources_) {
    if (skipped < offset) {
      ++skipped;
      continue;
    }
    if (out.size() >= limit) {
      break;
    }
    out.push_back(item.second);
  }
  co_return Result<std::vector<CatalogEntry>>(std::move(out));
}

Task<Result<void>> MemoryCatalog::UpdateResourceStatus(const Digest& file_id_sha256, FileStatus status,
                                                       std::uint64_t now) {
  auto it = resources_.find(DigestKey(file_id_sha256));
  if (it == resources_.end()) {
    co_return Error(UV_ENOENT);
  }
  it->second.status = status;
  it->second.updated_at = now;
  co_return Result<void>{};
}

Task<Result<void>> MemoryCatalog::PutBlockAuthority(BlockAuthority authority) {
  const auto key = std::make_pair(DigestKey(authority.file_id_sha256), authority.block_id);
  auto it = blocks_.find(key);
  if (it != blocks_.end()) {
    const bool confirmed = it->second.status == BlockStatus::kConfirmed;
    const bool same_hash = it->second.block_sha256 == authority.block_sha256;
    if (confirmed && !same_hash) {
      // 已确认的 hash 不允许被覆盖：否则"多节点一致确认"形同虚设（§7.4-5 的上游约束）。
      co_return Error(UV_EEXIST);
    }
    if (!authority.created_at) {
      authority.created_at = it->second.created_at;
    }
  }
  blocks_.insert_or_assign(key, std::move(authority));
  co_return Result<void>{};
}

Task<Result<std::optional<BlockAuthority>>> MemoryCatalog::GetBlockAuthority(
    const Digest& file_id_sha256, std::uint32_t block_id) {
  auto it = blocks_.find(std::make_pair(DigestKey(file_id_sha256), block_id));
  if (it == blocks_.end()) {
    co_return Result<std::optional<BlockAuthority>>(std::nullopt);
  }
  co_return Result<std::optional<BlockAuthority>>(it->second);
}

Task<Result<std::vector<BlockAuthority>>> MemoryCatalog::ListBlockAuthority(
    const Digest& file_id_sha256, std::uint64_t offset, std::uint64_t limit) {
  const auto prefix = DigestKey(file_id_sha256);
  std::vector<BlockAuthority> out;
  std::uint64_t skipped = 0;
  for (const auto& item : blocks_) {  // std::map 已按 (digest, block_id) 升序
    if (item.first.first != prefix) {
      continue;
    }
    if (skipped < offset) {
      ++skipped;
      continue;
    }
    if (out.size() >= limit) {
      break;
    }
    out.push_back(item.second);
  }
  co_return Result<std::vector<BlockAuthority>>(std::move(out));
}

Task<Result<void>> MemoryCatalog::PutDeployTask(DeployTaskRow task) {
  if (task.task_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  tasks_.insert_or_assign(task.task_id, std::move(task));
  co_return Result<void>{};
}

Task<Result<std::optional<DeployTaskRow>>> MemoryCatalog::GetDeployTask(
    std::string_view task_id) {
  auto it = tasks_.find(std::string(task_id));
  if (it == tasks_.end()) {
    co_return Result<std::optional<DeployTaskRow>>(std::nullopt);
  }
  co_return Result<std::optional<DeployTaskRow>>(it->second);
}

Task<Result<void>> MemoryCatalog::UpdateDeployTaskStatus(std::string_view task_id, FileStatus status,
                                                         std::uint64_t now) {
  auto it = tasks_.find(std::string(task_id));
  if (it == tasks_.end()) {
    co_return Error(UV_ENOENT);
  }
  it->second.status = status;
  it->second.updated_at = now;
  co_return Result<void>{};
}

Task<Result<VoteInsert>> MemoryCatalog::RecordVote(VoteRow vote) {
  if (vote.task_id.empty() || vote.node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto& list = votes_[vote.task_id];
  for (const auto& existing : list) {
    if (existing.node_id == vote.node_id) {
      co_return Result<VoteInsert>(VoteInsert{false});  // 同一节点重复投票：忽略，不覆盖
    }
  }
  list.push_back(std::move(vote));
  co_return Result<VoteInsert>(VoteInsert{true});
}

Task<Result<std::vector<VoteRow>>> MemoryCatalog::ListVotes(std::string_view task_id) {
  auto it = votes_.find(std::string(task_id));
  if (it == votes_.end()) {
    co_return Result<std::vector<VoteRow>>(std::vector<VoteRow>{});
  }
  co_return Result<std::vector<VoteRow>>(it->second);
}

Task<Result<void>> MemoryCatalog::PutReplica(ReplicaRow replica) {
  const auto key = std::make_pair(DigestKey(replica.file_id_sha256), replica.block_id);
  replicas_[key].insert_or_assign(replica.node_id, std::move(replica));
  co_return Result<void>{};
}

Task<Result<std::vector<ReplicaRow>>> MemoryCatalog::ListReplicas(const Digest& file_id_sha256,
                                                                 std::uint32_t block_id) {
  auto it = replicas_.find(std::make_pair(DigestKey(file_id_sha256), block_id));
  std::vector<ReplicaRow> out;
  if (it != replicas_.end()) {
    out.reserve(it->second.size());
    for (const auto& item : it->second) {
      out.push_back(item.second);
    }
  }
  co_return Result<std::vector<ReplicaRow>>(std::move(out));
}

Task<Result<void>> MemoryCatalog::DeleteReplica(const Digest& file_id_sha256, std::uint32_t block_id,
                                                std::string_view node_id) {
  auto it = replicas_.find(std::make_pair(DigestKey(file_id_sha256), block_id));
  if (it == replicas_.end() || it->second.erase(std::string(node_id)) == 0) {
    co_return Error(UV_ENOENT);
  }
  co_return Result<void>{};
}

// ---------------------------------------------------------------------------
// PostgreSQL 实现
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view kSelectResource =
    "SELECT coalesce(encode(file_id_sha256,'hex'),''), file_id, source_url, total_size, block_size, "
    "piece_size, block_count, status, "
    "(EXTRACT(EPOCH FROM created_at))::bigint, (EXTRACT(EPOCH FROM updated_at))::bigint "
    "FROM resource_catalog ";

constexpr std::string_view kUpsertResource =
    "INSERT INTO resource_catalog "
    "(file_id_sha256, file_id, source_url, total_size, block_size, piece_size, block_count, status) "
    "VALUES ($1::bytea, $2, $3, $4::bigint, $5::integer, $6::integer, $7::bigint, $8::smallint) "
    "ON CONFLICT (file_id_sha256) DO UPDATE SET source_url = EXCLUDED.source_url, "
    "updated_at = now() WHERE resource_catalog.total_size = EXCLUDED.total_size "
    "RETURNING (xmax = 0) AS inserted";

constexpr std::string_view kUpdateResourceStatus =
    "UPDATE resource_catalog SET status = $2::smallint, updated_at = now() "
    "WHERE file_id_sha256 = $1::bytea";

constexpr std::string_view kSelectBlock =
    "SELECT coalesce(encode(file_id_sha256,'hex'),''), block_id, coalesce(encode(block_sha256,'hex'),''), "
    "total_size, block_length, status, (EXTRACT(EPOCH FROM confirmed_at))::bigint, "
    "(EXTRACT(EPOCH FROM created_at))::bigint, (EXTRACT(EPOCH FROM updated_at))::bigint "
    "FROM block_index_authority ";

constexpr std::string_view kUpsertBlock =
    "INSERT INTO block_index_authority "
    "(file_id_sha256, block_id, block_sha256, total_size, block_length, status, confirmed_at) "
    "VALUES ($1::bytea, $2::integer, $3::bytea, $4::bigint, $5::bigint, $6::smallint, "
    "to_timestamp($7::bigint)) "
    "ON CONFLICT (file_id_sha256, block_id) DO UPDATE SET block_sha256 = EXCLUDED.block_sha256, "
    "total_size = EXCLUDED.total_size, block_length = EXCLUDED.block_length, "
    "status = EXCLUDED.status, confirmed_at = EXCLUDED.confirmed_at, updated_at = now() "
    // 已确认的 hash 冻死：只有同一 hash 的重复确认可以过，改 hash 一律不覆盖。
    "WHERE block_index_authority.status <> 2 OR block_index_authority.block_sha256 = EXCLUDED.block_sha256 "
    "RETURNING block_id";

constexpr std::string_view kUpsertDeployTask =
    "INSERT INTO deployment_task (task_id, file_id_sha256, block_id, source_url, status) "
    "VALUES ($1::bytea, $2::bytea, $3::integer, $4, $5::smallint) "
    "ON CONFLICT (task_id) DO UPDATE SET status = EXCLUDED.status, updated_at = now()";

constexpr std::string_view kSelectDeployTask =
    "SELECT encode(task_id,'hex'), coalesce(encode(file_id_sha256,'hex'),''), block_id, source_url, "
    "status, (EXTRACT(EPOCH FROM created_at))::bigint, "
    "(EXTRACT(EPOCH FROM updated_at))::bigint FROM deployment_task WHERE task_id = $1::bytea";

constexpr std::string_view kUpdateDeployTaskStatus =
    "UPDATE deployment_task SET status = $2::smallint, updated_at = now() "
    "WHERE task_id = $1::bytea";

constexpr std::string_view kInsertVote =
    "INSERT INTO block_vote (task_id, file_id_sha256, block_id, node_id, reported_hash, actual_length) "
    "VALUES ($1::bytea, $2::bytea, $3::integer, $4::bytea, $5::bytea, $6::bigint) "
    "ON CONFLICT (task_id, node_id) DO NOTHING RETURNING id";

constexpr std::string_view kSelectVotes =
    "SELECT encode(task_id,'hex'), coalesce(encode(file_id_sha256,'hex'),''), block_id, "
    "coalesce(encode(node_id,'hex'),''), coalesce(encode(reported_hash,'hex'),''), actual_length, "
    "(EXTRACT(EPOCH FROM created_at))::bigint FROM block_vote WHERE task_id = $1::bytea "
    "ORDER BY id";

constexpr std::string_view kUpsertReplica =
    "INSERT INTO block_replica (file_id_sha256, block_id, node_id, endpoint_ref, state, reported_hash, "
    "last_report_at, load_score, weight) "
    "VALUES ($1::bytea, $2::integer, $3::bytea, $4::bytea, $5::smallint, $6::bytea, "
    "to_timestamp($7::bigint), $8::integer, $9::integer) "
    "ON CONFLICT (file_id_sha256, block_id, node_id) DO UPDATE SET endpoint_ref = EXCLUDED.endpoint_ref, "
    "state = EXCLUDED.state, reported_hash = EXCLUDED.reported_hash, "
    "last_report_at = EXCLUDED.last_report_at, load_score = EXCLUDED.load_score, "
    "weight = EXCLUDED.weight";

constexpr std::string_view kSelectReplicas =
    "SELECT coalesce(encode(file_id_sha256,'hex'),''), block_id, coalesce(encode(node_id,'hex'),''), "
    "coalesce(encode(endpoint_ref,'hex'),''), state, encode(reported_hash,'hex'), "
    "(EXTRACT(EPOCH FROM last_report_at))::bigint, load_score, weight FROM block_replica "
    "WHERE file_id_sha256 = $1::bytea AND block_id = $2::integer ORDER BY node_id";

constexpr std::string_view kDeleteReplica =
    "DELETE FROM block_replica WHERE file_id_sha256 = $1::bytea AND block_id = $2::integer "
    "AND node_id = $3::bytea";

/// PG 的 `encode(bytea,'hex')` 是纯十六进制，不带 `\x`；这里补回统一格式。
Result<Digest> DigestFromHex(std::string_view hex) {
  if (hex.size() != kDigestBytes * 2) {
    return Error(UV_EPROTO);
  }
  std::string prefixed("\\x");
  prefixed.append(hex);
  return PgDecodeDigest(prefixed);
}

Result<std::string> BytesFromHex(std::string_view hex) {
  std::string prefixed("\\x");
  prefixed.append(hex);
  return PgDecodeBytea(prefixed);
}

Result<std::optional<std::uint64_t>> OptionalEpoch(
    const std::vector<std::optional<std::string>>& row, std::size_t index) {
  if (index >= row.size()) {
    return Error(UV_EPROTO);
  }
  if (!row[index]) {
    return Result<std::optional<std::uint64_t>>(std::nullopt);
  }
  auto parsed = ParseU64(*row[index]);
  if (!parsed) {
    return Error(parsed.error());
  }
  return Result<std::optional<std::uint64_t>>(*parsed);
}

Result<std::optional<std::uint32_t>> OptionalU32(
    const std::vector<std::optional<std::string>>& row, std::size_t index) {
  if (index >= row.size()) {
    return Error(UV_EPROTO);
  }
  if (!row[index]) {
    return Result<std::optional<std::uint32_t>>(std::nullopt);
  }
  auto parsed = ParseU64(*row[index]);
  if (!parsed || *parsed > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EPROTO);
  }
  return Result<std::optional<std::uint32_t>>(static_cast<std::uint32_t>(*parsed));
}

Result<CatalogEntry> ReadResourceRow(const std::vector<std::optional<std::string>>& row) {
  CatalogEntry entry;
  auto digest = Column(row, 0);
  if (!digest) return Error(digest.error());
  auto parsed_digest = DigestFromHex(*digest);
  if (!parsed_digest) return Error(parsed_digest.error());
  entry.file_id_sha256 = *parsed_digest;
  auto file_id = Column(row, 1);
  if (!file_id) return Error(file_id.error());
  entry.file_id.assign(file_id->data(), file_id->size());
  auto url = Column(row, 2);
  if (!url) return Error(url.error());
  entry.source_url.assign(url->data(), url->size());
  auto total = ColumnU64(row, 3);
  if (!total) return Error(total.error());
  entry.total_size = *total;
  auto block_size = ColumnU64(row, 4);
  if (!block_size) return Error(block_size.error());
  entry.block_size = *block_size;
  auto piece_size = ColumnU64(row, 5);
  if (!piece_size) return Error(piece_size.error());
  entry.piece_size = *piece_size;
  auto count = ColumnU64(row, 6);
  if (!count) return Error(count.error());
  entry.block_count = *count;
  auto status = ColumnEnum<FileStatus>(row, 7, IsValidFileStatus);
  if (!status) return Error(status.error());
  entry.status = *status;
  if (row.size() > 8) {
    auto created = OptionalEpoch(row, 8);
    if (!created) return Error(created.error());
    entry.created_at = *created;
  }
  if (row.size() > 9) {
    auto updated = OptionalEpoch(row, 9);
    if (!updated) return Error(updated.error());
    entry.updated_at = *updated;
  }
  return Result<CatalogEntry>(std::move(entry));
}

Result<BlockAuthority> ReadBlockRow(const std::vector<std::optional<std::string>>& row) {
  BlockAuthority authority;
  auto digest = Column(row, 0);
  if (!digest) return Error(digest.error());
  auto parsed_digest = DigestFromHex(*digest);
  if (!parsed_digest) return Error(parsed_digest.error());
  authority.file_id_sha256 = *parsed_digest;
  auto block_id = ColumnU64(row, 1);
  if (!block_id || *block_id > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EPROTO);
  }
  authority.block_id = static_cast<std::uint32_t>(*block_id);
  auto hash = Column(row, 2);
  if (!hash) return Error(hash.error());
  auto parsed_hash = DigestFromHex(*hash);
  if (!parsed_hash) return Error(parsed_hash.error());
  authority.block_sha256 = *parsed_hash;
  auto total = ColumnU64(row, 3);
  if (!total) return Error(total.error());
  authority.total_size = *total;
  auto length = ColumnU64(row, 4);
  if (!length) return Error(length.error());
  authority.block_length = *length;
  auto status = ColumnEnum<BlockStatus>(row, 5, IsValidBlockStatus);
  if (!status) return Error(status.error());
  authority.status = *status;
  auto confirmed = OptionalEpoch(row, 6);
  if (!confirmed) return Error(confirmed.error());
  authority.confirmed_at = *confirmed;
  auto created = OptionalEpoch(row, 7);
  if (!created) return Error(created.error());
  authority.created_at = *created;
  auto updated = OptionalEpoch(row, 8);
  if (!updated) return Error(updated.error());
  authority.updated_at = *updated;
  return Result<BlockAuthority>(std::move(authority));
}

Result<DeployTaskRow> ReadTaskRow(const std::vector<std::optional<std::string>>& row) {
  DeployTaskRow task;
  auto task_id = Column(row, 0);
  if (!task_id) return Error(task_id.error());
  auto raw_id = BytesFromHex(*task_id);
  if (!raw_id) return Error(raw_id.error());
  task.task_id = *raw_id;
  auto digest = Column(row, 1);
  if (!digest) return Error(digest.error());
  auto parsed_digest = DigestFromHex(*digest);
  if (!parsed_digest) return Error(parsed_digest.error());
  task.file_id_sha256 = *parsed_digest;
  auto block_id = ColumnU64(row, 2);
  if (!block_id || *block_id > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EPROTO);
  }
  task.block_id = static_cast<std::uint32_t>(*block_id);
  auto url = Column(row, 3);
  if (!url) return Error(url.error());
  task.source_url.assign(url->data(), url->size());
  auto status = ColumnEnum<FileStatus>(row, 4, IsValidFileStatus);
  if (!status) return Error(status.error());
  task.status = *status;
  auto created = OptionalEpoch(row, 5);
  if (!created) return Error(created.error());
  task.created_at = *created;
  auto updated = OptionalEpoch(row, 6);
  if (!updated) return Error(updated.error());
  task.updated_at = *updated;
  return Result<DeployTaskRow>(std::move(task));
}

Result<VoteRow> ReadVoteRow(const std::vector<std::optional<std::string>>& row) {
  VoteRow vote;
  auto task_id = Column(row, 0);
  if (!task_id) return Error(task_id.error());
  auto raw_id = BytesFromHex(*task_id);
  if (!raw_id) return Error(raw_id.error());
  vote.task_id = *raw_id;
  auto digest = Column(row, 1);
  if (!digest) return Error(digest.error());
  auto parsed_digest = DigestFromHex(*digest);
  if (!parsed_digest) return Error(parsed_digest.error());
  vote.file_id_sha256 = *parsed_digest;
  auto block_id = ColumnU64(row, 2);
  if (!block_id || *block_id > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EPROTO);
  }
  vote.block_id = static_cast<std::uint32_t>(*block_id);
  auto node = Column(row, 3);
  if (!node) return Error(node.error());
  auto raw_node = BytesFromHex(*node);
  if (!raw_node) return Error(raw_node.error());
  vote.node_id = *raw_node;
  auto hash = Column(row, 4);
  if (!hash) return Error(hash.error());
  auto parsed_hash = DigestFromHex(*hash);
  if (!parsed_hash) return Error(parsed_hash.error());
  vote.reported_hash = *parsed_hash;
  auto length = ColumnU64(row, 5);
  if (!length) return Error(length.error());
  vote.actual_length = *length;
  auto created = OptionalEpoch(row, 6);
  if (!created) return Error(created.error());
  vote.created_at = *created;
  return Result<VoteRow>(std::move(vote));
}

Result<ReplicaRow> ReadReplicaRow(const std::vector<std::optional<std::string>>& row) {
  ReplicaRow replica;
  auto digest = Column(row, 0);
  if (!digest) return Error(digest.error());
  auto parsed_digest = DigestFromHex(*digest);
  if (!parsed_digest) return Error(parsed_digest.error());
  replica.file_id_sha256 = *parsed_digest;
  auto block_id = ColumnU64(row, 1);
  if (!block_id || *block_id > std::numeric_limits<std::uint32_t>::max()) {
    return Error(UV_EPROTO);
  }
  replica.block_id = static_cast<std::uint32_t>(*block_id);
  auto node = Column(row, 2);
  if (!node) return Error(node.error());
  auto raw_node = BytesFromHex(*node);
  if (!raw_node) return Error(raw_node.error());
  replica.node_id = *raw_node;
  auto endpoint = Column(row, 3);
  if (!endpoint) return Error(endpoint.error());
  auto raw_endpoint = BytesFromHex(*endpoint);
  if (!raw_endpoint) return Error(raw_endpoint.error());
  replica.endpoint_ref = *raw_endpoint;
  auto state = ColumnEnum<ReplicaState>(row, 4, IsValidReplicaState);
  if (!state) return Error(state.error());
  replica.state = *state;
  if (row.size() > 5 && row[5]) {
    auto parsed = DigestFromHex(*row[5]);
    if (!parsed) return Error(parsed.error());
    replica.reported_hash = *parsed;
  }
  if (row.size() > 6) {
    auto report = OptionalEpoch(row, 6);
    if (!report) return Error(report.error());
    replica.last_report_at = *report;
  }
  if (row.size() > 7) {
    auto load = OptionalU32(row, 7);
    if (!load) return Error(load.error());
    replica.load = *load;
  }
  if (row.size() > 8) {
    auto weight = OptionalU32(row, 8);
    if (!weight) return Error(weight.error());
    replica.weight = *weight;
  }
  return Result<ReplicaRow>(std::move(replica));
}

}  // namespace

PgCatalog::PgCatalog(PgCommandPort& port) : port_(port) {}
PgCatalog::~PgCatalog() = default;

Task<Result<RegistrationResult>> PgCatalog::RegisterResource(ResourceRegistration registration,
                                                            std::uint64_t /*now*/) {
  auto identity = BuildFileId(registration.source_url);
  if (!identity) {
    co_return Error(identity.error());
  }
  if (registration.total_size == 0) {
    co_return Error(UV_EINVAL);
  }
  auto blocks = BlockLayout::Count(registration.total_size);
  if (!blocks) {
    co_return Error(blocks.error());
  }
  auto digest = PgEncodeBytea(identity->digest);
  if (!digest) {
    co_return Error(digest.error());
  }
  const std::string block_size = ToText(kBlockSize);
  const std::string piece_size = ToText(kPieceSize);
  const std::string total_size = ToText(registration.total_size);
  const std::string block_count = ToText(*blocks);
  const std::string status = ToText(static_cast<std::uint64_t>(FileStatus::kPending));
  const std::string_view params[] = {*digest,          identity->file_id, registration.source_url,
                                    total_size,        block_size,         piece_size,
                                    block_count,       status};
  auto result = co_await port_.Query(kUpsertResource, params);
  if (!result) {
    co_return Error(result.error());
  }
  bool created = false;
  if (result->HasRows() && result->rows[0].size() == 1 && result->rows[0][0]) {
    created = *result->rows[0][0] == "t" || *result->rows[0][0] == "true" ||
              *result->rows[0][0] == "1";
  }
  if (created) {
    CatalogEntry entry;
    entry.file_id_sha256 = identity->digest;
    entry.file_id = identity->file_id;
    entry.source_url = registration.source_url;
    entry.total_size = registration.total_size;
    entry.block_count = *blocks;
    entry.status = FileStatus::kPending;
    co_return Result<RegistrationResult>(RegistrationResult{std::move(entry), true});
  }
  // 没有 RETURNING 行只有一种可能：`ON CONFLICT ... WHERE total_size = EXCLUDED.total_size`
  // 没通过，即该 file_id_sha256 已存在但大小不同。回读一次把差异和"行不见了"分开。
  auto existing = co_await FindResource(identity->digest);
  if (!existing) {
    co_return Error(existing.error());
  }
  if (!*existing) {
    co_return Error(UV_EPROTO);  // upsert 没插入也查不到：语句或权限有问题，不猜
  }
  if ((**existing).total_size != registration.total_size) {
    co_return Error(UV_EINVAL);  // 同 file_id 不同长度：拒绝，见接口注释
  }
  co_return Result<RegistrationResult>(RegistrationResult{**existing, false});
}

Task<Result<std::optional<CatalogEntry>>> PgCatalog::FindResource(const Digest& file_id_sha256) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  std::string sql(kSelectResource);
  sql.append("WHERE file_id_sha256 = $1::bytea LIMIT 1");
  const std::string_view params[] = {*digest};
  auto result = co_await port_.Query(sql, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->rows.empty()) {
    co_return Result<std::optional<CatalogEntry>>(std::nullopt);
  }
  auto entry = ReadResourceRow(result->rows[0]);
  if (!entry) {
    co_return Error(entry.error());
  }
  co_return Result<std::optional<CatalogEntry>>(std::move(*entry));
}

Task<Result<std::vector<CatalogEntry>>> PgCatalog::ListResources(std::uint64_t offset,
                                                                std::uint64_t limit) {
  std::string sql(kSelectResource);
  sql.append("ORDER BY file_id_sha256 LIMIT $1::bigint OFFSET $2::bigint");
  const std::string limit_text = ToText(limit);
  const std::string offset_text = ToText(offset);
  const std::string_view params[] = {limit_text, offset_text};
  auto result = co_await port_.Query(sql, params);
  if (!result) {
    co_return Error(result.error());
  }
  std::vector<CatalogEntry> out;
  out.reserve(result->rows.size());
  for (const auto& row : result->rows) {
    auto entry = ReadResourceRow(row);
    if (!entry) {
      co_return Error(entry.error());
    }
    out.push_back(std::move(*entry));
  }
  co_return Result<std::vector<CatalogEntry>>(std::move(out));
}

Task<Result<void>> PgCatalog::UpdateResourceStatus(const Digest& file_id_sha256, FileStatus status,
                                                   std::uint64_t /*now*/) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  const std::string status_text = ToText(static_cast<std::uint64_t>(status));
  const std::string_view params[] = {*digest, status_text};
  auto result = co_await port_.Query(kUpdateResourceStatus, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->affected_rows == 0) {
    co_return Error(UV_ENOENT);
  }
  co_return Result<void>{};
}

Task<Result<void>> PgCatalog::PutBlockAuthority(BlockAuthority authority) {
  auto digest = PgEncodeBytea(authority.file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  auto hash = PgEncodeBytea(authority.block_sha256);
  if (!hash) {
    co_return Error(hash.error());
  }
  const std::string block_id = ToText(authority.block_id);
  const std::string total = ToText(authority.total_size);
  const std::string length = ToText(authority.block_length);
  const std::string status = ToText(static_cast<std::uint64_t>(authority.status));
  const std::string confirmed = ToText(authority.confirmed_at.value_or(0));
  const std::string_view params[] = {*digest, block_id, *hash, total, length, status, confirmed};
  auto result = co_await port_.Query(kUpsertBlock, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->rows.empty()) {
    // 行没写进去：只可能是"已确认的 hash 与本次不同"，被 SQL 的 WHERE 拦下了。
    co_return Error(UV_EEXIST);
  }
  co_return Result<void>{};
}

Task<Result<std::optional<BlockAuthority>>> PgCatalog::GetBlockAuthority(
    const Digest& file_id_sha256, std::uint32_t block_id) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  std::string sql(kSelectBlock);
  sql.append("WHERE file_id_sha256 = $1::bytea AND block_id = $2::integer");
  const std::string id_text = ToText(block_id);
  const std::string_view params[] = {*digest, id_text};
  auto result = co_await port_.Query(sql, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->rows.empty()) {
    co_return Result<std::optional<BlockAuthority>>(std::nullopt);
  }
  auto authority = ReadBlockRow(result->rows[0]);
  if (!authority) {
    co_return Error(authority.error());
  }
  co_return Result<std::optional<BlockAuthority>>(std::move(*authority));
}

Task<Result<std::vector<BlockAuthority>>> PgCatalog::ListBlockAuthority(
    const Digest& file_id_sha256, std::uint64_t offset, std::uint64_t limit) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  std::string sql(kSelectBlock);
  sql.append(
      "WHERE file_id_sha256 = $1::bytea ORDER BY block_id LIMIT $2::bigint OFFSET $3::bigint");
  const std::string limit_text = ToText(limit);
  const std::string offset_text = ToText(offset);
  const std::string_view params[] = {*digest, limit_text, offset_text};
  auto result = co_await port_.Query(sql, params);
  if (!result) {
    co_return Error(result.error());
  }
  std::vector<BlockAuthority> out;
  out.reserve(result->rows.size());
  for (const auto& row : result->rows) {
    auto authority = ReadBlockRow(row);
    if (!authority) {
      co_return Error(authority.error());
    }
    out.push_back(std::move(*authority));
  }
  co_return Result<std::vector<BlockAuthority>>(std::move(out));
}

Task<Result<void>> PgCatalog::PutDeployTask(DeployTaskRow task) {
  if (task.task_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto task_id = PgEncodeBytea(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(task.task_id.data()), task.task_id.size()));
  auto digest = PgEncodeBytea(task.file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  const std::string block_id = ToText(task.block_id);
  const std::string status = ToText(static_cast<std::uint64_t>(task.status));
  const std::string_view params[] = {task_id, *digest, block_id, task.source_url, status};
  auto result = co_await port_.Query(kUpsertDeployTask, params);
  if (!result) {
    co_return Error(result.error());
  }
  co_return Result<void>{};
}

Task<Result<std::optional<DeployTaskRow>>> PgCatalog::GetDeployTask(std::string_view task_id) {
  auto encoded = PgEncodeBytea(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(task_id.data()), task_id.size()));
  const std::string_view params[] = {encoded};
  auto result = co_await port_.Query(kSelectDeployTask, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->rows.empty()) {
    co_return Result<std::optional<DeployTaskRow>>(std::nullopt);
  }
  auto task = ReadTaskRow(result->rows[0]);
  if (!task) {
    co_return Error(task.error());
  }
  co_return Result<std::optional<DeployTaskRow>>(std::move(*task));
}

Task<Result<void>> PgCatalog::UpdateDeployTaskStatus(std::string_view task_id, FileStatus status,
                                                     std::uint64_t /*now*/) {
  auto encoded = PgEncodeBytea(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(task_id.data()), task_id.size()));
  const std::string status_text = ToText(static_cast<std::uint64_t>(status));
  const std::string_view params[] = {encoded, status_text};
  auto result = co_await port_.Query(kUpdateDeployTaskStatus, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->affected_rows == 0) {
    co_return Error(UV_ENOENT);
  }
  co_return Result<void>{};
}

Task<Result<VoteInsert>> PgCatalog::RecordVote(VoteRow vote) {
  const auto as_bytea = [](std::string_view bytes) {
    return PgEncodeBytea(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
  };
  auto task_id = as_bytea(vote.task_id);
  auto digest = PgEncodeBytea(vote.file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  auto node = as_bytea(vote.node_id);
  auto hash = PgEncodeBytea(vote.reported_hash);
  if (!hash) {
    co_return Error(hash.error());
  }
  const std::string block_id = ToText(vote.block_id);
  const std::string length = ToText(vote.actual_length);
  const std::string_view params[] = {task_id, *digest, block_id, node, *hash, length};
  auto result = co_await port_.Query(kInsertVote, params);
  if (!result) {
    co_return Error(result.error());
  }
  co_return Result<VoteInsert>(VoteInsert{result->HasRows()});
}

Task<Result<std::vector<VoteRow>>> PgCatalog::ListVotes(std::string_view task_id) {
  auto encoded = PgEncodeBytea(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(task_id.data()), task_id.size()));
  const std::string_view params[] = {encoded};
  auto result = co_await port_.Query(kSelectVotes, params);
  if (!result) {
    co_return Error(result.error());
  }
  std::vector<VoteRow> out;
  out.reserve(result->rows.size());
  for (const auto& row : result->rows) {
    auto vote = ReadVoteRow(row);
    if (!vote) {
      co_return Error(vote.error());
    }
    out.push_back(std::move(*vote));
  }
  co_return Result<std::vector<VoteRow>>(std::move(out));
}

Task<Result<void>> PgCatalog::PutReplica(ReplicaRow replica) {
  const auto as_bytea = [](std::string_view bytes) {
    return PgEncodeBytea(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
  };
  auto digest = PgEncodeBytea(replica.file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  auto node = as_bytea(replica.node_id);
  auto endpoint = as_bytea(replica.endpoint_ref);
  const std::string state = ToText(static_cast<std::uint64_t>(replica.state));
  std::string reported;
  if (replica.reported_hash) {
    auto encoded = PgEncodeBytea(*replica.reported_hash);
    if (!encoded) {
      co_return Error(encoded.error());
    }
    reported = *encoded;
  }
  const std::string report_at = ToText(replica.last_report_at.value_or(0));
  const std::string load = ToText(replica.load.value_or(0));
  const std::string weight = ToText(replica.weight.value_or(0));
  const std::string block_id = ToText(replica.block_id);
  // NULL 用空 string_view 表达（PG 侧对应参数为 NULL）：这里把缺省字段显式转成 NULL，
  // 避免把"没上报"写成 0 —— 0 负载是合法值，混淆会让调度误判。
  const std::string_view params[] = {*digest,
                                    block_id,
                                    node,
                                    endpoint,
                                    state,
                                    reported.empty() ? std::string_view{}
                                                     : std::string_view(reported),
                                    replica.last_report_at ? std::string_view(report_at)
                                                           : std::string_view{},
                                    replica.load ? std::string_view(load) : std::string_view{},
                                    replica.weight ? std::string_view(weight) : std::string_view{}};
  auto result = co_await port_.Query(kUpsertReplica, params);
  if (!result) {
    co_return Error(result.error());
  }
  co_return Result<void>{};
}

Task<Result<std::vector<ReplicaRow>>> PgCatalog::ListReplicas(const Digest& file_id_sha256,
                                                             std::uint32_t block_id) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  const std::string id_text = ToText(block_id);
  const std::string_view params[] = {*digest, id_text};
  auto result = co_await port_.Query(kSelectReplicas, params);
  if (!result) {
    co_return Error(result.error());
  }
  std::vector<ReplicaRow> out;
  out.reserve(result->rows.size());
  for (const auto& row : result->rows) {
    auto replica = ReadReplicaRow(row);
    if (!replica) {
      co_return Error(replica.error());
    }
    out.push_back(std::move(*replica));
  }
  co_return Result<std::vector<ReplicaRow>>(std::move(out));
}

Task<Result<void>> PgCatalog::DeleteReplica(const Digest& file_id_sha256, std::uint32_t block_id,
                                            std::string_view node_id) {
  auto digest = PgEncodeBytea(file_id_sha256);
  if (!digest) {
    co_return Error(digest.error());
  }
  auto node = PgEncodeBytea(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(node_id.data()), node_id.size()));
  const std::string id_text = ToText(block_id);
  const std::string_view params[] = {*digest, id_text, node};
  auto result = co_await port_.Query(kDeleteReplica, params);
  if (!result) {
    co_return Error(result.error());
  }
  if (result->affected_rows == 0) {
    co_return Error(UV_ENOENT);
  }
  co_return Result<void>{};
}

// ---------------------------------------------------------------------------
// 重建
// ---------------------------------------------------------------------------

Task<Result<RebuildReport>> RebuildRedisIndex(ResourceCatalog& catalog, RedisIndex& index,
                                             RebuildOptions options) {
  RebuildReport report;
  const std::uint64_t page = options.resources_per_page == 0 ? 32 : options.resources_per_page;
  const std::uint64_t block_page = options.blocks_per_page == 0 ? 256 : options.blocks_per_page;

  for (std::uint64_t offset = 0;; offset += page) {
    auto resources = co_await catalog.ListResources(offset, page);
    if (!resources) {
      co_return Error(resources.error());
    }
    if (resources->empty()) {
      break;
    }
    ++report.pages;
    for (const auto& entry : *resources) {
      const bool in_progress = entry.status == FileStatus::kDeploying ||
                               entry.status == FileStatus::kPending;
      if (in_progress && !options.include_in_progress) {
        continue;
      }
      ++report.resources;
      if (options.purge_first) {
        auto purged = co_await index.DeleteFile(entry.file_id_sha256, entry.block_count);
        if (!purged) {
          co_return Error(purged.error());
        }
      }
      FileMeta meta;
      meta.file_id_sha256 = entry.file_id_sha256;
      meta.total_size = entry.total_size;
      meta.block_size = entry.block_size;
      meta.piece_size = entry.piece_size;
      meta.block_count = entry.block_count;
      meta.status = entry.status;
      meta.created_at = entry.created_at;
      meta.updated_at = entry.updated_at;
      auto wrote_meta = co_await index.PutFileMeta(meta);
      if (!wrote_meta) {
        co_return Error(wrote_meta.error());
      }

      for (std::uint64_t block_offset = 0;; block_offset += block_page) {
        auto blocks = co_await catalog.ListBlockAuthority(entry.file_id_sha256, block_offset, block_page);
        if (!blocks) {
          co_return Error(blocks.error());
        }
        if (blocks->empty()) {
          break;
        }
        for (const auto& authority : *blocks) {
          BlockEntry block;
          block.file_id_sha256 = authority.file_id_sha256;
          block.block_id = authority.block_id;
          block.total_size = authority.total_size == 0 ? entry.total_size : authority.total_size;
          auto layout = BlockLayout::At(block.total_size, authority.block_id);
          if (!layout) {
            ++report.blocks_skipped_no_hash;
            continue;
          }
          if (authority.block_length != layout->length) {
            // 权威表里的 block_length 与固定布局不一致：宁可跳过也不要写一条自相矛盾的条目。
            ++report.blocks_skipped_no_hash;
            continue;
          }
          block.block_sha256 = authority.block_sha256;
          block.status = authority.status;
          block.confirmed_at = authority.confirmed_at;
          block.created_at = authority.created_at;
          block.updated_at = authority.updated_at;

          auto replicas = co_await catalog.ListReplicas(authority.file_id_sha256, authority.block_id);
          if (!replicas) {
            co_return Error(replicas.error());
          }
          block.replicas.reserve(replicas->size());
          for (const auto& row : *replicas) {
            ReplicaInfo info;
            info.node_id = row.node_id;
            info.endpoint_ref = row.endpoint_ref;
            info.state = row.state;
            info.reported_hash = row.reported_hash;
            info.last_report_at = row.last_report_at;
            info.load = row.load;
            info.weight = row.weight;
            block.replicas.push_back(std::move(info));
          }
          block.replica_count = static_cast<std::uint32_t>(block.replicas.size());
          report.replicas_attached += block.replicas.size();

          auto wrote = co_await index.PutBlock(block);
          if (!wrote) {
            co_return Error(wrote.error());
          }
          ++report.blocks_written;
        }
        if (blocks->size() < block_page) {
          break;
        }
      }
    }
    if (resources->size() < page) {
      break;
    }
  }
  co_return Result<RebuildReport>(std::move(report));
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
