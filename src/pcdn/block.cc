// PCDN 节点块缓存（NB1：BlockKey / 目录布局 / version / 启动扫描 / 旧布局清理）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/block.h>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <optional>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include <uvpp/core/hash.h>
#include <uvpp/pcdn/heat.h>
#include <uvpp/pcdn/resource/layout.h>

namespace uvpp {
namespace block {

namespace {

bool IsLowerHex(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

bool EndsWith(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

int MkdirOne(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_mkdir(nullptr, &req, path.c_str(), 0755, nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

bool PathExists(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_stat(nullptr, &req, path.c_str(), nullptr);
  uv_fs_req_cleanup(&req);
  return rc == 0;
}

bool IsDirectory(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_stat(nullptr, &req, path.c_str(), nullptr);
  const bool dir = rc == 0 && ((req.statbuf.st_mode & 0170000) == 0040000);
  uv_fs_req_cleanup(&req);
  return dir;
}

int MkdirP(const std::string& path) {
  if (path.empty()) {
    return UV_EINVAL;
  }
  if (IsDirectory(path)) {
    return 0;
  }
  const std::size_t slash = path.find_last_of('/');
  if (slash != std::string::npos && slash > 0) {
    const int rc = MkdirP(path.substr(0, slash));
    if (rc != 0 && rc != UV_EEXIST) {
      return rc;
    }
  }
  const int rc = MkdirOne(path);
  if (rc == 0 || rc == UV_EEXIST) {
    return 0;
  }
  return rc;
}

int UnlinkOne(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_unlink(nullptr, &req, path.c_str(), nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

int RmdirOne(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_rmdir(nullptr, &req, path.c_str(), nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

// 递归删除（先子后父）；不存在的路径视为成功。
int RemoveTree(const std::string& path) {
  if (!PathExists(path)) {
    return 0;
  }
  if (!IsDirectory(path)) {
    const int rc = UnlinkOne(path);
    return rc == UV_ENOENT ? 0 : rc;
  }
  std::vector<std::string> names;
  uv_fs_t req{};
  const int rc = uv_fs_scandir(nullptr, &req, path.c_str(), 0, nullptr);
  if (rc >= 0) {
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&req, &entry) != UV_EOF) {
      if (entry.name != nullptr && std::strcmp(entry.name, ".") != 0 &&
          std::strcmp(entry.name, "..") != 0) {
        names.emplace_back(entry.name);
      }
    }
  }
  uv_fs_req_cleanup(&req);
  int first_error = 0;
  for (const std::string& name : names) {
    const int child_rc = RemoveTree(path + "/" + name);
    if (child_rc != 0 && child_rc != UV_ENOENT && first_error == 0) {
      first_error = child_rc;
    }
  }
  const int rm_rc = RmdirOne(path);
  if (first_error != 0) {
    return first_error;
  }
  return rm_rc == UV_ENOENT ? 0 : rm_rc;
}

bool ReadSmallText(const std::string& path, std::string& out) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return false;
  }
  char buffer[256];
  const std::size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  const bool ok = std::ferror(file) == 0;
  std::fclose(file);
  if (!ok) {
    return false;
  }
  out.assign(buffer, n);
  return true;
}

bool WriteSmallText(const std::string& path, std::string_view text) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(text.data(), 1, text.size(), file);
  const bool ok = n == text.size() && std::fflush(file) == 0;
  std::fclose(file);
  return ok;
}

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                         text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                         text[end - 1] == '\n')) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

bool IsHexBucketName(std::string_view name) noexcept {
  return name.size() == 1 && IsLowerHex(name[0]);
}

int FsyncFd(int fd) {
  uv_fs_t req{};
  const int rc = uv_fs_fsync(nullptr, &req, fd, nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

int WriteAt(int fd, const std::byte* data, std::size_t size, std::uint64_t offset) {
  uv_buf_t buf = uv_buf_init(reinterpret_cast<char*>(const_cast<std::byte*>(data)),
                             static_cast<unsigned int>(size));
  uv_fs_t req{};
  const int rc = uv_fs_write(nullptr, &req, fd, &buf, 1, static_cast<std::int64_t>(offset), nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

int ReadAt(int fd, std::byte* data, std::size_t size, std::uint64_t offset) {
  uv_buf_t buf = uv_buf_init(reinterpret_cast<char*>(data), static_cast<unsigned int>(size));
  uv_fs_t req{};
  const int rc = uv_fs_read(nullptr, &req, fd, &buf, 1, static_cast<std::int64_t>(offset), nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

int OpenFd(const std::string& path, int flags) {
  uv_fs_t req{};
  const int rc = uv_fs_open(nullptr, &req, path.c_str(), flags, 0644, nullptr);
  uv_fs_req_cleanup(&req);
  return rc;
}

void CloseFd(int fd) {
  if (fd < 0) return;
  uv_fs_t req{};
  uv_fs_close(nullptr, &req, fd, nullptr);
  uv_fs_req_cleanup(&req);
}

std::uint64_t NowMs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

struct Row {
  std::string bid;
  std::string block_sha256;  // empty = NULL
  std::uint64_t last_used_ms = 0;
  std::uint64_t uploaded_bytes = 0;
  std::uint64_t downloaded_bytes = 0;
};

struct PendingRow {
  std::string block_sha256;
  std::uint64_t last_used_ms = 0;
  std::uint64_t uploaded_bytes = 0;
  std::uint64_t downloaded_bytes = 0;
};

class MetaDb {
 public:
  MetaDb() = default;
  ~MetaDb() { Close(); }
  MetaDb(const MetaDb&) = delete;
  MetaDb& operator=(const MetaDb&) = delete;

  bool Open(const std::string& path, std::uint32_t busy_timeout_ms) {
    Close();
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
      Close();
      return false;
    }
    const std::string busy = "PRAGMA busy_timeout = " + std::to_string(busy_timeout_ms) + ";";
    if (!Exec("PRAGMA journal_mode = WAL;") || !Exec("PRAGMA synchronous = NORMAL;") ||
        !Exec(busy.c_str())) {
      Close();
      return false;
    }
    if (!Exec("CREATE TABLE IF NOT EXISTS block_meta ("
              "bid TEXT PRIMARY KEY,"
              "block_sha256 TEXT,"
              "last_used_ms INTEGER NOT NULL,"
              "uploaded_bytes INTEGER NOT NULL DEFAULT 0,"
              "downloaded_bytes INTEGER NOT NULL DEFAULT 0);") ||
        !Exec("CREATE INDEX IF NOT EXISTS idx_last_used ON block_meta(last_used_ms);")) {
      Close();
      return false;
    }
    return true;
  }

  void Close() {
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
  }

  bool ok() const noexcept { return db_ != nullptr; }

  bool Exec(const char* sql) {
    if (db_ == nullptr) return false;
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (err != nullptr) sqlite3_free(err);
    return rc == SQLITE_OK;
  }

  bool LoadAll(std::map<std::string, Row, std::less<>>& out) {
    out.clear();
    if (db_ == nullptr) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT bid, block_sha256, last_used_ms, uploaded_bytes, "
                               "downloaded_bytes FROM block_meta;", -1, &stmt, nullptr) != SQLITE_OK) {
      return false;
    }
    bool ok = true;
    while (true) {
      const int rc = sqlite3_step(stmt);
      if (rc == SQLITE_DONE) break;
      if (rc != SQLITE_ROW) { ok = false; break; }
      Row row;
      const unsigned char* bid = sqlite3_column_text(stmt, 0);
      const unsigned char* sha = sqlite3_column_text(stmt, 1);
      row.bid = bid != nullptr ? reinterpret_cast<const char*>(bid) : "";
      row.block_sha256 = sha != nullptr ? reinterpret_cast<const char*>(sha) : "";
      row.last_used_ms = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 2));
      row.uploaded_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 3));
      row.downloaded_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 4));
      out[row.bid] = std::move(row);
    }
    sqlite3_finalize(stmt);
    return ok;
  }

