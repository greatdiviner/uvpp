// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_wire.h>

#include "detail/kcp_bytes_internal.h"

#include <cstring>

namespace uvpp {

void EncodeKcpWireHeader(const KcpWireHeader& header, std::uint8_t* out29) noexcept {
  detail::StoreLe64(out29 + 0, header.conv);
  out29[8] = header.ctrl;
  out29[9] = header.cmd;
  out29[10] = header.frg;
  util::codec::store_u16_le(out29 + 11, header.wnd);
  util::codec::store_u32_le(out29 + 13, header.ts);
  util::codec::store_u32_le(out29 + 17, header.sn);
  util::codec::store_u32_le(out29 + 21, header.una);
  util::codec::store_u32_le(out29 + 25, header.len);
}

bool DecodeKcpWireHeader(std::span<const std::uint8_t> in, KcpWireHeader* out) noexcept {
  if (out == nullptr || in.size() < kKcpWireHeaderSize) return false;
  const std::uint8_t* p = in.data();
  out->conv = detail::LoadLe64(p + 0);
  out->ctrl = p[8];
  out->cmd = p[9];
  out->frg = p[10];
  out->wnd = util::codec::load_u16_le(p + 11);
  out->ts = util::codec::load_u32_le(p + 13);
  out->sn = util::codec::load_u32_le(p + 17);
  out->una = util::codec::load_u32_le(p + 21);
  out->len = util::codec::load_u32_le(p + 25);
  return true;
}

bool IsKcpControlFrame(std::span<const std::uint8_t> in) noexcept {
  return in.size() >= kKcpControlHeaderSize &&
         std::memcmp(in.data(), kKcpControlMagic, sizeof(kKcpControlMagic)) == 0;
}

}  // namespace uvpp
