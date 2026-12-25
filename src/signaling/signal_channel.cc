// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/signal_channel.h>

#if defined(UVPP_HAS_SIGNAL_CHANNEL) && UVPP_HAS_SIGNAL_CHANNEL

#include <uvpp/core/go.h>
#include <uvpp/transport/udp.h>

#include <atomic>
#include <cstring>
#include <utility>

namespace uvpp {
namespace channel {

const char* ChannelKindName(ChannelKind kind) noexcept {
  switch (kind) {
    case ChannelKind::kReliableStream:
      return "reliable_stream";
    case ChannelKind::kDatagram:
      return "datagram";
    case ChannelKind::kMultiplexed:
      return "multiplexed";
  }
  return "unknown";
}

namespace {

void PutBe32(std::uint32_t value, char* out) noexcept {
  out[0] = static_cast<char>((value >> 24) & 0xff);
  out[1] = static_cast<char>((value >> 16) & 0xff);
  out[2] = static_cast<char>((value >> 8) & 0xff);
  out[3] = static_cast<char>(value & 0xff);
}

std::uint32_t GetBe32(const char* in) noexcept {
  return (static_cast<std::uint32_t>(static_cast<unsigned char>(in[0])) << 24) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[1])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(in[2])) << 8) |
         static_cast<std::uint32_t>(static_cast<unsigned char>(in[3]));
}

}  // namespace

// --- StreamChannel ------------------------------------------------------------

StreamChannel::StreamChannel(std::shared_ptr<Stream> stream, ChannelOptions options)
    : stream_(std::move(stream)),
      kind_(options.kind),
      max_message_bytes_(options.max_message_bytes) {}

Result<std::shared_ptr<StreamChannel>> StreamChannel::Create(std::shared_ptr<Stream> stream,
                                                             ChannelOptions options) {
  if (!stream || stream->loop() == nullptr) {
    return Error(UV_EINVAL);
  }
  if (options.max_message_bytes == 0) {
    return Error(UV_EINVAL);
  }
  if (options.kind != ChannelKind::kReliableStream && options.kind != ChannelKind::kMultiplexed) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<StreamChannel>(
      new StreamChannel(std::move(stream), options));
}

bool StreamChannel::IsOpen() const noexcept {
  return !closed_ && stream_ && stream_->IsOpen();
}

Task<Result<void>> StreamChannel::Send(std::string_view message, CancelToken token) {
  if (message.size() > max_message_bytes_ || message.size() > 0xffffffffu) {
    co_return Error(UV_EMSGSIZE);
  }
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  auto locked = co_await write_mu_.Lock(token);
  if (!locked) {
    co_return Error(locked.error() != 0 ? locked.error() : UV_ECANCELED);
  }
  UVPP_DEFER(write_mu_.Unlock());
  if (!IsOpen()) {
    co_return Error(UV_EPIPE);
  }
  char header[4];
  PutBe32(static_cast<std::uint32_t>(message.size()), header);
  const std::string_view parts[2] = {std::string_view(header, 4), message};
  auto written = co_await stream_->WriteV(std::span<const std::string_view>(parts, 2), token);
  if (!written) {
    co_return Error(written.error());
  }
  ++stats_.messages_sent;
  stats_.bytes_sent += message.size();
  co_return Result<void>{};
}

Task<Result<std::string>> StreamChannel::Receive(CancelToken token) {
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  auto locked = co_await read_mu_.Lock(token);
  if (!locked) {
    co_return Error(locked.error() != 0 ? locked.error() : UV_ECANCELED);
  }
  UVPP_DEFER(read_mu_.Unlock());
  if (!IsOpen()) {
    co_return Error(UV_EOF);
  }
  auto header = co_await stream_->ReadExactly(4, token);
  if (!header) {
    co_return Error(header.error());
  }
  const std::uint32_t length = GetBe32(header->data());
  if (length > max_message_bytes_) {
    ++stats_.protocol_errors;
    co_return Error(UV_EMSGSIZE);
  }
  auto body = co_await stream_->ReadExactly(length, token);
  if (!body) {
    co_return Error(body.error());
  }
  ++stats_.messages_received;
  stats_.bytes_received += body->size();
  co_return std::move(*body);
}

