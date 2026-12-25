// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/error.h>

#include <string>

#include <uv.h>

namespace uvpp {

const char* ErrorName(int code) {
  if (code == 0) {
    return "OK";
  }
  // uv_err_name() points into thread local static storage, valid until the next
  // call on this thread - fine for a "format and forget" API.
  const char* name = uv_err_name(code);
  return name != nullptr ? name : "UNKNOWN";
}

std::string StrError(int code) {
  if (code == 0) {
    return "OK";
  }

  char name_buffer[64] = {0};
  char message_buffer[256] = {0};

  const char* name = uv_err_name_r(code, name_buffer, sizeof(name_buffer));
  const char* message = uv_strerror_r(code, message_buffer, sizeof(message_buffer));

  std::string text;
  if (name != nullptr && name[0] != '\0') {
    text.assign(name);
    text.append(": ");
  }
  text.append(message != nullptr ? message : "unknown error");
  return text;
}

}  // namespace uvpp
