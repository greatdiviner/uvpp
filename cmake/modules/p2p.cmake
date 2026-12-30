# cmake/modules/p2p.cmake — uvpp p2p 模块源码清单（单一来源）。

set(UVPP_P2P_SOURCES
  src/p2p/ip_capability.cc
  src/p2p/nat_discovery.cc
  src/p2p/nat_gateway.cc
  src/p2p/nat_http.cc
  src/p2p/port_mapper.cc
  src/p2p/nat_upnp.cc
  src/p2p/stun.cc
  src/p2p/stun_server.cc
  src/p2p/nat.cc
  src/p2p/ice.cc
  src/p2p/turn.cc
  src/p2p/p2p.cc
)

set(UVPP_P2P_NEGOTIATION_SOURCES
  src/p2p/p2p_negotiate.cc
  src/p2p/p2p_wire.cc
  src/p2p/p2p_transport.cc
  src/p2p/p2p_scenario_metrics.cc
)

set(UVPP_P2P_CRYPTO_SOURCES
  src/p2p/p2p_crypto.cc
)

set(UVPP_P2P_SIGNALING_WIRE_SOURCES
  src/p2p/p2p_signaling_wire.cc
)

set(UVPP_P2P_UDP_SOURCES
  src/p2p/p2p_udp.cc
  src/p2p/p2p_path.cc
)

set(UVPP_P2P_MULTI_SOCKET_SOURCES
  src/p2p/p2p_socket_group.cc
)

set(UVPP_P2P_KCP_SOURCES
  src/p2p/p2p_kcp.cc
)
