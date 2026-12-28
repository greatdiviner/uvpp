// uvpp - UPnP IGD discovery codecs (SSDP + description XML).
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/nat_upnp.h>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/task.h>

#include "nat_http.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <optional>
#include <string>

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

std::string SsdpBuildMSearch(std::string_view search_target, int mx_seconds,
                             std::string_view host_header) {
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
  if (host_header.empty()) {
    out += kSsdpMulticastIpv4;
    out += ":";
    out += std::to_string(kSsdpPort);
  } else {
    out += host_header;
  }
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

// --- SOAP codec + IGD client -------------------------------------------------

namespace {

std::string Upper(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool ContainsIgnoreCaseLocal(std::string_view text, std::string_view needle) {
  return Lower(text).find(Lower(needle)) != std::string::npos;
}

std::string XmlEscape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char ch : text) {
    switch (ch) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

std::string XmlUnescapeText(std::string_view text) {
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

std::string LocalTagName(std::string_view raw) {
  const std::size_t colon = raw.rfind(':');
  return std::string(colon == std::string_view::npos ? raw : raw.substr(colon + 1));
}

/// Extract the first element whose local name is |local_name| (namespace prefix
/// ignored).  Returns nullopt when absent; an empty string for a self-closing tag.
std::optional<std::string> ExtractElement(std::string_view xml, std::string_view local_name) {
  std::size_t pos = 0;
  while (pos < xml.size()) {
    const std::size_t lt = xml.find('<', pos);
    if (lt == std::string_view::npos) {
      return std::nullopt;
    }
    std::size_t p = lt + 1;
    if (p >= xml.size()) {
      return std::nullopt;
    }
    if (xml[p] == '?') {
      const std::size_t end = xml.find("?>", p);
      if (end == std::string_view::npos) {
        return std::nullopt;
      }
      pos = end + 2;
      continue;
    }
    if (xml[p] == '!') {
      if (xml.compare(p, 3, "!--") == 0) {
        const std::size_t end = xml.find("-->", p + 3);
        if (end == std::string_view::npos) {
          return std::nullopt;
        }
        pos = end + 3;
        continue;
      }
      return std::nullopt;
    }
    bool closing = false;
    if (xml[p] == '/') {
      closing = true;
      ++p;
    }
    const std::size_t name_start = p;
    while (p < xml.size() &&
           std::isspace(static_cast<unsigned char>(xml[p])) == 0 && xml[p] != '/' &&
           xml[p] != '>') {
      ++p;
    }
    if (p == name_start) {
      return std::nullopt;
    }
    const std::string tag = LocalTagName(xml.substr(name_start, p - name_start));
    const std::size_t gt = xml.find('>', p);
    if (gt == std::string_view::npos) {
      return std::nullopt;
    }
    if (tag != local_name) {
      pos = gt + 1;
      continue;
    }
    if (closing) {
      pos = gt + 1;
      continue;
    }
    if (gt > p && xml[gt - 1] == '/') {
      return std::string();
    }
    std::size_t scan = gt + 1;
    while (scan < xml.size()) {
      const std::size_t close = xml.find("</", scan);
      if (close == std::string_view::npos) {
        return std::nullopt;
      }
      std::size_t cp = close + 2;
      const std::size_t cs = cp;
      while (cp < xml.size() &&
             std::isspace(static_cast<unsigned char>(xml[cp])) == 0 && xml[cp] != '>') {
        ++cp;
      }
      const std::string close_name = LocalTagName(xml.substr(cs, cp - cs));
      const std::size_t close_gt = xml.find('>', cp);
      if (close_gt == std::string_view::npos) {
        return std::nullopt;
      }
      if (close_name == local_name) {
        return XmlUnescapeText(Trim(xml.substr(gt + 1, close - (gt + 1))));
      }
      scan = close_gt + 1;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

template <typename Int>
bool ParseUnsigned(std::string_view text, Int* out) {
  if (text.empty()) {
    return false;
  }
  Int value = 0;
  const auto* first = text.data();
  const auto* last = text.data() + text.size();
  const auto parsed = std::from_chars(first, last, value);
  if (parsed.ec != std::errc() || parsed.ptr != last) {
    return false;
  }
  *out = value;
  return true;
}

bool ParseProtocolText(std::string_view text, Protocol* out) {
  const std::string upper = Upper(text);
  if (upper == "TCP") {
    *out = Protocol::kTcp;
    return true;
  }
  if (upper == "UDP") {
    *out = Protocol::kUdp;
    return true;
  }
  return false;
}

const char* ProtocolText(Protocol protocol) noexcept {
  return protocol == Protocol::kTcp ? "TCP" : "UDP";
}

}  // namespace

bool IsWanIpv6FirewallServiceType(std::string_view service_type) noexcept {
  return ContainsIgnoreCaseLocal(service_type,
                                 "urn:schemas-upnp-org:service:wanipv6firewallcontrol:");
}

const upnp_service* SelectWanIpv6FirewallService(const upnp_description& desc) noexcept {
  for (const auto& service : desc.services) {
    if (!service.control_url.empty() &&
        IsWanIpv6FirewallServiceType(service.service_type)) {
      return &service;
    }
  }
  return nullptr;
}


const char* UpnpErrorName(std::uint16_t code) noexcept {
  switch (code) {
    case 401:
      return "InvalidAction";
    case 402:
      return "InvalidArgs";
    case 501:
      return "ActionFailed";
    case 714:
      return "NoSuchEntryInArray";
    case 718:
      return "ConflictInMappingEntry";
    case 725:
      return "OnlyPermanentLeasesSupported";
    case 726:
      return "RemoteHostOnlySupportsWildcard";
    case 728:
      return "NoPortMapsAvailable";
    case 729:
      return "ConflictWithOtherMechanisms";
    case 732:
      return "WildCardNotPermittedInSrcIP";
    case 733:
      return "ConflictInMappingEntry";
    case 701:
      return "PinholeSpaceExhausted";
    case 702:
      return "FirewallDisabled";
    case 703:
      return "InboundPinholeNotAllowed";
    case 704:
      return "NoSuchEntry";
    case 705:
      return "ProtocolNotSupported";
    case 706:
      return "InternalPortWildcardingNotAllowed";
    case 707:
      return "ProtocolWildcardingNotAllowed";
    case 708:
      return "WildcardNotPermittedInSrcAddr";
    default:
      return "Unknown";
  }
}

int MapUpnpError(std::uint16_t code) noexcept {
  switch (code) {
    case 0:
      return 0;
    case 401:
      return UV_ENOSYS;
    case 402:
    case 726:
    case 732:
      return UV_EINVAL;
    case 714:
      return UV_ENOENT;
    case 718:
    case 728:
    case 729:
    case 733:
      return UV_EADDRINUSE;
    case 725:
      return UV_ENOTSUP;
    // IPv6 防火墙控制（IGDv2 §5.A.2）：租约表满 / 防火墙被关 / 策略不许打洞都
    // 属于"这台设备现在没法给针孔"，用 UV_ENOSPC/UV_EACCES/UV_EPERM 区分开，
    // 便于上层决定是换设备还是提示用户去关防火墙。
    case 701:
      return UV_ENOSPC;
    case 702:
      return UV_EACCES;
    case 703:
      return UV_EPERM;
    case 704:
      return UV_ENOENT;
    case 705:
    case 706:
    case 707:
    case 708:
      return UV_EINVAL;
    case 501:
    default:
      return UV_EIO;
  }
}

std::string UpnpSoapActionValue(std::string_view service_type, std::string_view action) {
  std::string out;
  out.reserve(service_type.size() + 1 + action.size());
  out += service_type;
  out += "#";
  out += action;
  return out;
}

std::string UpnpBuildSoapEnvelope(std::string_view service_type, std::string_view action,
                                  std::string_view args_xml) {
  std::string out;
  out.reserve(256 + args_xml.size());
  out += "<?xml version=\"1.0\"?>\r\n";
  out += "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">";
  out += "<s:Body><u:";
  out += action;
  out += " xmlns:u=\"";
  out += service_type;
  out += "\">";
  out += args_xml;
  out += "</u:";
  out += action;
  out += "></s:Body></s:Envelope>";
  return out;
}

std::string UpnpBuildAddPortMappingArgs(const upnp_port_mapping_request& request) {
  std::string out;
  out += "<NewRemoteHost>";
  out += XmlEscape(request.remote_host);
  out += "</NewRemoteHost><NewExternalPort>";
  out += std::to_string(request.external_port);
  out += "</NewExternalPort><NewProtocol>";
  out += ProtocolText(request.protocol);
  out += "</NewProtocol><NewInternalPort>";
  out += std::to_string(request.internal_port);
  out += "</NewInternalPort><NewInternalClient>";
  out += XmlEscape(request.internal_client);
  out += "</NewInternalClient><NewEnabled>";
  out += request.enabled ? "1" : "0";
  out += "</NewEnabled><NewPortMappingDescription>";
  out += XmlEscape(request.description);
  out += "</NewPortMappingDescription><NewLeaseDuration>";
  out += std::to_string(request.lease_seconds);
  out += "</NewLeaseDuration>";
  return out;
}

std::string UpnpBuildDeletePortMappingArgs(Protocol protocol, std::uint16_t external_port,
                                           std::string_view remote_host) {
  std::string out;
  out += "<NewRemoteHost>";
  out += XmlEscape(remote_host);
  out += "</NewRemoteHost><NewExternalPort>";
  out += std::to_string(external_port);
  out += "</NewExternalPort><NewProtocol>";
  out += ProtocolText(protocol);
  out += "</NewProtocol>";
  return out;
}

std::string UpnpBuildGetSpecificPortMappingArgs(Protocol protocol, std::uint16_t external_port,
                                                std::string_view remote_host) {
  return UpnpBuildDeletePortMappingArgs(protocol, external_port, remote_host);
}

std::string UpnpBuildGetGenericPortMappingArgs(std::uint32_t index) {
  std::string out = "<NewPortMappingIndex>";
  out += std::to_string(index);
  out += "</NewPortMappingIndex>";
  return out;
}

std::string UpnpBuildAddPinholeArgs(const upnp_pinhole_request& request) {
  // Field order matters: some IGDv2 stacks match by position rather than name.
  std::string out;
  out += "<NewRemoteHost>";
  out += XmlEscape(request.remote_host);
  out += "</NewRemoteHost><NewRemotePort>";
  out += std::to_string(request.remote_port);
  out += "</NewRemotePort><NewInternalClient>";
  out += XmlEscape(request.internal_client);
  out += "</NewInternalClient><NewInternalPort>";
  out += std::to_string(request.internal_port);
  out += "</NewInternalPort><NewProtocol>";
  out += ProtocolText(request.protocol);
  out += "</NewProtocol><NewLeaseTime>";
  out += std::to_string(request.lease_seconds);
  out += "</NewLeaseTime>";
  return out;
}

std::string UpnpBuildUpdatePinholeArgs(std::uint16_t unique_id, std::uint32_t lease_seconds) {
  std::string out = "<NewUniqueID>";
  out += std::to_string(unique_id);
  out += "</NewUniqueID><NewLeaseTime>";
  out += std::to_string(lease_seconds);
  out += "</NewLeaseTime>";
  return out;
}

std::string UpnpBuildDeletePinholeArgs(std::uint16_t unique_id) {
  std::string out = "<NewUniqueID>";
  out += std::to_string(unique_id);
  out += "</NewUniqueID>";
  return out;
}

std::string UpnpBuildGetPinholePacketsArgs(std::uint16_t unique_id) {
  return UpnpBuildDeletePinholeArgs(unique_id);
}

std::string UpnpBuildCheckPinholeWorkingArgs(std::uint16_t unique_id) {
  return UpnpBuildDeletePinholeArgs(unique_id);
}

Result<upnp_firewall_status> ParseUpnpFirewallStatus(std::string_view response_xml) {
  // The IGDv2 spec names the out arguments with the `New` prefix
  // (`NewFirewallEnabled` / `NewInboundPinholeAllowed`); a few stacks drop it for
  // these two, so accept both spellings.
  auto enabled = ExtractElement(response_xml, "NewFirewallEnabled");
  if (!enabled.has_value()) {
    enabled = ExtractElement(response_xml, "FirewallEnabled");
  }
  auto pinhole = ExtractElement(response_xml, "NewInboundPinholeAllowed");
  if (!pinhole.has_value()) {
    pinhole = ExtractElement(response_xml, "InboundPinholeAllowed");
  }
  if (!enabled.has_value() && !pinhole.has_value()) {
    return Error(UV_EPROTO);
  }
  auto parse_bool = [](const std::string& text) -> std::optional<bool> {
    const std::string lower = Lower(Trim(text));
    if (lower == "1" || lower == "true" || lower == "yes") {
      return true;
    }
    if (lower == "0" || lower == "false" || lower == "no") {
      return false;
    }
    return std::nullopt;
  };
  upnp_firewall_status status;
  if (enabled.has_value()) {
    auto value = parse_bool(*enabled);
    if (!value.has_value()) {
      return Error(UV_EPROTO);
    }
    status.firewall_enabled = *value;
  }
  if (pinhole.has_value()) {
    auto value = parse_bool(*pinhole);
    if (!value.has_value()) {
      return Error(UV_EPROTO);
    }
    status.inbound_pinhole_allowed = *value;
  }
  return status;
}

Result<std::uint16_t> ParseUpnpAddPinholeResponse(std::string_view response_xml) {
  auto text = ExtractElement(response_xml, "NewUniqueID");
  if (!text.has_value() || text->empty()) {
    return Error(UV_EPROTO);
  }
  std::uint16_t id = 0;
  if (!ParseUnsigned(*text, &id)) {
    return Error(UV_EPROTO);
  }
  return id;
}

Result<std::uint32_t> ParseUpnpPinholePackets(std::string_view response_xml) {
  auto text = ExtractElement(response_xml, "NewPinholePackets");
  if (!text.has_value() || text->empty()) {
    return Error(UV_EPROTO);
  }
  std::uint32_t packets = 0;
  if (!ParseUnsigned(*text, &packets)) {
    return Error(UV_EPROTO);
  }
  return packets;
}

Result<bool> ParseUpnpPinholeWorking(std::string_view response_xml) {
  auto text = ExtractElement(response_xml, "NewIsWorking");
  if (!text.has_value()) {
    return Error(UV_EPROTO);
  }
  const std::string lower = Lower(Trim(*text));
  if (lower == "1" || lower == "true") {
    return true;
  }
  if (lower == "0" || lower == "false") {
    return false;
  }
  return Error(UV_EPROTO);
}

upnp_soap_fault ParseUpnpSoapFault(std::string_view response_xml) {
  upnp_soap_fault fault;
  const auto code_text = ExtractElement(response_xml, "errorCode");
  if (!code_text.has_value()) {
    return fault;
  }
  std::uint16_t code = 0;
  if (!ParseUnsigned(*code_text, &code)) {
    fault.error = UV_EPROTO;
    return fault;
  }
  fault.upnp_code = code;
  if (auto desc = ExtractElement(response_xml, "errorDescription"); desc.has_value()) {
    fault.description = *desc;
  }
  fault.error = MapUpnpError(code);
  if (fault.error == 0) {
    fault.error = UV_EPROTO;
  }
  return fault;
}

Result<Endpoint> ParseUpnpExternalIpResponse(std::string_view response_xml) {
  const auto text = ExtractElement(response_xml, "NewExternalIPAddress");
  if (!text.has_value() || text->empty()) {
    return Error(UV_EPROTO);
  }
  Endpoint endpoint;
  if (Endpoint::ParseIpv4(text->c_str(), 0, &endpoint) == 0) {
    return endpoint;
  }
  if (Endpoint::ParseIpv6(text->c_str(), 0, &endpoint) == 0) {
    return endpoint;
  }
  return Error(UV_EPROTO);
}

Result<upnp_mapping_entry> ParseUpnpMappingEntryResponse(std::string_view response_xml) {
  upnp_mapping_entry entry;
  if (auto remote = ExtractElement(response_xml, "NewRemoteHost"); remote.has_value()) {
    entry.remote_host = *remote;
  }
  std::uint16_t port = 0;
  if (auto text = ExtractElement(response_xml, "NewProtocol"); text.has_value() && !text->empty()) {
    if (!ParseProtocolText(*text, &entry.protocol)) {
      return Error(UV_EPROTO);
    }
  }
  if (auto text = ExtractElement(response_xml, "NewExternalPort"); text.has_value() && !text->empty()) {
    if (!ParseUnsigned(*text, &port)) {
      return Error(UV_EPROTO);
    }
    entry.external_port = port;
  }
  bool have_internal = false;
  if (auto text = ExtractElement(response_xml, "NewInternalPort"); text.has_value() && !text->empty()) {
    if (!ParseUnsigned(*text, &port)) {
      return Error(UV_EPROTO);
    }
    entry.internal_port = port;
    have_internal = true;
  }
  if (!have_internal) {
    return Error(UV_EPROTO);
  }
  if (auto text = ExtractElement(response_xml, "NewInternalClient"); text.has_value()) {
    entry.internal_client = *text;
  }
  if (auto text = ExtractElement(response_xml, "NewEnabled"); text.has_value() && !text->empty()) {
    entry.enabled = *text == "1" || Lower(*text) == "true";
  }
  if (auto text = ExtractElement(response_xml, "NewPortMappingDescription"); text.has_value()) {
    entry.description = *text;
  }
  if (auto text = ExtractElement(response_xml, "NewLeaseDuration"); text.has_value() && !text->empty()) {
    std::uint32_t lease = 0;
    if (!ParseUnsigned(*text, &lease)) {
      return Error(UV_EPROTO);
    }
    entry.lease_seconds = lease;
  }
  return entry;
}

UpnpIgd::UpnpIgd(Loop* loop, upnp_igd_options options, Url url)
    : loop_(loop), options_(std::move(options)), url_(std::move(url)) {}

UpnpIgd::~UpnpIgd() = default;

Result<std::shared_ptr<UpnpIgd>> UpnpIgd::Create(Loop* loop, upnp_igd_options options) {
  if (loop == nullptr || !options.control_endpoint.valid() || options.control_url.empty() ||
      options.service_type.empty()) {
    return Error(UV_EINVAL);
  }
  if (options.timeout_ms <= 0) {
    options.timeout_ms = 2000;
  }
  const std::string base_text =
      "http://" + options.control_endpoint.ToString() + "/";
  auto base = Url::Parse(base_text);
  if (!base) {
    return Error(base.error());
  }
  auto resolved = (*base).Resolve(options.control_url);
  if (!resolved) {
    return Error(resolved.error());
  }
  if ((*resolved).scheme != "http" || Lower((*resolved).host) != Lower((*base).host) ||
      (*resolved).EffectivePort() != (*base).EffectivePort()) {
    return Error(UV_EACCES);
  }
  return std::shared_ptr<UpnpIgd>(new UpnpIgd(loop, std::move(options), *resolved));
}

Task<Result<std::string>> UpnpIgd::PostSoap(std::string_view action, std::string_view args_xml,
                                            CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  const std::string envelope =
      UpnpBuildSoapEnvelope(options_.service_type, action, args_xml);
  std::string headers;
  headers.reserve(160 + options_.service_type.size());
  headers += "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPACTION: \"";
  headers += UpnpSoapActionValue(options_.service_type, action);
  headers += "\"\r\n";
  Deadline deadline(loop_, std::chrono::milliseconds(options_.timeout_ms), token);
  auto reply = co_await detail::HttpRequest(loop_, url_, "POST", headers, envelope,
                                            options_.max_response_bytes, deadline.Token());
  if (!reply) {
    int error = reply.error();
    if (error == UV_ECANCELED) {
      error = token.cancelled() ? UV_ECANCELED
                               : (deadline.expired() ? UV_ETIMEDOUT : UV_ECANCELED);
    }
    co_return Error(error);
  }
  if (ContainsIgnoreCaseLocal((*reply).body, "<!doctype") ||
      ContainsIgnoreCaseLocal((*reply).body, "<!entity")) {
    co_return Error(UV_EPROTO);
  }
  const upnp_soap_fault fault = ParseUpnpSoapFault((*reply).body);
  if (fault.error != 0) {
    co_return Error(fault.error);
  }
  if ((*reply).status_code != 200) {
    co_return Error(UV_EPROTO);
  }
  co_return (*reply).body;
}

Task<Result<Endpoint>> UpnpIgd::GetExternalIPAddress(CancelToken token) {
  co_return co_await GetExternalIPAddressInternal(token);
}

Task<Result<void>> UpnpIgd::AddPortMapping(const upnp_port_mapping_request& request,
                                           CancelToken token) {
  co_return co_await AddPortMappingInternal(request, token);
}

Task<Result<void>> UpnpIgd::DeletePortMapping(Protocol protocol, std::uint16_t external_port,
                                              std::string remote_host, CancelToken token) {
  if (external_port == 0) {
    co_return Error(UV_EINVAL);
  }
  auto body = co_await PostSoap("DeletePortMapping",
                                UpnpBuildDeletePortMappingArgs(protocol, external_port,
                                                               remote_host),
                                token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return Result<void>{};
}

Task<Result<upnp_mapping_entry>> UpnpIgd::GetSpecificPortMappingEntry(
    Protocol protocol, std::uint16_t external_port, std::string remote_host, CancelToken token) {
  if (external_port == 0) {
    co_return Error(UV_EINVAL);
  }
  auto body = co_await PostSoap("GetSpecificPortMappingEntry",
                                UpnpBuildGetSpecificPortMappingArgs(protocol, external_port,
                                                                     remote_host),
                                token);
  if (!body) {
    co_return Error(body.error());
  }
  auto entry = ParseUpnpMappingEntryResponse(*body);
  if (!entry) {
    co_return Error(entry.error());
  }
  // GetSpecificPortMappingEntry's response does not echo the request keys.
  (*entry).protocol = protocol;
  (*entry).external_port = external_port;
  if ((*entry).remote_host.empty()) {
    (*entry).remote_host = remote_host;
  }
  co_return *entry;
}

Task<Result<upnp_mapping_entry>> UpnpIgd::GetGenericPortMappingEntry(std::uint32_t index,
                                                                    CancelToken token) {
  auto body = co_await PostSoap("GetGenericPortMappingEntry",
                                UpnpBuildGetGenericPortMappingArgs(index), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpMappingEntryResponse(*body);
}

Task<Result<Endpoint>> UpnpIgd::GetExternalIPAddressInternal(CancelToken token) {
  auto body = co_await PostSoap("GetExternalIPAddress", {}, token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpExternalIpResponse(*body);
}

Task<Result<void>> UpnpIgd::AddPortMappingInternal(const upnp_port_mapping_request& request,
                                                   CancelToken token) {
  if (request.external_port == 0 || request.internal_port == 0) {
    co_return Error(UV_EINVAL);
  }
  auto body = co_await PostSoap("AddPortMapping", UpnpBuildAddPortMappingArgs(request), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return Result<void>{};
}

Task<Result<upnp_firewall_status>> UpnpIgd::GetFirewallStatus(CancelToken token) {
  auto body = co_await PostSoap("GetFirewallStatus", {}, token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpFirewallStatus(*body);
}

Task<Result<std::uint16_t>> UpnpIgd::AddPinhole(const upnp_pinhole_request& request,
                                               CancelToken token) {
  // A pinhole needs an internal client; a wildcard internal port is only legal on
  // stacks that advertise it, so treat "no client" as a caller bug up front.
  if (request.internal_client.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (request.internal_port == 0 && !request.remote_host.empty()) {
    // remote host given but no port is legal (any port from that host); nothing to do.
  }
  auto body = co_await PostSoap("AddPinhole", UpnpBuildAddPinholeArgs(request), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpAddPinholeResponse(*body);
}

Task<Result<void>> UpnpIgd::UpdatePinhole(std::uint16_t unique_id, std::uint32_t lease_seconds,
                                         CancelToken token) {
  auto body = co_await PostSoap("UpdatePinhole",
                                UpnpBuildUpdatePinholeArgs(unique_id, lease_seconds), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return Result<void>{};
}

Task<Result<void>> UpnpIgd::DeletePinhole(std::uint16_t unique_id, CancelToken token) {
  auto body = co_await PostSoap("DeletePinhole", UpnpBuildDeletePinholeArgs(unique_id), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return Result<void>{};
}

Task<Result<std::uint32_t>> UpnpIgd::GetPinholePackets(std::uint16_t unique_id,
                                                     CancelToken token) {
  auto body = co_await PostSoap("GetPinholePackets",
                                UpnpBuildGetPinholePacketsArgs(unique_id), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpPinholePackets(*body);
}

Task<Result<bool>> UpnpIgd::CheckPinholeWorking(std::uint16_t unique_id, CancelToken token) {
  auto body = co_await PostSoap("CheckPinholeWorking",
                                UpnpBuildCheckPinholeWorkingArgs(unique_id), token);
  if (!body) {
    co_return Error(body.error());
  }
  co_return ParseUpnpPinholeWorking(*body);
}

}  // namespace uvpp::nat
