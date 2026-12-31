// uvpp - feature switches.
//
// SPDX-License-Identifier: MIT
//
// Every UVPP_HAS_* macro is always defined to exactly 0 or 1. CMake passes
// them as PUBLIC compile definitions on the uvpp target; the defaults below
// only keep raw source-drop builds (no CMake) compiling with every optional
// feature switched off. Because the value is always present, feature checks
// are plain `#if UVPP_HAS_X` - never `#if defined(UVPP_HAS_X) && ...`.
//
// One switch, one macro: each `option(UVPP_<NAME>)` in CMakeLists.txt publishes
// exactly `UVPP_HAS_<NAME>`, and turning it off deletes the API rather than
// leaving a stub that returns UV_ENOTSUP. A few pairs differ in spelling for
// historical reasons; they are still one switch, not two:
//
//   UVPP_FILTER_CRYPTO          -> UVPP_HAS_FILTER_CRYPTO
//   UVPP_FILTER_ZLIB            -> UVPP_HAS_FILTER_ZLIB
//   UVPP_PLUGIN_STORE_SQLITE    -> UVPP_HAS_PLUGIN_STORE_SQLITE
//   UVPP_PLUGIN_STORE_SQLCIPHER -> UVPP_HAS_PLUGIN_STORE_SQLCIPHER
//   UVPP_PLUGIN_STORE_MEMORY    -> UVPP_HAS_PLUGIN_STORE_MEMORY
//
// Derived macros (no option of their own, computed from several switches):
// UVPP_HAS_FILTER_CRYPTO, UVPP_HAS_WIRE_PROTOBUF's provider pair, UVPP_HAS_P2P_TCP /
// _CRYPTO / _KCP / _UDP / _MULTI_SOCKET, UVPP_HAS_KCP_FEC, UVPP_HAS_STORE*,
// UVPP_HAS_PCDN_SQLITE. A derived macro going to 0 while its option is ON is
// reported at configure time ("uvpp: X=ON was dropped: needs ...").

#pragma once

