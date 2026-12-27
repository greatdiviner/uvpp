// uvpp integrations — AWS Signature Version 4.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <uvpp/integrations/sigv4.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>

#include <uvpp/core/clock.h>
#include <uvpp/core/error.h>
#include <uvpp/core/hash.h>
#include <uvpp/core/util.h>

namespace uvpp {
namespace integrations {
namespace sigv4 {
namespace {

constexpr const char* kAlgorithm = "AWS4-HMAC-SHA256";
constexpr const char* kUnsignedPayload = "UNSIGNED-PAYLOAD";
constexpr const char* kEmptyPayloadSha256 =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

char LowerChar(char c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return c;
}

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) c = LowerChar(c);
  return out;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

Result<std::string> Sha256Raw(std::string_view data) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  const auto bytes = std::span<const std::byte>(reinterpret_cast<const std::byte*>(data.data()),
                                                data.size());
  return hash::Digest(hash::Algorithm::kSha256, bytes);
}

Result<std::string> Sha256Hex(std::string_view data) {
  Result<std::string> raw = Sha256Raw(data);
  if (!raw) return raw;
  std::string hex;
  const int rc = HexEncode(
      &hex, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(raw->data()),
                                         raw->size()));
  if (rc != 0) return Error(rc);
  return hex;
}

std::string NormalizeHeaderValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  bool in_space = false;
  bool started = false;
  for (const char ch : value) {
    const bool is_space = ch == ' ' || ch == '\t';
    if (is_space) {
      if (started) in_space = true;
      continue;
    }
    if (in_space) out.push_back(' ');
    in_space = false;
    started = true;
    out.push_back(ch);
  }
  return out;
}

Result<std::string> PercentEncodeChecked(std::string_view text) {
  std::string out;
  const int rc = PercentEncode(&out, text);
  if (rc != 0) return Error(rc);
  return out;
}

/// Decodes %XX only (leaves '+' literal: in a URL query it is a real plus).
Result<std::string> DecodeQueryComponent(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      out.push_back(text[i]);
      continue;
    }
    if (i + 2 >= text.size()) return Error(UV_EINVAL);
    auto nibble = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    const int hi = nibble(text[i + 1]);
    const int lo = nibble(text[i + 2]);
    if (hi < 0 || lo < 0) return Error(UV_EINVAL);
    out.push_back(static_cast<char>((hi << 4) | lo));
    i += 2;
  }
  return out;
}

Result<std::string> CanonicalPath(std::string_view path, bool normalize) {
  if (path.empty()) return std::string("/");
  if (!normalize) {
    std::string out;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= path.size(); ++i) {
      if (i == path.size() || path[i] == '/') {
        Result<std::string> encoded = PercentEncodeChecked(path.substr(start, i - start));
        if (!encoded) return encoded;
        out += *encoded;
        if (i != path.size()) out.push_back('/');
        start = i + 1;
      }
    }
    return out;
  }
  // Normalized form: drop empty segments, resolve "." and "..", keep a
  // trailing slash only when the input ended with one (root stays "/").
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  for (std::size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      const std::string_view segment = path.substr(start, i - start);
      if (segment == "..") {
        if (!parts.empty()) parts.pop_back();
      } else if (!segment.empty() && segment != ".") {
        parts.push_back(segment);
      }
      start = i + 1;
    }
  }
  std::string out;
  for (const std::string_view part : parts) {
    Result<std::string> encoded = PercentEncodeChecked(part);
    if (!encoded) return encoded;
    out.push_back('/');
    out += *encoded;
  }
  if (out.empty() || (!path.empty() && path.back() == '/')) out.push_back('/');
  return out;
}