  bool InsertRow(const Row& row) {
    if (db_ == nullptr) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT INTO block_meta (bid, block_sha256, last_used_ms, "
                              "uploaded_bytes, downloaded_bytes) VALUES (?, ?, ?, ?, ?);",
                           -1, &stmt, nullptr) != SQLITE_OK) {
      return false;
    }
    sqlite3_bind_text(stmt, 1, row.bid.c_str(), -1, SQLITE_TRANSIENT);
    if (row.block_sha256.empty()) {
      sqlite3_bind_null(stmt, 2);
    } else {
      sqlite3_bind_text(stmt, 2, row.block_sha256.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(row.last_used_ms));
    sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(row.uploaded_bytes));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(row.downloaded_bytes));
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
  }

  bool BeginTxn() { return Exec("BEGIN IMMEDIATE;"); }
  bool CommitTxn() { return Exec("COMMIT;"); }
  void RollbackTxn() { (void)Exec("ROLLBACK;"); }

  bool DeleteRow(std::string_view bid) {
    if (db_ == nullptr) return false;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM block_meta WHERE bid = ?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
      return false;
    }
    sqlite3_bind_text(stmt, 1, bid.data(), static_cast<int>(bid.size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
  }

  bool UpsertBatch(const std::map<std::string, PendingRow, std::less<>>& batch) {
    if (db_ == nullptr) return false;
    if (!Exec("BEGIN IMMEDIATE;")) return false;
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "INSERT INTO block_meta (bid, block_sha256, last_used_ms, uploaded_bytes, downloaded_bytes) "
        "VALUES (?, ?, ?, ?, ?) "
        "ON CONFLICT(bid) DO UPDATE SET "
        "block_sha256 = COALESCE(block_meta.block_sha256, excluded.block_sha256),"
        "last_used_ms = MAX(block_meta.last_used_ms, excluded.last_used_ms),"
        "uploaded_bytes = block_meta.uploaded_bytes + excluded.uploaded_bytes,"
        "downloaded_bytes = block_meta.downloaded_bytes + excluded.downloaded_bytes;";
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) {
      Exec("ROLLBACK;");
      return false;
    }
    bool ok = true;
    for (const auto& [bid, row] : batch) {
      sqlite3_reset(stmt);
      sqlite3_clear_bindings(stmt);
      sqlite3_bind_text(stmt, 1, bid.c_str(), -1, SQLITE_TRANSIENT);
      if (row.block_sha256.empty()) {
        sqlite3_bind_null(stmt, 2);
      } else {
        sqlite3_bind_text(stmt, 2, row.block_sha256.c_str(), -1, SQLITE_TRANSIENT);
      }
      sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(row.last_used_ms));
      sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(row.uploaded_bytes));
      sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(row.downloaded_bytes));
      if (sqlite3_step(stmt) != SQLITE_DONE) { ok = false; break; }
    }
    sqlite3_finalize(stmt);
    if (!ok) {
      Exec("ROLLBACK;");
      return false;
    }
    return Exec("COMMIT;");
  }

 private:
  sqlite3* db_ = nullptr;
};

}  // namespace

