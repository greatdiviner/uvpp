// uvpp p2p module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/p2p/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/p2p/ice.h>
#include <uvpp/p2p/nat.h>
#include <uvpp/p2p/p2p.h>
#include <uvpp/p2p/p2p_crypto.h>
#include <uvpp/p2p/p2p_kcp.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_mux.h>
#include <uvpp/p2p/p2p_negotiate.h>
#include <uvpp/p2p/p2p_path.h>
#include <uvpp/p2p/p2p_scenario_metrics.h>
#include <uvpp/p2p/p2p_signaling_wire.h>
#include <uvpp/p2p/p2p_socket_group.h>
#include <uvpp/p2p/p2p_transport.h>
#include <uvpp/p2p/p2p_udp.h>
#include <uvpp/p2p/p2p_wire.h>
#if defined(UVPP_HAS_NGTCP2) && UVPP_HAS_NGTCP2
#include <uvpp/p2p/ngtcp2_backend.h>
#endif
#if defined(UVPP_HAS_PICOQUIC) && UVPP_HAS_PICOQUIC
#include <uvpp/p2p/picoquic_backend.h>
#endif
#if defined(UVPP_HAS_XQUIC) && UVPP_HAS_XQUIC
#include <uvpp/p2p/xquic_backend.h>
#endif
#include <uvpp/p2p/ip_capability.h>
#include <uvpp/p2p/nat_discovery.h>
#include <uvpp/p2p/nat_gateway.h>
#include <uvpp/p2p/nat_upnp.h>
#include <uvpp/p2p/port_mapper.h>
#include <uvpp/p2p/stun.h>
#include <uvpp/p2p/turn.h>
