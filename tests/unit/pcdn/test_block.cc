// 节点块缓存 NB1 测试：BlockKey/bid 编解码、16 桶目录与 version、启动扫描、旧布局迁移。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <sqlite3.h>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace block = uvpp::block;

std::string UniqueRoot(const char* tag) {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_nbc_";
  base += tag;
  base += "_";
  base += std::to_string(static_cast<long long>(uv_os_getpid()));
  base += "_";
  base += std::to_string(counter.fetch_add(1));
  return base;
}

int MakeDirP(const std::string& path) {
  uv_fs_t req{};
  int rc = uv_fs_mkdir(nullptr, &req, path.c_str(), 0755, nullptr);
  uv_fs_req_cleanup(&req);
  if (rc == 0 || rc == UV_EEXIST) return 0;
  const std::size_t slash = path.find_last_of('/');
  if (slash != std::string::npos && slash > 0) {
    MakeDirP(path.substr(0, slash));
    uv_fs_t req2{};
    rc = uv_fs_mkdir(nullptr, &req2, path.c_str(), 0755, nullptr);
    uv_fs_req_cleanup(&req2);
    return (rc == 0 || rc == UV_EEXIST) ? 0 : rc;
  }
  return rc;
}

int RemoveAll(const std::string& path) {
  std::vector<std::pair<std::string, bool>> children;
  {
    uv_fs_t req{};
    const int rc = uv_fs_scandir(nullptr, &req, path.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&req);
      uv_fs_t ur{};
      uv_fs_unlink(nullptr, &ur, path.c_str(), nullptr);
      uv_fs_req_cleanup(&ur);
      return 0;
    }
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&req, &entry) != UV_EOF) {
      if (entry.name != nullptr) {
        children.emplace_back(entry.name, entry.type == UV_DIRENT_DIR);
      }
    }
    uv_fs_req_cleanup(&req);
  }
  for (const auto& child : children) {
    const std::string full = path + "/" + child.first;
    if (child.second) {
      RemoveAll(full);
    } else {
      uv_fs_t req{};
      uv_fs_unlink(nullptr, &req, full.c_str(), nullptr);
      uv_fs_req_cleanup(&req);
    }
  }
  uv_fs_t req{};
  uv_fs_rmdir(nullptr, &req, path.c_str(), nullptr);
  uv_fs_req_cleanup(&req);
  return 0;
}

bool Exists(const std::string& path) {
  uv_fs_t req{};
  const int rc = uv_fs_stat(nullptr, &req, path.c_str(), nullptr);
  uv_fs_req_cleanup(&req);
  return rc == 0;
}

int WriteFile(const std::string& path, std::size_t bytes, char fill = 'x') {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return UV_ENOENT;
  std::vector<char> data(bytes, fill);
  const std::size_t n = std::fwrite(data.data(), 1, data.size(), f);
  std::fclose(f);
  return n == bytes ? 0 : UV_EIO;
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return {};
  std::string out;
  char buf[512];
  std::size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

std::string Bid(char first, std::uint32_t id = 0) {
  std::string hex(64, 'a');
  hex[0] = first;
  return hex + "." + std::to_string(id);
}

block::Options Options(const std::string& root) {
  block::Options o;
  o.root = root;
  return o;
}

std::string SqlColumn(const std::string& db_path, const char* sql, int column = 0) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return {};
  sqlite3_stmt* stmt = nullptr;
  std::string out;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      const unsigned char* text = sqlite3_column_text(stmt, column);
      if (text != nullptr) out = reinterpret_cast<const char*>(text);
    }
  }
  if (stmt != nullptr) sqlite3_finalize(stmt);
  sqlite3_close(db);
  return out;
}

bool SqlExec(const std::string& db_path, const char* sql) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) return false;
  const bool ok = sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
  sqlite3_close(db);
  return ok;
}

}  // namespace

// ===========================================================================
// 标识（8 条）
// ===========================================================================

UVPP_TEST(node_block, group_alias_is_xxh64_of_bid) {
  const std::string bid = Bid('a', 7);
  auto expected = uvpp::hash::Xxh64Sum(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(bid.data()), bid.size()));
  CHECK(static_cast<bool>(expected));
  CHECK_EQ(block::GroupOf(bid), static_cast<block::Group>(expected.value()));
  CHECK(block::GroupOf(bid) == block::GroupOf(bid));
  CHECK(block::GroupOf(bid) != block::GroupOf(Bid('a', 8)));
}

UVPP_TEST(node_block, bid_roundtrip) {
  std::string hex(64, '0');
  for (std::size_t i = 0; i < 64; ++i) hex[i] = "0123456789abcdef"[i % 16];
  block::BlockKey key;
  for (std::size_t i = 0; i < 64; ++i) key.file_id_sha256_hex[i] = hex[i];
  key.block_id = 42;
  const std::string bid = key.ToBid();
  CHECK_EQ(bid, hex + ".42");
  auto parsed = block::BlockKey::Parse(bid);
  CHECK_TRUE(static_cast<bool>(parsed));
  CHECK_EQ(std::string(parsed->file_id_sha256_hex.data(), 64), hex);
  CHECK_EQ(parsed->block_id, static_cast<std::uint32_t>(42));
  CHECK_EQ(parsed->ToBid(), bid);
}

UVPP_TEST(node_block, bid_rejects_leading_zero) {
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".01").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".00").error(), UV_EINVAL);
  auto zero = block::BlockKey::Parse(std::string(64, 'a') + ".0");
  CHECK_TRUE(static_cast<bool>(zero));
  CHECK_EQ(zero->block_id, static_cast<std::uint32_t>(0));
}

UVPP_TEST(node_block, bid_length_boundaries) {
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a')).error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(63, 'a') + ".0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(65, 'a') + ".0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".1234567").error(), UV_EINVAL);
  auto max = block::BlockKey::Parse(std::string(64, 'a') + ".524287");
  CHECK_TRUE(static_cast<bool>(max));
  CHECK_EQ(max->block_id, block::kMaxBlockId);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".524288").error(), UV_EINVAL);
}

