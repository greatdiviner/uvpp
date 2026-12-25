// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file signal_channel.h
/// @brief Message-oriented signaling channel abstraction (v3.73, opt-in).
///
/// Signaling traffic is message shaped ("one neighbor update"), while the
/// transports underneath are byte streams (TCP/WS/P2P mux stream) or datagrams
/// (UDP).  `channel::Channel` gives both one interface: whole-message `Send` and
/// `Receive`, cancellation, close, and per-channel counters.  It contains no
/// retry, ordering or business policy.

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#if defined(UVPP_HAS_SIGNAL_CHANNEL) && UVPP_HAS_SIGNAL_CHANNEL

namespace uvpp {

class Udp;

namespace channel {

enum class ChannelKind : std::uint8_t {
  kReliableStream = 0,  ///< length-prefixed messages over a byte Stream
  kDatagram = 1,        ///< one message == one datagram
  kMultiplexed = 2,     ///< length-prefixed messages over a muxed Stream (p2p::Mux adapter)
};

UVPP_API const char* ChannelKindName(ChannelKind kind) noexcept;

struct UVPP_API ChannelStats {
  std::uint64_t messages_sent = 0;
  std::uint64_t messages_received = 0;
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;
  std::uint64_t dropped_messages = 0;   ///< datagram inbox full / truncated
  std::uint64_t protocol_errors = 0;    ///< malformed framing or oversized message
};

struct UVPP_API ChannelOptions {
  ChannelKind kind = ChannelKind::kReliableStream;
  /// Largest message accepted in either direction.  Oversized sends fail with
  /// UV_EMSGSIZE; oversized inbound frames are rejected as protocol errors.
  std::size_t max_message_bytes = 1024 * 1024;
  /// Datagram only: inbound messages buffered before new ones are dropped.
  std::size_t queue_depth = 64;
};

/// Whole-message signaling channel.  Loop-affine: create, send, receive and
/// close on the channel's loop thread (Close is idempotent).
class UVPP_API Channel {
 public:
  virtual ~Channel() = default;

  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  virtual ChannelKind kind() const noexcept = 0;
  virtual bool IsOpen() const noexcept = 0;
  /// Sends one whole message.  `UV_EMSGSIZE` when the message exceeds the
  /// configured limit, `UV_EPIPE`/`UV_EOF` after close, cancellation code on
  /// token.
  virtual Task<Result<void>> Send(std::string_view message, CancelToken token = {}) = 0;
  /// Receives one whole message.  `UV_EOF` after close or peer close.
  virtual Task<Result<std::string>> Receive(CancelToken token = {}) = 0;
  virtual void Close() noexcept = 0;
  virtual ChannelStats stats() const noexcept = 0;

 protected:
  Channel() = default;
};

/// Reliable byte stream -> message channel using a 4-byte big-endian length
/// prefix.  Works over TCP, TLS, WebSocket adapter, and P2P mux stream adapters.
class UVPP_API StreamChannel final : public Channel {
 public:
  static Result<std::shared_ptr<StreamChannel>> Create(std::shared_ptr<Stream> stream,
                                                       ChannelOptions options = {});

  ChannelKind kind() const noexcept override { return kind_; }
  bool IsOpen() const noexcept override;
  Task<Result<void>> Send(std::string_view message, CancelToken token = {}) override;
  Task<Result<std::string>> Receive(CancelToken token = {}) override;
  void Close() noexcept override;
  ChannelStats stats() const noexcept override { return stats_; }

  const std::shared_ptr<Stream>& stream() const noexcept { return stream_; }

 private:
  StreamChannel(std::shared_ptr<Stream> stream, ChannelOptions options);
  std::shared_ptr<Stream> stream_;
  ChannelKind kind_;
  std::size_t max_message_bytes_;
  ChannelStats stats_;
  Mutex write_mu_;
  Mutex read_mu_;
  bool closed_ = false;
};

/// Connected UDP socket -> datagram message channel.  The socket should already
/// be bound and connected (or otherwise have a fixed peer); inbound datagrams
/// are buffered in order up to `queue_depth`, then dropped and counted.
class UVPP_API DatagramChannel final : public Channel,
                                       public std::enable_shared_from_this<DatagramChannel> {
 public:
  static Result<std::shared_ptr<DatagramChannel>> Create(Loop* loop,
                                                         std::shared_ptr<Udp> socket,
                                                         ChannelOptions options = {});

  ChannelKind kind() const noexcept override { return ChannelKind::kDatagram; }
  bool IsOpen() const noexcept override { return !closed_; }
  Task<Result<void>> Send(std::string_view message, CancelToken token = {}) override;
  Task<Result<std::string>> Receive(CancelToken token = {}) override;
  void Close() noexcept override;
  ChannelStats stats() const noexcept override { return stats_; }

 private:
  DatagramChannel(Loop* loop, std::shared_ptr<Udp> socket, ChannelOptions options);
  void Start();
  void OnDatagram(std::string_view data);

  Loop* loop_;
  std::shared_ptr<Udp> socket_;
  std::size_t max_message_bytes_;
  std::size_t queue_depth_;
  uvpp::Channel<std::string> inbox_;
  Mutex send_mu_;
  ChannelStats stats_;
  bool closed_ = false;
  bool recv_started_ = false;
};

}  // namespace channel
}  // namespace uvpp

#endif  // UVPP_HAS_SIGNAL_CHANNEL
