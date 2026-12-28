// uvpp - minimal HTTP/1.1 request helper for LAN gateway control (UPnP IGD).
// Internal to p2p: deliberately avoids the web module (layer check forbids
// p2p -> web).  Plain http only, Content-Length or connection-close framing;
// chunked responses are rejected with UV_ENOTSUP.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/platform/url.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace uvpp::nat::detail {

struct http_reply {
  int status_code = 0;
  std::string body;
};

/// Send |method| to |url| (must be plain http).  |extra_headers| is appended
/// verbatim before the automatic Host / Content-Length / Connection headers.
/// Non-2xx responses are returned as a reply (SOAP faults arrive with HTTP 500),
/// not as an error; transport/framing failures are errors.
UVPP_API Task<Result<http_reply>> HttpRequest(Loop* loop, const Url& url,
                                              std::string_view method,
                                              std::string_view extra_headers,
                                              std::string_view body, std::size_t max_bytes,
                                              CancelToken token = {});

}  // namespace uvpp::nat::detail