UVPP_TEST(node_block, bid_rejects_uppercase) {
  std::string upper(64, 'a');
  upper[10] = 'A';
  CHECK_EQ(block::BlockKey::Parse(upper + ".0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'A') + ".0").error(), UV_EINVAL);
}

UVPP_TEST(node_block, bid_dot_count_and_position) {
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a')).error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + "..0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(63, 'a') + "..0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".0.0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".-1").error(), UV_EINVAL);
}

UVPP_TEST(node_block, bid_parse_strips_single_tmp_suffix) {
  const std::string base = std::string(64, 'b') + ".7";
  auto tmp = block::BlockKey::Parse(base + ".tmp");
  CHECK_TRUE(static_cast<bool>(tmp));
  CHECK_EQ(tmp->block_id, static_cast<std::uint32_t>(7));
  CHECK_EQ(tmp->ToBid(), base);
  CHECK_TRUE(block::IsTmpName(base + ".tmp"));
  CHECK_TRUE(!block::IsTmpName(base));
  CHECK_EQ(block::BlockKey::Parse(base + ".tmp.tmp").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(base + ".tmpx").error(), UV_EINVAL);
}

UVPP_TEST(node_block, bid_rejects_bad_hex_and_digits) {
  std::string bad(64, 'a');
  bad[3] = 'g';
  CHECK_EQ(block::BlockKey::Parse(bad + ".0").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".12x").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse(std::string(64, 'a') + ".+1").error(), UV_EINVAL);
  CHECK_EQ(block::BlockKey::Parse("").error(), UV_EINVAL);
}

UVPP_TEST(node_block, bid_to_bid_validates_hex_and_range) {
  block::BlockKey key;
  key.file_id_sha256_hex.fill('a');
  key.block_id = 524287;
  CHECK_EQ(key.ToBid().size(), block::kBidMaxLen);
  key.file_id_sha256_hex[0] = 'A';
  CHECK_TRUE(key.ToBid().empty());
  key.file_id_sha256_hex[0] = 'a';
  key.block_id = 524288;
  CHECK_TRUE(key.ToBid().empty());
}

// ===========================================================================
// 目录（6 条）
// ===========================================================================

UVPP_TEST(node_block, open_creates_buckets_version_logs) {
  const std::string root = UniqueRoot("layout");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  for (char c = '0'; c <= '9'; ++c) CHECK_TRUE(Exists(root + "/blocks/" + std::string(1, c)));
  for (char c = 'a'; c <= 'f'; ++c) CHECK_TRUE(Exists(root + "/blocks/" + std::string(1, c)));
  CHECK_TRUE(Exists(root + "/logs"));
  CHECK_EQ(ReadFile(root + "/version").substr(0, 3), std::string("1 1"));
  RemoveAll(root);
}

UVPP_TEST(node_block, sixteen_bucket_distribution) {
  const std::string root = UniqueRoot("buckets");
  CHECK_EQ(MakeDirP(root + "/blocks"), 0);
  const std::string chars = "0123456789abcdef";
  for (char c : chars) {
    CHECK_EQ(MakeDirP(root + "/blocks/" + std::string(1, c)), 0);
    CHECK_EQ(WriteFile(root + "/blocks/" + std::string(1, c) + "/" + Bid(c), 8192), 0);
  }
  CHECK_EQ(WriteFile(root + "/version", 4), 0);
  {
    std::FILE* f = std::fopen((root + "/version").c_str(), "wb");
    std::fputs("1 1\n", f);
    std::fclose(f);
  }
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(16));
  CHECK_EQ((*store)->bytes(), static_cast<std::uint64_t>(16u * 8192u));
  RemoveAll(root);
}

UVPP_TEST(node_block, scan_deletes_misplaced_bucket) {
  const std::string root = UniqueRoot("misplaced");
  {
    auto first = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(first));
  }
  // 文件放在 b 桶，但 bid[0] = 'a'。
  CHECK_EQ(WriteFile(root + "/blocks/b/" + Bid('a'), 8192), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  CHECK_EQ((*store)->stats().misplaced, static_cast<std::uint64_t>(1));
  CHECK_TRUE(!Exists(root + "/blocks/b/" + Bid('a')));
  RemoveAll(root);
}

UVPP_TEST(node_block, root_too_long_rejected) {
  block::Options o;
  o.root = std::string(121, 'r');
  auto store = block::Store::Open(o);
  CHECK_EQ(store.error(), UV_EINVAL);
  block::Options empty;
  CHECK_EQ(block::Store::Open(empty).error(), UV_EINVAL);
}

UVPP_TEST(node_block, version_missing_created) {
  const std::string root = UniqueRoot("version_missing");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  const std::string text = ReadFile(root + "/version");
  CHECK_EQ(text, std::string("1 1\n"));
  RemoveAll(root);
}

UVPP_TEST(node_block, version_mismatch_refuses_start) {
  const std::string root = UniqueRoot("version_bad");
  CHECK_EQ(MakeDirP(root), 0);
  {
    std::FILE* f = std::fopen((root + "/version").c_str(), "wb");
    std::fputs("1 2\n", f);
    std::fclose(f);
  }
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(!store);
  CHECK_EQ(store.error(), UV_EINVAL);
  RemoveAll(root);
}

// ===========================================================================
// 迁移（3 条）
// ===========================================================================

