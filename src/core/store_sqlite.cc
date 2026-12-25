// SQLite / SQLCipher MetadataStore plugin.
//
// The same source is compiled for UVPP_PLUGIN_STORE_SQLITE or
// UVPP_PLUGIN_STORE_SQLCIPHER; CMake chooses which C library to link and sets
// UVPP_STORE_BACKEND_SQLCIPHER=1 for the encrypted variant.  The public header
// never includes sqlite3.h and key material is never logged.
//
// SPDX-License-Identifier: MIT

#include "detail/store_internal.h"

#include <uvpp/core/error.h>

#include <uv.h>

#if (defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE) || \
    (defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER)

#include <sqlite3.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace uvpp {
namespace store {
namespace {

using detail::EffectiveListLimit;
using detail::NowUnixMs;
using detail::ValidateExpiry;
using detail::ValidateKey;
using detail::ValidateNamespace;
using detail::ValidateValue;

constexpr int kSchemaVersion = 1;
constexpr const char* kCreateSchemaSql =
    "CREATE TABLE IF NOT EXISTS uvpp_meta ("
    "  key TEXT PRIMARY KEY,"
    "  value TEXT NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS uvpp_kv ("
    "  ns TEXT NOT NULL,"
    "  key TEXT NOT NULL,"
    "  value BLOB NOT NULL,"
    "  version INTEGER NOT NULL,"
    "  expires_at_ms INTEGER NOT NULL DEFAULT 0,"
    "  updated_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (ns, key)"
    ");"
    "CREATE INDEX IF NOT EXISTS uvpp_kv_expires ON uvpp_kv(ns, expires_at_ms);";

struct StmtGuard {
  sqlite3_stmt* stmt = nullptr;
  StmtGuard() = default;
  StmtGuard(const StmtGuard&) = delete;
  StmtGuard& operator=(const StmtGuard&) = delete;
  ~StmtGuard() {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
  }
};

bool IsEncryptedBackend(Backend backend) noexcept { return backend == Backend::kSqlCipher; }

int MapSqliteError(int rc, Backend backend) noexcept {
  switch (rc & 0xFF) {
    case SQLITE_OK:
      return 0;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
      return UV_EBUSY;
    case SQLITE_NOMEM:
      return UV_ENOMEM;
    case SQLITE_READONLY:
      return UV_EPERM;
    case SQLITE_FULL:
      return UV_ENOSPC;
    case SQLITE_CANTOPEN:
      return UV_ENOENT;
    case SQLITE_NOTADB:
      return IsEncryptedBackend(backend) ? UV_EACCES : UV_EPROTO;
    case SQLITE_CORRUPT:
      return UV_EPROTO;
    case SQLITE_AUTH:
      return UV_EACCES;
    case SQLITE_CONSTRAINT:
      return UV_EINVAL;
    case SQLITE_RANGE:
    case SQLITE_MISUSE:
      return UV_EINVAL;
    case SQLITE_IOERR:
      return UV_EIO;
    default:
      return UV_EIO;
  }
}

bool IsFatalSqliteRc(int rc) noexcept {
  switch (rc & 0xFF) {
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB:
    case SQLITE_IOERR:
    case SQLITE_NOMEM:
      return true;
    default:
      return false;
  }
}

int Prepare(sqlite3* db, std::string_view sql, StmtGuard* out) noexcept {
  if (sql.size() > static_cast<std::size_t>(INT_MAX)) {
    return UV_EMSGSIZE;
  }
  sqlite3_stmt* raw = nullptr;
  const int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &raw, nullptr);
  if (rc != SQLITE_OK) {
    if (raw != nullptr) {
      sqlite3_finalize(raw);
    }
    return rc;
  }
  out->stmt = raw;
  return SQLITE_OK;
}

int BindText(sqlite3_stmt* stmt, int index, std::string_view text) noexcept {
  if (text.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_TOOBIG;
  }
  return sqlite3_bind_text(stmt, index, text.data(), static_cast<int>(text.size()),
                           SQLITE_TRANSIENT);
}

int BindBlob(sqlite3_stmt* stmt, int index, std::span<const std::byte> value) noexcept {
  if (value.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_TOOBIG;
  }
  static const char kEmptyBlob = 0;
  const void* data = value.empty() ? static_cast<const void*>(&kEmptyBlob)
                                   : static_cast<const void*>(value.data());
  return sqlite3_bind_blob(stmt, index, data, static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

std::string UpperBoundForPrefix(std::string_view prefix) {
  std::string upper(prefix);
  for (std::size_t i = upper.size(); i > 0; --i) {
    const unsigned char byte = static_cast<unsigned char>(upper[i - 1]);
    if (byte < 0xFF) {
      upper[i - 1] = static_cast<char>(byte + 1);
      upper.resize(i);
      return upper;
    }
  }
  return {};
}

std::vector<std::byte> ColumnBlob(sqlite3_stmt* stmt, int index) {
  const int bytes = sqlite3_column_bytes(stmt, index);
  if (bytes <= 0) {
    return {};
  }
  const void* data = sqlite3_column_blob(stmt, index);
  if (data == nullptr) {
    return {};
  }
  std::vector<std::byte> out(static_cast<std::size_t>(bytes));
  std::memcpy(out.data(), data, static_cast<std::size_t>(bytes));
  return out;
}

std::string ColumnText(sqlite3_stmt* stmt, int index) {
  const int bytes = sqlite3_column_bytes(stmt, index);
  if (bytes <= 0) {
    return {};
  }
  const unsigned char* text = sqlite3_column_text(stmt, index);
  if (text == nullptr) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(bytes));
}

class SqliteStore final : public MetadataStore {
 public:
  static Result<std::shared_ptr<MetadataStore>> Open(const StoreOptions& options,
                                                     Backend backend) {
    if (backend != Backend::kSqlite && backend != Backend::kSqlCipher) {
      return Error(UV_EINVAL);
    }
    if (options.path.empty()) {
      return Error(UV_EINVAL);
    }
    if (backend == Backend::kSqlCipher) {
#if !(defined(UVPP_STORE_BACKEND_SQLCIPHER) && UVPP_STORE_BACKEND_SQLCIPHER)
      return Error(UV_ENOTSUP);
#else
      if (options.encryption_key.empty() ||
          options.encryption_key.find('\0') != std::string::npos) {
        return Error(UV_EINVAL);
      }
#endif
    }

    int flags = options.read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;
    if (!options.read_only && options.create_if_missing) {
      flags |= SQLITE_OPEN_CREATE;
    }
    flags |= SQLITE_OPEN_NOMUTEX;

    sqlite3* db = nullptr;
    int rc = sqlite3_open_v2(options.path.c_str(), &db, flags, nullptr);
    if (rc != SQLITE_OK) {
      if (db != nullptr) {
        sqlite3_close(db);
      }
      return Error(MapSqliteError(rc, backend));
    }

    auto fail_open = [&](int code) -> Result<std::shared_ptr<MetadataStore>> {
      if (db != nullptr) {
        sqlite3_close(db);
        db = nullptr;
      }
      return Error(code);
    };

    int busy_ms = 0;
    if (options.busy_timeout.count() > 0) {
      const auto count = options.busy_timeout.count();
      busy_ms = count > INT_MAX ? INT_MAX : static_cast<int>(count);
    }
    sqlite3_busy_timeout(db, busy_ms);

    if (backend == Backend::kSqlCipher) {
      std::string sql = "PRAGMA key = '";
      sql.reserve(sql.size() + options.encryption_key.size() + 2);
      for (char ch : options.encryption_key) {
        if (ch == '\'') {
          sql += "''";
        } else {
          sql += ch;
        }
      }
      sql += "'";
      char* errmsg = nullptr;
      rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &errmsg);
      if (errmsg != nullptr) {
        sqlite3_free(errmsg);
      }
      std::fill(sql.begin(), sql.end(), '\0');
      sql.clear();
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
    }

    // Force the first page read now: this is where SQLCipher authenticates the
    // key and where a corrupt/non-database file is detected.
    {
      StmtGuard probe;
      rc = Prepare(db, "SELECT count(*) FROM sqlite_master;", &probe);
      if (rc == SQLITE_OK) {
        rc = sqlite3_step(probe.stmt);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
          // Keep the original error code for mapping.
        } else {
          rc = SQLITE_OK;
        }
      }
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
    }

    auto exec_simple = [&](const char* sql) -> int {
      char* errmsg = nullptr;
      const int exec_rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
      if (errmsg != nullptr) {
        sqlite3_free(errmsg);
      }
      return exec_rc;
    };

    rc = exec_simple("PRAGMA foreign_keys=ON;");
    if (rc != SQLITE_OK) {
      return fail_open(MapSqliteError(rc, backend));
    }
    if (!options.read_only) {
      rc = exec_simple("PRAGMA journal_mode=WAL;");
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
      rc = exec_simple("PRAGMA synchronous=NORMAL;");
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
#if !defined(_WIN32)
      if (options.path != ":memory:") {
        ::chmod(options.path.c_str(), S_IRUSR | S_IWUSR);
      }
#endif
    }

    if (!options.read_only) {
      rc = exec_simple(kCreateSchemaSql);
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
      StmtGuard select;
      rc = Prepare(db, "SELECT value FROM uvpp_meta WHERE key='schema_version';", &select);
      if (rc != SQLITE_OK) {
        return fail_open(MapSqliteError(rc, backend));
      }
      int step_rc = sqlite3_step(select.stmt);
      if (step_rc == SQLITE_ROW) {
        const std::string value = ColumnText(select.stmt, 0);
        if (value != "1") {
          return fail_open(UV_EPROTO);
        }
      } else if (step_rc == SQLITE_DONE) {
        StmtGuard insert;
        rc = Prepare(db, "INSERT INTO uvpp_meta(key, value) VALUES('schema_version', '1');",
                     &insert);
        if (rc == SQLITE_OK) {
          rc = sqlite3_step(insert.stmt);
          if (rc == SQLITE_DONE) {
            rc = SQLITE_OK;
          }
        }
        if (rc != SQLITE_OK) {
          return fail_open(MapSqliteError(rc, backend));
        }
      } else {
        return fail_open(MapSqliteError(step_rc, backend));
      }
    } else {
      StmtGuard verify;
      rc = Prepare(db, "SELECT value FROM uvpp_meta WHERE key='schema_version';", &verify);
      if (rc != SQLITE_OK) {
        return fail_open(rc == SQLITE_ERROR ? UV_ENOENT : MapSqliteError(rc, backend));
      }
      const int step_rc = sqlite3_step(verify.stmt);
      if (step_rc == SQLITE_ROW) {
        if (ColumnText(verify.stmt, 0) != "1") {
          return fail_open(UV_EPROTO);
        }
      } else if (step_rc == SQLITE_DONE) {
        return fail_open(UV_ENOENT);
      } else {
        return fail_open(MapSqliteError(step_rc, backend));
      }
    }

    return std::shared_ptr<MetadataStore>(new SqliteStore(
        db, backend, options.read_only, options.max_value_bytes));
  }

