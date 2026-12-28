// uvpp - public version header.
//
// SPDX-License-Identifier: MIT
//
// The version numbers below are the single source of truth for uvpp releases:
// the top-level CMakeLists.txt parses this file before project() to derive
// PROJECT_VERSION, package metadata and SONAME. Edit only this file on a bump.
// This header is self-contained: C code gets the macros only, C++ code also
// gets the runtime version queries declared below.

#pragma once

#define UVPP_VERSION_MAJOR 5
<<<<<<< HEAD
#define UVPP_VERSION_MINOR 21
#define UVPP_VERSION_PATCH 1
=======
#define UVPP_VERSION_MINOR 21
#define UVPP_VERSION_PATCH 1
>>>>>>> fd13704 (perf(ws): uncork before parking, stop reading the real clock for heartbeats (v5.19.3))

// Internal helpers: the extra indirection expands the numeric macros before
// stringifying them, so "5" "." "2" "." "0" concatenates to "5.2.0".
#define UVPP_DETAIL_STRINGIFY_IMPL(x) #x
#define UVPP_DETAIL_STRINGIFY(x) UVPP_DETAIL_STRINGIFY_IMPL(x)

/// Version string derived from the three numeric macros; never edited by hand.
#define UVPP_VERSION_STRING                        \
  UVPP_DETAIL_STRINGIFY(UVPP_VERSION_MAJOR) "."    \
  UVPP_DETAIL_STRINGIFY(UVPP_VERSION_MINOR) "."    \
  UVPP_DETAIL_STRINGIFY(UVPP_VERSION_PATCH)

/// Integer form for compile-time comparisons: (major * 10000 + minor * 100 + patch).
#define UVPP_VERSION_NUMBER \
  (UVPP_VERSION_MAJOR * 10000 + UVPP_VERSION_MINOR * 100 + UVPP_VERSION_PATCH)

/// True when the compiled uvpp version is at least major.minor.patch.
#define UVPP_VERSION_AT_LEAST(major, minor, patch) \
  (UVPP_VERSION_NUMBER >= ((major) * 10000 + (minor) * 100 + (patch)))

#ifdef __cplusplus
#include <uvpp/core/export.h>

namespace uvpp {

/// uvpp version string, identical to UVPP_VERSION_STRING.
UVPP_API const char* VersionString() noexcept;

/// libuv version uvpp was compiled against, e.g. "1.53.0". Useful in a bug
/// report when the runtime libuv and the build-time libuv differ.
UVPP_API const char* LibuvVersionString() noexcept;

}  // namespace uvpp
#endif