Result<std::string> CanonicalQuery(std::string_view query) {
  if (query.empty()) return std::string();
  std::vector<std::pair<std::string, std::string>> pairs;
  std::size_t start = 0;
  while (start <= query.size()) {
    const std::size_t amp = query.find('&', start);
    const std::string_view item =
        amp == std::string_view::npos ? query.substr(start) : query.substr(start, amp - start);
    if (!item.empty()) {
      const std::size_t eq = item.find('=');
      const std::string_view raw_key = eq == std::string_view::npos ? item : item.substr(0, eq);
      const std::string_view raw_value = eq == std::string_view::npos ? std::string_view()
                                                                       : item.substr(eq + 1);
      Result<std::string> key = DecodeQueryComponent(raw_key);
      if (!key) return key;
      Result<std::string> value = DecodeQueryComponent(raw_value);
      if (!value) return value;
      Result<std::string> encoded_key = PercentEncodeChecked(*key);
      if (!encoded_key) return encoded_key;
      Result<std::string> encoded_value = PercentEncodeChecked(*value);
      if (!encoded_value) return encoded_value;
      pairs.emplace_back(*encoded_key, *encoded_value);
    }
    if (amp == std::string_view::npos) break;
    start = amp + 1;
  }
  std::sort(pairs.begin(), pairs.end());
  std::string out;
  for (std::size_t i = 0; i < pairs.size(); ++i) {
    if (i != 0) out.push_back('&');
    out += pairs[i].first;
    out.push_back('=');
    out += pairs[i].second;
  }
  return out;
}

bool ShouldSignHeader(std::string_view lower_name, const SignOptions& opts) {
  if (lower_name == "host" || lower_name == "content-type" || lower_name == "content-md5" ||
      StartsWith(lower_name, "x-amz-")) {
    return true;
  }
  for (const std::string& extra : opts.extra_signed_headers) {
    if (lower_name == Lower(extra)) return true;
  }
  return false;
}

struct CanonicalParts {
  std::string canonical;
  std::string signed_headers;
  std::string canonical_headers;
};

Result<CanonicalParts> BuildCanonical(Method method, const Url& url, const Headers& headers,
                                      std::string_view payload_hash, const SignOptions& opts) {
  if (method == Method::kOther) return Error(UV_EINVAL);
  const char* method_text = MethodText(method);
  if (method_text == nullptr || method_text[0] == '\0') return Error(UV_EINVAL);

  Result<std::string> path = CanonicalPath(url.path, opts.normalize_path);
  if (!path) return Error(path.error());
  Result<std::string> query = CanonicalQuery(url.query);
  if (!query) return Error(query.error());

  // Collect names -> normalized values; duplicates are comma-joined per AWS.
  std::vector<std::string> names;
  auto add_name = [&names](const std::string& lower_name) {
    if (std::find(names.begin(), names.end(), lower_name) == names.end()) {
      names.push_back(lower_name);
    }
  };
  for (const http::Header& header : headers.entries()) {
    const std::string lower = Lower(header.name);
    if (ShouldSignHeader(lower, opts)) add_name(lower);
  }
  add_name("host");
  std::sort(names.begin(), names.end());

  std::string canonical_headers;
  std::string signed_headers;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i != 0) signed_headers.push_back(';');
    signed_headers += names[i];
    canonical_headers += names[i];
    canonical_headers.push_back(':');
    if (names[i] == "host") {
      const std::string* host = headers.Get("host");
      const std::string value = host != nullptr ? *host : url.Authority();
      canonical_headers += NormalizeHeaderValue(value);
    } else {
      const std::vector<std::string> values = headers.GetAll(names[i]);
      for (std::size_t v = 0; v < values.size(); ++v) {
        if (v != 0) canonical_headers.push_back(',');
        canonical_headers += NormalizeHeaderValue(values[v]);
      }
    }
    canonical_headers.push_back('\n');
  }

  CanonicalParts parts;
  parts.signed_headers = std::move(signed_headers);
  parts.canonical_headers = std::move(canonical_headers);
  parts.canonical.reserve(128 + path->size() + query->size() + parts.canonical_headers.size() +
                          payload_hash.size());
  parts.canonical += method_text;
  parts.canonical.push_back('\n');
  parts.canonical += *path;
  parts.canonical.push_back('\n');
  parts.canonical += *query;
  parts.canonical.push_back('\n');
  parts.canonical += parts.canonical_headers;
  parts.canonical.push_back('\n');
  parts.canonical += parts.signed_headers;
  parts.canonical.push_back('\n');
  parts.canonical += payload_hash;
  return parts;
}

bool IsHex64(std::string_view text) {
  if (text.size() != 64) return false;
  for (const char c : text) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!ok) return false;
  }
  return true;
}