#ifndef UVPP_HAS_CONFIG
#define UVPP_HAS_CONFIG 0
#endif
#ifndef UVPP_HAS_FILTER_CRYPTO
#define UVPP_HAS_FILTER_CRYPTO 0
#endif
#ifndef UVPP_HAS_DISCOVERY
#define UVPP_HAS_DISCOVERY 0
#endif
#ifndef UVPP_HAS_DNS
#define UVPP_HAS_DNS 0
#endif
#ifndef UVPP_HAS_DTLS
#define UVPP_HAS_DTLS 0
#endif
#ifndef UVPP_HAS_FEC
#define UVPP_HAS_FEC 0
#endif
#ifndef UVPP_HAS_FS
#define UVPP_HAS_FS 0
#endif
#ifndef UVPP_HAS_HTTP
#define UVPP_HAS_HTTP 0
#endif
#ifndef UVPP_HAS_INTEGRATIONS
#define UVPP_HAS_INTEGRATIONS 0
#endif
#ifndef UVPP_HAS_KCP
#define UVPP_HAS_KCP 0
#endif
#ifndef UVPP_HAS_KCP_CONV_MIGRATION
#define UVPP_HAS_KCP_CONV_MIGRATION 0
#endif
#ifndef UVPP_HAS_KCP_FEC
#define UVPP_HAS_KCP_FEC 0
#endif
#ifndef UVPP_HAS_METRICS
#define UVPP_HAS_METRICS 0
#endif
#ifndef UVPP_HAS_NGTCP2
#define UVPP_HAS_NGTCP2 0
#endif
#ifndef UVPP_HAS_P2P_CRYPTO
#define UVPP_HAS_P2P_CRYPTO 0
#endif
#ifndef UVPP_HAS_P2P_KCP
#define UVPP_HAS_P2P_KCP 0
#endif
#ifndef UVPP_HAS_P2P_MULTI_SOCKET
#define UVPP_HAS_P2P_MULTI_SOCKET 0
#endif
#ifndef UVPP_HAS_P2P_NEGOTIATION
#define UVPP_HAS_P2P_NEGOTIATION 0
#endif
#ifndef UVPP_HAS_P2P_QUIC
#define UVPP_HAS_P2P_QUIC 0
#endif
#ifndef UVPP_HAS_P2P_PROTOBUF_WIRE
#define UVPP_HAS_P2P_PROTOBUF_WIRE 0
#endif
#ifndef UVPP_HAS_P2P_RELAY
#define UVPP_HAS_P2P_RELAY 0
#endif
#ifndef UVPP_HAS_P2P_TCP
#define UVPP_HAS_P2P_TCP 0
#endif
#ifndef UVPP_HAS_P2P_UDP
#define UVPP_HAS_P2P_UDP 0
#endif
#ifndef UVPP_HAS_PCDN_NODE_CACHE
#define UVPP_HAS_PCDN_NODE_CACHE 0
#endif
#ifndef UVPP_HAS_PCDN_SQLITE
#define UVPP_HAS_PCDN_SQLITE 0
#endif
#ifndef UVPP_HAS_PICOQUIC
#define UVPP_HAS_PICOQUIC 0
#endif
#ifndef UVPP_HAS_POSTGRES
#define UVPP_HAS_POSTGRES 0
#endif
#ifndef UVPP_HAS_PROTOBUF
#define UVPP_HAS_PROTOBUF 0
#endif
#ifndef UVPP_HAS_REDIS
#define UVPP_HAS_REDIS 0
#endif
#ifndef UVPP_HAS_REGISTRY
#define UVPP_HAS_REGISTRY 0
#endif
#ifndef UVPP_HAS_RPC
#define UVPP_HAS_RPC 0
#endif
#ifndef UVPP_HAS_SIGNAL_CHANNEL
#define UVPP_HAS_SIGNAL_CHANNEL 0
#endif
#ifndef UVPP_HAS_STORE
#define UVPP_HAS_STORE 0
#endif
#ifndef UVPP_HAS_PLUGIN_STORE_MEMORY
#define UVPP_HAS_PLUGIN_STORE_MEMORY 0
#endif
#ifndef UVPP_HAS_PLUGIN_STORE_SQLCIPHER
#define UVPP_HAS_PLUGIN_STORE_SQLCIPHER 0
#endif
#ifndef UVPP_HAS_PLUGIN_STORE_SQLITE
#define UVPP_HAS_PLUGIN_STORE_SQLITE 0
#endif
#ifndef UVPP_HAS_TAP
#define UVPP_HAS_TAP 0
#endif
#ifndef UVPP_HAS_TLS
#define UVPP_HAS_TLS 0
#endif
#ifndef UVPP_HAS_TRANSFER_RANGE
#define UVPP_HAS_TRANSFER_RANGE 0
#endif
#ifndef UVPP_HAS_TRANSPORT_ADAPTERS
#define UVPP_HAS_TRANSPORT_ADAPTERS 0
#endif
#ifndef UVPP_HAS_TRANSPORT_MANAGER
#define UVPP_HAS_TRANSPORT_MANAGER 0
#endif
#ifndef UVPP_HAS_TRANSPORT_METRICS
#define UVPP_HAS_TRANSPORT_METRICS 0
#endif
#ifndef UVPP_HAS_TRANSPORT_MULTIPATH
#define UVPP_HAS_TRANSPORT_MULTIPATH 0
#endif
#ifndef UVPP_HAS_TRANSPORT_NEGOTIATE
#define UVPP_HAS_TRANSPORT_NEGOTIATE 0
#endif
#ifndef UVPP_HAS_TRANSPORT_POLICY
#define UVPP_HAS_TRANSPORT_POLICY 0
#endif
#ifndef UVPP_HAS_WIRE_PROTOBUF
#define UVPP_HAS_WIRE_PROTOBUF 0
#endif
#ifndef UVPP_HAS_FILTER_ZLIB
#define UVPP_HAS_FILTER_ZLIB 0
#endif

// 46 feature macros.