bool IsTmpName(std::string_view name) noexcept { return EndsWith(name, ".tmp"); }

std::string BlockKey::ToBid() const {
  for (char c : file_id_sha256_hex) {
    if (!IsLowerHex(c)) {
      return {};
    }
  }
  if (block_id > kMaxBlockId) {
    return {};
  }
  std::string out;
  out.reserve(kBidMaxLen);
  out.append(file_id_sha256_hex.data(), file_id_sha256_hex.size());
  out.push_back('.');
  out += std::to_string(block_id);
  return out;
}

Result<BlockKey> BlockKey::Parse(std::string_view bid) {
  if (IsTmpName(bid)) {
    bid.remove_suffix(4);
  }
  if (bid.size() < kBidMinLen || bid.size() > kBidMaxLen) {
    return Error(UV_EINVAL);
  }
  if (bid[64] != '.') {
    return Error(UV_EINVAL);
  }
  BlockKey key;
  for (std::size_t i = 0; i < kBidHexChars; ++i) {
    const char c = bid[i];
    if (!IsLowerHex(c)) {
      return Error(UV_EINVAL);
    }
    key.file_id_sha256_hex[i] = c;
  }
  const std::string_view digits = bid.substr(65);
  if (digits.empty() || digits.size() > 6) {
    return Error(UV_EINVAL);
  }
  if (digits.size() > 1 && digits[0] == '0') {
    return Error(UV_EINVAL);  // 拒绝前导零
  }
  std::uint32_t value = 0;
  for (char c : digits) {
    if (c < '0' || c > '9') {
      return Error(UV_EINVAL);
    }
    value = value * 10u + static_cast<std::uint32_t>(c - '0');
  }
  if (value > kMaxBlockId) {
    return Error(UV_EINVAL);
  }
  key.block_id = value;
  return key;
}

struct FailInfo {
  std::uint32_t count = 0;
  std::uint64_t until_ms = 0;
};

struct Store::Impl {
  Options options;
  Stats stats;
  std::map<std::string, std::uint64_t, std::less<>> index;  // bid -> bytes
  std::map<std::string, std::string, std::less<>> shas;      // bid -> block_sha256 hex
  std::map<std::string, Row, std::less<>> rows;              // mirror of block_meta
  std::map<std::string, PendingRow, std::less<>> pending;
  std::map<std::string, FailInfo, std::less<>> failures;     // 内存黑名单
  MetaDb meta;
  bool degraded = false;
  struct PartialFd { int fd = -1; std::uint64_t lru = 0; };
  std::map<std::string, PartialFd, std::less<>> partial_fds;
  std::map<std::string, std::uint64_t, std::less<>> partial_bytes;
  std::uint64_t lru_counter = 0;
  int flush_fail_count = 0;
  std::uint64_t last_flush_ms = 0;
  heat::Counter<std::string> heat;

  std::string BlocksDir() const { return options.root + "/blocks"; }
  std::string VersionPath() const { return options.root + "/version"; }
  std::string LogsDir() const { return options.root + "/logs"; }

  void LogLayoutReset() const {
    std::FILE* file = std::fopen((LogsDir() + "/lifecycle.log").c_str(), "ab");
    if (file != nullptr) {
      std::fputs("layout_reset\n", file);
      std::fclose(file);
    }
  }

  void ResetLayout() {
    RemoveTree(BlocksDir());
    RemoveTree(options.root + "/quarantine");
    WriteSmallText(VersionPath(), std::string(kLayoutVersion) + "\n");
    LogLayoutReset();
  }

  int InitLayout() {
    const int root_rc = MkdirP(options.root);
    if (root_rc != 0) {
      return root_rc;
    }
    if (const int rc = MkdirP(LogsDir()); rc != 0) {
      return rc;
    }
    std::string version_text;
    if (!ReadSmallText(VersionPath(), version_text)) {
      ResetLayout();
    } else {
      const std::string trimmed = Trim(version_text);
      if (trimmed.empty()) {
        ResetLayout();
      } else if (trimmed == "0" || trimmed.rfind("0 ", 0) == 0 ||
                 trimmed.rfind("0\t", 0) == 0) {
        ResetLayout();  // 旧版本 < 1：旧布局不可迁移，清空重建
      } else if (trimmed != kLayoutVersion) {
        return UV_EINVAL;  // 版本或 fanout_chars 不匹配：拒绝启动，不自动迁移
      }
    }
    if (const int rc = MkdirP(BlocksDir()); rc != 0) {
      return rc;
    }
    for (std::size_t i = 0; i < kBucketCount; ++i) {
      const char name = "0123456789abcdef"[i];
      if (const int rc = MkdirP(BlocksDir() + "/" + name); rc != 0) {
        return rc;
      }
    }
    return 0;
  }

