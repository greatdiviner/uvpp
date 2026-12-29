// uvpp - pcdn::resource::PgIndexStore 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/index_pg_store.h>

#if defined(UVPP_HAS_POSTGRES) && UVPP_HAS_POSTGRES

#include <uvpp/core/error.h>
#include <uvpp/pcdn/resource/redis_index.h>
#include <uvpp/store/postgres/pg_param.h>
#include <uvpp/store/postgres/pg_result.h>

#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

using store::postgres::Param;
using store::postgres::Query;
using store::postgres::Transaction;
using store::postgres::Value;

std::string EncodeRawBytea(std::string_view raw) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(2 + raw.size() * 2);
  out.append("\\x");
  for (const char ch : raw) {
    const std::uint8_t byte = static_cast<std::uint8_t>(ch);
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

std::string EncodeDigestBytea(const Digest& digest) {
  return EncodeRawBytea(std::string_view(reinterpret_cast<const char*>(digest.data()),
                                         digest.size()));
}

/// PG 的 `encode(bytea,'hex')` 出来是不带 `\x` 的纯十六进制。
Result<std::string> DecodeHexBytes(std::string_view hex) {
  if (hex.size() % 2 != 0) return Error(UV_EPROTO);
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::string out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const int hi = nibble(hex[i]);
    const int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) return Error(UV_EPROTO);
    out.push_back(static_cast<char>((hi << 4) | lo));
  }
  return Result<std::string>(std::move(out));
}

Result<Digest> DecodeHexDigest(std::string_view hex) {
  auto bytes = DecodeHexBytes(hex);
  if (!bytes) return Error(bytes.error());
  if (bytes->size() != kDigestBytes) return Error(UV_EPROTO);
  Digest digest{};
  std::memcpy(digest.data(), bytes->data(), kDigestBytes);
  return Result<Digest>(digest);
}

constexpr std::string_view kUpsertFileSql =
    "INSERT INTO file_stat (file_id_sha256, total_size, block_count)"
    " VALUES ($1::bytea, $2::bigint, $3::integer)"
    " ON CONFLICT (file_id_sha256) DO UPDATE SET total_size = EXCLUDED.total_size,"
    " block_count = EXCLUDED.block_count, updated_at = now()";

constexpr std::string_view kUpsertReplicaSql =
    "INSERT INTO block_replica (file_id_sha256, block_id, node_id, endpoint_ref, state,"
    " reported_hash, last_report_at, block_sha256, hash_algo, block_length, lease_expire)"
    " VALUES ($1::bytea, $2::integer, $3::bytea, ''::bytea, 2, $4::bytea, now(),"
    " $4::bytea, $5::smallint, $6::bigint, to_timestamp($7::bigint / 1000.0))"
    " ON CONFLICT (file_id_sha256, block_id, node_id) DO UPDATE SET"
    " reported_hash = EXCLUDED.reported_hash, last_report_at = EXCLUDED.last_report_at,"
    " block_sha256 = EXCLUDED.block_sha256, hash_algo = EXCLUDED.hash_algo,"
    " block_length = EXCLUDED.block_length, lease_expire = EXCLUDED.lease_expire";

constexpr std::string_view kDeleteAllForNodeSql =
    "DELETE FROM block_replica WHERE file_id_sha256 = $1::bytea AND node_id = $2::bytea";

constexpr std::string_view kDeleteOneBlockSql =
    "DELETE FROM block_replica WHERE file_id_sha256 = $1::bytea AND node_id = $2::bytea"
    " AND block_id = $3::integer";

constexpr std::string_view kSelectAllReplicasSql =
    "SELECT block_id, encode(node_id,'hex'), encode(block_sha256,'hex'), hash_algo,"
    " block_length, COALESCE((EXTRACT(EPOCH FROM lease_expire) * 1000)::bigint, 0)"
    " FROM block_replica WHERE file_id_sha256 = $1::bytea ORDER BY block_id, node_id";

