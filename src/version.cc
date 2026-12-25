// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// The libuv version floor, enforced against the header that is actually
// compiled - not against what CMake happened to find. The configure-time check
// in CMakeLists.txt gives a readable message; this one cannot be bypassed by a
// build system that hands us a different libuv.

#include <uv.h>

#include <uvpp/version.h>

namespace {

// 1.41.0: uv_pipe_bind2 / uv_pipe_connect2 (length aware names, the only way
// to pass a leading-NUL abstract socket name) and uv_udp_getpeername.
constexpr unsigned kMinUvVersionHex = (1u << 16) | (41u << 8) | 0u;

static_assert(UV_VERSION_HEX >= static_cast<int>(kMinUvVersionHex),
              "uvpp requires libuv >= 1.41.0: uv_pipe_bind2/uv_pipe_connect2 are "
              "needed for abstract-namespace pipe names, and code paths below "
              "that floor are not tested. Bump UVPP_LIBUV_TAG or install a newer "
              "libuv.");

// A translation unit is needed for the assert alone; this function gives the
// linker something to attach and makes the version visible at run time for
// support reports.
const char* kLibuvVersionAnchor = uv_version_string();

}  // namespace

namespace uvpp {

/// uvpp version string, identical to UVPP_VERSION_STRING.
const char* VersionString() noexcept { return UVPP_VERSION_STRING; }

/// libuv version uvpp was compiled against, e.g. "1.53.0".
const char* LibuvVersionString() noexcept { return kLibuvVersionAnchor; }

}  // namespace uvpp
