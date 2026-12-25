// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/stream_adapter.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>

namespace uvpp {
namespace transport {
namespace {

std::string JoinParts(std::span<const std::string_view> parts) {
  std::size_t total = 0;
  for (const auto part : parts) total += part.size();
  std::string out;
  out.reserve(total);
  for (const auto part : parts) out.append(part.data(), part.size());
  return out;
}

int CancelledCode(const CancelToken& token) noexcept {
  return token.reason() != 0 ? token.reason() : UV_ECANCELED;
}

}  // namespace

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP

WsStreamAdapter::WsStreamAdapter(std::shared_ptr<ws::Connection> connection)
    : connection_(std::move(connection)) {}

std::shared_ptr<WsStreamAdapter> WsStreamAdapter::Create(
    std::shared_ptr<ws::Connection> connection) {
  if (!connection) return nullptr;
  return std::shared_ptr<WsStreamAdapter>(new WsStreamAdapter(std::move(connection)));
}

Loop* WsStreamAdapter::loop() const noexcept {
  if (!connection_ || !connection_->stream()) return nullptr;
  return connection_->stream()->loop();
}

bool WsStreamAdapter::IsOpen() const noexcept {
  return connection_ && connection_->stream() && connection_->stream()->IsOpen() && !closed_ &&
         !connection_->closed();
}

std::string WsStreamAdapter::LocalName() const {
  return connection_ && connection_->stream() ? connection_->stream()->LocalName() : "ws";
}

std::string WsStreamAdapter::PeerName() const {
  return connection_ && connection_->stream() ? connection_->stream()->PeerName() : "ws:peer";
}

Endpoint WsStreamAdapter::local_endpoint() const {
  return connection_ && connection_->stream() ? connection_->stream()->local_endpoint()
                                              : Endpoint{};
}

Endpoint WsStreamAdapter::peer_endpoint() const {
  return connection_ && connection_->stream() ? connection_->stream()->peer_endpoint()
                                              : Endpoint{};
}

Task<Result<std::string>> WsStreamAdapter::ReadChunk(CancelToken token) {
  if (!connection_) co_return Error(UV_EBADF);
  for (;;) {
    if (closed_ || !IsOpen()) co_return Error(UV_EOF);
    auto message = co_await connection_->ReadMessage(token);
    if (!message) co_return Error(message.error());
    if (message->opcode == ws::Opcode::kClose) {
      closed_ = true;
      co_return Error(UV_EOF);
    }
    if (message->opcode == ws::Opcode::kPing || message->opcode == ws::Opcode::kPong) {
      continue;
    }
    if (message->opcode != ws::Opcode::kBinary && message->opcode != ws::Opcode::kText) {
      continue;
    }
    if (message->payload.empty()) continue;
    co_return message->payload;
  }
}

Task<Result<std::size_t>> WsStreamAdapter::WriteV(std::span<const std::string_view> parts,
                                                  CancelToken token) {
  if (!IsOpen()) co_return Error(UV_EPIPE);
  const std::string payload = JoinParts(parts);
  if (payload.empty()) co_return std::size_t{0};
  auto written = co_await connection_->WriteMessage(ws::Opcode::kBinary, payload, token);
  if (!written) co_return Error(written.error());
  co_return payload.size();
}

Task<Result<std::size_t>> WsStreamAdapter::WriteShared(
    std::shared_ptr<const ByteBuffer> owner, std::string_view slice, CancelToken token) {
  if (!owner) co_return Error(UV_EINVAL);
  const std::string_view view = slice.empty() ? owner->View() : slice;
  if (view.empty()) co_return std::size_t{0};
  if (!IsOpen()) co_return Error(UV_EPIPE);
  auto written = co_await connection_->WriteMessage(ws::Opcode::kBinary, view, token);
  if (!written) co_return Error(written.error());
  co_return view.size();
}

std::size_t WsStreamAdapter::WriteQueueSize() const noexcept {
  return connection_ && connection_->stream() ? connection_->stream()->WriteQueueSize() : 0;
}

Task<Result<void>> WsStreamAdapter::Drain(std::size_t low, CancelToken token) {
  if (!connection_ || !connection_->stream()) co_return Error(UV_EBADF);
  co_return co_await connection_->stream()->Drain(low, token);
}

void WsStreamAdapter::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  if (connection_ && connection_->stream()) connection_->stream()->SetWritePool(std::move(pool));
}

Task<Result<void>> WsStreamAdapter::Shutdown(CancelToken token) {
  if (!connection_) co_return Error(UV_EBADF);
  if (closed_ || connection_->closed()) co_return Result<void>{};
  auto sent = co_await connection_->WriteClose(1000, {}, token);
  if (!sent) co_return Error(sent.error());
  co_return Result<void>{};
}

Task<Result<void>> WsStreamAdapter::WaitClosed(CancelToken token) {
  if (!connection_ || !connection_->stream()) co_return Error(UV_EBADF);
  for (;;) {
    if (closed_ || connection_->closed() || !connection_->stream()->IsOpen()) {
      co_return Result<void>{};
    }
    auto waited = co_await SleepFor(std::chrono::milliseconds(1), token);
    if (!waited) co_return Error(waited.error() != 0 ? waited.error() : UV_ECANCELED);
  }
}

void WsStreamAdapter::Close() noexcept {
  closed_ = true;
  if (connection_ && connection_->stream()) connection_->stream()->Close();
}

#endif  // UVPP_HAS_HTTP

P2pStreamAdapter::P2pStreamAdapter(std::shared_ptr<p2p::Mux> mux, std::uint32_t stream_id,
                                   Loop* loop, SendFn send)
    : mux_(std::move(mux)), stream_id_(stream_id), loop_(loop), send_(std::move(send)) {}

Result<std::shared_ptr<P2pStreamAdapter>> P2pStreamAdapter::Create(
    std::shared_ptr<p2p::Mux> mux, std::uint32_t stream_id, Loop* loop, SendFn send) {
  if (!mux || !send || loop == nullptr || stream_id == 0) return Error(UV_EINVAL);
  if (!mux->StreamExists(stream_id)) return Error(UV_ENOENT);
  return std::shared_ptr<P2pStreamAdapter>(
      new P2pStreamAdapter(std::move(mux), stream_id, loop, std::move(send)));
}

Loop* P2pStreamAdapter::loop() const noexcept { return loop_; }

bool P2pStreamAdapter::IsOpen() const noexcept {
  if (closed_ || !mux_) return false;
  auto state = mux_->StateOf(stream_id_);
  if (!state) return false;
  return *state != p2p::StreamState::kClosed && *state != p2p::StreamState::kReset;
}

std::string P2pStreamAdapter::LocalName() const {
  return "p2p-mux:" + std::to_string(stream_id_);
}

std::string P2pStreamAdapter::PeerName() const {
  return "p2p-mux-peer:" + std::to_string(stream_id_);
}

Result<void> P2pStreamAdapter::Pump() {
  if (!mux_ || !send_) return Error(UV_EBADF);
  while (mux_->HasOutbound()) {
    auto datagram = mux_->NextOutbound();
    if (datagram.empty()) continue;
    auto sent = send_(std::span<const std::byte>(datagram.data(), datagram.size()));
    if (!sent) return Error(sent.error());
  }
  return Result<void>{};
}

Result<void> P2pStreamAdapter::OnDatagram(std::span<const std::byte> datagram) {
  if (!mux_) return Error(UV_EBADF);
  auto fed = mux_->OnDatagram(datagram);
  if (!fed) return Error(fed.error());
  return Pump();
}

Task<Result<std::string>> P2pStreamAdapter::ReadChunk(CancelToken token) {
  if (!mux_) co_return Error(UV_EBADF);
  std::byte buffer[16 * 1024];
  for (;;) {
    if (!IsOpen()) co_return Error(UV_EOF);
    auto read = mux_->Read(stream_id_, std::span<std::byte>(buffer, sizeof(buffer)));
    if (!read) {
      if (read.error() == UV_ENOENT) co_return Error(UV_EOF);
      co_return Error(read.error());
    }
    if (*read > 0) {
      auto pumped = Pump();
      if (!pumped) co_return Error(pumped.error());
      co_return std::string(reinterpret_cast<const char*>(buffer), *read);
    }
    auto state = mux_->StateOf(stream_id_);
    if (!state || *state == p2p::StreamState::kClosed || *state == p2p::StreamState::kReset ||
        (*state == p2p::StreamState::kRemoteFin && mux_->RecvBuffered(stream_id_) == 0)) {
      co_return Error(UV_EOF);
    }
    if (token.cancelled()) co_return Error(CancelledCode(token));
    auto slept = co_await SleepFor(std::chrono::milliseconds(1), token);
    if (!slept) co_return Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  }
}

Task<Result<std::size_t>> P2pStreamAdapter::WriteV(std::span<const std::string_view> parts,
                                                   CancelToken token) {
  if (!mux_) co_return Error(UV_EBADF);
  const std::string payload = JoinParts(parts);
  if (payload.empty()) co_return std::size_t{0};
  std::size_t offset = 0;
  while (offset < payload.size()) {
    if (!IsOpen()) co_return Error(UV_EPIPE);
    const auto remaining = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(payload.data() + offset), payload.size() - offset);
    auto wrote = mux_->Write(stream_id_, remaining);
    if (!wrote) co_return Error(wrote.error());
    if (*wrote > 0) offset += *wrote;
    auto pumped = Pump();
    if (!pumped) co_return Error(pumped.error());
    if (offset >= payload.size()) co_return offset;
    if (token.cancelled()) co_return Error(CancelledCode(token));
    auto slept = co_await SleepFor(std::chrono::milliseconds(1), token);
    if (!slept) co_return Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  }
  co_return offset;
}