  ~SqliteStore() override {
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
  }

  Backend backend() const noexcept override { return backend_; }

  bool healthy() const noexcept override {
    std::lock_guard<std::mutex> lock(mutex_);
    return healthy_;
  }

  Result<Entry> Get(std::string_view ns, std::string_view key) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return Error(rc);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    if (const int rc = PurgeExpiredLocked(ns, now); rc != 0) {
      return Error(rc);
    }
    StmtGuard select;
    int rc = Prepare(db_,
                     "SELECT value, version, expires_at_ms FROM uvpp_kv "
                     "WHERE ns=? AND key=? AND (expires_at_ms=0 OR expires_at_ms>?);",
                     &select);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(select.stmt, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(select.stmt, 2, key);
    }
    if (rc == SQLITE_OK) {
      rc = sqlite3_bind_int64(select.stmt, 3, now);
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    const int step_rc = sqlite3_step(select.stmt);
    if (step_rc == SQLITE_DONE) {
      return Error(UV_ENOENT);
    }
    if (step_rc != SQLITE_ROW) {
      return Error(SqlError(step_rc));
    }
    Entry entry;
    entry.key.assign(key.data(), key.size());
    entry.value = ColumnBlob(select.stmt, 0);
    entry.version = static_cast<std::uint64_t>(sqlite3_column_int64(select.stmt, 1));
    entry.expires_at_unix_ms = sqlite3_column_int64(select.stmt, 2);
    return entry;
  }

