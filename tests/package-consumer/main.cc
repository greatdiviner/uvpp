// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Smoke test for the installed package: include the umbrella header through
// #include <uvpp/uvpp.h> (generated version.h included), run one timer, exit
// non-zero on any failure. It deliberately uses only the parts of the API that
// no build option can switch off.

#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {

int Fail(const char* what, int rc) {
  std::fprintf(stderr, "consumer: %s failed: %s\n", what, uvpp::StrError(rc).c_str());
  return 1;
}

}  // namespace

int main() {
  std::printf("consumer: headers report uvpp %s, package expected %s\n",
              UVPP_VERSION_STRING, UVPP_EXPECTED_PACKAGE_VERSION);
  if (std::strcmp(UVPP_VERSION_STRING, UVPP_EXPECTED_PACKAGE_VERSION) != 0) {
    std::fprintf(stderr, "consumer: header and package versions disagree\n");
    return 1;
  }

  int rc = 0;
  std::shared_ptr<uvpp::Loop> loop = uvpp::Loop::Create({}, &rc);
  if (!loop) return Fail("Loop::Create", rc);

  int fired = 0;
  std::shared_ptr<uvpp::Timer> timer = loop->MakeTimer(&rc);
  if (!timer) return Fail("Loop::MakeTimer", rc);

  rc = timer->Start(std::chrono::milliseconds(1), [&fired, &loop] {
    ++fired;
    loop->Stop();
  });
  if (rc < 0) return Fail("Timer::Start", rc);

  if (!loop->Run()) {
    std::fprintf(stderr, "consumer: loop did not run\n");
    return 1;
  }

  timer.reset();
  if (fired != 1) {
    std::fprintf(stderr, "consumer: timer fired %d times\n", fired);
    return 1;
  }

  std::printf("consumer: OK (libuv %s)\n", uv_version_string());
  return 0;
}
