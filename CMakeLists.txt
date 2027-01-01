cmake_minimum_required(VERSION 3.20)

# ---------------------------------------------------------------------------
# Version: include/uvpp/version.h is the single source of truth
# ---------------------------------------------------------------------------
# The checked-in public header is the only place a release version is edited.
# Parse it before project() so PROJECT_VERSION / package metadata / SONAME all
# derive from the same file; never hand-copy the numbers back into this file.
set(_uvpp_version_header_file "${CMAKE_CURRENT_LIST_DIR}/include/uvpp/version.h")
if(NOT EXISTS "${_uvpp_version_header_file}")
  message(FATAL_ERROR "uvpp: missing public version header ${_uvpp_version_header_file}")
endif()
file(READ "${_uvpp_version_header_file}" _uvpp_version_header)

string(REGEX MATCH "#define[ \t]+UVPP_VERSION_MAJOR[ \t]+([0-9]+)" _uvpp_version_match "${_uvpp_version_header}")
if(NOT _uvpp_version_match)
  message(FATAL_ERROR "uvpp: include/uvpp/version.h is missing UVPP_VERSION_MAJOR")
endif()
set(_uvpp_version_major "${CMAKE_MATCH_1}")

string(REGEX MATCH "#define[ \t]+UVPP_VERSION_MINOR[ \t]+([0-9]+)" _uvpp_version_match "${_uvpp_version_header}")
if(NOT _uvpp_version_match)
  message(FATAL_ERROR "uvpp: include/uvpp/version.h is missing UVPP_VERSION_MINOR")
endif()
set(_uvpp_version_minor "${CMAKE_MATCH_1}")

string(REGEX MATCH "#define[ \t]+UVPP_VERSION_PATCH[ \t]+([0-9]+)" _uvpp_version_match "${_uvpp_version_header}")
if(NOT _uvpp_version_match)
  message(FATAL_ERROR "uvpp: include/uvpp/version.h is missing UVPP_VERSION_PATCH")
endif()
set(_uvpp_version_patch "${CMAKE_MATCH_1}")

# UVPP_VERSION_STRING is stringified from the three numeric macros in the
# header, so there is no separate string literal to cross-check here.
set(_uvpp_composed_version "${_uvpp_version_major}.${_uvpp_version_minor}.${_uvpp_version_patch}")

project(uvpp
  VERSION "${_uvpp_composed_version}"
  DESCRIPTION "Coroutine-first C++23 network stack on libuv: transports, HTTP/WebSocket, P2P/ICE, RPC, PCDN, observability"
  HOMEPAGE_URL "https://github.com/greatdiviner/uvpp"
  LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")

include(GNUInstallDirs)

# One switch for the sanitizer builds CI and local debugging need, so nobody has to
# remember the flag spelling per compiler. Accepts a comma separated list:
#   -DUVPP_SANITIZE=address,undefined   (GCC/Clang)  -> -fsanitize=...
#   -DUVPP_SANITIZE=address             (MSVC)       -> /fsanitize=address
# Applied with add_compile_options()/add_link_options() *before* any target is
# created, so the library, the tests, the examples and the vendored libuv are all
# instrumented: a partially instrumented build hides exactly the bugs it exists to
# find.
set(UVPP_SANITIZE "" CACHE STRING "Sanitizers to enable (e.g. address,undefined or thread)")
if(UVPP_SANITIZE)
  if(MSVC)
    if(NOT UVPP_SANITIZE MATCHES "^address$")
      message(FATAL_ERROR "MSVC only supports UVPP_SANITIZE=address")
    endif()
    add_compile_options(/fsanitize=address /Zi)
    add_link_options(/DEBUG)
  else()
    add_compile_options(-fsanitize=${UVPP_SANITIZE} -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${UVPP_SANITIZE})
  endif()
  message(STATUS "uvpp: sanitizers enabled (${UVPP_SANITIZE})")
endif()

# ---------------------------------------------------------------------------
# Apple deployment targets
# ---------------------------------------------------------------------------
# The platform table promises macOS 11 / iOS 14 (the 2020 releases). Those
# numbers were only in CMakePresets.json, so configuring by hand on a newer SDK
# silently produced a binary that requires that newer OS. Default them here;
# an explicit -DCMAKE_OSX_DEPLOYMENT_TARGET still wins.
if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum iOS version")
  else()
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")
  endif()
  message(STATUS "uvpp: default deployment target = ${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()

# ---------------------------------------------------------------------------
# Platform baseline (docs/SUPPORTED_PLATFORMS.md)
# ---------------------------------------------------------------------------
# Fail loudly (or warn for a host kernel we do not control) when configuring
# below the supported baseline instead of silently producing a library that
# cannot run on the platforms uvpp promises.
if(APPLE)
  if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    if(CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 14.0)
      message(FATAL_ERROR
        "uvpp: iOS deployment target ${CMAKE_OSX_DEPLOYMENT_TARGET} is below the supported baseline 14.0")
    endif()
  elseif(CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 11.0)
    message(FATAL_ERROR
      "uvpp: macOS deployment target ${CMAKE_OSX_DEPLOYMENT_TARGET} is below the supported baseline 11.0")
  endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
  set(_uvpp_android_api "")
  if(ANDROID_PLATFORM MATCHES "^android-([0-9]+)$")
    set(_uvpp_android_api "${CMAKE_MATCH_1}")
  elseif(ANDROID_NATIVE_API_LEVEL MATCHES "^([0-9]+)$")
    set(_uvpp_android_api "${CMAKE_MATCH_1}")
  endif()
  if(_uvpp_android_api AND _uvpp_android_api LESS 30)
    message(FATAL_ERROR
      "uvpp: Android API ${_uvpp_android_api} is below the supported baseline API 30 (Android 11). "
      "Use ANDROID_PLATFORM=android-30 or newer.")
  endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_VERSION)
  if(CMAKE_SYSTEM_VERSION VERSION_LESS 5.4)
    message(WARNING
      "uvpp: Linux kernel ${CMAKE_SYSTEM_VERSION} is below the supported baseline 5.4; "
      "build succeeds, but only kernel >= 5.4 is covered by CI.")
  endif()
elseif(WIN32 AND CMAKE_SYSTEM_VERSION AND CMAKE_SYSTEM_VERSION VERSION_LESS "10.0.19042")
  message(WARNING
    "uvpp: Windows ${CMAKE_SYSTEM_VERSION} is below the supported baseline Windows 10 20H2 (10.0.19042); "
    "build succeeds, but only Windows 10 20H2+ / Windows 11 is covered.")
endif()

# ---------------------------------------------------------------------------
# Compiler floor
# ---------------------------------------------------------------------------
# C++23 is required for <coroutine>, and the coroutine layer needs a compiler
# that actually implements it: GCC 11 (10 has coroutines but not enough C++23),
# Clang 16, MSVC 19.35 (VS 2022 17.5). Fail with a sentence instead of a wall of
# template errors from <coroutine>.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11.0)
  message(FATAL_ERROR
    "uvpp requires GCC >= 11 for C++23 coroutines; found ${CMAKE_CXX_COMPILER_VERSION}. "
    "Ubuntu 22.04 or newer ships a suitable compiler.")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$" AND
       CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16.0)
  message(FATAL_ERROR
    "uvpp requires Clang >= 16 for C++23 coroutines; found ${CMAKE_CXX_COMPILER_VERSION}.")
elseif(MSVC AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.35)
  message(FATAL_ERROR
    "uvpp requires MSVC >= 19.35 (Visual Studio 2022 17.5) for C++23 coroutines; "
    "found ${CMAKE_CXX_COMPILER_VERSION}.")
endif()

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
# Cross compiled targets (Android, iOS) cannot run host binaries, so tests and
# examples default to off there. Pass -DUVPP_BUILD_TESTS=ON to override.
if(CMAKE_CROSSCOMPILING)
  set(_uvpp_default_tools OFF)
else()
  set(_uvpp_default_tools ON)
endif()

# Naming rules for everything below (checked by scripts/ci/check_feature_macros.py):
#
#   * one feature = one `option(UVPP_<NAME>)` = one `UVPP_HAS_<NAME>` macro,
#     always published as 0 or 1. The macro name is derivable from the option
#     name, and vice versa - no spelling drift, no second name for one switch.
#   * a dependent option defaults to ON only when its prerequisite is ON, so
#     `cmake -LA` never reports ON for something this configuration cannot
#     build. Passing -DUVPP_X=ON against an OFF prerequisite still fails the
#     same way it always did: configure prints "UVPP_X=ON was dropped: needs
#     ..." and the macro stays 0.
#   * options are grouped by what turning them on costs you: build products,
#     self-contained modules, modules with an external dependency, the P2P
#     plane, and policy/plugin layers.

# ---------------------------------------------------------------------------
# Build products and tooling
# ---------------------------------------------------------------------------
option(BUILD_SHARED_LIBS "Build uvpp as a shared library with an explicit export surface"
       OFF)
option(UVPP_LINK_DEPS_SHARED
  "Link third-party dependencies dynamically when the provider supports it (independent of BUILD_SHARED_LIBS)"
  OFF)
if(DEFINED BUILD_TESTING)
  set(_uvpp_default_tests ${BUILD_TESTING})
else()
  set(_uvpp_default_tests ${_uvpp_default_tools})
endif()
option(UVPP_BUILD_TESTS "Build the uvpp test suite" ${_uvpp_default_tests})
option(UVPP_BUILD_EXAMPLES "Build the uvpp examples" ${_uvpp_default_tools})
option(UVPP_BUILD_APPS "Build the uvppd daemon (needs UVPP_TLS)" ${_uvpp_default_tools})
option(UVPP_BUILD_BENCHMARKS
  "Build the offline benchmarks (hit-rate traces, micro-benchmarks)" OFF)
option(UVPP_BUILD_FUZZERS
  "Build the libFuzzer targets (needs clang; log formatters today)" OFF)
set(UVPP_BENCH_COMPETITORS_DIR "" CACHE PATH
  "Directory holding spdlog/include and quill/include; when set, also build uvpp_bench_log_compare.\n   Competitors are referenced purely as -I paths and are never vendored: the numbers only mean\n   something when you build them yourself.")
if(CMAKE_SKIP_INSTALL_RULES)
  set(_uvpp_default_install OFF)
else()
  set(_uvpp_default_install ON)
endif()
option(UVPP_INSTALL "Generate install and export rules" ${_uvpp_default_install})

# ---------------------------------------------------------------------------
# Modules with no external dependency
# ---------------------------------------------------------------------------
option(UVPP_DNS "Build the asynchronous resolver (uvpp::Resolver)" ON)
option(UVPP_DNS_NATIVE_ASYNC
  "Use the platform's own asynchronous resolver (GetAddrInfoExW / CFHost) instead of libuv's thread pool"
  ON)
option(UVPP_FS "Build the asynchronous filesystem module (uvpp::Fs)" ON)
option(UVPP_FEC
  "Build the forward error correction module (uvpp::fec); no dependencies, only GF(256)"
  ON)
option(UVPP_KCP
  "Build the KCP transport core (uvpp::KcpConn / uvpp::KcpStream); vendors MIT-licensed ikcp"
  ON)
option(UVPP_KCP_CONV_MIGRATION
  "Build the KCP 64-bit conv protocol core (KcpWireHeader/KcpFrame/KcpDemux/KcpNegotiator/KcpPathValidator) and migration envelope; no 32-bit conv path"
  ON)
option(UVPP_HTTP
  "Build the HTTP/1.1 and WebSocket message layers (uvpp::http, uvpp::ws); no dependencies"
  ON)
option(UVPP_REGISTRY
  "Build the control-plane registry (uvpp::registry)" ON)
option(UVPP_CONFIG
  "Build the control-plane config center (uvpp::config)" ON)
option(UVPP_METRICS
  "Build the lightweight in-memory metrics framework (uvpp::metrics, no OTel dependency)"
  ON)
option(UVPP_TRANSPORT_MANAGER
  "Build the unified transport Node and ConnectionManager (uvpp::transport)" ON)
option(UVPP_TRANSPORT_NEGOTIATE
  "Build the transport capability bitmap negotiation (uvpp::transport::Capabilities)" ON)
option(UVPP_TRANSPORT_ADAPTERS
  "Build unified Stream adapters for WebSocket and p2p::Mux" ON)
option(UVPP_TRANSPORT_MULTIPATH
  "Build multi-path PathSet/PathStream evaluation and migration hints (v3.70)" ON)
option(UVPP_TRANSPORT_POLICY
  "Build transport access/QoS/budget/security policy helpers (v3.71)" ON)
option(UVPP_TRANSPORT_METRICS
  "Build tag-aware transport observability (uvpp::transport::ScenarioMetrics); no dependencies"
  ON)
option(UVPP_TRANSFER_RANGE
  "Build generic transfer Range/PieceSource/PieceFetcher helpers (v3.72)" ON)
option(UVPP_STORE
  "Build the metadata storage abstraction and OpenStore factory (uvpp::store)" ON)
option(UVPP_REDIS
  "Build the optional Redis (RESP2) client plugin (uvpp::store::redis); no external dependencies"
  OFF)

# Plugin layer (v3.73): off by default, each is a self-contained decorator or
# helper with no dependency of its own.
option(UVPP_DISCOVERY
  "Build generic node Discovery abstraction and providers (v3.73, plugin)" OFF)
option(UVPP_TAP
  "Build Tap traffic mirroring Stream decorator (v3.73, plugin)" OFF)
option(UVPP_SIGNAL_CHANNEL
  "Build Channel signaling abstraction over stream/datagram (v3.73, plugin)" OFF)
option(UVPP_RPC
  "Build minimal rpc Client/Server over unified Stream (v3.73, plugin)" OFF)

# ---------------------------------------------------------------------------
# Modules with an external dependency
# ---------------------------------------------------------------------------
option(UVPP_TLS
  "Build the TLS transport (uvpp::TlsStream); needs OpenSSL 3, the only external dependency"
  OFF)
option(UVPP_DTLS
  "Build the optional DTLS 1.2 datagram security session (uvpp::DtlsSession); needs UVPP_TLS=ON"
  ${UVPP_TLS})
option(UVPP_PROTOBUF
  "Build the shared control-plane Protobuf layer (uvpp::proto, protobuf-lite); needs protobuf + protoc"
  OFF)
option(UVPP_WIRE_PROTOBUF
  "Store registry/config values as uvpp.v1 protobuf (needs UVPP_PROTOBUF); OFF forces the legacy text codec"
  ${UVPP_PROTOBUF})
option(UVPP_POSTGRES
  "Build the optional PostgreSQL client (uvpp::store::postgres); needs libpq 14+"
  OFF)
option(UVPP_PICOQUIC
  "Build the picoquic P2P QUIC backend (uvpp::p2p::PicoquicBackend); needs picoquic.h + libpicotls"
  OFF)
set(UVPP_PICOQUIC_ROOT "" CACHE PATH
    "picoquic install prefix (include/ + lib/libpicoquic-core.a + libpicotls-*.a) when UVPP_PICOQUIC=ON")
option(UVPP_NGTCP2
  "Build the ngtcp2 P2P QUIC backend (uvpp::p2p::Ngtcp2Backend); needs ngtcp2.h + libpicotls"
  OFF)
set(UVPP_NGTCP2_ROOT "" CACHE PATH
    "ngtcp2 prefix/tree (include/ + lib/libngtcp2.a + libngtcp2_crypto_picotls.a) when UVPP_NGTCP2=ON")
set(UVPP_NGTCP2_INCLUDE_DIR "" CACHE PATH "directory containing ngtcp2/ngtcp2.h when UVPP_NGTCP2=ON")
set(UVPP_NGTCP2_CRYPTO_INCLUDE_DIR "" CACHE PATH
    "directory containing ngtcp2/ngtcp2_crypto.h when UVPP_NGTCP2=ON")
set(UVPP_NGTCP2_EXTRA_INCLUDE_DIRS "" CACHE STRING
    "extra -I dirs for UVPP_NGTCP2 (a build tree keeps the generated ngtcp2/version.h here)")
set(UVPP_NGTCP2_LIBRARY "" CACHE FILEPATH "libngtcp2.a when UVPP_NGTCP2=ON")
set(UVPP_NGTCP2_CRYPTO_LIBRARY "" CACHE FILEPATH "libngtcp2_crypto_picotls.a when UVPP_NGTCP2=ON")
option(UVPP_FILTER_ZLIB
  "Build the zlib based message compressors (uvpp::filter MakeCompressor); needs zlib-ng or system zlib"
  OFF)
option(UVPP_FILTER_CRYPTO
  "Build the AEAD message ciphers (uvpp::filter MakeCipher); needs OpenSSL 3 Crypto"
  OFF)
option(UVPP_INTEGRATIONS
  "Build the optional external-service adapters (SigV4/pb/snappy/json_scan; S3/ES/Consul/Prometheus); needs UVPP_HTTP=ON"
  OFF)

# ---------------------------------------------------------------------------
# P2P plane: the negotiation layer plus the data planes built on top of it
# ---------------------------------------------------------------------------
option(UVPP_P2P_NEGOTIATION
  "Build the unified P2P negotiation layer (UVNP messages, selection, signaling transport race)"
  ON)
option(UVPP_P2P_TCP
  "Enable the TLS-over-TCP adapter for unified P2P negotiation (needs UVPP_TLS to take effect)"
  ${UVPP_TLS})
if(UVPP_P2P_NEGOTIATION AND (UVPP_TLS OR UVPP_FILTER_CRYPTO))
  set(_uvpp_default_p2p_crypto ON)
else()
  set(_uvpp_default_p2p_crypto OFF)
endif()
option(UVPP_P2P_CRYPTO
  "Enable P2P X25519+HKDF-SHA256 key schedule and AES-256-GCM KCP provider (needs OpenSSL Crypto via UVPP_TLS or UVPP_FILTER_CRYPTO)"
  ${_uvpp_default_p2p_crypto})
option(UVPP_P2P_UDP
  "Build the single UDP main socket and UDP path probing layer (requires UVPP_P2P_NEGOTIATION)"
  ${UVPP_P2P_NEGOTIATION})
option(UVPP_P2P_MULTI_SOCKET
  "Build the optional multi-socket group (control + dedicated data/aux sockets) for high-isolation / multi-NIC deployments"
  OFF)
option(UVPP_P2P_PROTOBUF_WIRE
  "Enable UVNP v2 built-in proto3 wire codec and Protobuf negotiation payloads (no libprotobuf)"
  ${UVPP_P2P_NEGOTIATION})
if(UVPP_P2P_NEGOTIATION AND UVPP_P2P_UDP AND UVPP_KCP AND UVPP_KCP_CONV_MIGRATION)
  set(_uvpp_default_p2p_kcp ON)
else()
  set(_uvpp_default_p2p_kcp OFF)