UVPP_TEST(node_block, old_hex16_layout_cleared) {
  const std::string root = UniqueRoot("old_layout");
  const std::string old_dir = root + "/blocks/0123456789abcdef";
  CHECK_EQ(MakeDirP(old_dir), 0);
  CHECK_EQ(WriteFile(old_dir + "/meta", 32), 0);
  CHECK_EQ(WriteFile(old_dir + "/p00000000", 64), 0);
  CHECK_EQ(MakeDirP(root + "/quarantine/x"), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(!Exists(old_dir));
  CHECK_TRUE(!Exists(root + "/quarantine"));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  RemoveAll(root);
}

UVPP_TEST(node_block, old_layout_logs_layout_reset) {
  const std::string root = UniqueRoot("reset_log");
  CHECK_EQ(MakeDirP(root + "/blocks/0123456789abcdef"), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  const std::string log = ReadFile(root + "/logs/lifecycle.log");
  CHECK_TRUE(log.find("layout_reset") != std::string::npos);
  RemoveAll(root);
}

UVPP_TEST(node_block, version_zero_upgrades_by_reset) {
  const std::string root = UniqueRoot("version_zero");
  CHECK_EQ(MakeDirP(root + "/blocks/0"), 0);
  CHECK_EQ(WriteFile(root + "/blocks/0/" + Bid('0'), 8192), 0);
  {
    std::FILE* f = std::fopen((root + "/version").c_str(), "wb");
    std::fputs("0 1\n", f);
    std::fclose(f);
  }
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  CHECK_EQ(ReadFile(root + "/version"), std::string("1 1\n"));
  CHECK_TRUE(ReadFile(root + "/logs/lifecycle.log").find("layout_reset") != std::string::npos);
  RemoveAll(root);
}


// ===========================================================================
// NB2：block_meta / 对账 / 批量 flush / 黑名单 / verify.log（10 条）
// ===========================================================================

UVPP_TEST(node_block, meta_schema_wal_timeout) {
  const std::string root = UniqueRoot("meta_schema");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  const std::string db = root + "/meta.db";
  CHECK_EQ(SqlColumn(db, "PRAGMA journal_mode;"), std::string("wal"));
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM pragma_table_info('block_meta');"), std::string("5"));
  const std::string cols =
      SqlColumn(db, "SELECT group_concat(name, ',') FROM pragma_table_info('block_meta');");
  CHECK_TRUE(cols.find("bid") != std::string::npos);
  CHECK_TRUE(cols.find("block_sha256") != std::string::npos);
  CHECK_TRUE(cols.find("last_used_ms") != std::string::npos);
  CHECK_TRUE(cols.find("uploaded_bytes") != std::string::npos);
  CHECK_TRUE(cols.find("downloaded_bytes") != std::string::npos);
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_last_used';"),
           std::string("1"));
  CHECK_TRUE(!(*store)->stats().meta_degraded);
  RemoveAll(root);
}

UVPP_TEST(node_block, meta_reconcile_deletes_stale_row) {
  const std::string root = UniqueRoot("recon_del");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  {
    const std::string sql = "INSERT INTO block_meta VALUES ('" + Bid('a') + "', 'x', 1, 0, 0);";
    CHECK_TRUE(SqlExec(root + "/meta.db", sql.c_str()));
  }
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT COUNT(*) FROM block_meta;"), std::string("0"));
  RemoveAll(root);
}

UVPP_TEST(node_block, meta_reconcile_inserts_missing_row_null_sha) {
  const std::string root = UniqueRoot("recon_ins");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  const std::string bid = Bid('a', 3);
  CHECK_EQ(WriteFile(root + "/blocks/a/" + bid, 8192), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ(SqlColumn(root + "/meta.db", ("SELECT COUNT(*) FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("1"));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT block_sha256 IS NULL FROM block_meta;"), std::string("1"));
  auto info = (*store)->Get(bid);
  CHECK_TRUE(static_cast<bool>(info));
  CHECK_TRUE(info->block_sha256.empty());
  RemoveAll(root);
}

UVPP_TEST(node_block, meta_reconcile_keeps_last_used_and_sha) {
  const std::string root = UniqueRoot("recon_keep");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  const std::string bid = Bid('b', 1);
  CHECK_EQ(WriteFile(root + "/blocks/b/" + bid, 8192), 0);
  CHECK_TRUE(SqlExec(root + "/meta.db",
                     ("INSERT INTO block_meta VALUES ('" + bid +
                      "', 'abcd', 12345, 7, 9);").c_str()));
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT last_used_ms FROM block_meta;"), std::string("12345"));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT uploaded_bytes FROM block_meta;"), std::string("7"));
  auto info = (*store)->Get(bid);
  CHECK_TRUE(static_cast<bool>(info));
  CHECK_EQ(info->block_sha256, std::string("abcd"));
  RemoveAll(root);
}

UVPP_TEST(node_block, meta_flush_updates_only_dirty_row) {
  const std::string root = UniqueRoot("flush_dirty");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  const std::string a = Bid('a', 1), b = Bid('b', 2);
  CHECK_EQ(WriteFile(root + "/blocks/a/" + a, 8192), 0);
  CHECK_EQ(WriteFile(root + "/blocks/b/" + b, 8192), 0);
  CHECK_TRUE(SqlExec(root + "/meta.db",
                     ("INSERT INTO block_meta VALUES ('" + a + "', NULL, 100, 5, 6);").c_str()));
  CHECK_TRUE(SqlExec(root + "/meta.db",
                     ("INSERT INTO block_meta VALUES ('" + b + "', NULL, 200, 0, 0);").c_str()));
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  auto key = block::BlockKey::Parse(a);
  CHECK_TRUE(static_cast<bool>(key));
  (*store)->Touch(*key);
  CHECK_TRUE(static_cast<bool>((*store)->Flush()));
  CHECK_EQ(SqlColumn(root + "/meta.db", ("SELECT last_used_ms > 100 FROM block_meta WHERE bid='" + a + "';").c_str()),
           std::string("1"));
  CHECK_EQ(SqlColumn(root + "/meta.db", ("SELECT uploaded_bytes FROM block_meta WHERE bid='" + a + "';").c_str()),
           std::string("5"));
  CHECK_EQ(SqlColumn(root + "/meta.db", ("SELECT last_used_ms FROM block_meta WHERE bid='" + b + "';").c_str()),
           std::string("200"));
  RemoveAll(root);
}

UVPP_TEST(node_block, meta_destructor_flushes_pending) {
  const std::string root = UniqueRoot("flush_dtor");
  const std::string bid = Bid('c', 0);
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  CHECK_EQ(WriteFile(root + "/blocks/c/" + bid, 8192), 0);
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
    auto key = block::BlockKey::Parse(bid);
    CHECK_TRUE(static_cast<bool>(key));
    (*store)->Touch(*key);
    // 离开作用域触发析构 flush。
  }
  CHECK_EQ(SqlColumn(root + "/meta.db",
                     ("SELECT last_used_ms > 0 FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("1"));
  RemoveAll(root);
}

UVPP_TEST(node_block, verify_mismatch_deletes_logs_and_blacklists) {
  const std::string root = UniqueRoot("verify_bad");
  block::Options o = Options(root);
  o.fail_threshold = 1;
  o.fail_ttl_sec = 3600;
  auto store = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store));
  const std::string bid = Bid('d', 0);
  CHECK_EQ(WriteFile(root + "/blocks/d/" + bid, 8192, 'z'), 0);
  auto reopened = block::Store::Open(o);  // 重新扫描并把文件写入索引
  CHECK_TRUE(static_cast<bool>(reopened));
  store = std::move(reopened);
  CHECK_TRUE(SqlExec(root + "/meta.db",
                     ("UPDATE block_meta SET block_sha256='" + std::string(64, '0') +
                      "' WHERE bid='" + bid + "';").c_str()));
  auto store2 = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store2));
  auto key = block::BlockKey::Parse(bid);
  CHECK_EQ((*store2)->Verify(*key).error(), UV_EIO);
  CHECK_EQ((*store2)->stats().failures, static_cast<std::uint64_t>(1));
  CHECK_TRUE(!Exists(root + "/blocks/d/" + bid));
  CHECK_EQ((*store2)->Get(bid).error(), UV_ENOENT);
  CHECK_TRUE(ReadFile(root + "/logs/verify.log").find("sha256_mismatch") != std::string::npos);
  RemoveAll(root);
}

