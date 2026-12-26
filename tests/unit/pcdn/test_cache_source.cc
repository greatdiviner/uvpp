// `pcdn::MakeBlockSource`：节点块缓存 → transfer::PieceSource 的适配。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

namespace {

namespace block = uvpp::block;
namespace transfer = uvpp::transfer;

using uvpp::LoopThread;
using uvpp::Task;
using Blob = uvpp::piece::Blob;

std::string UniqueRoot(const char* tag) {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_csrc_";
  base += tag;
  base += "_";
  base += std::to_string(static_cast<long long>(uv_os_getpid()));
  base += "_";
  base += std::to_string(counter.fetch_add(1));
  return base;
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

block::Options Options(const std::string& root) {
  block::Options options;
  options.root = root;
  return options;
}

std::string Bid(char first, std::uint32_t id = 0) {
  std::string hex(64, 'a');
  hex[0] = first;
  return hex + "." + std::to_string(id);
}

std::vector<std::byte> PieceBytes(std::uint8_t seed) {
  std::vector<std::byte> out(8192);
  for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<std::byte>((seed + i) & 0xFF);
  return out;
}

/// 一个已发布的块 + 持有它的 Store。
struct SealedBlock {
  std::string root;
  std::string bid;
  block::BlockKey key;
  std::unique_ptr<block::Store> store;

  ~SealedBlock() {
    if (!root.empty()) RemoveAll(root);
  }
};

bool MakeSealed(SealedBlock& out, const char* tag, char first, std::uint32_t id,
                std::uint32_t pieces = 3) {
  out.root = UniqueRoot(tag);
  out.bid = Bid(first, id);
  auto parsed = block::BlockKey::Parse(out.bid);
  if (!parsed) return false;
  out.key = *parsed;
  auto store = block::Store::Open(Options(out.root));
  if (!store) return false;
  for (std::uint32_t i = 0; i < pieces; ++i) {
    if (!(*store)->PutPiece(out.key, i, PieceBytes(static_cast<std::uint8_t>(0x10 * (i + 1))))) {
      return false;
    }
  }
  if (!(*store)->Seal(out.key)) return false;
  out.store = std::move(*store);
  return true;
}

/// 收集一次取数的结果：要么有数据，要么有错误码。
struct Outcome {
  Blob blob;
  int error = 0;
  bool ok() const noexcept { return error == 0; }
};

Task<void> FetchPieceInto(std::shared_ptr<transfer::PieceSource> source, uvpp::piece::Key key,
                          Outcome* out, std::atomic<int>* done) {
  auto result = co_await source->FetchPiece(key);
  if (result) {
    out->blob = std::move(*result);
  } else {
    out->error = result.error();
  }
  done->fetch_add(1);
  co_return;
}

Task<void> FetchRangeInto(std::shared_ptr<transfer::PieceSource> source, transfer::Range range,
                          Outcome* out, std::atomic<int>* done) {
  auto result = co_await source->FetchRange(range);
  if (result) {
    out->blob = std::move(*result);
  } else {
    out->error = result.error();
  }
  done->fetch_add(1);
  co_return;
}

bool WaitDone(std::atomic<int>* done, int want) {
  return uvpp_test::WaitFor([&] { return done->load() == want; }, std::chrono::seconds(5));
}

}  // namespace

UVPP_TEST(node_cache_source, piece_fetch_returns_store_bytes) {
  SealedBlock fixture;
  CHECK_TRUE(MakeSealed(fixture, "piece", 'a', 0));
  auto source = uvpp::pcdn::MakeBlockSource(*fixture.store, fixture.key);
  CHECK_TRUE(static_cast<bool>(source));
  if (!source) {
    CHECK_TRUE(false);
    return;
  }
  CHECK_TRUE((*source)->supports_pieces());
  CHECK_TRUE((*source)->supports_ranges());
  CHECK_TRUE((*source)->info().kind == transfer::SourceKind::kLocal);
  CHECK_EQ((*source)->info().name, std::string("cache:" + fixture.bid));

  LoopThread thread("uvpp.cache_source.piece");
  CHECK_EQ(thread.Start(), 0);
  Outcome outcome;
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), FetchPieceInto(*source, {block::GroupOf(fixture.bid), 1}, &outcome, &done));
  CHECK_TRUE(WaitDone(&done, 1));
  CHECK_TRUE(outcome.ok());
  CHECK_EQ(outcome.blob.size(), static_cast<std::size_t>(8192));
  CHECK_EQ(std::memcmp(outcome.blob.data(), PieceBytes(0x20).data(), 8192), 0);
  CHECK_EQ((*source)->stats().piece_requests, static_cast<std::uint64_t>(1));
  CHECK_EQ((*source)->stats().piece_ok, static_cast<std::uint64_t>(1));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(node_cache_source, foreign_group_is_miss_and_index_oob_is_invalid) {
  SealedBlock fixture;
  CHECK_TRUE(MakeSealed(fixture, "miss", 'b', 1));
  auto source = uvpp::pcdn::MakeBlockSource(*fixture.store, fixture.key);
  CHECK_TRUE(static_cast<bool>(source));
  if (!source) {
    CHECK_TRUE(false);
    return;
  }

  LoopThread thread("uvpp.cache_source.miss");
  CHECK_EQ(thread.Start(), 0);
  Outcome foreign;
  Outcome beyond;
  Outcome absurd;
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), FetchPieceInto(*source, {block::GroupOf(Bid('c')), 0}, &foreign, &done));
  UVPP_GO(thread.loop(), FetchPieceInto(*source, {block::GroupOf(fixture.bid), 9}, &beyond, &done));
  UVPP_GO(thread.loop(), FetchPieceInto(*source, {block::GroupOf(fixture.bid), 9000}, &absurd, &done));
  CHECK_TRUE(WaitDone(&done, 3));
  CHECK_EQ(foreign.error, UV_ENOENT);  // 不是本源的块
  CHECK_EQ(beyond.error, UV_ENOENT);   // 块只有 3 片，偏移已在块尾之后
  CHECK_EQ(absurd.error, UV_EINVAL);   // 超片号上限，是调用方参数错
  CHECK_EQ((*source)->stats().piece_failed, static_cast<std::uint64_t>(3));
  thread.Stop();
  thread.Join();

  // 块从未发布：建源直接失败，不产生一个"永远 ENOENT"的源。
  SealedBlock unpublished;
  unpublished.root = UniqueRoot("unpublished");
  auto parsed = block::BlockKey::Parse(Bid('d', 3));
  CHECK_TRUE(static_cast<bool>(parsed));
  auto store = block::Store::Open(Options(unpublished.root));
  CHECK_TRUE(static_cast<bool>(store));
  auto denied = uvpp::pcdn::MakeBlockSource(**store, *parsed);
  CHECK_EQ(denied.error(), UV_ENOENT);
  RemoveAll(unpublished.root);
  unpublished.root.clear();
}

