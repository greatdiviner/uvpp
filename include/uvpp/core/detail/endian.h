// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

// Legacy C-compatible little-endian load/store wrappers.
//
// The single implementation now lives in
// <uvpp/core/detail/codec/primitive_c.h>, shared with the C++ util::codec
// layer.  This header remains as a thin shim for vendored C sources
// (third_party/kcp/ikcp.c) and for existing C++ call sites that have not yet
// moved to util::codec; no byte-order logic is duplicated here.

#ifndef UVPP_DETAIL_ENDIAN_H_
#define UVPP_DETAIL_ENDIAN_H_

#include <uvpp/core/detail/codec/primitive_c.h>

#define UVPP_INLINE inline

static UVPP_INLINE uint16_t uvpp_load_le16(const void* p) {
  return uvpp_codec_load_u16_le(p);
}

static UVPP_INLINE uint32_t uvpp_load_le32(const void* p) {
  return uvpp_codec_load_u32_le(p);
}

static UVPP_INLINE uint64_t uvpp_load_le64(const void* p) {
  return uvpp_codec_load_u64_le(p);
}

static UVPP_INLINE uint16_t uvpp_load_be16(const void* p) {
  return uvpp_codec_load_u16_be(p);
}

static UVPP_INLINE uint32_t uvpp_load_be32(const void* p) {
  return uvpp_codec_load_u32_be(p);
}

static UVPP_INLINE unsigned char* uvpp_store_le16(void* p, uint16_t v) {
  uvpp_codec_store_u16_le(p, v);
  return (unsigned char*)p + 2;
}

static UVPP_INLINE unsigned char* uvpp_store_le32(void* p, uint32_t v) {
  uvpp_codec_store_u32_le(p, v);
  return (unsigned char*)p + 4;
}

static UVPP_INLINE unsigned char* uvpp_store_le64(void* p, uint64_t v) {
  uvpp_codec_store_u64_le(p, v);
  return (unsigned char*)p + 8;
}

static UVPP_INLINE unsigned char* uvpp_store_be16(void* p, uint16_t v) {
  uvpp_codec_store_u16_be(p, v);
  return (unsigned char*)p + 2;
}

static UVPP_INLINE unsigned char* uvpp_store_be32(void* p, uint32_t v) {
  uvpp_codec_store_u32_be(p, v);
  return (unsigned char*)p + 4;
}

#endif  // UVPP_DETAIL_ENDIAN_H_