endif()
option(UVPP_P2P_KCP
  "Build the KCP data plane over UdpMainSocket (TYPE_KCP_PAYLOAD, migration/PlainTag support)"
  ${_uvpp_default_p2p_kcp})
option(UVPP_KCP_FEC
  "Enable the KCP built-in optional XOR-FEC layer (runtime opt-in per P2pKcpOptions::fec)"
  ${_uvpp_default_p2p_kcp})
option(UVPP_P2P_RELAY
  "Enable P2P relay fallback policy hooks (TURN relay candidate support)"
  OFF)

# ---------------------------------------------------------------------------
# Metadata store plugins and the PCDN cache built on them
# ---------------------------------------------------------------------------
option(UVPP_PLUGIN_STORE_MEMORY
  "Build the in-memory metadata store plugin (no dependency, default)" ${UVPP_STORE})
option(UVPP_PLUGIN_STORE_SQLITE
  "Build the SQLite metadata store plugin (vendored SQLite 3.55.0 amalgamation, persistent default)" OFF)
option(UVPP_PLUGIN_STORE_SQLCIPHER
  "Build the SQLCipher metadata store plugin (vendored SQLCipher 4.22.0 amalgamation; mutually exclusive with SQLite)" OFF)
option(UVPP_PCDN_NODE_CACHE
  "Build the PCDN node block cache (content-addressed blocks + block_meta table; requires UVPP_PLUGIN_STORE_SQLITE or UVPP_PLUGIN_STORE_SQLCIPHER)" OFF)

# ---------------------------------------------------------------------------
# Dependency providers (STRING/PATH knobs, not feature switches)
# ---------------------------------------------------------------------------
# uvpp's own flavour comes from the CMake standard variable; the code below uses
# this one alias so that flipping BUILD_SHARED_LIBS while adding a third-party
# subdirectory can never change uvpp itself.
set(_uvpp_shared ${BUILD_SHARED_LIBS})


set(UVPP_LIBUV_PROVIDER "auto" CACHE STRING
    "Where libuv comes from: auto | fetch | vendored | system")
set_property(CACHE UVPP_LIBUV_PROVIDER PROPERTY STRINGS auto fetch vendored system)
set(UVPP_LIBUV_TAG "v1.53.0" CACHE STRING
    "libuv git tag/branch fetched when UVPP_LIBUV_PROVIDER is auto/fetch")
set(UVPP_LIBUV_MIN_VERSION "1.41.0" CACHE STRING
    "Oldest libuv uvpp compiles against (uv_pipe_bind2 / UV_VERSION_HEX floor)")

# ---------------------------------------------------------------------------
# libuv
# ---------------------------------------------------------------------------
set(UVPP_LIBUV_TARGET "")

function(uvpp_resolve_libuv_target)
  if(TARGET libuv::libuv)
    # Modern libuv provides its own namespaced alias (1.49+).
    set(UVPP_LIBUV_TARGET "libuv::libuv" PARENT_SCOPE)
  elseif(TARGET uv_a)
    add_library(libuv::libuv ALIAS uv_a)
    set(UVPP_LIBUV_TARGET "uv_a" PARENT_SCOPE)
  elseif(TARGET uv)
    add_library(libuv::libuv ALIAS uv)
    set(UVPP_LIBUV_TARGET "uv" PARENT_SCOPE)
  else()
    message(FATAL_ERROR "uvpp: libuv was configured but no known target was created")
  endif()
endfunction()

# uv_pipe_bind2 / uv_pipe_connect2 arrived in 1.41 and are the only way to pass
# an abstract-namespace name (a leading NUL). Without them uvpp still builds,
# but Pipe::Name() has to reject such names at run time - a silent downgrade.
# Fail at configure time instead, and let src/core/version.cc enforce the same floor
# with a static_assert for providers whose headers we cannot inspect here.
function(uvpp_require_libuv_version)
  set(_uvpp_hdr "")
  foreach(_candidate
      "${UVPP_LIBUV_DIR}/include/uv/version.h"
      "${libuv_SOURCE_DIR}/include/uv/version.h"
      "${LIBUV_INCLUDE_DIR}/uv/version.h")
    if(_uvpp_hdr STREQUAL "" AND _candidate AND EXISTS "${_candidate}")
      set(_uvpp_hdr "${_candidate}")
    endif()
  endforeach()

  if(_uvpp_hdr STREQUAL "")
    message(STATUS "uvpp: uv/version.h not found; the static_assert in src/core/version.cc "
                   "still enforces the ${UVPP_LIBUV_MIN_VERSION} floor at compile time")
    return()
  endif()

  file(READ "${_uvpp_hdr}" _uvpp_version_text)
  foreach(_part MAJOR MINOR PATCH)
    if(NOT _uvpp_version_text MATCHES "UV_VERSION_${_part}[ \t]+([0-9]+)")
      message(STATUS "uvpp: could not parse UV_VERSION_${_part} from ${_uvpp_hdr}")
      return()
    endif()
    set(_uvpp_${_part} "${CMAKE_MATCH_1}")
  endforeach()

  if(NOT UVPP_LIBUV_MIN_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "uvpp: UVPP_LIBUV_MIN_VERSION must look like 1.41.0")
  endif()
  set(_uvpp_min_major "${CMAKE_MATCH_1}")
  set(_uvpp_min_minor "${CMAKE_MATCH_2}")
  set(_uvpp_min_patch "${CMAKE_MATCH_3}")

  math(EXPR _uvpp_have "${_uvpp_MAJOR} * 10000 + ${_uvpp_MINOR} * 100 + ${_uvpp_PATCH}")
  math(EXPR _uvpp_need "${_uvpp_min_major} * 10000 + ${_uvpp_min_minor} * 100 + ${_uvpp_min_patch}")

  if(_uvpp_have LESS _uvpp_need)
    message(FATAL_ERROR
      "uvpp: libuv ${_uvpp_MAJOR}.${_uvpp_MINOR}.${_uvpp_PATCH} found at ${_uvpp_hdr}, "
      "but uvpp requires >= ${UVPP_LIBUV_MIN_VERSION}. Bump UVPP_LIBUV_TAG or install "
      "a newer libuv.")
  endif()
  message(STATUS "uvpp: libuv ${_uvpp_MAJOR}.${_uvpp_MINOR}.${_uvpp_PATCH} "
                 "(floor ${UVPP_LIBUV_MIN_VERSION})")
endfunction()

# A shared uvpp needs a position independent libuv, and libuv's own build leaves PIC
# off for its static default. Setting it here (before libuv is added) makes every
# target below inherit it, including the vendored/fetched one.
if(_uvpp_shared)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if(UVPP_LIBUV_PROVIDER STREQUAL "system")
  find_package(libuv REQUIRED)
  set(UVPP_LIBUV_TARGET "libuv::libuv")
  if(UVPP_LINK_DEPS_SHARED)
    # A system finder gives us whatever the platform installed; if it only has
    # a static archive we keep it instead of failing the configure.
    if(DEFINED LIBUV_LIBRARY AND NOT LIBUV_LIBRARY MATCHES "\\.(so|dylib|dll)(\\..*)?$|\\.tbd$")
      message(STATUS "uvpp: UVPP_LINK_DEPS_SHARED=ON requested, but system libuv is static; using static")
    endif()
  endif()
else()
  # libuv's own build selects uv (shared) vs uv_a (static) from
  # BUILD_SHARED_LIBS, and only builds uv when LIBUV_BUILD_SHARED is ON. Drive
  # it from UVPP_LINK_DEPS_SHARED without leaking that choice into unrelated targets.
  set(_uvpp_saved_build_shared_libs "${BUILD_SHARED_LIBS}")
  if(UVPP_LINK_DEPS_SHARED)
    set(_uvpp_libuv_shared ON)
  else()
    set(_uvpp_libuv_shared OFF)
  endif()
  set(LIBUV_BUILD_SHARED ${_uvpp_libuv_shared} CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS ${_uvpp_libuv_shared})
  if(UVPP_LIBUV_PROVIDER STREQUAL "vendored" OR
     (UVPP_LIBUV_PROVIDER STREQUAL "auto" AND
      EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libuv/CMakeLists.txt"))
    set(UVPP_LIBUV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libuv")
    message(STATUS "uvpp: building vendored libuv from ${UVPP_LIBUV_DIR}")
    set(LIBUV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LIBUV_BUILD_BENCH OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    add_subdirectory("${UVPP_LIBUV_DIR}" "${CMAKE_BINARY_DIR}/libuv" EXCLUDE_FROM_ALL)
    uvpp_resolve_libuv_target()
  elseif(UVPP_LIBUV_PROVIDER STREQUAL "fetch" OR UVPP_LIBUV_PROVIDER STREQUAL "auto")
    include(FetchContent)
    set(LIBUV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LIBUV_BUILD_BENCH OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(libuv
      GIT_REPOSITORY https://github.com/libuv/libuv.git
      GIT_TAG ${UVPP_LIBUV_TAG}
      GIT_SHALLOW TRUE
      GIT_PROGRESS TRUE)
    FetchContent_MakeAvailable(libuv)
    uvpp_resolve_libuv_target()
  else()
    message(FATAL_ERROR "uvpp: unknown UVPP_LIBUV_PROVIDER='${UVPP_LIBUV_PROVIDER}'")
  endif()
  set(BUILD_SHARED_LIBS "${_uvpp_saved_build_shared_libs}")
endif()

message(STATUS "uvpp: libuv target = ${UVPP_LIBUV_TARGET}")
if(_uvpp_shared)
  set(_uvpp_self_flavour "shared")
else()
  set(_uvpp_self_flavour "static")
endif()
if(UVPP_LINK_DEPS_SHARED)
  set(_uvpp_deps_flavour "shared")
else()
  set(_uvpp_deps_flavour "static")
endif()
message(STATUS "uvpp: linkage matrix = uvpp:${_uvpp_self_flavour} / third-party:${_uvpp_deps_flavour}")

# Shared uvpp + static dependencies: the dependency archive is linked into
# libuvpp.so. Its public symbols must not leak (otherwise a consumer that also
# links libuv gets duplicate definitions / ODR violations). We hide libuv at
# compile time (hidden visibility, and blank UV_EXTERN so its visibility
# attributes cannot override that) and ask the ELF linker to exclude archive
# symbols from the dynamic table as a second line of defence. MSVC only exports
# symbols explicitly marked __declspec(dllexport), so nothing to do there;
# Apple ld has no --exclude-libs, but hidden visibility covers the archive.
if(_uvpp_shared AND NOT UVPP_LINK_DEPS_SHARED)
  get_target_property(_uvpp_libuv_real ${UVPP_LIBUV_TARGET} ALIASED_TARGET)
  if(NOT _uvpp_libuv_real)
    set(_uvpp_libuv_real "${UVPP_LIBUV_TARGET}")
  endif()
  get_target_property(_uvpp_libuv_type "${_uvpp_libuv_real}" TYPE)
  if(_uvpp_libuv_type STREQUAL "STATIC_LIBRARY")
    set_target_properties("${_uvpp_libuv_real}" PROPERTIES
      C_VISIBILITY_PRESET hidden
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON)
    if(NOT MSVC)
      target_compile_definitions("${_uvpp_libuv_real}" PRIVATE UV_EXTERN=)
    endif()
    message(STATUS "uvpp: hiding static libuv symbols inside shared uvpp")
  elseif(_uvpp_libuv_type STREQUAL "SHARED_LIBRARY")
    message(STATUS "uvpp: UVPP_LINK_DEPS_SHARED=OFF requested, but libuv target is shared; using shared")
  endif()
endif()

uvpp_require_libuv_version()

# ---------------------------------------------------------------------------
# Library
# ---------------------------------------------------------------------------
if(_uvpp_shared)
  set(UVPP_LIBRARY_TYPE SHARED)
else()
  set(UVPP_LIBRARY_TYPE STATIC)
endif()

foreach(_uvpp_module core platform transport web p2p signaling pcdn registry config resilience observability rpc store integrations proto)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/modules/${_uvpp_module}.cmake)
endforeach()

add_library(uvpp ${UVPP_LIBRARY_TYPE}
  ${UVPP_CORE_SOURCES}
  ${UVPP_PLATFORM_SOURCES}
  ${UVPP_TRANSPORT_SOURCES}
  ${UVPP_WEB_SOURCES}
  ${UVPP_P2P_SOURCES}
  ${UVPP_SIGNALING_SOURCES}
  ${UVPP_PCDN_SOURCES}
  ${UVPP_REGISTRY_SOURCES}
  ${UVPP_CONFIG_SOURCES}
  ${UVPP_RESILIENCE_SOURCES}
  ${UVPP_OBSERVABILITY_SOURCES})
add_library(uvpp::uvpp ALIAS uvpp)

# ---------------------------------------------------------------------------
# OpenSSL: TLS, DTLS, the AEAD filters, the QUIC libraries' crypto and SQLCipher
# all link the same OpenSSL 3.  It follows the same provider switch as zlib:
# `auto` builds the third_party/openssl submodule in tree (upstream has no CMake
# build, so its own Configure + make run through ExternalProject and install
# into the build tree) when perl and make exist on a POSIX host; `system` uses
# find_package(OpenSSL 3.0); `vendored` makes the submodule mandatory.  Either
# way the rest of the tree only sees the OpenSSL::SSL / OpenSSL::Crypto targets
# and the classic OPENSSL_* variables the bundled QUIC libraries read.
# ---------------------------------------------------------------------------
set(UVPP_OPENSSL_PROVIDER "auto" CACHE STRING
  "Where OpenSSL 3 comes from: auto | vendored | system (auto = in-tree third_party/openssl submodule on POSIX hosts with perl + make, else system discovery)")
set_property(CACHE UVPP_OPENSSL_PROVIDER PROPERTY STRINGS auto vendored system)
set(UVPP_OPENSSL_JOBS "" CACHE STRING
  "Parallel jobs for the in-tree OpenSSL build (empty = host CPU count)")

function(uvpp_build_openssl_in_tree)
  if(TARGET uvpp_openssl_ext)
    return()
  endif()
  include(ExternalProject)
  include(ProcessorCount)
  set(_src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openssl")
  set(_prefix "${CMAKE_BINARY_DIR}/third_party/openssl-install")
  set(_bld "${CMAKE_BINARY_DIR}/third_party/openssl-build")
  find_package(Perl QUIET)
  if(NOT PERL_EXECUTABLE)
    message(FATAL_ERROR "in-tree OpenSSL needs perl: third_party/openssl is built by its own Configure script")
  endif()
  find_program(UVPP_OPENSSL_MAKE NAMES gmake make)
  if(NOT UVPP_OPENSSL_MAKE)
    message(FATAL_ERROR "in-tree OpenSSL needs make")
  endif()
  set(_jobs "${UVPP_OPENSSL_JOBS}")
  if(_jobs STREQUAL "")
    ProcessorCount(_jobs)
  endif()
  set(_v_major "")
  set(_v_minor "")
  set(_v_patch "")
  file(STRINGS "${_src}/VERSION.dat" _ver_lines)
  foreach(_line IN LISTS _ver_lines)
    if(_line MATCHES "^MAJOR=([0-9]+)")
      set(_v_major "${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^MINOR=([0-9]+)")
      set(_v_minor "${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^PATCH=([0-9]+)")
      set(_v_patch "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  set(_version "${_v_major}.${_v_minor}.${_v_patch} (in-tree)")
  # The include dir does not exist until the external project installs; CMake
  # rejects non-existent INTERFACE_INCLUDE_DIRECTORIES at generate time.
  file(MAKE_DIRECTORY "${_prefix}/include")
  ExternalProject_Add(uvpp_openssl_ext
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    SOURCE_DIR "${_src}"
    BINARY_DIR "${_bld}"
    INSTALL_DIR "${_prefix}"
    CONFIGURE_COMMAND "${PERL_EXECUTABLE}" "${_src}/Configure"
      no-shared no-module no-apps no-docs no-tests -fPIC --libdir=lib
      "--prefix=${_prefix}" "--openssldir=${_prefix}/ssl"
    BUILD_COMMAND "${UVPP_OPENSSL_MAKE}" "-j${_jobs}" build_libs
    INSTALL_COMMAND "${UVPP_OPENSSL_MAKE}" install_dev
    BUILD_BYPRODUCTS "${_prefix}/lib/libcrypto.a" "${_prefix}/lib/libssl.a")
  find_package(Threads REQUIRED)
  add_library(OpenSSL::Crypto UNKNOWN IMPORTED GLOBAL)
  set_target_properties(OpenSSL::Crypto PROPERTIES
    IMPORTED_LOCATION "${_prefix}/lib/libcrypto.a"
    INTERFACE_INCLUDE_DIRECTORIES "${_prefix}/include"
    INTERFACE_LINK_LIBRARIES "Threads::Threads;${CMAKE_DL_LIBS}")
  add_library(OpenSSL::SSL UNKNOWN IMPORTED GLOBAL)
  set_target_properties(OpenSSL::SSL PROPERTIES
    IMPORTED_LOCATION "${_prefix}/lib/libssl.a"
    INTERFACE_INCLUDE_DIRECTORIES "${_prefix}/include"
    INTERFACE_LINK_LIBRARIES "OpenSSL::Crypto")
  add_dependencies(OpenSSL::Crypto uvpp_openssl_ext)
  add_dependencies(OpenSSL::SSL uvpp_openssl_ext)
  set(UVPP_OPENSSL_RESOLVED_VERSION "${_version}" CACHE INTERNAL "in-tree OpenSSL version")
  set(UVPP_OPENSSL_RESOLVED_INCLUDE_DIR "${_prefix}/include" CACHE INTERNAL "in-tree OpenSSL include dir")
  set(UVPP_OPENSSL_RESOLVED_LIBDIR "${_prefix}/lib" CACHE INTERNAL "in-tree OpenSSL lib dir")
  set(OPENSSL_FOUND TRUE PARENT_SCOPE)
  set(OPENSSL_VERSION "${_version}" PARENT_SCOPE)
  set(OPENSSL_INCLUDE_DIR "${_prefix}/include" PARENT_SCOPE)
  set(OPENSSL_ROOT_DIR "${_prefix}" PARENT_SCOPE)
  set(OPENSSL_SSL_LIBRARY "${_prefix}/lib/libssl.a" PARENT_SCOPE)
  set(OPENSSL_CRYPTO_LIBRARY "${_prefix}/lib/libcrypto.a" PARENT_SCOPE)
  set(OPENSSL_LIBRARIES "${_prefix}/lib/libssl.a;${_prefix}/lib/libcrypto.a" PARENT_SCOPE)
  set(OPENSSL_SSL_LIBRARIES "${_prefix}/lib/libssl.a" PARENT_SCOPE)
  set(OPENSSL_CRYPTO_LIBRARIES "${_prefix}/lib/libcrypto.a" PARENT_SCOPE)
endfunction()

function(uvpp_find_openssl)
  if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    if(NOT OPENSSL_VERSION AND UVPP_OPENSSL_RESOLVED_VERSION)
      set(OPENSSL_VERSION "${UVPP_OPENSSL_RESOLVED_VERSION}")
    endif()
    if(NOT OPENSSL_INCLUDE_DIR AND UVPP_OPENSSL_RESOLVED_INCLUDE_DIR)
      set(OPENSSL_INCLUDE_DIR "${UVPP_OPENSSL_RESOLVED_INCLUDE_DIR}")
    endif()
    set(OPENSSL_FOUND TRUE PARENT_SCOPE)
    set(OPENSSL_VERSION "${OPENSSL_VERSION}" PARENT_SCOPE)
    set(OPENSSL_INCLUDE_DIR "${OPENSSL_INCLUDE_DIR}" PARENT_SCOPE)
    return()
  endif()
  set(_ossl_src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openssl")
  set(_in_tree FALSE)
  if(UVPP_OPENSSL_PROVIDER STREQUAL "vendored")
    if(NOT EXISTS "${_ossl_src}/Configure")
      message(FATAL_ERROR
        "UVPP_OPENSSL_PROVIDER=vendored needs third_party/openssl/Configure "
        "(run git submodule update --init --recursive third_party/openssl)")
    endif()
    set(_in_tree TRUE)
  elseif(UVPP_OPENSSL_PROVIDER STREQUAL "auto" AND NOT WIN32 AND NOT UVPP_LINK_DEPS_SHARED
         AND EXISTS "${_ossl_src}/Configure")
    set(_in_tree TRUE)
  endif()
  if(_in_tree)
    uvpp_build_openssl_in_tree()
    set(OPENSSL_FOUND TRUE PARENT_SCOPE)
    set(OPENSSL_VERSION "${OPENSSL_VERSION}" PARENT_SCOPE)
    set(OPENSSL_INCLUDE_DIR "${OPENSSL_INCLUDE_DIR}" PARENT_SCOPE)
    set(OPENSSL_ROOT_DIR "${OPENSSL_ROOT_DIR}" PARENT_SCOPE)
    set(OPENSSL_SSL_LIBRARIES "${OPENSSL_SSL_LIBRARIES}" PARENT_SCOPE)
    set(OPENSSL_CRYPTO_LIBRARIES "${OPENSSL_CRYPTO_LIBRARIES}" PARENT_SCOPE)
    message(STATUS "uvpp: OpenSSL ${OPENSSL_VERSION} (in-tree, third_party/openssl)")
    return()
  endif()
  set(_prefer_shared ${UVPP_LINK_DEPS_SHARED})
  if(_prefer_shared)
    set(_order FALSE TRUE)
  else()
    set(_order TRUE FALSE)
  endif()
  foreach(_static IN ITEMS ${_order})
    set(OPENSSL_USE_STATIC_LIBS ${_static})
    find_package(OpenSSL 3.0 COMPONENTS SSL Crypto QUIET)
    if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
      if(_static)
        set(_flavour "static")
      else()
        set(_flavour "shared")
      endif()
      if(_prefer_shared AND _static)
        set(_flavour "static (fallback)")
      elseif(NOT _prefer_shared AND NOT _static)
        set(_flavour "shared (fallback)")
      endif()
      message(STATUS "uvpp: OpenSSL ${OPENSSL_VERSION} (${_flavour})")
      set(OPENSSL_FOUND TRUE PARENT_SCOPE)
      set(OPENSSL_VERSION "${OPENSSL_VERSION}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(OpenSSL_FOUND FALSE PARENT_SCOPE)
endfunction()

# PCDN node block cache: opt-in, needs one of the two SQL engines (block_meta
# lives in the selected SQLite/SQLCipher amalgamation, no silent in-memory
# downgrade).
if(UVPP_PCDN_NODE_CACHE)
  if(NOT UVPP_PLUGIN_STORE_SQLITE AND NOT UVPP_PLUGIN_STORE_SQLCIPHER)
    message(FATAL_ERROR
      "uvpp: UVPP_PCDN_NODE_CACHE=ON requires UVPP_PLUGIN_STORE_SQLITE=ON or "
      "UVPP_PLUGIN_STORE_SQLCIPHER=ON (block_meta lives in the SQL engine).")
  endif()
  target_sources(uvpp PRIVATE src/pcdn/block.cc src/pcdn/cache_source.cc)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_PCDN_NODE_CACHE=1 UVPP_HAS_PCDN_SQLITE=1)
  message(STATUS "uvpp: PCDN node block cache enabled")
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_PCDN_NODE_CACHE=0 UVPP_HAS_PCDN_SQLITE=0)
endif()

# Resolve OpenSSL once, in directory scope, as soon as any module that links it
# is enabled: OPENSSL_VERSION / OPENSSL_INCLUDE_DIR / OPENSSL_* then reach every
# subdirectory (the bundled QUIC libraries run their own find_package(OpenSSL)
# and must see the same install, not a second one from the host).
if(UVPP_TLS OR UVPP_DTLS OR UVPP_FILTER_CRYPTO OR UVPP_PICOQUIC OR UVPP_NGTCP2 OR
   UVPP_PLUGIN_STORE_SQLCIPHER)
  uvpp_find_openssl()
endif()

# ---------------------------------------------------------------------------
# Metadata storage: core abstraction + optional plugins.  Default build only
# registers the memory implementation and never looks for a database library.
# ---------------------------------------------------------------------------
if(NOT UVPP_STORE)
  message(STATUS "uvpp: UVPP_STORE=OFF, store plugins disabled")
  set(UVPP_PLUGIN_STORE_MEMORY OFF)
  set(UVPP_PLUGIN_STORE_SQLITE OFF)
  set(UVPP_PLUGIN_STORE_SQLCIPHER OFF)
endif()
if(UVPP_PLUGIN_STORE_SQLITE AND UVPP_PLUGIN_STORE_SQLCIPHER)
  message(FATAL_ERROR
    "uvpp: UVPP_PLUGIN_STORE_SQLITE and UVPP_PLUGIN_STORE_SQLCIPHER are mutually exclusive; "
    "both export sqlite3_* symbols. Enable exactly one (or neither).")
endif()

if(UVPP_REGISTRY)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_REGISTRY=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_REGISTRY=0)
endif()

if(UVPP_CONFIG)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_CONFIG=1)
  # config 的运行时代码无条件编进库（内存实现），这里只对"用到了 config:: 的测试源"
  # 加开关，避免 OFF 构型里出现空的额外对象文件。
  set(UVPP_CONFIG_TEST_SOURCES tests/unit/config/test_config.cc)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_CONFIG=0)
  set(UVPP_CONFIG_TEST_SOURCES "")
endif()

if(UVPP_STORE)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_STORE=1)
  if(UVPP_PLUGIN_STORE_MEMORY)
    target_sources(uvpp PRIVATE ${UVPP_CORE_STORE_MEMORY_SOURCES})
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_PLUGIN_STORE_MEMORY=1)
  else()
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_PLUGIN_STORE_MEMORY=0)
  endif()
  if(UVPP_PLUGIN_STORE_SQLITE)
    # Vendored SQLite amalgamation (third_party/sqlite3, public domain).  Built
    # straight into uvpp like the KCP file, so it needs no export target.
    set(_uvpp_sql_amalgamation "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3/sqlite3.c")
    if(NOT EXISTS "${_uvpp_sql_amalgamation}")
      message(FATAL_ERROR "uvpp: ${_uvpp_sql_amalgamation} is missing")
    endif()
    target_sources(uvpp PRIVATE ${_uvpp_sql_amalgamation} ${UVPP_CORE_STORE_SQLITE_SOURCES})
    target_include_directories(uvpp SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3")
    target_compile_definitions(uvpp PRIVATE UVPP_STORE_BACKEND_SQLCIPHER=0)
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_PLUGIN_STORE_SQLITE=1 UVPP_HAS_PLUGIN_STORE_SQLCIPHER=0)
    if(MSVC)
      set_source_files_properties("${_uvpp_sql_amalgamation}" PROPERTIES COMPILE_OPTIONS "/W0")
    else()
      set_source_files_properties("${_uvpp_sql_amalgamation}" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    set(UVPP_CONFIG_FIND_STORE "")
    message(STATUS "uvpp: metadata store SQLite plugin enabled (vendored SQLite 3.55.0)")
  elseif(UVPP_PLUGIN_STORE_SQLCIPHER)
    # Vendored SQLCipher amalgamation (third_party/sqlcipher, BSD-style; see
    # LICENSE.txt).  Same C API as SQLite, but the pages are encrypted with
    # OpenSSL's libcrypto, so this branch needs OpenSSL::Crypto.
    set(_uvpp_sql_amalgamation "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlcipher/sqlite3.c")
    if(NOT EXISTS "${_uvpp_sql_amalgamation}")
      message(FATAL_ERROR "uvpp: ${_uvpp_sql_amalgamation} is missing")
    endif()
    uvpp_find_openssl()
    if(NOT TARGET OpenSSL::Crypto)
      message(FATAL_ERROR "UVPP_PLUGIN_STORE_SQLCIPHER=ON needs OpenSSL 3 Crypto (static or shared libraries not found)")
    endif()
    target_sources(uvpp PRIVATE ${_uvpp_sql_amalgamation} ${UVPP_CORE_STORE_SQLITE_SOURCES})
    target_include_directories(uvpp SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlcipher")
    target_link_libraries(uvpp PRIVATE OpenSSL::Crypto)
    target_compile_definitions(uvpp PRIVATE UVPP_STORE_BACKEND_SQLCIPHER=1 SQLITE_HAS_CODEC=1
                                             SQLITE_TEMP_STORE=2
                                             SQLITE_EXTRA_INIT=sqlcipher_extra_init
                                             SQLITE_EXTRA_SHUTDOWN=sqlcipher_extra_shutdown)
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_PLUGIN_STORE_SQLITE=0 UVPP_HAS_PLUGIN_STORE_SQLCIPHER=1)
    if(MSVC)
      set_source_files_properties("${_uvpp_sql_amalgamation}" PROPERTIES COMPILE_OPTIONS "/W0")
    else()
      set_source_files_properties("${_uvpp_sql_amalgamation}" PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    set(UVPP_CONFIG_FIND_STORE "")
    message(STATUS "uvpp: metadata store SQLCipher plugin enabled (vendored SQLCipher 4.22.0, OpenSSL)")
  else()
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_PLUGIN_STORE_SQLITE=0 UVPP_HAS_PLUGIN_STORE_SQLCIPHER=0)
  endif()
else()
  target_compile_definitions(uvpp PUBLIC
    UVPP_HAS_STORE=0 UVPP_HAS_PLUGIN_STORE_MEMORY=0 UVPP_HAS_PLUGIN_STORE_SQLITE=0 UVPP_HAS_PLUGIN_STORE_SQLCIPHER=0)
endif()
if(NOT DEFINED UVPP_CONFIG_FIND_STORE)
  set(UVPP_CONFIG_FIND_STORE "")
endif()


# Forward error correction: pure arithmetic over GF(256), no dependency, so it is
# on by default - but it is still one switch away from leaving the build entirely.
if(UVPP_TRANSPORT_MANAGER)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_MANAGER_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_MANAGER=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_MANAGER=0)
endif()

