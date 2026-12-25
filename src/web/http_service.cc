// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_service.h>

#include <utility>

namespace uvpp {

namespace http {

namespace {

std::string NormalizeRoutePath(std::string path, bool* prefix) {
  *prefix = !path.empty() && path.back() == '*';
  if (*prefix) path.pop_back();
  if (path.empty() || path.front() != '/') path.insert(path.begin(), '/');
  if (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

bool Matches(const std::string& route_path, bool prefix, std::string_view path) {
  if (!prefix) return path == route_path;
  return path.size() >= route_path.size() && path.compare(0, route_path.size(), route_path) == 0;
}

}  // namespace

Service::~Service() = default;

void Service::On(Method method, std::string path, Handler handler) {
  Route route;
  route.method = method;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  routes_.push_back(std::move(route));
}

void Service::OnGet(std::string path, Handler handler) {
  On(Method::kGet, std::move(path), std::move(handler));
}

void Service::OnHead(std::string path, Handler handler) {
  On(Method::kHead, std::move(path), std::move(handler));
}

void Service::OnPost(std::string path, Handler handler) {
  On(Method::kPost, std::move(path), std::move(handler));
}

void Service::OnPut(std::string path, Handler handler) {
  On(Method::kPut, std::move(path), std::move(handler));
}

void Service::OnDel(std::string path, Handler handler) {
  On(Method::kDelete, std::move(path), std::move(handler));
}

void Service::OnAny(std::string path, Handler handler) {
  Route route;
  route.any_method = true;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  routes_.push_back(std::move(route));
}

void Service::OnWebSocket(std::string path, UpgradeHandler handler) {
  UpgradeRoute route;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  upgrades_.push_back(std::move(route));
}

Service::Match Service::Resolve(Method method, std::string_view path) const {
  Match match;
  for (const Route& route : routes_) {
    if (!Matches(route.path, route.prefix, path)) continue;
    match.path_known = true;
    if (!route.any_method && route.method != method) continue;
    match.handler = &route.handler;
    return match;
  }
  if (match.path_known) {
    // The path is routed, the method is not: `HEAD` falls back to `GET` (the
    // caller suppresses the body), and only then is this a 405.
    if (method == Method::kHead) {
      for (const Route& route : routes_) {
        if (!Matches(route.path, route.prefix, path)) continue;
        if (route.any_method || route.method == Method::kGet) {
          match.handler = &route.handler;
          return match;
        }
      }
    }
    match.allow = AllowHeader(path);
  }
  return match;
}

Service::Match Service::ResolveUpgrade(std::string_view path) const {
  Match match;
  for (const UpgradeRoute& route : upgrades_) {
    if (!Matches(route.path, route.prefix, path)) continue;
    match.path_known = true;
    match.upgrade = &route.handler;
    return match;
  }
  return match;
}

std::string Service::AllowHeader(std::string_view path) const {
  std::string allow;
  auto add = [&allow](const char* text) {
    if (allow.find(text) != std::string::npos) return;
    if (!allow.empty()) allow.append(", ");
    allow.append(text);
  };
  for (const Route& route : routes_) {
    if (!Matches(route.path, route.prefix, path)) continue;
    if (route.any_method) {
      for (Method method : {Method::kGet, Method::kHead, Method::kPost, Method::kPut,
                            Method::kDelete, Method::kOptions, Method::kPatch}) {
        add(MethodText(method));
      }
    } else {
      add(MethodText(route.method));
    }
  }
  return allow;
}

}  // namespace http

}  // namespace uvpp
