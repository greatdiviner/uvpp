// TLS 证书生命周期演示（v3.56）：过期预警、SNI 多证书与套件白名单。
// SPDX-License-Identifier: MIT
#include <cinttypes>
#include <cstdio>

#include <uvpp/transport/tls.h>

namespace {
constexpr char kCertificatePem[] = R"(-----BEGIN CERTIFICATE-----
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
constexpr char kPrivateKeyPem[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIG5paeYfofz2/8gCNy/78flf2Qr46eMOaFiiuDde3j12oAoGCCqGSM49
AwEHoUQDQgAEohYqSmlT5xeBPv2zZt9jnTFw0+DVTFUy/M/2oMZzkqusnYKNP6rD
zcv72dIcab+XmntoDql8I9RgXsCUglwtdg==
-----END EC PRIVATE KEY-----
)";
}  // namespace

int main() {
  using namespace uvpp;
  TlsOptions options;
  options.role = TlsRole::kServer;
  options.expiry_warning_days = 30;
  options.cipher_list = {"ECDHE-ECDSA-AES128-GCM-SHA256"};
  options.ciphersuites = {"TLS_AES_128_GCM_SHA256"};
  int error = 0;
  auto context = TlsContext::Create(options, &error);
  if (context == nullptr) {
    std::fprintf(stderr, "create context failed: %d\n", error);
    return 1;
  }
  if (context->UseCertificatePem(kCertificatePem, kPrivateKeyPem) < 0) {
    std::fprintf(stderr, "load certificate failed\n");
    return 1;
  }
  if (context->AddCertificatePem("sni.test", kCertificatePem, kPrivateKeyPem) < 0) {
    std::fprintf(stderr, "add sni certificate failed\n");
    return 1;
  }
  const std::int64_t not_after = context->NotAfterUnix();
  if (context->SetCipherSuites({"NOT-A-REAL-CIPHER"}, {}) >= 0) {
    std::fprintf(stderr, "weak/unknown suite should be rejected\n");
    return 1;
  }
  std::printf("not_after=%" PRId64 " warning_days=%d expiring_soon=%d sni=2 suites=2\n",
              not_after, options.expiry_warning_days,
              context->ExpiringSoon(not_after - 10 * 86400) ? 1 : 0);
  return 0;
}
