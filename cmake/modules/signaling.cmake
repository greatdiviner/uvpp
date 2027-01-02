# cmake/modules/signaling.cmake — uvpp signaling 模块源码清单（单一来源）。

set(UVPP_SIGNALING_SOURCES
  src/signaling/signaling.cc
  src/signaling/signaling_catalog.cc
  src/signaling/signaling_query.cc
  src/signaling/signaling_negotiate.cc
  src/signaling/signaling_policy.cc
  src/signaling/signaling_ops.cc
  src/signaling/signaling_router.cc
  src/signaling/signaling_cluster.cc
  src/signaling/signaling_wire.cc
  src/signaling/access.cc
  src/signaling/access_session.cc
  src/signaling/endpoint_list.cc
  src/signaling/push_delivery.cc
  src/signaling/access_drain.cc
  src/signaling/reliability.cc
  src/signaling/guard.cc
  src/signaling/tenant_dispatch.cc
  src/signaling/room_service.cc
  src/signaling/room_directory.cc
  src/signaling/room_remote.cc
  src/signaling/push_node_link.cc
  src/signaling/session_route.cc
  src/signaling/uvppd_daemon.cc
)

# QUIC 接入监听（`UVPP_HAS_NGTCP2` 才有实现；OFF 时整文件是空单元）。
set(UVPP_SIGNALING_QUIC_SOURCES
  src/signaling/quic_access.cc
)

# Redis 介质（`sig:session:*` / `sig:conn:*`）：整文件在 `#if UVPP_HAS_REDIS` 里，
# UVPP_REDIS=OFF 时编译成空单元，不放任何 `uvpp::signaling::Redis*` 符号进归档。
set(UVPP_SIGNALING_REDIS_SOURCES
  src/signaling/redis_media.cc
  src/signaling/kick_channel.cc
  src/signaling/guard_async.cc
)

set(UVPP_SIGNALING_DISCOVERY_SOURCES
  src/signaling/discovery.cc
)

set(UVPP_SIGNALING_CHANNEL_SOURCES
  src/signaling/signal_channel.cc
)

set(UVPP_SIGNALING_P2P_SOURCES
  src/signaling/signaling_transport.cc
  src/signaling/signaling_race.cc
)

# Browser transport (WSS gateway on http::Server): compiled only when
# UVPP_HTTP and UVPP_TRANSPORT_ADAPTERS are both ON.
set(UVPP_SIGNALING_WSS_SOURCES
  src/signaling/signaling_wss.cc
)
