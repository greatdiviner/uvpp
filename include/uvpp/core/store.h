// uvpp - metadata storage abstraction and optional persistent store plugins.
//
// The core only defines the backend-neutral key/value metadata interface.  No
// database header is included here: memory, SQLite and SQLCipher are optional
// plugins selected at compile time and wired by `OpenStore()`.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace store {

/// Selected storage engine.
///
/// `kAuto` resolves at OpenStore() time in this order: SQLCipher (if compiled)
/// > SQLite (if compiled) > Memory (if compiled).  Asking for an engine that is
/// not compiled in returns UV_ENOTSUP from OpenStore().
enum class Backend : std::uint8_t {
  kAuto = 0,
  kMemory,
  kSqlite,
  kSqlCipher,
};

/// Limits shared by all implementations.
inline constexpr std::size_t kMaxNamespaceBytes = 128;
inline constexpr std::size_t kMaxKeyBytes = 512;
inline constexpr std::size_t kDefaultListLimit = 1024;
inline constexpr std::size_t kMaxListLimit = 4096;

struct StoreOptions {
  Backend backend = Backend::kAuto;
  /// File path for SQLite / SQLCipher.  Ignored by MemoryStore.
  std::string path;
  /// SQLCipher passphrase.  Never logged or persisted in uvpp metadata; an
  /// empty key with Backend::kSqlCipher is rejected with UV_EINVAL.
  std::string encryption_key;
  bool read_only = false;
  std::chrono::milliseconds busy_timeout{5000};
  /// Maximum size of a single value in bytes; larger Put/CAS fails with
  /// UV_EMSGSIZE.
  std::uint64_t max_value_bytes = 1ull * 1024 * 1024;
  /// MemoryStore soft quota in bytes (0 = unlimited).  Least-recently-updated
  /// entries are evicted when an operation would exceed it.
  std::uint64_t memory_limit_bytes = 0;
  bool create_if_missing = true;
};

/// One stored metadata record.
///
/// Expired records are treated as absent (`Get` returns UV_ENOENT, `List`
/// omits them) and are cleaned lazily.
struct Entry {
  std::string key;
  std::vector<std::byte> value;
  std::uint64_t version = 0;
  /// Unix epoch milliseconds; 0 means "never expires".
  std::int64_t expires_at_unix_ms = 0;
};

/// One mutation inside MetadataStore::Batch().
struct Mutation {
  enum class Op : std::uint8_t { kPut = 0, kDelete, kCompareAndSwap };
  Op op = Op::kPut;
  std::string key;
  std::vector<std::byte> value;
  /// For kCompareAndSwap: 0 means "the key must not exist"; otherwise the
  /// record's current version must equal this value.
  std::uint64_t expected_version = 0;
  std::int64_t expires_at_unix_ms = 0;
};

/// Backend-neutral metadata key/value store.
///
/// All methods return `Result<T>` and never throw.  Implementations are
/// thread-safe: calls are serialized internally.  SQLite/SQLCipher calls are
/// synchronous; run long transactions on a worker thread instead of a loop
/// thread.
///
/// Error conventions:
///   UV_ENOENT   key not found (or expired)
///   UV_EINVAL   empty/oversized namespace or key, invalid option
///   UV_EMSGSIZE value exceeds max_value_bytes (or memory quota)
///   UV_EAGAIN   CAS version mismatch or batch conflict (whole batch rolled back)
///   UV_EPERM    write attempted on a read-only store
///   UV_EPROTO   corrupt / unrecognized database format (SQLite)
///   UV_EACCES   SQLCipher authentication failure (generic, does not reveal
///               whether the key or the file was wrong)
///   UV_ENOTSUP  requested backend is not compiled in
///   UV_EBUSY / UV_ENOSPC / UV_EIO / UV_ENOMEM: mapped database/storage errors
class UVPP_API MetadataStore {
 public:
  virtual ~MetadataStore() = default;
  MetadataStore(const MetadataStore&) = delete;
  MetadataStore& operator=(const MetadataStore&) = delete;

  virtual Backend backend() const noexcept = 0;
  virtual bool healthy() const noexcept = 0;

  /// Returns UV_ENOENT on a miss; values are opaque bytes.
  virtual Result<Entry> Get(std::string_view ns, std::string_view key) = 0;

  /// Overwrites the value and returns the new monotonic version (starts at 1).
  virtual Result<std::uint64_t> Put(std::string_view ns, std::string_view key,
                                    std::span<const std::byte> value,
                                    std::int64_t expires_at_unix_ms = 0) = 0;

  /// Returns whether an active record was actually deleted; a miss is not an
  /// error (returns false).
  virtual Result<bool> Delete(std::string_view ns, std::string_view key) = 0;

  /// Prefix enumeration ordered by key ascending.  `limit == 0` selects
  /// kDefaultListLimit; values above kMaxListLimit are capped.
  virtual Result<std::vector<Entry>> List(std::string_view ns, std::string_view prefix = {},
                                          std::size_t limit = 0) = 0;

  /// Atomically applies mutations in one namespace.  Any validation error or
  /// CAS conflict (`UV_EAGAIN`) leaves the store unchanged.
  virtual Result<void> Batch(std::string_view ns, const std::vector<Mutation>& mutations) = 0;

  /// Flushes dirty state to durable storage.  MemoryStore is a no-op.
  virtual Result<void> Flush() = 0;

 protected:
  MetadataStore() = default;
};

/// Opens the selected backend.  Returns UV_ENOTSUP when no requested backend
/// was compiled in, UV_EINVAL for invalid options, or a backend-specific error
/// (e.g. UV_EACCES for a wrong SQLCipher key).
UVPP_API Result<std::shared_ptr<MetadataStore>> OpenStore(const StoreOptions& options);

}  // namespace store
}  // namespace uvpp