Result<std::string> PayloadHash(bool secure, std::string_view body, const SignOptions& opts) {
  switch (opts.payload) {
    case SignOptions::Payload::kUnsigned:
      if (!secure) return Error(UV_EINVAL);
      return std::string(kUnsignedPayload);
    case SignOptions::Payload::kAuto:
      if (secure) return std::string(kUnsignedPayload);
      if (body.empty()) return std::string(kEmptyPayloadSha256);
      return Sha256Hex(body);
    case SignOptions::Payload::kHash:
      if (body.empty()) return std::string(kEmptyPayloadSha256);
      return Sha256Hex(body);
    case SignOptions::Payload::kPrecomputed:
      if (!IsHex64(opts.precomputed_sha256_hex)) return Error(UV_EINVAL);
      return Lower(opts.precomputed_sha256_hex);
  }
  return Error(UV_EINVAL);
}

std::string Scope(std::string_view date, const SignOptions& opts) {
  std::string scope;
  scope.reserve(date.size() + opts.region.size() + opts.service.size() + 32);
  scope += date;
  scope.push_back('/');
  scope += opts.region;
  scope.push_back('/');
  scope += opts.service;
  scope += "/aws4_request";
  return scope;
}

Result<std::string> SignatureHex(const Credentials& cred, std::string_view date,
                                 std::string_view string_to_sign, const SignOptions& opts) {
  Result<std::string> key = SigningKey(cred, date, opts);
  if (!key) return key;
  Result<std::string> signature = HmacSha256(*key, string_to_sign);
  if (!signature) return signature;
  std::string hex;
  const int rc = HexEncode(
      &hex, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(signature->data()),
                                         signature->size()));
  if (rc != 0) return Error(rc);
  return hex;
}

Result<void> ValidateCredentials(const Credentials& cred) {
  if (cred.access_key.empty() || cred.secret_key.empty()) return Error(UV_EINVAL);
  return {};
}

void AppendPadded(std::string* out, std::int64_t value, int width) {
  std::string digits = std::to_string(value);
  for (int i = static_cast<int>(digits.size()); i < width; ++i) out->push_back('0');
  out->append(digits);
}

}  // namespace

Result<std::string> HmacSha256(std::string_view key, std::string_view data) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  std::string key_block(key);
  if (key_block.size() > 64) {
    Result<std::string> hashed = Sha256Raw(key_block);
    if (!hashed) return hashed;
    key_block = *hashed;
  }
  key_block.resize(64, '\0');
  std::string inner_pad(64, '\0');
  std::string outer_pad(64, '\0');
  for (std::size_t i = 0; i < 64; ++i) {
    const auto byte = static_cast<unsigned char>(key_block[i]);
    inner_pad[i] = static_cast<char>(byte ^ 0x36u);
    outer_pad[i] = static_cast<char>(byte ^ 0x5Cu);
  }
  inner_pad.append(data.data(), data.size());
  Result<std::string> inner = Sha256Raw(inner_pad);
  if (!inner) return inner;
  outer_pad.append(*inner);
  return Sha256Raw(outer_pad);
}

std::string FormatAmzDate(std::int64_t unix_seconds) {
  // Floor division so pre-1970 timestamps land on the correct day.
  std::int64_t days = unix_seconds / 86400;
  std::int64_t rem = unix_seconds % 86400;
  if (rem < 0) {
    rem += 86400;
    --days;
  }
  const std::int64_t hour = rem / 3600;
  const std::int64_t minute = (rem % 3600) / 60;
  const std::int64_t second = rem % 60;

  // Howard Hinnant's civil-from-days (days since 1970-01-01).
  const std::int64_t z = days + 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const std::int64_t doe = z - era * 146097;
  const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  std::int64_t year = yoe + era * 400;
  const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const std::int64_t mp = (5 * doy + 2) / 153;
  const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
  const std::int64_t month = mp + (mp < 10 ? 3 : -9);
  if (month <= 2) ++year;

  std::string out;
  out.reserve(16);
  if (year < 0) {
    out.push_back('-');
    AppendPadded(&out, -year, 4);
  } else {
    AppendPadded(&out, year, 4);
  }
  AppendPadded(&out, month, 2);
  AppendPadded(&out, day, 2);
  out.push_back('T');
  AppendPadded(&out, hour, 2);
  AppendPadded(&out, minute, 2);
  AppendPadded(&out, second, 2);
  out.push_back('Z');
  return out;
}

std::string FormatDate(std::int64_t unix_seconds) {
  const std::string amz = FormatAmzDate(unix_seconds);
  return amz.substr(0, 8);
}

