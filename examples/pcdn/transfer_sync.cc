// Server-to-server large-file sync over the generic transfer::Range /
// transfer::PieceFetcher layer.
//
// SPDX-License-Identifier: MIT
//
// Two mirror nodes serve byte ranges; one mirror returns corrupted bytes and is
// isolated after repeated verification failures, while the healthy mirror
// completes the sync. The same PieceFetcher is also what a client or P2P layer
// uses for piece-keyed fetches — only the Range unit differs.

#include <uvpp/pcdn/transfer.h>
#include <uvpp/uvpp.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace {

using uvpp::CancelToken;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;
using uvpp::piece::Blob;
using uvpp::transfer::PieceFetcher;
using uvpp::transfer::PieceFetcherOptions;
using uvpp::transfer::PieceSource;
using uvpp::transfer::PieceSourceInfo;
using uvpp::transfer::Range;
using uvpp::transfer::SourceKind;

std::shared_ptr<std::string> MakePayload(std::size_t size) {
  auto payload = std::make_shared<std::string>(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    (*payload)[i] = static_cast<char>((i * 131u + (i >> 8) * 17u) & 0xFFu);
  }
  return payload;
}

Task<Result<Blob>> ServeRange(std::shared_ptr<const std::string> backing, Range range,
                              bool corrupt, CancelToken token) {
  if (token.cancelled()) co_return uvpp::Error(UV_ECANCELED);
  if (range.offset > backing->size() || range.length > backing->size() - range.offset) {
    co_return uvpp::Error(UV_ERANGE);
  }
  Blob data(static_cast<std::size_t>(range.length));
  if (!data.empty()) {
    std::memcpy(data.data(), backing->data() + range.offset, data.size());
    if (corrupt) data[0] ^= std::byte{0x5A};
  }
  co_return Result<Blob>(std::move(data));
}

Task<void> SyncExample(Loop* loop, std::shared_ptr<std::string> payload, int* failures) {
  constexpr std::uint64_t kChunkBytes = 64 * 1024;
  auto ranges = Range::Bytes(0, payload->size()).Split(kChunkBytes);
  if (!ranges) {
    std::fprintf(stderr, "split failed: %s\n", uv_strerror(ranges.error()));
    ++*failures;
    loop->Stop();
    co_return;
  }

  // Integrity hook: XXH64 over the returned range must match the mirror baseline.
  auto verify = [payload](const Range& range, std::span<const std::byte> data) -> Result<void> {
    if (range.offset > payload->size() || range.length > payload->size() - range.offset ||
        data.size() != range.length) {
      return uvpp::Error(UV_EPROTO);
    }
    const auto* expected_ptr = reinterpret_cast<const std::byte*>(payload->data() + range.offset);
    auto expected = uvpp::hash::Xxh64Sum(std::span<const std::byte>(expected_ptr, range.length));
    auto actual = uvpp::hash::Xxh64Sum(data);
    if (!expected || !actual || *expected != *actual) return uvpp::Error(UV_EPROTO);
    return Result<void>{};
  };

  auto bad = *PieceSource::Create(
      PieceSourceInfo{1, "mirror-corrupt", SourceKind::kMirror, 0.5}, nullptr,
      [payload](const Range& range, CancelToken token) -> Task<Result<Blob>> {
        return ServeRange(payload, range, /*corrupt=*/true, std::move(token));
      },
      nullptr, verify);
  auto good = *PieceSource::Create(
      PieceSourceInfo{2, "mirror-healthy", SourceKind::kMirror, 1.0}, nullptr,
      [payload](const Range& range, CancelToken token) -> Task<Result<Blob>> {
        return ServeRange(payload, range, /*corrupt=*/false, std::move(token));
      },
      nullptr, verify);

  PieceFetcherOptions options;
  options.max_parallel = 4;
  options.max_attempts = 4;
  options.corruption_isolation_threshold = 2;
  auto fetcher_result = PieceFetcher::Create(loop, options);
  if (!fetcher_result) {
    std::fprintf(stderr, "fetcher create failed: %s\n", uv_strerror(fetcher_result.error()));
    ++*failures;
    loop->Stop();
    co_return;
  }
  auto fetcher = *fetcher_result;
  if (!fetcher->AddSource(bad)) ++*failures;
  if (!fetcher->AddSource(good)) ++*failures;

  auto fetched = co_await fetcher->FetchRanges(*ranges);
  if (!fetched) {
    std::fprintf(stderr, "range sync failed: %s\n", uv_strerror(fetched.error()));
    ++*failures;
    loop->Stop();
    co_return;
  }

  std::string assembled;
  assembled.reserve(payload->size());
  for (std::size_t i = 0; i < fetched->size(); ++i) {
    const auto& part = (*fetched)[i];
    assembled.append(reinterpret_cast<const char*>(part.data()), part.size());
  }
  if (assembled != *payload) {
    std::fprintf(stderr, "assembled payload differs from source\n");
    ++*failures;
  }

  const auto stats = fetcher->stats();
  std::printf("synced %zu bytes in %zu ranges (retries=%llu, verification_failures=%llu, "
              "bad_mirror_isolated=%s)\n",
              assembled.size(), fetched->size(),
              static_cast<unsigned long long>(stats.retries),
              static_cast<unsigned long long>(stats.verification_failures),
              fetcher->Isolated(1) ? "yes" : "no");
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }
  int failures = 0;
  auto payload = MakePayload(2 * 1024 * 1024);
  UVPP_GO(loop.get(), SyncExample(loop.get(), payload, &failures));
  loop->Run();
  return failures == 0 ? 0 : 1;
}
