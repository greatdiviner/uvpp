// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/block.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <uv.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
constexpr int kSysDirMode = _S_IFDIR;
#else
#include <fcntl.h>
#include <sys/stat.h>
constexpr int kSysDirMode = S_IFDIR;
#endif

namespace uvpp {
namespace block {
namespace {

#if defined(_WIN32)
constexpr int kSysReadOnly = _O_RDONLY;
constexpr int kSysWriteCreate = _O_WRONLY | _O_CREAT | _O_TRUNC;
#else
constexpr int kSysReadOnly = O_RDONLY;
constexpr int kSysWriteCreate = O_WRONLY | O_CREAT | O_TRUNC;
#endif

/// 片/元数据的临时名后缀：所有"写到一半"的东西都以它结尾，扫描时一律忽略。
constexpr char kTempSuffix[] = ".tmp";
/// meta 文件名。
constexpr char kMetaName[] = "meta";
/// 片文件名前缀（后接 8 位十进制序号）。
constexpr char kPiecePrefix[] = "p";
constexpr char kMetaMagic[4] = {'U', 'V', 'P', 'B'};
constexpr std::uint8_t kMetaVersion = 1;
/// 固定头：magic(4) + ver(1) + state(1) + rsv(2) + expected(4) + digest_len(4) + bytes(8) + last_used(8)
constexpr std::size_t kMetaFixed = 32;
/// 尾校验（XXH64）。
constexpr std::size_t kMetaTail = 8;
constexpr std::size_t kHashChunk = 64 * 1024;

std::string Join(const std::string& dir, const std::string& name) {
  if (dir.empty()) {
    return name;
  }
  const char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\') {
    return dir + name;
  }
  return dir + "/" + name;
}

std::string Hex16(std::uint64_t value) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = kDigits[value & 0xF];
    value >>= 4;
  }
  return out;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool ParseHex16(const char* text, std::uint64_t* out) {
  std::uint64_t value = 0;
  for (int i = 0; i < 16; ++i) {
    const int digit = HexDigit(text[i]);
    if (digit < 0) return false;
    value = (value << 4) | static_cast<std::uint64_t>(digit);
  }
  *out = value;
  return text[16] == '\0';
}

int MkdirOnce(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_mkdir(nullptr, &request, path.c_str(), 0755, nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

/// mkdir -p。"已经存在"不是错误，这是幂等的前提。
int EnsureDir(const std::string& path) {
  if (path.empty()) {
    return UV_EINVAL;
  }
  int rc = MkdirOnce(path);
  if (rc == 0 || rc == UV_EEXIST) {
    return 0;
  }
  if (rc != UV_ENOENT) {
    return rc;
  }
  const std::size_t sep = path.find_last_of("/\\");
  if (sep == std::string::npos) {
    return rc;
  }
  std::string parent = path.substr(0, sep);
  if (parent.empty()) {
    parent = path.substr(0, 1);  // "/" 或 "\\"
  } else if (parent.size() == 2 && parent[1] == ':') {
    parent += '/';  // Windows 盘符根
  }
  const int parent_rc = EnsureDir(parent);
  if (parent_rc != 0) {
    return parent_rc;
  }
  rc = MkdirOnce(path);
  return (rc == 0 || rc == UV_EEXIST) ? 0 : rc;
}

int RmdirOnce(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_rmdir(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

int UnlinkOnce(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_unlink(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

int RenamePath(const std::string& from, const std::string& to) {
  uv_fs_t request{};
  const int rc = uv_fs_rename(nullptr, &request, from.c_str(), to.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return rc;
}

/// 先 scandir（名字抄出来再 cleanup：`ent.name` 的有效期只到 cleanup），再逐个删。
int RemoveTree(const std::string& path) {
  std::vector<std::pair<std::string, bool>> children;  // (名字, 是否目录)
  {
    uv_fs_t request{};
    const int rc = uv_fs_scandir(nullptr, &request, path.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&request);
      return rc == UV_ENOENT ? 0 : rc;
    }
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&request, &entry) != UV_EOF) {
      const std::string name = entry.name != nullptr ? entry.name : "";
      if (name.empty()) continue;
      bool is_dir = entry.type == UV_DIRENT_DIR;
      if (entry.type == UV_DIRENT_UNKNOWN) {
        uv_fs_t stat_request{};
        const std::string child = Join(path, name);
        if (uv_fs_stat(nullptr, &stat_request, child.c_str(), nullptr) == 0) {
          is_dir = (stat_request.statbuf.st_mode & kSysDirMode) == kSysDirMode;
        }
        uv_fs_req_cleanup(&stat_request);
      }
      children.emplace_back(name, is_dir);
    }
    uv_fs_req_cleanup(&request);
  }
  int first_error = 0;
  for (const auto& child : children) {
    const std::string full = Join(path, child.first);
    const int rc = child.second ? RemoveTree(full) : UnlinkOnce(full);
    if (rc != 0 && rc != UV_ENOENT && first_error == 0) {
      first_error = rc;
    }
  }
  const int rc = RmdirOnce(path);
  if (rc != 0 && rc != UV_ENOENT && first_error == 0) {
    first_error = rc;
  }
  return first_error;
}

int OpenFile(const std::string& path, int flags, int* fd) {
  uv_fs_t request{};
  const int rc = uv_fs_open(nullptr, &request, path.c_str(), flags, 0644, nullptr);
  uv_fs_req_cleanup(&request);
  if (rc < 0) {
    return rc;
  }
  *fd = rc;
  return 0;
}

void CloseFd(int fd) {
  uv_fs_t request{};
  uv_fs_close(nullptr, &request, fd, nullptr);
  uv_fs_req_cleanup(&request);
}

int WriteAll(int fd, std::span<const std::byte> data) {
  std::size_t offset = 0;
  while (offset < data.size()) {
    uv_buf_t buffer = uv_buf_init(reinterpret_cast<char*>(const_cast<std::byte*>(data.data() + offset)),
                                  static_cast<unsigned int>(data.size() - offset));
    uv_fs_t request{};
    const int rc = uv_fs_write(nullptr, &request, fd, &buffer, 1, -1, nullptr);
    uv_fs_req_cleanup(&request);
    if (rc < 0) {
      return rc;
    }
    if (rc == 0) {
      return UV_EIO;
    }
    offset += static_cast<std::size_t>(rc);
  }
  return 0;
}

/// 写临时文件再 rename：任何时刻磁盘上的正式文件要么是旧的、要么是新的，不会是半个。
int WriteFileAtomic(const std::string& path, std::span<const std::byte> data, bool sync_to_disk) {
  const std::string temp = path + kTempSuffix;
  int fd = -1;
  int rc = OpenFile(temp, kSysWriteCreate, &fd);
  if (rc != 0) {
    return rc;
  }
  rc = WriteAll(fd, data);
  if (rc == 0 && sync_to_disk) {
    uv_fs_t request{};
    const int sync_rc = uv_fs_fsync(nullptr, &request, fd, nullptr);
    uv_fs_req_cleanup(&request);
    if (sync_rc != 0) {
      rc = sync_rc;
    }
  }
  CloseFd(fd);
  if (rc != 0) {
    UnlinkOnce(temp);
    return rc;
  }
  rc = RenamePath(temp, path);
  if (rc != 0) {
    UnlinkOnce(temp);
  }
  return rc;
}

int ReadFileWhole(const std::string& path, std::vector<std::byte>* out) {
  int fd = -1;
  int rc = OpenFile(path, kSysReadOnly, &fd);
  if (rc != 0) {
    return rc;
  }
  uv_fs_t stat_request{};
  if (uv_fs_fstat(nullptr, &stat_request, fd, nullptr) != 0) {
    uv_fs_req_cleanup(&stat_request);
    CloseFd(fd);
    return UV_EIO;
  }
  const std::uint64_t size = static_cast<std::uint64_t>(stat_request.statbuf.st_size);
  uv_fs_req_cleanup(&stat_request);
  if (size > (64ull << 30)) {  // 单片 64 GiB：不是片，是调用方把整块写进了一片
    CloseFd(fd);
    return UV_EFBIG;
  }
  out->assign(static_cast<std::size_t>(size), std::byte{0});
  std::size_t offset = 0;
  while (offset < out->size()) {
    uv_buf_t buffer = uv_buf_init(reinterpret_cast<char*>(out->data() + offset),
                                  static_cast<unsigned int>(out->size() - offset));
    uv_fs_t request{};
    const int read_rc = uv_fs_read(nullptr, &request, fd, &buffer, 1, -1, nullptr);
    uv_fs_req_cleanup(&request);
    if (read_rc < 0) {
      CloseFd(fd);
      return read_rc;
    }
    if (read_rc == 0) {
      break;  // 文件在 stat 之后被截短：按实际读到的算
    }
    offset += static_cast<std::size_t>(read_rc);
  }
  out->resize(offset);
  CloseFd(fd);
  return 0;
}

/// 流式喂摘要（64 KiB 一块），同时把字节数报出来。
int HashFile(const std::string& path, hash::Hasher* hasher, std::uint64_t* size_out) {
  int fd = -1;
  const int rc = OpenFile(path, kSysReadOnly, &fd);
  if (rc != 0) {
    return rc;
  }
  std::vector<std::byte> chunk(kHashChunk);
  std::uint64_t total = 0;
  for (;;) {
    uv_buf_t buffer = uv_buf_init(reinterpret_cast<char*>(chunk.data()),
                                  static_cast<unsigned int>(chunk.size()));
    uv_fs_t request{};
    const int read_rc = uv_fs_read(nullptr, &request, fd, &buffer, 1, -1, nullptr);
    uv_fs_req_cleanup(&request);
    if (read_rc < 0) {
      CloseFd(fd);
      return read_rc;
    }
    if (read_rc == 0) {
      break;
    }
    const auto view = std::span<const std::byte>(chunk.data(), static_cast<std::size_t>(read_rc));
    const Result<void> fed = hasher->Update(view);
    if (!fed) {
      CloseFd(fd);
      return fed.error();
    }
    total += static_cast<std::uint64_t>(read_rc);
  }
  CloseFd(fd);
  if (size_out != nullptr) {
    *size_out = total;
  }
  return 0;
}

void PutU32(std::vector<std::byte>* out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFF));
  }
}

void PutU64(std::vector<std::byte>* out, std::uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    out->push_back(static_cast<std::byte>((value >> (8 * i)) & 0xFF));
  }
}

std::uint32_t GetU32(const std::byte* data) {
  std::uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(data[i]) << (8 * i);
  }
  return value;
}

