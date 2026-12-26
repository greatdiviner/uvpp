// PCDN 节点块缓存（NB1：BlockKey / 目录布局 / version / 启动扫描 / 旧布局清理）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/block.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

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

struct Store::Impl {
  Options options;
  Stats stats;
  std::map<std::string, std::uint64_t, std::less<>> index;  // bid -> bytes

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
  return std::unique_ptr<Store>(new Store(std::move(impl)));
}

Store::Store(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Store::~Store() = default;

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
  const auto it = impl_->index.find(bid);
  if (it == impl_->index.end()) {
    return Error(UV_ENOENT);
  }
  Info info;
  info.bid = std::string(bid);
  info.bytes = it->second;
  info.block_sha256.clear();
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
Result<void> Store::Verify(const BlockKey&) { return Error(UV_ENOTSUP); }
Result<std::vector<std::byte>> Store::Read(const BlockKey&, Index) const {
  return Error(UV_ENOTSUP);
}
Result<void> Store::Erase(const BlockKey&) { return Error(UV_ENOTSUP); }

}  // namespace block
}  // namespace uvpp