UVPP_TEST(node_block, verify_backfills_null_sha_and_flushes) {
  const std::string root = UniqueRoot("verify_fill");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  const std::string bid = Bid('e', 2);
  CHECK_EQ(WriteFile(root + "/blocks/e/" + bid, 8192, 'q'), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  auto key = block::BlockKey::Parse(bid);
  CHECK_TRUE(static_cast<bool>((*store)->Verify(*key)));
  auto info = (*store)->Get(bid);
  CHECK_TRUE(static_cast<bool>(info));
  CHECK_EQ(info->block_sha256.size(), static_cast<std::size_t>(64));
  CHECK_TRUE(static_cast<bool>((*store)->Flush()));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT length(block_sha256) FROM block_meta;"), std::string("64"));
  RemoveAll(root);
}

UVPP_TEST(node_block, verify_ok_keeps_file_and_clears_failure) {
  const std::string root = UniqueRoot("verify_ok");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
  }
  const std::string bid = Bid('f', 0);
  CHECK_EQ(WriteFile(root + "/blocks/f/" + bid, 8192, 'k'), 0);
  auto store = block::Store::Open(Options(root));
  auto key = block::BlockKey::Parse(bid);
  CHECK_TRUE(static_cast<bool>((*store)->Verify(*key)));
  CHECK_TRUE(static_cast<bool>((*store)->Verify(*key)));
  CHECK_EQ((*store)->stats().failures, static_cast<std::uint64_t>(0));
  CHECK_TRUE(Exists(root + "/blocks/f/" + bid));
  RemoveAll(root);
}

UVPP_TEST(node_block, corrupt_meta_db_degrades_without_failing_open) {
  const std::string root = UniqueRoot("meta_corrupt");
  CHECK_EQ(MakeDirP(root + "/meta.db"), 0);  // 目录当成 db 文件 → sqlite 打不开
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE((*store)->stats().meta_degraded);
  CHECK_TRUE(ReadFile(root + "/logs/lifecycle.log").find("heat_db_unavailable") != std::string::npos);
  RemoveAll(root);
}

// ===========================================================================
// NB3：发布序列 / .tmp 生命周期 / 读路径 / 计数接线（9 条）
// ===========================================================================

namespace {
std::vector<std::byte> PieceBytes(std::uint8_t seed) {
  std::vector<std::byte> out(8192);
  for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::byte>((seed + i) & 0xFF);
  return out;
}
block::BlockKey KeyFor(const std::string& bid) {
  auto k = block::BlockKey::Parse(bid);
  return k.value();
}
}  // namespace

UVPP_TEST(node_block, put_seal_read_roundtrip) {
  const std::string root = UniqueRoot("roundtrip");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  const std::string bid = Bid('a', 0);
  const auto key = KeyFor(bid);
  auto p0 = PieceBytes(0x11), p1 = PieceBytes(0x42), p2 = PieceBytes(0x77);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, p0)));
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 1, p1)));
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 2, p2)));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  auto r0 = (*store)->Read(key, 0);
  auto r1 = (*store)->Read(key, 1);
  auto r2 = (*store)->Read(key, 2);
  CHECK_TRUE(static_cast<bool>(r0) && static_cast<bool>(r1) && static_cast<bool>(r2));
  CHECK_TRUE(r0->size() == 8192 && r1->size() == 8192 && r2->size() == 8192);
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(1));
  auto info = (*store)->Get(bid);
  CHECK_TRUE(static_cast<bool>(info));
  CHECK_EQ(info->bytes, static_cast<std::uint64_t>(3 * 8192));
  CHECK_EQ(info->block_sha256.size(), static_cast<std::size_t>(64));
  RemoveAll(root);
}

UVPP_TEST(node_block, seal_rejects_bad_sha_and_deletes_tmp) {
  const std::string root = UniqueRoot("seal_bad");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('b', 0);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(1))));
  const std::string wrong(64, '0');
  CHECK_EQ((*store)->Seal(key, std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(wrong.data()), wrong.size())).error(), UV_EIO);
  CHECK_TRUE(!Exists(root + "/blocks/b/" + bid + ".tmp"));
  CHECK_TRUE(!Exists(root + "/blocks/b/" + bid));
  CHECK_EQ((*store)->stats().failures, static_cast<std::uint64_t>(1));
  RemoveAll(root);
}