if(UVPP_TRANSPORT_NEGOTIATE)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_NEGOTIATE_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_NEGOTIATE=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_NEGOTIATE=0)
endif()

if(UVPP_TRANSPORT_ADAPTERS)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_ADAPTERS_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_ADAPTERS=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_ADAPTERS=0)
endif()

if(UVPP_TRANSPORT_MULTIPATH)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_MULTIPATH_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_MULTIPATH=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_MULTIPATH=0)
endif()

if(UVPP_TRANSPORT_METRICS)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_METRICS_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_METRICS=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_METRICS=0)
endif()

if(UVPP_TRANSPORT_POLICY)
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_POLICY_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_POLICY=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSPORT_POLICY=0)
endif()

if(UVPP_TRANSFER_RANGE)
  target_sources(uvpp PRIVATE ${UVPP_PCDN_TRANSFER_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSFER_RANGE=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TRANSFER_RANGE=0)
endif()

if(UVPP_DISCOVERY)
  target_sources(uvpp PRIVATE ${UVPP_SIGNALING_DISCOVERY_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_DISCOVERY=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_DISCOVERY=0)
endif()

if(UVPP_TAP)
  target_sources(uvpp PRIVATE ${UVPP_RESILIENCE_TAP_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TAP=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TAP=0)
endif()

if(UVPP_SIGNAL_CHANNEL)
  target_sources(uvpp PRIVATE ${UVPP_SIGNALING_CHANNEL_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_SIGNAL_CHANNEL=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_SIGNAL_CHANNEL=0)
endif()

if(UVPP_RPC)
  target_sources(uvpp PRIVATE ${UVPP_RPC_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_RPC=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_RPC=0)
endif()

# Optional store clients (PLAN-REDIS / PLAN-POSTGRES). OFF by default: no source
# is compiled, no third-party include path is added, and no uvpp::store::redis
# symbol exists in the archive. Their public headers are standalone (the RESP2
# codec is header-only), so tests keep compiling with the option OFF.
if(UVPP_REDIS)
  if(UVPP_STORE_REDIS_SOURCES)
    target_sources(uvpp PRIVATE ${UVPP_STORE_REDIS_SOURCES})
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_REDIS=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_REDIS=0)
endif()


# ---------------------------------------------------------------------------
# PostgreSQL client (libpq): the optional store backend behind UVPP_POSTGRES.
# Same provider switch as OpenSSL and zlib: `auto` builds libpq from the
# third_party/postgresql submodule in tree (upstream ships no CMake build, so
# its Configure + `make -C src/interfaces/libpq` run through ExternalProject)
# when make is available on a POSIX host; `system` uses find_package(PostgreSQL
# 14); `vendored` makes the submodule mandatory.  PostgreSQL is built from a Git
# checkout here, which upstream requires bison + flex for, and libpq is
# configured --with-ssl=openssl against the same OpenSSL the rest of uvpp uses
# so sslmode keeps working.  Either provider ends up as PostgreSQL::PostgreSQL.
# ---------------------------------------------------------------------------
set(UVPP_POSTGRES_PROVIDER "auto" CACHE STRING
  "Where libpq comes from: auto | vendored | system (auto = in-tree third_party/postgresql submodule on POSIX hosts with make, else find_package(PostgreSQL 14))")
set_property(CACHE UVPP_POSTGRES_PROVIDER PROPERTY STRINGS auto vendored system)
set(UVPP_POSTGRES_JOBS "" CACHE STRING
  "Parallel jobs for the in-tree libpq build (empty = host CPU count)")
set(UVPP_POSTGRES_BISON "" CACHE FILEPATH
  "bison for the in-tree libpq configure step (empty = find on PATH; a Git checkout of PostgreSQL requires bison even for libpq)")
set(UVPP_POSTGRES_FLEX "" CACHE FILEPATH
  "flex for the in-tree libpq configure step (empty = find on PATH)")

# PostgreSQL's configure refuses to run on a Git checkout without bison and flex
# (it assumes the grammar/scanner sources may need regenerating).  libpq itself
# never invokes them, but the requirement is unconditional, so locate them first
# and let callers decide between the in-tree build and the system fallback.
# Returns the directories to prepend to PATH in uvpp_postgres_tool_dirs.
function(uvpp_postgres_find_toolchain out_ready out_dirs)
  set(_dirs "")
  set(_ready TRUE)
  foreach(_tool IN ITEMS bison flex)
    string(TOUPPER "${_tool}" _upper)
    set(_hint "${UVPP_POSTGRES_${_upper}}")
    if(_hint)
      if(NOT EXISTS "${_hint}")
        message(FATAL_ERROR "UVPP_POSTGRES_${_upper}=${_hint} does not exist")
      endif()
      get_filename_component(_d "${_hint}" DIRECTORY)
      list(APPEND _dirs "${_d}")
    else()
      find_program(UVPP_POSTGRES_${_upper}_PROGRAM NAMES ${_tool})
      if(UVPP_POSTGRES_${_upper}_PROGRAM)
        get_filename_component(_d "${UVPP_POSTGRES_${_upper}_PROGRAM}" DIRECTORY)
        list(APPEND _dirs "${_d}")
      else()
        set(_ready FALSE)
      endif()
    endif()
  endforeach()
  if(_dirs)
    list(REMOVE_DUPLICATES _dirs)
  endif()
  set(${out_ready} ${_ready} PARENT_SCOPE)
  set(${out_dirs} "${_dirs}" PARENT_SCOPE)
endfunction()

function(uvpp_build_postgres_in_tree)
  if(TARGET uvpp_postgres_ext)
    return()
  endif()
  include(ExternalProject)
  include(ProcessorCount)
  set(_src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/postgresql")
  set(_bld "${CMAKE_BINARY_DIR}/third_party/postgresql-build")
  find_program(UVPP_POSTGRES_MAKE NAMES gmake make)
  if(NOT UVPP_POSTGRES_MAKE)
    message(FATAL_ERROR "in-tree PostgreSQL needs make")
  endif()
  set(_jobs "${UVPP_POSTGRES_JOBS}")
  if(_jobs STREQUAL "")
    ProcessorCount(_jobs)
  endif()
  set(_version "")
  file(STRINGS "${_src}/configure.ac" _pg_ver_lines REGEX "^AC_INIT")
  foreach(_line IN LISTS _pg_ver_lines)
    if(_line MATCHES "AC_INIT\\(\\[PostgreSQL\\], \\[([0-9.]+)\\]")
      set(_version "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  # libpq links the same OpenSSL the rest of uvpp links (one crypto stack).
  uvpp_find_openssl()
  if(NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
    message(FATAL_ERROR "in-tree libpq needs OpenSSL 3 to configure --with-ssl=openssl")
  endif()
  find_package(Threads REQUIRED)
  set(_ossl_include "")
  foreach(_t IN ITEMS OpenSSL::SSL OpenSSL::Crypto)
    get_target_property(_incs ${_t} INTERFACE_INCLUDE_DIRECTORIES)
    if(_incs)
      list(APPEND _ossl_include ${_incs})
    endif()
  endforeach()
  list(REMOVE_DUPLICATES _ossl_include)
  set(_cflags "")
  foreach(_i IN LISTS _ossl_include)
    string(APPEND _cflags " -I${_i}")
  endforeach()
  get_target_property(_ssl_loc OpenSSL::SSL IMPORTED_LOCATION)
  get_target_property(_crypto_loc OpenSSL::Crypto IMPORTED_LOCATION)
  set(_ldflags "")
  foreach(_l IN ITEMS "${_ssl_loc}" "${_crypto_loc}")
    if(_l)
      get_filename_component(_d "${_l}" DIRECTORY)
      string(APPEND _ldflags " -L${_d}")
    endif()
  endforeach()
  # Generated headers land here at build time; CMake wants the dir to exist now.
  file(MAKE_DIRECTORY "${_bld}/src/include")
  uvpp_postgres_find_toolchain(_tools_ready _tool_dirs)
  if(NOT _tools_ready)
    message(FATAL_ERROR
      "the in-tree libpq build needs bison and flex (PostgreSQL's configure "
      "requires them for any Git checkout, even though libpq sources are not "
      "regenerated); install them, point UVPP_POSTGRES_BISON/UVPP_POSTGRES_FLEX "
      "at their binaries, or use -DUVPP_POSTGRES_PROVIDER=system")
  endif()
  set(_extra_env "")
  if(_tool_dirs)
    string(REPLACE ";" ":" _tool_path "${_tool_dirs}")
    list(APPEND _extra_env "PATH=${_tool_path}:$ENV{PATH}")
  endif()
  ExternalProject_Add(uvpp_postgres_ext
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    SOURCE_DIR "${_src}"
    BINARY_DIR "${_bld}"
    CONFIGURE_COMMAND "${CMAKE_COMMAND}" -E env
      "CPPFLAGS=${_cflags}" "LDFLAGS=${_ldflags}" ${_extra_env}
      "${_src}/configure" "--prefix=${CMAKE_BINARY_DIR}/third_party/postgresql-install"
      --disable-shared --without-readline --without-zlib --without-icu --with-ssl=openssl
    # make-level 0 matters: PostgreSQL only generates its shared headers
    # (src/include/utils/errcodes.h and friends, which src/port needs) from a
    # top-level make, and CMake exports MAKELEVEL/MAKEFLAGS into recipes, which
    # would make this invocation look like a sub-make and skip that step.
    # Only the static archive is built: libpq's shlib target runs a
    # "libpq must not call exit()" nm check that a plain glibc build trips over
    # (pthread_exit matches its grep), and uvpp links the archive anyway;
    # submake-libpgport is what produces libpgcommon.a / libpgport.a.
    BUILD_COMMAND "${CMAKE_COMMAND}" -E env
      --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
      "${UVPP_POSTGRES_MAKE}" "-C" "src/interfaces/libpq" "-j${_jobs}"
      submake-libpgport libpq.a
    INSTALL_COMMAND ""
    BUILD_BYPRODUCTS
      "${_bld}/src/interfaces/libpq/libpq.a"
      "${_bld}/src/common/libpgcommon_shlib.a"
      "${_bld}/src/port/libpgport.a")
  if(TARGET uvpp_openssl_ext)
    add_dependencies(uvpp_postgres_ext uvpp_openssl_ext)
  endif()
  # The static libpq archive carries unresolved references into PostgreSQL's
  # own support archives.  It has to be libpgcommon_shlib.a, not libpgcommon.a:
  # the latter is compiled with -DUSE_PRIVATE_ENCODING_FUNCS and only exports
  # pg_encoding_to_char_private / pg_char_to_encoding_private, while libpq calls
  # the public names (that is also what the shared libpq links against).
  # libpgport supplies strlcpy, pg_get_encoding_from_locale and friends.
  add_library(PostgreSQL::PostgreSQL UNKNOWN IMPORTED GLOBAL)
  set_target_properties(PostgreSQL::PostgreSQL PROPERTIES
    IMPORTED_LOCATION "${_bld}/src/interfaces/libpq/libpq.a"
    INTERFACE_INCLUDE_DIRECTORIES "${_src}/src/interfaces/libpq;${_src}/src/include;${_bld}/src/include"
    INTERFACE_LINK_LIBRARIES "${_bld}/src/common/libpgcommon_shlib.a;${_bld}/src/port/libpgport.a;OpenSSL::SSL;OpenSSL::Crypto;Threads::Threads;${CMAKE_DL_LIBS};m")
  add_dependencies(PostgreSQL::PostgreSQL uvpp_postgres_ext)
  set(PostgreSQL_FOUND TRUE PARENT_SCOPE)
  set(PostgreSQL_VERSION_STRING "${_version} (in-tree)" PARENT_SCOPE)
endfunction()

function(uvpp_find_postgresql)
  if(TARGET PostgreSQL::PostgreSQL)
    set(PostgreSQL_FOUND TRUE PARENT_SCOPE)
    set(PostgreSQL_VERSION_STRING "${PostgreSQL_VERSION_STRING}" PARENT_SCOPE)
    return()
  endif()
  set(_pg_src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/postgresql")
  set(_in_tree FALSE)
  if(UVPP_POSTGRES_PROVIDER STREQUAL "vendored")
    if(NOT EXISTS "${_pg_src}/configure")
      message(FATAL_ERROR
        "UVPP_POSTGRES_PROVIDER=vendored needs third_party/postgresql/configure "
        "(run git submodule update --init --recursive third_party/postgresql)")
    endif()
    set(_in_tree TRUE)
  elseif(UVPP_POSTGRES_PROVIDER STREQUAL "auto" AND NOT WIN32 AND EXISTS "${_pg_src}/configure")
    uvpp_postgres_find_toolchain(_tools_ready _tool_dirs)
    if(_tools_ready)
      set(_in_tree TRUE)
    else()
      message(STATUS
        "uvpp: third_party/postgresql present but bison/flex not found; falling "
        "back to a system libpq (set UVPP_POSTGRES_BISON/UVPP_POSTGRES_FLEX or "
        "-DUVPP_POSTGRES_PROVIDER=vendored to build in-tree)")
    endif()
  endif()
  if(_in_tree)
    uvpp_build_postgres_in_tree()
    message(STATUS "uvpp: libpq ${PostgreSQL_VERSION_STRING} (in-tree, third_party/postgresql)")
    set(PostgreSQL_FOUND TRUE PARENT_SCOPE)
    set(PostgreSQL_VERSION_STRING "${PostgreSQL_VERSION_STRING}" PARENT_SCOPE)
    return()
  endif()
  find_package(PostgreSQL 14 REQUIRED)
  set(PostgreSQL_FOUND TRUE PARENT_SCOPE)
  set(PostgreSQL_VERSION_STRING "${PostgreSQL_VERSION_STRING}" PARENT_SCOPE)
endfunction()


if(UVPP_POSTGRES)
  # libpq is the one new third-party dependency; the public headers never include
  # libpq-fe.h (they forward-declare struct pg_conn / struct pg_result), so a
  # consumer with UVPP_POSTGRES=OFF is not dragged into it.
  uvpp_find_postgresql()
  if(UVPP_STORE_POSTGRES_SOURCES)
    target_sources(uvpp PRIVATE ${UVPP_STORE_POSTGRES_SOURCES})
  endif()
  if(UVPP_PCDN_POSTGRES_PORT_SOURCES)
    target_sources(uvpp PRIVATE ${UVPP_PCDN_POSTGRES_PORT_SOURCES})
  endif()
  target_link_libraries(uvpp PRIVATE PostgreSQL::PostgreSQL)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_POSTGRES=1)
  message(STATUS "uvpp: PostgreSQL client enabled (libpq ${PostgreSQL_VERSION_STRING})")
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_POSTGRES=0)
endif()

# Shared Protobuf control-plane layer (PLAN-PROTOBUF §11). OFF by default: no
# source is compiled, no protobuf include path is added, and no uvpp::proto
# symbol exists in the archive. When ON, protoc turns proto/uvpp/v1/*.proto
# into LITE_RUNTIME C++ under ${CMAKE_CURRENT_BINARY_DIR}/proto_gen and
# uvpp::proto (envelope helpers + MessageRegistry) joins the library.
if(UVPP_PROTOBUF)
  target_sources(uvpp PRIVATE ${UVPP_PROTO_SOURCES})
  target_include_directories(uvpp SYSTEM PUBLIC
    $<BUILD_INTERFACE:${UVPP_PROTO_GENERATED_DIR}>)
  if(UVPP_PROTOBUF_PROVIDER_RESOLVED STREQUAL "vendored")
    # The in-tree protobuf-lite target is installed in the same export set as
    # uvpp (see the install block below), so the exported uvpp target refers to
    # uvpp::libprotobuf-lite and needs no find_dependency(Protobuf).
    target_link_libraries(uvpp PUBLIC protobuf::libprotobuf-lite)
  else()
    target_link_libraries(uvpp PUBLIC protobuf::libprotobuf-lite)
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_PROTOBUF=1)
  if(UVPP_PROTO_SOURCES)
    target_sources(uvpp PRIVATE ${UVPP_PROTO_WIRE_SOURCES})
  endif()
  if(UVPP_PROTOBUF_PROVIDER_RESOLVED STREQUAL "vendored")
    set(UVPP_CONFIG_FIND_PROTOBUF "")
  else()
    set(UVPP_CONFIG_FIND_PROTOBUF "find_dependency(Protobuf)")
  endif()
  if(UVPP_WIRE_PROTOBUF)
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_WIRE_PROTOBUF=1)
    message(STATUS "uvpp: registry/config values use protobuf (UVPP_WIRE_PROTOBUF=ON)")
  else()
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_WIRE_PROTOBUF=0)
    message(STATUS "uvpp: registry/config values use the legacy text codec (UVPP_WIRE_PROTOBUF=OFF)")
  endif()
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_PROTOBUF=0)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_WIRE_PROTOBUF=0)
  set(UVPP_CONFIG_FIND_PROTOBUF "")
  if(UVPP_WIRE_PROTOBUF)
    message(STATUS "uvpp: UVPP_WIRE_PROTOBUF ignored (UVPP_PROTOBUF=OFF)")
  endif()
endif()


if(UVPP_FEC)
  target_sources(uvpp PRIVATE ${UVPP_RESILIENCE_FEC_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_FEC=1)
endif()

# KCP: the ARQ state machine over a lossy datagram pipe. The protocol itself is
# the vendored ikcp (MIT, see third_party/kcp/README.md) - uvpp contributes the
# socket-free wrapper, the kcptun tuning presets and the backpressure accounting.
# OFF removes both the vendored C file and uvpp/kcp.h's implementation entirely.
if(UVPP_KCP)
  # Compiled straight into uvpp (a separate static lib would have to join the
  # export set, and it is not part of the public interface at all).
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_KCP_SOURCES})
  target_include_directories(uvpp SYSTEM PRIVATE third_party/kcp)
  # Vendored upstream code: build it as-is, but keep its warnings out of our log.
  if(MSVC)
    set_source_files_properties(third_party/kcp/ikcp.c PROPERTIES COMPILE_OPTIONS "/W0")
  else()
    set_source_files_properties(third_party/kcp/ikcp.c PROPERTIES COMPILE_OPTIONS "-w")
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP=1)
  if(UVPP_KCP_CONV_MIGRATION)
    target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_KCP_MIGRATION_SOURCES})
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP_CONV_MIGRATION=1)
  else()
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP_CONV_MIGRATION=0)
  endif()
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP_CONV_MIGRATION=0)
endif()

