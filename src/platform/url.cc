// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/url.h>

#include <uv.h>

#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

namespace uvpp {

namespace {

bool IsAlpha(unsigned char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsDigit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }

bool IsSchemeChar(unsigned char c) noexcept {
  return IsAlpha(c) || IsDigit(c) || c == '+' || c == '-' || c == '.';
}

char Lower(char c) noexcept {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return c;
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (char& c : out) c = Lower(c);
  return out;
}

/// RFC 3986 pchar / query / fragment bytes: printable ASCII without the
/// delimiters that would end the component, plus '%' escapes. Anything else
/// (controls, spaces, non-ASCII) is rejected instead of silently re-encoded.
/// Path and query share this set here on purpose: both are emitted verbatim on the
/// request line, so a byte that is unsafe in one is unsafe in the other.
bool IsPathOrQueryByte(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  if (u <= 0x20 || u >= 0x7F) return false;
  switch (c) {
    case '"':
    case '<':
    case '>':
    case '\\':
    case '^':
    case '`':
    case '{':
    case '|':
    case '}':
      return false;
    default:
      return true;
  }
}

bool ValidateBytes(std::string_view text) noexcept {
  for (char c : text) {
    if (IsPathOrQueryByte(c)) continue;
    return false;
  }
  return true;
}

bool ValidateHost(std::string_view host) noexcept {
  if (host.empty()) return false;
  if (host.front() == '[') {
    if (host.back() != ']') return false;
    for (char c : host) {
      const auto u = static_cast<unsigned char>(c);
      if (u >= 0x80) return false;
      if (c == '[' || c == ']' || c == ':' || c == '.' || IsDigit(u) || IsAlpha(u) ||
          c == '%' || c == '-' || c == '_') {
        continue;
      }
      return false;
    }
    return true;
  }
  for (char c : host) {
    const auto u = static_cast<unsigned char>(c);
    if (u >= 0x80) return false;
    if (IsAlpha(u) || IsDigit(u) || c == '.' || c == '-' || c == '_' || c == '%') continue;
    return false;
  }
  return true;
}

struct AuthorityParts {
  std::string userinfo;
  std::string host;
  unsigned short port = 0;
};

bool ParseAuthority(std::string_view text, AuthorityParts* out) {
  std::string_view hostport = text;
  const auto at = text.rfind('@');
  if (at != std::string_view::npos) {
    out->userinfo = std::string(text.substr(0, at));
    hostport = text.substr(at + 1);
  }
  if (hostport.empty()) return false;

  std::string_view host = hostport;
  std::string_view port_text;
  bool has_port = false;
  if (hostport.front() == '[') {
    const auto close = hostport.find(']');
    if (close == std::string_view::npos) return false;
    host = hostport.substr(0, close + 1);
    const std::string_view rest = hostport.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':') return false;
      has_port = true;
      port_text = rest.substr(1);
    }
  } else {
    const auto colon = hostport.rfind(':');
    if (colon != std::string_view::npos) {
      if (hostport.find(':') != colon) return false;  // bare IPv6 needs brackets
      has_port = true;
      host = hostport.substr(0, colon);
      port_text = hostport.substr(colon + 1);
    }
  }
  if (!ValidateHost(host)) return false;

  out->host = LowerAscii(host);
  if (has_port) {
    if (port_text.empty()) return false;
    unsigned value = 0;
    for (char c : port_text) {
      if (!IsDigit(static_cast<unsigned char>(c))) return false;
      value = value * 10 + static_cast<unsigned>(c - '0');
      if (value > 65535) return false;
    }
    if (value == 0) return false;
    out->port = static_cast<unsigned short>(value);
  }
  return true;
}

/// RFC 3986 §5.2.4.
std::string RemoveDotSegments(std::string_view path) {
  if (path.empty()) return "/";
  std::vector<std::string_view> segments;
  std::size_t i = 0;
  bool absolute = path.front() == '/';
  bool trailing_slash = path.back() == '/';
  while (i < path.size()) {
    if (path[i] == '/') {
      ++i;
      continue;
    }
    const auto slash = path.find('/', i);
    std::string_view segment =
        slash == std::string_view::npos ? path.substr(i) : path.substr(i, slash - i);
    i = slash == std::string_view::npos ? path.size() : slash;
    if (segment == ".") {
      trailing_slash = true;
      continue;
    }
    if (segment == "..") {
      if (!segments.empty()) segments.pop_back();
      trailing_slash = true;
      continue;
    }
    segments.push_back(segment);
    trailing_slash = false;
  }
  if (path.back() == '/') trailing_slash = true;  // "./x/./y/" keeps its slash
  std::string out;
  if (absolute) out.push_back('/');
  for (std::size_t k = 0; k < segments.size(); ++k) {
    if (k != 0) out.push_back('/');
    out.append(segments[k]);
  }
  if (trailing_slash && !out.empty() && out.back() != '/') out.push_back('/');
  if (out.empty()) out = absolute ? "/" : "";
  return out;
}

bool HasScheme(std::string_view text) noexcept {
  if (text.empty() || !IsAlpha(static_cast<unsigned char>(text.front()))) return false;
  for (std::size_t i = 1; i < text.size(); ++i) {
    if (text[i] == ':') return true;
    if (!IsSchemeChar(static_cast<unsigned char>(text[i]))) return false;
  }
  return false;
}

std::string_view Trim(std::string_view text) noexcept {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
  return text;
}

}  // namespace

