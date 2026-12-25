// v3.72: generic transfer::Range, PieceSource and parallel PieceFetcher
// (retry, verification hook, source isolation, range requests, cancellation).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/pcdn/pcdn_scheduler.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/transfer.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_TRANSFER_RANGE) && UVPP_HAS_TRANSFER_RANGE

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::transfer::PieceFetcher;
using uvpp::transfer::PieceFetcherOptions;
using uvpp::transfer::PieceFetcherStats;
using uvpp::transfer::PieceSource;
using uvpp::transfer::PieceSourceInfo;
using uvpp::transfer::PieceSourceStats;
using uvpp::transfer::Range;
using uvpp::transfer::RangeUnit;
using uvpp::transfer::SourceKind;
using Blob = uvpp::piece::Blob;
using Key = uvpp::piece::Key;

Blob MakeBlob(const std::string& text) {
  Blob blob(text.size());
  if (!text.empty()) {
    std::memcpy(blob.data(), text.data(), text.size());
  }
  return blob;
}

std::string BlobText(const Blob& blob) {
  return std::string(reinterpret_cast<const char*>(blob.data()), blob.size());
}

std::string PieceText(std::uint32_t index) {
  return std::string(4, static_cast<char>('A' + (index % 26)));
}

uvpp::transfer::PieceVerifyFn PieceVerifier() {
  return [](const Key& key, std::span<const std::byte> data) -> Result<void> {
    if (data.size() != 4) return uvpp::Error(UV_EPROTO);
    const char expected = static_cast<char>('A' + (key.index % 26));
    for (const std::byte byte : data) {
      if (std::to_integer<char>(byte) != expected) return uvpp::Error(UV_EPROTO);
    }
    return Result<void>{};
  };
}

Task<Result<Blob>> DelayedBlob(Blob blob, std::chrono::milliseconds delay,
                               CancelToken token) {
  auto slept = co_await uvpp::SleepFor(delay, token);
  if (!slept) {
    co_return uvpp::Error(token.cancelled()
                              ? (token.reason() != 0 ? token.reason() : UV_ECANCELED)
                              : slept.error());
  }
  co_return Result<Blob>(std::move(blob));
}

Task<void> RunFetchPieces(std::shared_ptr<PieceFetcher> fetcher,
                          uvpp::piece::Group group, uvpp::piece::Index first,
                          uvpp::piece::Index count, CancelToken token,
                          std::atomic<int>* done, uvpp_test::Cell<int>* status,
                          std::vector<Blob>* out) {
  auto fetched = co_await fetcher->FetchPieces(group, first, count, std::move(token));
  if (fetched) {
    *out = std::move(*fetched);
    *status = 0;
  } else {
    *status = fetched.error();
  }
  done->store(1, std::memory_order_release);
}

Task<void> RunFetchRanges(std::shared_ptr<PieceFetcher> fetcher, std::vector<Range> ranges,
                          CancelToken token, std::atomic<int>* done,
                          uvpp_test::Cell<int>* status, std::vector<Blob>* out) {
  auto fetched = co_await fetcher->FetchRanges(std::move(ranges), std::move(token));
  if (fetched) {
    *out = std::move(*fetched);
    *status = 0;
  } else {
    *status = fetched.error();
  }
  done->store(1, std::memory_order_release);
}

Task<void> RunFetchRange(std::shared_ptr<PieceFetcher> fetcher, Range range,
                         std::atomic<int>* done, uvpp_test::Cell<int>* status,
                         std::string* out) {
  auto fetched = co_await fetcher->FetchRange(range);
  if (fetched) {
    *out = BlobText(*fetched);
    *status = 0;
  } else {
    *status = fetched.error();
  }
  done->store(1, std::memory_order_release);
}

Task<void> CancelLater(std::shared_ptr<CancelSource> source,
                       std::chrono::milliseconds delay) {
  co_await uvpp::SleepFor(delay);
  source->Cancel();
}

Task<void> ImmediateChecks(std::shared_ptr<PieceSource> source, std::string* text,
                           int* verify_ok, int* verify_bad) {
  auto piece = co_await source->FetchPiece(Key{1, 2});
  if (piece) *text = BlobText(*piece);
  *verify_ok = source->VerifyPiece(Key{1, 2}, *piece) ? 0 : -1;
  Blob bad = MakeBlob("bad!");
  auto rejected = source->VerifyPiece(Key{1, 2}, bad);
  *verify_bad = rejected ? 0 : rejected.error();
}

Task<void> FetchRangeDirect(std::shared_ptr<PieceSource> source, std::string* text,
                            int* status) {
  auto range = co_await source->FetchRange(Range::Bytes(5, 3));
  if (range) {
    *text = BlobText(*range);
    *status = 0;
  } else {
    *status = range.error();
  }
}

Task<void> RunImmediateChecks(std::shared_ptr<PieceSource> source, std::string* text,
                              int* verify_ok, int* verify_bad, std::atomic<int>* done) {
  co_await ImmediateChecks(std::move(source), text, verify_ok, verify_bad);
  done->store(1, std::memory_order_release);
}

