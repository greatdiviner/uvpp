// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/core/mock_stream.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "uvpp/core/go.h"  // detail::ParkNode / HookRegistration: the parking shape

namespace uvpp {

struct MockStream::Impl {
  Loop* loop = nullptr;
  std::weak_ptr<MockStream> peer;

  std::string readable;   ///< bytes this end can read (fed locally or written by the peer)
  std::string written;    ///< bytes this end wrote
  std::vector<std::shared_ptr<detail::ParkNode>> readers;
  std::vector<std::shared_ptr<detail::ParkNode>> close_waiters;

  std::size_t read_chunk = 0;
  std::size_t write_chunk = 0;
  int next_read_error = 0;
  int next_write_error = 0;

  bool closed = false;        ///< this end was closed: reads/writes fail
  bool write_closed = false;  ///< this end sent FIN: further writes fail
  bool peer_finished = false; ///< peer sent FIN: EOF once |readable| drains
};

namespace {

/// Wakes every parked reader of |impl|. Callers must have data to hand over, or
/// have decided the reader should see EOF/error.
void WakeReaders(MockStream::Impl* impl, int code) {
  auto waiters = std::move(impl->readers);
  impl->readers.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(code);
    node->Wake();
  }
}

/// One parked `MockStream::Read()`. Heap node + cancellation hook, the same shape
/// as every other awaiter in the library (§16.6 of DESIGN.md).
class ReadAwaiter {
 public:
  ReadAwaiter(MockStream::Impl* impl, CancelToken token) noexcept
      : impl_(impl), loop_(impl->loop), token_(std::move(token)) {}

  ReadAwaiter(ReadAwaiter&& other) noexcept
      : impl_(other.impl_), loop_(other.loop_), token_(std::move(other.token_)),
        node_(std::move(other.node_)), hook_(std::move(other.hook_)), code_(other.code_) {}

  ReadAwaiter(const ReadAwaiter&) = delete;
  ReadAwaiter& operator=(const ReadAwaiter&) = delete;

  ~ReadAwaiter() {
    hook_.Reset();
    if (node_ && !node_->done) {
      // The frame died (cancelled, or the whole coroutine was destroyed): make
      // sure the node is out of the list and will not be resumed.
      node_->done = true;
      node_->error = UV_ECANCELED;
      node_->waiter.handle = {};
      detail::DropNode(impl_->readers, node_);
    }
  }

  bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (token_.cancelled()) {
      code_ = UV_ECANCELED;
      return false;
    }
    if (node_ && node_->done) return false;
    auto node = std::make_shared<detail::ParkNode>();
    node->waiter.Park(handle, loop_);
    node_ = node;
    impl_->readers.push_back(node);
    if (token_.valid()) {
      Impl* impl = impl_;
      hook_ = detail::HookRegistration(token_.state(), [impl, node]() {
        if (detail::DropNode(impl->readers, node) && !node->done) {
          node->Finish(UV_ECANCELED);
          node->Wake();
        }
      });
    }
    return true;
  }

  Result<void> await_resume() {
    hook_.Reset();
    const int code = node_ ? node_->error : code_;
    return code < 0 ? Result<void>(Error(code)) : Result<void>{};
  }

 private:
  using Impl = MockStream::Impl;

  Impl* impl_ = nullptr;
  Loop* loop_ = nullptr;
  CancelToken token_;
  std::shared_ptr<detail::ParkNode> node_;
  detail::HookRegistration hook_;
  int code_ = 0;
};

/// One parked `MockStream::WaitClosed()`.
class CloseAwaiter {
 public:
  CloseAwaiter(std::shared_ptr<detail::ParkNode> node, Loop* loop) noexcept
      : node_(std::move(node)), loop_(loop) {}

  bool await_ready() const noexcept { return node_->done; }

  bool await_suspend(std::coroutine_handle<> handle) {
    // Close() may have run between "push" and "suspend"; `await_ready` covers the
    // common case, this closes the window completely.
    if (node_->done) return false;
    node_->waiter.Park(handle, loop_);
    return true;
  }

  Result<void> await_resume() const {
    return node_->error < 0 ? Result<void>(Error(node_->error)) : Result<void>{};
  }

 private:
  std::shared_ptr<detail::ParkNode> node_;
  Loop* loop_ = nullptr;
};

}  // namespace

MockStream::MockStream(Loop* loop) : impl_(new Impl) { impl_->loop = loop; }

MockStream::~MockStream() = default;

std::shared_ptr<MockStream> MockStream::Create(Loop* loop) {
  return std::shared_ptr<MockStream>(new MockStream(loop));
}

MockStream::Pair MockStream::CreatePair(Loop* loop) {
  Pair pair;
  pair.client = Create(loop);
  pair.server = Create(loop);
  Connect(pair.client, pair.server);
  return pair;
}

void MockStream::Connect(const std::shared_ptr<MockStream>& a, const std::shared_ptr<MockStream>& b) {
  if (a) a->impl_->peer = b;
  if (b) b->impl_->peer = a;
}

void MockStream::Feed(std::string_view bytes) {
  if (bytes.empty()) return;
  impl_->readable.append(bytes.data(), bytes.size());
  WakeReaders(impl_.get(), 0);
}

const std::string& MockStream::written() const noexcept { return impl_->written; }

std::string MockStream::TakeWritten() {
  std::string out = std::move(impl_->written);
  impl_->written.clear();
  return out;
}

void MockStream::ClearWritten() { impl_->written.clear(); }

std::size_t MockStream::ReadableSize() const noexcept { return impl_->readable.size(); }

void MockStream::SetReadChunk(std::size_t bytes) noexcept { impl_->read_chunk = bytes; }

