// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// Umbrella header.

#include <uvpp/async.h>
#include <uvpp/buffer.h>
#include <uvpp/cancel.h>
#include <uvpp/codec.h>
#include <uvpp/compress.h>
#include <uvpp/coro_io.h>
#include <uvpp/endpoint.h>
#include <uvpp/error.h>
#include <uvpp/fs.h>
#include <uvpp/go.h>
#include <uvpp/handle.h>
#include <uvpp/loop.h>
#include <uvpp/loop_thread.h>
#include <uvpp/loop_pool.h>
#include <uvpp/mock_stream.h>
#include <uvpp/fec.h>
#include <uvpp/http.h>
#include <uvpp/http_client.h>
#include <uvpp/http_server.h>
#include <uvpp/http_service.h>
#include <uvpp/url.h>
#include <uvpp/websocket.h>
#include <uvpp/ws_client.h>
#include <uvpp/filter.h>
#include <uvpp/throttle.h>
#include <uvpp/cache.h>
#include <uvpp/hash.h>
#include <uvpp/heat.h>
#include <uvpp/piece.h>
#include <uvpp/block.h>
#include <uvpp/kcp.h>
#include <uvpp/kcp_stream.h>
#include <uvpp/phases.h>
#include <uvpp/pipe.h>
#include <uvpp/poll.h>
#include <uvpp/resolve.h>
#include <uvpp/result.h>
#include <uvpp/signal.h>
#include <uvpp/socket_options.h>
#include <uvpp/interface.h>
#include <uvpp/os.h>
#include <uvpp/process.h>
#include <uvpp/random.h>
#include <uvpp/stream.h>
#include <uvpp/service.h>
#include <uvpp/stream_client.h>
#include <uvpp/stream_server.h>
#include <uvpp/datagram.h>
#include <uvpp/stun.h>
#include <uvpp/nat.h>
#include <uvpp/tlv.h>
#include <uvpp/ice.h>
#include <uvpp/signaling.h>
#include <uvpp/signaling_catalog.h>
#include <uvpp/signaling_query.h>
#include <uvpp/signaling_negotiate.h>
#include <uvpp/signaling_ops.h>
#include <uvpp/signaling_router.h>
#include <uvpp/signaling_policy.h>
#include <uvpp/p2p.h>
#include <uvpp/dns.h>
#include <uvpp/dialer.h>
#include <uvpp/task.h>
#include <uvpp/tls.h>
#include <uvpp/tcp.h>
#include <uvpp/timer.h>
#include <uvpp/transports.h>
#include <uvpp/udp.h>
#include <uvpp/version.h>
#include <uvpp/work.h>