# Unified P2P negotiation (UVNP message layer, deterministic selection, signaling
# transport race). The transport adapters are independently switchable: QUIC
# requires the msquic transport (removed), TLS-TCP requires UVPP_TLS, and KCP's built-in optional
# FEC layer is compiled with UVPP_KCP_FEC (runtime opt-in per session).
if(UVPP_P2P_NEGOTIATION)
  target_sources(uvpp PRIVATE ${UVPP_P2P_NEGOTIATION_SOURCES} ${UVPP_SIGNALING_P2P_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_NEGOTIATION=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_NEGOTIATION=0)
endif()
set(_uvpp_p2p_crypto_available FALSE)
if(UVPP_P2P_NEGOTIATION AND UVPP_P2P_CRYPTO AND (UVPP_TLS OR UVPP_FILTER_CRYPTO))
  set(_uvpp_p2p_crypto_available TRUE)
  target_sources(uvpp PRIVATE ${UVPP_P2P_CRYPTO_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_CRYPTO=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_CRYPTO=0)
endif()
if(UVPP_P2P_NEGOTIATION AND UVPP_P2P_PROTOBUF_WIRE)
  target_sources(uvpp PRIVATE ${UVPP_P2P_SIGNALING_WIRE_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_PROTOBUF_WIRE=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_PROTOBUF_WIRE=0)
endif()
set(_uvpp_p2p_udp_available FALSE)
if(UVPP_P2P_NEGOTIATION AND UVPP_P2P_UDP)
  set(_uvpp_p2p_udp_available TRUE)
  target_sources(uvpp PRIVATE ${UVPP_P2P_UDP_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_UDP=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_UDP=0)
endif()
if(_uvpp_p2p_udp_available AND UVPP_P2P_MULTI_SOCKET)
  target_sources(uvpp PRIVATE ${UVPP_P2P_MULTI_SOCKET_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_MULTI_SOCKET=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_MULTI_SOCKET=0)
endif()
if(_uvpp_p2p_udp_available AND UVPP_P2P_KCP AND UVPP_KCP AND UVPP_KCP_CONV_MIGRATION)
  target_sources(uvpp PRIVATE ${UVPP_P2P_KCP_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_KCP=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_KCP=0)
endif()
# The msquic transport and its dedicated-socket adapter are gone, so there is no
# P2P QUIC switch to flip: QUIC availability is exactly "a QUIC backend is
# compiled in" (UVPP_PICOQUIC / UVPP_NGTCP2), see UVPP_HAS_PICOQUIC/NGTCP2.
if(UVPP_P2P_NEGOTIATION AND UVPP_P2P_TCP AND UVPP_TLS)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_TCP=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_TCP=0)
endif()
if(_uvpp_p2p_udp_available AND UVPP_P2P_KCP AND UVPP_KCP AND UVPP_KCP_CONV_MIGRATION
   AND UVPP_KCP_FEC)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP_FEC=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_KCP_FEC=0)
endif()
if(UVPP_P2P_RELAY)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_RELAY=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_RELAY=0)
endif()

# HTTP/1.1 and WebSocket: head/body framing and frame codec. Message layers only -
# they never touch a socket themselves, so nothing here needs a dependency.
if(UVPP_HTTP)
  target_sources(uvpp PRIVATE ${UVPP_WEB_HTTP_SOURCES} ${UVPP_PLATFORM_URL_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_HTTP=1)
endif()
# Signaling Redis media (sig:session / sig:conn): compiled only with UVPP_REDIS=ON.
if(UVPP_REDIS)
  target_sources(uvpp PRIVATE ${UVPP_SIGNALING_REDIS_SOURCES})
endif()

# Browser signaling access (WSS gateway, signaling_wss.h): needs the WebSocket
# codec (UVPP_HTTP) and the Stream adapter that wraps ws::Connection.
if(UVPP_HTTP AND UVPP_TRANSPORT_ADAPTERS)
  target_sources(uvpp PRIVATE ${UVPP_SIGNALING_WSS_SOURCES})
endif()

# Optional external-service adapters (PLAN-INTEGRATIONS). OFF by default: no
# source compiled and no uvpp::integrations symbol in the archive.
if(UVPP_INTEGRATIONS AND NOT UVPP_HTTP)
  message(FATAL_ERROR
    "uvpp: UVPP_INTEGRATIONS=ON requires UVPP_HTTP=ON (the service clients are built on web::Client).")
endif()
if(UVPP_INTEGRATIONS)
  # JSON parsing is backed by simdjson (third_party/simdjson, v5.6.0). The
  # single-header translation unit is compiled straight into uvpp so no extra
  # build target, exported dependency or public simdjson header is needed.
  set(_uvpp_simdjson_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/simdjson/singleheader")
  if(NOT EXISTS "${_uvpp_simdjson_dir}/simdjson.cpp")
    message(FATAL_ERROR
      "uvpp: UVPP_INTEGRATIONS=ON needs third_party/simdjson/singleheader/simdjson.cpp "
      "(run git submodule update --init third_party/simdjson)")
  endif()
  target_sources(uvpp PRIVATE ${UVPP_INTEGRATIONS_SOURCES} "${_uvpp_simdjson_dir}/simdjson.cpp")
  target_include_directories(uvpp SYSTEM PRIVATE "${_uvpp_simdjson_dir}")
  target_compile_definitions(uvpp PRIVATE SIMDJSON_EXCEPTIONS=0)
  if(MSVC)
    set_source_files_properties("${_uvpp_simdjson_dir}/simdjson.cpp"
      PROPERTIES COMPILE_OPTIONS "/W0")
  else()
    set_source_files_properties("${_uvpp_simdjson_dir}/simdjson.cpp"
      PROPERTIES COMPILE_OPTIONS "-w")
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_INTEGRATIONS=1)
else()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_INTEGRATIONS=0)
endif()

# Asynchronous DNS: one platform translation unit per build. The Apple one is a
# CFNetwork translation unit, the Windows one needs ws2tcpip.h and the thread
# pool flavour builds everywhere (it is also the fallback and always linked, so
# a native backend that cannot start still leaves a working Resolver).
if(UVPP_DNS)
  target_sources(uvpp PRIVATE ${UVPP_PLATFORM_DNS_SOURCES})
  if(UVPP_DNS_NATIVE_ASYNC AND WIN32)
    target_sources(uvpp PRIVATE ${UVPP_PLATFORM_DNS_WINDOWS_SOURCES})
    target_compile_definitions(uvpp PRIVATE UVPP_DNS_WINDOWS=1)
  elseif(UVPP_DNS_NATIVE_ASYNC AND APPLE)
    target_sources(uvpp PRIVATE ${UVPP_PLATFORM_DNS_APPLE_SOURCES})
    target_compile_definitions(uvpp PRIVATE UVPP_DNS_APPLE=1)
    find_library(UVPP_CFNETWORK_FRAMEWORK CFNetwork REQUIRED)
    find_library(UVPP_COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(uvpp PRIVATE ${UVPP_CFNETWORK_FRAMEWORK} ${UVPP_COREFOUNDATION_FRAMEWORK})
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_DNS=1)
endif()

# Asynchronous filesystem access: a single translation unit, no platform
# specific code, so it builds everywhere libuv builds.
if(UVPP_FS)
  target_sources(uvpp PRIVATE ${UVPP_PLATFORM_FS_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_FS=1)
endif()

# Optional third-party libraries follow UVPP_LINK_DEPS_SHARED too. When the
# requested flavour is not installed we fall back to the other one rather than
# failing configure; on Apple a shared uvpp falls back to shared optional
# libraries because Mach-O has no --exclude-libs and static archive symbols
# cannot be reliably stripped from the dynamic export table.

set(UVPP_ZLIB_PROVIDER "auto" CACHE STRING
  "Where zlib comes from: auto | vendored | system (auto = third_party/zlib-ng submodule, else system)")
set_property(CACHE UVPP_ZLIB_PROVIDER PROPERTY STRINGS auto vendored system)
set(UVPP_ZLIB_PREFIX "" CACHE PATH
  "Explicit zlib install prefix (overrides auto/system discovery; rarely needed now \
that zlib-ng is the default in-tree dependency).")

function(uvpp_find_zlib)
  # zlib-ng is the canonical compressor: a zlib-ABI-compatible drop-in with
  # SIMD-optimised deflate/inflate and a native CMake build.  It lives in
  # third_party/zlib-ng as a git submodule and is compiled in tree by default,
  # the same way libuv and the QUIC libraries are.
  if(NOT UVPP_ZLIB_PROVIDER STREQUAL "system" AND NOT UVPP_ZLIB_PREFIX AND
     EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib-ng/CMakeLists.txt")
    set(_uvpp_saved_build_shared_libs "${BUILD_SHARED_LIBS}")
    if(UVPP_LINK_DEPS_SHARED)
      set(BUILD_SHARED_LIBS ON)
    else()
      set(BUILD_SHARED_LIBS OFF)
    endif()
    set(_uvpp_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF)
    set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
    set(ZLIB_ALIASES ON CACHE BOOL "" FORCE)
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib-ng"
                     "${CMAKE_BINARY_DIR}/third_party/zlib-ng" EXCLUDE_FROM_ALL)
    set(BUILD_TESTING "${_uvpp_saved_build_testing}")
    set(BUILD_SHARED_LIBS "${_uvpp_saved_build_shared_libs}")
    if(TARGET zlib-ng)
      set_target_properties(zlib-ng PROPERTIES POSITION_INDEPENDENT_CODE ON)
      if(NOT TARGET ZLIB::ZLIB)
        add_library(ZLIB::ZLIB ALIAS zlib-ng)
      endif()
    endif()
    message(STATUS "uvpp: zlib from third_party/zlib-ng (in-tree, zlib-compatible)")
    set(ZLIB_FOUND TRUE PARENT_SCOPE)
    set(ZLIB_VERSION_STRING "zlib-ng 2.3.3 (in-tree)" PARENT_SCOPE)
    return()
  endif()
  if(UVPP_ZLIB_PROVIDER STREQUAL "vendored")
    message(FATAL_ERROR
      "UVPP_ZLIB_PROVIDER=vendored needs third_party/zlib-ng/CMakeLists.txt "
      "(run git submodule update --init third_party/zlib-ng)")
  endif()
  # An explicit prefix wins over any discovery: a drop-in zlib is a build choice,
  # not something to be guessed from the environment. `find_package` cannot be
  # asked to prefer it, because CMake's bundled FindZLIB module takes precedence
  # over an installed config package unless every package in the project is
  # switched to config mode.
  if(UVPP_ZLIB_PREFIX)
    find_path(_uvpp_zlib_include NAMES zlib.h
              PATHS "${UVPP_ZLIB_PREFIX}/include" NO_DEFAULT_PATH)
    find_library(_uvpp_zlib_library NAMES z libz zlib
                 PATHS "${UVPP_ZLIB_PREFIX}/lib" "${UVPP_ZLIB_PREFIX}/lib64" NO_DEFAULT_PATH)
    if(NOT _uvpp_zlib_include OR NOT _uvpp_zlib_library)
      message(FATAL_ERROR "UVPP_ZLIB_PREFIX=${UVPP_ZLIB_PREFIX} does not contain "
                          "include/zlib.h and lib/libz.a")
    endif()
    if(NOT TARGET ZLIB::ZLIB)
      add_library(ZLIB::ZLIB UNKNOWN IMPORTED)
      set_target_properties(ZLIB::ZLIB PROPERTIES
        IMPORTED_LOCATION "${_uvpp_zlib_library}"
        INTERFACE_INCLUDE_DIRECTORIES "${_uvpp_zlib_include}")
    endif()
    message(STATUS "uvpp: zlib from UVPP_ZLIB_PREFIX (${_uvpp_zlib_library})")
    set(ZLIB_FOUND TRUE PARENT_SCOPE)
    set(ZLIB_VERSION_STRING "custom (UVPP_ZLIB_PREFIX)" PARENT_SCOPE)
    return()
  endif()
  set(_prefer_shared ${UVPP_LINK_DEPS_SHARED})
  if(APPLE AND _uvpp_shared AND NOT _prefer_shared)
    message(STATUS "uvpp: shared uvpp on Apple falls back to shared zlib "
                   "(static archive symbols cannot be hidden reliably)")
    set(_prefer_shared ON)
  endif()
  if(_prefer_shared)
    set(_order FALSE TRUE)
  else()
    set(_order TRUE FALSE)
  endif()
  foreach(_static IN ITEMS ${_order})
    set(ZLIB_USE_STATIC_LIBS ${_static})
    if(NOT WIN32)
      set(_saved_suffixes "${CMAKE_FIND_LIBRARY_SUFFIXES}")
      if(_static)
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${CMAKE_STATIC_LIBRARY_SUFFIX}")
      else()
        set(CMAKE_FIND_LIBRARY_SUFFIXES "${CMAKE_SHARED_LIBRARY_SUFFIX}")
      endif()
    endif()
    find_package(ZLIB QUIET)
    if(NOT WIN32)
      set(CMAKE_FIND_LIBRARY_SUFFIXES "${_saved_suffixes}")
    endif()
    if(TARGET ZLIB::ZLIB)
      if(_static)
        set(_flavour "static")
      else()
        set(_flavour "shared")
      endif()
      if(_prefer_shared AND _static)
        set(_flavour "static (fallback)")
      elseif(NOT _prefer_shared AND NOT _static)
        set(_flavour "shared (fallback)")
      endif()
      message(STATUS "uvpp: zlib ${ZLIB_VERSION_STRING} (${_flavour})")
      set(ZLIB_FOUND TRUE PARENT_SCOPE)
      set(ZLIB_VERSION_STRING "${ZLIB_VERSION_STRING}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  set(ZLIB_FOUND FALSE PARENT_SCOPE)
endfunction()

# TLS: the one optional external dependency. Off by default so the core stays
# dependency-free; when on, the public header still does not include OpenSSL
# (TLS state is a pimpl), which keeps the include graph and the ABI small - the
# link requirement is all a consumer inherits.
if(UVPP_DTLS AND NOT UVPP_TLS)
  message(FATAL_ERROR "UVPP_DTLS=ON needs UVPP_TLS=ON (OpenSSL 3)")
endif()
if(UVPP_TLS)
  uvpp_find_openssl()
  if(NOT OPENSSL_FOUND)
    message(FATAL_ERROR "UVPP_TLS=ON needs OpenSSL 3 (static or shared libraries not found)")
  endif()
  target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_TLS_SOURCES})
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_TLS=1)
  target_link_libraries(uvpp PRIVATE OpenSSL::SSL OpenSSL::Crypto)
  if(UVPP_DTLS)
    target_sources(uvpp PRIVATE ${UVPP_TRANSPORT_DTLS_SOURCES})
    target_compile_definitions(uvpp PUBLIC UVPP_HAS_DTLS=1)
    message(STATUS "uvpp: DTLS enabled (OpenSSL ${OPENSSL_VERSION})")
  endif()
  set(UVPP_CONFIG_FIND_OPENSSL "find_dependency(OpenSSL 3.0 COMPONENTS SSL Crypto)")
  message(STATUS "uvpp: TLS enabled (OpenSSL ${OPENSSL_VERSION})")
else()
  set(UVPP_CONFIG_FIND_OPENSSL "")
endif()

# ---------------------------------------------------------------------------
# QUIC data-plane backends: picoquic and ngtcp2
# ---------------------------------------------------------------------------
# Both are "no socket" QUIC stacks: uvpp feeds them datagrams from the shared
# UdpMainSocket and sends whatever they emit, so they coexist with STUN and KCP
# on one port.  Off by default; the msquic-based QUIC transport is gone, so
# these two are the only QUIC code in the tree.
#
# TLS: one stack for both backends and for uvpp itself.  picotls
# (picotls-core + picotls-openssl) is built against OpenSSL 3, the same library
# UVPP_TLS links; picoquic uses picotls directly and ngtcp2 uses it through
# libngtcp2_crypto_picotls.  ngtcp2's own OpenSSL backend needs OpenSSL 3.5+
# and its BoringSSL backend would drag in a second TLS library, so neither is
# used.
#
# Sources: h2o/picotls, private-octopus/picoquic and ngtcp2/ngtcp2 are git
# submodules under third_party/.  When they are checked out
# (`git submodule update --init --recursive`) the blocks below build them in
# tree, so nothing has to be installed first.  If they are absent, the old
# prebuilt-prefix discovery (UVPP_PICOQUIC_ROOT / UVPP_NGTCP2_ROOT and the
# -DUVPP_*_INCLUDE_DIR / _LIBRARY variables) is used instead.
if(UVPP_PICOQUIC OR UVPP_NGTCP2)
  if(NOT TARGET OpenSSL::SSL OR NOT TARGET OpenSSL::Crypto)
    uvpp_find_openssl()
    if(NOT OPENSSL_FOUND)
      message(FATAL_ERROR
        "UVPP_PICOQUIC/UVPP_NGTCP2=ON need OpenSSL 3 (the TLS library UVPP_TLS uses)")
    endif()
  endif()
  set(_uvpp_third_party "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
  set(UVPP_QUIC_IN_TREE OFF)
  if(EXISTS "${_uvpp_third_party}/picotls/CMakeLists.txt"
     AND EXISTS "${_uvpp_third_party}/picoquic/CMakeLists.txt"
     AND EXISTS "${_uvpp_third_party}/ngtcp2/CMakeLists.txt")
    set(UVPP_QUIC_IN_TREE ON)
  endif()

  if(UVPP_QUIC_IN_TREE)
    if(NOT EXISTS "${_uvpp_third_party}/picotls/deps/picotest/picotest.c")
      message(FATAL_ERROR
        "third_party/picotls is missing its deps/picotest submodule; run "
        "`git submodule update --init --recursive` in the uvpp checkout.")
    endif()

    # picoquic pulls picotls in through FetchContent; point that at the
    # submodule so nothing is downloaded and both backends share one picotls.
    set(FETCHCONTENT_SOURCE_DIR_PICOTLS "${_uvpp_third_party}/picotls" CACHE PATH
        "picotls checkout used by picoquic's FetchContent" FORCE)
    set(PICOQUIC_FETCH_PTLS ON CACHE BOOL "picotls comes from third_party/picotls" FORCE)
    foreach(_uvpp_pq_opt IN ITEMS BUILD_DEMO BUILD_HTTP BUILD_PQBENCH BUILD_LOGLIB
                                BUILD_LOGREADER BUILD_PICO_SIM picoquic_BUILD_TESTS)
      set(${_uvpp_pq_opt} OFF CACHE BOOL "disabled: uvpp builds picoquic as a library only" FORCE)
    endforeach()
    # uvpp always links the third-party code statically into its own archive;
    # picotls and picoquic follow BUILD_SHARED_LIBS.
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "third-party QUIC libraries are static" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "third-party QUIC tests are not configured" FORCE)
    add_subdirectory("${_uvpp_third_party}/picoquic"
                     "${CMAKE_BINARY_DIR}/third_party/picoquic" EXCLUDE_FROM_ALL)
    # picotls exports its headers through directory properties rather than the
    # targets' usage requirements, so name them here for uvpp and ngtcp2's glue.
    set(_uvpp_picotls_include "${_uvpp_third_party}/picotls/include")
    target_include_directories(uvpp PRIVATE ${_uvpp_picotls_include} ${OPENSSL_INCLUDE_DIR})

    if(UVPP_PICOQUIC)
      target_sources(uvpp PRIVATE src/p2p/picoquic_backend.cc)
      set(_uvpp_picoquic_backend ON)
      # Wrapped in BUILD_INTERFACE because the build tree links the targets
      # directly, while the exported install rules cannot reference targets
      # that live outside uvpp's export set.
      target_link_libraries(uvpp PRIVATE
        $<BUILD_INTERFACE:picoquic-core>
        $<BUILD_INTERFACE:picotls-openssl>
        $<BUILD_INTERFACE:picotls-core>
        $<BUILD_INTERFACE:picotls-minicrypto>
        OpenSSL::SSL OpenSSL::Crypto)
      message(STATUS "uvpp: picoquic backend enabled (third_party/picoquic, in-tree)")
    endif()

    if(UVPP_NGTCP2)
      set(_ng "${_uvpp_third_party}/ngtcp2")
      set(_ng_gen "${CMAKE_BINARY_DIR}/third_party/ngtcp2")
      file(MAKE_DIRECTORY "${_ng_gen}/lib/includes/ngtcp2")
      # version.h: upstream fills this from project(ngtcp2 VERSION x.y.z).
      file(STRINGS "${_ng}/CMakeLists.txt" _ng_proj REGEX "^project\\(ngtcp2 VERSION ")
      string(REGEX MATCH "VERSION ([0-9]+)\\.([0-9]+)\\.([0-9]+)" _ "${_ng_proj}")
      set(PACKAGE_VERSION "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}.${CMAKE_MATCH_3}")
      math(EXPR _ng_ver_dec
           "${CMAKE_MATCH_1} * 65536 + ${CMAKE_MATCH_2} * 256 + ${CMAKE_MATCH_3}")
      math(EXPR PACKAGE_VERSION_NUM "${_ng_ver_dec}" OUTPUT_FORMAT HEXADECIMAL)
      configure_file("${_ng}/lib/includes/ngtcp2/version.h.in"
                     "${_ng_gen}/lib/includes/ngtcp2/version.h" @ONLY)
      # config.h: the same feature probes ngtcp2's own CMake runs, written to
      # our build tree from the upstream template.
      include(CheckIncludeFile)
      check_include_file("arpa/inet.h" HAVE_ARPA_INET_H)
      check_include_file("netinet/in.h" HAVE_NETINET_IN_H)
      check_include_file("netinet/ip.h" HAVE_NETINET_IP_H)
      check_include_file("unistd.h" HAVE_UNISTD_H)
      check_include_file("sys/endian.h" HAVE_SYS_ENDIAN_H)
      check_include_file("endian.h" HAVE_ENDIAN_H)
      check_include_file("byteswap.h" HAVE_BYTESWAP_H)
      check_include_file("asm/types.h" HAVE_ASM_TYPES_H)
      check_include_file("linux/netlink.h" HAVE_LINUX_NETLINK_H)
      check_include_file("linux/rtnetlink.h" HAVE_LINUX_RTNETLINK_H)
      include(CheckTypeSize)
      check_type_size("ssize_t" SIZEOF_SSIZE_T)
      if(SIZEOF_SSIZE_T STREQUAL "")
        set(ssize_t ptrdiff_t)
      endif()
      include(CheckSymbolExists)
      if(HAVE_ENDIAN_H)
        check_symbol_exists(be64toh "endian.h" HAVE_DECL_BE64TOH)
      endif()
      if(NOT HAVE_DECL_BE64TOH AND HAVE_SYS_ENDIAN_H)
        check_symbol_exists(be64toh "sys/endian.h" HAVE_DECL_BE64TOH)
      endif()
      check_symbol_exists(bswap_64 "byteswap.h" HAVE_DECL_BSWAP_64)
      check_symbol_exists(explicit_bzero "string.h" HAVE_EXPLICIT_BZERO)
      check_symbol_exists(memset_s "string.h" HAVE_MEMSET_S)
      if(CMAKE_C_BYTE_ORDER STREQUAL "BIG_ENDIAN")
        set(WORDS_BIGENDIAN 1)
      endif()
      configure_file("${_ng}/cmakeconfig.h.in" "${_ng_gen}/config.h")
      # ngtcp2's own CMakeLists cannot be added as a subdirectory next to
      # picotls: both create a custom target named "check" and CMake requires
      # globally unique target names.  The two static libraries are therefore
      # described here directly (lib/ngtcp2_*.c + crypto/picotls + shared.c).
      file(GLOB _ng_lib_sources "${_ng}/lib/ngtcp2_*.c")
      add_library(uvpp_ngtcp2 STATIC ${_ng_lib_sources})
      target_compile_definitions(uvpp_ngtcp2 PUBLIC NGTCP2_STATICLIB
                                 PRIVATE BUILDING_NGTCP2 HAVE_CONFIG_H)
      target_include_directories(uvpp_ngtcp2
        PUBLIC "$<BUILD_INTERFACE:${_ng}/lib/includes>"
               "$<BUILD_INTERFACE:${_ng_gen}/lib/includes>"
        PRIVATE "${_ng}/lib" "${_ng_gen}")
      set_target_properties(uvpp_ngtcp2 PROPERTIES
        POSITION_INDEPENDENT_CODE ${_uvpp_shared})
      add_library(uvpp_ngtcp2_crypto_picotls STATIC
        "${_ng}/crypto/picotls/picotls.c" "${_ng}/crypto/shared.c")
      target_compile_definitions(uvpp_ngtcp2_crypto_picotls
        PRIVATE BUILDING_NGTCP2 HAVE_CONFIG_H NGTCP2_STATICLIB)
      target_include_directories(uvpp_ngtcp2_crypto_picotls
        PUBLIC "$<BUILD_INTERFACE:${_ng}/crypto/includes>"
        PRIVATE "${_ng}/lib/includes" "${_ng_gen}/lib/includes" "${_ng}/lib"
                "${_ng}/crypto" "${_ng}/crypto/picotls" "${_ng_gen}"
                ${_uvpp_picotls_include} ${OPENSSL_INCLUDE_DIR})
      target_link_libraries(uvpp_ngtcp2_crypto_picotls
        PUBLIC uvpp_ngtcp2
        PRIVATE $<BUILD_INTERFACE:picotls-core> $<BUILD_INTERFACE:picotls-openssl>
                $<BUILD_INTERFACE:picotls-minicrypto> OpenSSL::Crypto)
      set_target_properties(uvpp_ngtcp2_crypto_picotls PROPERTIES
        POSITION_INDEPENDENT_CODE ${_uvpp_shared})
      if(NOT MSVC)
        target_compile_options(uvpp_ngtcp2 PRIVATE -w)
        target_compile_options(uvpp_ngtcp2_crypto_picotls PRIVATE -w)
      endif()

      target_sources(uvpp PRIVATE src/p2p/ngtcp2_backend.cc)
      set(_uvpp_ngtcp2_backend ON)
      target_link_libraries(uvpp PRIVATE
        $<BUILD_INTERFACE:uvpp_ngtcp2_crypto_picotls>
        $<BUILD_INTERFACE:uvpp_ngtcp2>
        $<BUILD_INTERFACE:picotls-core>
        $<BUILD_INTERFACE:picotls-openssl>
        $<BUILD_INTERFACE:picotls-minicrypto>
        OpenSSL::SSL OpenSSL::Crypto)
      message(STATUS "uvpp: ngtcp2 backend enabled (third_party/ngtcp2, in-tree, crypto=picotls)")
    endif()
  else()
# QUIC: picoquic, the P2P data-plane backend (fallback when the submodules are
# not checked out).  It never opens a socket, it is fed datagrams, so it can
# live behind the shared UdpMainSocket.
if(UVPP_PICOQUIC)
  find_path(UVPP_PICOQUIC_INCLUDE_DIR picoquic.h
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/include ${UVPP_PICOQUIC_ROOT}/picoquic
          ENV PICOQUIC_ROOT
    PATH_SUFFIXES include picoquic)
  find_path(UVPP_PICOTLS_INCLUDE_DIR picotls.h
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/include ${UVPP_PICOQUIC_ROOT}/picotls/include
          ENV PICOQUIC_ROOT ENV PTLS_ROOT
    PATH_SUFFIXES include picotls/include)
  find_library(UVPP_PICOQUIC_LIBRARY NAMES picoquic-core libpicoquic-core
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/lib ${UVPP_PICOQUIC_ROOT}/lib64 ENV PICOQUIC_ROOT)
  find_library(UVPP_PICOTLS_CORE_LIBRARY NAMES picotls-core libpicotls-core
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/lib ${UVPP_PICOQUIC_ROOT}/lib64 ENV PTLS_ROOT)
  find_library(UVPP_PICOTLS_OPENSSL_LIBRARY NAMES picotls-openssl libpicotls-openssl
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/lib ${UVPP_PICOQUIC_ROOT}/lib64 ENV PTLS_ROOT)
  find_library(UVPP_PICOTLS_MINICRYPTO_LIBRARY NAMES picotls-minicrypto libpicotls-minicrypto
    HINTS ${UVPP_PICOQUIC_ROOT} ${UVPP_PICOQUIC_ROOT}/lib ${UVPP_PICOQUIC_ROOT}/lib64 ENV PTLS_ROOT)
  if(NOT UVPP_PICOQUIC_INCLUDE_DIR OR NOT UVPP_PICOTLS_INCLUDE_DIR OR
     NOT UVPP_PICOQUIC_LIBRARY OR NOT UVPP_PICOTLS_CORE_LIBRARY OR
     NOT UVPP_PICOTLS_OPENSSL_LIBRARY)
    message(FATAL_ERROR
      "UVPP_PICOQUIC=ON needs picoquic.h, picotls.h, libpicoquic-core and libpicotls-*; "
      "set -DUVPP_PICOQUIC_ROOT=<picoquic build prefix>.")
  endif()
  target_sources(uvpp PRIVATE src/p2p/picoquic_backend.cc)
  set(_uvpp_picoquic_backend ON)
  target_include_directories(uvpp PRIVATE
    ${UVPP_PICOQUIC_INCLUDE_DIR} ${UVPP_PICOTLS_INCLUDE_DIR})
  set(_uvpp_picoquic_libs
    ${UVPP_PICOQUIC_LIBRARY} ${UVPP_PICOTLS_OPENSSL_LIBRARY} ${UVPP_PICOTLS_CORE_LIBRARY})
  if(UVPP_PICOTLS_MINICRYPTO_LIBRARY)
    list(APPEND _uvpp_picoquic_libs ${UVPP_PICOTLS_MINICRYPTO_LIBRARY})
  endif()
  target_link_libraries(uvpp PRIVATE ${_uvpp_picoquic_libs})
  # Static archives are resolved left to right: libpicoquic-core.a and
  # libpicotls-openssl.a call into libcrypto, which UVPP_TLS already put on the
  # link line *before* them.  A second copy of the archive path afterwards is
  # what makes the one-pass linker see those symbols (CMake would de-duplicate
  # the imported target, so pass the raw file).
  if(TARGET OpenSSL::Crypto)
    get_target_property(_uvpp_openssl_crypto OpenSSL::Crypto IMPORTED_LOCATION)
  endif()
  if(NOT _uvpp_openssl_crypto)
    find_library(_uvpp_openssl_crypto NAMES crypto libcrypto)
  endif()
  if(_uvpp_openssl_crypto)
    target_link_libraries(uvpp PRIVATE "${_uvpp_openssl_crypto}")
  else()
    message(FATAL_ERROR "UVPP_PICOQUIC=ON needs libcrypto (picoquic's picotls backend uses OpenSSL)")
  endif()
  message(STATUS "uvpp: picoquic backend enabled (${UVPP_PICOQUIC_LIBRARY})")
else()
  set(_uvpp_picoquic_libs "")
endif()

# QUIC: ngtcp2, the second P2P data-plane backend.  Same contract as picoquic - it
# is a pure state machine fed datagrams - but its TLS comes from
# libngtcp2_crypto_picotls, i.e. the picotls build picoquic already uses.  One TLS,
# one set of libcrypto primitives, no BoringSSL/OpenSSL symbol clash.
if(UVPP_NGTCP2)
  if(NOT TARGET OpenSSL::Crypto)
    find_package(OpenSSL 1.1.1 REQUIRED)
  endif()
  find_path(UVPP_NGTCP2_INCLUDE_DIR ngtcp2/ngtcp2.h
    HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/include ${UVPP_NGTCP2_ROOT}/lib
    PATH_SUFFIXES include lib/includes includes)
  find_path(UVPP_NGTCP2_CRYPTO_INCLUDE_DIR ngtcp2/ngtcp2_crypto.h
    HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/include ${UVPP_NGTCP2_ROOT}/crypto
    PATH_SUFFIXES include crypto/includes includes)
  find_library(UVPP_NGTCP2_LIBRARY NAMES ngtcp2 libngtcp2
    HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/lib ${UVPP_NGTCP2_ROOT}/lib64
    PATH_SUFFIXES lib lib64)
  find_library(UVPP_NGTCP2_CRYPTO_LIBRARY NAMES ngtcp2_crypto_picotls libngtcp2_crypto_picotls
    HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/lib ${UVPP_NGTCP2_ROOT}/lib64
          ${UVPP_NGTCP2_ROOT}/crypto/picotls
    PATH_SUFFIXES lib lib64 crypto/picotls)
  if(NOT UVPP_PICOTLS_INCLUDE_DIR)
    find_path(UVPP_PICOTLS_INCLUDE_DIR picotls.h
      HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/include ENV PTLS_ROOT
      PATH_SUFFIXES include picotls/include)
  endif()
  if(NOT UVPP_PICOTLS_CORE_LIBRARY)
    find_library(UVPP_PICOTLS_CORE_LIBRARY NAMES picotls-core libpicotls-core
      HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/lib ENV PTLS_ROOT)
  endif()
  if(NOT UVPP_PICOTLS_OPENSSL_LIBRARY)
    find_library(UVPP_PICOTLS_OPENSSL_LIBRARY NAMES picotls-openssl libpicotls-openssl
      HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/lib ENV PTLS_ROOT)
  endif()
  if(NOT UVPP_PICOTLS_MINICRYPTO_LIBRARY)
    find_library(UVPP_PICOTLS_MINICRYPTO_LIBRARY NAMES picotls-minicrypto libpicotls-minicrypto
      HINTS ${UVPP_NGTCP2_ROOT} ${UVPP_NGTCP2_ROOT}/lib ENV PTLS_ROOT)
  endif()
  if(NOT UVPP_NGTCP2_INCLUDE_DIR OR NOT UVPP_NGTCP2_CRYPTO_INCLUDE_DIR OR
     NOT UVPP_NGTCP2_LIBRARY OR NOT UVPP_NGTCP2_CRYPTO_LIBRARY OR
     NOT UVPP_PICOTLS_INCLUDE_DIR OR NOT UVPP_PICOTLS_CORE_LIBRARY OR
     NOT UVPP_PICOTLS_OPENSSL_LIBRARY)
    message(FATAL_ERROR
      "UVPP_NGTCP2=ON needs ngtcp2.h, ngtcp2_crypto.h, libngtcp2, "
      "libngtcp2_crypto_picotls and libpicotls-*; set -DUVPP_NGTCP2_INCLUDE_DIR=, "
      "-DUVPP_NGTCP2_CRYPTO_INCLUDE_DIR=, -DUVPP_NGTCP2_LIBRARY=, "
      "-DUVPP_NGTCP2_CRYPTO_LIBRARY= and the UVPP_PICOTLS_* paths.")
  endif()
  target_sources(uvpp PRIVATE src/p2p/ngtcp2_backend.cc)
  set(_uvpp_ngtcp2_backend ON)
  # A build-tree ngtcp2 splits the generated ngtcp2/version.h out of the source
  # include dir, hence the extra list; an installed one puts everything together.
  target_include_directories(uvpp PRIVATE
    ${UVPP_NGTCP2_INCLUDE_DIR} ${UVPP_NGTCP2_CRYPTO_INCLUDE_DIR} ${UVPP_NGTCP2_EXTRA_INCLUDE_DIRS}
    ${UVPP_PICOTLS_INCLUDE_DIR} ${OPENSSL_INCLUDE_DIR})
  # Left-to-right static resolution: the crypto glue calls into libngtcp2, and
  # picotls-openssl calls into picotls-core, so core must come last.  libcrypto is
  # appended by raw path afterwards for the same reason as the picoquic block.
  set(_uvpp_ngtcp2_libs ${UVPP_NGTCP2_CRYPTO_LIBRARY} ${UVPP_NGTCP2_LIBRARY})
  list(APPEND _uvpp_ngtcp2_libs ${UVPP_PICOTLS_OPENSSL_LIBRARY})
  if(UVPP_PICOTLS_MINICRYPTO_LIBRARY)
    list(APPEND _uvpp_ngtcp2_libs ${UVPP_PICOTLS_MINICRYPTO_LIBRARY})
  endif()
  list(APPEND _uvpp_ngtcp2_libs ${UVPP_PICOTLS_CORE_LIBRARY})
  target_link_libraries(uvpp PRIVATE ${_uvpp_ngtcp2_libs} OpenSSL::Crypto)
  if(TARGET OpenSSL::Crypto)
    get_target_property(_uvpp_openssl_crypto2 OpenSSL::Crypto IMPORTED_LOCATION)
  endif()
  if(NOT _uvpp_openssl_crypto2)
    find_library(_uvpp_openssl_crypto2 NAMES crypto libcrypto)
  endif()
  if(_uvpp_openssl_crypto2)
    target_link_libraries(uvpp PRIVATE "${_uvpp_openssl_crypto2}")
  else()
    message(FATAL_ERROR "UVPP_NGTCP2=ON needs libcrypto (its picotls backend uses OpenSSL)")
  endif()
  message(STATUS "uvpp: ngtcp2 backend enabled (${UVPP_NGTCP2_LIBRARY})")
else()
  set(_uvpp_ngtcp2_libs "")
endif()

  endif()
endif()

# Single publication point for the QUIC backends: the in-tree build and the
# installed-prefix build are two ways to *find* a backend, not two switches, so
# each macro is published exactly once, here, instead of in both branches above.
if(_uvpp_picoquic_backend)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_PICOQUIC=1)
endif()
if(_uvpp_ngtcp2_backend)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_NGTCP2=1)
endif()
# Capability macro: "this build can do QUIC", independent of which backend
# implements it. Callers branch on the capability, never on the providers.
if(_uvpp_picoquic_backend OR _uvpp_ngtcp2_backend)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_P2P_QUIC=1)
endif()