std::uint64_t GetU64(const std::byte* data) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(data[i]) << (8 * i);
  }
  return value;
}

struct Meta {
  State state = State::kPartial;
  std::uint32_t expected_pieces = 0;
  std::uint64_t bytes = 0;
  std::uint64_t last_used = 0;
  std::string digest;
};

int EncodeMeta(const Meta& meta, std::vector<std::byte>* out) {
  out->clear();
  out->reserve(kMetaFixed + meta.digest.size() + kMetaTail);
  for (char c : kMetaMagic) {
    out->push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }
  out->push_back(static_cast<std::byte>(kMetaVersion));
  out->push_back(static_cast<std::byte>(meta.state));
  out->push_back(std::byte{0});
  out->push_back(std::byte{0});
  PutU32(out, meta.expected_pieces);
  PutU32(out, static_cast<std::uint32_t>(meta.digest.size()));
  PutU64(out, meta.bytes);
  PutU64(out, meta.last_used);
  for (char c : meta.digest) {
    out->push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }
  const Result<std::uint64_t> tail = hash::Xxh64Sum(std::span<const std::byte>(*out));
  if (!tail) {
    return tail.error();
  }
  PutU64(out, tail.value());
  return 0;
}

/// 解码：任何不自洽（短、magic 不对、版本不认识、长度对不上、尾校验不符）都返回 false。
/// "半截 meta"与"没有 meta"同等对待——宁可把一个块当孤儿，也不要按半截状态服务。
bool DecodeMeta(std::span<const std::byte> bytes, Meta* out) {
  if (bytes.size() < kMetaFixed + kMetaTail) {
    return false;
  }
  for (std::size_t i = 0; i < sizeof(kMetaMagic); ++i) {
    if (bytes[i] != static_cast<std::byte>(static_cast<unsigned char>(kMetaMagic[i]))) {
      return false;
    }
  }
  if (std::to_integer<std::uint8_t>(bytes[4]) != kMetaVersion) {
    return false;
  }
  const auto raw_state = std::to_integer<std::uint8_t>(bytes[5]);
  if (raw_state > static_cast<std::uint8_t>(State::kCorrupt)) {
    return false;
  }
  const std::uint32_t digest_len = GetU32(bytes.data() + 12);
  if (bytes.size() != kMetaFixed + digest_len + kMetaTail) {
    return false;
  }
  const Result<std::uint64_t> tail =
      hash::Xxh64Sum(bytes.first(bytes.size() - kMetaTail));
  if (!tail) {
    return false;
  }
  if (tail.value() != GetU64(bytes.data() + bytes.size() - kMetaTail)) {
    return false;
  }
  out->state = static_cast<State>(raw_state);
  out->expected_pieces = GetU32(bytes.data() + 8);
  out->bytes = GetU64(bytes.data() + 16);
  out->last_used = GetU64(bytes.data() + 24);
  out->digest.assign(reinterpret_cast<const char*>(bytes.data() + kMetaFixed), digest_len);
  return true;
}