Task<void> RunFetchRangeDirect(std::shared_ptr<PieceSource> source, std::string* text,
                               int* status, std::atomic<int>* done) {
  co_await FetchRangeDirect(std::move(source), text, status);
  done->store(1, std::memory_order_release);
}

Task<void> FetchPieceStatus(std::shared_ptr<PieceSource> source, std::atomic<int>* done,
                            uvpp_test::Cell<int>* status) {
  auto fetched = co_await source->FetchPiece(Key{1, 0});
  *status = fetched ? 0 : fetched.error();
  done->store(1, std::memory_order_release);
}

Task<Result<Blob>> SliceBacking(std::shared_ptr<const std::string> backing, Range range,
                                bool corrupt, CancelToken token) {
  if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
  if (range.offset > backing->size() || range.length > backing->size() - range.offset) {
    co_return uvpp::Error(UV_ERANGE);
  }
  std::string part = backing->substr(static_cast<std::size_t>(range.offset),
                                     static_cast<std::size_t>(range.length));
  if (corrupt && !part.empty()) part[0] = static_cast<char>(part[0] ^ 0x5A);
  co_return Result<Blob>(MakeBlob(part));
}

struct ParallelProbe {
  int active = 0;
  int max_active = 0;
  int calls = 0;
};

struct ParallelSource {
  std::shared_ptr<const std::string> backing;
  std::shared_ptr<ParallelProbe> probe;
};

Task<Result<Blob>> ParallelSlice(std::shared_ptr<ParallelSource> state, Range range,
                                 std::chrono::milliseconds delay, CancelToken token) {
  ++state->probe->calls;
  ++state->probe->active;
  if (state->probe->active > state->probe->max_active) {
    state->probe->max_active = state->probe->active;
  }
  auto slept = co_await uvpp::SleepFor(delay, token);
  --state->probe->active;
  if (!slept) co_return uvpp::Error(UV_ECANCELED);
  if (range.offset > state->backing->size() ||
      range.length > state->backing->size() - range.offset) {
    co_return uvpp::Error(UV_ERANGE);
  }
  co_return Result<Blob>(MakeBlob(state->backing->substr(
      static_cast<std::size_t>(range.offset), static_cast<std::size_t>(range.length))));
}

PieceSourceInfo Info(std::uint64_t id, const char* name) {
  PieceSourceInfo info;
  info.id = id;
  info.name = name;
  info.kind = SourceKind::kPeer;
  return info;
}

}  // namespace

