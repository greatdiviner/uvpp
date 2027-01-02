// uvpp signaling module umbrella header.
// Include this to get the whole module, or include a specific header under
// <uvpp/signaling/...> for a smaller dependency footprint.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#include <uvpp/signaling/discovery.h>
#include <uvpp/signaling/signal_channel.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_catalog.h>
#include <uvpp/signaling/signaling_cluster.h>
#include <uvpp/signaling/signaling_negotiate.h>
#include <uvpp/signaling/signaling_ops.h>
#include <uvpp/signaling/signaling_policy.h>
#include <uvpp/signaling/signaling_query.h>
#include <uvpp/signaling/signaling_router.h>
#include <uvpp/signaling/signaling_transport.h>
#include <uvpp/signaling/signaling_race.h>
#include <uvpp/signaling/signaling_wire.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/access_session.h>
#include <uvpp/signaling/endpoint_list.h>
#include <uvpp/signaling/signaling_wire_proto.h>
#include <uvpp/signaling/signaling_wss.h>
#include <uvpp/signaling/access_drain.h>
#include <uvpp/signaling/push_delivery.h>
#if UVPP_HAS_NGTCP2
#include <uvpp/signaling/quic_access.h>
#endif
#include <uvpp/signaling/reliability.h>
#include <uvpp/signaling/guard.h>
#include <uvpp/signaling/tenant_dispatch.h>
#include <uvpp/signaling/uvppd_daemon.h>
#include <uvpp/signaling/redis_media.h>
#include <uvpp/signaling/guard_async.h>
#include <uvpp/signaling/kick_channel.h>