/// 隔离区目录名的序号：同一块可能被隔离多次（隔离、重下、再坏），名字必须唯一。
std::atomic<std::uint64_t> g_quarantine_seq{0};

}  // namespace

const char* Name(State state) noexcept {
  switch (state) {
    case State::kPartial:
      return "partial";
    case State::kSealed:
      return "sealed";
    case State::kCorrupt:
      return "corrupt";
  }
  return "unknown";
}

struct Store::Impl {
  struct Entry {
    Info info;
    std::uint64_t last_used = 0;
    std::map<Index, std::uint64_t> pieces;  // 序号 → 字节数
  };

  Options options;
  mutable Stats stats;
  std::map<Group, Entry> blocks;
  std::string blocks_dir;
  std::string quarantine_dir;

  std::string BlockDir(Group group) const { return Join(blocks_dir, Hex16(group)); }
  std::string PiecePath(Group group, Index index) const {
    char name[16];
    std::snprintf(name, sizeof(name), "%s%08u", kPiecePrefix, static_cast<unsigned int>(index));
    return Join(BlockDir(group), name);
  }

  int WriteMeta(Group group, const Entry& entry) {
    Meta meta;
    meta.state = entry.info.state;
    meta.expected_pieces = entry.info.expected_pieces;
    meta.bytes = entry.info.bytes;
    meta.last_used = entry.last_used;
    meta.digest = entry.info.digest;
    std::vector<std::byte> blob;
    const int rc = EncodeMeta(meta, &blob);
    if (rc != 0) {
      return rc;
    }
    // meta 是唯一真相，值得一次 fsync（一块一次，不是一片一次）。
    return WriteFileAtomic(Join(BlockDir(group), kMetaName), blob, /*sync_to_disk=*/true);
  }

