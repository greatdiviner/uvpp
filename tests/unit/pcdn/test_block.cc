// 块存储测试（uvpp::block::Store）。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace block = uvpp::block;
using uvpp::Result;

/// 临时根目录：`<tmp>/uvpp_block_<tag>_<pid>_<n>`。
std::string UniqueRoot(const char* tag) {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_block_";
  base += tag;
  base += "_";
  base += std::to_string(static_cast<long long>(uv_os_getpid()));
  base += "_";
  base += std::to_string(counter.fetch_add(1));
  return base;
}

int MakeDir(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_mkdir(nullptr, &request, path.c_str(), 0755, nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

int RemoveAll(const std::string& path) {
  std::vector<std::pair<std::string, bool>> children;
  {
    uv_fs_t request{};
    const int rc = uv_fs_scandir(nullptr, &request, path.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&request);
      return rc;
    }
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&request, &entry) != UV_EOF) {
      if (entry.name != nullptr) {
        children.emplace_back(entry.name, entry.type == UV_DIRENT_DIR);
      }
    }
    uv_fs_req_cleanup(&request);
  }
  for (const auto& child : children) {
    const std::string full = path + "/" + child.first;
    if (child.second) {
      RemoveAll(full);
    } else {
      uv_fs_t request{};
      uv_fs_unlink(nullptr, &request, full.c_str(), nullptr);
      uv_fs_req_cleanup(&request);
    }
  }
  uv_fs_t request{};
  uv_fs_rmdir(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return 0;
}

int WriteRawFile(const std::string& path, std::span<const std::byte> data) {
  uv_fs_t request{};
  const int fd = uv_fs_open(nullptr, &request, path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644, nullptr);
  uv_fs_req_cleanup(&request);
  if (fd < 0) {
    return fd;
  }
  uv_buf_t buffer = uv_buf_init(reinterpret_cast<char*>(const_cast<std::byte*>(data.data())),
                                static_cast<unsigned int>(data.size()));
  uv_fs_t write_request{};
  const int written = uv_fs_write(nullptr, &write_request, fd, &buffer, 1, -1, nullptr);
  uv_fs_req_cleanup(&write_request);
  uv_fs_t close_request{};
  uv_fs_close(nullptr, &close_request, fd, nullptr);
  uv_fs_req_cleanup(&close_request);
  return written < 0 ? written : 0;
}

