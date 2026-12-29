// Shared C++ wrapper over SQLite / SQLCipher — implementation.
//
// SPDX-License-Identifier: MIT

#include "detail/sql_backend.h"

#include <uvpp/core/error.h>

#include <uv.h>

#include <climits>
#include <cstring>
#include <utility>

namespace uvpp {
namespace sql {
namespace {

bool IsEncryptedBuild() noexcept {
#if defined(UVPP_STORE_BACKEND_SQLCIPHER) && UVPP_STORE_BACKEND_SQLCIPHER
  return true;
#else
  return false;
#endif
}

}  // namespace

bool Encrypted() noexcept { return IsEncryptedBuild(); }

int MapError(int rc) noexcept {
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
      return IsEncryptedBuild() ? UV_EACCES : UV_EPROTO;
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

bool IsFatal(int rc) noexcept {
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

// --- Connection -------------------------------------------------------------

Connection::~Connection() { Close(); }

Connection::Connection(Connection&& other) noexcept : db_(other.db_) { other.db_ = nullptr; }

Connection& Connection::operator=(Connection&& other) noexcept {
  if (this != &other) {
    Close();
    db_ = other.db_;
    other.db_ = nullptr;
  }
  return *this;
}

int Connection::Open(std::string_view path, int flags) {
  Close();
  if (path.size() != std::strlen(path.data()) ||
      path.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_MISUSE;
  }
  std::string owned(path);
  sqlite3* raw = nullptr;
  const int rc = sqlite3_open_v2(owned.c_str(), &raw, flags, nullptr);
  if (rc != SQLITE_OK) {
    if (raw != nullptr) {
      sqlite3_close(raw);
    }
    return rc;
  }
  db_ = raw;
  return SQLITE_OK;
}

void Connection::Close() noexcept {
  if (db_ != nullptr) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

int Connection::BusyTimeout(int ms) noexcept {
  return db_ == nullptr ? SQLITE_MISUSE : sqlite3_busy_timeout(db_, ms);
}

int Connection::Exec(std::string_view sql) noexcept {
  if (db_ == nullptr) {
    return SQLITE_MISUSE;
  }
  std::string owned(sql);
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db_, owned.c_str(), nullptr, nullptr, &errmsg);
  if (errmsg != nullptr) {
    sqlite3_free(errmsg);
  }
  return rc;
}

int Connection::Changes() const noexcept { return db_ == nullptr ? 0 : sqlite3_changes(db_); }

int Connection::WalCheckpoint(std::string_view db_name, int mode, int* log_frames,
                              int* checkpointed) noexcept {
  if (db_ == nullptr) {
    return SQLITE_MISUSE;
  }
  std::string owned(db_name);
  return sqlite3_wal_checkpoint_v2(db_, owned.empty() ? nullptr : owned.c_str(), mode, log_frames,
                                   checkpointed);
}

int Connection::ExtendedErrorCode() const noexcept {
  return db_ == nullptr ? SQLITE_OK : sqlite3_extended_errcode(db_);
}

// --- Statement --------------------------------------------------------------

Statement::~Statement() { Finalize(); }

Statement::Statement(Statement&& other) noexcept : stmt_(other.stmt_) { other.stmt_ = nullptr; }

Statement& Statement::operator=(Statement&& other) noexcept {
  if (this != &other) {
    Finalize();
    stmt_ = other.stmt_;
    other.stmt_ = nullptr;
  }
  return *this;
}

int Statement::Prepare(Connection& db, std::string_view sql) noexcept {
  Finalize();
  if (db.db_ == nullptr) {
    return SQLITE_MISUSE;
  }
  if (sql.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_TOOBIG;
  }
  sqlite3_stmt* raw = nullptr;
  const int rc = sqlite3_prepare_v2(db.db_, sql.data(), static_cast<int>(sql.size()), &raw,
                                    nullptr);
  if (rc != SQLITE_OK) {
    if (raw != nullptr) {
      sqlite3_finalize(raw);
    }
    return rc;
  }
  stmt_ = raw;
  return SQLITE_OK;
}

void Statement::Finalize() noexcept {
  if (stmt_ != nullptr) {
    sqlite3_finalize(stmt_);
    stmt_ = nullptr;
  }
}

int Statement::Reset() noexcept { return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_reset(stmt_); }

int Statement::ClearBindings() noexcept {
  return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_clear_bindings(stmt_);
}

int Statement::BindText(int index, std::string_view text) noexcept {
  if (stmt_ == nullptr) {
    return SQLITE_MISUSE;
  }
  if (text.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_TOOBIG;
  }
  return sqlite3_bind_text(stmt_, index, text.data(), static_cast<int>(text.size()),
                           SQLITE_TRANSIENT);
}

int Statement::BindBlob(int index, std::span<const std::byte> value) noexcept {
  if (stmt_ == nullptr) {
    return SQLITE_MISUSE;
  }
  if (value.size() > static_cast<std::size_t>(INT_MAX)) {
    return SQLITE_TOOBIG;
  }
  static const char kEmptyBlob = 0;
  const void* data = value.empty() ? static_cast<const void*>(&kEmptyBlob)
                                   : static_cast<const void*>(value.data());
  return sqlite3_bind_blob(stmt_, index, data, static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

int Statement::BindInt(int index, int value) noexcept {
  return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_bind_int(stmt_, index, value);
}

int Statement::BindInt64(int index, std::int64_t value) noexcept {
  return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_bind_int64(stmt_, index, value);
}

int Statement::BindNull(int index) noexcept {
  return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_bind_null(stmt_, index);
}

int Statement::Step() noexcept { return stmt_ == nullptr ? SQLITE_MISUSE : sqlite3_step(stmt_); }

std::int64_t Statement::ColumnInt64(int index) const noexcept {
  return stmt_ == nullptr ? 0 : sqlite3_column_int64(stmt_, index);
}

std::vector<std::byte> Statement::ColumnBlob(int index) const {
  if (stmt_ == nullptr) {
    return {};
  }
  const int bytes = sqlite3_column_bytes(stmt_, index);
  if (bytes <= 0) {
    return {};
  }
  const void* data = sqlite3_column_blob(stmt_, index);
  if (data == nullptr) {
    return {};
  }
  std::vector<std::byte> out(static_cast<std::size_t>(bytes));
  std::memcpy(out.data(), data, static_cast<std::size_t>(bytes));
  return out;
}

std::string Statement::ColumnText(int index) const {
  if (stmt_ == nullptr) {
    return {};
  }
  const int bytes = sqlite3_column_bytes(stmt_, index);
  if (bytes <= 0) {
    return {};
  }
  const unsigned char* text = sqlite3_column_text(stmt_, index);
  if (text == nullptr) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(text), static_cast<std::size_t>(bytes));
}

}  // namespace sql
}  // namespace uvpp