Task<Result<std::size_t>> P2pStreamAdapter::WriteShared(
    std::shared_ptr<const ByteBuffer> owner, std::string_view slice, CancelToken token) {
  if (!owner) co_return Error(UV_EINVAL);
  const std::string data(slice.empty() ? owner->View() : slice);
  if (data.empty()) co_return std::size_t{0};
  const std::string_view part(data);
  co_return co_await WriteV(std::span<const std::string_view>(&part, 1), token);
}

Task<Result<void>> P2pStreamAdapter::Drain(std::size_t low, CancelToken token) {
  (void)low;
  (void)token;
  co_return Result<void>{};
}

Task<Result<void>> P2pStreamAdapter::Shutdown(CancelToken token) {
  (void)token;
  if (!mux_) co_return Error(UV_EBADF);
  auto closed = mux_->Close(stream_id_);
  if (!closed) co_return Error(closed.error());
  auto pumped = Pump();
  if (!pumped) co_return Error(pumped.error());
  co_return Result<void>{};
}

Task<Result<void>> P2pStreamAdapter::WaitClosed(CancelToken token) {
  for (;;) {
    if (!IsOpen()) co_return Result<void>{};
    if (token.cancelled()) co_return Error(CancelledCode(token));
    auto slept = co_await SleepFor(std::chrono::milliseconds(1), token);
    if (!slept) co_return Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  }
}

void P2pStreamAdapter::Close() noexcept {
  if (closed_ || !mux_) return;
  closed_ = true;
  (void)mux_->Reset(stream_id_, 0);
  (void)Pump();
}

}  // namespace transport
}  // namespace uvpp
