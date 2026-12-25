// The service layer of HTTP: routes and handlers, and nothing that owns a socket.
//
// `http::Server` is the server layer (listener, sessions, keep-alive, limits,
// upgrade hand-off, graceful stop). Everything a business would want to unit-test
// without a network - "which handler does this method+path reach", "is this a
// WebSocket path", "what does 405 say" - lives here, so it can be built, shared
// between servers and tested on its own.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>
#include <uvpp/web/http.h>
#include <uvpp/core/task.h>
#include <uvpp/web/websocket.h>

namespace uvpp {

namespace http {

class RequestContext;

/// Routes and handlers. No loop, no listener, no I/O: `Resolve()` is a pure
/// lookup, so the whole routing table can be exercised without a socket.
///
/// First match wins, in registration order. A path ending in `*` is a prefix match
/// (`/api/*` matches `/api/v1/x`), everything else is exact. Query strings are not
/// part of the match.
class UVPP_API Service {
 public:
  using Handler = std::function<Task<void>(RequestContext&)>;
  /// Called after the 101 went out. Return to end the conversation; the server
  /// then sends the close frame (code 1000) and closes the transport.
  using UpgradeHandler = std::function<Task<void>(RequestContext&, std::shared_ptr<ws::Connection>)>;

  /// What a lookup found. All pointers are owned by the service and stay valid as
  /// long as the service does (routes are append-only).
  struct Match {
    /// The handler to call, or null when nothing matched.
    const Handler* handler = nullptr;
    /// Set when the path is a WebSocket upgrade route.
    const UpgradeHandler* upgrade = nullptr;
    /// The path exists but not for this method: answer 405 with this `Allow`.
    std::string allow;
    bool path_known = false;

    explicit operator bool() const noexcept { return handler != nullptr || upgrade != nullptr; }
    /// 405 rather than 404 when the path is known but the method is not.
    bool method_not_allowed() const noexcept { return !*this && path_known; }
  };

  Service() = default;
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;
  ~Service();

  // --- registration ----------------------------------------------------------

  void On(Method method, std::string path, Handler handler);
  void OnGet(std::string path, Handler handler);
  void OnHead(std::string path, Handler handler);
  void OnPost(std::string path, Handler handler);
  void OnPut(std::string path, Handler handler);
  void OnDel(std::string path, Handler handler);
  void OnAny(std::string path, Handler handler);
  void OnWebSocket(std::string path, UpgradeHandler handler);

  // --- lookup ----------------------------------------------------------------

  /// Exact-or-prefix, first match wins. `HEAD` matches a `GET` route when no
  /// `HEAD` route exists (the caller suppresses the body).
  Match Resolve(Method method, std::string_view path) const;
  /// The upgrade route for |path|, if any.
  Match ResolveUpgrade(std::string_view path) const;

  /// `Allow` for a 405: every method registered on a path that |path| matches.
  std::string AllowHeader(std::string_view path) const;

  std::size_t route_count() const noexcept { return routes_.size(); }
  std::size_t upgrade_count() const noexcept { return upgrades_.size(); }
  bool empty() const noexcept { return routes_.empty() && upgrades_.empty(); }

 private:
  struct Route {
    Method method = Method::kGet;
    bool any_method = false;
    std::string path;
    bool prefix = false;
    Handler handler;
  };

  struct UpgradeRoute {
    std::string path;
    bool prefix = false;
    UpgradeHandler handler;
  };

  std::vector<Route> routes_;
  std::vector<UpgradeRoute> upgrades_;
};

}  // namespace http

}  // namespace uvpp