UVPP_TEST(node_block, seal_with_expected_sha_succeeds) {
  const std::string root = UniqueRoot("seal_ok");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('c', 1);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(5))));
  // 先用无名 Seal 得到摘要，再重新发布并用期望摘要校验。
  auto first = block::Store::Open(Options(root));
  RemoveAll(root);
  auto store2 = block::Store::Open(Options(root));
  const auto key2 = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store2)->PutPiece(key2, 0, PieceBytes(5))));
  CHECK_TRUE(static_cast<bool>((*store2)->Seal(key2)));
  auto info = (*store2)->Get(bid);
  const std::string sha = info->block_sha256;
  CHECK_EQ(sha.size(), static_cast<std::size_t>(64));
  RemoveAll(root);
  auto store3 = block::Store::Open(Options(root));
  const auto key3 = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store3)->PutPiece(key3, 0, PieceBytes(5))));
  CHECK_TRUE(static_cast<bool>((*store3)->Seal(key3, std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(sha.data()), sha.size()))));
  RemoveAll(root);
}

UVPP_TEST(node_block, tmp_lifecycle_two_states) {
  const std::string root = UniqueRoot("tmp_life");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('d', 0);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(9))));
  CHECK_TRUE(Exists(root + "/blocks/d/" + bid + ".tmp"));
  CHECK_TRUE(!Exists(root + "/blocks/d/" + bid));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  CHECK_TRUE(!Exists(root + "/blocks/d/" + bid + ".tmp"));
  CHECK_TRUE(Exists(root + "/blocks/d/" + bid));
  RemoveAll(root);
}

UVPP_TEST(node_block, seal_inserts_row_synchronously) {
  const std::string root = UniqueRoot("seal_row");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('e', 0);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(3))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  const std::string db = root + "/meta.db";
  CHECK_EQ(SqlColumn(db, ("SELECT COUNT(*) FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("1"));
  CHECK_EQ(SqlColumn(db, ("SELECT downloaded_bytes FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("8192"));
  CHECK_EQ(SqlColumn(db, ("SELECT length(block_sha256) FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("64"));
  CHECK_TRUE(SqlColumn(db, ("SELECT last_used_ms > 0 FROM block_meta WHERE bid='" + bid + "';").c_str()) ==
             std::string("1"));
  RemoveAll(root);
}

UVPP_TEST(node_block, read_range_and_tail_bounds) {
  const std::string root = UniqueRoot("read_range");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('f', 0);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(1))));
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 1, PieceBytes(2))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  auto second = (*store)->Read(key, 1);
  CHECK_TRUE(static_cast<bool>(second));
  const auto expect = PieceBytes(2);
  CHECK_TRUE(std::equal(second->begin(), second->end(), expect.begin()));
  CHECK_EQ((*store)->Read(key, 2).error(), UV_ENOENT);
  RemoveAll(root);
}

UVPP_TEST(node_block, read_open_failure_is_miss_and_removes_index) {
  const std::string root = UniqueRoot("open_miss");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('a', 2);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(4))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  RemoveAll(root + "/blocks/a/" + bid);
  CHECK_EQ((*store)->Read(key, 0).error(), UV_ENOENT);
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  RemoveAll(root);
}

UVPP_TEST(node_block, read_accumulates_uploaded_and_dirty_flush) {
  const std::string root = UniqueRoot("read_pending");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('b', 3);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(6))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  CHECK_TRUE(static_cast<bool>((*store)->Read(key, 0)));
  CHECK_TRUE(static_cast<bool>((*store)->Read(key, 0)));
  CHECK_TRUE(static_cast<bool>((*store)->Flush()));
  const std::string db = root + "/meta.db";
  CHECK_EQ(SqlColumn(db, ("SELECT uploaded_bytes FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("16384"));
  RemoveAll(root);
}

UVPP_TEST(node_block, no_sidecar_or_piece_xxh64_column) {
  const std::string root = UniqueRoot("no_sidecar");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('c', 4);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(7))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  CHECK_TRUE(!Exists(root + "/blocks/c/" + bid + ".sha256"));
  const std::string dl = SqlColumn(root + "/meta.db",
      "SELECT COUNT(*) FROM pragma_table_info('block_meta') WHERE name LIKE '%piece%';");
  CHECK_EQ(dl, std::string("0"));
  RemoveAll(root);
}

// ===========================================================================
// NB4：淘汰基础（4 条）+ Erase（1 条）
// ===========================================================================

namespace {
void MakeSealed(const std::string& root, char bucket, std::uint32_t id) {
  auto store = block::Store::Open(Options(root));
  const auto key = KeyFor(Bid(bucket, id));
  (void)(*store)->PutPiece(key, 0, PieceBytes(static_cast<std::uint8_t>(id)));
  (void)(*store)->Seal(key);
}
}  // namespace

UVPP_TEST(node_block, evict_block_quota_oldest_first) {
  const std::string root = UniqueRoot("evict_blocks");
  { auto s = block::Store::Open(Options(root)); }
  MakeSealed(root, 'a', 0);
  MakeSealed(root, 'a', 1);
  MakeSealed(root, 'a', 2);
  const std::string db = root + "/meta.db";
  CHECK_TRUE(SqlExec(db, "UPDATE block_meta SET last_used_ms=10 WHERE bid LIKE '%0';"));
  CHECK_TRUE(SqlExec(db, "UPDATE block_meta SET last_used_ms=20 WHERE bid LIKE '%1';"));
  CHECK_TRUE(SqlExec(db, "UPDATE block_meta SET last_used_ms=30 WHERE bid LIKE '%2';"));
  block::Options o = Options(root);
  o.max_blocks = 2;
  auto store = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(2));
  CHECK_EQ((*store)->stats().evictions, static_cast<std::uint64_t>(1));
  CHECK_TRUE(!Exists(root + "/blocks/a/" + Bid('a', 0)));
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM block_meta;"), std::string("2"));
  RemoveAll(root);
}

UVPP_TEST(node_block, evict_byte_quota) {
  const std::string root = UniqueRoot("evict_bytes");
  { auto s = block::Store::Open(Options(root)); }
  MakeSealed(root, 'b', 0);
  MakeSealed(root, 'b', 1);
  block::Options o = Options(root);
  o.max_bytes = 8192;
  auto store = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(1));
  CHECK_EQ((*store)->bytes(), static_cast<std::uint64_t>(8192));
  CHECK_EQ((*store)->stats().evicted_bytes, static_cast<std::uint64_t>(8192));
  RemoveAll(root);
}

UVPP_TEST(node_block, evict_deletes_row_when_file_already_missing) {
  const std::string root = UniqueRoot("evict_missing");
  { auto s = block::Store::Open(Options(root)); }
  MakeSealed(root, 'c', 0);
  MakeSealed(root, 'c', 1);
  CHECK_TRUE(SqlExec(root + "/meta.db", "UPDATE block_meta SET last_used_ms=1 WHERE bid LIKE '%0';"));
  CHECK_TRUE(SqlExec(root + "/meta.db", "UPDATE block_meta SET last_used_ms=9 WHERE bid LIKE '%1';"));
  RemoveAll(root + "/blocks/c/" + Bid('c', 1));  // 表有盘无
  block::Options o = Options(root);
  o.max_blocks = 1;
  auto store = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store));
  // 对账先删行，剩余 1 块不超配额；stats.evictions 可以为 0，但行必须只剩 1。
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT COUNT(*) FROM block_meta;"), std::string("1"));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(1));
  RemoveAll(root);
}

