// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/transfer/piece_source.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

namespace uvpp {
namespace transfer {
namespace {

int CancelCode(CancelToken token) noexcept {
  return token.reason() != 0 ? token.reason() : UV_ECANCELED;
}

}  // namespace

const char* SourceKindName(SourceKind kind) noexcept {
  switch (kind) {
    case SourceKind::kLocal: return "local";
    case SourceKind::kPeer: return "peer";
    case SourceKind::kOrigin: return "origin";
    case SourceKind::kMirror: return "mirror";
    case SourceKind::kServer: return "server";
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// PieceSource
// ---------------------------------------------------------------------------

struct PieceSource::Impl {
  PieceSourceInfo info;
  PieceFetchFn fetch_piece;
  RangeFetchFn fetch_range;
  PieceVerifyFn verify_piece;
  RangeVerifyFn verify_range;
  PieceSourceStats stats;
};

PieceSource::PieceSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PieceSource::~PieceSource() = default;

Result<std::shared_ptr<PieceSource>> PieceSource::Create(
    PieceSourceInfo info, PieceFetchFn fetch_piece, RangeFetchFn fetch_range,
    PieceVerifyFn verify_piece, RangeVerifyFn verify_range) {
  if (!std::isfinite(info.base_score) || (!fetch_piece && !fetch_range)) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_unique<Impl>();
  impl->info = std::move(info);
  impl->fetch_piece = std::move(fetch_piece);
  impl->fetch_range = std::move(fetch_range);
  impl->verify_piece = std::move(verify_piece);
  impl->verify_range = std::move(verify_range);
  return std::shared_ptr<PieceSource>(new PieceSource(std::move(impl)));
}

const PieceSourceInfo& PieceSource::info() const noexcept { return impl_->info; }
bool PieceSource::supports_pieces() const noexcept {
  return static_cast<bool>(impl_->fetch_piece);
}
bool PieceSource::supports_ranges() const noexcept {
  return static_cast<bool>(impl_->fetch_range);
}
const PieceSourceStats& PieceSource::stats() const noexcept { return impl_->stats; }

Result<void> PieceSource::VerifyPiece(const piece::Key& key,
                                      std::span<const std::byte> data) const {
  if (!impl_->verify_piece) return Result<void>{};
  return impl_->verify_piece(key, data);
}

Result<void> PieceSource::VerifyRange(const Range& range,
                                      std::span<const std::byte> data) const {
  if (!impl_->verify_range) return Result<void>{};
  return impl_->verify_range(range, data);
}

Task<Result<piece::Blob>> PieceSource::FetchPiece(piece::Key key, CancelToken token) {
  auto self = shared_from_this();
  return FetchPieceOwned(std::move(self), key, std::move(token));
}

Task<Result<piece::Blob>> PieceSource::FetchRange(Range range, CancelToken token) {
  auto self = shared_from_this();
  return FetchRangeOwned(std::move(self), std::move(range), std::move(token));
}

Task<Result<piece::Blob>> PieceSource::FetchPieceOwned(
    std::shared_ptr<PieceSource> self, piece::Key key, CancelToken token) {
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (!self->impl_->fetch_piece) co_return Error(UV_ENOTSUP);
  ++self->impl_->stats.piece_requests;
  auto fetched = co_await self->impl_->fetch_piece(key, token);
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (!fetched) {
    ++self->impl_->stats.piece_failed;
    co_return Error(fetched.error() != 0 ? fetched.error() : UV_EIO);
  }
  ++self->impl_->stats.piece_ok;
  co_return std::move(*fetched);
}

Task<Result<piece::Blob>> PieceSource::FetchRangeOwned(
    std::shared_ptr<PieceSource> self, Range range, CancelToken token) {
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (!self->impl_->fetch_range) co_return Error(UV_ENOTSUP);
  ++self->impl_->stats.range_requests;
  auto fetched = co_await self->impl_->fetch_range(range, token);
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (!fetched) {
    ++self->impl_->stats.range_failed;
    co_return Error(fetched.error() != 0 ? fetched.error() : UV_EIO);
  }
  ++self->impl_->stats.range_ok;
  co_return std::move(*fetched);
}

// ---------------------------------------------------------------------------
// PieceFetcher
// ---------------------------------------------------------------------------

struct PieceFetcher::Impl : public std::enable_shared_from_this<PieceFetcher::Impl> {
  struct SourceSlot {
    std::shared_ptr<PieceSource> source;
    std::uint32_t inflight = 0;
    std::uint32_t consecutive_corruptions = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t corruptions = 0;
    bool isolated = false;
  };

  struct PieceBatch {
    PieceBatch(Loop* loop, std::size_t count, CancelToken token, piece::Group g,
               piece::Index f)
        : results(count), cancel(CancelSource::Derived(token, loop)), group(g), first(f) {}
    std::vector<piece::Blob> results;
    std::size_t next = 0;
    int error = 0;
    CancelSource cancel;
    piece::Group group = 0;
    piece::Index first = 0;
  };

  struct RangeBatch {
    RangeBatch(Loop* loop, std::vector<Range> input, CancelToken token)
        : results(input.size()),
          cancel(CancelSource::Derived(token, loop)),
          ranges(std::move(input)) {}
    std::vector<piece::Blob> results;
    std::size_t next = 0;
    int error = 0;
    CancelSource cancel;
    std::vector<Range> ranges;
  };

  Impl(Loop* event_loop, PieceFetcherOptions opts)
      : loop(event_loop), options(opts) {}

  std::optional<std::size_t> FindSlot(std::uint64_t id) const {
    for (std::size_t i = 0; i < slots.size(); ++i) {
      if (slots[i].source->info().id == id) return i;
    }
    return std::nullopt;
  }

  std::size_t SupportingCount(bool want_range) const {
    std::size_t count = 0;
    for (const auto& slot : slots) {
      if (want_range ? slot.source->supports_ranges() : slot.source->supports_pieces()) {
        ++count;
      }
    }
    return count;
  }

  /// Lowest in-flight eligible source, round-robin tie break from |cursor|.
  std::optional<std::size_t> Select(bool want_range,
                                    const std::vector<std::uint64_t>& excluded) {
    const std::size_t n = slots.size();
    if (n == 0) return std::nullopt;
    std::optional<std::size_t> best;
    for (std::size_t step = 0; step < n; ++step) {
      const std::size_t index = (cursor + step) % n;
      const auto& slot = slots[index];
      if (slot.isolated) continue;
      if (want_range ? !slot.source->supports_ranges()
                     : !slot.source->supports_pieces()) {
        continue;
      }
      if (std::find(excluded.begin(), excluded.end(), slot.source->info().id) !=
          excluded.end()) {
        continue;
      }
      if (!best || slot.inflight < slots[*best].inflight) {
        best = index;
      }
    }
    if (best) cursor = (*best + 1) % n;
    return best;
  }

  Task<Result<piece::Blob>> FetchOnePiece(const piece::Key& key, CancelToken token);
  Task<Result<piece::Blob>> FetchOneRange(const Range& range, CancelToken token);
  Task<void> PieceWorker(std::shared_ptr<PieceBatch> batch);
  Task<void> RangeWorker(std::shared_ptr<RangeBatch> batch);
  Task<Result<std::vector<piece::Blob>>> FetchPieces(piece::Group group,
                                                     piece::Index first,
                                                     piece::Index count,
                                                     CancelToken token);
  Task<Result<std::vector<piece::Blob>>> FetchRanges(std::vector<Range> ranges,
                                                     CancelToken token);

  Loop* loop = nullptr;
  PieceFetcherOptions options;
  PieceFetcherStats stats;
  std::vector<SourceSlot> slots;
  std::size_t cursor = 0;
};

Task<Result<piece::Blob>> PieceFetcher::Impl::FetchOnePiece(const piece::Key& key,
                                                           CancelToken token) {
  int last_error = 0;
  std::vector<std::uint64_t> excluded;
  for (std::uint32_t attempt = 1; attempt <= options.max_attempts; ++attempt) {
    if (token.cancelled()) co_return Error(CancelCode(token));
    auto index = Select(false, excluded);
    if (!index) {
      if (last_error != 0) co_return Error(last_error);
      co_return Error(SupportingCount(false) == 0 ? UV_ENOTSUP : UV_EAGAIN);
    }
    std::shared_ptr<PieceSource> source = slots[*index].source;
    const std::uint64_t source_id = source->info().id;
    excluded.push_back(source_id);
    ++stats.attempts;
    if (attempt > 1) ++stats.retries;
    ++slots[*index].inflight;

    auto fetched = co_await source->FetchPiece(key, token);
    auto after = FindSlot(source_id);
    if (after) --slots[*after].inflight;
    if (token.cancelled()) co_return Error(CancelCode(token));

    if (!fetched) {
      ++stats.fetch_failures;
      last_error = fetched.error() != 0 ? fetched.error() : UV_EIO;
      if (after) {
        ++slots[*after].failures;
        slots[*after].consecutive_corruptions = 0;
      }
      continue;
    }

    auto verified = source->VerifyPiece(key, *fetched);
    if (!verified) {
      ++stats.verification_failures;
      last_error = verified.error() != 0 ? verified.error() : UV_EPROTO;
      if (after) {
        ++slots[*after].corruptions;
        ++slots[*after].consecutive_corruptions;
        if (options.corruption_isolation_threshold > 0 &&
            slots[*after].consecutive_corruptions >= options.corruption_isolation_threshold &&
            !slots[*after].isolated) {
          slots[*after].isolated = true;
          ++stats.isolated_sources;
        }
      }
      continue;
    }

    if (after) {
      ++slots[*after].successes;
      slots[*after].consecutive_corruptions = 0;
    }
    ++stats.pieces_ok;
    co_return std::move(*fetched);
  }
  co_return Error(last_error != 0 ? last_error : UV_EPROTO);
}

Task<Result<piece::Blob>> PieceFetcher::Impl::FetchOneRange(const Range& range,
                                                           CancelToken token) {
  int last_error = 0;
  std::vector<std::uint64_t> excluded;
  for (std::uint32_t attempt = 1; attempt <= options.max_attempts; ++attempt) {
    if (token.cancelled()) co_return Error(CancelCode(token));
    auto index = Select(true, excluded);
    if (!index) {
      if (last_error != 0) co_return Error(last_error);
      co_return Error(SupportingCount(true) == 0 ? UV_ENOTSUP : UV_EAGAIN);
    }
    std::shared_ptr<PieceSource> source = slots[*index].source;
    const std::uint64_t source_id = source->info().id;
    excluded.push_back(source_id);
    ++stats.attempts;
    if (attempt > 1) ++stats.retries;
    ++slots[*index].inflight;

    auto fetched = co_await source->FetchRange(range, token);
    auto after = FindSlot(source_id);
    if (after) --slots[*after].inflight;
    if (token.cancelled()) co_return Error(CancelCode(token));

    if (!fetched) {
      ++stats.fetch_failures;
      last_error = fetched.error() != 0 ? fetched.error() : UV_EIO;
      if (after) {
        ++slots[*after].failures;
        slots[*after].consecutive_corruptions = 0;
      }
      continue;
    }

    auto verified = source->VerifyRange(range, *fetched);
    if (!verified) {
      ++stats.verification_failures;
      last_error = verified.error() != 0 ? verified.error() : UV_EPROTO;
      if (after) {
        ++slots[*after].corruptions;
        ++slots[*after].consecutive_corruptions;
        if (options.corruption_isolation_threshold > 0 &&
            slots[*after].consecutive_corruptions >= options.corruption_isolation_threshold &&
            !slots[*after].isolated) {
          slots[*after].isolated = true;
          ++stats.isolated_sources;
        }
      }
      continue;
    }

    if (after) {
      ++slots[*after].successes;
      slots[*after].consecutive_corruptions = 0;
    }
    ++stats.ranges_ok;
    co_return std::move(*fetched);
  }
  co_return Error(last_error != 0 ? last_error : UV_EPROTO);
}

Task<void> PieceFetcher::Impl::PieceWorker(std::shared_ptr<PieceBatch> batch) {
  auto self = shared_from_this();
  while (true) {
    if (batch->error != 0 || batch->cancel.cancelled()) co_return;
    const std::size_t index = batch->next++;
    if (index >= batch->results.size()) co_return;
    piece::Key key{batch->group, static_cast<piece::Index>(batch->first + index)};
    auto result = co_await self->FetchOnePiece(key, batch->cancel.Token());
    if (!result) {
      if (batch->error == 0) batch->error = result.error();
      batch->cancel.Cancel(result.error());
      co_return;
    }
    batch->results[index] = std::move(*result);
  }
}

Task<void> PieceFetcher::Impl::RangeWorker(std::shared_ptr<RangeBatch> batch) {
  auto self = shared_from_this();
  while (true) {
    if (batch->error != 0 || batch->cancel.cancelled()) co_return;
    const std::size_t index = batch->next++;
    if (index >= batch->results.size()) co_return;
    const Range range = batch->ranges[index];
    auto result = co_await self->FetchOneRange(range, batch->cancel.Token());
    if (!result) {
      if (batch->error == 0) batch->error = result.error();
      batch->cancel.Cancel(result.error());
      co_return;
    }
    batch->results[index] = std::move(*result);
  }
}

Task<Result<std::vector<piece::Blob>>> PieceFetcher::Impl::FetchPieces(
    piece::Group group, piece::Index first, piece::Index count, CancelToken token) {
  ++stats.piece_requests;
  if (count == 0) co_return std::vector<piece::Blob>{};
  if (static_cast<std::uint64_t>(first) + count - 1 >
      std::numeric_limits<piece::Index>::max()) {
    co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (SupportingCount(false) == 0) co_return Error(UV_ENOTSUP);

  auto batch = std::make_shared<PieceBatch>(loop, count, token, group, first);
  TaskGroup group_tasks(loop);
  const std::size_t worker_count = std::min<std::size_t>(options.max_parallel, count);
  for (std::size_t i = 0; i < worker_count; ++i) {
    group_tasks.Spawn(PieceWorker(batch));
  }
  (void)co_await group_tasks;
  if (batch->error != 0) co_return Error(batch->error);
  if (token.cancelled()) co_return Error(CancelCode(token));
  co_return std::move(batch->results);
}

Task<Result<std::vector<piece::Blob>>> PieceFetcher::Impl::FetchRanges(
    std::vector<Range> ranges, CancelToken token) {
  ++stats.range_requests;
  if (ranges.empty()) co_return std::vector<piece::Blob>{};
  for (const auto& range : ranges) {
    if (!range.Valid() || range.Empty()) co_return Error(UV_EINVAL);
  }
  if (token.cancelled()) co_return Error(CancelCode(token));
  if (SupportingCount(true) == 0) co_return Error(UV_ENOTSUP);

  auto batch = std::make_shared<RangeBatch>(loop, std::move(ranges), token);
  const std::size_t count = batch->ranges.size();
  TaskGroup group_tasks(loop);
  const std::size_t worker_count = std::min<std::size_t>(options.max_parallel, count);
  for (std::size_t i = 0; i < worker_count; ++i) {
    group_tasks.Spawn(RangeWorker(batch));
  }
  (void)co_await group_tasks;
  if (batch->error != 0) co_return Error(batch->error);
  if (token.cancelled()) co_return Error(CancelCode(token));
  co_return std::move(batch->results);
}

PieceFetcher::PieceFetcher(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
PieceFetcher::~PieceFetcher() = default;

Result<std::shared_ptr<PieceFetcher>> PieceFetcher::Create(
    Loop* loop, PieceFetcherOptions options) {
  if (loop == nullptr || options.max_parallel == 0 || options.max_attempts == 0) {
    return Error(UV_EINVAL);
  }
  auto impl = std::make_shared<Impl>(loop, options);
  return std::shared_ptr<PieceFetcher>(new PieceFetcher(std::move(impl)));
}

Loop* PieceFetcher::loop() const noexcept { return impl_->loop; }
const PieceFetcherOptions& PieceFetcher::options() const noexcept { return impl_->options; }

Result<void> PieceFetcher::AddSource(std::shared_ptr<PieceSource> source) {
  if (!source) return Error(UV_EINVAL);
  if (impl_->FindSlot(source->info().id)) return Error(UV_EEXIST);
  impl_->slots.push_back(Impl::SourceSlot{std::move(source)});
  return Result<void>{};
}

bool PieceFetcher::RemoveSource(std::uint64_t id) {
  auto index = impl_->FindSlot(id);
  if (!index) return false;
  impl_->slots.erase(impl_->slots.begin() + static_cast<std::ptrdiff_t>(*index));
  if (impl_->cursor >= impl_->slots.size()) impl_->cursor = 0;
  return true;
}

bool PieceFetcher::HasSource(std::uint64_t id) const noexcept {
  return impl_->FindSlot(id).has_value();
}

std::size_t PieceFetcher::SourceCount() const noexcept { return impl_->slots.size(); }

bool PieceFetcher::Isolate(std::uint64_t id) {
  auto index = impl_->FindSlot(id);
  if (!index) return false;
  auto& slot = impl_->slots[*index];
  if (!slot.isolated) {
    slot.isolated = true;
    ++impl_->stats.isolated_sources;
  }
  return true;
}

bool PieceFetcher::Reinstate(std::uint64_t id) {
  auto index = impl_->FindSlot(id);
  if (!index) return false;
  auto& slot = impl_->slots[*index];
  slot.isolated = false;
  slot.consecutive_corruptions = 0;
  return true;
}

bool PieceFetcher::Isolated(std::uint64_t id) const noexcept {
  auto index = impl_->FindSlot(id);
  return index && impl_->slots[*index].isolated;
}

std::uint32_t PieceFetcher::SourceInflight(std::uint64_t id) const noexcept {
  auto index = impl_->FindSlot(id);
  return index ? impl_->slots[*index].inflight : 0;
}

PieceFetcherStats PieceFetcher::stats() const { return impl_->stats; }
void PieceFetcher::ResetStats() { impl_->stats = PieceFetcherStats{}; }

Task<Result<std::vector<piece::Blob>>> PieceFetcher::FetchPieces(
    piece::Group group, piece::Index first, piece::Index count, CancelToken token) {
  auto impl = impl_;
  return FetchPiecesOwned(std::move(impl), group, first, count, std::move(token));
}

Task<Result<std::vector<piece::Blob>>> PieceFetcher::FetchRanges(
    std::vector<Range> ranges, CancelToken token) {
  auto impl = impl_;
  return FetchRangesOwned(std::move(impl), std::move(ranges), std::move(token));
}

Task<Result<piece::Blob>> PieceFetcher::FetchRange(Range range, CancelToken token) {
  auto impl = impl_;
  return FetchRangeOwned(std::move(impl), std::move(range), std::move(token));
}

Task<Result<std::vector<piece::Blob>>> PieceFetcher::FetchPiecesOwned(
    std::shared_ptr<Impl> impl, piece::Group group, piece::Index first,
    piece::Index count, CancelToken token) {
  co_return co_await impl->FetchPieces(group, first, count, std::move(token));
}

Task<Result<std::vector<piece::Blob>>> PieceFetcher::FetchRangesOwned(
    std::shared_ptr<Impl> impl, std::vector<Range> ranges, CancelToken token) {
  co_return co_await impl->FetchRanges(std::move(ranges), std::move(token));
}

Task<Result<piece::Blob>> PieceFetcher::FetchRangeOwned(std::shared_ptr<Impl> impl,
                                                        Range range,
                                                        CancelToken token) {
  std::vector<Range> ranges;
  ranges.push_back(std::move(range));
  auto fetched = co_await impl->FetchRanges(std::move(ranges), std::move(token));
  if (!fetched) co_return Error(fetched.error());
  if (fetched->empty()) co_return Error(UV_EINVAL);
  co_return std::move(fetched->front());
}

}  // namespace transfer
}  // namespace uvpp
