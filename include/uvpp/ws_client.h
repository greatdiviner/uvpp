// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/cancel.h>
#include <uvpp/http_client.h>
#include <uvpp/result.h>
#include <uvpp/task.h>
#include <uvpp/url.h>
#include <uvpp/websocket.h>

#include <memory>
#include <string_view>

namespace uvpp {

namespace ws {

#if defined(UVPP_HAS_DNS)

// ---------------------------------------------------------------------------
// WebSocket client: URL in, frames out
// ---------------------------------------------------------------------------
//
// `ws::Dial` is the frame layer over a stream somebody else connected;
// `http::Server::OnWebSocket` is the server side of the same upgrade. This is the
// missing middle: one call from `ws://host/path` or `wss://host/path` to a
// `Connection`, with the connect (Happy Eyeballs), the TLS handshake, the SNI
// name, the `Host:` header and the upgrade request all filled in from the URL.
//
//     auto socket = co_await uvpp::ws::DialUrl(loop, "wss://example.com/feed");
//     if (socket) {
//       co_await (*socket)->WriteMessage(uvpp::ws::Opcode::kText, "hello");
//     }
//
// `handshake.host` / `handshake.target` default to the URL's authority and
// target; anything set explicitly wins, which is what a client behind a proxy or
// a virtual host needs.

// `handshake` / `options` are taken by reference and copied into the frame
// before the first suspension: a by-value coroutine parameter of a type that
// owns memory is destroyed twice by GCC 11 (see docs/DESIGN.md, "Coroutine
// parameter copies").
//
// There is deliberately **no default `{}` for `handshake`**: a defaulted aggregate
// argument is materialised in the *caller's* frame, and GCC 11 destroys such a
// temporary inside a `co_await` full-expression twice - a `std::string` member
// then frees its buffer twice (DESIGN §17.27). The two-string form below covers
// the common case without creating that temporary at the call site.
Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url);
Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url,
                                                 const HandshakeOptions& handshake,
                                                 std::shared_ptr<TlsContext> tls_context = {},
                                                 const Options& options = {},
                                                 CancelToken token = {});

#endif  // UVPP_HAS_DNS

}  // namespace ws

}  // namespace uvpp
