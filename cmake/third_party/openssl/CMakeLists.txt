# CMake front-end for third_party/openssl.
#
# Upstream OpenSSL has no CMake support: its build system is `perl Configure`
# plus a generated Makefile.  This file makes CMake the *driver* without
# re-deriving anything that Configure already decided:
#
#   * `Configure` runs only to write `configdata.pm` and the build tree layout;
#   * `make build_generated` runs the upstream rules that expand *.h.in and
#     rewrite the per-arch asm from the .pl scripts — it compiles nothing;
#   * `gen_cmake.pl` renders `configdata.pm` + the generated Makefile into
#     `openssl-build.cmake`: one OBJECT library per upstream archive, with the
#     per-source include dirs, defines and generated-file dependencies that
#     configdata records;
#   * every compile and every link after that is a CMake target.
#
# The result is a normal static OpenSSL (libcrypto + libssl) built from
# third_party/openssl by this build system, with no system OpenSSL lookup and
# no build-time download.  `OpenSSL::SSL` / `OpenSSL::Crypto` are provided as
# aliases so the rest of the tree (and any nested project that links OpenSSL)
# links exactly this copy.
#
# KTLS: enabled by default on Linux (`enable-ktls`).  A `no-ktls` OpenSSL makes
# every kTLS measurement impossible, so the option exists only to A/B the
# kernel path against the user-space path.

if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
  return()
endif()

set(UVPP_OPENSSL_IN_TREE_SRC "${CMAKE_SOURCE_DIR}/third_party/openssl"
    CACHE PATH "third_party/openssl submodule used as the only OpenSSL source")
option(UVPP_OPENSSL_KTLS
  "Configure third_party/openssl with enable-ktls (Linux; required for kernel TLS measurements)" ON)

if(NOT EXISTS "${UVPP_OPENSSL_IN_TREE_SRC}/Configure")
  message(FATAL_ERROR
    "uvpp: third_party/openssl is missing. OpenSSL is vendored as a submodule and "
    "is the only supported source (no system lookup, no download): "
    "run `git submodule update --init --recursive third_party/openssl`.")
endif()

find_package(Perl REQUIRED)
find_package(Threads REQUIRED)

set(OSSL_SRC "${UVPP_OPENSSL_IN_TREE_SRC}")
set(OSSL_BLD "${CMAKE_BINARY_DIR}/third_party/openssl-build")
file(MAKE_DIRECTORY "${OSSL_BLD}")

