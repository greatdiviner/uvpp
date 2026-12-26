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

}  // namespace

// ===========================================================================
// 标识（8 条）
// ===========================================================================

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
