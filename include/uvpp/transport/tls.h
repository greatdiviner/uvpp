// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

/// 前置声明，**无条件可见**。
///
/// 未编译 TLS 的构建（`UVPP_TLS=OFF`，默认）里，`http::ServerOptions::tls`、
/// `ws::ClientOptions::tls_context`、`signaling::ServerOptions::tls` 这些字段仍然
/// 声明得出来 —— 否则「默认构型编不过」，而默认构型是没有外部依赖的那一套。
/// 类型不完整意味着**赋值也编译不过**：`TLS 没编进来`是编译期事实，不是运行期开关，
/// 这一点不该靠一个恒为 nullptr 的字段来表达。
class TlsContext;
class TlsStream;

#if defined(UVPP_HAS_TLS)

/// Which side of the handshake this context is for.
enum class TlsRole {
  kClient,
  kServer,
};

struct UVPP_API TlsOptions {
  TlsRole role = TlsRole::kClient;
  /// Client: verify the server certificate (and fail if it does not verify).
  /// Server: request a client certificate - still off by default, because most
  /// services authenticate the user above the transport.
  bool verify_peer = true;
  /// Client: SNI value and the name checked against the certificate. Empty means
  /// "use the name the caller dialed" - Dialer + TlsStream fill it in.
  std::string server_name;
  /// ALPN protocols in preference order (client) or server preference order
  /// (server; the first one the client also offers wins).
  std::vector<std::string> alpn_protocols;
  /// Server only: reject connections that do not present a certificate. Pair it
  /// with `AddTrustedCertificatePem()` (or the default trust store), otherwise
  /// nothing can verify and every client is rejected.
  bool require_client_certificate = false;
  /// 叶子证书到期前多少天 `ExpiringSoon()` 返回 true（默认 30）。
  int expiry_warning_days = 30;
  /// TLS 1.2 及以下的 OpenSSL cipher list 白名单（空 = OpenSSL 默认）。
  std::vector<std::string> cipher_list;
  /// TLS 1.3 ciphersuites 白名单（空 = OpenSSL 默认）。
  std::vector<std::string> ciphersuites;
  /// 握手整体超时（含 TCP 之上收发 ClientHello/ServerHello 全部阶段）；0 表示不设限。
  std::chrono::milliseconds handshake_timeout{10'000};
  /// 会话/NewSessionTicket 生命周期（秒）；0 表示沿用 OpenSSL 默认值。
  std::uint32_t session_timeout_seconds = 7'200;
  /// POSIX only, opt-in: let OpenSSL read ciphertext straight from the socket
  /// (BIO_new_socket) instead of copying it through the memory BIO, and wait for
  /// readiness with `uv_poll`. Removes two 4 KiB copies per record on the read
  /// side; writes stay on the memory BIO so the deferred-flush batching is kept.
  ///
  /// Requires the transport underneath to expose a real descriptor through
  /// `Stream::NativeFd()` and to not already be reading it (libuv refuses a
  /// `uv_poll_t` on a descriptor that an active `uv_read_start` owns). When that
  /// does not hold the stream silently falls back to the memory BIO.
  bool direct_fd_io = false;
};

/// A TLS context: certificates, trust roots, ALPN, and policy.
///
/// Owned by a shared_ptr and shared by every stream that uses it, which is the
/// only sane lifetime for an SSL_CTX (creating one per connection re-parses the
/// trust store every time).
///
/// PEM in, not files: a service that embeds its certificate, or loads it from a
/// secret store, should not have to write it to disk first.
class UVPP_API TlsContext {
 public:
  static std::shared_ptr<TlsContext> Create(TlsOptions options, int* error = nullptr);
  ~TlsContext();

  TlsContext(const TlsContext&) = delete;
  TlsContext& operator=(const TlsContext&) = delete;

  const TlsOptions& options() const noexcept;

  /// Server: certificate chain + private key, both PEM.
  int UseCertificatePem(std::string_view certificate_pem, std::string_view private_key_pem);

  /// Server: 为指定 SNI 主机名登记一套证书（与私钥），握手时按 SNI 精确/通配符选择；
  /// 未命中时回退到 `UseCertificatePem()` 的默认证书。
  int AddCertificatePem(std::string_view server_name, std::string_view certificate_pem,
                        std::string_view private_key_pem);

  /// 当前默认叶子证书的 NotAfter（Unix 秒）；未加载证书返回 0。
  std::int64_t NotAfterUnix() const noexcept;
  /// 默认证书是否会在 `days` 天内到期（`now_unix` 可注入便于测试）。
  bool ExpiresWithin(int days, std::int64_t now_unix) const noexcept;
  /// 使用 `TlsOptions::expiry_warning_days` 判断是否接近过期。
  bool ExpiringSoon(std::int64_t now_unix) const noexcept;

  /// 设置 TLS 1.2 / TLS 1.3 套件白名单（空向量保持该代际当前配置不变）。
  int SetCipherSuites(std::vector<std::string> cipher_list,
                      std::vector<std::string> ciphersuites);

  /// Client: add one trusted root (a self-signed peer counts as its own root).
  /// Returns the number of certificates added, or a negative libuv code.
  int AddTrustedCertificatePem(std::string_view ca_pem);

  /// Client: also load the platform default trust store.
  int UseDefaultTrustStore();

