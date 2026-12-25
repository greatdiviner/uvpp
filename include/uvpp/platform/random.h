// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstdint>
#include <string>

#include <uvpp/core/result.h>

namespace uvpp {

class Loop;

template <class T>
class Task;

/// Cryptographically secure random bytes (`uv_random`).
///
/// This is the CSPRNG of the OS - `/dev/urandom`, `getrandom(2)`, `getentropy(2)`,
/// `BCryptGenRandom` - not `std::random_device` and not a seeded `mt19937`. Use it
/// for tokens, nonces, salts, session ids, Request-Ids; use `<random>` for
/// simulations and sharding where reproducibility matters.
///
///     unsigned char token[32];
///     if (uvpp::RandomBytes(token, sizeof(token)) != 0) { ... }
///
/// Never fails on a healthy system, and never returns "low quality" data instead
/// of failing: a blocked/absent entropy source is reported as a negative libuv
/// code (`UV_ENOSYS`, `UV_EIO`), which is exactly the behaviour a secret needs.

/// Fills |buffer| with |size| random bytes. Blocking (no loop, no callback, any
/// thread): the kernel call takes microseconds and does not wait for I/O, so the
/// synchronous form is the right one for token generation inside a handler.
///
/// Returns 0, `UV_EINVAL` for a null buffer with a non-zero size, or `UV_E2BIG`
/// above 2 GiB.
UVPP_API int RandomBytes(void* buffer, std::size_t size);

/// One random 64-bit value - the "why am I filling an array for one number" case.
/// Returns the same codes as RandomBytes().
UVPP_API int RandomUInt64(std::uint64_t* out);

/// |bytes| random bytes as 2*|bytes| lowercase hex characters (an id you can put
/// in a log line or a header). Appends to |out|, which is cleared first.
UVPP_API int RandomHex(std::string* out, std::size_t bytes);

/// `uv_random` on the libuv thread pool, for callers already inside a coroutine.
///
///     co_await uvpp::RandomFill(loop, token, sizeof(token));
///
/// The blocking form above is cheap enough that most code should not need this;
/// it exists for the "generate 64 MiB of test data" and "never block the loop,
/// not even for a microsecond" cases. |buffer| must stay alive and unfreed until
/// the task resumes - the coroutine does not copy it.
UVPP_API Task<Result<void>> RandomFill(Loop* loop, void* buffer, std::size_t size);

}  // namespace uvpp
