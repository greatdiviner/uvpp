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

#include "detail/sql_backend.h"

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

int Prepare(sql::Connection& db, std::string_view sql, sql::Statement* out) noexcept {
  return out->Prepare(db, sql);
}

int BindText(sql::Statement& stmt, int index, std::string_view text) noexcept {
  return stmt.BindText(index, text);
}

int BindBlob(sql::Statement& stmt, int index, std::span<const std::byte> value) noexcept {
  return stmt.BindBlob(index, value);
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

    sql::Connection conn;
    int rc = conn.Open(options.path, flags);
    if (rc != SQLITE_OK) {
      return Error(sql::MapError(rc));
    }

    auto fail_open = [&](int code) -> Result<std::shared_ptr<MetadataStore>> {
      conn.Close();
      return Error(code);
    };

    int busy_ms = 0;
    if (options.busy_timeout.count() > 0) {
      const auto count = options.busy_timeout.count();
      busy_ms = count > INT_MAX ? INT_MAX : static_cast<int>(count);
    }
    (void)conn.BusyTimeout(busy_ms);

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
      rc = conn.Exec(sql);
      std::fill(sql.begin(), sql.end(), '\0');
      sql.clear();
      if (rc != SQLITE_OK) {
        return fail_open(sql::MapError(rc));
      }
    }

    // Force the first page read now: this is where SQLCipher authenticates the
    // key and where a corrupt/non-database file is detected.
    {
      sql::Statement probe;
      rc = Prepare(conn, "SELECT count(*) FROM sqlite_master;", &probe);
      if (rc == SQLITE_OK) {
        rc = probe.Step();
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
          // Keep the original error code for mapping.
        } else {
          rc = SQLITE_OK;
        }
      }
      if (rc != SQLITE_OK) {
        return fail_open(sql::MapError(rc));
      }
    }

    auto exec_simple = [&](const char* sql) -> int { return conn.Exec(sql); };

    rc = exec_simple("PRAGMA foreign_keys=ON;");
    if (rc != SQLITE_OK) {
      return fail_open(sql::MapError(rc));
    }
    if (!options.read_only) {
      rc = exec_simple("PRAGMA journal_mode=WAL;");
      if (rc != SQLITE_OK) {
        return fail_open(sql::MapError(rc));
      }
      rc = exec_simple("PRAGMA synchronous=NORMAL;");
      if (rc != SQLITE_OK) {
        return fail_open(sql::MapError(rc));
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
        return fail_open(sql::MapError(rc));
      }
      sql::Statement select;
      rc = Prepare(conn, "SELECT value FROM uvpp_meta WHERE key='schema_version';", &select);
      if (rc != SQLITE_OK) {
        return fail_open(sql::MapError(rc));
      }
      int step_rc = select.Step();
      if (step_rc == SQLITE_ROW) {
        const std::string value = select.ColumnText(0);
        if (value != "1") {
          return fail_open(UV_EPROTO);
        }
      } else if (step_rc == SQLITE_DONE) {
        sql::Statement insert;
        rc = Prepare(conn, "INSERT INTO uvpp_meta(key, value) VALUES('schema_version', '1');",
                     &insert);
        if (rc == SQLITE_OK) {
          rc = insert.Step();
          if (rc == SQLITE_DONE) {
            rc = SQLITE_OK;
          }
        }
        if (rc != SQLITE_OK) {
          return fail_open(sql::MapError(rc));
        }
      } else {
        return fail_open(sql::MapError(step_rc));
      }
    } else {
      sql::Statement verify;
      rc = Prepare(conn, "SELECT value FROM uvpp_meta WHERE key='schema_version';", &verify);
      if (rc != SQLITE_OK) {
        return fail_open(rc == SQLITE_ERROR ? UV_ENOENT : sql::MapError(rc));
      }
      const int step_rc = verify.Step();
      if (step_rc == SQLITE_ROW) {
        if (verify.ColumnText(0) != "1") {
          return fail_open(UV_EPROTO);
        }
      } else if (step_rc == SQLITE_DONE) {
        return fail_open(UV_ENOENT);
      } else {
        return fail_open(sql::MapError(step_rc));
      }
    }

    return std::shared_ptr<MetadataStore>(new SqliteStore(
        std::move(conn), backend, options.read_only, options.max_value_bytes));
  }

  ~SqliteStore() override { db_.Close(); }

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
    sql::Statement select;
    int rc = Prepare(db_,
                     "SELECT value, version, expires_at_ms FROM uvpp_kv "
                     "WHERE ns=? AND key=? AND (expires_at_ms=0 OR expires_at_ms>?);",
                     &select);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(select, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(select, 2, key);
    }
    if (rc == SQLITE_OK) {
      rc = select.BindInt64(3, now);
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    const int step_rc = select.Step();
    if (step_rc == SQLITE_DONE) {
      return Error(UV_ENOENT);
    }
    if (step_rc != SQLITE_ROW) {
      return Error(SqlError(step_rc));
    }
    Entry entry;
    entry.key.assign(key.data(), key.size());
    entry.value = select.ColumnBlob(0);
    entry.version = static_cast<std::uint64_t>(select.ColumnInt64(1));
    entry.expires_at_unix_ms = select.ColumnInt64(2);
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
    sql::Statement write;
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
      rc = BindBlob(write, 1, value);
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(2, static_cast<sqlite3_int64>(next_version));
      }
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(3, expires);
      }
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(4, now);
      }
      if (rc == SQLITE_OK) {
        rc = BindText(write, 5, ns);
      }
      if (rc == SQLITE_OK) {
        rc = BindText(write, 6, key);
      }
    } else {
      rc = BindText(write, 1, ns);
      if (rc == SQLITE_OK) {
        rc = BindText(write, 2, key);
      }
      if (rc == SQLITE_OK) {
        rc = BindBlob(write, 3, value);
      }
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(4, static_cast<sqlite3_int64>(next_version));
      }
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(5, expires);
      }
      if (rc == SQLITE_OK) {
        rc = write.BindInt64(6, now);
      }
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = write.Step();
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
    sql::Statement del;
    int rc = Prepare(db_, "DELETE FROM uvpp_kv WHERE ns=? AND key=?;", &del);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(del, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(del, 2, key);
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = del.Step();
    if (rc != SQLITE_DONE) {
      return Error(SqlError(rc));
    }
    return db_.Changes() > 0;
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
    sql::Statement select;
    int rc = Prepare(db_, sql, &select);
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    rc = BindText(select, 1, ns);
    if (rc == SQLITE_OK) {
      rc = select.BindInt64(2, now);
    }
    if (rc == SQLITE_OK) {
      rc = BindText(select, 3, prefix);
    }
    int next_index = 4;
    if (rc == SQLITE_OK && !prefix.empty() && !upper.empty()) {
      rc = BindText(select, next_index++, upper);
    }
    if (rc == SQLITE_OK) {
      const std::size_t cap = EffectiveListLimit(limit);
      rc = select.BindInt(next_index, cap > static_cast<std::size_t>(INT_MAX)
                                          ? INT_MAX
                                          : static_cast<int>(cap));
    }
    if (rc != SQLITE_OK) {
      return Error(SqlError(rc));
    }
    std::vector<Entry> entries;
    while (true) {
      rc = select.Step();
      if (rc == SQLITE_DONE) {
        break;
      }
      if (rc != SQLITE_ROW) {
        return Error(SqlError(rc));
      }
      Entry entry;
      entry.key = select.ColumnText(0);
      entry.value = select.ColumnBlob(1);
      entry.version = static_cast<std::uint64_t>(select.ColumnInt64(2));
      entry.expires_at_unix_ms = select.ColumnInt64(3);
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
        sql::Statement del;
        int rc = Prepare(db_, "DELETE FROM uvpp_kv WHERE ns=? AND key=?;", &del);
        if (rc != SQLITE_OK) {
          return rollback(SqlError(rc));
        }
        rc = BindText(del, 1, ns);
        if (rc == SQLITE_OK) {
          rc = BindText(del, 2, mutation.key);
        }
        if (rc != SQLITE_OK) {
          return rollback(SqlError(rc));
        }
        rc = del.Step();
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
      sql::Statement write;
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
        rc = BindBlob(write, 1, mutation.value);
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(2, static_cast<sqlite3_int64>(next_version));
        }
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(3, expires);
        }
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(4, now);
        }
        if (rc == SQLITE_OK) {
          rc = BindText(write, 5, ns);
        }
        if (rc == SQLITE_OK) {
          rc = BindText(write, 6, mutation.key);
        }
      } else {
        rc = BindText(write, 1, ns);
        if (rc == SQLITE_OK) {
          rc = BindText(write, 2, mutation.key);
        }
        if (rc == SQLITE_OK) {
          rc = BindBlob(write, 3, mutation.value);
        }
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(4, static_cast<sqlite3_int64>(next_version));
        }
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(5, expires);
        }
        if (rc == SQLITE_OK) {
          rc = write.BindInt64(6, now);
        }
      }
      if (rc != SQLITE_OK) {
        return rollback(SqlError(rc));
      }
      rc = write.Step();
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
    const int rc = db_.WalCheckpoint({}, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
    if (rc != SQLITE_OK && rc != SQLITE_BUSY) {
      return Error(SqlError(rc));
    }
    return Result<void>{};
  }

 private:
  SqliteStore(sql::Connection&& db, Backend backend, bool read_only,
              std::uint64_t max_value_bytes)
      : db_(std::move(db)),
        backend_(backend),
        read_only_(read_only),
        max_value_bytes_(max_value_bytes) {}

  int SqlError(int rc) noexcept {
    if (sql::IsFatal(rc)) {
      healthy_ = false;
    }
    return sql::MapError(rc);
  }

  int ExecLocked(const char* sql) noexcept {
    const int rc = db_.Exec(sql);
    return rc == SQLITE_OK ? 0 : SqlError(rc);
  }

  int PurgeExpiredLocked(std::string_view ns, std::int64_t now) noexcept {
    if (read_only_) {
      return 0;
    }
    sql::Statement del;
    int rc = Prepare(db_,
                     "DELETE FROM uvpp_kv WHERE ns=? AND expires_at_ms>0 AND expires_at_ms<=?;",
                     &del);
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = BindText(del, 1, ns);
    if (rc == SQLITE_OK) {
      rc = del.BindInt64(2, now);
    }
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = del.Step();
    if (rc != SQLITE_DONE) {
      return SqlError(rc);
    }
    return 0;
  }

  int SelectVersionLocked(std::string_view ns, std::string_view key, std::int64_t now,
                          bool* found, std::uint64_t* version) noexcept {
    sql::Statement select;
    int rc = Prepare(db_,
                     "SELECT version FROM uvpp_kv "
                     "WHERE ns=? AND key=? AND (expires_at_ms=0 OR expires_at_ms>?);",
                     &select);
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = BindText(select, 1, ns);
    if (rc == SQLITE_OK) {
      rc = BindText(select, 2, key);
    }
    if (rc == SQLITE_OK) {
      rc = select.BindInt64(3, now);
    }
    if (rc != SQLITE_OK) {
      return SqlError(rc);
    }
    rc = select.Step();
    if (rc == SQLITE_ROW) {
      *found = true;
      *version = static_cast<std::uint64_t>(select.ColumnInt64(0));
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

  sql::Connection db_;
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