  /// Changes the ALPN list after creation (before the first stream).
  int SetAlpnProtocols(std::vector<std::string> protocols);

  /// 设置会话/NewSessionTicket 生命周期（秒）；0 表示保持当前值。
  int SetSessionTimeout(std::uint32_t seconds);

 private:
  friend class TlsStream;

  TlsContext(TlsOptions options, int* error);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// A `Stream` whose bytes are TLS records carried by another `Stream`.
///
/// Why memory BIOs and not `uv_poll` on a raw socket: the layer below already
/// hands out readiness as a coroutine (`co_await inner->Read()`), so the TLS layer
/// never needs a file descriptor - which also means it composes: TLS over TCP, TLS
/// over a pipe, TLS inside TLS, all without a second event loop registration.
/// `uv_poll` only becomes necessary when the transport is a bare fd, and uvpp's
/// transports are not.
///
///     auto conn = co_await dialer->Dial("example.com", 443);
///     auto tls  = TlsStream::Create(std::move(conn->stream), client_context);
///     UVPP_TRY_VOID(co_await tls->Handshake());
///     co_await tls->Write("GET / HTTP/1.1\r\n\r\n");
///
/// Everything above `Stream` keeps working: `ReadExactly`, `ReadUntil`, framing,
/// `Serve`, the write watermark (it forwards to the inner stream's queue).
class UVPP_API TlsStream final : public Stream {
 public:
  static std::shared_ptr<TlsStream> Create(std::shared_ptr<Stream> inner,
                                           std::shared_ptr<TlsContext> context,
                                           int* error = nullptr,
                                           std::string server_name = {});
  ~TlsStream() override;

  /// Runs the handshake to completion. Nothing may be read or written before this
  /// returns success; `Read()`/`Write()` return `UV_EPROTO` when it did not.
  Task<Result<void>> Handshake(CancelToken token = {});
  bool handshake_done() const noexcept { return handshake_done_; }

  /// The ALPN protocol both sides settled on ("" when none was negotiated).
  const std::string& AlpnProtocol() const noexcept { return alpn_; }

  /// The transport underneath, e.g. for `PeerName()` or socket options.
  const std::shared_ptr<Stream>& inner() const noexcept { return inner_; }

  // --- Stream ---------------------------------------------------------------
  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  /// Decrypts straight into |dst|: the reusable 16 KiB plaintext buffer stays
  /// internal, so an encrypted read costs one decrypt plus one append and no
  /// per-message allocation.
  Task<Result<std::size_t>> ReadInto(std::string& dst, CancelToken token = {}) override;
  /// Lends the decrypted bytes instead of appending them. The plaintext buffer
  /// is the one `ReadInto()` already decrypts into, so this saves the per-record
  /// 16 KiB append that a WS frame read would otherwise pay for bytes it is
  /// about to parse and discard. The view lives in that buffer and stays valid
  /// until the next read on this stream - the same contract as plain TCP.
  Task<Result<std::string_view>> ReadBorrowed(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  int TryAppendParts(std::span<const std::string_view> parts) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;

  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;

  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  TlsStream(std::shared_ptr<Stream> inner, std::shared_ptr<TlsContext> context, int* error,
            std::string_view server_name_override);

  /// Writes every pending TLS record to the inner stream.
  Task<Result<void>> FlushPending(CancelToken token);
  /// Best-effort synchronous flush: hands whatever the write BIO holds to
  /// `TryWrite` and returns true only when the BIO is empty afterwards. Used from
  /// places that cannot suspend (the deferred-flush hook and `Close`).
  /// Encrypts whatever plaintext `TryAppendParts` has buffered into a single
  /// record. A failure leaves the buffer intact.
  bool FlushPlainBuffered();
  bool FlushPendingNow();
  bool FlushBatchNow() override;
  /// Arms the end-of-iteration flush hook. Idempotent within one loop turn.
  void ScheduleFlush();
  void ArmFlush(std::chrono::milliseconds delay);
  void FlushBeforeWait();
  void OnFlushCheck();
  /// Flush eagerly once the pending ciphertext grows past this, so deferring can
  /// never turn into unbounded buffering.
  static constexpr std::size_t kEagerFlushBytes = 64 * 1024;
  /// Reads ciphertext from the inner stream into the read BIO.
  Task<Result<void>> PumpCiphertext(CancelToken token);
  /// Copies any ciphertext still pending in a borrowed view into `cipher_buf`
  /// and re-points the read BIO at it. Called after every `SSL_read` /
  /// `SSL_do_handshake`, before the coroutine can suspend: the view lives in
  /// libuv's read buffer, which the next read overwrites.
  void PinCiphertext();
  /// Waits for `events` (UV_READABLE / UV_WRITABLE) on the socket in fd mode.
  Task<Result<unsigned>> AwaitFd(unsigned events);
  /// The shared write loop: partial writes, WANT_READ (renegotiation), WANT_WRITE.
  Task<Result<std::size_t>> WriteSome(const char* data, std::size_t size, CancelToken token);

  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::shared_ptr<Stream> inner_;
  std::shared_ptr<TlsContext> context_;
  std::string alpn_;
  bool handshake_done_ = false;
};

#endif  // UVPP_HAS_TLS

}  // namespace uvpp
