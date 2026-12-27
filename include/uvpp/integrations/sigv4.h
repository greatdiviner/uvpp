// uvpp integrations — AWS Signature Version 4 (pure functions, no I/O).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/platform/url.h>
#include <uvpp/web/http.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace integrations {
namespace sigv4 {

using uvpp::http::Headers;
using uvpp::http::Method;

struct Credentials {
  std::string access_key;
  std::string secret_key;
  std::string session_token;  ///< optional; non-empty adds x-amz-security-token
};

struct SignOptions {
  std::string region = "us-east-1";
  std::string service = "s3";
  /// Payload hash strategy: kAuto uses UNSIGNED-PAYLOAD on https and the real
  /// SHA256 on http. kUnsigned is rejected on plain http.
  enum class Payload { kAuto, kUnsigned, kHash, kPrecomputed };
  Payload payload = Payload::kAuto;
  std::string precomputed_sha256_hex;  ///< required for kPrecomputed (64 hex chars)
  /// S3 does not normalize paths; other services (ES, ...) do.
  bool normalize_path = false;
  /// Preset time for tests; 0 means uvpp::UnixSeconds().
  std::int64_t now_unix = 0;
  /// Extra lowercase header names the caller explicitly wants signed (in
  /// addition to host, all x-amz-*, content-type and content-md5).
  std::vector<std::string> extra_signed_headers;
};

struct SignedRequest {
  Headers headers;       ///< existing headers + Authorization / x-amz-date / x-amz-content-sha256
  std::string canonical; ///< canonical request, for tests and troubleshooting
};

/// Adds the SigV4 headers to `existing` and returns the signed header set.
UVPP_API Result<SignedRequest> Sign(Method method, const Url& url, const Headers& existing,
                                    std::string_view body, const Credentials& cred,
                                    const SignOptions& opts);

/// Builds a presigned URL (signature in the query string). `expires` must be
/// in 1..604800 seconds. The returned URL has no fragment.
UVPP_API Result<std::string> Presign(Method method, const Url& url, const Credentials& cred,
                                    const SignOptions& opts, std::chrono::seconds expires = std::chrono::seconds(900));

// --- exposed for unit tests / advanced callers ---------------------------------

UVPP_API Result<std::string> CanonicalRequest(Method method, const Url& url, const Headers& headers,
                                              std::string_view body, const SignOptions& opts);
UVPP_API Result<std::string> StringToSign(std::string_view canonical_request,
                                          std::string_view amz_date, const SignOptions& opts);
/// Returns the raw 32-byte signing key (binary HMAC chain, never hex).
UVPP_API Result<std::string> SigningKey(const Credentials& cred, std::string_view date,
                                        const SignOptions& opts);
/// Raw 32-byte HMAC-SHA256. Returns UV_ENOTSUP when SHA-256 is unavailable.
UVPP_API Result<std::string> HmacSha256(std::string_view key, std::string_view data);
/// "YYYYMMDDTHHMMSSZ" / "YYYYMMDD" in UTC without strftime (civil-from-days).
UVPP_API std::string FormatAmzDate(std::int64_t unix_seconds);
UVPP_API std::string FormatDate(std::int64_t unix_seconds);

}  // namespace sigv4
}  // namespace integrations
}  // namespace uvpp
