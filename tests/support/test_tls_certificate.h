// One throwaway self-signed certificate shared by the TLS-aware tests, plus the
// two context factories built from it.
//
// The certificate is for CN=localhost with SAN DNS:localhost, IP:127.0.0.1 and
// IP:::1, valid far into the future. Embedded instead of generated at test time so
// the suite stays hermetic: no clock, no key generation, no files.
//
// SPDX-License-Identifier: MIT

#pragma once

#if defined(UVPP_HAS_TLS)

#include <memory>
#include <string>
#include <vector>

#include <uvpp/transport/tls.h>

namespace uvpp_test {

inline constexpr char kTestCertificatePem[] = R"(-----BEGIN CERTIFICATE-----
MIIBrjCCAVSgAwIBAgIUUJNmI6hjxpi8HJ6ar7d080NZoZQwCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTIyMTA5MTMzNVoYDzIxMjYxMTI3
MDkxMzM1WjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAASiFipKaVPnF4E+/bNm32OdMXDT4NVMVTL8z/agxnOSq6ydgo0/qsPN
y/vZ0hxpv5eae2gOqXwj1GBewJSCXC12o4GBMH8wHQYDVR0OBBYEFBCPNkYUmFCB
7KTfRdwG3w2XrhK7MB8GA1UdIwQYMBaAFBCPNkYUmFCB7KTfRdwG3w2XrhK7MA8G
A1UdEwEB/wQFMAMBAf8wLAYDVR0RBCUwI4IJbG9jYWxob3N0hwR/AAABhxAAAAAA
AAAAAAAAAAAAAAABMAoGCCqGSM49BAMCA0gAMEUCIQCsXtQH8u/QEEfwBNV5aleO
tK8yPeDTO+N8x3RvCJ3KKgIgHtVayoWbvGuEXG0a34nvEuEAraf7JVvM0BuHm9NB
RUY=
-----END CERTIFICATE-----
)";

inline constexpr char kTestPrivateKeyPem[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIG5paeYfofz2/8gCNy/78flf2Qr46eMOaFiiuDde3j12oAoGCCqGSM49
AwEHoUQDQgAEohYqSmlT5xeBPv2zZt9jnTFw0+DVTFUy/M/2oMZzkqusnYKNP6rD
zcv72dIcab+XmntoDql8I9RgXsCUglwtdg==
-----END EC PRIVATE KEY-----
)";

inline std::shared_ptr<uvpp::TlsContext> ServerTlsContext(std::vector<std::string> alpn = {}) {
  uvpp::TlsOptions options;
  options.role = uvpp::TlsRole::kServer;
  options.alpn_protocols = std::move(alpn);
  int error = 0;
  std::shared_ptr<uvpp::TlsContext> context = uvpp::TlsContext::Create(std::move(options), &error);
  if (!context) return nullptr;
  if (context->UseCertificatePem(kTestCertificatePem, kTestPrivateKeyPem) < 0) return nullptr;
  return context;
}

inline std::shared_ptr<uvpp::TlsContext> ClientTlsContext(bool verify = true,
                                                          std::string server_name = "localhost",
                                                          std::vector<std::string> alpn = {}) {
  uvpp::TlsOptions options;
  options.role = uvpp::TlsRole::kClient;
  options.verify_peer = verify;
  options.server_name = std::move(server_name);
  options.alpn_protocols = std::move(alpn);
  int error = 0;
  std::shared_ptr<uvpp::TlsContext> context = uvpp::TlsContext::Create(std::move(options), &error);
  if (!context) return nullptr;
  if (context->AddTrustedCertificatePem(kTestCertificatePem) < 1) return nullptr;
  return context;
}

}  // namespace uvpp_test

#endif  // UVPP_HAS_TLS