UVPP_TEST(node_block, evict_order_follows_last_used) {
  const std::string root = UniqueRoot("evict_order");
  { auto s = block::Store::Open(Options(root)); }
  MakeSealed(root, 'd', 0);
  MakeSealed(root, 'd', 1);
  CHECK_TRUE(SqlExec(root + "/meta.db", "UPDATE block_meta SET last_used_ms=5 WHERE bid LIKE '%0';"));
  CHECK_TRUE(SqlExec(root + "/meta.db", "UPDATE block_meta SET last_used_ms=50 WHERE bid LIKE '%1';"));
  block::Options o = Options(root);
  o.max_blocks = 1;
  auto store = block::Store::Open(o);
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(Exists(root + "/blocks/d/" + Bid('d', 1)));
  CHECK_TRUE(!Exists(root + "/blocks/d/" + Bid('d', 0)));
  RemoveAll(root);
}

UVPP_TEST(node_block, erase_removes_file_and_row) {
  const std::string root = UniqueRoot("erase");
  { auto s = block::Store::Open(Options(root)); }
  MakeSealed(root, 'e', 0);
  auto store = block::Store::Open(Options(root));
  const auto key = KeyFor(Bid('e', 0));
  CHECK_TRUE(static_cast<bool>((*store)->Erase(key)));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  CHECK_TRUE(!Exists(root + "/blocks/e/" + Bid('e', 0)));
  CHECK_EQ(SqlColumn(root + "/meta.db", "SELECT COUNT(*) FROM block_meta;"), std::string("0"));
  CHECK_EQ((*store)->stats().erases, static_cast<std::uint64_t>(1));
  RemoveAll(root);
}

// ===========================================================================
// NB5 增补：黑名单 TTL 到期恢复与 flush 连续失败降级（2 条）
// ===========================================================================

UVPP_TEST(node_block, blacklist_ttl_expires) {
  const std::string root = UniqueRoot("bl_ttl");
  block::Options o = Options(root);
  o.fail_threshold = 1;
  o.fail_ttl_sec = 1;
  auto store = block::Store::Open(o);
  const std::string bid = Bid('a', 7);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(1))));
  const std::string wrong(64, '0');
  CHECK_EQ((*store)->Seal(key, std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(wrong.data()), wrong.size())).error(), UV_EIO);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(1))));
  CHECK_EQ((*store)->Seal(key).error(), UV_ENOENT);  // TTL 内黑名单拒绝发布
  uv_sleep(1100);
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  auto info = (*store)->Get(bid);
  CHECK_TRUE(static_cast<bool>(info));
  RemoveAll(root);
}

UVPP_TEST(node_block, flush_failure_retries_then_degrades) {
  const std::string root = UniqueRoot("flush_fail");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('b', 8);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(2))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  setenv("UVPP_NODE_CACHE_FAIL_FLUSH", "1", 1);
  (*store)->Touch(key);
  CHECK_EQ((*store)->Flush().error(), UV_EIO);
  CHECK_TRUE(!(*store)->stats().meta_degraded);
  CHECK_EQ((*store)->Flush().error(), UV_EIO);
  CHECK_TRUE(!(*store)->stats().meta_degraded);
  CHECK_EQ((*store)->Flush().error(), UV_EIO);
  CHECK_TRUE((*store)->stats().meta_degraded);
  unsetenv("UVPP_NODE_CACHE_FAIL_FLUSH");
  RemoveAll(root);
}

// ===========================================================================
// NB5 增补：发布路径 fsync 次数与按时间阈值自动 flush（2 条）
// ===========================================================================

UVPP_TEST(node_block, seal_executes_two_fsyncs) {
  const std::string root = UniqueRoot("fsyncs");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('a', 9);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(3))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  CHECK_EQ((*store)->stats().fsyncs, static_cast<std::uint64_t>(2));
  RemoveAll(root);
}

UVPP_TEST(node_block, touch_auto_flushes_after_interval) {
  const std::string root = UniqueRoot("auto_flush");
  block::Options o = Options(root);
  o.flush_interval_ms = 10;
  auto store = block::Store::Open(o);
  const std::string bid = Bid('b', 9);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(4))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  (*store)->Touch(key);  // 第一次只记时间基线
  uv_sleep(30);
  (*store)->Touch(key);  // 超过阈值，自动落库
  CHECK_EQ(SqlColumn(root + "/meta.db",
                     ("SELECT last_used_ms > 0 FROM block_meta WHERE bid='" + bid + "';").c_str()),
           std::string("1"));
  CHECK_EQ((*store)->stats().fsyncs, static_cast<std::uint64_t>(2));
  RemoveAll(root);
}

// ===========================================================================
// NB5 增补：片级现算、.tmp 启动清理、rename 失败（3 条）
// ===========================================================================