# Message compressors: zlib is the reference implementation, not a hard dependency.
# The filter header and the whole chain work without it - only the resulting
# factory returns UV_ENOTSUP, which is what "not compiled in" looks like.
if(UVPP_FILTER_ZLIB)
  uvpp_find_zlib()
  if(NOT ZLIB_FOUND)
    message(FATAL_ERROR "UVPP_FILTER_ZLIB=ON needs zlib (static or shared libraries not found)")
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_FILTER_ZLIB=1)
  target_link_libraries(uvpp PRIVATE
    "$<BUILD_INTERFACE:ZLIB::ZLIB>" "$<INSTALL_INTERFACE:ZLIB::ZLIB>")
  # A *static* uvpp exports this dependency in its interface, so the installed
  # package config has to look it up for the consumer - otherwise configuring a
  # consumer fails on a missing ZLIB::ZLIB target. A shared uvpp keeps it private,
  # so consumers of that flavour are not asked to have zlib development files.
  if(_uvpp_shared)
    set(UVPP_CONFIG_FIND_ZLIB "")
  else()
    set(UVPP_CONFIG_FIND_ZLIB "find_dependency(ZLIB)")
  endif()
  message(STATUS "uvpp: message compressors enabled (zlib ${ZLIB_VERSION_STRING})")