  void DiscardTmpAndScan() {
    const std::string blocks = BlocksDir();
    std::vector<std::string> top;
    {
      uv_fs_t req{};
      if (uv_fs_scandir(nullptr, &req, blocks.c_str(), 0, nullptr) >= 0) {
        uv_dirent_t entry;
        while (uv_fs_scandir_next(&req, &entry) != UV_EOF) {
          if (entry.name != nullptr && std::strcmp(entry.name, ".") != 0 &&
              std::strcmp(entry.name, "..") != 0) {
            top.emplace_back(entry.name);
          }
        }
      }
      uv_fs_req_cleanup(&req);
    }
    for (const std::string& bucket : top) {
      const std::string bucket_path = blocks + "/" + bucket;
      if (!IsHexBucketName(bucket) || !IsDirectory(bucket_path)) {
        RemoveTree(bucket_path);  // 非 16 桶目录（含旧布局）不保留
        continue;
      }
      std::vector<std::string> entries;
      {
        uv_fs_t req{};
        if (uv_fs_scandir(nullptr, &req, bucket_path.c_str(), 0, nullptr) >= 0) {
          uv_dirent_t entry;
          while (uv_fs_scandir_next(&req, &entry) != UV_EOF) {
            if (entry.name != nullptr && std::strcmp(entry.name, ".") != 0 &&
                std::strcmp(entry.name, "..") != 0) {
              entries.emplace_back(entry.name);
            }
          }
        }
        uv_fs_req_cleanup(&req);
      }
      for (const std::string& name : entries) {
        const std::string full = bucket_path + "/" + name;
        if (IsDirectory(full)) {
          RemoveTree(full);
          continue;
        }
        if (IsTmpName(name)) {
          if (UnlinkOne(full) == 0) {
            ++stats.partial_discarded;
          } else {
            ++stats.io_errors;
          }
          continue;
        }
        const Result<BlockKey> parsed = BlockKey::Parse(name);
        if (!parsed) {
          UnlinkOne(full);
          continue;
        }
        if (parsed.value().file_id_sha256_hex[0] != bucket[0]) {
          if (UnlinkOne(full) == 0) {
            ++stats.misplaced;
          } else {
            ++stats.io_errors;
          }
          continue;
        }
        uv_fs_t stat_req{};
        const int rc = uv_fs_stat(nullptr, &stat_req, full.c_str(), nullptr);
        const std::uint64_t bytes =
            rc == 0 ? static_cast<std::uint64_t>(stat_req.statbuf.st_size) : 0;
        uv_fs_req_cleanup(&stat_req);
        if (rc != 0) {
          ++stats.io_errors;
          continue;
        }
        if (bytes % pcdn::resource::kPieceSize != 0) {
          UnlinkOne(full);
          continue;
        }
        index[name] = bytes;
      }
    }
  }

  void AppendLifecycle(const char* line) const {
    std::FILE* file = std::fopen((LogsDir() + "/lifecycle.log").c_str(), "ab");
    if (file != nullptr) {
      std::fputs(line, file);
      std::fputc('\n', file);
      std::fclose(file);
    }
  }

  void AppendVerifyLog(const std::string& bid, const char* reason,
                       std::string_view expected, std::string_view observed,
                       std::uint64_t length) const {
    std::FILE* file = std::fopen((LogsDir() + "/verify.log").c_str(), "ab");
    if (file != nullptr) {
      std::fprintf(file, "%s %s %.*s %.*s %llu %llu\n", bid.c_str(), reason,
                   static_cast<int>(expected.size()), expected.data(),
                   static_cast<int>(observed.size()), observed.data(),
                   static_cast<unsigned long long>(length),
                   static_cast<unsigned long long>(NowMs()));
      std::fclose(file);
    }
  }

  std::string BucketOf(std::string_view bid) const {
    return BlocksDir() + "/" + std::string(1, bid[0]);
  }
  std::string FinalPath(std::string_view bid) const { return BucketOf(bid) + "/" + std::string(bid); }
  std::string TmpPath(std::string_view bid) const { return FinalPath(bid) + ".tmp"; }

  void ClosePartial(const std::string& bid) {
    auto it = partial_fds.find(bid);
    if (it != partial_fds.end()) {
      CloseFd(it->second.fd);
      partial_fds.erase(it);
    }
  }

  void EvictPartialFdIfNeeded() {
    const std::size_t cap = options.max_partial_blocks == 0 ? 1 : options.max_partial_blocks;
    while (partial_fds.size() >= cap) {
      auto victim = partial_fds.end();
      for (auto it = partial_fds.begin(); it != partial_fds.end(); ++it) {
        if (victim == partial_fds.end() || it->second.lru < victim->second.lru) victim = it;
      }
      if (victim == partial_fds.end()) break;
      CloseFd(victim->second.fd);
      partial_fds.erase(victim);
    }
  }

  int PartialFdFor(const std::string& bid, bool create) {
    auto it = partial_fds.find(bid);
    if (it != partial_fds.end()) {
      it->second.lru = ++lru_counter;
      return it->second.fd;
    }
    const std::string path = TmpPath(bid);
    const int flags = create ? (O_RDWR | O_CREAT) : O_RDWR;
    const int fd = OpenFd(path, flags);
    if (fd < 0) return fd;
    EvictPartialFdIfNeeded();
    partial_fds[bid] = PartialFd{fd, ++lru_counter};
    return fd;
  }

  std::uint64_t LastUsedOf(const std::string& bid) const {
    const auto it = rows.find(bid);
    return it != rows.end() ? it->second.last_used_ms : 0;
  }

  void RemoveMetaRowNow(const std::string& bid) {
    rows.erase(bid);
    pending.erase(bid);
    if (!degraded && meta.ok()) meta.DeleteRow(bid);
  }

