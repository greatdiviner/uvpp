// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <string>

#include <uvpp/core/export.h>

namespace uvpp {

/// 错误码约定（全库统一，没有异常）：
///
///   0        成功
///   < 0      libuv 的负错误码，例如 UV_ECONNREFUSED
///
/// 每个可能失败的操作都返回 int，调用方必须检查。需要具体原因时：
///
///   int rc = tcp->Connect(addr, cb);
///   if (rc < 0) fprintf(stderr, "%s\n", uvpp::StrError(rc).c_str());
using ErrorCode = int;

/// "EBUSY: resource busy or locked"（|code| 为 0 时返回 "OK"）。
UVPP_API std::string StrError(int code);

/// 只要符号名："EBUSY"（|code| 为 0 时返回 "OK"）。
UVPP_API const char* ErrorName(int code);

namespace detail {

/// 把 |rc| 写进 |out|（|out| 允许为 null）并原样返回，方便
/// `return detail::StoreError(error, uv_xxx(...));` 这种一行写法。
inline int StoreError(int* out, int rc) noexcept {
  if (out != nullptr) {
    *out = rc;
  }
  return rc;
}

}  // namespace detail
}  // namespace uvpp