Result<std::string> CanonicalRequest(Method method, const Url& url, const Headers& headers,
                                     std::string_view body, const SignOptions& opts) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  Result<std::string> payload_hash = PayloadHash(url.secure(), body, opts);
  if (!payload_hash) return payload_hash;
  Result<CanonicalParts> parts = BuildCanonical(method, url, headers, *payload_hash, opts);
  if (!parts) return Error(parts.error());
  return parts->canonical;
}

Result<std::string> StringToSign(std::string_view canonical_request, std::string_view amz_date,
                                 const SignOptions& opts) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  if (amz_date.size() < 8) return Error(UV_EINVAL);
  Result<std::string> digest = Sha256Hex(canonical_request);
  if (!digest) return digest;
  std::string out;
  out.reserve(64 + amz_date.size() + opts.region.size() + opts.service.size() + digest->size());
  out += kAlgorithm;
  out.push_back('\n');
  out += amz_date;
  out.push_back('\n');
  out += Scope(amz_date.substr(0, 8), opts);
  out.push_back('\n');
  out += *digest;
  return out;
}

Result<std::string> SigningKey(const Credentials& cred, std::string_view date,
                               const SignOptions& opts) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  if (date.size() != 8) return Error(UV_EINVAL);
  std::string initial = "AWS4";
  initial += cred.secret_key;
  Result<std::string> key = HmacSha256(initial, date);
  if (!key) return key;
  key = HmacSha256(*key, opts.region);
  if (!key) return key;
  key = HmacSha256(*key, opts.service);
  if (!key) return key;
  return HmacSha256(*key, "aws4_request");
}

Result<SignedRequest> Sign(Method method, const Url& url, const Headers& existing,
                           std::string_view body, const Credentials& cred, const SignOptions& opts) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  if (method == Method::kOther || MethodText(method)[0] == '\0') return Error(UV_EINVAL);
  if (Result<void> valid = ValidateCredentials(cred); !valid) return Error(valid.error());
  if (opts.region.empty() || opts.service.empty()) return Error(UV_EINVAL);

  const std::int64_t now = opts.now_unix != 0 ? opts.now_unix : UnixSeconds();
  const std::string amz_date = FormatAmzDate(now);
  const std::string date = amz_date.substr(0, 8);

  Result<std::string> payload_hash = PayloadHash(url.secure(), body, opts);
  if (!payload_hash) return Error(payload_hash.error());

  Headers headers = existing;
  headers.Set("x-amz-date", amz_date);
  if (!cred.session_token.empty()) {
    headers.Set("x-amz-security-token", cred.session_token);
  }
  // S3 requires this header and every x-amz-* header must be signed. Non-S3
  // services (and the AWS generic test vectors) do not get it injected.
  if (opts.service == "s3") {
    headers.Set("x-amz-content-sha256", *payload_hash);
  }

  Result<CanonicalParts> parts = BuildCanonical(method, url, headers, *payload_hash, opts);
  if (!parts) return Error(parts.error());

  Result<std::string> string_to_sign = StringToSign(parts->canonical, amz_date, opts);
  if (!string_to_sign) return Error(string_to_sign.error());
  Result<std::string> signature = SignatureHex(cred, date, *string_to_sign, opts);
  if (!signature) return Error(signature.error());

  std::string authorization;
  authorization.reserve(160 + cred.access_key.size());
  authorization += kAlgorithm;
  authorization += " Credential=";
  authorization += cred.access_key;
  authorization.push_back('/');
  authorization += Scope(date, opts);
  authorization += ", SignedHeaders=";
  authorization += parts->signed_headers;
  authorization += ", Signature=";
  authorization += *signature;
  headers.Set("Authorization", std::move(authorization));

  SignedRequest result;
  result.headers = std::move(headers);
  result.canonical = std::move(parts->canonical);
  return result;
}