  void EvictIfNeeded() {
    while (true) {
      std::uint64_t total_bytes = 0;
      for (const auto& [bid, len] : index) {
        (void)bid;
        total_bytes += len;
      }
      const bool over_blocks = options.max_blocks != 0 && index.size() > options.max_blocks;
      const bool over_bytes = options.max_bytes != 0 && total_bytes > options.max_bytes;
      if (!over_blocks && !over_bytes) break;
      auto victim = index.end();
      std::uint64_t victim_used = 0;
      for (auto it = index.begin(); it != index.end(); ++it) {
        const std::uint64_t used = LastUsedOf(it->first);
        if (victim == index.end() || used < victim_used) {
          victim = it;
          victim_used = used;
        }
      }
      if (victim == index.end()) break;
      const std::string bid = victim->first;
      const std::uint64_t len = victim->second;
      // 淘汰一步一个事务：删行与 unlink 成组；unlink 非 ENOENT 失败则回滚删行。
      const bool use_txn = !degraded && meta.ok() && meta.BeginTxn();
      if (use_txn && !meta.DeleteRow(bid)) {
        meta.RollbackTxn();
        ++stats.io_errors;
        break;
      }
      const int rc = UnlinkOne(FinalPath(bid));
      if (rc != 0 && rc != UV_ENOENT) {
        if (use_txn) meta.RollbackTxn();
        ++stats.io_errors;
        break;
      }
      if (use_txn && !meta.CommitTxn()) {
        meta.RollbackTxn();
        ++stats.io_errors;
        break;
      }
      index.erase(victim);
      shas.erase(bid);
      rows.erase(bid);
      pending.erase(bid);
      if (!use_txn && !degraded && meta.ok()) meta.DeleteRow(bid);
      ++stats.evictions;
      stats.evicted_bytes += len;
    }
  }

  void OpenMetaAndReconcile() {
    degraded = false;
    if (!meta.Open(options.root + "/meta.db", options.sqlite_busy_timeout_ms)) {
      degraded = true;
      stats.meta_degraded = true;
      AppendLifecycle("heat_db_unavailable");
      return;
    }
    if (!meta.LoadAll(rows)) {
      meta.Close();
      rows.clear();
      degraded = true;
      stats.meta_degraded = true;
      AppendLifecycle("heat_db_unavailable");
      return;
    }
    // 表有盘无 → 删行。
    for (auto it = rows.begin(); it != rows.end();) {
      if (index.find(it->first) == index.end()) {
        meta.DeleteRow(it->first);
        it = rows.erase(it);
      } else {
        ++it;
      }
    }
    // 盘有表无 → 插入 NULL 摘要行；两边都有 → 保留 last_used_ms 与摘要。
    const std::uint64_t now = NowMs();
    for (const auto& [bid, bytes] : index) {
      (void)bytes;
      auto it = rows.find(bid);
      if (it == rows.end()) {
        Row row;
        row.bid = bid;
        row.last_used_ms = now;
        if (meta.InsertRow(row)) {
          rows.emplace(bid, row);
        }
      } else if (!it->second.block_sha256.empty()) {
        shas[bid] = it->second.block_sha256;
      }
    }
  }

  bool Blacklisted(const std::string& bid, std::uint64_t now) const {
    const auto it = failures.find(bid);
    return it != failures.end() && it->second.until_ms > now;
  }

  void MaybeFlushByTime(std::uint64_t now) {
    if (pending.empty()) { last_flush_ms = now; return; }
    if (options.flush_interval_ms == 0) return;
    if (last_flush_ms == 0) { last_flush_ms = now; return; }
    if (now - last_flush_ms >= options.flush_interval_ms) {
      if (FlushPending()) last_flush_ms = now;
    }
  }

  bool FlushPending() {
    if (pending.empty() || degraded || !meta.ok()) {
      if (pending.empty()) return true;
      return false;
    }
    std::map<std::string, PendingRow, std::less<>> batch;
    batch.swap(pending);
    bool inject_fail = false;
    if (const char* flag = std::getenv("UVPP_NODE_CACHE_FAIL_FLUSH")) {
      inject_fail = flag[0] != '\0' && flag[0] != '0';
    }
    if (inject_fail || !meta.UpsertBatch(batch)) {
      // 失败整批并回，不丢计数。
      for (auto& [bid, row] : batch) {
        auto& dst = pending[bid];
        dst.block_sha256 = dst.block_sha256.empty() ? row.block_sha256 : dst.block_sha256;
        dst.last_used_ms = std::max(dst.last_used_ms, row.last_used_ms);
        dst.uploaded_bytes += row.uploaded_bytes;
        dst.downloaded_bytes += row.downloaded_bytes;
      }
      ++flush_fail_count;
      if (flush_fail_count >= 3) {
        degraded = true;
        stats.meta_degraded = true;
      }
      return false;
    }
    flush_fail_count = 0;
    for (const auto& [bid, row] : batch) {
      auto& dst = rows[bid];
      dst.bid = bid;
      if (dst.block_sha256.empty()) dst.block_sha256 = row.block_sha256;
      dst.last_used_ms = std::max(dst.last_used_ms, row.last_used_ms);
      dst.uploaded_bytes += row.uploaded_bytes;
      dst.downloaded_bytes += row.downloaded_bytes;
    }
    return true;
  }
};

Result<std::unique_ptr<Store>> Store::Open(Options options) {
  if (options.root.empty() || options.root.size() > kRootMaxLen) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->options = std::move(options);
  if (const int rc = impl->InitLayout(); rc != 0) {
    return Error(rc);
  }
  impl->DiscardTmpAndScan();
  impl->OpenMetaAndReconcile();
  impl->EvictIfNeeded();
  return std::unique_ptr<Store>(new Store(std::move(impl)));
}

