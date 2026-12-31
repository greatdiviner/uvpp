// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

/// Symbol visibility for a shared uvpp.
///
/// Static builds (the default) define nothing here, so UVPP_API expands to
/// nothing and every symbol keeps the compiler's default visibility.
///
/// Shared builds pass -DUVPP_BUILD_SHARED=ON, which makes CMake publish
/// UVPP_SHARED to consumers and UVPP_BUILDING_LIBRARY only while compiling
/// uvpp itself. On Windows that becomes dllexport/dllimport instead of
/// WINDOWS_EXPORT_ALL_SYMBOLS (which exports far more than the API), on ELF and
/// Mach-O it becomes default visibility while the rest is compiled with
/// -fvisibility=hidden, so `detail::` helpers and std:: machinery do not leak
/// into a host application's symbol table.
///
/// uvpp::detail is *not* part of the API contract even where it is exported:
/// the base classes and state machines in the public headers are still
/// implementation details (see docs/DESIGN.md).

#if defined(_WIN32) && defined(UVPP_SHARED)
#if defined(UVPP_BUILDING_LIBRARY)
#define UVPP_API __declspec(dllexport)
#else
#define UVPP_API __declspec(dllimport)
#endif
#elif defined(UVPP_SHARED) && defined(__GNUC__)
#define UVPP_API __attribute__((visibility("default")))
#else
#define UVPP_API
#endif