  /// 扫描块目录里的片文件，重建 `pieces` / `bytes`。扫描期间忽略 `*.tmp`。
  int ScanPieces(Group group, Entry* entry) const {
    entry->pieces.clear();
    entry->info.bytes = 0;
    uv_fs_t request{};
    const std::string dir = BlockDir(group);
    const int rc = uv_fs_scandir(nullptr, &request, dir.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&request);
      return rc == UV_ENOENT ? 0 : rc;
    }
    std::vector<std::pair<Index, std::string>> found;
    uv_dirent_t dirent;
    while (uv_fs_scandir_next(&request, &dirent) != UV_EOF) {
      const std::string name = dirent.name != nullptr ? dirent.name : "";
      if (name.size() != 9 || name[0] != kPiecePrefix[0]) {
        continue;
      }
      bool digits = true;
      Index index = 0;
      for (std::size_t i = 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
          digits = false;
          break;
        }
        index = index * 10 + static_cast<Index>(name[i] - '0');
      }
      if (!digits) {
        continue;
      }
      found.emplace_back(index, name);
    }
    uv_fs_req_cleanup(&request);

    for (const auto& item : found) {
      uv_fs_t stat_request{};
      const std::string path = Join(dir, item.second);
      std::uint64_t size = 0;
      if (uv_fs_stat(nullptr, &stat_request, path.c_str(), nullptr) == 0) {
        size = static_cast<std::uint64_t>(stat_request.statbuf.st_size);
      }
      uv_fs_req_cleanup(&stat_request);
      entry->pieces[item.first] = size;
      entry->info.bytes += size;
    }
    entry->info.pieces = static_cast<std::uint32_t>(entry->pieces.size());
    return 0;
  }

  /// 挪进隔离区。挪失败（例如目录已被手工删掉）也不影响索引：错误只在 stats 里体现。
  int Quarantine(Group group) {
    const std::string from = BlockDir(group);
    const std::uint64_t seq = g_quarantine_seq.fetch_add(1);
    const std::string to = Join(quarantine_dir, Hex16(group) + "-" + std::to_string(seq));
    int rc = RenamePath(from, to);
    if (rc != 0) {
      rc = RemoveTree(from);
      if (rc != 0) {
        ++stats.io_errors;
        return rc;
      }
    }
    blocks.erase(group);
    return 0;
  }

  void RecoverOne(const std::string& name) {
    std::uint64_t group = 0;
    if (!ParseHex16(name.c_str(), &group)) {
      // 不是块目录（名字不是 16 位十六进制）：不动它。
      return;
    }
    Entry entry;
    entry.info.group = group;

    std::vector<std::byte> meta_bytes;
    const int meta_rc = ReadFileWhole(Join(Join(blocks_dir, name), kMetaName), &meta_bytes);
    Meta meta;
    if (meta_rc != 0 || !DecodeMeta(std::span<const std::byte>(meta_bytes), &meta)) {
      ++stats.orphans;
      const std::string from = Join(blocks_dir, name);
      const std::string to = Join(quarantine_dir, name + "-" + std::to_string(g_quarantine_seq.fetch_add(1)));
      if (RenamePath(from, to) != 0 && RemoveTree(from) != 0) {
        ++stats.io_errors;
      }
      return;
    }

    entry.info.state = meta.state;
    entry.info.expected_pieces = meta.expected_pieces;
    entry.info.digest = meta.digest;
    entry.last_used = meta.last_used;
    if (ScanPieces(group, &entry) != 0) {
      ++stats.io_errors;
      return;
    }

    switch (meta.state) {
      case State::kPartial:
        // 崩溃现场：片是可信的（rename 原子），继续补片或封块都行。
        ++stats.resumed;
        break;
      case State::kSealed:
        if (meta.expected_pieces != 0 &&
            entry.info.pieces != meta.expected_pieces) {
          // "标记已封"不等于"内容还在"：片少了一片就必须进隔离，不能服务半块。
          ++stats.corruptions;
          entry.info.state = State::kCorrupt;
          blocks[group] = std::move(entry);
          Quarantine(group);
          return;
        }
        break;
      case State::kCorrupt:
        ++stats.corruptions;
        blocks[group] = std::move(entry);
        Quarantine(group);
        return;
      default:
        break;
    }
    blocks[group] = std::move(entry);
  }

  void EraseEntry(std::map<Group, Entry>::iterator it, bool count_eviction) {
    const std::uint64_t taken = it->second.info.bytes;
    const Group group = it->first;
    const int rc = RemoveTree(BlockDir(group));
    if (rc != 0) {
      ++stats.io_errors;
    }
    blocks.erase(it);
    if (count_eviction) {
      ++stats.evictions;
      stats.evicted_bytes += taken;
    }
  }

  /// 配额收口：先淘汰最久没用的 `kSealed`（可服务价值已让位于空间），
  /// 只剩半截块时才淘汰半截块（它最没有价值，但淘汰等于白下载）。
  /// `protected_group` 是本次操作刚写的块：绝不淘汰自己刚写的那一块。
  void EvictToFit(Group protected_group, bool protect) {
    auto over_quota = [this]() {
      if (options.max_blocks != 0 && blocks.size() > options.max_blocks) {
        return true;
      }
      return options.max_bytes != 0 && TotalBytes() > options.max_bytes;
    };
    while (over_quota()) {
      auto victim = blocks.end();
      std::uint64_t best = 0;
      for (auto it = blocks.begin(); it != blocks.end(); ++it) {
        if (protect && it->first == protected_group) {
          continue;
        }
        if (it->second.info.state != State::kSealed) {
          continue;
        }
        if (victim == blocks.end() || it->second.last_used < best) {
          victim = it;
          best = it->second.last_used;
        }
      }
      if (victim == blocks.end()) {
        for (auto it = blocks.begin(); it != blocks.end(); ++it) {
          if (protect && it->first == protected_group) {
            continue;
          }
          if (victim == blocks.end() || it->second.last_used < best) {
            victim = it;
            best = it->second.last_used;
          }
        }
      }
      if (victim == blocks.end()) {
        return;  // 只剩受保护的那一块：配额无法满足，宁可超一点
      }
      EraseEntry(victim, /*count_eviction=*/true);
    }
  }

  std::uint64_t TotalBytes() const {
    std::uint64_t total = 0;
    for (const auto& item : blocks) {
      total += item.second.info.bytes;
    }
    return total;
  }

  Info Snapshot(const Entry& entry) const {
    Info info = entry.info;
    info.pieces = static_cast<std::uint32_t>(entry.pieces.size());
    return info;
  }
};