void MockStream::FailNextRead(int code) noexcept { impl_->next_read_error = code; }

void MockStream::FailNextWrite(int code) noexcept { impl_->next_write_error = code; }

void MockStream::SetWriteChunk(std::size_t bytes) noexcept { impl_->write_chunk = bytes; }

Loop* MockStream::loop() const noexcept { return impl_->loop; }

bool MockStream::IsOpen() const noexcept { return !impl_->closed; }

std::string MockStream::LocalName() const { return "mock"; }

std::string MockStream::PeerName() const { return "mock:peer"; }

Task<Result<std::string>> MockStream::ReadChunk(CancelToken token) {
  for (;;) {
    // A scripted failure fires even when bytes are buffered: a real read can fail
    // with data in flight, and that is exactly the case tests need to reproduce.
    if (impl_->next_read_error != 0) {
      const int code = impl_->next_read_error;
      impl_->next_read_error = 0;
      co_return Error(code);
    }
    if (!impl_->readable.empty()) {
      const std::size_t take = impl_->read_chunk == 0
                                   ? impl_->readable.size()
                                   : std::min(impl_->read_chunk, impl_->readable.size());
      std::string out = impl_->readable.substr(0, take);
      impl_->readable.erase(0, take);
      co_return out;
    }
    if (impl_->closed || impl_->peer_finished) {
      co_return Error(UV_EOF);
    }
    // Nothing buffered: park. Naming the awaiter keeps GCC 11 from destroying the
    // temporary too early (§16.12).
    ReadAwaiter awaiter(impl_.get(), token);
    auto waited = co_await awaiter;
    if (!waited) co_return Error(waited.error());
  }
}

Task<Result<std::size_t>> MockStream::WriteV(std::span<const std::string_view> parts,
                                             CancelToken token) {
  if (impl_->next_write_error != 0) {
    const int code = impl_->next_write_error;
    impl_->next_write_error = 0;
    co_return Error(code);
  }
  if (impl_->closed) co_return Error(UV_EBADF);
  if (impl_->write_closed) co_return Error(UV_EPIPE);
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  std::size_t total = 0;
  for (const std::string_view part : parts) total += part.size();
  if (total == 0) co_return std::size_t{0};

  // Coalesce like every other transport (one "write" is one payload), then
  // deliver it in `write_chunk` sized pieces: that models a transport whose
  // kernel buffer accepts less than the caller offered, without ever reporting a
  // short write to the caller - `Stream`'s contract is "the whole buffer".
  std::string payload;
  payload.reserve(total);
  for (const std::string_view part : parts) payload.append(part.data(), part.size());
  impl_->written.append(payload);

  auto peer = impl_->peer.lock();
  MockStream::Impl* theirs = peer ? peer->impl_.get() : nullptr;
  if (theirs != nullptr && theirs->closed) co_return Error(UV_EPIPE);

  std::size_t offset = 0;
  while (offset < payload.size()) {
    const std::size_t n =
        impl_->write_chunk == 0 ? payload.size() - offset : std::min(impl_->write_chunk, payload.size() - offset);
    if (theirs != nullptr) {
      theirs->readable.append(payload.data() + offset, n);
      WakeReaders(theirs, 0);
    }
    offset += n;
  }
  co_return total;
}

Task<Result<std::size_t>> MockStream::WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                                  std::string_view slice, CancelToken token) {
  if (owner == nullptr) co_return Error(UV_EINVAL);
  const std::string_view whole = owner->View();
  const std::string_view view = slice.empty() ? whole : slice;
  const auto base = reinterpret_cast<std::uintptr_t>(whole.data());
  const auto at = reinterpret_cast<std::uintptr_t>(view.data());
  if (whole.empty() || at < base || at - base > whole.size() ||
      view.size() > whole.size() - (at - base)) {
    co_return Error(UV_EINVAL);
  }
  const std::string_view parts[1] = {view};
  co_return co_await WriteV(std::span<const std::string_view>(parts, 1), std::move(token));
}

Task<Result<void>> MockStream::Shutdown(CancelToken /*token*/) {
  if (impl_->closed) co_return Error(UV_EBADF);
  impl_->write_closed = true;
  if (auto peer = impl_->peer.lock()) {
    peer->impl_->peer_finished = true;
    // The EOF only becomes visible once the buffered bytes are consumed; the wake
    // is a wake-up, not an inevitable EOF.
    WakeReaders(peer->impl_.get(), 0);
  }
  co_return Result<void>{};
}

Task<Result<void>> MockStream::WaitClosed(CancelToken token) {
  if (impl_->closed) co_return Result<void>{};
  if (token.cancelled()) co_return Error(UV_ECANCELED);

  auto node = std::make_shared<detail::ParkNode>();
  impl_->close_waiters.push_back(node);
  detail::HookRegistration hook;
  if (token.valid()) {
    Impl* impl = impl_.get();
    hook = detail::HookRegistration(token.state(), [impl, node]() {
      if (detail::DropNode(impl->close_waiters, node) && !node->done) {
        node->Finish(UV_ECANCELED);
        node->Wake();
      }
    });
  }

  CloseAwaiter awaiter(node, impl_->loop);
  auto waited = co_await awaiter;
  hook.Reset();
  detail::DropNode(impl_->close_waiters, node);
  co_return waited;
}

void MockStream::Close() noexcept {
  if (impl_->closed) return;
  impl_->closed = true;
  impl_->readable.clear();
  WakeReaders(impl_.get(), UV_EOF);

  auto waiters = std::move(impl_->close_waiters);
  impl_->close_waiters.clear();
  for (auto& node : waiters) {
    if (node->done) continue;
    node->Finish(0);
    node->Wake();
  }
}

}  // namespace uvpp