endif()

# Message ciphers: AEAD only (no ECB/CBC convenience), because a mode without
# authentication is the wrong default to hand to a library user.
if(UVPP_FILTER_CRYPTO)
  if(NOT TARGET OpenSSL::Crypto)
    uvpp_find_openssl()
    if(NOT OPENSSL_FOUND)
      message(FATAL_ERROR "UVPP_FILTER_CRYPTO=ON needs OpenSSL 3 Crypto (static or shared libraries not found)")
    endif()
    set(UVPP_CONFIG_FIND_OPENSSL "find_dependency(OpenSSL 3.0 COMPONENTS Crypto)")
  endif()
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_FILTER_CRYPTO=1)
  target_link_libraries(uvpp PRIVATE OpenSSL::Crypto)
  message(STATUS "uvpp: message ciphers enabled (OpenSSL ${OPENSSL_VERSION})")
endif()

if(NOT UVPP_FILTER_ZLIB)
  set(UVPP_CONFIG_FIND_ZLIB "")
endif()

if(UVPP_METRICS)
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_METRICS=1)
else()
  # An explicit 0 keeps the hot-path handles as inline no-ops for both the
  # library and its consumers; the macro is never defaulted inside a header.
  target_compile_definitions(uvpp PUBLIC UVPP_HAS_METRICS=0)
endif()

# C++23: std::coroutine is what uvpp::Task is built on, and std::expected /
# std::move_only_function are used in the coroutine layer. Consumers inherit
# this through the PUBLIC feature so their translation units agree with ours.
target_compile_features(uvpp PUBLIC cxx_std_23)
set_target_properties(uvpp PROPERTIES
  CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON)

