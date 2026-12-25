// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp_migration.h>

#include <uvpp/core/detail/endian.h>
#include <uvpp/core/error.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace uvpp {
namespace {

constexpr std::uint8_t kEnvelopeMagic[4] = {0x55, 0x56, 0x4B, 0x45};  // "UVKE"
constexpr std::uint8_t kEnvelopeVersion = 1;
constexpr std::size_t kKcpMinDatagram = 29;
constexpr std::uint32_t kMinReplayWindow = 64;
constexpr std::uint32_t kMaxReplayWindow = 65536;

std::uint32_t LoadLe32(const std::uint8_t* p) { return uvpp_load_le32(p); }
void StoreLe32(std::uint8_t* p, std::uint32_t value) { uvpp_store_le32(p, value); }
std::uint64_t LoadLe64(const std::uint8_t* p) { return uvpp_load_le64(p); }
void StoreLe64(std::uint8_t* p, std::uint64_t value) { uvpp_store_le64(p, value); }
void AppendLe32(std::string* out, std::uint32_t value) {
  std::uint8_t bytes[4];
  StoreLe32(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}
void AppendLe64(std::string* out, std::uint64_t value) {
  std::uint8_t bytes[8];
  StoreLe64(bytes, value);
  out->append(reinterpret_cast<const char*>(bytes), sizeof(bytes));
}
void AppendLe16(std::string* out, std::uint16_t value) {
  out->push_back(static_cast<char>(value & 0xFF));
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
}


}  // namespace

// ---------------------------------------------------------------------------
// KcpSequenceWindow
// ---------------------------------------------------------------------------

KcpSequenceWindow::KcpSequenceWindow(std::uint32_t window) noexcept {
  window_ = std::clamp(window, kMinReplayWindow, kMaxReplayWindow);
  bits_.assign((window_ + 63) / 64, 0);
}

bool KcpSequenceWindow::Bit(std::uint32_t age) const noexcept {
  if (age >= window_) return false;
  return ((bits_[age / 64] >> (age % 64)) & 1ull) != 0;
}

void KcpSequenceWindow::SetBit(std::uint32_t age) noexcept {
  if (age >= window_) return;
  bits_[age / 64] |= (1ull << (age % 64));
}

void KcpSequenceWindow::ShiftLeft(std::uint32_t delta) noexcept {
  if (delta >= window_) {
    std::fill(bits_.begin(), bits_.end(), 0);
    return;
  }
  if (delta == 0) return;
  const std::size_t word_shift = delta / 64;
  const std::uint32_t bit_shift = delta % 64;
  for (std::size_t dst = bits_.size(); dst > 0; --dst) {
    const std::size_t i = dst - 1;
    std::uint64_t value = 0;
    if (i >= word_shift) {
      value = bits_[i - word_shift] << bit_shift;
      if (bit_shift != 0 && i > word_shift) {
        value |= bits_[i - word_shift - 1] >> (64 - bit_shift);
      }
    }
    bits_[i] = value;
  }
  // Clear bits beyond the configured window (last word may have spare bits).
  const std::uint32_t rem = window_ % 64;
  if (rem != 0) bits_.back() &= ((1ull << rem) - 1ull);
}

KcpSequenceWindow::Status KcpSequenceWindow::Check(std::uint32_t sn) const noexcept {
  if (!initialized_) return Status::kFresh;
  // Unsigned subtraction cast to int32 gives the modular signed distance, so a
  // sequence wrap (0xFFFFFFFE -> 3) is a forward delta of 5, not a giant age.
  const std::int32_t diff = static_cast<std::int32_t>(sn - max_sn_);
  if (diff > 0) {
    const std::uint32_t delta = static_cast<std::uint32_t>(diff);
    if (delta >= window_) return Status::kTooFar;
    return Status::kFresh;
  }
  const std::uint64_t age = static_cast<std::uint64_t>(-static_cast<std::int64_t>(diff));
  if (age >= window_) return Status::kTooOld;
  return Bit(static_cast<std::uint32_t>(age)) ? Status::kDuplicate : Status::kFresh;
}

void KcpSequenceWindow::Observe(std::uint32_t sn) noexcept {
  if (!initialized_) {
    initialized_ = true;
    max_sn_ = sn;
    std::fill(bits_.begin(), bits_.end(), 0);
    SetBit(0);
    return;
  }
  const std::int32_t diff = static_cast<std::int32_t>(sn - max_sn_);
  if (diff > 0) {
    const std::uint32_t delta = static_cast<std::uint32_t>(diff);
    if (delta >= window_) {
      std::fill(bits_.begin(), bits_.end(), 0);
      max_sn_ = sn;
      SetBit(0);
      return;
    }
    ShiftLeft(delta);
    max_sn_ = sn;
    SetBit(0);
    return;
  }
  const std::uint64_t age = static_cast<std::uint64_t>(-static_cast<std::int64_t>(diff));
  if (age < window_) SetBit(static_cast<std::uint32_t>(age));
}

bool KcpSequenceWindow::CommitFresh(std::uint32_t sn) noexcept {
  if (Check(sn) != Status::kFresh) return false;
  Observe(sn);
  return true;
}

// ---------------------------------------------------------------------------
// KcpMigrationState
// ---------------------------------------------------------------------------

Result<std::shared_ptr<KcpMigrationState>> KcpMigrationState::Create(
    KcpMigrationContext context, KcpMigrationOptions options,
    std::shared_ptr<KcpAuthProvider> provider) {
  if (context.conv == 0 || !context.primary_remote.valid()) return Error(UV_EINVAL);
  if (options.payload_auth) {
    if (provider == nullptr) return Error(UV_EINVAL);
    if (context.session_token.empty()) return Error(UV_EACCES);
  }
  std::string key;
  if (options.payload_auth) {
    auto derived = provider->DeriveKey(context.session_token);
    if (!derived) return Error(derived.error());
    key = std::move(*derived);
    if (key.empty()) return Error(UV_EACCES);
  }
  return std::shared_ptr<KcpMigrationState>(new KcpMigrationState(
      std::move(context), options, std::move(provider), std::move(key)));
}

KcpMigrationState::KcpMigrationState(KcpMigrationContext context,
                                     KcpMigrationOptions options,
                                     std::shared_ptr<KcpAuthProvider> provider,
                                     std::string key)
    : context_(std::move(context)),
      options_(options),
      provider_(std::move(provider)),
      session_key_(std::move(key)),
      conv_(context_.conv),
      peer_id_(std::move(context_.peer_id)),
      session_tag_(context_.session_tag),
      primary_remote_(context_.primary_remote),
      rx_window_(options_.replay_window) {}

std::string KcpMigrationState::BuildAad(std::uint8_t flags) const {
  std::string aad;
  const char prefix[] = "uvpp-kcp-aad-v1";
  aad.append(prefix, sizeof(prefix) - 1);
  aad.push_back(static_cast<char>(kEnvelopeVersion));
  aad.push_back(static_cast<char>(flags));
  AppendLe64(&aad, conv_);
  if (options_.peer_id_as_aad) {
    const std::size_t size = std::min<std::size_t>(peer_id_.size(), 4096);
    AppendLe16(&aad, static_cast<std::uint16_t>(size));
    aad.append(peer_id_.data(), size);
  }
  return aad;
}

bool KcpMigrationState::ParseKcpHeader(std::span<const std::uint8_t> payload,
                                       std::uint32_t* sn) const noexcept {
  if (payload.size() < kKcpMinDatagram) return false;
  if (LoadLe64(payload.data()) != conv_) return false;
  // v2 29-byte header: conv64(0..7) ctrl(8) cmd(9) frg(10) wnd(11..12)
  // ts(13..16) sn(17..20) una(21..24) len(25..28).
  if (sn != nullptr) *sn = LoadLe32(payload.data() + 17);
  return true;
}

Result<std::string> KcpMigrationState::EncodeOutgoing(
    std::span<const std::uint8_t> kcp_datagram) {
  if (!ParseKcpHeader(kcp_datagram, nullptr)) {
    ++stats_.malformed;
    return Error(UV_EPROTO);
  }
  if (options_.payload_auth) {
    if (provider_ == nullptr || session_key_.empty()) {
      ++stats_.encrypt_failed;
      return Error(UV_EACCES);
    }
    const std::string aad = BuildAad(0);
    auto sealed = provider_->Seal(kcp_datagram, session_key_, aad);
    if (!sealed) {
      ++stats_.encrypt_failed;
      return Error(sealed.error());
    }
    std::string out(kKcpEncryptedHeaderSize + sealed->size(), '\0');
    auto* bytes = reinterpret_cast<std::uint8_t*>(out.data());
    StoreLe64(bytes, conv_);
    std::memcpy(bytes + 8, kEnvelopeMagic, sizeof(kEnvelopeMagic));
    bytes[12] = kEnvelopeVersion;
    bytes[13] = 0;  // flags
    bytes[14] = 0;
    bytes[15] = 0;
    if (!sealed->empty()) {
      std::memcpy(bytes + kKcpEncryptedHeaderSize, sealed->data(), sealed->size());
    }
    return out;
  }

  if (options_.kcp_plain_auto_migrate) {
    std::string out(kKcpPlainTagHeaderSize + kcp_datagram.size(), '\0');
    auto* bytes = reinterpret_cast<std::uint8_t*>(out.data());
    StoreLe64(bytes, conv_);
    StoreLe32(bytes + 8, session_tag_);
    std::memcpy(bytes + kKcpPlainTagHeaderSize, kcp_datagram.data(), kcp_datagram.size());
    return out;
  }

  return std::string(reinterpret_cast<const char*>(kcp_datagram.data()), kcp_datagram.size());
}

KcpIncomingPacket KcpMigrationState::HandleIncoming(
    std::span<const std::uint8_t> datagram, const Endpoint& from, std::uint64_t now_ms) {
  KcpIncomingPacket result;
  if (datagram.size() < 8) {
    ++stats_.malformed;
    result.status = UV_EPROTO;
    return result;
  }
  if (LoadLe64(datagram.data()) != conv_) {
    ++stats_.malformed;
    result.status = UV_EPROTO;
    return result;
  }

  const bool from_new_remote = !(from == primary_remote_);
  bool secure = false;
  bool tagged = false;
  std::span<const std::uint8_t> kcp_payload;

  const bool looks_envelope =
      datagram.size() >= kKcpEncryptedHeaderSize &&
      std::memcmp(datagram.data() + 8, kEnvelopeMagic, sizeof(kEnvelopeMagic)) == 0;

  if (looks_envelope) {
    if (!options_.payload_auth || provider_ == nullptr || session_key_.empty()) {
      ++stats_.auth_failed;
      result.status = UV_EACCES;
      return result;
    }
    const std::uint8_t version = datagram[12];
    const std::uint8_t flags = datagram[13];
    const std::uint8_t reserved0 = datagram[14];
    const std::uint8_t reserved1 = datagram[15];
    if (version != kEnvelopeVersion || flags != 0 || reserved0 != 0 || reserved1 != 0) {
      ++stats_.malformed;
      result.status = UV_EPROTO;
      return result;
    }
    const std::string aad = BuildAad(flags);
    auto sealed = datagram.subspan(kKcpEncryptedHeaderSize);
    auto opened = provider_->Open(sealed, session_key_, aad);
    if (!opened) {
      ++stats_.auth_failed;
      result.status = opened.error();
      return result;
    }
    if (opened->size() < kKcpMinDatagram) {
      ++stats_.malformed;
      result.status = UV_EPROTO;
      return result;
    }
    result.kcp_payload = std::move(*opened);
    kcp_payload = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(result.kcp_payload.data()),
        result.kcp_payload.size());
    secure = true;
  } else if (options_.kcp_plain_auto_migrate) {
    const bool looks_tagged =
        datagram.size() >= kKcpPlainTagHeaderSize + kKcpMinDatagram &&
        LoadLe32(datagram.data() + 8) == session_tag_ &&
        LoadLe64(datagram.data() + 12) == conv_;
    if (!looks_tagged) {
      // In plaintext auto-migration mode every business datagram must start
      // with the negotiated 4-byte Tag. Missing/mismatching tag is a drop.
      ++stats_.migrate_invalid_tag;
      result.status = 0;
      return result;
    }
    kcp_payload = datagram.subspan(kKcpPlainTagHeaderSize);
    tagged = true;
  } else {
    // Legacy raw KCP path. From a new address it is plaintext and cannot
    // migrate; from the primary address it remains compatible.
    if (from_new_remote) {
      ++stats_.migrate_refused_plain;
      result.status = 0;
      return result;
    }
    kcp_payload = datagram;
  }