set(_ktls "")
if(UVPP_OPENSSL_KTLS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(_ktls "enable-ktls")
endif()

# --- step 1: Configure (decides the layout; compiles nothing) ----------------
execute_process(
  COMMAND "${PERL_EXECUTABLE}" "${OSSL_SRC}/Configure"
          no-shared no-module no-apps no-docs no-tests -fPIC ${_ktls}
          "--libdir=lib" "--prefix=${OSSL_BLD}/install"
          "--openssldir=${OSSL_BLD}/install/ssl"
  WORKING_DIRECTORY "${OSSL_BLD}"
  RESULT_VARIABLE _cfg_rc
  OUTPUT_VARIABLE _cfg_out
  ERROR_VARIABLE _cfg_err)
if(NOT _cfg_rc EQUAL 0)
  message(FATAL_ERROR "uvpp: third_party/openssl Configure failed:\n${_cfg_out}\n${_cfg_err}")
endif()

# --- step 2: generated sources (upstream rules, no compiler) -----------------
execute_process(
  COMMAND "${CMAKE_MAKE_PROGRAM}" build_generated
  WORKING_DIRECTORY "${OSSL_BLD}"
  RESULT_VARIABLE _bgen_rc
  OUTPUT_VARIABLE _bgen_out
  ERROR_VARIABLE _bgen_err)
if(NOT _bgen_rc EQUAL 0)
  message(FATAL_ERROR "uvpp: third_party/openssl build_generated failed:\n${_bgen_out}\n${_bgen_err}")
endif()

# --- step 3: object lists from configdata.pm --------------------------------
# The list of Makefile-only generated files (asm rewrites, generated headers)
# is produced by the same manifest generator; they are materialised before the
# manifest is re-rendered, so they enter the target as ordinary sources.
execute_process(
  COMMAND "${PERL_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gen_cmake.pl"
          "${OSSL_BLD}" "${OSSL_BLD}/openssl-build.cmake"
  RESULT_VARIABLE _gen_rc
  OUTPUT_VARIABLE _gen_out
  ERROR_VARIABLE _gen_err)
if(NOT _gen_rc EQUAL 0)
  message(FATAL_ERROR "uvpp: openssl manifest generation failed:\n${_gen_out}\n${_gen_err}")
endif()
file(STRINGS "${OSSL_BLD}/openssl-build.cmake.gen.txt" OSSL_GENERATED)
if(OSSL_GENERATED)
  execute_process(
    COMMAND "${CMAKE_MAKE_PROGRAM}" ${OSSL_GENERATED}
    WORKING_DIRECTORY "${OSSL_BLD}"
    RESULT_VARIABLE _gs_rc
    OUTPUT_VARIABLE _gs_out
    ERROR_VARIABLE _gs_err)
  if(NOT _gs_rc EQUAL 0)
    message(FATAL_ERROR "uvpp: openssl generated-source step failed:\n${_gs_out}\n${_gs_err}")
  endif()
  execute_process(
    COMMAND "${PERL_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/gen_cmake.pl"
            "${OSSL_BLD}" "${OSSL_BLD}/openssl-build.cmake"
    RESULT_VARIABLE _gen2_rc
    OUTPUT_VARIABLE _gen2_out
    ERROR_VARIABLE _gen2_err)
  if(NOT _gen2_rc EQUAL 0)
    message(FATAL_ERROR "uvpp: openssl manifest generation (second pass) failed:\n${_gen2_out}\n${_gen2_err}")
  endif()
endif()

include("${OSSL_BLD}/openssl-build.cmake")

# The three path macros need quoting that CMake and then the compiler would
# re-escape, so they are written into a header and force-included instead.
file(WRITE "${OSSL_BLD}/openssl_prefix_defines.h" "#pragma once\n")
foreach(_pd IN LISTS OSSL_PATH_DEFINES)
  string(FIND "${_pd}" "=" _eq)
  string(SUBSTRING "${_pd}" 0 ${_eq} _name)
  math(EXPR _vs "${_eq} + 1")
  string(SUBSTRING "${_pd}" ${_vs} -1 _value)
  file(APPEND "${OSSL_BLD}/openssl_prefix_defines.h" "#define ${_name} \"${_value}\"\n")
endforeach()


foreach(_lib libcrypto libssl libdefault liblegacy libcommon libtemplate)
  if(TARGET ossl_${_lib}_obj)
    target_include_directories(ossl_${_lib}_obj PRIVATE
      "${OSSL_SRC}" "${OSSL_SRC}/include" "${OSSL_BLD}/include" "${OSSL_BLD}"
      "${OSSL_SRC}/providers/common/include"
      "${OSSL_SRC}/providers/implementations/include"
      # The der_*.h headers are generated into the build tree, not the source
      # tree, so both copies of these include roots are needed.
      "${OSSL_BLD}/providers/common/include"
      "${OSSL_BLD}/providers/implementations/include"
      "${OSSL_SRC}/providers/fips/include"
      "${OSSL_BLD}/providers/fips/include")
    target_compile_options(ossl_${_lib}_obj PRIVATE ${OSSL_COMMON_OPTIONS})
    target_compile_options(ossl_${_lib}_obj PRIVATE -fPIC -fno-strict-aliasing
      -Wno-deprecated-declarations
      -include "${OSSL_BLD}/openssl_prefix_defines.h")
  endif()
endforeach()

# --- step 4: libcrypto and libssl -------------------------------------------
# libdefault/liblegacy/libcommon/libtemplate are subsets already contained in
# libcrypto's object set, so only the two public archives are materialised.
# Upstream's libcrypto.a also carries the libdefault/liblegacy/libcommon/
# libtemplate object sets (they are sub-archives of the same archive, not
# separate libraries).  They hold objects nothing else pulls in — e.g.
# providers/common/der/libcommon-lib-der_rsa_gen.o defines the DER OIDs that
# der_rsa_sig.c references — so they must be archived into libcrypto too.
set(_ossl_crypto_objs $<TARGET_OBJECTS:ossl_libcrypto_obj>)
foreach(_extra IN ITEMS libcommon libdefault liblegacy libtemplate)
  if(TARGET ossl_${_extra}_obj)
    list(APPEND _ossl_crypto_objs $<TARGET_OBJECTS:ossl_${_extra}_obj>)
  endif()
endforeach()
add_library(uvpp_openssl_crypto STATIC ${_ossl_crypto_objs})
add_library(uvpp_openssl_ssl STATIC
  $<TARGET_OBJECTS:ossl_libssl_obj>)
target_link_libraries(uvpp_openssl_crypto PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
target_link_libraries(uvpp_openssl_ssl PUBLIC uvpp_openssl_crypto)
foreach(_t IN ITEMS uvpp_openssl_crypto uvpp_openssl_ssl)
  target_include_directories(${_t} PUBLIC
    $<BUILD_INTERFACE:${OSSL_SRC}/include>
    $<BUILD_INTERFACE:${OSSL_BLD}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
endforeach()
set_target_properties(uvpp_openssl_crypto PROPERTIES OUTPUT_NAME crypto
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set_target_properties(uvpp_openssl_ssl PROPERTIES OUTPUT_NAME ssl
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
# Nested builds driven by ExternalProject (libpq) link these archives by path.
set(UVPP_OPENSSL_LIB_DIR "${CMAKE_BINARY_DIR}/lib" CACHE INTERNAL "")
install(TARGETS uvpp_openssl_crypto uvpp_openssl_ssl EXPORT uvpp-targets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY "${OSSL_SRC}/include/openssl" DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
add_library(OpenSSL::Crypto ALIAS uvpp_openssl_crypto)
add_library(OpenSSL::SSL ALIAS uvpp_openssl_ssl)

# Version comes from the submodule itself, so the reported number, the header
# and the compiled code can never disagree.
file(READ "${OSSL_SRC}/VERSION.dat" _vdat)
string(REGEX MATCH "MAJOR=([0-9]+)" _ "${_vdat}")
set(_vmaj "${CMAKE_MATCH_1}")
string(REGEX MATCH "MINOR=([0-9]+)" _ "${_vdat}")
set(_vmin "${CMAKE_MATCH_1}")
string(REGEX MATCH "PATCH=([0-9]+)" _ "${_vdat}")
set(_vpat "${CMAKE_MATCH_1}")
set(OPENSSL_VERSION "${_vmaj}.${_vmin}.${_vpat}")
set(OPENSSL_VERSION "${OPENSSL_VERSION}" PARENT_SCOPE)
set(OPENSSL_FOUND TRUE PARENT_SCOPE)
set(OPENSSL_INCLUDE_DIR "${OSSL_SRC}/include;${OSSL_BLD}/include" PARENT_SCOPE)
set(OPENSSL_LIBRARIES "OpenSSL::SSL;OpenSSL::Crypto" PARENT_SCOPE)
set(OPENSSL_SSL_LIBRARIES "OpenSSL::SSL" PARENT_SCOPE)
set(OPENSSL_CRYPTO_LIBRARIES "OpenSSL::Crypto" PARENT_SCOPE)
set(OPENSSL_ROOT_DIR "${OSSL_BLD}" PARENT_SCOPE)
set(UVPP_OPENSSL_RESOLVED_VERSION "${OPENSSL_VERSION}" CACHE INTERNAL "")
set(UVPP_OPENSSL_RESOLVED_SOURCE "third_party/openssl (submodule, CMake build)" CACHE INTERNAL "")
set(UVPP_OPENSSL_RESOLVED_KTLS "${_ktls}" CACHE INTERNAL "")
set(_ktls_note "")
if(_ktls)
  set(_ktls_note ", ktls")
endif()
message(STATUS "uvpp: OpenSSL ${OPENSSL_VERSION} (third_party/openssl, CMake build${_ktls_note})")