UVPP_TEST(node_cache_source, byte_range_spans_pieces_and_clamps_tail) {
  SealedBlock fixture;
  CHECK_TRUE(MakeSealed(fixture, "range", 'e', 0));
  auto source = uvpp::pcdn::MakeBlockSource(*fixture.store, fixture.key);
  CHECK_TRUE(static_cast<bool>(source));
  if (!source) {
    CHECK_TRUE(false);
    return;
  }

  LoopThread thread("uvpp.cache_source.range");
  CHECK_EQ(thread.Start(), 0);
  Outcome crossing;
  Outcome tail;
  Outcome zero;
  Outcome out_of_range;
  Outcome bad_unit;
  std::atomic<int> done{0};
  // 从第 0 片第 8000 字节起取 400 字节 → 第 0 片尾部 192 字节 + 第 1 片头部 208 字节。
  UVPP_GO(thread.loop(), FetchRangeInto(*source, transfer::Range::Bytes(8000, 400), &crossing, &done));
  // 尾块裁剪：块尾只剩 100 字节，请求 1000 字节。
  UVPP_GO(thread.loop(),
          FetchRangeInto(*source, transfer::Range::Bytes(3 * 8192 - 100, 1000), &tail, &done));
  UVPP_GO(thread.loop(), FetchRangeInto(*source, transfer::Range::Bytes(0, 0), &zero, &done));
  UVPP_GO(thread.loop(),
          FetchRangeInto(*source, transfer::Range::Bytes(3 * 8192, 10), &out_of_range, &done));
  UVPP_GO(thread.loop(), FetchRangeInto(*source, transfer::Range::Pieces(0, 1), &bad_unit, &done));
  CHECK_TRUE(WaitDone(&done, 5));

  CHECK_TRUE(crossing.ok());
  CHECK_EQ(crossing.blob.size(), static_cast<std::size_t>(400));
  CHECK_EQ(static_cast<int>(crossing.blob[0]), (0x10 + 8000) & 0xFF);
  CHECK_EQ(static_cast<int>(crossing.blob[192]), 0x20);  // 第 1 片首字节
  CHECK_TRUE(tail.ok());
  CHECK_EQ(tail.blob.size(), static_cast<std::size_t>(100));
  CHECK_EQ(static_cast<int>(tail.blob[0]), (0x30 + 8192 - 100) & 0xFF);
  CHECK_EQ(zero.error, UV_EINVAL);       // 长度为 0 是调用方错误
  CHECK_EQ(out_of_range.error, UV_ERANGE);
  CHECK_EQ(bad_unit.error, UV_ENOTSUP);  // 只支持字节单位
  CHECK_EQ((*source)->stats().range_ok, static_cast<std::uint64_t>(2));
  CHECK_EQ((*source)->stats().range_failed, static_cast<std::uint64_t>(3));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(node_cache_source, fetcher_pulls_pieces_from_cache_source) {
  SealedBlock fixture;
  CHECK_TRUE(MakeSealed(fixture, "fetcher", 'f', 2, 4));
  uvpp::pcdn::BlockSourceOptions options;
  options.id = 7;
  auto source = uvpp::pcdn::MakeBlockSource(*fixture.store, fixture.key, options);
  CHECK_TRUE(static_cast<bool>(source));
  if (!source) {
    CHECK_TRUE(false);
    return;
  }
  CHECK_EQ((*source)->info().id, static_cast<std::uint64_t>(7));

  LoopThread thread("uvpp.cache_source.fetcher");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<transfer::PieceFetcher> fetcher;
  thread.RunInLoopSync([&] {
    auto created = transfer::PieceFetcher::Create(thread.loop());
    if (created) {
      fetcher = *created;
      CHECK_TRUE(static_cast<bool>(fetcher->AddSource(*source)));
    }
  });
  CHECK_TRUE(fetcher != nullptr);
  if (!fetcher) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::atomic<int> done{0};
  std::size_t count = 0;
  int first_ok = 0;
  auto run = [&]() -> Task<void> {
    auto blobs = co_await fetcher->FetchPieces(block::GroupOf(fixture.bid), 1, 2);
    if (blobs) {
      count = blobs->size();
      first_ok = std::memcmp((*blobs)[0].data(), PieceBytes(0x20).data(), 8192) == 0 ? 1 : 0;
    }
    done.fetch_add(1);
    co_return;
  };
  UVPP_GO(thread.loop(), run());
  CHECK_TRUE(WaitDone(&done, 1));
  CHECK_EQ(count, static_cast<std::size_t>(2));
  CHECK_EQ(first_ok, 1);
  CHECK_EQ(fetcher->stats().pieces_ok, static_cast<std::uint64_t>(2));
  CHECK_EQ((*source)->stats().piece_ok, static_cast<std::uint64_t>(2));
  thread.Stop();
  thread.Join();
}
