// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// C-compatible load/store primitives shared by the C++ codec layer and
// vendored C sources (third_party/kcp/ikcp.c).  Only <stdint.h> / <string.h>
// are required, so C translation units can include this header directly.

#ifndef UVPP_CORE_DETAIL_CODEC_PRIMITIVE_C_H_
#define UVPP_CORE_DETAIL_CODEC_PRIMITIVE_C_H_

#include <stdint.h>
#include <string.h>

static inline uint16_t uvpp_codec_load_u16_le(const void* p) {
  unsigned char b[2];
  uint16_t v;
  memcpy(b, p, sizeof(b));
  v = (uint16_t)b[0];
  v |= (uint16_t)((uint16_t)b[1] << 8);
  return v;
}

static inline uint32_t uvpp_codec_load_u32_le(const void* p) {
  unsigned char b[4];
  uint32_t v;
  memcpy(b, p, sizeof(b));
  v = (uint32_t)b[0];
  v |= (uint32_t)b[1] << 8;
  v |= (uint32_t)b[2] << 16;
  v |= (uint32_t)b[3] << 24;
  return v;
}

static inline uint64_t uvpp_codec_load_u64_le(const void* p) {
  unsigned char b[8];
  uint64_t v = 0;
  int i;
  memcpy(b, p, sizeof(b));
  for (i = 7; i >= 0; --i) v = (v << 8) | (uint64_t)b[i];
  return v;
}

static inline uint16_t uvpp_codec_load_u16_be(const void* p) {
  unsigned char b[2];
  uint16_t v;
  memcpy(b, p, sizeof(b));
  v = (uint16_t)((uint16_t)b[0] << 8);
  v |= (uint16_t)b[1];
  return v;
}

static inline uint32_t uvpp_codec_load_u32_be(const void* p) {
  unsigned char b[4];
  uint32_t v;
  memcpy(b, p, sizeof(b));
  v = (uint32_t)b[0] << 24;
  v |= (uint32_t)b[1] << 16;
  v |= (uint32_t)b[2] << 8;
  v |= (uint32_t)b[3];
  return v;
}

static inline uint64_t uvpp_codec_load_u64_be(const void* p) {
  unsigned char b[8];
  uint64_t v = 0;
  int i;
  memcpy(b, p, sizeof(b));
  for (i = 0; i < 8; ++i) v = (v << 8) | (uint64_t)b[i];
  return v;
}

static inline unsigned char* uvpp_codec_store_u16_le(void* p, uint16_t v) {
  unsigned char* b = (unsigned char*)p;
  b[0] = (unsigned char)(v & 0xffu);
  b[1] = (unsigned char)((v >> 8) & 0xffu);
  return b;
}

static inline unsigned char* uvpp_codec_store_u32_le(void* p, uint32_t v) {
  unsigned char* b = (unsigned char*)p;
  b[0] = (unsigned char)(v & 0xffu);
  b[1] = (unsigned char)((v >> 8) & 0xffu);
  b[2] = (unsigned char)((v >> 16) & 0xffu);
  b[3] = (unsigned char)((v >> 24) & 0xffu);
  return b;
}

static inline unsigned char* uvpp_codec_store_u64_le(void* p, uint64_t v) {
  unsigned char* b = (unsigned char*)p;
  int i;
  for (i = 0; i < 8; ++i) {
    b[i] = (unsigned char)(v & 0xffu);
    v >>= 8;
  }
  return b;
}

static inline unsigned char* uvpp_codec_store_u16_be(void* p, uint16_t v) {
  unsigned char* b = (unsigned char*)p;
  b[0] = (unsigned char)((v >> 8) & 0xffu);
  b[1] = (unsigned char)(v & 0xffu);
  return b;
}

static inline unsigned char* uvpp_codec_store_u32_be(void* p, uint32_t v) {
  unsigned char* b = (unsigned char*)p;
  b[0] = (unsigned char)((v >> 24) & 0xffu);
  b[1] = (unsigned char)((v >> 16) & 0xffu);
  b[2] = (unsigned char)((v >> 8) & 0xffu);
  b[3] = (unsigned char)(v & 0xffu);
  return b;
}

static inline unsigned char* uvpp_codec_store_u64_be(void* p, uint64_t v) {
  unsigned char* b = (unsigned char*)p;
  int i;
  for (i = 7; i >= 0; --i) {
    b[i] = (unsigned char)(v & 0xffu);
    v >>= 8;
  }
  return b;
}

#endif  // UVPP_CORE_DETAIL_CODEC_PRIMITIVE_C_H_