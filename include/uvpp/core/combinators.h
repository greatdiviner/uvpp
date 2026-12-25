// uvpp - Go-style coroutine combinators inspired by io/context/errgroup patterns.
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/go.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {

/// Outcome of Copy()/CopyN(): bytes actually written to the destination.
struct CopyResult {
  std::uint64_t bytes = 0;
};

/// Copies |src| to |dst| until |src| reports `UV_EOF` (normal completion) or any
/// error occurs.  Uses `Read()` one chunk at a time so memory stays bounded;
/// back pressure comes from `Stream::Write()`'s watermark.
inline Task<Result<CopyResult>> Copy(Stream& src, Stream& dst, CancelToken token = {}) {
  CopyResult result{};
  for (;;) {
    auto chunk = co_await src.Read(token);
    if (!chunk) {
      if (IsError(chunk, UV_EOF)) {
        co_return result;
      }
      co_return Error(chunk.error());
    }
    if (chunk->empty()) {
      continue;
    }
    auto written = co_await dst.Write(*chunk, token);
    if (!written) {
      co_return Error(written.error());
    }
    result.bytes += *written;
  }
}

/// Copies at most |n| bytes, like Go's `io.CopyN`: exactly |n| bytes is
/// success, a clean EOF before that is `UV_EOF`, and any bytes past the limit
/// stay in |src|'s pending buffer (via `ReadAtMost`) for the next reader.
inline Task<Result<CopyResult>> CopyN(Stream& src, Stream& dst, std::size_t n,
                                      CancelToken token = {}) {
  CopyResult result{};
  if (n == 0) {
    co_return result;
  }
  while (result.bytes < n) {
    const std::size_t want = n - static_cast<std::size_t>(result.bytes);
    auto chunk = co_await src.ReadAtMost(want, token);
    if (!chunk) {
      if (IsError(chunk, UV_EOF)) {
        co_return Error(UV_EOF);  // fewer than n bytes available
      }
      co_return Error(chunk.error());
    }
    if (chunk->empty()) {
      continue;
    }
    auto written = co_await dst.Write(*chunk, token);
    if (!written) {
      co_return Error(written.error());
    }
    result.bytes += *written;
  }
  co_return result;
}

/// Go-style single-flight deduplication for a loop-affine key space: concurrent
/// `Do(key, fn)` callers for the same key share one running call and its
/// `Result<T>`.  The map is erased before the result is broadcast, so a later
/// caller with the same key starts a fresh call.  A cancelled waiter only stops
/// waiting; the leader continues and serves the remaining callers.
template <class T>
  requires std::copy_constructible<T>
class Singleflight {
  struct Call {
    Event done;
    std::shared_ptr<Result<T>> result;
  };

 public:
  Singleflight() = default;
  Singleflight(const Singleflight&) = delete;
  Singleflight& operator=(const Singleflight&) = delete;

  template <class Fn>
  requires std::invocable<Fn&> && std::same_as<std::invoke_result_t<Fn&>, Task<Result<T>>>
  Task<Result<T>> Do(std::string key, Fn fn) {
    auto it = calls_.find(key);
    if (it != calls_.end()) {
      auto call = it->second;
      auto waited = co_await call->done;
      if (!waited) {
        co_return Error(waited.error());
      }
      if (!call->result) {
        co_return Error(UV_ECANCELED);
      }
      co_return *call->result;
    }
    auto call = std::make_shared<Call>();
    calls_[key] = call;
    Result<T> result = co_await fn();
    call->result = std::make_shared<Result<T>>(std::move(result));
    auto current = calls_.find(key);
    if (current != calls_.end() && current->second == call) {
      calls_.erase(current);
    }
    auto out = *call->result;
    call->done.Set();
    co_return out;
  }

  std::size_t in_flight() const noexcept { return calls_.size(); }

 private:
  std::unordered_map<std::string, std::shared_ptr<Call>> calls_;
};

namespace detail {

template <class T>
Task<Result<void>> ForwardChannel(Channel<T>* input, Channel<T>* output, CancelToken token) {
  for (;;) {
    auto value = co_await input->Recv(token);
    if (!value) {
      if (IsError(value, UV_EOF)) {
        co_return Result<void>{};
      }
      co_return Error(value.error());
    }
    auto sent = co_await output->Send(std::move(*value), token);
    if (!sent) {
      co_return Error(sent.error());
    }
  }
}

}  // namespace detail

/// Merges all |inputs| into |out| (Go fan-in over channels).  Spawns one
/// forwarder per input on |loop|, waits for every one, then closes |out|.  The
/// first error is returned after all forwarders have finished; normal input EOF
/// closes the source side only.  Pass a shared token to cancel the whole merge.
template <class T>
Task<Result<void>> FanIn(Loop* loop, std::vector<Channel<T>*> inputs, Channel<T>& out,
                         CancelToken token = {}) {
  if (loop == nullptr) {
    co_return Error(UV_EINVAL);
  }
  std::vector<JoinHandle> handles;
  handles.reserve(inputs.size());
  for (auto* input : inputs) {
    if (input == nullptr) {
      for (auto& handle : handles) handle.Cancel();
      out.Close();
      co_return Error(UV_EINVAL);
    }
    handles.push_back(Spawn(loop, detail::ForwardChannel(input, &out, token)));
  }
  int first_error = 0;
  for (auto& handle : handles) {
    auto joined = co_await handle;
    if (!joined && first_error == 0) {
      first_error = joined.error();
    }
  }
  out.Close();
  if (first_error != 0) {
    co_return Error(first_error);
  }
  co_return Result<void>{};
}

/// Broadcasts every value from |input| to all |outputs| (Go fan-out).  All
/// outputs receive copies in the same order; input EOF/error closes all outputs.
/// A copyable T is required because every output receives its own value.
template <class T>
  requires std::copy_constructible<T>
Task<Result<void>> FanOut(Channel<T>& input, std::vector<Channel<T>*> outputs,
                          CancelToken token = {}) {
  if (outputs.empty()) {
    co_return Error(UV_EINVAL);
  }
  auto close_all = [&]() {
    for (auto* output : outputs) {
      if (output != nullptr) output->Close();
    }
  };
  for (;;) {
    auto value = co_await input.Recv(token);
    if (!value) {
      close_all();
      if (IsError(value, UV_EOF)) {
        co_return Result<void>{};
      }
      co_return Error(value.error());
    }
    for (auto* output : outputs) {
      if (output == nullptr) {
        close_all();
        co_return Error(UV_EINVAL);
      }
      auto sent = co_await output->Send(*value, token);
      if (!sent) {
        close_all();
        co_return Error(sent.error());
      }
    }
  }
}

/// One-stage pipeline: reads T values from |input|, maps each with |fn| (either
/// `Out` or `Result<Out>`), writes them to |output|, and closes |output| on
/// input EOF or failure.  Chain stages by connecting output -> next input.
template <class In, class Out, class Fn>
  requires std::invocable<Fn&, In>
Task<Result<void>> Pipeline(Channel<In>& input, Channel<Out>& output, Fn fn,
                            CancelToken token = {}) {
  using Mapped = std::invoke_result_t<Fn&, In>;
  for (;;) {
    auto value = co_await input.Recv(token);
    if (!value) {
      output.Close();
      if (IsError(value, UV_EOF)) {
        co_return Result<void>{};
      }
      co_return Error(value.error());
    }
    Result<Out> mapped = [&]() -> Result<Out> {
      if constexpr (std::is_same_v<std::decay_t<Mapped>, Result<Out>>) {
        return fn(std::move(*value));
      } else {
        return Result<Out>(fn(std::move(*value)));
      }
    }();
    if (!mapped) {
      output.Close();
      co_return Error(mapped.error());
    }
    auto sent = co_await output.Send(std::move(*mapped), token);
    if (!sent) {
      output.Close();
      co_return Error(sent.error());
    }
  }
}

}  // namespace uvpp
