# cmake/modules/transport.cmake — uvpp transport 模块源码清单（单一来源）。

set(UVPP_TRANSPORT_SOURCES
  src/transport/pipe.cc
  src/transport/service.cc
  src/transport/datagram.cc
  src/transport/stream_client.cc
  src/transport/stream_server.cc
  src/transport/dialer.cc
  src/transport/path_mtu.cc
  src/transport/connection_state.cc
  src/transport/transport_router.cc
  src/transport/stream_adapters.cc
  src/transport/connect_awaiters.cc
  src/transport/address.cc
  src/transport/context.cc
  src/transport/kind.cc
  src/transport/tcp.cc
  src/transport/udp.cc
)

set(UVPP_TRANSPORT_MANAGER_SOURCES
  src/transport/manager.cc
  src/transport/node.cc
)

set(UVPP_TRANSPORT_NEGOTIATE_SOURCES
  src/transport/capabilities.cc
)

set(UVPP_TRANSPORT_ADAPTERS_SOURCES
  src/transport/stream_adapter.cc
)

set(UVPP_TRANSPORT_MULTIPATH_SOURCES
  src/transport/path_set.cc
  src/transport/migration.cc
)

set(UVPP_TRANSPORT_METRICS_SOURCES
  src/transport/metrics.cc
)

set(UVPP_TRANSPORT_POLICY_SOURCES
  src/transport/access_policy.cc
  src/transport/qos_policy.cc
  src/transport/security_profile.cc
)

set(UVPP_TRANSPORT_KCP_SOURCES
  src/transport/kcp.cc
  src/transport/kcp_stream.cc
  src/transport/kcp_wire.cc
  third_party/kcp/ikcp.c
)

set(UVPP_TRANSPORT_KCP_MIGRATION_SOURCES
  src/transport/kcp_conv.cc
  src/transport/kcp_frame.cc
  src/transport/kcp_handshake.cc
  src/transport/kcp_migration.cc
  src/transport/kcp_session.cc
)

set(UVPP_TRANSPORT_TLS_SOURCES
  src/transport/tls.cc
)

set(UVPP_TRANSPORT_DTLS_SOURCES
  src/transport/dtls.cc
)

