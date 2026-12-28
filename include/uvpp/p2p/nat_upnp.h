// uvpp - UPnP IGD discovery codecs: SSDP M-SEARCH / response parsing and
// description XML parsing.  Pure, synchronous, no network and no exceptions.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/platform/url.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp::nat {

inline constexpr std::string_view kSsdpMulticastIpv4 = "239.255.255.250";
inline constexpr std::uint16_t kSsdpPort = 1900;
inline constexpr std::string_view kUpnpIgdSearchTarget =
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1";

/// Build an SSDP M-SEARCH datagram.  The HOST header is always the standard
/// IPv4 multicast address/port; a caller probing a unicast test endpoint still
/// sends the same M-SEARCH payload.
UVPP_API std::string SsdpBuildMSearch(std::string_view search_target = kUpnpIgdSearchTarget,
                                      int mx_seconds = 1);

struct ssdp_response {
  int status_code = 0;
  std::string location;
  std::string st;
  std::string usn;
  std::string cache_control;
  bool valid = false;  ///< status 200 and a non-empty LOCATION
};

/// Parse an SSDP response (`HTTP/1.1 200 OK` + headers).  Returns UV_EPROTO for
/// a malformed status line/oversized payload; a non-200 or LOCATION-less reply
/// is returned with `valid == false` so callers can count it.
UVPP_API Result<ssdp_response> ParseSsdpResponse(std::string_view payload);

struct upnp_service {
  std::string service_type;
  std::string service_id;
  std::string control_url;
  std::string event_sub_url;
  std::string scpd_url;
};

struct upnp_description {
  std::string device_type;
  std::string friendly_name;
  std::string model_name;
  std::vector<upnp_service> services;
};

struct upnp_parse_limits {
  std::size_t max_bytes = 64 * 1024;
  std::size_t max_elements = 256;
  std::size_t max_depth = 32;
};

/// Parse an UPnP device description XML.  Rejects DOCTYPE/ENTITY declarations,
/// oversized input, excessive nesting/element counts and unbalanced tags.
UVPP_API Result<upnp_description> ParseUpnpDescription(
    std::string_view xml, upnp_parse_limits limits = {});

/// True for `urn:schemas-upnp-org:service:WANIPConnection:*` and
/// `WANPPPConnection:*` service types.
UVPP_API bool IsWanConnectionServiceType(std::string_view service_type) noexcept;

/// Pick the preferred WAN connection service: WANIPConnection:2 >
/// WANIPConnection:1 > WANPPPConnection:1.  Returns nullptr when absent.
UVPP_API const upnp_service* SelectWanConnectionService(const upnp_description& desc) noexcept;

/// Resolve a service `controlURL` against the description's LOCATION.  Only
/// plain HTTP is accepted here; the resolved URL must keep the same host as
/// LOCATION (no cross-host SSRF).
UVPP_API Result<Url> ResolveUpnpControlUrl(std::string_view location,
                                           std::string_view control_url);

}  // namespace uvpp::nat