  std::uint32_t sn = 0;
  if (!ParseKcpHeader(kcp_payload, &sn)) {
    ++stats_.malformed;
    result.status = UV_EPROTO;
    return result;
  }

  if (from_new_remote) {
    const auto fresh = rx_window_.Check(sn);
    if (fresh == KcpSequenceWindow::Status::kTooOld ||
        fresh == KcpSequenceWindow::Status::kTooFar) {
      ++stats_.window_rejected;
      result.status = 0;
      return result;
    }
    if (fresh == KcpSequenceWindow::Status::kDuplicate) {
      ++stats_.replay_rejected;
      result.status = 0;
      return result;
    }
    const std::uint64_t min_interval =
        options_.migrate_min_interval.count() > 0
            ? static_cast<std::uint64_t>(options_.migrate_min_interval.count())
            : 0;
    if (has_migrated_) {
      if (now_ms < migrate_last_time_ ||
          (min_interval != 0 && now_ms - migrate_last_time_ < min_interval)) {
        ++stats_.rate_limited;
        result.status = 0;
        return result;
      }
    }
    if (!rx_window_.CommitFresh(sn)) {
      ++stats_.window_rejected;
      result.status = 0;
      return result;
    }
    primary_remote_ = from;
    migrate_last_time_ = now_ms;
    has_migrated_ = true;
    result.migrated = true;
    if (secure) {
      ++stats_.migrate_secure;
    } else if (tagged) {
      ++stats_.migrate_tag;
    }
  } else {
    // Duplicates from the primary are expected KCP retransmits; feed them to
    // ikcp so it can answer ACKs. The window still tracks them for future
    // migration decisions.
    rx_window_.Observe(sn);
  }

  if (secure) {
    ++stats_.secure_packets;
  } else if (tagged) {
    ++stats_.tag_packets;
  } else {
    ++stats_.plain_packets;
  }

  result.deliver = true;
  result.secure = secure;
  result.tagged = tagged;
  result.sn = sn;
  if (secure || tagged) {
    result.kcp_payload = std::string(
        reinterpret_cast<const char*>(kcp_payload.data()), kcp_payload.size());
  } else {
    result.kcp_payload = std::string(
        reinterpret_cast<const char*>(kcp_payload.data()), kcp_payload.size());
  }
  result.status = 0;
  return result;
}

}  // namespace uvpp