int UnlinkFile(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_unlink(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

bool Exists(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_stat(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return rc == 0;
}

/// 数一个目录下的条目（不存在按 0 算）。
std::size_t CountEntries(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_scandir(nullptr, &request, path.c_str(), 0, nullptr);
  if (rc < 0) {
    uv_fs_req_cleanup(&request);
    return 0;
  }
  std::size_t count = 0;
  uv_dirent_t entry;
  while (uv_fs_scandir_next(&request, &entry) != UV_EOF) {
    ++count;
  }
  uv_fs_req_cleanup(&request);
  return count;
}

std::vector<std::byte> Bytes(std::uint8_t seed, std::size_t size) {
  std::vector<std::byte> out(size);
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::byte>((seed + i) & 0xFF);
  }
  return out;
}

std::string PieceName(uvpp::piece::Index index) {
  char name[16];
  std::snprintf(name, sizeof(name), "p%08u", static_cast<unsigned int>(index));
  return name;
}

std::string BlockDir(const std::string& root, uvpp::piece::Group group) {
  char name[17];
  std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(group));
  return root + "/blocks/" + name;
}

block::Options Options(const std::string& root) {
  block::Options options;
  options.root = root;
  options.algorithm = uvpp::hash::Algorithm::kXxh64;
  return options;
}

Result<std::string> DigestOf(const std::vector<std::vector<std::byte>>& pieces) {
  std::vector<std::byte> joined;
  for (const auto& piece : pieces) {
    joined.insert(joined.end(), piece.begin(), piece.end());
  }
  return uvpp::hash::Digest(uvpp::hash::Algorithm::kXxh64, joined);
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 写入 → 封块 → 读回：摘要与内容都对得上
// ---------------------------------------------------------------------------

UVPP_TEST(block, put_seal_read_roundtrip) {
  const std::string root = UniqueRoot("roundtrip");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  std::vector<std::vector<std::byte>> pieces;
  for (std::uint8_t i = 0; i < 3; ++i) {
    pieces.push_back(Bytes(static_cast<std::uint8_t>(i * 40), 32));
    CHECK_TRUE(static_cast<bool>(s.PutPiece(7, i, pieces.back(), 3)));
  }

  auto mid = s.Get(7);
  CHECK_TRUE(static_cast<bool>(mid));
  CHECK_EQ(mid->pieces, static_cast<std::uint32_t>(3));
  CHECK_EQ(mid->bytes, static_cast<std::uint64_t>(96));

  auto expected = DigestOf(pieces);
  CHECK_TRUE(static_cast<bool>(expected));
  auto sealed = s.Seal(7, std::span<const std::byte>(
                             reinterpret_cast<const std::byte*>(expected->data()), expected->size()));
  CHECK_TRUE(static_cast<bool>(sealed));
  CHECK_EQ(sealed.value(), expected.value());
  CHECK_TRUE(s.Sealed(7));
  CHECK_EQ(s.stats().seals, static_cast<std::uint64_t>(1));

  for (uvpp::piece::Index i = 0; i < 3; ++i) {
    auto data = s.Read(7, i);
    CHECK_TRUE(static_cast<bool>(data));
    CHECK_EQ(data->size(), pieces[i].size());
    CHECK_TRUE(std::memcmp(data->data(), pieces[i].data(), pieces[i].size()) == 0);
  }

  // 封过的块不再接受写入：封块是单向门。
  CHECK_EQ(s.PutPiece(7, 0, pieces[0]).error(), UV_EEXIST);

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 2. 半截块不可见：Read = UV_EAGAIN，不在可服务集合里
// ---------------------------------------------------------------------------

UVPP_TEST(block, partial_block_is_invisible) {
  const std::string root = UniqueRoot("partial");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  CHECK_TRUE(static_cast<bool>(s.PutPiece(1, 0, Bytes(1, 16), 3)));
  CHECK_TRUE(static_cast<bool>(s.PutPiece(1, 1, Bytes(2, 16), 3)));

  CHECK_FALSE(s.Sealed(1));
  CHECK_TRUE(s.List(block::State::kSealed).empty());
  CHECK_EQ(s.Read(1, 0).error(), UV_EAGAIN);
  CHECK_EQ(s.Read(1, 2).error(), UV_EAGAIN);
  // 片不齐时封块失败，但块仍是 kPartial（可以继续补，不是损坏）。
  CHECK_EQ(s.Seal(1).error(), UV_ENOENT);
  CHECK_EQ(static_cast<int>(s.Get(1)->state), static_cast<int>(block::State::kPartial));

  CHECK_TRUE(static_cast<bool>(s.PutPiece(1, 2, Bytes(3, 16), 3)));
  CHECK_TRUE(static_cast<bool>(s.Seal(1)));
  CHECK_TRUE(s.Sealed(1));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 3. 摘要不符：块进隔离区，索引里消失，计数 +1
// ---------------------------------------------------------------------------

UVPP_TEST(block, wrong_digest_quarantines_the_block) {
  const std::string root = UniqueRoot("baddigest");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  CHECK_TRUE(static_cast<bool>(s.PutPiece(9, 0, Bytes(5, 24), 1)));
  const std::vector<std::byte> wrong = Bytes(0xEE, 8);
  CHECK_EQ(s.Seal(9, wrong).error(), UV_EPROTO);
  CHECK_EQ(s.stats().corruptions, static_cast<std::uint64_t>(1));
  CHECK_EQ(s.Get(9).error(), UV_ENOENT);
  CHECK_EQ(s.size(), static_cast<std::size_t>(0));
  CHECK_EQ(CountEntries(root + "/quarantine"), static_cast<std::size_t>(1));
  CHECK_FALSE(Exists(BlockDir(root, 9)));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 4. 崩溃自愈：重开后半截块还在、片还在、能继续补完
// ---------------------------------------------------------------------------

UVPP_TEST(block, reopen_recovers_a_partial_block) {
  const std::string root = UniqueRoot("recover");
  std::vector<std::vector<std::byte>> pieces;
  for (std::uint8_t i = 0; i < 2; ++i) {
    pieces.push_back(Bytes(static_cast<std::uint8_t>(i * 20), 40));
  }
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
    for (std::uint8_t i = 0; i < 2; ++i) {
      CHECK_TRUE(static_cast<bool>((*store)->PutPiece(3, i, pieces[i], 3)));
    }
  }  // 模拟进程退出：没有任何"关库"调用，状态全靠磁盘

  auto reopened = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(reopened));
  block::Store& s = **reopened;
  CHECK_EQ(s.stats().resumed, static_cast<std::uint64_t>(1));
  CHECK_EQ(s.stats().orphans, static_cast<std::uint64_t>(0));
  auto info = s.Get(3);
  CHECK_TRUE(static_cast<bool>(info));
  CHECK_EQ(info->pieces, static_cast<std::uint32_t>(2));
  CHECK_EQ(info->expected_pieces, static_cast<std::uint32_t>(3));

  pieces.push_back(Bytes(0x77, 40));
  CHECK_TRUE(static_cast<bool>(s.PutPiece(3, 2, pieces.back(), 3)));
  auto expected = DigestOf(pieces);
  auto sealed = s.Seal(3, std::span<const std::byte>(
                             reinterpret_cast<const std::byte*>(expected->data()), expected->size()));
  CHECK_TRUE(static_cast<bool>(sealed));
  CHECK_TRUE(s.Sealed(3));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 5. 孤儿目录：有片无 meta → 隔离，绝不按"看起来像块"去服务
// ---------------------------------------------------------------------------

UVPP_TEST(block, orphan_directory_is_quarantined) {
  const std::string root = UniqueRoot("orphan");
  const std::string dir = BlockDir(root, 0x1234);
  CHECK_EQ(MakeDir(root), 0);
  CHECK_EQ(MakeDir(root + "/blocks"), 0);
  CHECK_EQ(MakeDir(dir), 0);
  CHECK_EQ(WriteRawFile(dir + "/" + PieceName(0), Bytes(1, 8)), 0);

  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  CHECK_EQ((*store)->stats().orphans, static_cast<std::uint64_t>(1));
  CHECK_EQ((*store)->size(), static_cast<std::size_t>(0));
  CHECK_EQ(CountEntries(root + "/quarantine"), static_cast<std::size_t>(1));
  CHECK_FALSE(Exists(dir));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 6. 已封块的片丢了：重开即判损坏（"标记已封"不等于"内容还在"）
// ---------------------------------------------------------------------------

UVPP_TEST(block, sealed_block_missing_a_piece_is_quarantined_on_open) {
  const std::string root = UniqueRoot("lostpiece");
  {
    auto store = block::Store::Open(Options(root));
    CHECK_TRUE(static_cast<bool>(store));
    for (std::uint8_t i = 0; i < 2; ++i) {
      CHECK_TRUE(static_cast<bool>((*store)->PutPiece(4, i, Bytes(i, 16), 2)));
    }
    CHECK_TRUE(static_cast<bool>((*store)->Seal(4)));
  }
  CHECK_EQ(UnlinkFile(BlockDir(root, 4) + "/" + PieceName(1)), 0);

  auto reopened = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(reopened));
  CHECK_EQ((*reopened)->stats().corruptions, static_cast<std::uint64_t>(1));
  CHECK_EQ((*reopened)->Get(4).error(), UV_ENOENT);
  CHECK_EQ(CountEntries(root + "/quarantine"), static_cast<std::size_t>(1));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 7. 配额：块数上限 + LRU，淘汰最久没被用的已封块
// ---------------------------------------------------------------------------

UVPP_TEST(block, quota_evicts_the_least_recently_used_sealed_block) {
  const std::string root = UniqueRoot("quota");
  block::Options options = Options(root);
  options.max_blocks = 2;
  auto store = block::Store::Open(options);
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  for (block::Group group = 1; group <= 3; ++group) {
    CHECK_TRUE(static_cast<bool>(s.PutPiece(group, 0, Bytes(static_cast<std::uint8_t>(group), 16), 1)));
    CHECK_TRUE(static_cast<bool>(s.Seal(group)));
    s.Touch(group);
    uv_sleep(2);  // 让 last_used 有可见差异（毫秒级足够，LRU 只要严格序）
  }

  CHECK_EQ(s.size(), static_cast<std::size_t>(2));
  CHECK_EQ(s.stats().evictions, static_cast<std::uint64_t>(1));
  CHECK_EQ(s.Get(1).error(), UV_ENOENT);  // 最久没用的先走
  CHECK_TRUE(s.Sealed(2));
  CHECK_TRUE(s.Sealed(3));
  CHECK_FALSE(Exists(BlockDir(root, 1)));

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 8. 显式删除：目录消失、索引消失、再删一次是 UV_ENOENT
// ---------------------------------------------------------------------------

UVPP_TEST(block, erase_removes_the_directory_and_the_index_entry) {
  const std::string root = UniqueRoot("erase");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  CHECK_TRUE(static_cast<bool>(s.PutPiece(8, 0, Bytes(3, 8), 1)));
  CHECK_TRUE(static_cast<bool>(s.Seal(8)));
  CHECK_TRUE(Exists(BlockDir(root, 8)));

  CHECK_TRUE(static_cast<bool>(s.Erase(8)));
  CHECK_FALSE(Exists(BlockDir(root, 8)));
  CHECK_EQ(s.Get(8).error(), UV_ENOENT);
  CHECK_EQ(s.stats().erases, static_cast<std::uint64_t>(1));
  CHECK_EQ(s.Erase(8).error(), UV_ENOENT);

  RemoveAll(root);
}

// ---------------------------------------------------------------------------
// 9. Verify：位翻转之后重算摘要能抓住它（启动时不重算，按需校验）
// ---------------------------------------------------------------------------

UVPP_TEST(block, verify_catches_a_bit_flip) {
  const std::string root = UniqueRoot("verify");
  auto store = block::Store::Open(Options(root));
  CHECK_TRUE(static_cast<bool>(store));
  block::Store& s = **store;

  CHECK_TRUE(static_cast<bool>(s.PutPiece(11, 0, Bytes(0x10, 32), 2)));
  CHECK_TRUE(static_cast<bool>(s.PutPiece(11, 1, Bytes(0x20, 32), 2)));
  CHECK_TRUE(static_cast<bool>(s.Seal(11)));
  CHECK_TRUE(static_cast<bool>(s.Verify(11)));  // 干净数据能过

  // 直接改盘上的片：绕过 Store（模拟磁盘位翻转 / 外部篡改）。
  const std::string path = BlockDir(root, 11) + "/" + PieceName(1);
  CHECK_EQ(WriteRawFile(path, Bytes(0x7F, 32)), 0);

  CHECK_EQ(s.Verify(11).error(), UV_EPROTO);
  CHECK_EQ(s.stats().corruptions, static_cast<std::uint64_t>(1));
  CHECK_EQ(s.Get(11).error(), UV_ENOENT);
  CHECK_EQ(CountEntries(root + "/quarantine"), static_cast<std::size_t>(1));

  RemoveAll(root);
}