constexpr std::string_view kSelectBlockReplicasSql =
    "SELECT block_id, encode(node_id,'hex'), encode(block_sha256,'hex'), hash_algo,"
    " block_length, COALESCE((EXTRACT(EPOCH FROM lease_expire) * 1000)::bigint, 0)"
    " FROM block_replica WHERE file_id_sha256 = $1::bytea AND block_id = $2::integer"
    " ORDER BY block_id, node_id";

constexpr std::string_view kSelectFileStatSql =
    "SELECT total_size, block_count FROM file_stat WHERE file_id_sha256 = $1::bytea";

constexpr std::string_view kDeleteExpiredSql =
    "DELETE FROM block_replica WHERE ctid IN (SELECT ctid FROM block_replica"
    " WHERE lease_expire IS NOT NULL AND lease_expire <= to_timestamp($1::bigint / 1000.0)"
    " LIMIT $2::integer)";

constexpr std::string_view kSampleFilesSql =
    "SELECT encode(file_id_sha256,'hex') FROM file_stat ORDER BY random() LIMIT $1::integer";

/// 读一行 `(block_id, node_id_hex, block_sha256_hex, hash_algo, block_length, lease_ms)`。
Result<ReplicaRecord> ReadReplicaRow(const std::vector<Value>& row) {
  if (row.size() < 6) return Error(UV_EPROTO);
  ReplicaRecord record;
  record.block_id = static_cast<std::uint32_t>(row[0].AsInt());
  auto node = DecodeHexBytes(row[1].Text());
  if (!node) return Error(node.error());
  record.node_id = std::move(*node);
  if (!row[2].IsNull()) {
    auto hash = DecodeHexDigest(row[2].Text());
    if (!hash) return Error(hash.error());
    record.block_sha256 = *hash;
  }
  const std::int64_t algo = row[3].AsInt();
  record.hash_algo = algo == static_cast<std::int64_t>(BlockHashAlgo::kBlake3)
                         ? BlockHashAlgo::kBlake3
                         : BlockHashAlgo::kSha256;
  record.block_length = static_cast<std::uint64_t>(row[4].AsInt());
  record.lease_expire_unix_ms = static_cast<std::uint64_t>(row[5].AsInt());
  return Result<ReplicaRecord>(std::move(record));
}

Result<std::vector<ReplicaRecord>> ReadReplicaRows(const store::postgres::ResultSet& set) {
  std::vector<ReplicaRecord> out;
  out.reserve(set.rows());
  for (std::size_t r = 0; r < set.rows(); ++r) {
    std::vector<Value> row;
    row.reserve(set.cols());
    for (std::size_t c = 0; c < set.cols(); ++c) row.push_back(set.At(r, c));
    auto record = ReadReplicaRow(row);
    if (!record) return Error(record.error());
    out.push_back(std::move(*record));
  }
  return Result<std::vector<ReplicaRecord>>(std::move(out));
}

}  // namespace

