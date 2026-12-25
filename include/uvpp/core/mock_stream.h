// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

/// An in-memory `Stream`: no socket, no file descriptor, no loop required.
///
/// Why it belongs to the library and not to the test folder: everything built on
/// `Stream` - codecs, HTTP, WebSocket, a user's own protocol - needs to be
/// exercised without a kernel, repeatably, including the paths that are painful to
/// reach over a real socket (a read that delivers 3 bytes, a read that fails with
/// `UV_EAGAIN`, a peer that half closes between two frames).
///
/// A pair is a full duplex wire: whatever one end writes becomes readable on the
/// other, and `Shutdown()` on one end is the EOF the other end sees.
///
///     auto wire = MockStream::CreatePair();
///     auto server = wire.server->ReadUntil("\r\n");    // parks, nothing fed yet
///     wire.client->Feed("GET / HTTP/1.1\r\n");
///
/// Thread rules: same as every other transport - one loop thread. With a null
/// loop everything is synchronous: a reader parked on an empty stream is resumed
/// inline by `Feed()`, so a test can be a plain function with no event loop at
/// all.
class UVPP_API MockStream final : public Stream {
 public:
  ~MockStream() override;

  /// |loop| may be null (fully synchronous mode). The loop is only used to
  /// schedule the resumption of a parked reader, so a null loop resumes inline.
  static std::shared_ptr<MockStream> Create(Loop* loop = nullptr);

  struct Pair {
    std::shared_ptr<MockStream> client;
    std::shared_ptr<MockStream> server;
  };

  /// Two ends wired to each other.
  static Pair CreatePair(Loop* loop = nullptr);

  /// (Re)wires two ends. Passing null unwires the other side.
  static void Connect(const std::shared_ptr<MockStream>& a, const std::shared_ptr<MockStream>& b);

  /// The state the helpers in the .cc file need to touch. Public only because a
  /// forward declaration cannot be a friend; the type stays incomplete here.
  struct Impl;

  // --- test knobs -----------------------------------------------------------

  /// Appends to the readable side and wakes a parked reader.
  void Feed(std::string_view bytes);

  /// Everything written by this end so far (not cleared by reading).
  const std::string& written() const noexcept;
  /// Returns and clears the write log.
  std::string TakeWritten();
  void ClearWritten();

  /// Bytes that could be read right now.
  std::size_t ReadableSize() const noexcept;

  /// Caps how much one `Read()` returns (0 = whatever is buffered). Non-zero is
  /// what forces `ReadExactly`/`ReadUntil` down their partial-read paths.
  void SetReadChunk(std::size_t bytes) noexcept;

  /// The next `Read()` fails with |code| instead of returning data, even if bytes
  /// are buffered - a real read can fail with data in flight. One shot, so
  /// "the transport fails once, then works" is expressible.
  void FailNextRead(int code) noexcept;
  /// The next `WriteV()`/`WriteShared()` fails with |code|; nothing is delivered.
  void FailNextWrite(int code) noexcept;
  /// Makes the next `WriteV()` write only the first |bytes| of its payload and
  /// still report success for them - a partial write that the caller has to loop on.
  void SetWriteChunk(std::size_t bytes) noexcept;

  // --- Stream ---------------------------------------------------------------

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
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  explicit MockStream(Loop* loop);

  std::unique_ptr<Impl> impl_;
};

}  // namespace uvpp
