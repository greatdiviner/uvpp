// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/file_id.h>

#include <uv.h>

#include <cstring>

#include <uvpp/core/hash.h>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca + 32) : ca;
    const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb + 32) : cb;
    if (la != lb) return false;
  }
  return true;
}

std::string ToLowerAscii(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
  }
  return out;
}

bool IsDigits(std::string_view text) noexcept {
  if (text.empty()) return false;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return false;
  }
  return true;
}

std::uint32_t ParsePort(std::string_view text) noexcept {
  std::uint32_t port = 0;
  for (char ch : text) {
    port = port * 10 + static_cast<std::uint32_t>(ch - '0');
    if (port > 65535u) return 0xFFFFFFFFu;
  }
  return port;
}

}  // namespace

Result<FileIdentity> BuildFileId(std::string_view url) {
  if (url.empty()) return Error(UV_EINVAL);

  // 1. scheme：只允许 http / https；大小写不敏感，归一化后**丢弃**。
  std::string_view scheme;
  std::string_view rest;
  if (url.size() > 7 && EqualsIgnoreCase(url.substr(0, 7), "http://")) {
    scheme = "http";
    rest = url.substr(7);
  } else if (url.size() > 8 && EqualsIgnoreCase(url.substr(0, 8), "https://")) {
    scheme = "https";
    rest = url.substr(8);
  } else {
    return Error(UV_EINVAL);
  }

  // 4/5. 先切掉 fragment，再切 query：两者都不参与身份。
  std::string_view authority_and_path = rest;
  if (auto hash = authority_and_path.find('#'); hash != std::string_view::npos) {
    authority_and_path = authority_and_path.substr(0, hash);
  }
  if (auto question = authority_and_path.find('?'); question != std::string_view::npos) {
    authority_and_path = authority_and_path.substr(0, question);
  }

  const auto slash = authority_and_path.find('/');
  const std::string_view authority = authority_and_path.substr(0, slash);
  // 3/9/10/11/12. path 原样保留：不 decode、不 re-encode、不合并斜杠、不动末尾斜杠。
  const std::string_view path =
      slash == std::string_view::npos ? std::string_view{} : authority_and_path.substr(slash);

  if (authority.empty()) return Error(UV_EINVAL);

  // 8. userinfo 直接报错：不让用户名密码进 file_id，也不静默剥掉。
  if (authority.find('@') != std::string_view::npos) return Error(UV_EINVAL);

  // 6/7. 端口：默认端口删除，非默认端口 v1 直接报错。
  std::string_view host = authority;
  if (authority.front() == '[') {
    // IPv6 字面量：[::1] 或 [::1]:8080 —— 方括号属于 host。
    const auto close = authority.find(']');
    if (close == std::string_view::npos) return Error(UV_EINVAL);
    host = authority.substr(0, close + 1);
    const std::string_view tail = authority.substr(close + 1);
    if (!tail.empty()) {
      if (tail.front() != ':') return Error(UV_EINVAL);
      const std::string_view port_text = tail.substr(1);
      if (!IsDigits(port_text)) return Error(UV_EINVAL);
      const std::uint32_t port = ParsePort(port_text);
      const std::uint32_t default_port = scheme == "http" ? 80u : 443u;
      if (port != default_port) return Error(UV_EINVAL);
    }
  } else if (const auto colon = authority.rfind(':'); colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    const std::string_view port_text = authority.substr(colon + 1);
    if (!IsDigits(port_text)) return Error(UV_EINVAL);
    const std::uint32_t port = ParsePort(port_text);
    const std::uint32_t default_port = scheme == "http" ? 80u : 443u;
    if (port != default_port) return Error(UV_EINVAL);
  }

  if (host.empty()) return Error(UV_EINVAL);

  FileIdentity identity;
  identity.scheme.assign(scheme);
  // 2. host 转小写；3. path 保持原样。
  identity.host = ToLowerAscii(host);
  identity.file_id = identity.host;
  identity.file_id.append(path);

  auto digest = FileIdSha256(identity.file_id);
  if (!digest) return Error(digest.error());
  identity.digest = *digest;
  return identity;
}

Result<Digest> FileIdSha256(std::string_view file_id) {
  const auto bytes = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(file_id.data()), file_id.size());
  auto raw = hash::Digest(hash::Algorithm::kSha256, bytes);
  if (!raw) return Error(raw.error());
  if (raw->size() != kDigestBytes) return Error(UV_EINVAL);

  Digest out{};
  std::memcpy(out.data(), raw->data(), kDigestBytes);
  return out;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