Store::Store(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

Store::~Store() = default;

Result<std::unique_ptr<Store>> Store::Open(Options options) {
  if (options.root.empty()) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->options = std::move(options);
  impl->blocks_dir = Join(impl->options.root, "blocks");
  impl->quarantine_dir = Join(impl->options.root, "quarantine");

  for (const std::string* dir : {&impl->options.root, &impl->blocks_dir, &impl->quarantine_dir}) {
    const int rc = EnsureDir(*dir);
    if (rc != 0) {
      return Error(rc);
    }
  }

  std::vector<std::string> names;
  {
    uv_fs_t request{};
    const int rc = uv_fs_scandir(nullptr, &request, impl->blocks_dir.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&request);
      return Error(rc);
    }
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&request, &entry) != UV_EOF) {
      if (entry.name != nullptr) {
        names.emplace_back(entry.name);
      }
    }
    uv_fs_req_cleanup(&request);
  }
  std::sort(names.begin(), names.end());  // 稳定顺序：恢复结果与目录返回顺序无关
  for (const std::string& name : names) {
    impl->RecoverOne(name);
  }
  impl->EvictToFit(0, /*protect=*/false);
  return std::unique_ptr<Store>(new Store(std::move(impl)));
}

const Options& Store::options() const noexcept { return impl_->options; }
const Stats& Store::stats() const noexcept { return impl_->stats; }
void Store::ResetStats() noexcept { impl_->stats = Stats{}; }

