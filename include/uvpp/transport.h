// uvpp transport module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/transport/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#include <uvpp/transport/access_policy.h>
#include <uvpp/transport/address.h>
#include <uvpp/transport/capabilities.h>
#include <uvpp/transport/connection_state.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/datagram.h>
#include <uvpp/transport/dialer.h>
#include <uvpp/transport/dtls.h>
#if UVPP_HAS_KCP
#include <uvpp/transport/kcp.h>
#include <uvpp/transport/kcp_auth.h>
#include <uvpp/transport/kcp_conv.h>
#include <uvpp/transport/kcp_frame.h>
#include <uvpp/transport/kcp_handshake.h>
#include <uvpp/transport/kcp_migration.h>
#include <uvpp/transport/kcp_session.h>
#include <uvpp/transport/kcp_stream.h>
#include <uvpp/transport/kcp_wire.h>
#endif  // UVPP_HAS_KCP
#include <uvpp/transport/kind.h>
#include <uvpp/transport/manager.h>
#include <uvpp/transport/metrics.h>
#include <uvpp/transport/migration.h>
#include <uvpp/transport/node.h>
#include <uvpp/transport/path_mtu.h>
#include <uvpp/transport/path_set.h>
#include <uvpp/transport/pipe.h>
#include <uvpp/transport/qos_policy.h>
#include <uvpp/transport/security_profile.h>
#include <uvpp/transport/service.h>
#include <uvpp/transport/stream_adapter.h>
#include <uvpp/transport/stream_client.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/tls.h>
#include <uvpp/transport/transport_router.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>
#include <uvpp/transport/transports.h>
#include <uvpp/transport/udp.h>
