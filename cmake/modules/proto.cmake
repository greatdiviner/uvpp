# cmake/modules/proto.cmake — uvpp proto 模块（统一控制面 Protobuf schema + uvpp::proto 公共层）。
#
# 只有 UVPP_PROTOBUF=ON 才生效（默认 OFF）：此时找 protobuf-lite + protoc，把
# proto/uvpp/v1/*.proto 以 LITE_RUNTIME 生成 C++ 到 ${CMAKE_CURRENT_BINARY_DIR}/proto_gen，
# 生成结果连同 src/proto/{envelope,registry}.cc 一起构成 UVPP_PROTO_SOURCES。
# OFF 时不找任何依赖、不编任何源，uvpp 全量照常构建（PLAN-PROTOBUF §11）。
#
# 生成头路径规则：<uvpp/v1/<name>.pb.h> 对应源文件 proto/uvpp/v1/<name>.proto，
# scripts/ci/check_layers.py 按同一规则校验 include。

set(UVPP_PROTO_SOURCES "")
set(UVPP_PROTO_GENERATED_HEADERS "")
set(UVPP_PROTO_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/proto_gen")

set(UVPP_PROTOBUF_PROVIDER "auto" CACHE STRING
  "Where protobuf-lite + protoc come from: auto | vendored | system (auto = in-tree third_party/protobuf submodule when not cross-compiling, else system find_package)")
set_property(CACHE UVPP_PROTOBUF_PROVIDER PROPERTY STRINGS auto vendored system)
set(UVPP_PROTOC_EXECUTABLE "" CACHE FILEPATH
  "Host protoc executable for UVPP_PROTOBUF=ON (required when UVPP_PROTOBUF_PROVIDER=vendored and cross-compiling)")

if(UVPP_PROTOBUF)
  set(_uvpp_proto_src "${CMAKE_CURRENT_SOURCE_DIR}/third_party/protobuf")
  set(_uvpp_proto_has_vendored FALSE)
  if(EXISTS "${_uvpp_proto_src}/CMakeLists.txt")
    set(_uvpp_proto_has_vendored TRUE)
  endif()
  set(_uvpp_proto_provider "${UVPP_PROTOBUF_PROVIDER}")
  if(_uvpp_proto_provider STREQUAL "auto")
    if(_uvpp_proto_has_vendored AND NOT CMAKE_CROSSCOMPILING)
      set(_uvpp_proto_provider "vendored")
    else()
      set(_uvpp_proto_provider "system")
    endif()
  endif()

  if(_uvpp_proto_provider STREQUAL "vendored")
    if(NOT _uvpp_proto_has_vendored)
      message(FATAL_ERROR
        "uvpp: UVPP_PROTOBUF_PROVIDER=vendored needs third_party/protobuf/CMakeLists.txt "
        "(run git submodule update --init --recursive third_party/protobuf)")
    endif()
    set(_uvpp_proto_cross FALSE)
    if(CMAKE_CROSSCOMPILING OR ANDROID OR IOS)
      set(_uvpp_proto_cross TRUE)
    endif()
    set(protobuf_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(protobuf_BUILD_CONFORMANCE OFF CACHE BOOL "" FORCE)
    set(protobuf_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(protobuf_INSTALL OFF CACHE BOOL "" FORCE)
    set(protobuf_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(protobuf_WITH_ZLIB OFF CACHE BOOL "" FORCE)
    set(protobuf_MSVC_STATIC_RUNTIME OFF CACHE BOOL "" FORCE)
    if(_uvpp_proto_cross)
      set(_uvpp_proto_protoc "${UVPP_PROTOC_EXECUTABLE}")
      if(NOT _uvpp_proto_protoc AND Protobuf_PROTOC_EXECUTABLE)
        set(_uvpp_proto_protoc "${Protobuf_PROTOC_EXECUTABLE}")
      endif()
      if(NOT _uvpp_proto_protoc OR NOT EXISTS "${_uvpp_proto_protoc}")
        message(FATAL_ERROR
          "uvpp: cross-compiling with UVPP_PROTOBUF_PROVIDER=vendored needs a host protoc: "
          "set -DUVPP_PROTOC_EXECUTABLE=/path/to/host/protoc")
      endif()
      set(protobuf_BUILD_PROTOC_BINARIES OFF CACHE BOOL "" FORCE)
      set(protobuf_BUILD_LIBPROTOC OFF CACHE BOOL "" FORCE)
    else()
      set(protobuf_BUILD_PROTOC_BINARIES ON CACHE BOOL "" FORCE)
    endif()
    add_subdirectory("${_uvpp_proto_src}" "${CMAKE_BINARY_DIR}/third_party/protobuf" EXCLUDE_FROM_ALL)
    set_target_properties(libprotobuf-lite PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "$<BUILD_INTERFACE:${_uvpp_proto_src}/src>;$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
    if(NOT TARGET protobuf::libprotobuf-lite)
      message(FATAL_ERROR "uvpp: vendored protobuf did not define protobuf::libprotobuf-lite")
    endif()
    if(_uvpp_proto_cross)
      set(_uvpp_proto_protoc_cmd "${_uvpp_proto_protoc}")
      set(_uvpp_proto_provider_desc "vendored 3.21.12, host protoc ${_uvpp_proto_protoc}")
    else()
      if(NOT TARGET protobuf::protoc)
        message(FATAL_ERROR "uvpp: vendored protobuf did not define protobuf::protoc")
      endif()
      set(_uvpp_proto_protoc_cmd "$<TARGET_FILE:protobuf::protoc>")
      set(_uvpp_proto_provider_desc "vendored 3.21.12, in-tree protoc")
    endif()
  elseif(_uvpp_proto_provider STREQUAL "system")
    # FindProtobuf (CMake >= 3.9) provides protobuf::libprotobuf-lite and
    # protobuf::protoc; override the search with -DProtobuf_* if protobuf lives
    # in a non-standard prefix.
    find_package(Protobuf REQUIRED)
    if(NOT TARGET protobuf::libprotobuf-lite)
      message(FATAL_ERROR
        "uvpp: FindProtobuf did not provide protobuf::libprotobuf-lite "
        "(need the protobuf-lite library; set Protobuf_LITE_LIBRARY)")
    endif()
    if(NOT Protobuf_PROTOC_EXECUTABLE)
      message(FATAL_ERROR "uvpp: FindProtobuf did not provide Protobuf_PROTOC_EXECUTABLE")
    endif()
    set(_uvpp_proto_protoc_cmd "${Protobuf_PROTOC_EXECUTABLE}")
    set(_uvpp_proto_provider_desc "system ${Protobuf_VERSION}, protoc ${Protobuf_PROTOC_EXECUTABLE}")
  else()
    message(FATAL_ERROR "uvpp: unknown UVPP_PROTOBUF_PROVIDER='${UVPP_PROTOBUF_PROVIDER}'")
  endif()

  set(UVPP_PROTO_SCHEMA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
  set(UVPP_PROTO_SCHEMA_FILES
    uvpp/v1/common.proto
    uvpp/v1/envelope.proto
    uvpp/v1/registry.proto
    uvpp/v1/config.proto
    uvpp/v1/index.proto
    uvpp/v1/deploy.proto
    uvpp/v1/heat.proto
    uvpp/v1/signaling.proto)

  # Every schema path (also used as DEPENDS so any schema edit regenerates all
  # outputs; the set is tiny and protoc takes milliseconds).
  set(_uvpp_proto_schema_abs "")
  foreach(_rel IN LISTS UVPP_PROTO_SCHEMA_FILES)
    list(APPEND _uvpp_proto_schema_abs "${UVPP_PROTO_SCHEMA_DIR}/${_rel}")
  endforeach()

  file(MAKE_DIRECTORY "${UVPP_PROTO_GENERATED_DIR}")

  set(_uvpp_proto_gen_cc "")
  foreach(_rel IN LISTS UVPP_PROTO_SCHEMA_FILES)
    string(REGEX REPLACE "\\.proto$" ".pb.cc" _gen_cc "${_rel}")
    string(REGEX REPLACE "\\.proto$" ".pb.h" _gen_h "${_rel}")
    set(_abs_cc "${UVPP_PROTO_GENERATED_DIR}/${_gen_cc}")
    set(_abs_h "${UVPP_PROTO_GENERATED_DIR}/${_gen_h}")
    add_custom_command(
      OUTPUT "${_abs_cc}" "${_abs_h}"
      COMMAND "${_uvpp_proto_protoc_cmd}"
              "--proto_path=${UVPP_PROTO_SCHEMA_DIR}"
              "--cpp_out=${UVPP_PROTO_GENERATED_DIR}"
              "${UVPP_PROTO_SCHEMA_DIR}/${_rel}"
      DEPENDS ${_uvpp_proto_schema_abs}
      COMMENT "protoc ${_rel} (protobuf-lite)"
      VERBATIM)
    list(APPEND _uvpp_proto_gen_cc "${_abs_cc}")
    list(APPEND UVPP_PROTO_GENERATED_HEADERS "${_abs_h}")
  endforeach()

  set(UVPP_PROTO_SOURCES
    src/proto/envelope.cc
    src/proto/registry.cc
    ${_uvpp_proto_gen_cc})
  set(UVPP_PROTOBUF_PROVIDER_RESOLVED "${_uvpp_proto_provider}")
  message(STATUS "uvpp: Protobuf control-plane layer enabled (${_uvpp_proto_provider_desc})")
else()
  message(STATUS "uvpp: UVPP_PROTOBUF=OFF, shared control-plane protobuf layer disabled")
endif()

# registry/config 的值编码桥（docs/PLAN-PROTOBUF.md §5 P2）。它们属于 registry/config
# 模块，但依赖生成码，所以只在 UVPP_PROTOBUF=ON 时进入构建；开关 OFF 时这些
# 翻译单元整体被 `#if UVPP_HAS_WIRE_PROTOBUF` 压成空，因此源码清单可以常备。
set(UVPP_PROTO_WIRE_SOURCES
  src/registry/wire_proto.cc
  src/config/wire_proto.cc
  src/pcdn/resource/wire_proto.cc
  src/pcdn/resource/deploy_wire_proto.cc
  src/pcdn/resource/heat_wire_proto.cc
  src/signaling/signaling_wire_proto.cc
  src/rpc/rpc_envelope.cc)