  Result<std::uint64_t> Put(std::string_view ns, std::string_view key,
                            std::span<const std::byte> value,
                            std::int64_t expires_at_unix_ms = 0) override {
    if (const int rc = ValidateWriteArgs(ns, key, value.size(), expires_at_unix_ms); rc != 0) {
      return Error(rc);
    }
    if (read_only_) {
      return Error(UV_EPERM);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    if (const int rc = PurgeExpiredLocked(ns, now); rc != 0) {
      return Error(rc);
    }
    bool found = false;
    std::uint64_t current_version = 0;
    int rc = SelectVersionLocked(ns, key, now, &found, &current_version);
    if (rc != 0) {
      return Error(rc);
    }
    const std::uint64_t next_version = found ? current_version + 1 : 1;
    StmtGuard write;
    if (found) {
      rc = Prepare(db_,
                   "UPDATE uvpp_kv SET value=?, version=?, expires_at_ms=?, updated_at_ms=? "
                   "WHERE ns=? AND key=?;",
                   &write);
    } else {
      rc = Prepare(db_,
                   "INSERT INTO uvpp_kv(ns, key, value, version, expires_at_ms, updated_at_ms) "
                   "VALUES(?, ?, ?, ?, ?, ?);",
                   &write);
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    const std::int64_t expires = expires_at_unix_ms > 0 ? expires_at_unix_ms : 0;
    if (found) {
      rc = BindBlob(write.stmt, 1, value);
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 2, static_cast<sqlite3_int64>(next_version));
      }
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 3, expires);
      }
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 4, now);
      }
      if (rc == SQLITE_OK) {
        rc = BindText(write.stmt, 5, ns);
      }
      if (rc == SQLITE_OK) {
        rc = BindText(write.stmt, 6, key);
      }
    } else {
      rc = BindText(write.stmt, 1, ns);
      if (rc == SQLITE_OK) {
        rc = BindText(write.stmt, 2, key);
      }
      if (rc == SQLITE_OK) {
        rc = BindBlob(write.stmt, 3, value);
      }
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 4, static_cast<sqlite3_int64>(next_version));
      }
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 5, expires);
      }
      if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(write.stmt, 6, now);
      }
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = sqlite3_step(write.stmt);
    if (rc != SQLITE_DONE) {
      return Error(SqlError(rc));
    }
    return next_version;
  }

  Result<bool> Delete(std::string_view ns, std::string_view key) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return Error(rc);
    }
    if (read_only_) {
      return Error(UV_EPERM);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    if (const int rc = PurgeExpiredLocked(ns, now); rc != 0) {
      return Error(rc);
    }
    StmtGuard del;
    int rc = Prepare(db_, "DELETE FROM uvpp_kv WHERE ns=? AND key=?;", &del);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(del.stmt, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(del.stmt, 2, key);
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = sqlite3_step(del.stmt);
    if (rc != SQLITE_DONE) {
      return Error(SqlError(rc));
    }
    return sqlite3_changes(db_) > 0;
  }

  Result<std::vector<Entry>> List(std::string_view ns, std::string_view prefix = {},
                                  std::size_t limit = 0) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    if (prefix.size() > kMaxKeyBytes || prefix.find('\0') != std::string_view::npos) {
      return Error(UV_EINVAL);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    if (const int rc = PurgeExpiredLocked(ns, now); rc != 0) {
      return Error(rc);
    }
    const std::string upper = UpperBoundForPrefix(prefix);
    std::string sql =
        "SELECT key, value, version, expires_at_ms FROM uvpp_kv "
        "WHERE ns=? AND (expires_at_ms=0 OR expires_at_ms>?) AND key>=?";
    if (!prefix.empty() && !upper.empty()) {
      sql += " AND key<?";
    }
    sql += " ORDER BY key ASC LIMIT ?;";
    StmtGuard select;
    int rc = Prepare(db_, sql, &select);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(select.stmt, 1, ns);
    if (rc == SQLITE_OK) {
      rc = sqlite3_bind_int64(select.stmt, 2, now);
    }
    if (rc == SQLITE_OK) {
      rc = BindText(select.stmt, 3, prefix);
    }
    int next_index = 4;
    if (rc == SQLITE_OK && !prefix.empty() && !upper.empty()) {
      rc = BindText(select.stmt, next_index++, upper);
    }
    if (rc == SQLITE_OK) {
      const std::size_t cap = EffectiveListLimit(limit);
      rc = sqlite3_bind_int(select.stmt, next_index,
                            cap > static_cast<std::size_t>(INT_MAX) ? INT_MAX
                                                                   : static_cast<int>(cap));
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    std::vector<Entry> entries;
    while (true) {
      rc = sqlite3_step(select.stmt);
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        return Error(SqlError(rc));
      }
      Entry entry;
      entry.key = ColumnText(select.stmt, 0);
      entry.value = ColumnBlob(select.stmt, 1);
      entry.version = static_cast<std::uint64_t>(sqlite3_column_int64(select.stmt, 2));
      entry.expires_at_unix_ms = sqlite3_column_int64(select.stmt, 3);
      entries.push_back(std::move(entry));
    }
    return entries;
  }

  Result<void> Batch(std::string_view ns, const std::vector<Mutation>& mutations) override {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return Error(rc);
    }
    for (const Mutation& mutation : mutations) {
      if (const int rc = ValidateMutation(mutation); rc != 0) {
        return Error(rc);
      }
    }
    if (mutations.empty()) {
      return Result<void>{};
    }
    if (read_only_) {
      return Error(UV_EPERM);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const std::int64_t now = NowUnixMs();
    if (const int rc = ExecLocked("BEGIN IMMEDIATE;"); rc != 0) {
      return Error(rc);
    }
    auto rollback = [&](int code) -> Result<void> {
      ExecLocked("ROLLBACK;");
      return Error(code);
    };
    if (const int rc = PurgeExpiredLocked(ns, now); rc != 0) {
      return rollback(rc);
    }
    for (const Mutation& mutation : mutations) {
      if (mutation.op == Mutation::Op::kDelete) {
        StmtGuard del;
        int rc = Prepare(db_, "DELETE FROM uvpp_kv WHERE ns=? AND key=?;", &del);
        if (rc != SQLITE_OK) {
          return rollback(SqlError(rc));
        }
        rc = BindText(del.stmt, 1, ns);
        if (rc == SQLITE_OK) {
          rc = BindText(del.stmt, 2, mutation.key);
        }
        if (rc != SQLITE_OK) {
          return rollback(SqlError(rc));
        }
        rc = sqlite3_step(del.stmt);
        if (rc != SQLITE_DONE) {
          return rollback(SqlError(rc));
        }
        continue;
      }
      bool found = false;
      std::uint64_t current_version = 0;
      int rc = SelectVersionLocked(ns, mutation.key, now, &found, &current_version);
      if (rc != 0) {
        return rollback(rc);
      }
      std::uint64_t next_version = 0;
      if (mutation.op == Mutation::Op::kPut) {
        next_version = found ? current_version + 1 : 1;
      } else {
        const std::uint64_t expected_current = found ? current_version : 0;
        if (mutation.expected_version != expected_current) {
          return rollback(UV_EAGAIN);
        }
        next_version = expected_current + 1;
      }
      const std::int64_t expires = mutation.expires_at_unix_ms > 0 ? mutation.expires_at_unix_ms : 0;
      StmtGuard write;
      if (found) {
        rc = Prepare(db_,
                     "UPDATE uvpp_kv SET value=?, version=?, expires_at_ms=?, updated_at_ms=? "
                     "WHERE ns=? AND key=?;",
                     &write);
      } else {
        rc = Prepare(db_,
                     "INSERT INTO uvpp_kv(ns, key, value, version, expires_at_ms, updated_at_ms) "
                     "VALUES(?, ?, ?, ?, ?, ?);",
                     &write);
      }
      if (rc != SQLITE_OK) {
        return rollback(SqlError(rc));
      }
      if (found) {
        rc = BindBlob(write.stmt, 1, mutation.value);
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 2, static_cast<sqlite3_int64>(next_version));
        }
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 3, expires);
        }
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 4, now);
        }
        if (rc == SQLITE_OK) {
          rc = BindText(write.stmt, 5, ns);
        }
        if (rc == SQLITE_OK) {
          rc = BindText(write.stmt, 6, mutation.key);
        }
      } else {
        rc = BindText(write.stmt, 1, ns);
        if (rc == SQLITE_OK) {
          rc = BindText(write.stmt, 2, mutation.key);
        }
        if (rc == SQLITE_OK) {
          rc = BindBlob(write.stmt, 3, mutation.value);
        }
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 4, static_cast<sqlite3_int64>(next_version));
        }
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 5, expires);
        }
        if (rc == SQLITE_OK) {
          rc = sqlite3_bind_int64(write.stmt, 6, now);
        }
      }
      if (rc != SQLITE_OK) {
        return rollback(SqlError(rc));
      }
      rc = sqlite3_step(write.stmt);
      if (rc != SQLITE_DONE) {
        return rollback(SqlError(rc));
      }
    }
    if (const int rc = ExecLocked("COMMIT;"); rc != 0) {
      ExecLocked("ROLLBACK;");
      return Error(rc);
    }
    return Result<void>{};
  }

  Result<void> Flush() override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (read_only_) {
      return Result<void>{};
    }
    const int rc = sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr,
                                             nullptr);
    if (rc != SQLITE_OK && rc != SQLITE_BUSY) {
      return Error(SqlError(rc));
    }
    return Result<void>{};
  }

 private:
  SqliteStore(sqlite3* db, Backend backend, bool read_only, std::uint64_t max_value_bytes)
      : db_(db),
        backend_(backend),
        read_only_(read_only),
        max_value_bytes_(max_value_bytes) {}

  int SqlError(int rc) noexcept {
    if (IsFatalSqliteRc(rc)) {
      healthy_ = false;
    }
    return MapSqliteError(rc, backend_);
  }

  int ExecLocked(const char* sql) noexcept {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &errmsg);
    if (errmsg != nullptr) {
      sqlite3_free(errmsg);
    }
    return rc == SQLITE_OK ? 0 : SqlError(rc);
  }

  int PurgeExpiredLocked(std::string_view ns, std::int64_t now) noexcept {
    if (read_only_) {
      return 0;
    }
    StmtGuard del;
    int rc = Prepare(db_,
                     "DELETE FROM uvpp_kv WHERE ns=? AND expires_at_ms>0 AND expires_at_ms<=?;",
                     &del);
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = BindText(del.stmt, 1, ns);
    if (rc == SQLITE_OK) {
      rc = sqlite3_bind_int64(del.stmt, 2, now);
    }
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = sqlite3_step(del.stmt);
    if (rc != SQLITE_DONE) {
      return SqlError(rc);
    }
    return 0;
  }

  int SelectVersionLocked(std::string_view ns, std::string_view key, std::int64_t now,
                          bool* found, std::uint64_t* version) noexcept {
    StmtGuard select;
    int rc = Prepare(db_,
                     "SELECT version FROM uvpp_kv "
                     "WHERE ns=? AND key=? AND (expires_at_ms=0 OR expires_at_ms>?);",
                     &select);
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = BindText(select.stmt, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(select.stmt, 2, key);
    }
    if (rc == SQLITE_OK) {
      rc = sqlite3_bind_int64(select.stmt, 3, now);
    }
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = sqlite3_step(select.stmt);
    if (rc == SQLITE_ROW) {
      *found = true;
      *version = static_cast<std::uint64_t>(sqlite3_column_int64(select.stmt, 0));
      return 0;
    }
    if (rc == SQLITE_DONE) {
      *found = false;
      *version = 0;
      return 0;
    }
    return SqlError(rc);
  }

  int ValidateWriteArgs(std::string_view ns, std::string_view key, std::size_t value_size,
                        std::int64_t expires_at_unix_ms) const noexcept {
    if (const int rc = ValidateNamespace(ns); rc != 0) {
      return rc;
    }
    if (const int rc = ValidateKey(key); rc != 0) {
      return rc;
    }
    StoreOptions options;
    options.max_value_bytes = max_value_bytes_;
    if (const int rc = ValidateValue(value_size, options); rc != 0) {
      return rc;
    }
    if (value_size > static_cast<std::size_t>(INT_MAX)) {
      return UV_EMSGSIZE;
    }
    return ValidateExpiry(expires_at_unix_ms);
  }

  int ValidateMutation(const Mutation& mutation) const noexcept {
    if (const int rc = ValidateKey(mutation.key); rc != 0) {
      return rc;
    }
    if (const int rc = ValidateExpiry(mutation.expires_at_unix_ms); rc != 0) {
      return rc;
    }
    if (mutation.op == Mutation::Op::kPut || mutation.op == Mutation::Op::kCompareAndSwap) {
      StoreOptions options;
      options.max_value_bytes = max_value_bytes_;
      if (const int rc = ValidateValue(mutation.value.size(), options); rc != 0) {
        return rc;
      }
      if (mutation.value.size() > static_cast<std::size_t>(INT_MAX)) {
        return UV_EMSGSIZE;
      }
      return 0;
    }
    if (mutation.op == Mutation::Op::kDelete) {
      return 0;
    }
    return UV_EINVAL;
  }

  sqlite3* db_ = nullptr;
  Backend backend_ = Backend::kSqlite;
  bool read_only_ = false;
  std::uint64_t max_value_bytes_ = 0;
  mutable std::mutex mutex_;
  bool healthy_ = true;
};

}  // namespace

namespace detail {

Result<std::shared_ptr<MetadataStore>> OpenSqliteStore(const StoreOptions& options,
                                                       Backend backend) {
  return SqliteStore::Open(options, backend);
}

}  // namespace detail
}  // namespace store
}  // namespace uvpp

#endif  // UVPP_HAS_STORE_SQLITE || UVPP_HAS_STORE_SQLCIPHER