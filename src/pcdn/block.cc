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

  bool FlushPending() {
    if (pending.empty() || degraded || !meta.ok()) {
      if (pending.empty()) return true;
      return false;
    }
    std::map<std::string, PendingRow, std::less<>> batch;
    batch.swap(pending);
    if (!meta.UpsertBatch(batch)) {
      // 失败整批并回，不丢计数。
      for (auto& [bid, row] : batch) {
        auto& dst = pending[bid];
        dst.block_sha256 = dst.block_sha256.empty() ? row.block_sha256 : dst.block_sha256;
        dst.last_used_ms = std::max(dst.last_used_ms, row.last_used_ms);
        dst.uploaded_bytes += row.uploaded_bytes;
        dst.downloaded_bytes += row.downloaded_bytes;
      }
      return false;
    }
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

Result<void> Store::PutPiece(const BlockKey&, Index, std::span<const std::byte>) {
  return Error(UV_ENOTSUP);
}
Result<void> Store::Seal(const BlockKey&, std::span<const std::byte>) {
  return Error(UV_ENOTSUP);
}
Result<void> Store::Verify(const BlockKey& key) {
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
  std::vector<std::byte> buffer(64 * 1024);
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
  impl_->failures.erase(bid);
  return Result<void>();
}
Result<std::vector<std::byte>> Store::Read(const BlockKey&, Index) const {
  return Error(UV_ENOTSUP);
}
Result<void> Store::Erase(const BlockKey&) { return Error(UV_ENOTSUP); }

void Store::Touch(const BlockKey& key) noexcept {
  const std::string bid = key.ToBid();
  if (bid.empty() || !Exists(bid)) return;
  auto& p = impl_->pending[bid];
  p.last_used_ms = std::max(p.last_used_ms, NowMs());
}

Result<void> Store::Flush() {
  if (impl_->pending.empty()) return Result<void>();
  if (!impl_->FlushPending()) return Error(UV_EIO);
  return Result<void>();
}

}  // namespace block
}  // namespace uvpp
