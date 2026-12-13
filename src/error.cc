// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/error.h>

#include <string>

#include <uv.h>

namespace uvpp {
namespace {

class UvErrorCategory : public std::error_category {
 public:
  const char* name() const noexcept override { return "uvpp"; }

  std::string message(int code) const override { return StrError(code); }
};

std::string BuildMessage(int code, const std::string& context) {
  std::string text = context;
  if (!text.empty()) {
    text.append(": ");
  }
  text.append(StrError(code));
  text.append(" (");
  text.append(std::to_string(code));
  text.append(")");
  return text;
}

}  // namespace

std::string StrError(int code) {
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

const std::error_category& ErrorCategory() {
  static const UvErrorCategory kCategory;
  return kCategory;
}

Error::Error(int code, std::string context) : std::runtime_error(BuildMessage(code, context)), code_(code) {}

std::error_code Error::ToErrorCode() const noexcept { return std::error_code(code_, ErrorCategory()); }

namespace detail {

void ThrowIfError(int code, const char* context) {
  if (code < 0) {
    throw Error(code, context);
  }
}

void ThrowInvalid(const char* context, const char* reason) {
  throw Error(UV_EINVAL, std::string(context) + ": " + reason);
}

}  // namespace detail
}  // namespace uvpp
