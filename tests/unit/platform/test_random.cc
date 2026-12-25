// Tests for uvpp/platform/random.h: the OS CSPRNG, in blocking and coroutine form.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;

/// "All bytes identical" is the signature of a broken/stubbed source: real
/// entropy never produces 64 equal bytes.
bool AllBytesEqual(const unsigned char* data, std::size_t size) {
  for (std::size_t i = 1; i < size; ++i) {
    if (data[i] != data[0]) {
      return false;
    }
  }
  return true;
}

struct FillOutcome {
  std::atomic<bool> done{false};
  std::atomic<int> status{-1};
};

Task<void> FillInto(Loop* loop, unsigned char* buffer, std::size_t size, FillOutcome* out) {
  Result<void> filled = co_await uvpp::RandomFill(loop, buffer, size);
  out->status.store(filled ? 0 : filled.error());
  out->done.store(true);
}

}  // namespace

UVPP_TEST(random, bytes_are_not_constant_and_differ_between_draws) {
  unsigned char first[64];
  unsigned char second[64];
  std::memset(first, 0, sizeof(first));
  std::memset(second, 0, sizeof(second));

  CHECK_EQ(uvpp::RandomBytes(first, sizeof(first)), 0);
  CHECK_EQ(uvpp::RandomBytes(second, sizeof(second)), 0);

  CHECK_FALSE(AllBytesEqual(first, sizeof(first)));
  // 64 bytes colliding twice is 2^-512: a fixed/zeroed source is the only way
  // this fails.
  CHECK_TRUE(std::memcmp(first, second, sizeof(first)) != 0);
  // Not still the buffer we zeroed.
  unsigned char zero[64];
  std::memset(zero, 0, sizeof(zero));
  CHECK_TRUE(std::memcmp(first, zero, sizeof(first)) != 0);
}

UVPP_TEST(random, zero_size_is_a_noop_and_bad_arguments_are_rejected) {
  unsigned char buffer[4] = {0xAA, 0xBB, 0xCC, 0xDD};
  CHECK_EQ(uvpp::RandomBytes(buffer, 0), 0);
  CHECK_EQ(uvpp::RandomBytes(nullptr, 0), 0);
  // The buffer must be untouched by a zero-length request.
  CHECK_EQ(buffer[0], static_cast<unsigned char>(0xAA));
  CHECK_EQ(buffer[3], static_cast<unsigned char>(0xDD));

  CHECK_EQ(uvpp::RandomBytes(nullptr, 8), static_cast<int>(UV_EINVAL));
  // uv_random's own documented limit.
  std::uint64_t one = 0;
  CHECK_EQ(uvpp::RandomUInt64(nullptr), static_cast<int>(UV_EINVAL));
  CHECK_EQ(uvpp::RandomUInt64(&one), 0);
  CHECK_TRUE(one != 0);
}

UVPP_TEST(random, uint64_draws_differ) {
  std::uint64_t values[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  for (std::uint64_t& value : values) {
    CHECK_EQ(uvpp::RandomUInt64(&value), 0);
  }
  bool any_difference = false;
  for (std::size_t i = 1; i < 8; ++i) {
    if (values[i] != values[0]) {
      any_difference = true;
    }
  }
  CHECK_TRUE(any_difference);
  CHECK_TRUE(values[0] != 0);
}

UVPP_TEST(random, hex_is_lowercase_and_the_right_length) {
  std::string hex;
  CHECK_EQ(uvpp::RandomHex(&hex, 16), 0);
  CHECK_EQ(hex.size(), std::size_t{32});
  for (char c : hex) {
    const bool digit = c >= '0' && c <= '9';
    const bool lower = c >= 'a' && c <= 'f';
    CHECK_TRUE(digit || lower);
  }

  // Two draws of the same length differ (16 bytes = 128 bits).
  std::string other;
  CHECK_EQ(uvpp::RandomHex(&other, 16), 0);
  CHECK_TRUE(hex != other);

  // Zero bytes is an empty string, not an error; the output is cleared first.
  CHECK_EQ(uvpp::RandomHex(&hex, 0), 0);
  CHECK_TRUE(hex.empty());

  // A size above the internal 1 KiB chunk exercises the loop over chunks.
  CHECK_EQ(uvpp::RandomHex(&hex, 5000), 0);
  CHECK_EQ(hex.size(), std::size_t{10000});

  CHECK_EQ(uvpp::RandomHex(nullptr, 4), static_cast<int>(UV_EINVAL));
}

UVPP_TEST(random, coroutine_fill_works_on_the_loop) {
  LoopThread thread("uvpp.random.fill");
  CHECK_EQ(thread.Start(), 0);

  unsigned char buffer[32];
  std::memset(buffer, 0, sizeof(buffer));
  FillOutcome outcome;
  UVPP_GO(thread.loop(), FillInto(thread.loop(), buffer, sizeof(buffer), &outcome));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load(); }, 10s));
  CHECK_EQ(outcome.status.load(), 0);
  CHECK_FALSE(AllBytesEqual(buffer, sizeof(buffer)));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(random, two_concurrent_fills_both_complete) {
  LoopThread thread("uvpp.random.parallel");
  CHECK_EQ(thread.Start(), 0);

  unsigned char first[16];
  unsigned char second[16];
  std::memset(first, 0, sizeof(first));
  std::memset(second, 0, sizeof(second));
  FillOutcome a;
  FillOutcome b;
  UVPP_GO(thread.loop(), FillInto(thread.loop(), first, sizeof(first), &a));
  UVPP_GO(thread.loop(), FillInto(thread.loop(), second, sizeof(second), &b));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return a.done.load() && b.done.load(); }, 10s));
  CHECK_EQ(a.status.load(), 0);
  CHECK_EQ(b.status.load(), 0);
  CHECK_TRUE(std::memcmp(first, second, sizeof(first)) != 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(random, coroutine_fill_validates_its_arguments) {
  LoopThread thread("uvpp.random.args");
  CHECK_EQ(thread.Start(), 0);

  FillOutcome no_loop;
  unsigned char buffer[8];
  UVPP_GO(thread.loop(), FillInto(nullptr, buffer, sizeof(buffer), &no_loop));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return no_loop.done.load(); }, 5s));
  CHECK_EQ(no_loop.status.load(), static_cast<int>(UV_EINVAL));

  FillOutcome no_buffer;
  UVPP_GO(thread.loop(), FillInto(thread.loop(), nullptr, 8, &no_buffer));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return no_buffer.done.load(); }, 5s));
  CHECK_EQ(no_buffer.status.load(), static_cast<int>(UV_EINVAL));

  thread.Stop();
  thread.Join();
}
