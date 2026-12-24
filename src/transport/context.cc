// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/context.h>

#include <string>

namespace uvpp {
namespace transport {
namespace {

std::string SanitizeLabelValue(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char ch : value) {
    if (ch == ',' || ch == '=' || ch == '\n' || ch == '\r' || ch == ' ' || ch == '\t') {
      out.push_back('_');
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

}  // namespace

const char* RoleName(ConnectionRole role) noexcept {
  switch (role) {
    case ConnectionRole::kDialed: return "dialed";
    case ConnectionRole::kAccepted: return "accepted";
    case ConnectionRole::kP2p: return "p2p";
  }
  return "unknown";
}

const char* TagName(ConnectionTag tag) noexcept {
  switch (tag) {
    case ConnectionTag::kUnknown: return "unknown";
    case ConnectionTag::kClient: return "client";
    case ConnectionTag::kP2pPeer: return "p2p_peer";
    case ConnectionTag::kServerToServer: return "server_to_server";
  }
  return "unknown";
}

const char* PriorityName(TrafficPriority priority) noexcept {
  switch (priority) {
    case TrafficPriority::kBackground: return "background";
    case TrafficPriority::kLow: return "low";
    case TrafficPriority::kNormal: return "normal";
    case TrafficPriority::kHigh: return "high";
    case TrafficPriority::kSignaling: return "signaling";
  }
  return "normal";
}

ConnectionTag ParseConnectionTag(std::string_view text) noexcept {
  if (text == "client") return ConnectionTag::kClient;
  if (text == "p2p_peer" || text == "p2p-peer" || text == "p2p") {
    return ConnectionTag::kP2pPeer;
  }
  if (text == "server_to_server" || text == "server-to-server" || text == "s2s") {
    return ConnectionTag::kServerToServer;
  }
  return ConnectionTag::kUnknown;
}

std::string ConnectionContext::Labels(bool include_tenant) const {
  std::string labels = "tag=";
  labels += TagName(tag);
  labels += ",transport=";
  labels += KindName(transport);
  labels += ",priority=";
  labels += PriorityName(priority);
  if (include_tenant && !tenant.empty()) {
    labels += ",tenant=";
    labels += SanitizeLabelValue(tenant);
  }
  return labels;
}

}  // namespace transport
}  // namespace uvpp