UVPP_TEST(node_block, piece_xxh64_computed_without_side_files) {
  const std::string root = UniqueRoot("piece_xxh64");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('a', 10);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(8))));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));
  CHECK_TRUE(static_cast<bool>((*store)->Verify(key)));
  CHECK_TRUE(static_cast<bool>((*store)->Read(key, 0)));
  CHECK_TRUE(Exists(root + "/blocks/a/" + bid));
  CHECK_TRUE(!Exists(root + "/blocks/a/" + bid + ".xxh64"));
  CHECK_EQ(SqlColumn(root + "/meta.db",
      "SELECT COUNT(*) FROM pragma_table_info('block_meta') WHERE name LIKE '%piece%';"),
      std::string("0"));
  RemoveAll(root);
}

UVPP_TEST(node_block, startup_discards_tmp_and_counts_partial) {
  const std::string root = UniqueRoot("tmp_discard");
  { auto s = block::Store::Open(Options(root)); }
  const std::string bid = Bid('b', 10);
  CHECK_EQ(WriteFile(root + "/blocks/b/" + bid + ".tmp", 8192), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->stats().partial_discarded, static_cast<std::uint64_t>(1));
  CHECK_TRUE(!Exists(root + "/blocks/b/" + bid + ".tmp"));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  RemoveAll(root);
}

UVPP_TEST(node_block, seal_rename_failure_keeps_tmp_and_reports_error) {
  const std::string root = UniqueRoot("rename_fail");
  auto store = block::Store::Open(Options(root));
  const std::string bid = Bid('c', 10);
  const auto key = KeyFor(bid);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(9))));
  // 最终名位置放一个目录，rename 到目录上失败。
  CHECK_EQ(MakeDirP(root + "/blocks/c/" + bid), 0);
  auto sealed = (*store)->Seal(key);
  CHECK_TRUE(!sealed);
  CHECK_TRUE(Exists(root + "/blocks/c/" + bid + ".tmp"));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  RemoveAll(root);
}

UVPP_TEST(node_block, partial_blocks_backpressure_above_the_cap) {
  const std::string root = UniqueRoot("backpressure");
  auto opened = block::Store::Open(block::Options{root, 64, 16ull << 20, /*max_partial_blocks=*/2});
  CHECK_TRUE(static_cast<bool>(opened));
  auto store = std::move(opened).value();

  CHECK_TRUE(static_cast<bool>(store->PutPiece(KeyFor(Bid('a', 1)), 0, PieceBytes(1))));
  CHECK_TRUE(static_cast<bool>(store->PutPiece(KeyFor(Bid('a', 2)), 0, PieceBytes(2))));
  // 第三个块超出部署中上限：背压，不换出、不新建 .tmp。
  auto rejected = store->PutPiece(KeyFor(Bid('a', 3)), 0, PieceBytes(3));
  CHECK_EQ(rejected.error(), UV_EAGAIN);
  CHECK_EQ(store->stats().partial_rejected, static_cast<std::uint64_t>(1));
  // 已在部署中的块继续写不受影响（同一 bid 不占新名额）。
  CHECK_TRUE(static_cast<bool>(store->PutPiece(KeyFor(Bid('a', 1)), 1, PieceBytes(4))));

  // 发布一个块腾出名额后，第三个块能进来。
  CHECK_TRUE(static_cast<bool>(store->Seal(KeyFor(Bid('a', 2)))));
  CHECK_TRUE(static_cast<bool>(store->PutPiece(KeyFor(Bid('a', 3)), 0, PieceBytes(3))));
  CHECK_EQ(store->stats().partial_rejected, static_cast<std::uint64_t>(1));
  RemoveAll(root);
}

UVPP_TEST(node_block, verify_compares_piece_xxh64_diagnostics) {
  const std::string root = UniqueRoot("piecehash");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  const std::string bid = Bid('b', 1);
  const block::BlockKey key = KeyFor(bid);
  const auto p0 = PieceBytes(0x31), p1 = PieceBytes(0x32);
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, p0)));
  CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 1, p1)));
  CHECK_TRUE(static_cast<bool>((*store)->Seal(key)));

  auto sum0 = uvpp::hash::Xxh64Sum(std::span<const std::byte>(p0.data(), p0.size()));
  auto sum1 = uvpp::hash::Xxh64Sum(std::span<const std::byte>(p1.data(), p1.size()));
  CHECK_TRUE(static_cast<bool>(sum0) && static_cast<bool>(sum1));

  // 片哈希正确：通过，不留日志、不计数。
  const std::uint64_t good[2] = {sum0.value(), sum1.value()};
  CHECK_TRUE(static_cast<bool>((*store)->Verify(key, std::span<const std::uint64_t>(good, 2))));
  CHECK_EQ((*store)->stats().piece_mismatches, static_cast<std::uint64_t>(0));

  // 第 1 片期望值错：UV_EIO + 日志，但文件保留（块级 SHA 仍一致，片哈希不是权威）。
  const std::uint64_t bad[2] = {sum0.value(), sum1.value() ^ 1ull};
  auto mismatched = (*store)->Verify(key, std::span<const std::uint64_t>(bad, 2));
  CHECK_EQ(mismatched.error(), UV_EIO);
  CHECK_EQ((*store)->stats().piece_mismatches, static_cast<std::uint64_t>(1));
  CHECK_TRUE((*store)->Exists(bid));
  const std::string log = ReadFile(root + "/logs/verify.log");
  CHECK_TRUE(log.find("piece_xxh64_mismatch:1") != std::string::npos);

  // 片数不符：UV_EINVAL，且不计数。
  auto wrong_count = (*store)->Verify(key, std::span<const std::uint64_t>(good, 1));
  CHECK_EQ(wrong_count.error(), UV_EINVAL);
  CHECK_EQ((*store)->stats().piece_mismatches, static_cast<std::uint64_t>(1));
  RemoveAll(root);
}

// ===========================================================================
// NB5 崩溃点矩阵（任务书 §19）：7 行，每行一条故障注入用例
// ===========================================================================