unsigned short Url::DefaultPort(std::string_view scheme) noexcept {
  if (scheme == "http" || scheme == "ws") return 80;
  if (scheme == "https" || scheme == "wss") return 443;
  return 0;
}

Result<Url> Url::Parse(std::string_view text) {
  text = Trim(text);
  if (text.empty()) return Error(UV_EINVAL);

  const auto colon = text.find(':');
  if (colon == std::string_view::npos || colon == 0) return Error(UV_EINVAL);
  const std::string_view scheme_text = text.substr(0, colon);
  for (char c : scheme_text) {
    if (!IsSchemeChar(static_cast<unsigned char>(c))) return Error(UV_EINVAL);
  }
  if (!IsAlpha(static_cast<unsigned char>(scheme_text.front()))) return Error(UV_EINVAL);

  std::string_view rest = text.substr(colon + 1);
  if (rest.size() < 2 || rest[0] != '/' || rest[1] != '/') return Error(UV_EINVAL);
  rest.remove_prefix(2);

  std::size_t authority_end = rest.find_first_of("/?#");
  const std::string_view authority =
      authority_end == std::string_view::npos ? rest : rest.substr(0, authority_end);
  std::string_view remainder =
      authority_end == std::string_view::npos ? std::string_view{} : rest.substr(authority_end);

  AuthorityParts parts;
  if (!ParseAuthority(authority, &parts)) return Error(UV_EINVAL);

  Url url;
  url.scheme = LowerAscii(scheme_text);
  url.userinfo = std::move(parts.userinfo);
  url.host = std::move(parts.host);
  url.port = parts.port;

  if (!remainder.empty() && remainder.front() == '#') {
    url.fragment = std::string(remainder.substr(1));
    remainder = {};
  } else {
    const auto hash = remainder.find('#');
    if (hash != std::string_view::npos) {
      url.fragment = std::string(remainder.substr(hash + 1));
      remainder = remainder.substr(0, hash);
    }
  }
  const auto question = remainder.find('?');
  if (question != std::string_view::npos) {
    url.query = std::string(remainder.substr(question + 1));
    remainder = remainder.substr(0, question);
  }
  if (!remainder.empty()) {
    if (remainder.front() != '/') return Error(UV_EINVAL);
    url.path = std::string(remainder);
  }
  if (!ValidateBytes(url.path) || !ValidateBytes(url.query) || !ValidateBytes(url.fragment) ||
      !ValidateBytes(url.userinfo)) {
    return Error(UV_EINVAL);
  }
  return url;
}

Result<Url> Url::Resolve(std::string_view reference) const {
  reference = Trim(reference);
  if (reference.empty()) return Error(UV_EINVAL);
  if (HasScheme(reference)) return Parse(reference);

  Url out = *this;
  out.fragment.clear();

  if (reference.size() >= 2 && reference[0] == '/' && reference[1] == '/') {
    std::string absolute = scheme + ":";
    absolute.append(reference);
    return Parse(absolute);
  }

  std::string_view rest = reference;
  std::string_view query;
  const auto hash = rest.find('#');
  if (hash != std::string_view::npos) {
    out.fragment = std::string(rest.substr(hash + 1));
    rest = rest.substr(0, hash);
  }
  const auto question = rest.find('?');
  const bool has_query = question != std::string_view::npos;
  if (has_query) {
    query = rest.substr(question + 1);
    rest = rest.substr(0, question);
  }

  if (rest.empty()) {
    if (has_query) out.query = std::string(query);
  } else if (rest.front() == '/') {
    out.path = RemoveDotSegments(rest);
    out.query = has_query ? std::string(query) : std::string();
  } else {
    const auto slash = path.rfind('/');
    std::string merged = slash == std::string::npos ? std::string("/") : path.substr(0, slash + 1);
    merged.append(rest);
    out.path = RemoveDotSegments(merged);
    out.query = has_query ? std::string(query) : std::string();
  }
  if (out.path.empty()) out.path = "/";
  if (!ValidateBytes(out.path) || !ValidateBytes(out.query) || !ValidateBytes(out.fragment)) {
    return Error(UV_EINVAL);
  }
  return out;
}

bool Url::secure() const noexcept { return scheme == "https" || scheme == "wss"; }

unsigned short Url::EffectivePort() const noexcept {
  if (port != 0) return port;
  return DefaultPort(scheme);
}

std::string Url::Authority() const {
  std::string out = host;
  if (port != 0 && port != DefaultPort(scheme)) {
    out.push_back(':');
    out.append(std::to_string(port));
  }
  return out;
}

std::string Url::Target() const {
  std::string out = path.empty() ? std::string("/") : path;
  if (!query.empty()) {
    out.push_back('?');
    out.append(query);
  }
  return out;
}

std::string Url::Origin() const {
  std::string out = scheme;
  out.append("://");
  out.append(host);
  out.push_back(':');
  out.append(std::to_string(EffectivePort()));
  return out;
}

std::string Url::ToString() const {
  std::string out = scheme;
  out.append("://");
  if (!userinfo.empty()) {
    out.append(userinfo);
    out.push_back('@');
  }
  out.append(host);
  if (port != 0 && port != DefaultPort(scheme)) {
    out.push_back(':');
    out.append(std::to_string(port));
  }
  out.append(path.empty() ? "/" : path);
  if (!query.empty()) {
    out.push_back('?');
    out.append(query);
  }
  if (!fragment.empty()) {
    out.push_back('#');
    out.append(fragment);
  }
  return out;
}

}  // namespace uvpp
