// uvpp - UPnP IGD discovery codecs (SSDP + description XML).
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/nat_upnp.h>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

#include <algorithm>
#include <cctype>

namespace uvpp::nat {
namespace {

std::string Trim(std::string_view text) {
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string(text.substr(begin, end - begin));
}

std::string Lower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(text[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

bool ContainsIgnoreCase(std::string_view text, std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  const std::string lower_text = Lower(text);
  const std::string lower_needle = Lower(needle);
  return lower_text.find(lower_needle) != std::string::npos;
}

std::string LocalName(std::string_view tag) {
  const std::size_t colon = tag.rfind(':');
  return std::string(colon == std::string_view::npos ? tag : tag.substr(colon + 1));
}

std::string XmlUnescape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] != '&') {
      out.push_back(text[i++]);
      continue;
    }
    const std::size_t semi = text.find(';', i + 1);
    if (semi == std::string_view::npos) {
      out.push_back(text[i++]);
      continue;
    }
    const std::string_view entity = text.substr(i + 1, semi - i - 1);
    if (entity == "amp") {
      out.push_back('&');
    } else if (entity == "lt") {
      out.push_back('<');
    } else if (entity == "gt") {
      out.push_back('>');
    } else if (entity == "quot") {
      out.push_back('"');
    } else if (entity == "apos") {
      out.push_back('\'');
    } else {
      out.append(text.substr(i, semi - i + 1));
    }
    i = semi + 1;
  }
  return out;
}

int WanServiceRank(std::string_view service_type) noexcept {
  const std::string lower = Lower(service_type);
  if (lower == "urn:schemas-upnp-org:service:wanipconnection:2") {
    return 3;
  }
  if (lower == "urn:schemas-upnp-org:service:wanipconnection:1") {
    return 2;
  }
  if (lower == "urn:schemas-upnp-org:service:wanpppconnection:1") {
    return 1;
  }
  return 0;
}

}  // namespace

std::string SsdpBuildMSearch(std::string_view search_target, int mx_seconds) {
  if (mx_seconds < 1) {
    mx_seconds = 1;
  }
  if (mx_seconds > 5) {
    mx_seconds = 5;
  }
  std::string out;
  out.reserve(180);
  out += "M-SEARCH * HTTP/1.1\r\n";
  out += "HOST: ";
  out += kSsdpMulticastIpv4;
  out += ":";
  out += std::to_string(kSsdpPort);
  out += "\r\n";
  out += "MAN: \"ssdp:discover\"\r\n";
  out += "MX: ";
  out += std::to_string(mx_seconds);
  out += "\r\nST: ";
  out += search_target;
  out += "\r\n\r\n";
  return out;
}