Result<std::string> Presign(Method method, const Url& url, const Credentials& cred,
                            const SignOptions& opts, std::chrono::seconds expires) {
  if (!hash::Available(hash::Algorithm::kSha256)) return Error(UV_ENOTSUP);
  if (method == Method::kOther || MethodText(method)[0] == '\0') return Error(UV_EINVAL);
  if (Result<void> valid = ValidateCredentials(cred); !valid) return Error(valid.error());
  if (opts.region.empty() || opts.service.empty()) return Error(UV_EINVAL);
  if (expires.count() <= 0 || expires.count() > 604800) return Error(UV_EINVAL);

  const std::int64_t now = opts.now_unix != 0 ? opts.now_unix : UnixSeconds();
  const std::string amz_date = FormatAmzDate(now);
  const std::string date = amz_date.substr(0, 8);

  std::vector<std::pair<std::string, std::string>> query_pairs;
  const std::string query = url.query;
  if (!query.empty()) {
    std::size_t start = 0;
    while (start <= query.size()) {
      const std::size_t amp = query.find('&', start);
      const std::string item = amp == std::string::npos ? query.substr(start)
                                                        : query.substr(start, amp - start);
      if (!item.empty()) {
        const std::size_t eq = item.find('=');
        const std::string raw_key = eq == std::string::npos ? item : item.substr(0, eq);
        const std::string raw_value = eq == std::string::npos ? std::string() : item.substr(eq + 1);
        Result<std::string> key = DecodeQueryComponent(raw_key);
        if (!key) return key;
        Result<std::string> value = DecodeQueryComponent(raw_value);
        if (!value) return value;
        Result<std::string> ek = PercentEncodeChecked(*key);
        if (!ek) return ek;
        Result<std::string> ev = PercentEncodeChecked(*value);
        if (!ev) return ev;
        query_pairs.emplace_back(*ek, *ev);
      }
      if (amp == std::string::npos) break;
      start = amp + 1;
    }
  }

  auto add_param = [&query_pairs](std::string key, std::string value) -> int {
    Result<std::string> ek = PercentEncodeChecked(key);
    if (!ek) return ek.error();
    Result<std::string> ev = PercentEncodeChecked(value);
    if (!ev) return ev.error();
    query_pairs.emplace_back(*ek, *ev);
    return 0;
  };

  const std::string scope = Scope(date, opts);
  if (const int rc = add_param("X-Amz-Algorithm", kAlgorithm); rc != 0) return Error(rc);
  if (const int rc = add_param("X-Amz-Credential", cred.access_key + "/" + scope); rc != 0) {
    return Error(rc);
  }
  if (const int rc = add_param("X-Amz-Date", amz_date); rc != 0) return Error(rc);
  if (const int rc = add_param("X-Amz-Expires", std::to_string(expires.count())); rc != 0) {
    return Error(rc);
  }
  if (const int rc = add_param("X-Amz-SignedHeaders", "host"); rc != 0) return Error(rc);
  if (!cred.session_token.empty()) {
    if (const int rc = add_param("X-Amz-Security-Token", cred.session_token); rc != 0) {
      return Error(rc);
    }
  }
  std::sort(query_pairs.begin(), query_pairs.end());
  std::string canonical_query;
  for (std::size_t i = 0; i < query_pairs.size(); ++i) {
    if (i != 0) canonical_query.push_back('&');
    canonical_query += query_pairs[i].first;
    canonical_query.push_back('=');
    canonical_query += query_pairs[i].second;
  }

  Result<std::string> path = CanonicalPath(url.path, opts.normalize_path);
  if (!path) return path;
  const std::string host = NormalizeHeaderValue(url.Authority());

  std::string canonical;
  canonical.reserve(128 + path->size() + canonical_query.size());
  canonical += MethodText(method);
  canonical.push_back('\n');
  canonical += *path;
  canonical.push_back('\n');
  canonical += canonical_query;
  canonical.push_back('\n');
  canonical += "host:";
  canonical += host;
  canonical += "\n\nhost\n";
  canonical += kUnsignedPayload;

  Result<std::string> string_to_sign = StringToSign(canonical, amz_date, opts);
  if (!string_to_sign) return Error(string_to_sign.error());
  Result<std::string> signature = SignatureHex(cred, date, *string_to_sign, opts);
  if (!signature) return Error(signature.error());

  std::string url_text;
  url_text.reserve(url.scheme.size() + host.size() + path->size() + canonical_query.size() + 100);
  url_text += url.scheme;
  url_text += "://";
  url_text += url.Authority();
  url_text += *path;
  url_text.push_back('?');
  url_text += canonical_query;
  url_text += "&X-Amz-Signature=";
  url_text += *signature;
  return url_text;
}

}  // namespace sigv4
}  // namespace integrations
}  // namespace uvpp