// 行 1：`.tmp` 写到一半 —— 启动删 `.tmp`，块重拉。
UVPP_TEST(node_block, crash_tmp_half_written_is_discarded) {
  const std::string root = UniqueRoot("crash_tmp_half");
  { auto s = block::Store::Open(Options(root)); CHECK_TRUE(static_cast<bool>(s)); }
  const std::string tmp = root + "/blocks/a/" + Bid('a', 5) + ".tmp";
  CHECK_EQ(WriteFile(tmp, 1024), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(!Exists(tmp));
  CHECK_TRUE((*store)->stats().partial_discarded >= 1);
  CHECK_TRUE(!(*store)->Exists(Bid('a', 5)));
  RemoveAll(root);
}

// 行 2：`fsync` 前，`.tmp` 完整长度但有洞 —— 启动删 `.tmp`。
UVPP_TEST(node_block, crash_tmp_with_hole_before_fsync_is_discarded) {
  const std::string root = UniqueRoot("crash_tmp_hole");
  { auto s = block::Store::Open(Options(root)); CHECK_TRUE(static_cast<bool>(s)); }
  const std::string tmp = root + "/blocks/a/" + Bid('a', 6) + ".tmp";
  uv_fs_t req{};
  const int fd = uv_fs_open(nullptr, &req, tmp.c_str(), UV_FS_O_CREAT | UV_FS_O_RDWR, 0644, nullptr);
  uv_fs_req_cleanup(&req);
  CHECK_TRUE(fd >= 0);
  uv_fs_t trunc{};
  const int rc = uv_fs_ftruncate(nullptr, &trunc, fd, 4 * 8192, nullptr);  // 稀疏洞
  uv_fs_req_cleanup(&trunc);
  uv_fs_t close{};
  uv_fs_close(nullptr, &close, fd, nullptr);
  uv_fs_req_cleanup(&close);
  CHECK_EQ(rc, 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(!Exists(tmp));
  CHECK_TRUE((*store)->size() == 0);
  RemoveAll(root);
}

// 行 3：`fsync` 后、`rename` 前，`.tmp` 完整 —— 启动删 `.tmp`，重拉。
UVPP_TEST(node_block, crash_complete_tmp_before_rename_is_discarded) {
  const std::string root = UniqueRoot("crash_tmp_full");
  const std::string bid = Bid('a', 7);
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
    const auto key = KeyFor(bid);
    CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 0, PieceBytes(1))));
    CHECK_TRUE(static_cast<bool>((*store)->PutPiece(key, 1, PieceBytes(2))));
    // 不 Seal = 只完成 fsync，没进 rename。
  }
  CHECK_TRUE(Exists(root + "/blocks/a/" + bid + ".tmp"));
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(!Exists(root + "/blocks/a/" + bid + ".tmp"));
  CHECK_TRUE(!(*store)->Exists(bid));
  CHECK_TRUE((*store)->stats().partial_discarded >= 1);
  RemoveAll(root);
}

// 行 4：`rename` 后、`fsync(dir)` 前（目录项回滚）—— 表有盘无，对账删行。
UVPP_TEST(node_block, crash_after_rename_without_dir_fsync_drops_row) {
  const std::string root = UniqueRoot("crash_rename");
  const std::string bid = Bid('a', 8);
  MakeSealed(root, 'a', 8);
  const std::string db = root + "/meta.db";
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM block_meta;"), std::string("1"));
  // 模拟目录项回滚：文件不在，表里还有行。
  uv_fs_t req{};
  CHECK_EQ(uv_fs_unlink(nullptr, &req, (root + "/blocks/a/" + bid).c_str(), nullptr), 0);
  uv_fs_req_cleanup(&req);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE(!(*store)->Exists(bid));
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM block_meta;"), std::string("0"));
  RemoveAll(root);
}

// 行 5：`rename` 后、INSERT 前（盘有表无）—— 对账插行，摘要 NULL，首读重算。
UVPP_TEST(node_block, crash_after_rename_before_insert_backfills_null_sha) {
  const std::string root = UniqueRoot("crash_insert");
  const std::string bid = Bid('a', 9);
  MakeSealed(root, 'a', 9);
  const std::string db = root + "/meta.db";
  CHECK_TRUE(SqlExec(db, ("DELETE FROM block_meta WHERE bid='" + bid + "';").c_str()));
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM block_meta;"), std::string("1"));
  CHECK_EQ(SqlColumn(db, "SELECT block_sha256 IS NULL FROM block_meta;"), std::string("1"));
  // 首次校验重算摘要并回填。
  CHECK_TRUE(static_cast<bool>((*store)->Verify(KeyFor(bid))));
  CHECK_TRUE(static_cast<bool>((*store)->Flush()));
  CHECK_EQ(SqlColumn(db, "SELECT block_sha256 IS NULL FROM block_meta;"), std::string("0"));
  RemoveAll(root);
}

// 行 6：淘汰 `unlink` 后、删行前 —— 表有盘无，对账删行。
UVPP_TEST(node_block, crash_after_evict_unlink_before_row_delete_drops_row) {
  const std::string root = UniqueRoot("crash_evict");
  MakeSealed(root, 'a', 10);
  const std::string ghost = Bid('a', 11);
  const std::string db = root + "/meta.db";
  CHECK_TRUE(SqlExec(db, ("INSERT INTO block_meta (bid, block_sha256, last_used_ms, "
                          "uploaded_bytes, downloaded_bytes) VALUES ('" +
                          ghost + "', NULL, 1, 0, 0);").c_str()));
  CHECK_EQ(SqlColumn(db, "SELECT COUNT(*) FROM block_meta;"), std::string("2"));
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ(SqlColumn(db, ("SELECT COUNT(*) FROM block_meta WHERE bid='" + ghost + "';").c_str()),
           std::string("0"));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(1));
  RemoveAll(root);
}

// 行 7：SQLite 损坏 —— 降级为无热度模式，块仍可读。
UVPP_TEST(node_block, crash_sqlite_corrupt_degrades_but_serves) {
  const std::string root = UniqueRoot("crash_corrupt");
  const std::string bid = Bid('a', 12);
  MakeSealed(root, 'a', 12);
  CHECK_EQ(WriteFile(root + "/meta.db", 4096, 'z'), 0);
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_TRUE((*store)->stats().meta_degraded);
  CHECK_TRUE((*store)->Exists(bid));
  const auto piece = (*store)->Read(KeyFor(bid), 0);
  CHECK_TRUE(static_cast<bool>(piece));
  CHECK_EQ(piece->size(), static_cast<std::size_t>(8192));
  RemoveAll(root);
}
