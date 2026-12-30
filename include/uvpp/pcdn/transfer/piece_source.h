// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transfer/piece_source.h
/// @brief 通用分片源与并行取数器：分片拉取、范围请求、校验钩子、重试与劣源隔离。
///
/// 与 `pcdn::Scheduler` 的边界：`PieceSource`/`PieceFetcher` 是业务无关的通用传输
/// 抽象（服务器间大文件同步、客户端回源、P2P 取片都可用）；PCDN 调度器是它的
/// 一种策略实现，不把 PCDN 命名带进通用层。
///
/// - `PieceSource`：包装一个数据源的两个可选能力（`FetchPiece` / `FetchRange`）
///   与对应校验钩子（默认不校验）。
/// - `PieceFetcher`：在多个源之间并行拉取一组分片或一组 `Range`，按最低在途负载
///   选源；某个源拉取失败或校验失败时对该目标排除该源并重试其它源；连续校验失败
///   达到阈值自动隔离该源（可显式 `Isolate`/`Reinstate`）。所有回调与状态都在
///   `Loop` 线程上，非线程安全。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/loop.h>
#include <uvpp/pcdn/piece.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/transfer/range.h>

namespace uvpp {
namespace transfer {

enum class SourceKind : std::uint8_t {
  kLocal = 0,
  kPeer = 1,
  kOrigin = 2,
  kMirror = 3,
  kServer = 4,
};
UVPP_API const char* SourceKindName(SourceKind kind) noexcept;

struct PieceSourceInfo {
  std::uint64_t id = 0;
  std::string name;
  SourceKind kind = SourceKind::kServer;
  /// 先验分数（当前用于观测/调用方排序；保留给上层策略）。
  double base_score = 1.0;
};

using PieceFetchFn =
    std::function<Task<Result<piece::Blob>>(const piece::Key&, CancelToken)>;
using RangeFetchFn =
    std::function<Task<Result<piece::Blob>>(const Range&, CancelToken)>;
using PieceVerifyFn = std::function<Result<void>(
    const piece::Key&, std::span<const std::byte>)>;
using RangeVerifyFn =
    std::function<Result<void>(const Range&, std::span<const std::byte>)>;

struct PieceSourceStats {
  std::uint64_t piece_requests = 0;
  std::uint64_t piece_ok = 0;
  std::uint64_t piece_failed = 0;
  std::uint64_t range_requests = 0;
  std::uint64_t range_ok = 0;
  std::uint64_t range_failed = 0;
};

class UVPP_API PieceSource final
    : public std::enable_shared_from_this<PieceSource> {
 public:
  static Result<std::shared_ptr<PieceSource>> Create(
      PieceSourceInfo info, PieceFetchFn fetch_piece, RangeFetchFn fetch_range = {},
      PieceVerifyFn verify_piece = {}, RangeVerifyFn verify_range = {});

  PieceSource(const PieceSource&) = delete;
  PieceSource& operator=(const PieceSource&) = delete;
  ~PieceSource();

  const PieceSourceInfo& info() const noexcept;
  bool SupportsPieces() const noexcept;
  bool SupportsRanges() const noexcept;
  [[deprecated("use SupportsPieces")]] bool supports_pieces() const noexcept { return SupportsPieces(); }
  [[deprecated("use SupportsRanges")]] bool supports_ranges() const noexcept { return SupportsRanges(); }
  const PieceSourceStats& stats() const noexcept;

  Task<Result<piece::Blob>> FetchPiece(piece::Key key, CancelToken token = {});
  Task<Result<piece::Blob>> FetchRange(Range range, CancelToken token = {});
  /// 调用对应校验钩子；未设置钩子时始终成功。
  Result<void> VerifyPiece(const piece::Key& key, std::span<const std::byte> data) const;
  Result<void> VerifyRange(const Range& range, std::span<const std::byte> data) const;

 private:
  struct Impl;
  explicit PieceSource(std::unique_ptr<Impl> impl);
  static Task<Result<piece::Blob>> FetchPieceOwned(std::shared_ptr<PieceSource> self,
                                                   piece::Key key, CancelToken token);
  static Task<Result<piece::Blob>> FetchRangeOwned(std::shared_ptr<PieceSource> self,
                                                   Range range, CancelToken token);
  std::unique_ptr<Impl> impl_;
};

struct PieceFetcherOptions {
  /// 并行拉取目标的上限（同时执行的 FetchPiece/FetchRange 协程数）。
  std::uint32_t max_parallel = 4;
  /// 每个分片/范围最多尝试多少个源（含首次）。
  std::uint32_t max_attempts = 3;
  /// 同一个源连续多少次校验失败后自动隔离；0 = 不自动隔离。
  std::uint32_t corruption_isolation_threshold = 2;