std::size_t Store::size() const noexcept { return impl_->blocks.size(); }
std::uint64_t Store::bytes() const noexcept { return impl_->TotalBytes(); }

Result<Info> Store::Get(Group group) const {
  const auto it = impl_->blocks.find(group);
  if (it == impl_->blocks.end()) {
    return Error(UV_ENOENT);
  }
  return impl_->Snapshot(it->second);
}

std::vector<Info> Store::List() const {
  std::vector<Info> out;
  out.reserve(impl_->blocks.size());
  for (const auto& item : impl_->blocks) {
    out.push_back(impl_->Snapshot(item.second));
  }
  return out;
}

std::vector<Info> Store::List(State state) const {
  std::vector<Info> out;
  for (const auto& item : impl_->blocks) {
    if (item.second.info.state == state) {
      out.push_back(impl_->Snapshot(item.second));
    }
  }
  return out;
}

bool Store::Sealed(Group group) const noexcept {
  const auto it = impl_->blocks.find(group);
  return it != impl_->blocks.end() && it->second.info.state == State::kSealed;
}

Result<void> Store::PutPiece(Group group, Index index, std::span<const std::byte> data,
                             std::uint32_t expected_pieces) {
  auto it = impl_->blocks.find(group);
  const bool created = it == impl_->blocks.end();
  if (created) {
    Impl::Entry entry;
    entry.info.group = group;
    entry.info.state = State::kPartial;
    entry.info.expected_pieces = expected_pieces;
    entry.last_used = MonotonicNanos();
    it = impl_->blocks.emplace(group, std::move(entry)).first;
    const int dir_rc = EnsureDir(impl_->BlockDir(group));
    if (dir_rc != 0) {
      impl_->blocks.erase(it);
      ++impl_->stats.io_errors;
      return Error(dir_rc);
    }
    // meta 立刻落一份：没有 meta 的目录在重启时只能当孤儿隔离，那等于每次
    // 崩溃都丢掉全部在途块。写下第一片之前就把"我是谁、我要几片"钉在磁盘上。
    if (it->second.info.expected_pieces != 0) {
      const int meta_rc = impl_->WriteMeta(group, it->second);
      if (meta_rc != 0) {
        RemoveTree(impl_->BlockDir(group));
        impl_->blocks.erase(it);
        ++impl_->stats.io_errors;
        return Error(meta_rc);
      }
    }
  }
  if (it->second.info.state == State::kSealed) {
    // 封块是单向门：块一旦可服务，改它就必须整块重来（否则索引与 disk 会分叉）。
    return Error(UV_EEXIST);
  }
  if (expected_pieces != 0 && it->second.info.expected_pieces != expected_pieces) {
    it->second.info.expected_pieces = expected_pieces;
    const int meta_rc = impl_->WriteMeta(group, it->second);
    if (meta_rc != 0) {
      ++impl_->stats.io_errors;
      return Error(meta_rc);
    }
  }

  const int rc = WriteFileAtomic(impl_->PiecePath(group, index), data, /*sync_to_disk=*/false);
  if (rc != 0) {
    ++impl_->stats.io_errors;
    return Error(rc);
  }
  const std::uint64_t size = static_cast<std::uint64_t>(data.size());
  const auto existing = it->second.pieces.find(index);
  if (existing != it->second.pieces.end()) {
    it->second.info.bytes -= existing->second;
  }
  it->second.pieces[index] = size;
  it->second.info.bytes += size;
  it->second.info.pieces = static_cast<std::uint32_t>(it->second.pieces.size());
  it->second.last_used = MonotonicNanos();
  ++impl_->stats.puts;

  impl_->EvictToFit(group, /*protect=*/true);
  return Result<void>();
}