Task<Result<void>> PgIndexStore::UpsertFile(const FileStatRecord& file,
                                            std::span<const ReplicaRecord> replicas) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string file_bytea = EncodeDigestBytea(file.file_id_sha256);
  {
    const std::string total = std::to_string(file.total_size);
    const std::string count = std::to_string(file.block_count);
    const Param params[] = {Param::Text(file_bytea), Param::Text(total), Param::Text(count)};
    auto query = Query::Make(kUpsertFileSql, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto result = co_await tx.value().Execute(query.value());
    if (!result) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(result.error());
    }
  }

  for (const auto& replica : replicas) {
    const std::string block_id = std::to_string(replica.block_id);
    const std::string node = EncodeRawBytea(replica.node_id);
    const std::string hash = EncodeDigestBytea(replica.block_sha256);
    const std::string algo = std::to_string(static_cast<std::int64_t>(replica.hash_algo));
    const std::string length = std::to_string(replica.block_length);
    const std::string expire = std::to_string(replica.lease_expire_unix_ms);
    const Param params[] = {Param::Text(file_bytea),   Param::Text(block_id),
                            Param::Text(node),         Param::Text(hash),
                            Param::Text(algo),         Param::Text(length),
                            Param::Text(expire)};
    auto query = Query::Make(kUpsertReplicaSql, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto result = co_await tx.value().Execute(query.value());
    if (!result) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(result.error());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<void>{};
}

Task<Result<std::size_t>> PgIndexStore::DeleteReplicas(const Digest& file_id_sha256,
                                                       std::string_view node_id,
                                                       std::span<const std::uint32_t> block_ids) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string file_bytea = EncodeDigestBytea(file_id_sha256);
  const std::string node = EncodeRawBytea(node_id);
  std::size_t removed = 0;
  if (block_ids.empty()) {
    const Param params[] = {Param::Text(file_bytea), Param::Text(node)};
    auto query = Query::Make(kDeleteAllForNodeSql, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto result = co_await tx.value().Execute(query.value());
    if (!result) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(result.error());
    }
    removed = static_cast<std::size_t>(result.value().Single().affected_rows());
  } else {
    for (const std::uint32_t block_id : block_ids) {
      const std::string id = std::to_string(block_id);
      const Param params[] = {Param::Text(file_bytea), Param::Text(node), Param::Text(id)};
      auto query = Query::Make(kDeleteOneBlockSql, params);
      if (!query) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(query.error());
      }
      auto result = co_await tx.value().Execute(query.value());
      if (!result) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(result.error());
      }
      removed += static_cast<std::size_t>(result.value().Single().affected_rows());
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::size_t>(removed);
}

Task<Result<std::vector<ReplicaRecord>>> PgIndexStore::Replicas(
    const Digest& file_id_sha256, std::span<const std::uint32_t> block_ids) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string file_bytea = EncodeDigestBytea(file_id_sha256);
  std::vector<ReplicaRecord> out;
  if (block_ids.empty()) {
    const Param params[] = {Param::Text(file_bytea)};
    auto query = Query::Make(kSelectAllReplicasSql, params);
    if (!query) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(query.error());
    }
    auto result = co_await tx.value().Execute(query.value());
    if (!result) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(result.error());
    }
    if (result.value().size() == 0) {
      auto committed = co_await tx.value().Commit();
      if (!committed) co_return Error(committed.error());
      co_return Result<std::vector<ReplicaRecord>>(std::move(out));
    }
    auto rows = ReadReplicaRows(result.value().Single());
    if (!rows) {
      auto rolled = co_await tx.value().Rollback();
      static_cast<void>(rolled);
      co_return Error(rows.error());
    }
    out = std::move(*rows);
    for (auto& record : out) record.file_id_sha256 = file_id_sha256;
  } else {
    for (const std::uint32_t block_id : block_ids) {
      const std::string id = std::to_string(block_id);
      const Param params[] = {Param::Text(file_bytea), Param::Text(id)};
      auto query = Query::Make(kSelectBlockReplicasSql, params);
      if (!query) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(query.error());
      }
      auto result = co_await tx.value().Execute(query.value());
      if (!result) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(result.error());
      }
      if (result.value().size() == 0) continue;
      auto rows = ReadReplicaRows(result.value().Single());
      if (!rows) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(rows.error());
      }
      for (auto& record : *rows) {
        record.file_id_sha256 = file_id_sha256;
        out.push_back(std::move(record));
      }
    }
  }

  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::vector<ReplicaRecord>>(std::move(out));
}

Task<Result<std::optional<FileStatRecord>>> PgIndexStore::FileStat(const Digest& file_id_sha256) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string file_bytea = EncodeDigestBytea(file_id_sha256);
  const Param params[] = {Param::Text(file_bytea)};
  auto query = Query::Make(kSelectFileStatSql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }
  FileStatRecord stat;
  bool found = false;
  if (result.value().size() > 0 && result.value().Single().rows() > 0) {
    const auto& set = result.value().Single();
    stat.file_id_sha256 = file_id_sha256;
    stat.total_size = static_cast<std::uint64_t>(set.At(0, 0).AsInt());
    stat.block_count = static_cast<std::uint32_t>(set.At(0, 1).AsInt());
    found = true;
  }
  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  if (!found) co_return Result<std::optional<FileStatRecord>>(std::nullopt);
  co_return Result<std::optional<FileStatRecord>>(stat);
}