# A static library needs no export control: every symbol is visible, and the
# linker drops what is unused. A shared one does, otherwise `detail::` helpers,
# std:: templates instantiated in our units and any accidental global all end up
# in the host application's symbol table.
if(_uvpp_shared)
  target_compile_definitions(uvpp PUBLIC UVPP_SHARED=1)
  target_compile_definitions(uvpp PRIVATE UVPP_BUILDING_LIBRARY=1)
  if(MSVC)
    # UVPP_API already marks the API with __declspec(dllexport); the blanket
    # "export everything" switch would also export internals.
    set_target_properties(uvpp PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
    # C4251 fires on every pimpl / std::shared_ptr member of an exported class.
    # Those members are private and their types come from the same C runtime the
    # consumer links, so the warning is noise - but only for MSVC, and only for
    # a shared build.
    target_compile_options(uvpp INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/wd4251>)
    target_compile_options(uvpp PRIVATE /wd4251)
  else()
    set_target_properties(uvpp PROPERTIES
      C_VISIBILITY_PRESET hidden
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON)
    if(NOT UVPP_LINK_DEPS_SHARED AND NOT APPLE)
      # GNU/LLD on ELF: do not promote symbols from linked static archives
      # (libuv, static OpenSSL/zlib) into libuvpp's dynamic symbol table.
      target_link_options(uvpp PRIVATE "-Wl,--exclude-libs,ALL")
    endif()
  endif()
else()
  # Kept for the historical behaviour of static MSVC builds.
  set_target_properties(uvpp PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

# A shared uvpp gets a versioned SONAME so that 2.x stays a compatible range:
# libuvpp.so.2 -> libuvpp.so.2.2.0. Static builds ignore both properties.
set_target_properties(uvpp PROPERTIES
  VERSION ${PROJECT_VERSION}
  SOVERSION ${PROJECT_VERSION_MAJOR})

target_include_directories(uvpp PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# Public headers include <uv.h>, and consumers have historically been able to
# call libuv APIs directly through the uvpp package (tests/package-consumer does
# so), so libuv stays in the public interface. With shared uvpp + static libuv,
# libuv's symbols are hidden inside libuvpp.so (see above), which lets a
# consumer link its own libuv copy without duplicate/ODR clashes.
target_link_libraries(uvpp PUBLIC libuv::libuv)

if(MSVC)
  target_compile_options(uvpp PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
  target_compile_definitions(uvpp PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  # Windows 10 20H2 (build 19042) is the supported baseline; the Win10 SDK
  # version macros stay at 0x0A00 so the binary still imports on any Win10 20H2+.
  target_compile_definitions(uvpp PRIVATE WINVER=0x0A00 _WIN32_WINNT=0x0A00)
else()
  target_compile_options(uvpp PRIVATE -Wall -Wextra -Wpedantic)
endif()

# uvpp itself never throws: prove it at compile time instead of trusting the
# documentation. The test suite keeps its own (unrelated) exception based
# assertion framework, so the flag stays on the library target only.
# (The option itself is declared with the other switches, top of this file.)
if(UVPP_NO_EXCEPTIONS)
  if(MSVC)
    target_compile_options(uvpp PRIVATE /EHs-c-)
    # C4530 is reported from inside MSVC's own headers (<chrono> instantiates
    # code that mentions unwind tables) once we build with /std:c++latest. Our
    # translation units contain no try/catch/throw - CI enforces that with a
    # grep over src/ - so the warning is about the STL, not about uvpp.
    target_compile_options(uvpp PRIVATE /wd4530)
  else()
    target_compile_options(uvpp PRIVATE -fno-exceptions)
  endif()
endif()

# ---------------------------------------------------------------------------
# Tests / examples
# ---------------------------------------------------------------------------
if(UVPP_BUILD_TESTS)
  enable_testing()
  add_executable(uvpp_tests
    tests/support/test_main.cc
    tests/support/test_support.cc
    tests/unit/core/test_loop.cc
    tests/unit/core/test_timer.cc
    tests/unit/core/test_async.cc
    tests/unit/core/test_poll.cc
    tests/unit/core/test_signal.cc
    tests/unit/core/test_work.cc
    tests/unit/core/test_lifetime.cc
    tests/unit/core/test_version.cc
    tests/unit/core/test_sha256.cc
    tests/unit/transport/test_pipe.cc
    tests/unit/transport/test_tcp.cc
    tests/unit/transport/test_udp.cc
    tests/unit/platform/test_resolve.cc
    tests/unit/core/test_coro.cc
    tests/unit/core/test_go_parity.cc
    tests/unit/core/test_go_g2.cc
    tests/unit/core/test_go_g3.cc
    tests/unit/core/test_buffer.cc
    tests/unit/transport/test_service.cc
    tests/unit/transport/test_stream.cc
    tests/unit/transport/test_dialer.cc
    tests/unit/core/test_codec.cc
    tests/unit/core/test_util_codec.cc
    tests/unit/web/test_filter.cc
    tests/unit/core/test_cache.cc
    tests/unit/core/test_hash.cc
    tests/unit/pcdn/test_heat.cc
    tests/unit/pcdn/test_piece.cc
    tests/unit/pcdn/test_scheduler.cc
    tests/unit/pcdn/test_resource.cc
    tests/unit/pcdn/test_resource_protocol.cc
    tests/unit/pcdn/test_resource_layout.cc
    tests/unit/pcdn/test_redis_index.cc
    tests/unit/pcdn/test_resource_catalog.cc
    tests/unit/pcdn/test_resource_query.cc
    tests/unit/pcdn/test_block_deploy.cc
    tests/unit/pcdn/test_data_plane.cc
    tests/unit/pcdn/test_block_downloader.cc
    tests/unit/pcdn/test_security.cc
    tests/unit/pcdn/test_observability.cc
    tests/unit/pcdn/test_rollout.cc
    tests/unit/pcdn/test_index_service.cc
    tests/unit/pcdn/test_heat_aggregate.cc
    tests/unit/pcdn/test_planner.cc
    tests/unit/pcdn/test_dispatcher.cc
    tests/unit/pcdn/test_resource_fuzz.cc
    tests/unit/store/test_redis_command.cc
    tests/unit/store/test_redis_resp.cc
    tests/unit/pcdn/test_cancel_resource.cc
    tests/unit/core/test_config.cc
    tests/unit/core/test_store.cc
    tests/unit/p2p/test_mux.cc
    tests/unit/resilience/test_circuit.cc
    tests/unit/p2p/test_stun_integrity.cc
    tests/unit/p2p/test_turn.cc
    tests/unit/p2p/test_ice_relay.cc
    tests/unit/resilience/test_throttle.cc
    tests/unit/transport/test_path_mtu.cc
    tests/unit/observability/test_trace_watchdog.cc
    tests/integration/test_chaos.cc
    tests/unit/observability/test_log.cc
    tests/unit/observability/test_log_template.cc
    tests/unit/observability/test_log_route.cc
    tests/unit/observability/test_metrics.cc
    tests/unit/core/test_loop_pool.cc
    tests/unit/platform/test_socket_options.cc
    tests/unit/platform/test_interface.cc
    tests/unit/platform/test_os.cc
    tests/unit/platform/test_process.cc
    tests/unit/platform/test_random.cc
    tests/unit/core/test_clock.cc
    tests/unit/core/test_util.cc
    tests/unit/resilience/test_quality.cc
    tests/unit/resilience/test_probe.cc
    tests/unit/transport/test_transport_router.cc
    tests/unit/transport/test_context.cc
    tests/unit/transport/test_manager.cc
    tests/unit/transport/test_capabilities.cc
    tests/unit/transport/test_stream_adapter.cc
    tests/unit/transport/test_ice_trickle_policy.cc
    tests/unit/transport/test_path_set.cc
    tests/unit/transport/test_policy.cc
    tests/unit/pcdn/test_transfer.cc
    tests/unit/resilience/test_rate_limit.cc
    tests/unit/core/test_api_surface.cc
    tests/unit/transport/test_stream_server.cc
    tests/unit/transport/test_stream_client.cc
    tests/unit/transport/test_transports.cc
    tests/unit/transport/test_datagram.cc
    tests/unit/p2p/test_stun.cc
    tests/unit/p2p/test_stun_server.cc
    tests/unit/p2p/test_nat_discovery.cc
    tests/unit/p2p/test_nat_gateway.cc
    tests/unit/p2p/test_port_mapper.cc
    tests/unit/p2p/test_port_mapper_v524.cc
    tests/unit/p2p/test_port_mapper_v525.cc
    tests/unit/p2p/test_port_mapping_v526.cc
    tests/unit/p2p/test_port_mapping_v527.cc
    tests/unit/p2p/test_port_mapping_v536.cc
    tests/unit/p2p/test_nat_pcp_filter.cc
    tests/unit/p2p/test_port_mapping_v545.cc
    tests/unit/p2p/test_port_mapping_v547.cc
  tests/unit/p2p/test_port_mapping_v553.cc
  tests/unit/p2p/test_port_mapping_v556.cc
  tests/unit/registry/test_registry.cc
  tests/unit/registry/test_node_info.cc
  ${UVPP_CONFIG_TEST_SOURCES}
    tests/unit/p2p/test_nat.cc
    tests/unit/core/test_tlv.cc
    tests/unit/p2p/test_ice.cc
    tests/unit/signaling/test_signaling_catalog.cc
    tests/unit/signaling/test_signaling_ops.cc
    tests/unit/signaling/test_signaling_router.cc
    tests/unit/signaling/test_signaling_cluster.cc
    tests/unit/p2p/test_p2p.cc
    tests/unit/signaling/test_signaling_reachability.cc
    tests/unit/signaling/test_signaling_wire.cc
    tests/unit/signaling/test_access.cc
    tests/unit/signaling/test_access_session.cc
    tests/unit/signaling/test_endpoint_list.cc
    tests/unit/signaling/test_push_delivery.cc
    tests/unit/signaling/test_access_drain.cc
    tests/unit/signaling/test_signaling_guard.cc
    tests/unit/signaling/test_tenant_dispatch.cc
    tests/unit/signaling/test_uvppd_tenant_dispatch.cc
    tests/unit/signaling/test_room_service.cc
    tests/unit/signaling/test_room_directory.cc
    tests/unit/signaling/test_room_remote.cc
    tests/unit/signaling/test_room_directory_redis.cc
    tests/unit/signaling/test_push_node_link.cc
    tests/unit/signaling/test_session_route.cc
    tests/unit/signaling/test_uvppd_rooms.cc
    tests/unit/signaling/test_uvppd_daemon.cc)
  # Redis 介质的用例整文件在 `#if UVPP_HAS_REDIS` 里，UVPP_REDIS=OFF 时是空单元。
  if(UVPP_REDIS)
    target_sources(uvpp_tests PRIVATE tests/unit/signaling/test_signaling_redis_media.cc)
    target_sources(uvpp_tests PRIVATE tests/unit/signaling/test_signaling_guard_async.cc)
    target_sources(uvpp_tests PRIVATE tests/unit/signaling/test_signaling_kick_channel.cc)
  endif()
  # v3.73 opt-in plugins: only compile the plugin test object when at least one
  # plugin switch is ON; all-OFF builds must not get an empty extra object.
  if(UVPP_DISCOVERY OR UVPP_TAP OR UVPP_SIGNAL_CHANNEL OR UVPP_RPC)
    target_sources(uvpp_tests PRIVATE tests/unit/transport/test_plugins.cc)
  endif()
  if(UVPP_TRANSPORT_METRICS)
    target_sources(uvpp_tests PRIVATE tests/unit/transport/test_observability.cc)
  endif()
  # Ticket 签名是 HMAC-SHA256（OpenSSL）。没有 crypto 的构型里 `HmacTicketSigner`
  # 根本不存在（而不是退化成一个假签名器），所以这几组用例在该构型下不编译 ——
  # 少了它们，也不会有"用一个 stub 测出来的通过"。
  if(UVPP_TLS OR UVPP_FILTER_CRYPTO)
    target_sources(uvpp_tests PRIVATE tests/unit/signaling/test_signaling.cc
                                     tests/unit/signaling/test_signaling_query.cc
                                     tests/unit/signaling/test_signaling_negotiate.cc)
  endif()
  if(UVPP_FS)
    target_sources(uvpp_tests PRIVATE tests/unit/platform/test_fs.cc)
  endif()
  if(UVPP_FEC)
    target_sources(uvpp_tests PRIVATE tests/unit/resilience/test_fec.cc)
  endif()
  if(UVPP_KCP)
    target_sources(uvpp_tests PRIVATE tests/unit/transport/test_kcp.cc tests/unit/transport/test_kcp_stream.cc)
    if(UVPP_KCP_CONV_MIGRATION)
      target_sources(uvpp_tests PRIVATE tests/unit/transport/test_kcp_migration.cc tests/unit/transport/test_kcp_protocol.cc
                                       tests/unit/transport/test_kcp_protocol_conn.cc)
    endif()
  endif()
  if(UVPP_P2P_NEGOTIATION)
    target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_negotiate.cc tests/unit/signaling/test_signaling_transport.cc
                                     tests/unit/signaling/test_signaling_race.cc
                                     tests/unit/p2p/test_p2p_transport.cc)
    if(UVPP_P2P_PROTOBUF_WIRE)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_wire.cc tests/unit/p2p/test_p2p_signaling_wire.cc
                                       tests/unit/p2p/test_p2p_v410.cc)
    endif()
    if(UVPP_P2P_UDP)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_path.cc)
      if(UVPP_P2P_PROTOBUF_WIRE)
        target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_udp.cc)
      endif()
      if(UVPP_P2P_MULTI_SOCKET)
        target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_v411.cc)
      endif()
    endif()
    if(_uvpp_p2p_crypto_available)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_crypto.cc)
    endif()
    if(_uvpp_p2p_udp_available AND UVPP_P2P_KCP AND UVPP_KCP AND UVPP_KCP_CONV_MIGRATION
       AND _uvpp_p2p_crypto_available)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_p2p_kcp.cc)
    endif()
    if(UVPP_PICOQUIC)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_picoquic_backend.cc)
    endif()
    if(UVPP_NGTCP2)
      target_sources(uvpp_tests PRIVATE tests/unit/p2p/test_ngtcp2_backend.cc)
    endif()
  endif()
  if(UVPP_HTTP)
    target_sources(uvpp_tests PRIVATE tests/unit/web/test_http.cc tests/unit/web/test_websocket.cc tests/unit/web/test_url.cc
                                     tests/unit/web/test_http_server.cc tests/unit/web/test_http_content.cc tests/unit/web/test_compress.cc
                                     tests/unit/web/test_ws_deflate.cc tests/unit/web/test_ws_client.cc)
    if(UVPP_TRANSPORT_ADAPTERS)
      target_sources(uvpp_tests PRIVATE tests/unit/signaling/test_signaling_wss.cc)
    endif()
  endif()
  if(UVPP_TLS)
    target_sources(uvpp_tests PRIVATE tests/unit/transport/test_tls.cc)
  endif()
  if(UVPP_PCDN_NODE_CACHE)
    target_sources(uvpp_tests PRIVATE tests/unit/pcdn/test_block.cc
        tests/unit/pcdn/test_cache_source.cc
        tests/unit/pcdn/test_deploy_task.cc
        tests/unit/pcdn/test_pcdn_server.cc)
  endif()
  # Connection/Dial 用例链接 store::redis 的非内联符号（协议层 R2 用例是
  # header-only，仍在基础清单里，OFF 构型也跑）。
  if(UVPP_REDIS)
    target_sources(uvpp_tests PRIVATE tests/unit/store/test_redis_connection.cc tests/unit/store/test_redis_pipeline.cc
                                     tests/unit/store/test_redis_pool.cc tests/unit/store/test_redis_subscriber.cc
                                     tests/unit/store/test_redis_client.cc tests/unit/pcdn/test_redis_executor.cc
                                     tests/unit/pcdn/test_index_redis_cache.cc
                                     tests/unit/pcdn/test_heat_redis_staging.cc
                                     tests/unit/pcdn/test_task_redis_queue.cc
                                     tests/unit/signaling/test_signaling_cluster_redis.cc
                                     tests/unit/signaling/test_push_delivery_redis.cc
                                     tests/unit/store/test_redis_integration.cc)
  endif()
  # store::postgres 的用例只覆盖"不需要服务端"的部分（SQLSTATE 名字、Value 值语义、
  # 参数编码、$n 校验、建连参数数组、会话 SET 文本、非阻塞建连时序、连接池/Client 门面、
  # PgPoolPort 与 PgCatalog 契约的假服务端路径）；真库用例由 PGTEST_DSN 门控。
  if(UVPP_INTEGRATIONS)
    target_sources(uvpp_tests PRIVATE tests/unit/integrations/test_pb.cc
                                     tests/unit/integrations/test_snappy.cc
                                     tests/unit/integrations/test_json_scan.cc
                                     tests/unit/integrations/test_sigv4.cc
                                     tests/unit/integrations/test_s3_client.cc
                                     tests/unit/integrations/test_es_client.cc
                                     tests/unit/integrations/test_consul_client.cc
                                     tests/unit/integrations/test_prom_remote_write.cc
                                     tests/unit/integrations/test_integrations_metrics.cc)
    if(NOT UVPP_TLS)
      target_sources(uvpp_tests PRIVATE tests/unit/integrations/test_integrations_tls_off.cc)
    endif()
  endif()
  if(UVPP_POSTGRES)
    target_sources(uvpp_tests PRIVATE tests/unit/store/test_pg_error.cc tests/unit/store/test_pg_result.cc
                                     tests/unit/store/test_pg_param.cc tests/unit/store/test_pg_connection.cc
                                     tests/unit/store/test_pg_tx.cc tests/unit/store/test_pg_pool.cc
                                     tests/unit/store/test_pg_client.cc
                                     tests/unit/pcdn/test_pg_port.cc tests/unit/pcdn/test_pg_catalog_contract.cc
                                     tests/unit/pcdn/test_index_pg_store.cc
                                     tests/unit/pcdn/test_heat_pg_rollup.cc
                                     tests/unit/pcdn/test_task_pg_store.cc)
  endif()
  if(UVPP_TLS AND UVPP_DTLS)
    target_sources(uvpp_tests PRIVATE tests/unit/transport/test_dtls.cc)
  endif()
  if(UVPP_PROTOBUF)
    target_sources(uvpp_tests PRIVATE tests/unit/proto/test_proto_envelope.cc
                                     tests/unit/proto/test_proto_golden.cc
                                     tests/unit/proto/test_proto_limits.cc)
    if(UVPP_WIRE_PROTOBUF)
      # 值编码桥（P2）的用例只在用了新编码时才编入：它们断言的是"新编码怎么回事"。
      target_sources(uvpp_tests PRIVATE tests/unit/registry/test_registry_wire_proto.cc
                                       tests/unit/config/test_config_wire_proto.cc
                                       tests/unit/pcdn/test_index_wire_proto.cc
                                       tests/unit/pcdn/test_deploy_heat_wire_proto.cc
                                       tests/unit/pcdn/test_pcdn_proto_limits.cc
                                       tests/unit/signaling/test_signaling_wire_proto.cc)
      if(UVPP_RPC)
        # rpc 帧的 Envelope payload（P5）只在 rpc 模块和统一编码都开时才存在。
        target_sources(uvpp_tests PRIVATE tests/unit/rpc/test_rpc_envelope.cc)
      endif()
    endif()
  endif()
  target_link_libraries(uvpp_tests PRIVATE uvpp)
  target_include_directories(uvpp_tests PRIVATE tests/support)
  # 测试需要定位仓库内文件（如 docs/sql/0001_pcdn_catalog.sql 与 PgSchemaSql() 逐字节比对）。
  target_compile_definitions(uvpp_tests PRIVATE UVPP_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  if(MSVC)
    target_compile_options(uvpp_tests PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_definitions(uvpp_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  else()
    target_compile_options(uvpp_tests PRIVATE -Wall -Wextra -Wpedantic)
  endif()

  add_test(NAME uvpp_tests COMMAND uvpp_tests)
  set_tests_properties(uvpp_tests PROPERTIES TIMEOUT 120)
endif()

if(UVPP_BUILD_APPS AND NOT CMAKE_CROSSCOMPILING)
  add_subdirectory(apps)
endif()

if(UVPP_BUILD_EXAMPLES AND NOT CMAKE_CROSSCOMPILING)
  set(_uvpp_examples basic_timer async_pingpong poll_readiness signal_watch work_pool
                      tcp_echo udp_echo pipe_echo coro_echo coro_signal stream_echo
                      stream_backpressure service_shutdown dialer_happy_eyeballs
                      codec_framing filter_pipeline pool_server udp_multicast os_info process_info
                      link_quality probe_diag router_fallback three_layers transport_namespaces config_rollout buffer_chain weighted_queue stun_probe nat_map port_mapping_probe trace_watchdog logging log_routing
                      go_context go_channel go_select go_errgroup go_ticker)
  if(UVPP_DNS)
    # http_pool (and http_client) are built on http::Client, which needs the
    # resolver: with UVPP_DNS=OFF that type does not exist, so neither example can.
    list(APPEND _uvpp_examples dns_resolve http_pool http_client)
  endif()
  if(UVPP_FS)
    list(APPEND _uvpp_examples file_copy)
  endif()
  if(UVPP_TLS)
    list(APPEND _uvpp_examples tls_echo tls_rotation)
  endif()
  if(UVPP_METRICS)
    list(APPEND _uvpp_examples metrics_report)
  endif()
  list(APPEND _uvpp_examples mmap_logging)
  if(UVPP_FEC)
    list(APPEND _uvpp_examples fec_lossy_link)
  endif()
  if(UVPP_KCP)
    list(APPEND _uvpp_examples kcp_echo)
    if(UVPP_KCP_CONV_MIGRATION)
    endif()
  endif()
  if(UVPP_HTTP)
    list(APPEND _uvpp_examples http_server websocket_echo pooled_ws_server pooled_http_server distributed_http_server)
  endif()
  if(UVPP_TRANSFER_RANGE)
    list(APPEND _uvpp_examples transfer_sync)
  endif()
  # deploy_scenarios drives transport::Node, so it needs the manager block too.
  if(UVPP_TRANSPORT_METRICS AND UVPP_TRANSPORT_MANAGER)
    list(APPEND _uvpp_examples deploy_scenarios)
  endif()
  if(UVPP_P2P_NEGOTIATION)
    list(APPEND _uvpp_examples p2p_negotiate)
  endif()
  # 信令是一条独立产品线（signaling 下面还有 catalog/query/negotiate/ops），
  # 示例放在 HTTP 之外单独列：它不依赖 HTTP，只依赖信令本体。
  list(APPEND _uvpp_examples signaling_soak)
  # Example source paths follow the module layout (no flat examples/*.cc).
  set(_uvpp_example_path_async_pingpong "examples/core/async_pingpong.cc")
  set(_uvpp_example_path_basic_timer "examples/core/basic_timer.cc")
  set(_uvpp_example_path_buffer_chain "examples/core/buffer_chain.cc")
  set(_uvpp_example_path_codec_framing "examples/core/codec_framing.cc")
  set(_uvpp_example_path_config_rollout "examples/core/config_rollout.cc")
  set(_uvpp_example_path_coro_echo "examples/core/coro_echo.cc")
  set(_uvpp_example_path_coro_signal "examples/core/coro_signal.cc")
  set(_uvpp_example_path_deploy_scenarios "examples/pcdn/deploy_scenarios.cc")
  set(_uvpp_example_path_dialer_happy_eyeballs "examples/transport/dialer_happy_eyeballs.cc")
  set(_uvpp_example_path_dns_resolve "examples/platform/dns_resolve.cc")
  set(_uvpp_example_path_fec_lossy_link "examples/resilience/fec_lossy_link.cc")
  set(_uvpp_example_path_file_copy "examples/platform/file_copy.cc")
  set(_uvpp_example_path_filter_pipeline "examples/web/filter_pipeline.cc")
  set(_uvpp_example_path_go_channel "examples/core/go_channel.cc")
  set(_uvpp_example_path_go_context "examples/core/go_context.cc")
  set(_uvpp_example_path_go_errgroup "examples/core/go_errgroup.cc")
  set(_uvpp_example_path_go_select "examples/core/go_select.cc")
  set(_uvpp_example_path_go_ticker "examples/core/go_ticker.cc")
  set(_uvpp_example_path_http_client "examples/web/http_client.cc")
  set(_uvpp_example_path_http_pool "examples/web/http_pool.cc")
  set(_uvpp_example_path_http_server "examples/web/http_server.cc")
  set(_uvpp_example_path_distributed_http_server "examples/web/distributed_http_server.cc")
  set(_uvpp_example_path_pooled_http_server "examples/web/pooled_http_server.cc")
  set(_uvpp_example_path_pooled_ws_server "examples/web/pooled_ws_server.cc")
  set(_uvpp_example_path_kcp_echo "examples/transport/kcp_echo.cc")
  set(_uvpp_example_path_link_quality "examples/resilience/link_quality.cc")
  set(_uvpp_example_path_logging "examples/observability/logging.cc")
  set(_uvpp_example_path_log_routing "examples/observability/log_routing.cc")
  set(_uvpp_example_path_metrics_report "examples/observability/metrics_report.cc")
  set(_uvpp_example_path_mmap_logging "examples/observability/mmap_logging.cc")
  set(_uvpp_example_path_nat_map "examples/p2p/nat_map.cc")
  set(_uvpp_example_path_port_mapping_probe "examples/p2p/port_mapping_probe.cc")
  set(_uvpp_example_path_os_info "examples/platform/os_info.cc")
  set(_uvpp_example_path_p2p_negotiate "examples/p2p/p2p_negotiate.cc")
  set(_uvpp_example_path_pipe_echo "examples/transport/pipe_echo.cc")
  set(_uvpp_example_path_poll_readiness "examples/core/poll_readiness.cc")
  set(_uvpp_example_path_pool_server "examples/transport/pool_server.cc")
  set(_uvpp_example_path_probe_diag "examples/resilience/probe_diag.cc")
  set(_uvpp_example_path_process_info "examples/platform/process_info.cc")
  set(_uvpp_example_path_router_fallback "examples/transport/router_fallback.cc")
  set(_uvpp_example_path_service_shutdown "examples/transport/service_shutdown.cc")
  set(_uvpp_example_path_signal_watch "examples/core/signal_watch.cc")
  set(_uvpp_example_path_signaling_soak "examples/signaling/signaling_soak.cc")
  set(_uvpp_example_path_stream_backpressure "examples/transport/stream_backpressure.cc")
  set(_uvpp_example_path_stream_echo "examples/transport/stream_echo.cc")
  set(_uvpp_example_path_stun_probe "examples/p2p/stun_probe.cc")
  set(_uvpp_example_path_tcp_echo "examples/transport/tcp_echo.cc")
  set(_uvpp_example_path_three_layers "examples/transport/three_layers.cc")
  set(_uvpp_example_path_tls_echo "examples/transport/tls_echo.cc")
  set(_uvpp_example_path_tls_rotation "examples/transport/tls_rotation.cc")
  set(_uvpp_example_path_trace_watchdog "examples/observability/trace_watchdog.cc")
  set(_uvpp_example_path_transfer_sync "examples/pcdn/transfer_sync.cc")
  set(_uvpp_example_path_transport_namespaces "examples/transport/transport_namespaces.cc")
  set(_uvpp_example_path_udp_echo "examples/transport/udp_echo.cc")
  set(_uvpp_example_path_udp_multicast "examples/transport/udp_multicast.cc")
  set(_uvpp_example_path_websocket_echo "examples/web/websocket_echo.cc")
  set(_uvpp_example_path_weighted_queue "examples/resilience/weighted_queue.cc")
  set(_uvpp_example_path_work_pool "examples/core/work_pool.cc")
  foreach(example ${_uvpp_examples})
    set(_uvpp_example_key "_uvpp_example_path_${example}")
    if(NOT DEFINED ${_uvpp_example_key})
      message(FATAL_ERROR "uvpp: no module path registered for example '${example}'")
    endif()
    add_executable(uvpp_example_${example} ${${_uvpp_example_key}})
    target_link_libraries(uvpp_example_${example} PRIVATE uvpp)
    if(MSVC)
      target_compile_options(uvpp_example_${example} PRIVATE /utf-8 /Zc:__cplusplus)
      target_compile_definitions(uvpp_example_${example} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# Benchmarks（默认关：它们是"选型证据"，不是构建产物的一部分，也不进 ctest）
# ---------------------------------------------------------------------------
if(UVPP_BUILD_BENCHMARKS AND NOT CMAKE_CROSSCOMPILING)
  set(_uvpp_benchmarks cache_trace io_path)
  if(UVPP_METRICS)
    list(APPEND _uvpp_benchmarks metrics_overhead)
  endif()
  foreach(benchmark ${_uvpp_benchmarks})
    add_executable(uvpp_bench_${benchmark} benchmarks/${benchmark}.cc)
    target_link_libraries(uvpp_bench_${benchmark} PRIVATE uvpp)
    if(MSVC)
      target_compile_options(uvpp_bench_${benchmark} PRIVATE /utf-8 /Zc:__cplusplus)
      target_compile_definitions(uvpp_bench_${benchmark} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
  endforeach()

  # 日志性能门禁（PLAN-LOG §性能契约）：四个固定场景 + 预算表比对。
  # 它不是"选型证据"而是回归闸门，所以 `--gate` 才是它的默认用法（见
  # scripts/log-perf-gate.sh 与 docs/LOG-PERF-GATE.md）。
  add_executable(uvpp_bench_log benchmarks/log_throughput.cc)
  target_link_libraries(uvpp_bench_log PRIVATE uvpp)
  target_include_directories(uvpp_bench_log PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks)
  if(MSVC)
    target_compile_options(uvpp_bench_log PRIVATE /utf-8 /Zc:__cplusplus)
    target_compile_definitions(uvpp_bench_log PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
  endif()

  # Same-machine comparison of the P2P QUIC backends on the shared socket.  It
  # only makes sense with at least one backend compiled in, and it borrows the
  # test suite's embedded self-signed certificate, so it is registered here
  # rather than in the generic loop.
  # STUN 服务压测工具（PLAN-PCDN-SERVICES S7）：多 worker loopback 发包，报 offered/replies pps。
  add_executable(uvpp_bench_stun_server benchmarks/stun_server_load.cc)
  target_link_libraries(uvpp_bench_stun_server PRIVATE uvpp)

  # 统一协议层的值编码微基准（PLAN-PROTOBUF §7.4）：老 TLV / protobuf / 线上混合值三种形态。
  if(UVPP_PROTOBUF AND UVPP_WIRE_PROTOBUF)
    add_executable(uvpp_bench_proto_wire benchmarks/proto_wire.cc)
    target_link_libraries(uvpp_bench_proto_wire PRIVATE uvpp)
  endif()

  if(NOT UVPP_BENCH_COMPETITORS_DIR STREQUAL "")
    # 竞品不进 submodule：只作为 -I 路径引用，谁想复现谁自己 clone。
    # 口径说明见 benchmarks/log_compare.cc 顶部注释（loop 与 flush 必须分列）。
    add_executable(uvpp_bench_log_compare benchmarks/log_compare.cc)
    target_link_libraries(uvpp_bench_log_compare PRIVATE uvpp)
    target_include_directories(uvpp_bench_log_compare PRIVATE
      "${UVPP_BENCH_COMPETITORS_DIR}/spdlog/include"
      "${UVPP_BENCH_COMPETITORS_DIR}/quill/include")
    set_target_properties(uvpp_bench_log_compare PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
  endif()

  if(UVPP_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      message(FATAL_ERROR "UVPP_BUILD_FUZZERS=ON needs clang (libFuzzer is a clang runtime)")
    endif()
    # 日志格式器是模块里唯一"解析不受信输入"的地方（UTF-8 校验、JSON 转义、模板占位符）。
    # 目标自带 `-fsanitize=fuzzer,address,undefined`，所以它同时是内存安全检查。
    add_executable(uvpp_fuzz_log_format fuzz/log_format_fuzz.cc)
    target_link_libraries(uvpp_fuzz_log_format PRIVATE uvpp)
    target_compile_options(uvpp_fuzz_log_format PRIVATE
      -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer -g)
    target_link_options(uvpp_fuzz_log_format PRIVATE -fsanitize=fuzzer,address,undefined)
    set_target_properties(uvpp_fuzz_log_format PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
  endif()

  if(UVPP_PICOQUIC OR UVPP_NGTCP2)
    add_executable(uvpp_bench_quic_backends benchmarks/quic_backends.cc)
    target_link_libraries(uvpp_bench_quic_backends PRIVATE uvpp)
    target_include_directories(uvpp_bench_quic_backends PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/support)
  endif()
endif()

# ---------------------------------------------------------------------------
# Install / export
# ---------------------------------------------------------------------------
# Publish both sides of every feature switch. The enable blocks above only ever
# publish "=1"; here every macro they did not turn on gets an explicit "=0", so a
# consumer always sees a binary 0/1 value from exactly one switch - never an
# undefined macro that silently evaluates to 0 in some places and to "not
# configured" in others.
# ---------------------------------------------------------------------------
# Derived gates must never degrade silently.
#
# A handful of public features are only meaningful on top of another one
# (`UVPP_P2P_CRYPTO` needs a crypto provider, `UVPP_P2P_KCP` needs KCP plus a
# UDP transport, ...). Those gates stay derived rather than becoming duplicate
# options, but they have to say out loud when a requested feature cannot exist
# in this configuration. FATAL_ERROR is deliberately not used: the shipped
# defaults are themselves combinations (`UVPP_P2P_TCP=ON` with `UVPP_TLS=OFF`),
# so hard-failing would break a plain `cmake ..`.
# ---------------------------------------------------------------------------
function(_uvpp_note_dropped option reason)
  message(STATUS "uvpp: ${option}=ON was dropped: ${reason}")
endfunction()

if(UVPP_P2P_CRYPTO AND NOT UVPP_P2P_NEGOTIATION)
  _uvpp_note_dropped(UVPP_P2P_CRYPTO "needs UVPP_P2P_NEGOTIATION=ON")
endif()
if(UVPP_P2P_CRYPTO AND NOT (UVPP_TLS OR UVPP_FILTER_CRYPTO))
  _uvpp_note_dropped(UVPP_P2P_CRYPTO "needs UVPP_TLS=ON or UVPP_FILTER_CRYPTO=ON")
endif()
if(UVPP_P2P_PROTOBUF_WIRE AND NOT UVPP_P2P_NEGOTIATION)
  _uvpp_note_dropped(UVPP_P2P_PROTOBUF_WIRE "needs UVPP_P2P_NEGOTIATION=ON")
endif()
if(UVPP_P2P_UDP AND NOT UVPP_P2P_NEGOTIATION)
  _uvpp_note_dropped(UVPP_P2P_UDP "needs UVPP_P2P_NEGOTIATION=ON")
endif()
if(UVPP_P2P_MULTI_SOCKET AND NOT (UVPP_P2P_NEGOTIATION AND UVPP_P2P_UDP))
  _uvpp_note_dropped(UVPP_P2P_MULTI_SOCKET "needs UVPP_P2P_NEGOTIATION=ON and UVPP_P2P_UDP=ON")
endif()
if(UVPP_P2P_KCP AND NOT (UVPP_P2P_NEGOTIATION AND UVPP_P2P_UDP AND UVPP_KCP
                         AND UVPP_KCP_CONV_MIGRATION))
  _uvpp_note_dropped(UVPP_P2P_KCP
    "needs UVPP_P2P_NEGOTIATION=ON, UVPP_P2P_UDP=ON, UVPP_KCP=ON and UVPP_KCP_CONV_MIGRATION=ON")
endif()
if(UVPP_KCP_FEC AND NOT (UVPP_P2P_NEGOTIATION AND UVPP_P2P_UDP AND UVPP_P2P_KCP
                         AND UVPP_KCP AND UVPP_KCP_CONV_MIGRATION))
  _uvpp_note_dropped(UVPP_KCP_FEC
    "needs UVPP_P2P_KCP=ON (which needs P2P UDP plus a migratable KCP)")
endif()
if(UVPP_P2P_TCP AND NOT UVPP_TLS)
  _uvpp_note_dropped(UVPP_P2P_TCP "needs UVPP_TLS=ON (P2P TCP is TLS-only)")
endif()
foreach(_uvpp_store_plugin UVPP_PLUGIN_STORE_MEMORY UVPP_PLUGIN_STORE_SQLITE
                           UVPP_PLUGIN_STORE_SQLCIPHER)
  if(${_uvpp_store_plugin} AND NOT UVPP_STORE)
    _uvpp_note_dropped(${_uvpp_store_plugin} "needs UVPP_STORE=ON")
  endif()
endforeach()
# UVPP_WIRE_PROTOBUF already reports itself when UVPP_PROTOBUF is off, above.

set(UVPP_FEATURE_MACROS
  UVPP_HAS_CONFIG
  UVPP_HAS_FILTER_CRYPTO
  UVPP_HAS_DISCOVERY
  UVPP_HAS_DNS
  UVPP_HAS_DTLS
  UVPP_HAS_FEC
  UVPP_HAS_FS
  UVPP_HAS_HTTP
  UVPP_HAS_INTEGRATIONS
  UVPP_HAS_KCP
  UVPP_HAS_KCP_CONV_MIGRATION
  UVPP_HAS_KCP_FEC
  UVPP_HAS_METRICS
  UVPP_HAS_NGTCP2
  UVPP_HAS_P2P_CRYPTO
  UVPP_HAS_P2P_KCP
  UVPP_HAS_P2P_MULTI_SOCKET
  UVPP_HAS_P2P_NEGOTIATION
  UVPP_HAS_P2P_QUIC
  UVPP_HAS_P2P_PROTOBUF_WIRE
  UVPP_HAS_P2P_RELAY
  UVPP_HAS_P2P_TCP
  UVPP_HAS_P2P_UDP
  UVPP_HAS_PCDN_NODE_CACHE
  UVPP_HAS_PCDN_SQLITE
  UVPP_HAS_PICOQUIC
  UVPP_HAS_POSTGRES
  UVPP_HAS_PROTOBUF
  UVPP_HAS_REDIS
  UVPP_HAS_REGISTRY
  UVPP_HAS_RPC
  UVPP_HAS_SIGNAL_CHANNEL
  UVPP_HAS_STORE
  UVPP_HAS_PLUGIN_STORE_MEMORY
  UVPP_HAS_PLUGIN_STORE_SQLCIPHER
  UVPP_HAS_PLUGIN_STORE_SQLITE
  UVPP_HAS_TAP
  UVPP_HAS_TLS
  UVPP_HAS_TRANSFER_RANGE
  UVPP_HAS_TRANSPORT_ADAPTERS
  UVPP_HAS_TRANSPORT_MANAGER
  UVPP_HAS_TRANSPORT_METRICS
  UVPP_HAS_TRANSPORT_MULTIPATH
  UVPP_HAS_TRANSPORT_NEGOTIATE
  UVPP_HAS_TRANSPORT_POLICY
  UVPP_HAS_WIRE_PROTOBUF
  UVPP_HAS_FILTER_ZLIB)
get_target_property(_uvpp_public_defs uvpp INTERFACE_COMPILE_DEFINITIONS)
get_target_property(_uvpp_private_defs uvpp COMPILE_DEFINITIONS)
foreach(_uvpp_list _uvpp_public_defs _uvpp_private_defs)
  if(NOT ${_uvpp_list})
    set(${_uvpp_list} "")
  endif()
endforeach()
foreach(_uvpp_macro ${UVPP_FEATURE_MACROS})
  set(_uvpp_published FALSE)
  foreach(_uvpp_list _uvpp_public_defs _uvpp_private_defs)
    if("; ${${_uvpp_list}} ;" MATCHES "; ?${_uvpp_macro}=")
      set(_uvpp_published TRUE)
    endif()
  endforeach()
  if(NOT _uvpp_published)
    target_compile_definitions(uvpp PUBLIC "${_uvpp_macro}=0")
  endif()
endforeach()


if(UVPP_INSTALL)
  install(TARGETS uvpp
    EXPORT uvpp-targets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

  install(DIRECTORY include/uvpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  if(UVPP_PROTOBUF)
    # Generated lite headers live at include/uvpp/v1/*.pb.h so the public header
    # <uvpp/proto/envelope.h> (#include <uvpp/v1/envelope.pb.h>) works for consumers.
    install(FILES ${UVPP_PROTO_GENERATED_HEADERS}
      DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/uvpp/v1)
    if(UVPP_PROTOBUF_PROVIDER_RESOLVED STREQUAL "vendored")
      # Vendored build: install protobuf-lite together with uvpp so the exported
      # uvpp target's PUBLIC link on protobuf::libprotobuf-lite resolves.
      install(TARGETS libprotobuf-lite EXPORT uvpp-targets
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
      install(DIRECTORY third_party/protobuf/src/google
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()
  endif()
  install(FILES cmake/Findlibuv.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/uvpp)

  include(CMakePackageConfigHelpers)
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/uvpp-config-version.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
  configure_package_config_file(
    cmake/uvpp-config.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/uvpp-config.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/uvpp)

  install(EXPORT uvpp-targets
    NAMESPACE uvpp::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/uvpp)
  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/uvpp-config.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/uvpp-config-version.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/uvpp)
endif()

message(STATUS "uvpp: system=${CMAKE_SYSTEM_NAME} arch=${CMAKE_SYSTEM_PROCESSOR} "
               "compiler=${CMAKE_CXX_COMPILER_ID} tests=${UVPP_BUILD_TESTS}")

# HTTP/1.1 / HTTPS / WebSocket / WSS audit drivers (PLAN-HTTP-WS-TLS-AUDIT).
if(UVPP_BUILD_TESTS AND UVPP_HTTP AND UVPP_TLS AND NOT CMAKE_CROSSCOMPILING)
  add_executable(uvpp_audit_http_server tests/audit/http_ws/uvpp_audit_server.cc)
  target_link_libraries(uvpp_audit_http_server PRIVATE uvpp)
  add_executable(uvpp_audit_http_client tests/audit/http_ws/uvpp_audit_client.cc)
  target_link_libraries(uvpp_audit_http_client PRIVATE uvpp)
  if(MSVC)
    target_compile_options(uvpp_audit_http_server PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_options(uvpp_audit_http_client PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
  else()
    target_compile_options(uvpp_audit_http_server PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(uvpp_audit_http_client PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endif()