Result<std::string> Store::Seal(Group group, std::span<const std::byte> expected_digest) {
  auto it = impl_->blocks.find(group);
  if (it == impl_->blocks.end()) {
    return Error(UV_ENOENT);
  }
  if (it->second.info.state == State::kSealed) {
    return it->second.info.digest;
  }
  const std::uint32_t count = static_cast<std::uint32_t>(it->second.pieces.size());
  const bool contiguous = [&]() {
    Index expect = 0;
    for (const auto& piece : it->second.pieces) {
      if (piece.first != expect) {
        return false;
      }
      ++expect;
    }
    return true;
  }();
  if (!contiguous || (it->second.info.expected_pieces != 0 && count != it->second.info.expected_pieces)) {
    // 片不齐/序号有洞：块仍是 kPartial，可以继续补——这不是损坏，是"还没下完"。
    return Error(UV_ENOENT);
  }

  const Result<std::unique_ptr<hash::Hasher>> made = hash::Create(impl_->options.algorithm);
  if (!made) {
    return Error(made.error());
  }
  hash::Hasher* hasher = made.value().get();
  for (Index index = 0; index < count; ++index) {
    const int rc = HashFile(impl_->PiecePath(group, index), hasher, nullptr);
    if (rc != 0) {
      ++impl_->stats.io_errors;
      return Error(rc);
    }
  }
  Result<std::string> finished = hasher->Finish();
  if (!finished) {
    return Error(finished.error());
  }
  std::string digest = std::move(finished.value());

  const bool digest_matches =
      expected_digest.empty() ||
      (expected_digest.size() == digest.size() &&
       std::memcmp(expected_digest.data(), digest.data(), digest.size()) == 0);
  if (!digest_matches) {
    ++impl_->stats.corruptions;
    impl_->Quarantine(group);
    return Error(UV_EPROTO);
  }

  it = impl_->blocks.find(group);
  it->second.info.state = State::kSealed;
  it->second.info.digest = digest;
  it->second.last_used = MonotonicNanos();
  const int meta_rc = impl_->WriteMeta(group, it->second);
  if (meta_rc != 0) {
    ++impl_->stats.io_errors;
    return Error(meta_rc);
  }
  ++impl_->stats.seals;
  impl_->EvictToFit(group, /*protect=*/true);
  return digest;
}

