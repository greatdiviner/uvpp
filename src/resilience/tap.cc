// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/tap.h>

#if defined(UVPP_HAS_TAP) && UVPP_HAS_TAP

#include <uvpp/core/clock.h>

#include <algorithm>
#include <utility>

namespace uvpp {
namespace tap {

const char* DirectionName(Direction direction) noexcept {
  return direction == Direction::kInbound ? "inbound" : "outbound";
}

Tap::Tap(std::shared_ptr<Stream> inner, Sink sink, Options options)
    : inner_(std::move(inner)), sink_(std::move(sink)), options_(std::move(options)) {}

Result<std::shared_ptr<Tap>> Tap::Wrap(std::shared_ptr<Stream> inner, Sink sink, Options options) {
  if (!inner || !sink || options.sample_every == 0) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<Tap>(new Tap(std::move(inner), std::move(sink), std::move(options)));
}

void Tap::Capture(Direction direction, std::string_view data) {
  if (data.empty()) {
    return;
  }
  if (options_.filter_by_tag && options_.context.tag != options_.required_tag) {
    ++stats_.tag_filtered;
    return;
  }
  if (!options_.enabled || !sink_) {
    return;
  }
  ++stats_.events_seen;
  const std::uint32_t every = options_.sample_every == 0 ? 1 : options_.sample_every;
  if (every > 1 && ((stats_.events_seen - 1) % every) != 0) {
    ++stats_.sampled_out;
    return;
  }
  if (options_.max_capture_bytes != 0 && stats_.captured_bytes >= options_.max_capture_bytes) {
    ++stats_.suppressed_events;
    return;
  }
  std::size_t take = data.size();
  bool truncated = false;
  if (options_.max_capture_bytes != 0) {
    const std::size_t remaining = options_.max_capture_bytes - stats_.captured_bytes;
    if (take > remaining) {
      take = remaining;
      truncated = true;
      ++stats_.truncated_events;
    }
  }
  if (take == 0) {
    ++stats_.suppressed_events;
    return;
  }
  Event event;
  event.sequence = ++next_sequence_;
  event.direction = direction;
  event.timestamp_ns = MonotonicNanos();
  event.context = options_.context;
  event.data.assign(data.data(), take);
  event.truncated = truncated;
  ++stats_.captured_events;
  stats_.captured_bytes += take;
  sink_(event);
}

Task<Result<std::string>> Tap::ReadChunk(CancelToken token) {
  auto result = co_await inner_->Read(std::move(token));
  if (result) {
    Capture(Direction::kInbound, *result);
  }
  co_return result;
}

Task<Result<std::size_t>> Tap::WriteV(std::span<const std::string_view> parts, CancelToken token) {
  auto result = co_await inner_->WriteV(parts, std::move(token));
  if (result && *result > 0) {
    std::string captured;
    captured.reserve(*result);
    std::size_t remaining = *result;
    for (const auto& part : parts) {
      if (remaining == 0) {
        break;
      }
      const std::size_t take = std::min(remaining, part.size());
      captured.append(part.data(), take);
      remaining -= take;
    }
    Capture(Direction::kOutbound, captured);
  }
  co_return result;
}

Task<Result<std::size_t>> Tap::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                           std::string_view slice, CancelToken token) {
  auto result = co_await inner_->WriteShared(owner, slice, std::move(token));
  if (result && *result > 0 && owner) {
    const std::string_view data = slice.empty() ? std::string_view(owner->View()) : slice;
    Capture(Direction::kOutbound, data.substr(0, std::min(data.size(), *result)));
  }
  co_return result;
}

}  // namespace tap
}  // namespace uvpp

#endif  // UVPP_HAS_TAP
