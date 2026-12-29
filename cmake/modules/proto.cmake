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

if(UVPP_PROTOBUF)
  # FindProtobuf (CMake >= 3.9) provides protobuf::libprotobuf-lite and
  # protobuf::protoc; override the search with -DProtobuf_* if protobuf lives
  # in a non-standard prefix.
  find_package(Protobuf REQUIRED)
  if(NOT TARGET protobuf::libprotobuf-lite)
    message(FATAL_ERROR
      "uvpp: FindProtobuf did not provide protobuf::libprotobuf-lite "
      "(need the protobuf-lite library; set Protobuf_LITE_LIBRARY)")
  endif()

  set(UVPP_PROTO_SCHEMA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
  set(UVPP_PROTO_SCHEMA_FILES
    uvpp/v1/common.proto
    uvpp/v1/envelope.proto)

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
      COMMAND "${Protobuf_PROTOC_EXECUTABLE}"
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
  message(STATUS "uvpp: Protobuf control-plane layer enabled (protoc ${Protobuf_VERSION})")
else()
  message(STATUS "uvpp: UVPP_PROTOBUF=OFF, shared control-plane protobuf layer disabled")
endif()