UVPP_TEST(transfer, range_units_split_clamp_intersect_and_http) {
  const Range bytes = Range::Bytes(0, 100);
  CHECK_TRUE(bytes.Valid());
  CHECK_TRUE(!bytes.Empty());
  CHECK_EQ(bytes.End(), std::uint64_t{100});
  CHECK_TRUE(bytes.Contains(0));
  CHECK_TRUE(bytes.Contains(99));
  CHECK_TRUE(!bytes.Contains(100));
  CHECK_TRUE(bytes.Intersects(Range::Bytes(50, 10)));
  CHECK_TRUE(!bytes.Intersects(Range::Bytes(100, 10)));
  CHECK_TRUE(bytes.Contains(Range::Bytes(10, 20)));

  auto overlap = bytes.Intersect(Range::Bytes(50, 100));
  CHECK_TRUE(overlap.has_value());
  if (overlap) {
    CHECK_EQ(overlap->offset, std::uint64_t{50});
    CHECK_EQ(overlap->length, std::uint64_t{50});
    CHECK_TRUE(overlap->unit == RangeUnit::kBytes);
  }
  auto disjoint = bytes.Intersect(Range::Bytes(200, 5));
  CHECK_TRUE(disjoint.has_value() && disjoint->Empty());
  CHECK_EQ(bytes.Intersect(Range::Pieces(0, 5)).error(), UV_EINVAL);

  auto clamped = Range::Bytes(10, 50).Clamp(30);
  CHECK_TRUE(clamped.has_value());
  if (clamped) {
    CHECK_EQ(clamped->offset, std::uint64_t{10});
    CHECK_EQ(clamped->length, std::uint64_t{20});
  }
  auto past = Range::Bytes(40, 10).Clamp(30);
  CHECK_TRUE(past.has_value() && past->Empty());

  auto parts = Range::Bytes(0, 100).Split(30);
  CHECK_TRUE(parts.has_value());
  if (parts) {
    CHECK_EQ(parts->size(), std::size_t{4});
    CHECK_EQ((*parts)[0].offset, std::uint64_t{0});
    CHECK_EQ((*parts)[0].length, std::uint64_t{30});
    CHECK_EQ((*parts)[2].offset, std::uint64_t{60});
    CHECK_EQ((*parts)[3].offset, std::uint64_t{90});
    CHECK_EQ((*parts)[3].length, std::uint64_t{10});
  }
  CHECK_EQ(Range::Bytes(0, 10).Split(0).error(), UV_EINVAL);
  auto slice = bytes.Slice(10, 20);
  CHECK_TRUE(slice.has_value());
  if (slice) {
    CHECK_EQ(slice->offset, std::uint64_t{10});
    CHECK_EQ(slice->length, std::uint64_t{20});
  }
  CHECK_EQ(bytes.Slice(90, 20).error(), UV_ERANGE);
  CHECK_EQ(bytes.Slice(10, 91).error(), UV_ERANGE);

  const Range pieces = Range::Pieces(5, 3);
  CHECK_TRUE(pieces.Valid());
  CHECK_EQ(pieces.End(), std::uint64_t{8});
  CHECK_TRUE(pieces.Contains(Range::Pieces(6, 2)));
  CHECK_TRUE(Range::Blocks(2, 4).unit == RangeUnit::kBlocks);
  CHECK_EQ(std::string(uvpp::transfer::RangeUnitName(RangeUnit::kPieces)),
           std::string("pieces"));

  const Range invalid = Range::Bytes(UINT64_MAX, 2);
  CHECK_TRUE(!invalid.Valid());
  CHECK_EQ(invalid.Split(1).error(), UV_EINVAL);
  CHECK_EQ(invalid.Clamp(10).error(), UV_EINVAL);

  auto header = Range::Bytes(10, 5).ToHttpHeaderValue();
  CHECK_TRUE(header.has_value());
  if (header) CHECK_EQ(*header, std::string("bytes=10-14"));
  CHECK_EQ(Range::Bytes(0, 0).ToHttpHeaderValue().error(), UV_EINVAL);
  CHECK_EQ(Range::Pieces(0, 1).ToHttpHeaderValue().error(), UV_EINVAL);

  auto parsed = Range::ParseHttpHeader("bytes=0-99", 1000);
  CHECK_TRUE(parsed.has_value() && parsed->offset == 0 && parsed->length == 100);
  auto open = Range::ParseHttpHeader("bytes=100-", 500);
  CHECK_TRUE(open.has_value() && open->offset == 100 && open->length == 400);
  auto suffix = Range::ParseHttpHeader("bytes=-50", 500);
  CHECK_TRUE(suffix.has_value() && suffix->offset == 450 && suffix->length == 50);
  auto big_suffix = Range::ParseHttpHeader("bytes=-1000", 500);
  CHECK_TRUE(big_suffix.has_value() && big_suffix->offset == 0 && big_suffix->length == 500);
  auto clamped_http = Range::ParseHttpHeader("bytes=900-1200", 1000);
  CHECK_TRUE(clamped_http.has_value() && clamped_http->offset == 900 &&
             clamped_http->length == 100);
  auto spaced = Range::ParseHttpHeader(" bytes= 0 - 9 ", 100);
  CHECK_TRUE(spaced.has_value() && spaced->offset == 0 && spaced->length == 10);
  auto roundtrip = Range::ParseHttpHeader(*header, 1000);
  CHECK_TRUE(roundtrip.has_value() && roundtrip->offset == 10 && roundtrip->length == 5);

  CHECK_EQ(Range::ParseHttpHeader("bytes=100-200", 100).error(), UV_ERANGE);
  CHECK_EQ(Range::ParseHttpHeader("bytes=0-0", 0).error(), UV_ERANGE);
  CHECK_EQ(Range::ParseHttpHeader("bytes=-0", 100).error(), UV_EINVAL);
  CHECK_EQ(Range::ParseHttpHeader("bytes=5-2", 100).error(), UV_EINVAL);
  CHECK_EQ(Range::ParseHttpHeader("items=0-1", 100).error(), UV_EINVAL);
  CHECK_EQ(Range::ParseHttpHeader("bytes=0-1,3-4", 100).error(), UV_ENOTSUP);
  CHECK_EQ(Range::ParseHttpHeader("bytes=abc", 100).error(), UV_EINVAL);
  CHECK_EQ(Range::ParseHttpHeader("bytes=", 100).error(), UV_EINVAL);
}