Task<Result<std::size_t>> PgIndexStore::DeleteExpired(std::uint64_t now_unix_ms,
                                                      std::size_t limit) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string now = std::to_string(now_unix_ms);
  const std::string cap = std::to_string(limit);
  const Param params[] = {Param::Text(now), Param::Text(cap)};
  auto query = Query::Make(kDeleteExpiredSql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }
  const std::size_t removed = static_cast<std::size_t>(result.value().Single().affected_rows());
  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::size_t>(removed);
}

Task<Result<std::vector<Digest>>> PgIndexStore::SampleFiles(std::size_t limit) {
  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  const std::string cap = std::to_string(limit);
  const Param params[] = {Param::Text(cap)};
  auto query = Query::Make(kSampleFilesSql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }
  std::vector<Digest> out;
  if (result.value().size() > 0) {
    const auto& set = result.value().Single();
    out.reserve(set.rows());
    for (std::size_t r = 0; r < set.rows(); ++r) {
      auto digest = DecodeHexDigest(set.At(r, 0).Text());
      if (!digest) {
        auto rolled = co_await tx.value().Rollback();
        static_cast<void>(rolled);
        co_return Error(digest.error());
      }
      out.push_back(*digest);
    }
  }
  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::vector<Digest>>(std::move(out));
}

Task<Result<std::vector<NodeProfile>>> PgIndexStore::LoadProfiles(
    std::span<const std::string> node_ids) {
  std::vector<NodeProfile> out(node_ids.size());
  if (node_ids.empty()) co_return Result<std::vector<NodeProfile>>(std::move(out));

  auto lease = co_await pool_.Acquire();
  if (!lease) co_return Error(lease.error());
  auto tx = co_await Transaction::Begin(std::move(lease.value()));
  if (!tx) co_return Error(tx.error());

  std::string sql =
      "SELECT node_id, zone, load, priority, weight, heat FROM node_load WHERE node_id IN (";
  std::vector<Param> params;
  params.reserve(node_ids.size());
  for (std::size_t i = 0; i < node_ids.size(); ++i) {
    if (i != 0) sql.push_back(',');
    sql.append("$").append(std::to_string(i + 1)).append("::text");
    params.push_back(Param::Text(node_ids[i]));
  }
  sql.push_back(')');
  auto query = Query::Make(sql, params);
  if (!query) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(query.error());
  }
  auto result = co_await tx.value().Execute(query.value());
  if (!result) {
    auto rolled = co_await tx.value().Rollback();
    static_cast<void>(rolled);
    co_return Error(result.error());
  }
  if (result.value().size() > 0) {
    const auto& set = result.value().Single();
    for (std::size_t r = 0; r < set.rows(); ++r) {
      // `At()` 返回的 `Value` 是按值的临时对象：它的 `Text()` 视图只在临时存活期内有效，
      // 先落到本行局部变量再取出视图，别把临时里的视图存下来。
      const Value id_value = set.At(r, 0);
      const Value zone_value = set.At(r, 1);
      const std::string_view id = id_value.Text();
      NodeProfile profile;
      profile.zone.assign(zone_value.Text());
      profile.load = static_cast<std::uint32_t>(set.At(r, 2).AsInt());
      profile.priority = static_cast<std::uint32_t>(set.At(r, 3).AsInt());
      profile.weight = static_cast<std::uint32_t>(set.At(r, 4).AsInt());
      profile.heat = static_cast<std::uint32_t>(set.At(r, 5).AsInt());
      for (std::size_t i = 0; i < node_ids.size(); ++i) {
        if (node_ids[i] == id) {
          out[i] = std::move(profile);
          break;
        }
      }
    }
  }
  auto committed = co_await tx.value().Commit();
  if (!committed) co_return Error(committed.error());
  co_return Result<std::vector<NodeProfile>>(std::move(out));
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_POSTGRES