// uvpp - optional DTLS (datagram TLS) security layer over OpenSSL.
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;
class DtlsContext;
class DtlsSession;

#if defined(UVPP_HAS_DTLS) && UVPP_HAS_DTLS

inline constexpr bool kDtlsEnabled = true;

/// Which side of a DTLS handshake a context/session is for.
enum class DtlsRole {
  kClient = 0,
  kServer = 1,
};

/// Optional pre-shared key credential.  Both fields empty selects certificate
/// authentication; exactly one empty is rejected with UV_EINVAL.
struct UVPP_API DtlsPsk {
  std::string identity;
  std::vector<std::uint8_t> key;
};

struct UVPP_API DtlsOptions {
  DtlsRole role = DtlsRole::kClient;
  /// Client: verify the server certificate chain and |server_name|.
  /// Server: ask for (and verify) a client certificate.
  bool verify_peer = true;
  /// Client: SNI and certificate hostname check (required when verify_peer is
  /// true and not using PSK).
  std::string server_name;
  /// ALPN protocols in preference order (client or server preference).
  std::vector<std::string> alpn_protocols;
  /// Server: reject clients that do not present a certificate.
  bool require_client_certificate = false;
  /// OpenSSL DTLS 1.2 cipher list (":" separated OpenSSL syntax).  Empty uses
  /// a secure default, or a PSK default when |psk| is configured.
  std::string cipher_list;
  /// Upper bound for one DTLS datagram (MTU); must be 256..16384.
  std::uint32_t max_datagram_bytes = 1200;
  /// Overall handshake deadline in milliseconds (1..600000).
  std::uint32_t handshake_timeout_ms = 10000;
  /// Optional PSK; when set, certificate authentication is not used.
  DtlsPsk psk{};
  /// Maximum inbound datagrams buffered between FeedDatagram and Handshake/
  /// ReadDatagram calls (1..1024, default 64).
  std::size_t max_inbound_queue = 64;
};

struct UVPP_API DtlsStats {
  std::uint64_t datagrams_in = 0;
  std::uint64_t datagrams_out = 0;
  std::uint64_t app_datagrams_in = 0;
  std::uint64_t app_datagrams_out = 0;
  std::uint64_t handshake_retransmits = 0;
  std::uint64_t decrypt_errors = 0;
  std::uint64_t dropped_oversize = 0;
  std::uint64_t dropped_queue_full = 0;
  std::uint64_t timer_events = 0;
  std::uint64_t close_notifies = 0;
};

/// Shared DTLS context: certificates, trust roots, ALPN, PSK and handshake
/// policy.  Like TlsContext it is immutable for the most part and shared by
/// sessions; PEM in, no files.
class UVPP_API DtlsContext final {
 public:
  static Result<std::shared_ptr<DtlsContext>> Create(DtlsOptions options = {});
  ~DtlsContext();

  DtlsContext(const DtlsContext&) = delete;
  DtlsContext& operator=(const DtlsContext&) = delete;

  const DtlsOptions& options() const noexcept;
  bool HasCertificate() const noexcept;
  bool HasPsk() const noexcept;
  [[deprecated("use HasCertificate")]] bool has_certificate() const noexcept { return HasCertificate(); }
  [[deprecated("use HasPsk")]] bool has_psk() const noexcept { return HasPsk(); }

  /// Server: certificate chain + private key, both PEM.
  int UseCertificatePem(std::string_view certificate_pem, std::string_view private_key_pem);
  /// Add one trusted root (client or server verifying client certs).  A
  /// self-signed peer counts as its own root.
  int AddTrustedCertificatePem(std::string_view ca_pem);
  /// Also load the platform default trust store.
  int UseDefaultTrustStore();
  /// Change the DTLS 1.2 cipher list (empty restores the default).
  int SetCipherList(std::string cipher_list);

 private:
  friend class DtlsSession;

  DtlsContext(DtlsOptions options);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

using DtlsOutputFn = std::function<void(std::span<const std::uint8_t> datagram)>;

/// Socket-free DTLS 1.2 session fed by complete UDP datagrams.
///
/// The session does not own a UDP socket: the caller feeds inbound datagrams
/// with `FeedDatagram()` and sends every datagram passed to the output callback
/// from whatever socket it wants (for example UdpMainSocket).  All methods are
/// loop-thread calls; one reader/writer coroutine at a time is expected.
///
///     auto ctx = DtlsContext::Create(opts);
///     auto session = DtlsSession::Create(loop, *ctx, send_fn);
///     UVPP_TRY_VOID(co_await session->Handshake());
///     UVPP_TRY_VOID(co_await session->WriteDatagram("hello"));
///     auto reply = co_await session->ReadDatagram();
class UVPP_API DtlsSession final
    : public std::enable_shared_from_this<DtlsSession> {
 public:
  static Result<std::shared_ptr<DtlsSession>> Create(
      Loop* loop, std::shared_ptr<DtlsContext> context, DtlsOutputFn output);
  ~DtlsSession();

  DtlsSession(const DtlsSession&) = delete;
  DtlsSession& operator=(const DtlsSession&) = delete;

  Loop* loop() const noexcept;

  /// Queue one inbound datagram.  Oversized datagrams are rejected with
  /// UV_EMSGSIZE, a full queue with UV_ENOBUFS.  Returns 0 on success.
  int FeedDatagram(std::span<const std::uint8_t> datagram);

  /// Drive the DTLS handshake to completion, including retransmission timers.
  /// Fails closed with UV_ETIMEDOUT / UV_ECANCELED / UV_EPROTO / UV_EACCES.
  Task<Result<void>> Handshake(CancelToken token = {});

  /// Read one plaintext application datagram.  A peer close_notify yields
  /// UV_EOF; a closed local session also returns UV_EOF.
  Task<Result<std::vector<std::uint8_t>>> ReadDatagram(CancelToken token = {});

  /// Send one plaintext application datagram (must fit in the DTLS MTU).
  Task<Result<void>> WriteDatagram(std::span<const std::uint8_t> datagram,
                                   CancelToken token = {});

  bool handshake_done() const noexcept;
  bool closed() const noexcept;
  const std::string& AlpnProtocol() const noexcept;
  /// Send close_notify (best effort) and mark the session closed.  Idempotent.
  int Close();
  DtlsStats stats() const noexcept;
  std::size_t pending_output() const noexcept;

 private:
  DtlsSession(Loop* loop, std::shared_ptr<DtlsContext> context, DtlsOutputFn output);
  void FlushOutput();
  int ArmRetransmitTimer(long wait_ms);

  struct Impl;
  std::unique_ptr<Impl> impl_;
  Loop* loop_ = nullptr;
  std::shared_ptr<DtlsContext> context_;
};

#endif  // UVPP_HAS_DTLS

}  // namespace uvpp