UVPP_TEST(transfer, piece_source_fetch_and_verification_hooks) {
  PieceSourceInfo bad_info;
  bad_info.base_score = std::numeric_limits<double>::quiet_NaN();
  auto bad_score = PieceSource::Create(bad_info, nullptr, nullptr);
  CHECK_EQ(bad_score.error(), UV_EINVAL);
  CHECK_EQ(PieceSource::Create(Info(1, "empty"), nullptr, nullptr).error(), UV_EINVAL);

  LoopThread thread("uvpp.transfer.source");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<PieceSource> source;
  std::shared_ptr<PieceSource> range_only;
  thread.RunInLoopSync([&]() {
    auto created = PieceSource::Create(
        Info(1, "peer"),
        [](const Key& key, CancelToken) -> Task<Result<Blob>> {
          co_return Result<Blob>(MakeBlob(PieceText(key.index)));
        },
        [](const Range& range, CancelToken) -> Task<Result<Blob>> {
          co_return Result<Blob>(MakeBlob("range-" + std::to_string(range.offset) + "-" +
                                         std::to_string(range.length)));
        },
        PieceVerifier(),
        [](const Range& range, std::span<const std::byte> data) -> Result<void> {
          const std::string text = BlobText(Blob(data.begin(), data.end()));
          if (text != "range-" + std::to_string(range.offset) + "-" +
                         std::to_string(range.length)) {
            return uvpp::Error(UV_EPROTO);
          }
          return Result<void>{};
        });
    if (created) source = *created;
    auto created_range = PieceSource::Create(
        Info(2, "range-only"), nullptr,
        [](const Range& range, CancelToken) -> Task<Result<Blob>> {
          co_return Result<Blob>(MakeBlob(std::to_string(range.length)));
        });
    if (created_range) range_only = *created_range;
  });
  CHECK_TRUE(source != nullptr);
  CHECK_TRUE(range_only != nullptr);
  if (!source || !range_only) {
    thread.Stop();
    thread.Join();
    return;
  }
  CHECK_TRUE(source->supports_pieces());
  CHECK_TRUE(source->supports_ranges());
  CHECK_TRUE(!range_only->supports_pieces());
  CHECK_TRUE(range_only->supports_ranges());
  CHECK_EQ(range_only->info().id, std::uint64_t{2});
  CHECK_EQ(std::string(uvpp::transfer::SourceKindName(SourceKind::kServer)),
           std::string("server"));

  std::string text;
  int verify_ok = -2;
  int verify_bad = 0;
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(),
          RunImmediateChecks(source, &text, &verify_ok, &verify_bad, &done));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return done.load() == 1; }, 5s));
  CHECK_EQ(text, std::string("CCCC"));
  CHECK_EQ(verify_ok, 0);
  CHECK_EQ(verify_bad, UV_EPROTO);
  CHECK_EQ(source->stats().piece_requests, std::uint64_t{1});
  CHECK_EQ(source->stats().piece_ok, std::uint64_t{1});

  std::string range_text;
  int range_status = -1;
  std::atomic<int> range_done{0};
  UVPP_GO(thread.loop(),
          RunFetchRangeDirect(source, &range_text, &range_status, &range_done));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return range_done.load() == 1; }, 5s));
  CHECK_EQ(range_status, 0);
  CHECK_EQ(range_text, std::string("range-5-3"));
  CHECK_EQ(source->stats().range_ok, std::uint64_t{1});

  // range_only has no piece callback -> UV_ENOTSUP.
  std::atomic<int> unsupported_done{0};
  uvpp_test::Cell<int> unsupported{-1};
  UVPP_GO(thread.loop(), FetchPieceStatus(range_only, &unsupported_done, &unsupported));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return unsupported_done.load() == 1; }, 5s));
  CHECK_EQ(unsupported.get(), UV_ENOTSUP);

  thread.RunInLoopSync([&]() {
    source.reset();
    range_only.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transfer, piece_fetcher_parallel_retry_verify_and_auto_isolation) {
  LoopThread thread("uvpp.transfer.fetcher");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<PieceFetcher> fetcher;
  std::shared_ptr<PieceSource> bad;
  std::shared_ptr<PieceSource> good;
  int bad_calls = 0;
  int good_calls = 0;
  thread.RunInLoopSync([&]() {
    PieceFetcherOptions options;
    options.max_parallel = 2;
    options.max_attempts = 3;
    options.corruption_isolation_threshold = 2;
    auto created = PieceFetcher::Create(thread.loop(), options);
    if (created) fetcher = *created;
    auto bad_created = PieceSource::Create(
        Info(1, "corrupt"),
        [&bad_calls](const Key&, CancelToken) -> Task<Result<Blob>> {
          ++bad_calls;
          co_return Result<Blob>(MakeBlob(std::string(4, 'X')));
        },
        nullptr, PieceVerifier());
    if (bad_created) bad = *bad_created;
    auto good_created = PieceSource::Create(
        Info(2, "good"),
        [&good_calls](const Key& key, CancelToken) -> Task<Result<Blob>> {
          ++good_calls;
          co_return Result<Blob>(MakeBlob(PieceText(key.index)));
        },
        nullptr, PieceVerifier());
    if (good_created) good = *good_created;
  });
  CHECK_TRUE(fetcher && bad && good);
  if (!fetcher || !bad || !good) {
    thread.Stop();
    thread.Join();
    return;
  }
  CHECK_TRUE(fetcher->AddSource(bad).has_value());
  CHECK_EQ(fetcher->AddSource(bad).error(), UV_EEXIST);
  CHECK_EQ(fetcher->AddSource(nullptr).error(), UV_EINVAL);
  CHECK_TRUE(fetcher->AddSource(good).has_value());
  CHECK_EQ(fetcher->SourceCount(), std::size_t{2});

  std::atomic<int> done{0};
  uvpp_test::Cell<int> status{-1};
  std::vector<Blob> blobs;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 7, 0, 4, CancelToken{}, &done, &status,
                                        &blobs));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return done.load() == 1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(blobs.size(), std::size_t{4});
  for (std::size_t i = 0; i < blobs.size(); ++i) {
    CHECK_EQ(BlobText(blobs[i]), PieceText(static_cast<std::uint32_t>(i)));
  }
  const PieceFetcherStats stats = fetcher->stats();
  CHECK_EQ(stats.piece_requests, std::uint64_t{1});
  CHECK_EQ(stats.pieces_ok, std::uint64_t{4});
  CHECK_EQ(stats.verification_failures, std::uint64_t{2});
  CHECK_EQ(stats.isolated_sources, std::uint64_t{1});
  CHECK_EQ(stats.fetch_failures, std::uint64_t{0});
  CHECK_TRUE(stats.attempts >= 6);
  CHECK_TRUE(stats.retries >= 2);
  CHECK_EQ(bad_calls, 2);
  CHECK_EQ(good_calls, 4);
  CHECK_EQ(bad->stats().piece_requests, std::uint64_t{2});
  CHECK_EQ(good->stats().piece_ok, std::uint64_t{4});
  CHECK_TRUE(fetcher->Isolated(1));
  CHECK_TRUE(!fetcher->Isolated(2));
  CHECK_EQ(fetcher->SourceInflight(1), 0u);

  // Isolated source is skipped on subsequent batches.
  std::atomic<int> again_done{0};
  uvpp_test::Cell<int> again_status{-1};
  std::vector<Blob> again;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 7, 2, 2, CancelToken{}, &again_done,
                                        &again_status, &again));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return again_done.load() == 1; }, 5s));
  CHECK_EQ(again_status.get(), 0);
  CHECK_EQ(again.size(), std::size_t{2});
  CHECK_EQ(BlobText(again[0]), std::string("CCCC"));
  CHECK_EQ(BlobText(again[1]), std::string("DDDD"));
  CHECK_EQ(bad_calls, 2);
  CHECK_EQ(good_calls, 6);

  // Manual isolate / reinstate.
  CHECK_TRUE(fetcher->Isolate(1));
  CHECK_EQ(fetcher->stats().isolated_sources, std::uint64_t{1});  // already isolated
  CHECK_TRUE(fetcher->Isolate(2));
  CHECK_EQ(fetcher->stats().isolated_sources, std::uint64_t{2});
  CHECK_TRUE(fetcher->Reinstate(1));
  CHECK_TRUE(!fetcher->Isolated(1));
  CHECK_TRUE(fetcher->Reinstate(2));
  CHECK_TRUE(!fetcher->Isolate(999));
  CHECK_TRUE(!fetcher->Reinstate(999));
  CHECK_TRUE(fetcher->RemoveSource(1));
  CHECK_TRUE(!fetcher->HasSource(1));
  CHECK_TRUE(!fetcher->RemoveSource(1));
  CHECK_EQ(fetcher->SourceCount(), std::size_t{1});

  // Invalid fetcher options / null loop.
  CHECK_EQ(PieceFetcher::Create(nullptr).error(), UV_EINVAL);
  PieceFetcherOptions zero_parallel;
  zero_parallel.max_parallel = 0;
  CHECK_EQ(PieceFetcher::Create(thread.loop(), zero_parallel).error(), UV_EINVAL);
  PieceFetcherOptions zero_attempts;
  zero_attempts.max_attempts = 0;
  CHECK_EQ(PieceFetcher::Create(thread.loop(), zero_attempts).error(), UV_EINVAL);

  thread.RunInLoopSync([&]() {
    fetcher.reset();
    bad.reset();
    good.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transfer, piece_fetcher_failure_retry_exhaustion_and_unsupported) {
  LoopThread thread("uvpp.transfer.fail");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<PieceFetcher> fetcher;
  int a_calls = 0;
  int b_calls = 0;
  thread.RunInLoopSync([&]() {
    PieceFetcherOptions options;
    options.max_parallel = 2;
    options.max_attempts = 2;
    auto created = PieceFetcher::Create(thread.loop(), options);
    if (created) fetcher = *created;
  });
  CHECK_TRUE(fetcher != nullptr);
  if (!fetcher) {
    thread.Stop();
    thread.Join();
    return;
  }

  auto source_a = *PieceSource::Create(
      Info(1, "a"),
      [&a_calls](const Key&, CancelToken) -> Task<Result<Blob>> {
        ++a_calls;
        co_return uvpp::Error(UV_EIO);
      });
  auto source_b = *PieceSource::Create(
      Info(2, "b"),
      [&b_calls](const Key& key, CancelToken) -> Task<Result<Blob>> {
        ++b_calls;
        co_return Result<Blob>(MakeBlob(PieceText(key.index)));
      });
  CHECK_TRUE(fetcher->AddSource(source_a).has_value());
  CHECK_TRUE(fetcher->AddSource(source_b).has_value());

  std::atomic<int> done{0};
  uvpp_test::Cell<int> status{-1};
  std::vector<Blob> blobs;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, 0, 2, CancelToken{}, &done, &status,
                                        &blobs));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return done.load() == 1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(blobs.size(), std::size_t{2});
  CHECK_EQ(BlobText(blobs[0]), std::string("AAAA"));
  CHECK_EQ(BlobText(blobs[1]), std::string("BBBB"));
  CHECK_TRUE(fetcher->stats().fetch_failures >= 1);
  CHECK_EQ(fetcher->stats().verification_failures, std::uint64_t{0});

  // Two failing sources -> last error after max_attempts sources are exhausted.
  CHECK_TRUE(fetcher->RemoveSource(1));
  CHECK_TRUE(fetcher->RemoveSource(2));
  auto fail_eio = *PieceSource::Create(
      Info(3, "eio"), [](const Key&, CancelToken) -> Task<Result<Blob>> {
        co_return uvpp::Error(UV_EIO);
      });
  auto fail_unreach = *PieceSource::Create(
      Info(4, "unreach"), [](const Key&, CancelToken) -> Task<Result<Blob>> {
        co_return uvpp::Error(UV_EHOSTUNREACH);
      });
  CHECK_TRUE(fetcher->AddSource(fail_eio).has_value());
  CHECK_TRUE(fetcher->AddSource(fail_unreach).has_value());
  std::atomic<int> fail_done{0};
  uvpp_test::Cell<int> fail_status{0};
  std::vector<Blob> failed_blobs;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, 0, 1, CancelToken{}, &fail_done,
                                        &fail_status, &failed_blobs));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return fail_done.load() == 1; }, 5s));
  CHECK_EQ(fail_status.get(), UV_EHOSTUNREACH);
  CHECK_TRUE(failed_blobs.empty());

  // No source (or only a range source) for pieces -> UV_ENOTSUP.
  CHECK_TRUE(fetcher->RemoveSource(3));
  CHECK_TRUE(fetcher->RemoveSource(4));
  std::atomic<int> unsupported_done{0};
  uvpp_test::Cell<int> unsupported_status{0};
  std::vector<Blob> no_blobs;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, 0, 1, CancelToken{},
                                        &unsupported_done, &unsupported_status, &no_blobs));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return unsupported_done.load() == 1; }, 5s));
  CHECK_EQ(unsupported_status.get(), UV_ENOTSUP);

  auto range_only = *PieceSource::Create(
      Info(5, "range-only"), nullptr,
      [](const Range&, CancelToken) -> Task<Result<Blob>> {
        co_return Result<Blob>(MakeBlob("x"));
      });
  CHECK_TRUE(fetcher->AddSource(range_only).has_value());
  std::atomic<int> range_piece_done{0};
  uvpp_test::Cell<int> range_piece_status{0};
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, 0, 1, CancelToken{},
                                        &range_piece_done, &range_piece_status, &no_blobs));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return range_piece_done.load() == 1; }, 5s));
  CHECK_EQ(range_piece_status.get(), UV_ENOTSUP);

  // Empty request succeeds without a supporting source; overflow rejected.
  CHECK_TRUE(fetcher->RemoveSource(5));
  std::atomic<int> empty_done{0};
  uvpp_test::Cell<int> empty_status{-1};
  std::vector<Blob> empty;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, 0, 0, CancelToken{}, &empty_done,
                                        &empty_status, &empty));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return empty_done.load() == 1; }, 5s));
  CHECK_EQ(empty_status.get(), 0);
  CHECK_TRUE(empty.empty());
  std::atomic<int> overflow_done{0};
  uvpp_test::Cell<int> overflow_status{0};
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 3, UINT32_MAX, 2, CancelToken{},
                                        &overflow_done, &overflow_status, &empty));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return overflow_done.load() == 1; }, 5s));
  CHECK_EQ(overflow_status.get(), UV_EINVAL);

  thread.RunInLoopSync([&]() { fetcher.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transfer, piece_fetcher_cancellation_pre_and_inflight) {
  LoopThread thread("uvpp.transfer.cancel");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<PieceFetcher> fetcher;
  auto calls = std::make_shared<std::atomic<int>>(0);
  thread.RunInLoopSync([&]() {
    PieceFetcherOptions options;
    options.max_parallel = 2;
    auto created = PieceFetcher::Create(thread.loop(), options);
    if (created) fetcher = *created;
    auto source = *PieceSource::Create(
        Info(1, "slow"),
        [calls](const Key&, CancelToken token) -> Task<Result<Blob>> {
          calls->fetch_add(1, std::memory_order_relaxed);
          return DelayedBlob(MakeBlob("AAAA"), 100ms, std::move(token));
        });
    if (fetcher) (void)fetcher->AddSource(source);
  });
  CHECK_TRUE(fetcher != nullptr);
  if (!fetcher) {
    thread.Stop();
    thread.Join();
    return;
  }

  // Already-cancelled token: no request reaches the source.
  std::shared_ptr<CancelSource> pre = std::make_shared<CancelSource>(thread.loop());
  pre->Cancel();
  std::atomic<int> pre_done{0};
  uvpp_test::Cell<int> pre_status{0};
  std::vector<Blob> pre_out;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 1, 0, 1, pre->Token(), &pre_done,
                                        &pre_status, &pre_out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return pre_done.load() == 1; }, 5s));
  CHECK_EQ(pre_status.get(), UV_ECANCELED);
  CHECK_EQ(calls->load(), 0);

  // In-flight cancellation: the source observes its derived token and aborts.
  auto cancel = std::make_shared<CancelSource>(thread.loop());
  std::atomic<int> done{0};
  uvpp_test::Cell<int> status{0};
  std::vector<Blob> out;
  UVPP_GO(thread.loop(), RunFetchPieces(fetcher, 1, 0, 2, cancel->Token(), &done, &status,
                                        &out));
  UVPP_GO(thread.loop(), CancelLater(cancel, 15ms));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return done.load() == 1; }, 5s));
  CHECK_EQ(status.get(), UV_ECANCELED);
  CHECK_TRUE(out.empty());
  CHECK_TRUE(calls->load() >= 1);

  thread.RunInLoopSync([&]() { fetcher.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transfer, piece_fetcher_range_split_verify_retry_and_parallelism) {
  LoopThread thread("uvpp.transfer.ranges");
  CHECK_EQ(thread.Start(), 0);
  auto backing = std::make_shared<std::string>();
  for (int i = 0; i < 4096; ++i) backing->push_back(static_cast<char>(i % 251));

  auto range_verify = [backing](const Range& range, std::span<const std::byte> data) -> Result<void> {
    if (range.offset > backing->size() || range.length > backing->size() - range.offset) {
      return uvpp::Error(UV_ERANGE);
    }
    const std::string expected = backing->substr(static_cast<std::size_t>(range.offset),
                                                 static_cast<std::size_t>(range.length));
    const std::string got = BlobText(Blob(data.begin(), data.end()));
    if (got != expected) return uvpp::Error(UV_EPROTO);
    return Result<void>{};
  };

  std::shared_ptr<PieceFetcher> fetcher;
  auto bad_calls = std::make_shared<int>(0);
  auto good_calls = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    PieceFetcherOptions options;
    options.max_parallel = 2;
    options.max_attempts = 3;
    auto created = PieceFetcher::Create(thread.loop(), options);
    if (created) fetcher = *created;
    auto bad = *PieceSource::Create(
        Info(1, "bad-range"),
        [](const Key&, CancelToken) -> Task<Result<Blob>> {
          co_return uvpp::Error(UV_ENOTSUP);
        },
        [backing, bad_calls](const Range& range, CancelToken token) -> Task<Result<Blob>> {
          ++(*bad_calls);
          return SliceBacking(backing, range, true, std::move(token));
        },
        {}, range_verify);
    auto good = *PieceSource::Create(
        Info(2, "good-range"),
        [](const Key&, CancelToken) -> Task<Result<Blob>> {
          co_return uvpp::Error(UV_ENOTSUP);
        },
        [backing, good_calls](const Range& range, CancelToken token) -> Task<Result<Blob>> {
          ++(*good_calls);
          return SliceBacking(backing, range, false, std::move(token));
        },
        {}, range_verify);
    if (fetcher) {
      (void)fetcher->AddSource(bad);
      (void)fetcher->AddSource(good);
    }
  });
  CHECK_TRUE(fetcher != nullptr);
  if (!fetcher) {
    thread.Stop();
    thread.Join();
    return;
  }

  auto split = Range::Bytes(0, 4096).Split(1024);
  CHECK_TRUE(split.has_value());
  if (!split) {
    thread.RunInLoopSync([&]() { fetcher.reset(); });
    thread.Stop();
    thread.Join();
    return;
  }
  std::atomic<int> done{0};
  uvpp_test::Cell<int> status{-1};
  std::vector<Blob> parts;
  UVPP_GO(thread.loop(), RunFetchRanges(fetcher, *split, CancelToken{}, &done, &status, &parts));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return done.load() == 1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(parts.size(), std::size_t{4});
  for (std::size_t i = 0; i < parts.size() && i < split->size(); ++i) {
    const std::string expected = backing->substr(i * 1024, 1024);
    CHECK_EQ(BlobText(parts[i]), expected);
  }
  // Depending on worker interleaving, the bad source is hit at least once and
  // its corruption is retried on the good source.
  CHECK_TRUE(*bad_calls >= 1);
  CHECK_TRUE(*good_calls >= 4);
  CHECK_TRUE(fetcher->stats().verification_failures >= 1);
  CHECK_TRUE(fetcher->stats().retries >= 1);
  CHECK_EQ(fetcher->stats().ranges_ok, std::uint64_t{4});
  CHECK_EQ(fetcher->stats().range_requests, std::uint64_t{1});

  // Single FetchRange convenience + validation.
  std::atomic<int> one_done{0};
  uvpp_test::Cell<int> one_status{-1};
  std::string one_text;
  UVPP_GO(thread.loop(), RunFetchRange(fetcher, Range::Bytes(2000, 500), &one_done,
                                       &one_status, &one_text));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return one_done.load() == 1; }, 5s));
  CHECK_EQ(one_status.get(), 0);
  CHECK_EQ(one_text, backing->substr(2000, 500));

  std::atomic<int> empty_done{0};
  uvpp_test::Cell<int> empty_status{0};
  std::vector<Blob> empty_out;
  UVPP_GO(thread.loop(), RunFetchRanges(fetcher, {}, CancelToken{}, &empty_done,
                                        &empty_status, &empty_out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return empty_done.load() == 1; }, 5s));
  CHECK_EQ(empty_status.get(), 0);
  CHECK_TRUE(empty_out.empty());

  std::atomic<int> invalid_done{0};
  uvpp_test::Cell<int> invalid_status{0};
  UVPP_GO(thread.loop(), RunFetchRanges(fetcher, {Range::Bytes(0, 0)}, CancelToken{},
                                        &invalid_done, &invalid_status, &empty_out));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return invalid_done.load() == 1; }, 5s));
  CHECK_EQ(invalid_status.get(), UV_EINVAL);

  // Parallelism: 4 independent ranges on one 20 ms source -> all in flight.
  auto probe = std::make_shared<ParallelProbe>();
  auto parallel_state = std::make_shared<ParallelSource>();
  parallel_state->backing = backing;
  parallel_state->probe = probe;
  std::shared_ptr<PieceFetcher> parallel_fetcher;
  thread.RunInLoopSync([&]() {
    PieceFetcherOptions options;
    options.max_parallel = 4;
    auto created = PieceFetcher::Create(thread.loop(), options);
    if (created) parallel_fetcher = *created;
    auto source = *PieceSource::Create(
        Info(9, "parallel"), nullptr,
        [parallel_state](const Range& range, CancelToken token) -> Task<Result<Blob>> {
          return ParallelSlice(parallel_state, range, 20ms, std::move(token));
        },
        {}, range_verify);
    if (parallel_fetcher) (void)parallel_fetcher->AddSource(source);
  });
  CHECK_TRUE(parallel_fetcher != nullptr);
  if (parallel_fetcher) {
    std::atomic<int> par_done{0};
    uvpp_test::Cell<int> par_status{-1};
    std::vector<Blob> par_parts;
    UVPP_GO(thread.loop(), RunFetchRanges(parallel_fetcher, *split, CancelToken{},
                                          &par_done, &par_status, &par_parts));
    CHECK_TRUE(uvpp_test::WaitFor([&] { return par_done.load() == 1; }, 5s));
    CHECK_EQ(par_status.get(), 0);
    CHECK_EQ(par_parts.size(), std::size_t{4});
    CHECK_TRUE(probe->max_active >= 2);
    CHECK_EQ(probe->calls, 4);
    CHECK_EQ(parallel_fetcher->stats().ranges_ok, std::uint64_t{4});
    CHECK_EQ(parallel_fetcher->stats().retries, std::uint64_t{0});
  }

  thread.RunInLoopSync([&]() {
    parallel_fetcher.reset();
    fetcher.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transfer, range_pieces_align_with_pcdn_scheduler) {
  // Existing PCDN scheduling remains the strategy layer: the generic piece
  // range maps 1:1 to Scheduler::DemandRange and its dispatched keys.
  const Range range = Range::Pieces(3, 2);
  uvpp::pcdn::Options options;
  options.range_batch = 4;
  uvpp::pcdn::Scheduler scheduler(options);
  uvpp::pcdn::SourceInfo source;
  source.id = 11;
  source.kind = uvpp::pcdn::SourceKind::kPeer;
  scheduler.AddSource(source);
  scheduler.DemandRange(42, static_cast<uvpp::piece::Index>(range.offset),
                        static_cast<uvpp::piece::Index>(range.length), 100);
  auto dispatch = scheduler.Next(100);
  CHECK_TRUE(dispatch.has_value());
  if (dispatch) {
    CHECK_EQ(dispatch->keys.size(), std::size_t{2});
    CHECK_EQ(dispatch->keys[0].group, std::uint64_t{42});
    CHECK_EQ(dispatch->keys[0].index, 3u);
    CHECK_EQ(dispatch->keys[1].index, 4u);
    scheduler.OnResult(dispatch->token, true, 101);
  }
  CHECK_EQ(scheduler.pending(), std::size_t{0});
  CHECK_EQ(scheduler.inflight_batches(), std::size_t{0});
}

#endif  // UVPP_HAS_TRANSFER_RANGE