Result<ssdp_response> ParseSsdpResponse(std::string_view payload) {
  if (payload.empty() || payload.size() > 8192) {
    return Error(UV_EPROTO);
  }
  std::size_t line_end = payload.find('\n');
  if (line_end == std::string_view::npos) {
    return Error(UV_EPROTO);
  }
  std::string status_line = Trim(payload.substr(0, line_end));
  if (!StartsWithIgnoreCase(status_line, "HTTP/1.")) {
    return Error(UV_EPROTO);
  }
  const std::size_t space = status_line.find(' ');
  if (space == std::string::npos) {
    return Error(UV_EPROTO);
  }
  const std::string_view rest = std::string_view(status_line).substr(space + 1);
  if (rest.size() < 3 || std::isdigit(static_cast<unsigned char>(rest[0])) == 0 ||
      std::isdigit(static_cast<unsigned char>(rest[1])) == 0 ||
      std::isdigit(static_cast<unsigned char>(rest[2])) == 0) {
    return Error(UV_EPROTO);
  }
  ssdp_response response;
  response.status_code = (rest[0] - '0') * 100 + (rest[1] - '0') * 10 + (rest[2] - '0');

  std::size_t pos = line_end + 1;
  bool saw_blank = false;
  while (pos <= payload.size()) {
    const std::size_t next = payload.find('\n', pos);
    const std::size_t end = next == std::string_view::npos ? payload.size() : next;
    std::string line = Trim(payload.substr(pos, end - pos));
    if (line.empty()) {
      saw_blank = true;
      break;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) {
      return Error(UV_EPROTO);
    }
    const std::string key = Lower(Trim(std::string_view(line).substr(0, colon)));
    const std::string value = Trim(std::string_view(line).substr(colon + 1));
    if (key == "location" && response.location.empty()) {
      response.location = value;
    } else if (key == "st" && response.st.empty()) {
      response.st = value;
    } else if (key == "usn" && response.usn.empty()) {
      response.usn = value;
    } else if (key == "cache-control" && response.cache_control.empty()) {
      response.cache_control = value;
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos = next + 1;
  }
  (void)saw_blank;
  response.valid = response.status_code == 200 && !response.location.empty();
  return response;
}

Result<upnp_description> ParseUpnpDescription(std::string_view xml, upnp_parse_limits limits) {
  if (xml.empty() || xml.size() > limits.max_bytes) {
    return Error(UV_EINVAL);
  }
  if (ContainsIgnoreCase(xml, "<!doctype") || ContainsIgnoreCase(xml, "<!entity")) {
    return Error(UV_EPROTO);
  }
  upnp_description desc;
  struct StackEntry {
    std::string name;
    std::string text;
  };
  std::vector<StackEntry> stack;
  upnp_service current_service;
  bool in_service = false;
  std::size_t elements = 0;
  std::size_t pos = 0;

  auto assign_text = [&](const std::string& name, const std::string& raw) {
    const std::string text = XmlUnescape(Trim(raw));
    if (text.empty()) {
      return;
    }
    if (in_service) {
      if (name == "serviceType") {
        current_service.service_type = text;
      } else if (name == "serviceId") {
        current_service.service_id = text;
      } else if (name == "controlURL") {
        current_service.control_url = text;
      } else if (name == "eventSubURL") {
        current_service.event_sub_url = text;
      } else if (name == "SCPDURL") {
        current_service.scpd_url = text;
      }
      return;
    }
    if (name == "deviceType" && desc.device_type.empty()) {
      desc.device_type = text;
    } else if (name == "friendlyName" && desc.friendly_name.empty()) {
      desc.friendly_name = text;
    } else if (name == "modelName" && desc.model_name.empty()) {
      desc.model_name = text;
    }
  };

  while (pos < xml.size()) {
    const std::size_t lt = xml.find('<', pos);
    if (lt == std::string_view::npos) {
      break;
    }
    if (lt > pos && !stack.empty()) {
      stack.back().text.append(xml.substr(pos, lt - pos));
      if (stack.back().text.size() > 4096) {
        return Error(UV_EPROTO);
      }
    }
    if (xml.compare(lt, 4, "<!--") == 0) {
      const std::size_t end = xml.find("-->", lt + 4);
      if (end == std::string_view::npos) {
        return Error(UV_EPROTO);
      }
      pos = end + 3;
      continue;
    }
    if (xml.compare(lt, 2, "<?") == 0) {
      const std::size_t end = xml.find("?>", lt + 2);
      if (end == std::string_view::npos) {
        return Error(UV_EPROTO);
      }
      pos = end + 2;
      continue;
    }
    if (xml.compare(lt, 2, "<!") == 0) {
      return Error(UV_EPROTO);
    }
    const std::size_t gt = xml.find('>', lt + 1);
    if (gt == std::string_view::npos) {
      return Error(UV_EPROTO);
    }
    std::string inside = Trim(xml.substr(lt + 1, gt - lt - 1));
    pos = gt + 1;
    if (inside.empty()) {
      return Error(UV_EPROTO);
    }
    if (inside[0] == '/') {
      const std::string close_name = LocalName(Trim(std::string_view(inside).substr(1)));
      if (stack.empty() || stack.back().name != close_name) {
        return Error(UV_EPROTO);
      }
      const std::string text = std::move(stack.back().text);
      stack.pop_back();
      assign_text(close_name, text);
      if (close_name == "service") {
        if (in_service && (!current_service.service_type.empty() ||
                           !current_service.control_url.empty())) {
          desc.services.push_back(current_service);
        }
        current_service = upnp_service{};
        in_service = false;
      }
      continue;
    }
    bool self_closing = false;
    if (!inside.empty() && inside.back() == '/') {
      self_closing = true;
      inside.pop_back();
      inside = Trim(inside);
    }
    std::size_t name_end = 0;
    while (name_end < inside.size() &&
           std::isspace(static_cast<unsigned char>(inside[name_end])) == 0) {
      ++name_end;
    }
    if (name_end == 0) {
      return Error(UV_EPROTO);
    }
    const std::string name = LocalName(std::string_view(inside).substr(0, name_end));
    if (name.empty()) {
      return Error(UV_EPROTO);
    }
    ++elements;
    if (elements > limits.max_elements || stack.size() >= limits.max_depth) {
      return Error(UV_EPROTO);
    }
    if (name == "service" && !self_closing) {
      in_service = true;
      current_service = upnp_service{};
    }
    if (!self_closing) {
      stack.push_back(StackEntry{name, {}});
    } else if (name == "service") {
      current_service = upnp_service{};
      in_service = false;
    }
  }
  if (!stack.empty()) {
    return Error(UV_EPROTO);
  }
  return desc;
}

bool IsWanConnectionServiceType(std::string_view service_type) noexcept {
  return WanServiceRank(service_type) > 0;
}

const upnp_service* SelectWanConnectionService(const upnp_description& desc) noexcept {
  const upnp_service* best = nullptr;
  int best_rank = 0;
  for (const auto& service : desc.services) {
    const int rank = WanServiceRank(service.service_type);
    if (rank > best_rank && !service.control_url.empty()) {
      best_rank = rank;
      best = &service;
    }
  }
  return best;
}

Result<Url> ResolveUpnpControlUrl(std::string_view location, std::string_view control_url) {
  auto base = Url::Parse(location);
  if (!base) {
    return Error(base.error());
  }
  auto resolved = (*base).Resolve(control_url);
  if (!resolved) {
    return Error(resolved.error());
  }
  if ((*resolved).scheme != "http") {
    return Error(UV_ENOTSUP);
  }
  if (Lower((*resolved).host) != Lower((*base).host)) {
    return Error(UV_EACCES);
  }
  return *resolved;
}

}  // namespace uvpp::nat