Store::Store(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Store::~Store() {
  if (impl_ != nullptr) {
    impl_->FlushPending();
  }
}

const Options& Store::options() const noexcept { return impl_->options; }
const Stats& Store::stats() const noexcept { return impl_->stats; }
void Store::ResetStats() noexcept { impl_->stats = Stats{}; }

std::size_t Store::size() const noexcept { return impl_->index.size(); }

std::uint64_t Store::bytes() const noexcept {
  std::uint64_t total = 0;
  for (const auto& [bid, len] : impl_->index) {
    (void)bid;
    total += len;
  }
  return total;
}

Result<Info> Store::Get(std::string_view bid) const {
  if (IsTmpName(bid)) {
    return Error(UV_EINVAL);
  }
  const Result<BlockKey> parsed = BlockKey::Parse(bid);
  if (!parsed) {
    return Error(UV_EINVAL);
  }
  if (impl_->Blacklisted(std::string(bid), NowMs())) {
    return Error(UV_ENOENT);
  }
  const auto it = impl_->index.find(bid);
  if (it == impl_->index.end()) {
    return Error(UV_ENOENT);
  }
  Info info;
  info.bid = std::string(bid);
  info.bytes = it->second;
  const auto sha = impl_->shas.find(std::string(bid));
  if (sha != impl_->shas.end()) info.block_sha256 = sha->second;
  return info;
}

bool Store::Exists(std::string_view bid) const noexcept {
  if (IsTmpName(bid)) {
    return false;
  }
  return impl_->index.find(bid) != impl_->index.end();
}

std::vector<Info> Store::List() const {
  std::vector<Info> out;
  out.reserve(impl_->index.size());
  for (const auto& [bid, len] : impl_->index) {
    Info info;
    info.bid = bid;
    info.bytes = len;
    const auto sha = impl_->shas.find(bid);
    if (sha != impl_->shas.end()) info.block_sha256 = sha->second;
    out.push_back(std::move(info));
  }
  return out;
}

Result<void> Store::PutPiece(const BlockKey& key, Index index, std::span<const std::byte> data) {
  const std::string bid = key.ToBid();
  if (bid.empty() || index >= pcdn::resource::kPiecesPerBlock || data.empty() ||
      data.size() > pcdn::resource::kPieceSize) {
    return Error(UV_EINVAL);
  }
  if (impl_->index.find(bid) != impl_->index.end()) return Error(UV_EEXIST);
  // 部署中块数准入：超过 `max_partial_blocks` 的新块直接背压（UV_EAGAIN），
  // 由调用方等已有块 Seal 后再来；不在半写块之间来回换出，避免把 .tmp 写花。
  const std::size_t partial_cap =
      impl_->options.max_partial_blocks == 0 ? 1 : impl_->options.max_partial_blocks;
  if (impl_->partial_bytes.find(bid) == impl_->partial_bytes.end() &&
      impl_->partial_bytes.size() >= partial_cap) {
    ++impl_->stats.partial_rejected;
    return Error(UV_EAGAIN);
  }
  const int fd = impl_->PartialFdFor(bid, true);
  if (fd < 0) {
    ++impl_->stats.io_errors;
    return Error(fd);
  }
  const std::uint64_t offset = static_cast<std::uint64_t>(index) * pcdn::resource::kPieceSize;
  const int rc = WriteAt(fd, data.data(), data.size(), offset);
  if (rc < 0 || static_cast<std::size_t>(rc) != data.size()) {
    ++impl_->stats.io_errors;
    return Error(rc < 0 ? rc : UV_EIO);
  }
  auto& bytes = impl_->partial_bytes[bid];
  bytes = std::max(bytes, offset + data.size());
  return Result<void>();
}

Result<void> Store::Seal(const BlockKey& key, std::span<const std::byte> expected_block_sha256) {
  const std::string bid = key.ToBid();
  if (bid.empty()) return Error(UV_EINVAL);
  if (impl_->index.find(bid) != impl_->index.end()) return Error(UV_EEXIST);
  if (impl_->Blacklisted(bid, NowMs())) return Error(UV_ENOENT);
  const std::string tmp = impl_->TmpPath(bid);
  if (!PathExists(tmp)) return Error(UV_ENOENT);
  // 流式 SHA-256。
  auto hasher = hash::Create(hash::Algorithm::kSha256);
  if (!hasher) return Error(UV_ENOTSUP);
  std::uint64_t length = 0;
  {
    std::FILE* file = std::fopen(tmp.c_str(), "rb");
    if (file == nullptr) return Error(UV_ENOENT);
    std::vector<std::byte> buffer(64 * 1024);
    while (true) {
      const std::size_t n = std::fread(buffer.data(), 1, buffer.size(), file);
      if (n == 0) break;
      length += n;
      if (!(*hasher)->Update(std::span<const std::byte>(buffer.data(), n))) {
        std::fclose(file);
        return Error(UV_EIO);
      }
    }
    std::fclose(file);
  }
  auto hex = (*hasher)->FinishHex();
  if (!hex) return Error(hex.error());
  const std::string observed = hex.value();
  if (!expected_block_sha256.empty()) {
    std::string expected;
    if (expected_block_sha256.size() == 32) {
      expected = hash::ToHex(expected_block_sha256);
    } else {
      expected.assign(reinterpret_cast<const char*>(expected_block_sha256.data()),
                      expected_block_sha256.size());
    }
    if (expected != observed) {
      impl_->ClosePartial(bid);
      impl_->partial_bytes.erase(bid);
      UnlinkOne(tmp);
      ++impl_->stats.failures;
      FailInfo& fi = impl_->failures[bid];
      ++fi.count;
      const std::uint64_t now = NowMs();
      if (impl_->options.fail_threshold != 0 && fi.count >= impl_->options.fail_threshold) {
        fi.until_ms = now + static_cast<std::uint64_t>(impl_->options.fail_ttl_sec) * 1000ull;
      }
      impl_->AppendVerifyLog(bid, "sha256_mismatch", expected, observed, length);
      return Error(UV_EIO);
    }
  }
  if (length == 0 || length % pcdn::resource::kPieceSize != 0) {
    impl_->ClosePartial(bid);
    impl_->partial_bytes.erase(bid);
    UnlinkOne(tmp);
    return Error(UV_EINVAL);
  }
  // 第一次 fsync：文件内容落盘；没有打开的 fd 时临时打开。
  int fd = -1;
  auto pfd = impl_->partial_fds.find(bid);
  if (pfd != impl_->partial_fds.end()) {
    fd = pfd->second.fd;
  } else {
    fd = OpenFd(tmp, O_RDWR);
    if (fd < 0) return Error(fd);
  }
  if (FsyncFd(fd) != 0) {
    if (pfd == impl_->partial_fds.end()) CloseFd(fd);
    ++impl_->stats.io_errors;
    return Error(UV_EIO);
  }
  ++impl_->stats.fsyncs;
  if (pfd != impl_->partial_fds.end()) {
    impl_->ClosePartial(bid);
  } else {
    CloseFd(fd);
  }
  // rename 到最终名。
  uv_fs_t rename_req{};
  const int rename_rc = uv_fs_rename(nullptr, &rename_req, tmp.c_str(),
                                     impl_->FinalPath(bid).c_str(), nullptr);
  uv_fs_req_cleanup(&rename_req);
  if (rename_rc != 0) {
    ++impl_->stats.io_errors;
    return Error(rename_rc);
  }
  // 第二次 fsync：目录项落盘。
  int dir_flags = 0;
#ifdef O_DIRECTORY
  dir_flags |= O_DIRECTORY;
#endif
  const int dfd = OpenFd(impl_->BucketOf(bid), dir_flags);
  if (dfd >= 0) {
    if (FsyncFd(dfd) == 0) ++impl_->stats.fsyncs;
    CloseFd(dfd);
  }
  impl_->partial_bytes.erase(bid);
  // 同步 INSERT 五列：摘要用计算值，downloaded_bytes = block_length，last_used_ms = now。
  const std::uint64_t now = NowMs();
  Row row;
  row.bid = bid;
  row.block_sha256 = observed;
  row.last_used_ms = now;
  row.uploaded_bytes = 0;
  row.downloaded_bytes = length;
  if (!impl_->degraded && impl_->meta.ok()) {
    if (!impl_->meta.InsertRow(row)) {
      ++impl_->stats.io_errors;
      // 盘上块已可见；启动对账会补 NULL 摘要行。
    }
  }
  impl_->index[bid] = length;
  impl_->shas[bid] = observed;
  impl_->rows[bid] = row;
  impl_->failures.erase(bid);
  return Result<void>();
}
Result<void> Store::Verify(const BlockKey& key, std::span<const std::uint64_t> expected_piece_xxh64) {
  const std::string bid = key.ToBid();
  if (bid.empty()) return Error(UV_EINVAL);
  if (!Exists(bid)) return Error(UV_ENOENT);
  const std::uint64_t now = NowMs();
  if (impl_->Blacklisted(bid, now)) return Error(UV_ENOENT);
  const std::string path = impl_->BlocksDir() + "/" + bid[0] + "/" + bid;
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    impl_->index.erase(bid);
    ++impl_->stats.io_errors;
    return Error(UV_ENOENT);
  }
  auto hasher = hash::Create(hash::Algorithm::kSha256);
  if (!hasher) {
    std::fclose(file);
    return Error(UV_ENOTSUP);
  }
  std::vector<std::byte> buffer(pcdn::resource::kPieceSize);
  std::vector<std::uint64_t> piece_hashes;
  if (!expected_piece_xxh64.empty()) {
    piece_hashes.reserve((expected_piece_xxh64.size() + 1));
  }
  std::uint64_t length = 0;
  bool read_ok = true;
  while (true) {
    const std::size_t n = std::fread(buffer.data(), 1, buffer.size(), file);
    if (n == 0) {
      if (std::ferror(file) != 0) read_ok = false;
      break;
    }
    length += n;
    if (!(*hasher)->Update(std::span<const std::byte>(buffer.data(), n))) {
      read_ok = false;
      break;
    }
    // 片级 piece_xxh64 现算：不落盘、不上线。调用方给了期望片哈希时才留存做诊断比对。
    if (!expected_piece_xxh64.empty()) {
      auto sum = hash::Xxh64Sum(std::span<const std::byte>(buffer.data(), n));
      if (!sum) {
        read_ok = false;
        break;
      }
      piece_hashes.push_back(sum.value());
    }
  }
  std::fclose(file);
  if (!read_ok) {
    ++impl_->stats.io_errors;
    return Error(UV_EIO);
  }
  auto hex = (*hasher)->FinishHex();
  if (!hex) return Error(hex.error());
  const std::string observed = hex.value();
  const auto known = impl_->shas.find(bid);
  if (known == impl_->shas.end() || known->second.empty()) {
    // 扫描补行：首次读取重算摘要并回填。
    impl_->shas[bid] = observed;
    impl_->rows[bid].bid = bid;
    impl_->rows[bid].block_sha256 = observed;
    auto& p = impl_->pending[bid];
    p.block_sha256 = observed;
    p.last_used_ms = std::max(p.last_used_ms, now);
    return Result<void>();
  }
  if (known->second != observed) {
    const std::string expected = known->second;
    UnlinkOne(path);
    impl_->index.erase(bid);
    impl_->shas.erase(bid);
    impl_->rows.erase(bid);
    impl_->pending.erase(bid);
    if (impl_->meta.ok() && !impl_->degraded) impl_->meta.DeleteRow(bid);
    ++impl_->stats.failures;
    FailInfo& fi = impl_->failures[bid];
    ++fi.count;
    if (impl_->options.fail_threshold != 0 && fi.count >= impl_->options.fail_threshold) {
      fi.until_ms = now + static_cast<std::uint64_t>(impl_->options.fail_ttl_sec) * 1000ull;
    }
    impl_->AppendVerifyLog(bid, "sha256_mismatch", expected, observed, length);
    return Error(UV_EIO);
  }
  // 块级 SHA 一致后再做片级诊断比对：片哈希不是权威（权威是 block_sha256），
  // 所以只记日志 + 计数，不删文件、不进黑名单。
  if (!expected_piece_xxh64.empty()) {
    if (expected_piece_xxh64.size() != piece_hashes.size()) {
      return Error(UV_EINVAL);
    }
    for (std::size_t i = 0; i < piece_hashes.size(); ++i) {
      if (piece_hashes[i] == expected_piece_xxh64[i]) continue;
      ++impl_->stats.piece_mismatches;
      char expected_hex[17] = {};
      char observed_hex[17] = {};
      std::snprintf(expected_hex, sizeof(expected_hex), "%016llx",
                    static_cast<unsigned long long>(expected_piece_xxh64[i]));
      std::snprintf(observed_hex, sizeof(observed_hex), "%016llx",
                    static_cast<unsigned long long>(piece_hashes[i]));
      const std::string reason = "piece_xxh64_mismatch:" + std::to_string(i);
      impl_->AppendVerifyLog(bid, reason.c_str(), expected_hex, observed_hex, length);
      return Error(UV_EIO);
    }
  }
  impl_->failures.erase(bid);
  return Result<void>();
}
Result<std::vector<std::byte>> Store::Read(const BlockKey& key, Index index) const {
  const std::string bid = key.ToBid();
  if (bid.empty()) return Error(UV_EINVAL);
  const std::uint64_t now = NowMs();
  if (impl_->Blacklisted(bid, now)) return Error(UV_ENOENT);
  const auto it = impl_->index.find(bid);
  if (it == impl_->index.end()) return Error(UV_ENOENT);
  if (index >= pcdn::resource::kPiecesPerBlock) return Error(UV_EINVAL);
  const std::uint64_t offset = static_cast<std::uint64_t>(index) * pcdn::resource::kPieceSize;
  if (offset >= it->second) return Error(UV_ENOENT);
  const std::size_t want = static_cast<std::size_t>(
      std::min<std::uint64_t>(pcdn::resource::kPieceSize, it->second - offset));
  const std::string path = impl_->FinalPath(bid);
  const int fd = OpenFd(path, O_RDONLY);
  auto* self = const_cast<Store*>(this);
  if (fd < 0) {
    // open 失败视为未命中，从索引摘掉。
    self->impl_->index.erase(bid);
    return Error(UV_ENOENT);
  }
  std::vector<std::byte> out(want);
  const int rc = ReadAt(fd, out.data(), out.size(), offset);
  CloseFd(fd);
  if (rc < 0) {
    ++self->impl_->stats.io_errors;
    return Error(rc);
  }
  out.resize(static_cast<std::size_t>(rc));
  (void)hash::Xxh64Sum(out);  // piece_xxh64 现算（不落盘）
  impl_->heat.Record(bid, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count()), out.size());
  auto& pending = self->impl_->pending[bid];
  pending.last_used_ms = std::max(pending.last_used_ms, now);
  pending.uploaded_bytes += out.size();
  self->impl_->MaybeFlushByTime(now);
  return out;
}
Result<void> Store::Erase(const BlockKey& key) {
  const std::string bid = key.ToBid();
  if (bid.empty()) return Error(UV_EINVAL);
  const auto it = impl_->index.find(bid);
  if (it == impl_->index.end()) return Error(UV_ENOENT);
  impl_->ClosePartial(bid);
  impl_->partial_bytes.erase(bid);
  const int rc = UnlinkOne(impl_->FinalPath(bid));
  if (rc != 0 && rc != UV_ENOENT) {
    ++impl_->stats.io_errors;
    return Error(rc);
  }
  impl_->index.erase(it);
  impl_->shas.erase(bid);
  impl_->RemoveMetaRowNow(bid);
  ++impl_->stats.erases;
  return Result<void>();
}

void Store::Touch(const BlockKey& key) noexcept {
  const std::string bid = key.ToBid();
  if (bid.empty() || !Exists(bid)) return;
  const std::uint64_t now = NowMs();
  auto& p = impl_->pending[bid];
  p.last_used_ms = std::max(p.last_used_ms, now);
  impl_->MaybeFlushByTime(now);
}

Result<void> Store::Flush() {
  if (impl_->pending.empty()) return Result<void>();
  if (!impl_->FlushPending()) return Error(UV_EIO);
  return Result<void>();
}

}  // namespace block
}  // namespace uvpp
