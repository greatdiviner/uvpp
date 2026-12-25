// Minimal dependency-free test framework: a tiny gtest lookalike.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace uvpp_test {

/// Thrown by CHECK macros; caught by the runner.
class Failure : public std::runtime_error {
 public:
  explicit Failure(const std::string& message) : std::runtime_error(message) {}
};

struct TestCase {
  const char* name;
  void (*function)();
};

std::vector<TestCase>& Registry();

struct Registrar {
  Registrar(const char* name, void (*function)());
};

void ReportFailure(const char* file, int line, const std::string& message);

template <typename T>
std::string Describe(const T& value) {
  std::ostringstream stream;
  stream << value;
  return stream.str();
}

int RunAll(const char* filter = nullptr);

}  // namespace uvpp_test

#define UVPP_TEST(suite, name)                                                       \
  static void suite##_##name##_body();                                               \
  static ::uvpp_test::Registrar suite##_##name##_registrar(#suite "." #name,         \
                                                           &suite##_##name##_body);   \
  static void suite##_##name##_body()

#define CHECK(condition)                                                             \
  do {                                                                               \
    if (!(condition)) {                                                              \
      ::uvpp_test::ReportFailure(__FILE__, __LINE__, "CHECK(" #condition ")");        \
    }                                                                                \
  } while (false)

#define CHECK_EQ(actual, expected)                                                   \
  do {                                                                               \
    const auto& uvpp_test_actual = (actual);                                         \
    const auto& uvpp_test_expected = (expected);                                     \
    if (!(uvpp_test_actual == uvpp_test_expected)) {                                 \
      ::uvpp_test::ReportFailure(                                                    \
          __FILE__, __LINE__,                                                        \
          std::string("CHECK_EQ(" #actual ", " #expected "): ") +                    \
              ::uvpp_test::Describe(uvpp_test_actual) + " != " +                      \
              ::uvpp_test::Describe(uvpp_test_expected));                             \
    }                                                                                \
  } while (false)

#define CHECK_GE(actual, expected)                                                   \
  do {                                                                               \
    const auto& uvpp_test_actual = (actual);                                         \
    const auto& uvpp_test_expected = (expected);                                     \
    if (!(uvpp_test_actual >= uvpp_test_expected)) {                                 \
      ::uvpp_test::ReportFailure(                                                    \
          __FILE__, __LINE__,                                                        \
          std::string("CHECK_GE(" #actual ", " #expected "): ") +                    \
              ::uvpp_test::Describe(uvpp_test_actual) + " < " +                       \
              ::uvpp_test::Describe(uvpp_test_expected));                             \
    }                                                                                \
  } while (false)

#define CHECK_TRUE(condition) CHECK(condition)
#define CHECK_FALSE(condition) CHECK(!(condition))
