// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

// Explicit little-endian load/store for wire formats.
//
// Why this exists at all: the obvious ways to read a 32-bit field out of a byte
// buffer are `*(uint32_t*)p` (undefined behaviour on a misaligned pointer, and
// silently big-endian on some of the hosts uvpp targets) and hand-unrolled
// `p[0] | p[1] << 8 | ...` (correct, but it gets copy-pasted with a typo every
// time). `memcpy` into a byte array and shift is both well defined and, on every
// compiler we care about, one unaligned load followed by a `bswap` at worst.
//
// Deliberately C-compatible (`static inline`, no namespaces): the vendored KCP
// source is C and uses these through its own encode/decode helpers, so the wire
// codec has exactly one implementation to review.

#ifndef UVPP_DETAIL_ENDIAN_H_
#define UVPP_DETAIL_ENDIAN_H_

#include <stdint.h>
#include <string.h>

#if defined(_MSC_VER)
#define UVPP_INLINE __inline
#else
#define UVPP_INLINE inline
#endif

static UVPP_INLINE uint16_t uvpp_load_le16(const void* p) {
  unsigned char b[2];
  memcpy(b, p, 2);
  return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

static UVPP_INLINE uint32_t uvpp_load_le32(const void* p) {
  unsigned char b[4];
  memcpy(b, p, 4);
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static UVPP_INLINE uint64_t uvpp_load_le64(const void* p) {
  unsigned char b[8];
  memcpy(b, p, 8);
  return (uint64_t)uvpp_load_le32(b) | ((uint64_t)uvpp_load_le32(b + 4) << 32);
}

static UVPP_INLINE uint16_t uvpp_load_be16(const void* p) {
  unsigned char b[2];
  memcpy(b, p, 2);
  return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

static UVPP_INLINE uint32_t uvpp_load_be32(const void* p) {
  unsigned char b[4];
  memcpy(b, p, 4);
  return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

/// Stores |v| little-endian at |p|; returns the byte after the field, so calls
/// can be chained the way a header serializer reads.
static UVPP_INLINE unsigned char* uvpp_store_le16(void* p, uint16_t v) {
  unsigned char b[2];
  b[0] = (unsigned char)(v & 0xFF);
  b[1] = (unsigned char)((v >> 8) & 0xFF);
  memcpy(p, b, 2);
  return (unsigned char*)p + 2;
}

static UVPP_INLINE unsigned char* uvpp_store_le32(void* p, uint32_t v) {
  unsigned char b[4];
  b[0] = (unsigned char)(v & 0xFF);
  b[1] = (unsigned char)((v >> 8) & 0xFF);
  b[2] = (unsigned char)((v >> 16) & 0xFF);
  b[3] = (unsigned char)((v >> 24) & 0xFF);
  memcpy(p, b, 4);
  return (unsigned char*)p + 4;
}

static UVPP_INLINE unsigned char* uvpp_store_le64(void* p, uint64_t v) {
  uvpp_store_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
  return uvpp_store_le32((unsigned char*)p + 4, (uint32_t)(v >> 32));
}

static UVPP_INLINE unsigned char* uvpp_store_be16(void* p, uint16_t v) {
  unsigned char b[2];
  b[0] = (unsigned char)((v >> 8) & 0xFF);
  b[1] = (unsigned char)(v & 0xFF);
  memcpy(p, b, 2);
  return (unsigned char*)p + 2;
}

static UVPP_INLINE unsigned char* uvpp_store_be32(void* p, uint32_t v) {
  unsigned char b[4];
  b[0] = (unsigned char)((v >> 24) & 0xFF);
  b[1] = (unsigned char)((v >> 16) & 0xFF);
  b[2] = (unsigned char)((v >> 8) & 0xFF);
  b[3] = (unsigned char)(v & 0xFF);
  memcpy(p, b, 4);
  return (unsigned char*)p + 4;
}

#endif  // UVPP_DETAIL_ENDIAN_H_