void StreamChannel::Close() noexcept {
  if (closed_) {
    return;
  }
  closed_ = true;
  if (stream_) {
    stream_->Close();
  }
}

// --- DatagramChannel ----------------------------------------------------------

DatagramChannel::DatagramChannel(Loop* loop, std::shared_ptr<Udp> socket, ChannelOptions options)
    : loop_(loop),
      socket_(std::move(socket)),
      max_message_bytes_(options.max_message_bytes),
      queue_depth_(options.queue_depth == 0 ? 1 : options.queue_depth),
      inbox_(options.queue_depth == 0 ? 1 : options.queue_depth) {}

Result<std::shared_ptr<DatagramChannel>> DatagramChannel::Create(Loop* loop,
                                                                 std::shared_ptr<Udp> socket,
                                                                 ChannelOptions options) {
  if (loop == nullptr || !socket || options.max_message_bytes == 0) {
    return Error(UV_EINVAL);
  }
  auto channel = std::shared_ptr<DatagramChannel>(
      new DatagramChannel(loop, std::move(socket), options));
  channel->Start();
  return channel;
}

void DatagramChannel::Start() {
  if (recv_started_ || !socket_) {
    return;
  }
  recv_started_ = true;
  std::weak_ptr<DatagramChannel> weak = weak_from_this();
  const int rc = socket_->RecvStart(
      [weak](int status, const Endpoint&, std::string_view data) {
        auto self = weak.lock();
        if (!self) {
          return;
        }
        if (status < 0) {
          ++self->stats_.protocol_errors;
          return;
        }
        self->OnDatagram(data);
      });
  if (rc < 0) {
    recv_started_ = false;
    ++stats_.protocol_errors;
  }
}

void DatagramChannel::OnDatagram(std::string_view data) {
  if (closed_) {
    return;
  }
  if (data.size() > max_message_bytes_) {
    ++stats_.protocol_errors;
    ++stats_.dropped_messages;
    return;
  }
  auto queued = inbox_.TrySend(std::string(data));
  if (!queued) {
    ++stats_.dropped_messages;
  }
}

Task<Result<void>> DatagramChannel::Send(std::string_view message, CancelToken token) {
  if (message.size() > max_message_bytes_ || message.size() > 65507u) {
    co_return Error(UV_EMSGSIZE);
  }
  if (token.cancelled()) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  auto locked = co_await send_mu_.Lock(token);
  if (!locked) {
    co_return Error(locked.error() != 0 ? locked.error() : UV_ECANCELED);
  }
  UVPP_DEFER(send_mu_.Unlock());
  if (closed_ || !socket_) {
    co_return Error(UV_EPIPE);
  }
  auto done = std::make_shared<Event>();
  auto status = std::make_shared<std::atomic<int>>(0);
  const int rc = socket_->Send(message, [done, status](int result) {
    status->store(result, std::memory_order_release);
    done->Set();
  });
  if (rc < 0) {
    co_return Error(rc);
  }
  auto waited = co_await done->Wait(token);
  if (!waited) {
    co_return Error(token.reason() != 0 ? token.reason() : UV_ECANCELED);
  }
  const int result = status->load(std::memory_order_acquire);
  if (result < 0) {
    co_return Error(result);
  }
  ++stats_.messages_sent;
  stats_.bytes_sent += message.size();
  co_return Result<void>{};
}

Task<Result<std::string>> DatagramChannel::Receive(CancelToken token) {
  if (closed_) {
    co_return Error(UV_EOF);
  }
  auto received = co_await inbox_.Recv(token);
  if (!received) {
    co_return Error(received.error());
  }
  ++stats_.messages_received;
  stats_.bytes_received += received->size();
  co_return std::move(*received);
}

void DatagramChannel::Close() noexcept {
  if (closed_) {
    return;
  }
  closed_ = true;
  if (socket_ && recv_started_) {
    socket_->RecvStop();
    recv_started_ = false;
  }
  inbox_.Close();
}

}  // namespace channel
}  // namespace uvpp

#endif  // UVPP_HAS_SIGNAL_CHANNEL
