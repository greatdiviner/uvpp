// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/loop.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

namespace uvpp_test {

std::vector<TestCase>& Registry() {
  static std::vector<TestCase> registry;
  return registry;
}

Registrar::Registrar(const char* name, void (*function)()) {
  Registry().push_back(TestCase{name, function});
}

void ReportFailure(const char* file, int line, const std::string& message) {
  char location[512];
  std::snprintf(location, sizeof(location), "%s:%d", file, line);
  throw Failure(std::string(location) + ": " + message);
}

int RunAll(const char* filter) {
  auto& registry = Registry();
  int failed = 0;
  int ran = 0;

  for (const TestCase& test : registry) {
    if (filter != nullptr && std::strstr(test.name, filter) == nullptr) {
      continue;
    }

    ++ran;
    std::printf("[ RUN      ] %s\n", test.name);
    std::fflush(stdout);
    const std::size_t close_failures_before = uvpp::Loop::CloseFailures();
    try {
      test.function();
      // A loop that could not close cleanly means a raw uv_xxx_t outlived its
      // owner. Checking here covers every test without asking each one to
      // remember, and costs one relaxed atomic load.
      const std::size_t close_failures_after = uvpp::Loop::CloseFailures();
      if (close_failures_after != close_failures_before) {
        throw Failure("a uv_loop_t reported leftover handles at teardown (" +
                      std::to_string(close_failures_after - close_failures_before) +
                      " loop(s) hit UV_EBUSY)");
      }
      std::printf("[       OK ] %s\n", test.name);
    } catch (const Failure& failure) {
      ++failed;
      std::printf("[  FAILED  ] %s\n            %s\n", test.name, failure.what());
    } catch (const std::exception& error) {
      ++failed;
      std::printf("[  FAILED  ] %s\n            unexpected exception: %s\n", test.name,
                  error.what());
    } catch (...) {
      ++failed;
      std::printf("[  FAILED  ] %s\n            unknown exception\n", test.name);
    }
    std::fflush(stdout);
  }

  std::printf("\n%d tests, %d failed\n", ran, failed);
  return failed == 0 ? 0 : 1;
}

}  // namespace uvpp_test

int main(int argc, char** argv) {
  return uvpp_test::RunAll(argc > 1 ? argv[1] : nullptr);
}