  static PieceFetcherOptions Default() { return {}; }
};

struct PieceFetcherStats {
  std::uint64_t piece_requests = 0;   ///< FetchPieces 调用次数
  std::uint64_t pieces_ok = 0;
  std::uint64_t range_requests = 0;   ///< FetchRanges/FetchRange 调用次数
  std::uint64_t ranges_ok = 0;
  std::uint64_t attempts = 0;         ///< 实际发出的源请求次数
  std::uint64_t retries = 0;          ///< 重试次数（第 2 次及以后）
  std::uint64_t fetch_failures = 0;   ///< 源返回错误
  std::uint64_t verification_failures = 0;  ///< 校验钩子拒绝
  std::uint64_t isolated_sources = 0; ///< 被隔离（自动或手动）的源次数
};

class UVPP_API PieceFetcher final
    : public std::enable_shared_from_this<PieceFetcher> {
 public:
  static Result<std::shared_ptr<PieceFetcher>> Create(
      Loop* loop, PieceFetcherOptions options = {});

  PieceFetcher(const PieceFetcher&) = delete;
  PieceFetcher& operator=(const PieceFetcher&) = delete;
  ~PieceFetcher();

  Loop* loop() const noexcept;
  const PieceFetcherOptions& options() const noexcept;

  /// 注册源；空指针 `UV_EINVAL`，重复 id `UV_EEXIST`。
  Result<void> AddSource(std::shared_ptr<PieceSource> source);
  bool RemoveSource(std::uint64_t id);
  bool HasSource(std::uint64_t id) const noexcept;
  std::size_t SourceCount() const noexcept;

  /// 隔离/恢复一个源。手动隔离计入 `isolated_sources`（已隔离重复调用不重复计数）。
  bool Isolate(std::uint64_t id);
  bool Reinstate(std::uint64_t id);
  bool Isolated(std::uint64_t id) const noexcept;
  std::uint32_t SourceInflight(std::uint64_t id) const noexcept;

  /// 并行拉取 `[first, first + count)` 连续分片，结果按序号升序返回。
  /// `count == 0` 返回空；序号上溢 `UV_EINVAL`；无支持分片的源 `UV_ENOTSUP`；
  /// 可用源都被隔离/排除 `UV_EAGAIN`；取消返回取消原因或 `UV_ECANCELED`。
  Task<Result<std::vector<piece::Blob>>> FetchPieces(piece::Group group,
                                                     piece::Index first,
                                                     piece::Index count,
                                                     CancelToken token = {});
  /// 并行拉取一组范围，结果与 `ranges` 顺序一致。
  Task<Result<std::vector<piece::Blob>>> FetchRanges(std::vector<Range> ranges,
                                                     CancelToken token = {});
  /// 单个范围的便捷入口。
  Task<Result<piece::Blob>> FetchRange(Range range, CancelToken token = {});

  PieceFetcherStats stats() const;
  void ResetStats();

 private:
  struct Impl;
  explicit PieceFetcher(std::shared_ptr<Impl> impl);
  static Task<Result<std::vector<piece::Blob>>> FetchPiecesOwned(
      std::shared_ptr<Impl> impl, piece::Group group, piece::Index first,
      piece::Index count, CancelToken token);
  static Task<Result<std::vector<piece::Blob>>> FetchRangesOwned(
      std::shared_ptr<Impl> impl, std::vector<Range> ranges, CancelToken token);
  static Task<Result<piece::Blob>> FetchRangeOwned(std::shared_ptr<Impl> impl,
                                                   Range range, CancelToken token);
  std::shared_ptr<Impl> impl_;
};

}  // namespace transfer
}  // namespace uvpp
