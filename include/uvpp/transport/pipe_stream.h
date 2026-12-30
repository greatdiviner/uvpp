// uvpp - transport: Pipe Stream/Listener adapters and connect awaiter.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/coro_io.h>
#include <uvpp/core/export.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/pipe.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

/// Same for uvpp::Pipe (Unix domain socket / Windows named pipe).
class UVPP_API PipeConnectAwaiter {
 public:
  PipeConnectAwaiter(Pipe* pipe, std::string name);
  ~PipeConnectAwaiter();

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept { if (!token_.valid()) token_ = std::move(token); }

  bool await_ready() const noexcept { return pipe_ == nullptr; }
  bool await_suspend(std::coroutine_handle<> handle);
  Result<void> await_resume() const noexcept;

 private:
  Pipe* pipe_ = nullptr;
  Loop* loop_ = nullptr;
  std::string name_;
  CancelToken token_;
  std::shared_ptr<detail::StatusSlot> slot_;
  detail::HookRegistration hook_;
};

inline PipeConnectAwaiter ConnectPipe(Pipe* pipe, std::string name) {
  return PipeConnectAwaiter(pipe, std::move(name));
}

// --- pipes --------------------------------------------------------------------

/// `Pipe` seen as a `Stream`: a Unix domain socket or a Windows named pipe.
class UVPP_API PipeStream final : public Stream {
 public:
  static std::shared_ptr<PipeStream> Create(std::shared_ptr<Pipe> pipe);

  Pipe* handle() const noexcept { return pipe_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  explicit PipeStream(std::shared_ptr<Pipe> pipe) noexcept;

  std::shared_ptr<Pipe> pipe_;
};

/// A listening pipe seen as a `Listener`.
///
/// `Pipe` only has the callback form of `Listen()`, so the queue is a `Channel`
/// here: the callback sends, `Accept()` receives, and a full queue closes the
/// connection instead of growing. Closing the listener closes the channel, which
/// fails every parked `Accept()` with `UV_EOF`.
class UVPP_API PipeListener final : public Listener {
 public:
  /// Creates, binds and starts listening on |loop|. A Unix socket file that
  /// already exists makes `Bind()` fail with `UV_EADDRINUSE`; pass a fresh name
  /// (or unlink it).
  static Result<std::shared_ptr<PipeListener>> Listen(Loop* loop, const std::string& name,
                                                      ListenOptions options = {});
  /// Same, on `Loop::Current()`; `UV_EBADF` when called off a loop thread.
  static Result<std::shared_ptr<PipeListener>> Listen(const std::string& name, int backlog = 128);

  Pipe* handle() const noexcept { return server_.get(); }

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  Task<Result<std::shared_ptr<Stream>>> Accept(CancelToken token = {}) override;
  void Close() noexcept override;
  std::string local_name() const override;

 private:
  PipeListener(std::shared_ptr<Pipe> server, int backlog);

  std::shared_ptr<Pipe> server_;
  std::shared_ptr<Channel<std::shared_ptr<Pipe>>> queue_;
};


}  // namespace uvpp