Result<void> Store::Verify(Group group) {
  auto it = impl_->blocks.find(group);
  if (it == impl_->blocks.end()) {
    return Error(UV_ENOENT);
  }
  if (it->second.info.state != State::kSealed) {
    return Error(UV_EAGAIN);
  }
  const Result<std::unique_ptr<hash::Hasher>> made = hash::Create(impl_->options.algorithm);
  if (!made) {
    return Error(made.error());
  }
  hash::Hasher* hasher = made.value().get();
  Index index = 0;
  for (const auto& piece : it->second.pieces) {
    (void)piece;
    const int rc = HashFile(impl_->PiecePath(group, index), hasher, nullptr);
    if (rc != 0) {
      ++impl_->stats.io_errors;
      return Error(rc);
    }
    ++index;
  }
  Result<std::string> finished = hasher->Finish();
  if (!finished) {
    return Error(finished.error());
  }
  if (finished.value() != it->second.info.digest) {
    ++impl_->stats.corruptions;
    impl_->Quarantine(group);
    return Error(UV_EPROTO);
  }
  return Result<void>();
}

Result<std::vector<std::byte>> Store::Read(Group group, Index index) const {
  const auto it = impl_->blocks.find(group);
  if (it == impl_->blocks.end()) {
    return Error(UV_ENOENT);
  }
  if (it->second.info.state != State::kSealed) {
    // 半截块"不可见"：既不是不存在，也不是可服务——这是 UV_EAGAIN 而不是 UV_ENOENT。
    return Error(UV_EAGAIN);
  }
  if (it->second.pieces.find(index) == it->second.pieces.end()) {
    return Error(UV_ENOENT);
  }
  std::vector<std::byte> data;
  const int rc = ReadFileWhole(impl_->PiecePath(group, index), &data);
  if (rc != 0) {
    impl_->stats.io_errors += 1;
    return Error(rc);
  }
  return data;
}

Result<void> Store::Erase(Group group) {
  const auto it = impl_->blocks.find(group);
  if (it == impl_->blocks.end()) {
    return Error(UV_ENOENT);
  }
  const int rc = RemoveTree(impl_->BlockDir(group));
  if (rc != 0) {
    ++impl_->stats.io_errors;
    return Error(rc);
  }
  impl_->blocks.erase(it);
  ++impl_->stats.erases;
  return Result<void>();
}

void Store::Touch(Group group) noexcept {
  const auto it = impl_->blocks.find(group);
  if (it != impl_->blocks.end()) {
    it->second.last_used = MonotonicNanos();
  }
}

}  // namespace block
}  // namespace uvpp
