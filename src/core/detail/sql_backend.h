// Shared C++ wrapper over SQLite / SQLCipher.
//
// uvpp ships one SQL engine, chosen at configure time: plain SQLite
// (third_party/sqlite3, UVPP_PLUGIN_STORE_SQLITE=ON) or SQLCipher
// (third_party/sqlcipher, UVPP_PLUGIN_STORE_SQLCIPHER=ON).  Both expose the
// exact same `sqlite3_*` C API, so every caller in uvpp (the MetadataStore
// plugin and the PCDN block cache) goes through the RAII classes below instead
// of touching the C API directly.  The only differences are compile-time:
//
//   * which amalgamation is compiled in and which headers are on the include
//     path (CMake picks exactly one);
//   * SQLCIPHER builds need SQLITE_HAS_CODEC and link OpenSSL::Crypto;
//   * error mapping treats SQLITE_NOTADB as "wrong key" (UV_EACCES) only in
//     SQLCipher builds, where it is how a bad passphrase shows up.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/result.h>

#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace sql {

/// True when uvpp was built with the SQLCipher amalgamation.
bool Encrypted() noexcept;

/// Maps a raw sqlite3 result code to a uv error number (0 for SQLITE_OK).
/// SQLITE_NOTADB becomes UV_EACCES in SQLCipher builds, UV_EPROTO in SQLite
/// builds.
int MapError(int rc) noexcept;

/// True for errors that leave the database unusable (corruption, I/O, OOM).
bool IsFatal(int rc) noexcept;

/// Owning handle to one sqlite3 connection.  Move-only.
class Connection {
 public:
  Connection() = default;
  ~Connection();
  Connection(Connection&& other) noexcept;
  Connection& operator=(Connection&& other) noexcept;
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  /// Opens `path` with SQLITE_OPEN_* flags.  Returns the raw sqlite3 rc; on
  /// failure the handle is left closed.
  int Open(std::string_view path, int flags);
  void Close() noexcept;
  bool open() const noexcept { return db_ != nullptr; }

  int BusyTimeout(int ms) noexcept;
  /// Runs one or more statements and discards any rows.
  int Exec(std::string_view sql) noexcept;
  /// Row count changed by the most recent INSERT/UPDATE/DELETE.
  int Changes() const noexcept;
  /// WAL checkpoint; `log_frames` / `checkpointed` may be null.
  int WalCheckpoint(std::string_view db_name, int mode, int* log_frames, int* checkpointed) noexcept;
  /// Extended result code of the last failed operation (diagnostics only).
  int ExtendedErrorCode() const noexcept;

 private:
  friend class Statement;
  sqlite3* db_ = nullptr;
};

/// Owning handle to one prepared statement.  Move-only; finalizes on
/// destruction.  Methods return raw sqlite3 result codes so callers can keep
/// their error handling exact.
class Statement {
 public:
  Statement() = default;
  ~Statement();
  Statement(Statement&& other) noexcept;
  Statement& operator=(Statement&& other) noexcept;
  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  int Prepare(Connection& db, std::string_view sql) noexcept;
  void Finalize() noexcept;
  bool valid() const noexcept { return stmt_ != nullptr; }

  int Reset() noexcept;
  int ClearBindings() noexcept;

  int BindText(int index, std::string_view text) noexcept;
  int BindBlob(int index, std::span<const std::byte> value) noexcept;
  int BindInt(int index, int value) noexcept;
  int BindInt64(int index, std::int64_t value) noexcept;
  int BindNull(int index) noexcept;

  /// SQLITE_ROW, SQLITE_DONE or an error code.
  int Step() noexcept;

  std::int64_t ColumnInt64(int index) const noexcept;
  std::vector<std::byte> ColumnBlob(int index) const;
  std::string ColumnText(int index) const;

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

}  // namespace sql
}  // namespace uvpp