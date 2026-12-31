// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/web/filter.h>

#include <cstddef>
#include <memory>

namespace uvpp {
namespace filter {
namespace internal {

/// Defined in `filter_deflate.cc` when `UVPP_HAS_FILTER_ZLIB=1`, and as a stub returning
/// `UV_ENOTSUP` otherwise. |window_bits|: -15 raw DEFLATE, 15 zlib, 31 gzip.
std::shared_ptr<Codec> CreateDeflate(std::shared_ptr<Codec> inner, int window_bits, int level,
                                     std::size_t max_expansion, int* error);

/// Defined in `filter_crypto.cc` when `UVPP_HAS_FILTER_CRYPTO=1`, and as a stub returning
/// `UV_ENOTSUP` otherwise.
std::shared_ptr<Codec> CreateAead(std::shared_ptr<Codec> inner, Cipher cipher, AeadOptions options,
                                  int* error);

}  // namespace internal
}  // namespace filter
}  // namespace uvpp
