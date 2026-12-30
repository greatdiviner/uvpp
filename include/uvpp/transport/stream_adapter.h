// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/stream_adapter.h
/// @brief Unified `Stream` adapters for WebSocket connections and P2P mux streams.
///
/// Both adapters implement the same byte-stream contract as TCP/KCP/QUIC
/// (`Read`/`WriteV`/`WriteShared`/`Drain`/`Shutdown`/`WaitClosed`/`Close` and
/// cancellation), so protocol code can switch transport with no changes.
#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_mux.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP
#include <uvpp/web/websocket.h>
#endif

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace transport {

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP
/// Adapts a `ws::Connection` to a byte stream: each `Write` sends one binary
/// message, each `Read` returns one binary/text message payload; close frames
/// become `UV_EOF`; ping/pong control frames are skipped (the WS layer answers
/// pings).  Uses the underlying transport's loop/addresses.
class UVPP_API WsStreamAdapter final : public Stream {
 public:
  static std::shared_ptr<WsStreamAdapter> Create(std::shared_ptr<ws::Connection> connection);

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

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

  const std::shared_ptr<ws::Connection>& connection() const noexcept { return connection_; }

 private:
  explicit WsStreamAdapter(std::shared_ptr<ws::Connection> connection);

  std::shared_ptr<ws::Connection> connection_;
  bool closed_ = false;
};
#endif

/// Adapts one `p2p::Mux` stream id to a byte stream.
///
/// `p2p::Mux` is transport-independent and does no IO: the caller owns the
/// datagram path.  `Create` takes a send callback used by `Pump()` to flush
/// `mux->NextOutbound()` datagrams, and inbound datagrams must be fed through
/// `OnDatagram()`.  `Read`/`Write` suspend cooperatively (1 ms yield) while the
/// mux window is full or no bytes are buffered, observing `CancelToken`.
class UVPP_API StreamAdapter final : public Stream,
                                        public std::enable_shared_from_this<StreamAdapter> {
 public:
  using SendFn = std::function<Result<void>(std::span<const std::byte>)>;

  static Result<std::shared_ptr<StreamAdapter>> Create(
      std::shared_ptr<p2p::Mux> mux, std::uint32_t stream_id, Loop* loop, SendFn send);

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
  std::size_t WriteQueueSize() const noexcept override { return 0; }
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

  /// Feed one inbound datagram to the mux and flush any resulting outbound frames.
  Result<void> OnDatagram(std::span<const std::byte> datagram);
  /// Flush `mux->NextOutbound()` through the send callback.
  Result<void> Pump();
  std::uint32_t stream_id() const noexcept { return stream_id_; }
  const std::shared_ptr<p2p::Mux>& mux() const noexcept { return mux_; }

 private:
  StreamAdapter(std::shared_ptr<p2p::Mux> mux, std::uint32_t stream_id, Loop* loop,
                   SendFn send);

  std::shared_ptr<p2p::Mux> mux_;
  std::uint32_t stream_id_ = 0;
  Loop* loop_ = nullptr;
  SendFn send_;
  bool closed_ = false;
};
using P2pStreamAdapter [[deprecated("use StreamAdapter")]] = StreamAdapter;


}  // namespace transport
}  // namespace uvpp
