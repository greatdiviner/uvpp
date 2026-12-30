// uvpp - P2P data transport abstraction, adaptive mode switch and QUIC/KCP/TCP
// callback adapters (v4.09).  SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_transport.h>

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION

#include <uvpp/platform/random.h>

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
#include <uvpp/transport/dialer.h>
#include <uvpp/transport/tls.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>
#include <limits>

namespace uvpp {
namespace p2p {
namespace {
void EmitTransportEvent(const EventCallback& callback, ObservedEventType type,
                        bool success, std::uint32_t value = 0, std::uint32_t target = 0) {
  if (!callback) return;
  ObservedEvent event;
  event.type = type;
  event.success = success;
  event.value = value;
  event.target = target;
  EmitP2pEvent(callback, event);
}


std::uint8_t ModeBit(DataMode mode) noexcept { return P2pDataModeBit(mode); }

constexpr const char kModeSwitchMagic[4] = {'U', 'V', 'M', 'S'};

void PutU16(std::string* out, std::uint16_t v) {
  out->push_back(static_cast<char>(v & 0xFF));
  out->push_back(static_cast<char>((v >> 8) & 0xFF));
}
void PutU32(std::string* out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void PutU64(std::string* out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) out->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
std::uint16_t GetU16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}
std::uint32_t GetU32(const std::uint8_t* p) {
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
  return v;
}
std::uint64_t GetU64(const std::uint8_t* p) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
  return v;
}

bool IsSwitchableMode(DataMode mode) noexcept {
  return mode == DataMode::kQuicCipher || mode == DataMode::kKcpCipher ||
         mode == DataMode::kKcpCipherFec;
}

bool ModeAllowedByMask(DataMode mode, std::uint8_t common_modes) noexcept {
  const auto bit = ModeBit(mode);
  return bit != 0 && (common_modes & bit) != 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// Link quality and adaptive controller
// ---------------------------------------------------------------------------

P2pLinkQuality ClassifyP2pLinkQuality(const LinkMetrics& metrics) noexcept {
  const double loss = std::isfinite(metrics.loss_percent) ? metrics.loss_percent : 100.0;
  const double jitter = std::isfinite(metrics.jitter_ms) ? metrics.jitter_ms : 100000.0;
  if (loss >= kP2pSevereLossPercent) return P2pLinkQuality::kSevere;
  if (loss >= kP2pWeakLossPercent || jitter >= kP2pWeakJitterMs) return P2pLinkQuality::kWeak;
  if (loss >= kP2pGoodLossPercent || jitter >= kP2pGoodJitterMs) return P2pLinkQuality::kMild;
  return P2pLinkQuality::kGood;
}

DataMode ChooseP2pAdaptiveInitialMode(std::uint8_t common_modes,
                                         const LinkMetrics& initial_metrics,
                                         const AdaptiveSwitchPolicy& policy) noexcept {
  const bool severe = initial_metrics.loss_percent >= policy.severe_loss_percent;
  if (severe && ModeAllowedByMask(DataMode::kKcpCipherFec, common_modes)) {
    return DataMode::kKcpCipherFec;
  }
  if (ModeAllowedByMask(DataMode::kQuicCipher, common_modes)) {
    return DataMode::kQuicCipher;
  }
  if (ModeAllowedByMask(DataMode::kKcpCipher, common_modes)) {
    return DataMode::kKcpCipher;
  }
  if (ModeAllowedByMask(DataMode::kKcpCipherFec, common_modes)) {
    return DataMode::kKcpCipherFec;
  }
  return DataMode::kNone;
}

AdaptiveModeController::AdaptiveModeController(DataMode initial_mode,
                                                     std::uint8_t common_modes,
                                                     std::uint64_t now_ms,
                                                     AdaptiveSwitchPolicy policy) noexcept
    : current_(initial_mode),
      common_modes_(common_modes),
      policy_(policy),
      mode_since_ms_(now_ms) {
  if (!ModeAllowed(current_, common_modes_)) {
    current_ = ChooseP2pAdaptiveInitialMode(common_modes_, LinkMetrics{}, policy_);
  }
}

bool AdaptiveModeController::ModeAllowed(DataMode mode, std::uint8_t common_modes) noexcept {
  return ModeAllowedByMask(mode, common_modes);
}

ModeSwitchDecision AdaptiveModeController::OnMetrics(const LinkMetrics& metrics,
                                                           std::uint64_t now_ms) noexcept {
  return Evaluate(metrics, now_ms);
}

ModeSwitchDecision AdaptiveModeController::Evaluate(const LinkMetrics& metrics,
                                                          std::uint64_t now_ms) noexcept {
  const auto quality = ClassifyP2pLinkQuality(metrics);
  const bool good = quality == P2pLinkQuality::kGood;
  if (good) {
    if (!good_active_) {
      good_active_ = true;
      good_since_ms_ = now_ms;
    }
  } else {
    good_active_ = false;
    good_since_ms_ = 0;
  }
  const bool below_fec_downgrade = metrics.loss_percent < policy_.fec_downgrade_loss_percent;
  if (below_fec_downgrade) {
    if (!fec_downgrade_active_) {
      fec_downgrade_active_ = true;
      fec_downgrade_since_ms_ = now_ms;
    }
  } else {
    fec_downgrade_active_ = false;
    fec_downgrade_since_ms_ = 0;
  }
  const std::uint64_t good_stable_ms =
      good_active_ && now_ms >= good_since_ms_ ? now_ms - good_since_ms_ : 0;
  const std::uint64_t fec_below_stable_ms =
      fec_downgrade_active_ && now_ms >= fec_downgrade_since_ms_
          ? now_ms - fec_downgrade_since_ms_
          : 0;
  const std::uint64_t dwell_ms = now_ms >= mode_since_ms_ ? now_ms - mode_since_ms_ : 0;

  ModeSwitchDecision d;
  d.current_mode = current_;
  d.target_mode = current_;
  d.quality = quality;
  d.stable_ms = 0;

  auto capability_skipped = [&](DataMode wanted) {
    if (wanted != DataMode::kNone && !ModeAllowed(wanted, common_modes_)) {
      d.reason = SwitchReason::kCapabilitySkipped;
      d.target_mode = current_;
      return true;
    }
    return false;
  };

  auto request = [&](DataMode target, SwitchReason reason, std::uint64_t stable) {
    if (capability_skipped(target)) return;
    d.target_mode = target;
    d.stable_ms = stable;
    if (target == current_) return;
    if (dwell_ms < policy_.min_dwell_ms) {
      d.reason = SwitchReason::kMinDwell;
      d.should_switch = false;
      return;
    }
    d.should_switch = true;
    d.reason = reason;
  };

  switch (current_) {
    case DataMode::kQuicCipher:
      if (quality == P2pLinkQuality::kSevere) {
        if (ModeAllowed(DataMode::kKcpCipherFec, common_modes_)) {
          request(DataMode::kKcpCipherFec, SwitchReason::kLinkSevere, 0);
        } else if (ModeAllowed(DataMode::kKcpCipher, common_modes_)) {
          request(DataMode::kKcpCipher, SwitchReason::kLinkSevere, 0);
        } else {
          d.reason = SwitchReason::kCapabilitySkipped;
        }
      } else if (quality == P2pLinkQuality::kWeak) {
        if (ModeAllowed(DataMode::kKcpCipher, common_modes_)) {
          request(DataMode::kKcpCipher, SwitchReason::kLinkWeak, 0);
        } else {
          d.reason = SwitchReason::kCapabilitySkipped;
        }
      } else {
        d.reason = quality == P2pLinkQuality::kGood ? SwitchReason::kLinkGood
                                                    : SwitchReason::kLinkMild;
      }
      break;

    case DataMode::kKcpCipher:
      if (quality == P2pLinkQuality::kSevere) {
        if (ModeAllowed(DataMode::kKcpCipherFec, common_modes_)) {
          request(DataMode::kKcpCipherFec, SwitchReason::kLinkSevere, 0);
        } else {
          d.reason = SwitchReason::kCapabilitySkipped;
        }
      } else if (quality == P2pLinkQuality::kGood) {
        if (good_stable_ms >= policy_.quic_return_stable_ms) {
          if (ModeAllowed(DataMode::kQuicCipher, common_modes_)) {
            request(DataMode::kQuicCipher, SwitchReason::kQuicHysteresis, good_stable_ms);
          } else {
            d.reason = SwitchReason::kCapabilitySkipped;
            d.stable_ms = good_stable_ms;
          }
        } else {
          d.reason = SwitchReason::kLinkGood;
          d.stable_ms = good_stable_ms;
        }
      } else {
        d.reason = quality == P2pLinkQuality::kMild ? SwitchReason::kLinkMild
                                                    : SwitchReason::kLinkWeak;
      }
      break;

    case DataMode::kKcpCipherFec:
      if (quality == P2pLinkQuality::kSevere) {
        d.reason = SwitchReason::kLinkSevere;
      } else if (fec_below_stable_ms >= policy_.fec_downgrade_stable_ms &&
                 ModeAllowed(DataMode::kKcpCipher, common_modes_)) {
        request(DataMode::kKcpCipher, SwitchReason::kFecHysteresis, fec_below_stable_ms);
      } else if (fec_below_stable_ms >= policy_.fec_downgrade_stable_ms &&
                 !ModeAllowed(DataMode::kKcpCipher, common_modes_) &&
                 ModeAllowed(DataMode::kQuicCipher, common_modes_) &&
                 good_stable_ms >= policy_.quic_return_stable_ms) {
        request(DataMode::kQuicCipher, SwitchReason::kQuicHysteresis, good_stable_ms);
      } else {
        d.reason = SwitchReason::kFecHysteresis;
        d.stable_ms = fec_below_stable_ms;
      }
      break;

    case DataMode::kNone:
    case DataMode::kTcpDirect:
      d.reason = SwitchReason::kCapabilitySkipped;
      break;
  }
  return d;
}

void AdaptiveModeController::ApplyMode(DataMode mode, std::uint64_t now_ms) noexcept {
  current_ = mode;
  mode_since_ms_ = now_ms;
  good_active_ = false;
  good_since_ms_ = 0;
  fec_downgrade_active_ = false;
  fec_downgrade_since_ms_ = 0;
}

void AdaptiveModeController::RollbackMode(DataMode mode, std::uint64_t now_ms) noexcept {
  ApplyMode(mode, now_ms);
}

// ---------------------------------------------------------------------------
// mode_switch payload codec
// ---------------------------------------------------------------------------

Result<std::string> EncodeP2pModeSwitchPayload(const ModeSwitchMessage& message) {
  if (message.version != 1) return Error(UV_ENOTSUP);
  if (message.kind != ModeSwitchKind::kRequest && message.kind != ModeSwitchKind::kAck) {
    return Error(UV_EINVAL);
  }
  if (!IsSwitchableMode(message.target_mode)) return Error(UV_EINVAL);
  if (message.epoch == 0) return Error(UV_EINVAL);
  std::string out;
  out.reserve(kP2pModeSwitchPayloadBytes);
  out.append(kModeSwitchMagic, sizeof(kModeSwitchMagic));
  out.push_back(static_cast<char>(message.version));
  out.push_back(static_cast<char>(message.kind));
  out.push_back(static_cast<char>(message.target_mode));
  out.push_back(static_cast<char>(message.accepted ? 1 : 0));
  PutU16(&out, message.reason);
  PutU32(&out, static_cast<std::uint32_t>(message.error_code));
  PutU64(&out, message.epoch);
  return out;
}

Result<ModeSwitchMessage> DecodeP2pModeSwitchPayload(std::span<const std::uint8_t> bytes) {
  if (bytes.size() != kP2pModeSwitchPayloadBytes) return Error(UV_EINVAL);
  if (std::memcmp(bytes.data(), kModeSwitchMagic, sizeof(kModeSwitchMagic)) != 0) {
    return Error(UV_EINVAL);
  }
  ModeSwitchMessage m;
  m.version = bytes[4];
  if (m.version != 1) return Error(UV_ENOTSUP);
  const auto kind = bytes[5];
  if (kind != static_cast<std::uint8_t>(ModeSwitchKind::kRequest) &&
      kind != static_cast<std::uint8_t>(ModeSwitchKind::kAck)) {
    return Error(UV_EINVAL);
  }
  m.kind = static_cast<ModeSwitchKind>(kind);
  m.target_mode = static_cast<DataMode>(bytes[6]);
  if (!IsSwitchableMode(m.target_mode)) return Error(UV_EINVAL);
  if (bytes[7] > 1) return Error(UV_EINVAL);
  m.accepted = bytes[7] == 1;
  m.reason = GetU16(bytes.data() + 8);
  m.error_code = static_cast<std::int32_t>(GetU32(bytes.data() + 10));
  m.epoch = GetU64(bytes.data() + 14);
  if (m.epoch == 0) return Error(UV_EINVAL);
  return m;
}

// ---------------------------------------------------------------------------
// ModeCoordinator
// ---------------------------------------------------------------------------

ModeCoordinator::ModeCoordinator(ModeCoordinatorRole role, DataMode initial_mode,
                                       std::uint8_t common_modes, std::uint64_t now_ms,
                                       AdaptiveSwitchPolicy policy) noexcept
    : role_(role),
      common_modes_(common_modes),
      active_mode_(initial_mode),
      last_switch_ms_(now_ms),
      controller_(initial_mode, common_modes, now_ms, policy) {
  if (!ModeAllowedByMask(active_mode_, common_modes_)) {
    active_mode_ = ChooseP2pAdaptiveInitialMode(common_modes_, LinkMetrics{}, policy);
  }
}

ModeSwitchDecision ModeCoordinator::Evaluate(const LinkMetrics& metrics,
                                                   std::uint64_t now_ms) noexcept {
  ModeSwitchDecision d;
  if (role_ != ModeCoordinatorRole::kOfferer || switch_pending()) {
    d.current_mode = active_mode_;
    d.target_mode = active_mode_;
    return d;
  }
  auto decision = controller_.OnMetrics(metrics, now_ms);
  if (decision.should_switch && !ModeAllowedByMask(decision.target_mode, common_modes_)) {
    decision.should_switch = false;
    decision.reason = SwitchReason::kCapabilitySkipped;
  }
  return decision;
}

Result<ModeSwitchMessage> ModeCoordinator::BeginSwitch(DataMode target_mode,
                                                             std::uint64_t now_ms,
                                                             std::uint16_t reason) {
  if (role_ != ModeCoordinatorRole::kOfferer) return Error(UV_EACCES);
  if (!IsSwitchableMode(target_mode) || target_mode == active_mode_) return Error(UV_EINVAL);
  if (!ModeAllowedByMask(target_mode, common_modes_)) return Error(UV_ENOTSUP);
  if (switch_pending()) return Error(UV_EBUSY);
  const auto min_dwell = controller_.policy().min_dwell_ms;
  if (now_ms < last_switch_ms_ || now_ms - last_switch_ms_ < min_dwell) return Error(UV_EAGAIN);
  ++epoch_;
  if (epoch_ == 0) ++epoch_;
  pending_mode_ = target_mode;
  pending_epoch_ = epoch_;
  ack_received_ = false;
  ModeSwitchMessage msg;
  msg.kind = ModeSwitchKind::kRequest;
  msg.target_mode = target_mode;
  msg.reason = reason;
  msg.epoch = pending_epoch_;
  EmitTransportEvent(observer_, ObservedEventType::kModeSwitchRequest, true,
                     static_cast<std::uint32_t>(target_mode), reason);
  return msg;
}

ModeSwitchMessage ModeCoordinator::HandleRequest(const ModeSwitchMessage& request,
                                                       std::uint64_t now_ms) noexcept {
  (void)now_ms;
  ModeSwitchMessage ack;
  ack.kind = ModeSwitchKind::kAck;
  ack.target_mode = request.target_mode;
  ack.epoch = request.epoch;
  ack.accepted = false;
  auto reject = [&](int code) {
    ack.error_code = code;
    ack.accepted = false;
    EmitTransportEvent(observer_, ObservedEventType::kModeSwitch, false,
                       static_cast<std::uint32_t>(request.target_mode), 0);
    return ack;
  };
  if (role_ != ModeCoordinatorRole::kAnswerer) return reject(UV_EACCES);
  if (request.version != 1) return reject(UV_ENOTSUP);
  if (request.kind != ModeSwitchKind::kRequest) return reject(UV_EINVAL);
  if (!IsSwitchableMode(request.target_mode)) return reject(UV_EINVAL);
  if (request.epoch == 0) return reject(UV_EINVAL);
  if (request.epoch < last_epoch_ ||
      (request.epoch == last_epoch_ && request.target_mode != pending_mode_ &&
       request.target_mode != active_mode_)) {
    return reject(UV_EBUSY);
  }
  if (!ModeAllowedByMask(request.target_mode, common_modes_)) return reject(UV_ENOTSUP);
  if (switch_pending()) {
    if (pending_epoch_ == request.epoch && pending_mode_ == request.target_mode) {
      ack.accepted = true;
      ack.error_code = 0;
      return ack;
    }
    return reject(UV_EBUSY);
  }
  if (request.target_mode == active_mode_) {
    ack.accepted = true;
    ack.error_code = 0;
    last_epoch_ = std::max(last_epoch_, request.epoch);
    return ack;
  }
  pending_mode_ = request.target_mode;
  pending_epoch_ = request.epoch;
  last_epoch_ = request.epoch;
  ack_received_ = true;
  ack.accepted = true;
  ack.error_code = 0;
  return ack;
}

Result<void> ModeCoordinator::HandleAck(const ModeSwitchMessage& ack,
                                           std::uint64_t now_ms) noexcept {
  (void)now_ms;
  if (role_ != ModeCoordinatorRole::kOfferer) return Error(UV_EACCES);
  if (ack.version != 1) return Error(UV_ENOTSUP);
  if (ack.kind != ModeSwitchKind::kAck) return Error(UV_EINVAL);
  if (!switch_pending()) return Error(UV_EBUSY);
  if (ack.epoch != pending_epoch_ || ack.target_mode != pending_mode_) return Error(UV_EBUSY);
  if (!ack.accepted) {
    const int code = ack.error_code != 0 ? ack.error_code : UV_EACCES;
    pending_mode_ = DataMode::kNone;
    pending_epoch_ = 0;
    ack_received_ = false;
    EmitTransportEvent(observer_, ObservedEventType::kModeSwitch, false,
                       static_cast<std::uint32_t>(ack.target_mode), 0);
    return Error(code);
  }
  ack_received_ = true;
  return Result<void>{};
}

Result<void> ModeCoordinator::ConfirmActive(std::uint64_t now_ms) noexcept {
  if (!switch_pending()) return Error(UV_EINVAL);
  if (role_ == ModeCoordinatorRole::kOfferer && !ack_received_) return Error(UV_EAGAIN);
  previous_mode_ = active_mode_;
  previous_available_ = true;
  active_mode_ = pending_mode_;
  pending_mode_ = DataMode::kNone;
  pending_epoch_ = 0;
  ack_received_ = false;
  last_switch_ms_ = now_ms;
  controller_.ApplyMode(active_mode_, now_ms);
  EmitTransportEvent(observer_, ObservedEventType::kModeSwitch, true,
                     static_cast<std::uint32_t>(active_mode_), 0);
  return Result<void>{};
}

void ModeCoordinator::Rollback(std::uint64_t now_ms) noexcept {
  bool did_rollback = false;
  if (switch_pending()) {
    pending_mode_ = DataMode::kNone;
    pending_epoch_ = 0;
    ack_received_ = false;
    did_rollback = true;
  }
  if (previous_available_) {
    active_mode_ = previous_mode_;
    previous_available_ = false;
    last_switch_ms_ = now_ms;
    controller_.RollbackMode(active_mode_, now_ms);
    did_rollback = true;
  }
  if (did_rollback) {
    ++rollback_count_;
    EmitTransportEvent(observer_, ObservedEventType::kModeSwitchRollback, false,
                       static_cast<std::uint32_t>(active_mode_), 0);
  }
}

// ---------------------------------------------------------------------------
// KCP data transport adapter
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP && \
    defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && \
    defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION

Result<std::shared_ptr<KcpDataTransport>> KcpDataTransport::Open(
    std::shared_ptr<KcpHub> hub, KcpDataOptions options) {
  if (!hub) return Error(UV_EINVAL);
  if (options.security != SecurityMode::kAead &&
      options.security != SecurityMode::kPlainTag) {
    return Error(UV_EACCES);
  }
  if (options.security == SecurityMode::kAead && !options.kcp.migration.payload_auth) {
    return Error(UV_EINVAL);
  }
  if (options.security == SecurityMode::kPlainTag &&
      (options.kcp.migration.payload_auth || !options.kcp.migration.kcp_plain_auto_migrate)) {
    return Error(UV_EINVAL);
  }
  auto opened = hub->Open(std::move(options.kcp));
  if (!opened) return Error(opened.error());
  return Wrap(std::move(hub), std::move(opened.value()), options.security,
              options.initial_metrics, std::move(options.observer));
}

Result<std::shared_ptr<KcpDataTransport>> KcpDataTransport::Wrap(
    std::shared_ptr<KcpHub> hub, std::shared_ptr<KcpTransport> transport,
    SecurityMode security, LinkMetrics initial_metrics, EventCallback observer) {
  if (!hub || !transport) return Error(UV_EINVAL);
  if (security != SecurityMode::kAead && security != SecurityMode::kPlainTag) {
    return Error(UV_EACCES);
  }
  return std::shared_ptr<KcpDataTransport>(
      new KcpDataTransport(std::move(hub), std::move(transport), security,
                              initial_metrics, std::move(observer)));
}

Loop* KcpDataTransport::loop() const noexcept { return kcp_->stream()->loop(); }

DataMode KcpDataTransport::mode() const noexcept {
  return kcp_->fec_enabled() ? DataMode::kKcpCipherFec : DataMode::kKcpCipher;
}

Endpoint KcpDataTransport::peer_endpoint() const { return kcp_->peer_endpoint(); }

std::shared_ptr<Stream> KcpDataTransport::stream() const { return kcp_->stream(); }

std::size_t KcpDataTransport::WriteQueueSize() const noexcept {
  return kcp_->WriteQueueSize();
}

DataTransportStats KcpDataTransport::stats() const {
  DataTransportStats s;
  s.link = metrics_;
  const auto ms = kcp_->migration_stats();
  const auto fs = kcp_->fec_stats();
  const std::uint64_t migrations = ms.migrate_secure + ms.migrate_tag;
  if (migrations >= migration_seen_) {
    s.migrations = migrations - migration_seen_;
  }
  migration_seen_ = migrations;
  s.rollbacks = rollback_seen_;
  s.auth_failures = ms.auth_failed + fs.auth_failed;
  return s;
}

void KcpDataTransport::SetLinkMetrics(const LinkMetrics& metrics) noexcept {
  metrics_ = metrics;
}

Task<Result<void>> KcpDataTransport::Migrate(const Endpoint& new_peer, CancelToken token) {
  (void)new_peer;
  (void)token;
  EmitTransportEvent(observer_, ObservedEventType::kMigrateResult, false,
                     static_cast<std::uint32_t>(mode()), 0);
  co_return Error(UV_ENOTSUP);
}

void KcpDataTransport::Abort() noexcept {
  if (kcp_ && kcp_->stream()) kcp_->stream()->Close();
}

#endif  // P2P_UDP && KCP && KCP_CONV_MIGRATION

// ---------------------------------------------------------------------------
// QUIC callback-driven data transport
// ---------------------------------------------------------------------------

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

namespace {

Result<std::string> RandomId(std::size_t bytes) {
  std::string out(bytes, '\0');
  if (bytes == 0) return out;
  const int rc = RandomBytes(out.data(), bytes);
  if (rc != 0) return Error(rc);
  return out;
}

}  // namespace

Result<std::shared_ptr<QuicDataTransport>> QuicDataTransport::Create(
    Loop* loop, std::shared_ptr<UdpMainSocket> socket, QuicTransportOptions options,
    std::shared_ptr<QuicBackend> backend) {
  if (!loop || !socket || !backend) return Error(UV_EINVAL);
  if (!options.peer.valid()) return Error(UV_EINVAL);
  if (options.security != SecurityMode::kTransportNative &&
      options.security != SecurityMode::kAead) {
    // Plain / PlainTag must never be auto-selected for QUIC.
    return Error(UV_EACCES);
  }
  if (options.ids.cid.empty()) {
    auto cid = RandomId(kP2pQuicCidBytes);
    if (!cid) return Error(cid.error());
    options.ids.cid = std::move(cid.value());
  } else if (options.ids.cid.size() > 20) {
    return Error(UV_EINVAL);
  }
  if (options.ids.scid.empty()) {
    auto scid = RandomId(kP2pQuicCidBytes);
    if (!scid) return Error(scid.error());
    options.ids.scid = std::move(scid.value());
  } else if (options.ids.scid.size() > 20) {
    return Error(UV_EINVAL);
  }
  if (options.ids.reset_token.empty()) {
    auto token = RandomId(kP2pQuicResetTokenBytes);
    if (!token) return Error(token.error());
    options.ids.reset_token = std::move(token.value());
  } else if (options.ids.reset_token.size() != kP2pQuicResetTokenBytes) {
    return Error(UV_EINVAL);
  }
  if (options.alpn.empty() || options.alpn.size() > 255) return Error(UV_EINVAL);

  auto observer = options.observer;
  auto self = std::shared_ptr<QuicDataTransport>(
      new QuicDataTransport(loop, std::move(socket), std::move(options), std::move(backend)));
  self->observer_ = std::move(observer);

  QuicBackendContext ctx;
  ctx.session_id = self->options_.session_id;
  ctx.peer = self->options_.peer;
  ctx.security = self->options_.security;
  ctx.alpn = self->options_.alpn;
  ctx.ids = self->options_.ids;
  ctx.max_datagram_bytes = kP2pQuicMaxDatagramBytes;
  ctx.send = [raw = self.get()](const Endpoint& to,
                                std::span<const std::uint8_t> datagram) {
    return raw->SendRaw(to, datagram);
  };
  auto attached = self->backend_->Attach(std::move(ctx));
  if (!attached) return Error(attached.error());

  std::weak_ptr<QuicDataTransport> weak = self;
  self->socket_->SetSink(
      UvnpMsgType::kQuicPayload,
      [weak](const Endpoint& from, std::span<const std::uint8_t> packet) {
        if (auto locked = weak.lock()) locked->OnDatagram(from, packet);
      });
  return self;
}

QuicDataTransport::~QuicDataTransport() {
  ClearSink();
  if (backend_) backend_->Close();
}

void QuicDataTransport::ClearSink() noexcept {
  if (socket_) socket_->SetSink(UvnpMsgType::kQuicPayload, UvnpDatagramSink{});
}

int QuicDataTransport::SendRaw(const Endpoint& to, std::span<const std::uint8_t> datagram) {
  if (closed_ || !socket_) return UV_ECANCELED;
  if (!to.valid()) return UV_EINVAL;
  if (datagram.empty()) return UV_EINVAL;
  const int rc = socket_->SendPrivate(to, UvnpMsgType::kQuicPayload, options_.session_id,
                                      options_.flags, datagram);
  if (rc == 0) {
    ++datagrams_sent_;
    bytes_sent_ += datagram.size();
  }
  return rc;
}

void QuicDataTransport::OnDatagram(const Endpoint& from,
                                      std::span<const std::uint8_t> packet) {
  if (closed_ || !backend_) return;
  if (packet.size() <= kUvnpDataHeaderBytes || !UvnpIsDataPrefix(packet) ||
      packet[1] != static_cast<std::uint8_t>(UvnpMsgType::kQuicPayload)) {
    return;
  }
  // No outer session id and no outer length: the datagram boundary is the
  // length, and the only authority on ownership is the QUIC connection id and
  // the TLS 1.3 keys - a datagram from the wrong peer, or one for another
  // connection, is rejected inside the backend.  Filtering here on the source
  // address would also break path migration, whose validation packets arrive
  // from the new endpoint before the migration completes.
  const auto body = packet.subspan(kUvnpDataHeaderBytes);
  ++datagrams_received_;
  bytes_received_ += body.size();
  (void)backend_->FeedDatagram(from, body);
}

Task<Result<void>> QuicDataTransport::Connect(CancelToken token) {
  if (closed_ || !backend_) co_return Error(UV_ECANCELED);
  if (connected_) co_return Result<void>{};
  auto connected = co_await backend_->Connect(options_.peer, token);
  if (!connected) co_return Error(connected.error());
  if (!backend_->stats().tls13_verified) {
    backend_->Rollback();
    backend_->Close();
    closed_ = true;
    ClearSink();
    co_return Error(UV_EPROTO);
  }
  const Endpoint actual = backend_->peer_endpoint();
  if (actual.valid()) options_.peer = actual;
  connected_ = true;
  co_return Result<void>{};
}

Endpoint QuicDataTransport::peer_endpoint() const {
  if (backend_) {
    const Endpoint p = backend_->peer_endpoint();
    if (p.valid()) return p;
  }
  return options_.peer;
}

std::shared_ptr<Stream> QuicDataTransport::stream() const {
  return backend_ ? backend_->stream() : nullptr;
}

std::size_t QuicDataTransport::WriteQueueSize() const noexcept {
  auto s = backend_ ? backend_->stream() : nullptr;
  return s ? s->WriteQueueSize() : 0;
}

DataTransportStats QuicDataTransport::stats() const {
  DataTransportStats s;
  s.link = metrics_;
  s.datagrams_sent = datagrams_sent_;
  s.datagrams_received = datagrams_received_;
  s.bytes_sent = bytes_sent_;
  s.bytes_received = bytes_received_;
  s.migrations = migrations_;
  s.rollbacks = rollbacks_;
  if (backend_) {
    const auto bs = backend_->stats();
    s.migrations = std::max(s.migrations, bs.migrations);
    s.rollbacks = std::max(s.rollbacks, bs.rollbacks);
    // The 2-byte data prefix carries no session identity, so the adapter has no
    // session mismatch to report; QUIC's own connection id and TLS keys decide,
    // and a rejected datagram never reaches this layer as anything but dropped.
    s.auth_failures = 0;
  }
  return s;
}

void QuicDataTransport::SetLinkMetrics(const LinkMetrics& metrics) noexcept {
  metrics_ = metrics;
}

Task<Result<void>> QuicDataTransport::Migrate(const Endpoint& new_peer, CancelToken token) {
  if (closed_ || !backend_) co_return Error(UV_ECANCELED);
  if (!connected_) co_return Error(UV_ENOTCONN);
  if (!new_peer.valid()) co_return Error(UV_EINVAL);
  if (new_peer == peer_endpoint()) co_return Result<void>{};
  auto res = co_await backend_->Migrate(new_peer, token);
  if (!res) {
    backend_->Rollback();
    ++rollbacks_;
    EmitTransportEvent(observer_, ObservedEventType::kMigrateResult, false,
                       static_cast<std::uint32_t>(DataMode::kQuicCipher), 1);
    co_return Error(res.error());
  }
  const Endpoint actual = backend_->peer_endpoint();
  options_.peer = actual.valid() ? actual : new_peer;
  ++migrations_;
  EmitTransportEvent(observer_, ObservedEventType::kMigrateResult, true,
                     static_cast<std::uint32_t>(DataMode::kQuicCipher), 0);
  co_return Result<void>{};
}

void QuicDataTransport::Abort() noexcept {
  if (closed_) return;
  closed_ = true;
  connected_ = false;
  ClearSink();
  if (backend_) backend_->Close();
}

#endif  // UVPP_HAS_P2P_UDP

// ---------------------------------------------------------------------------
// Optional direct public TCP/TLS fast path
// ---------------------------------------------------------------------------

Task<DirectTcpResult> TryP2pDirectTcp(const DirectTcpOptions& options,
                                         const Endpoint& peer, TcpDialFn dialer,
                                         CancelToken token) {
  DirectTcpResult result;
  if (!options.prefer_direct_public_tcp) {
    result.outcome = DirectTcpOutcome::kDisabled;
    co_return result;
  }
  if (options.reachability != Reachability::kDirectPublic) {
    result.outcome = DirectTcpOutcome::kNotEligible;
    result.error = UV_EHOSTUNREACH;
    co_return result;
  }
  if ((options.common_modes & kP2pModeBitTcpDirect) == 0) {
    result.outcome = DirectTcpOutcome::kNotEligible;
    result.error = UV_ENOTSUP;
    co_return result;
  }
  if (options.security != SecurityMode::kTransportNative &&
      options.security != SecurityMode::kAead) {
    result.outcome = DirectTcpOutcome::kNotEligible;
    result.error = UV_EACCES;
    co_return result;
  }
  if (!peer.valid() || !dialer) {
    result.outcome = DirectTcpOutcome::kFailed;
    result.error = UV_EINVAL;
    co_return result;
  }
  auto dialed = co_await dialer(peer, token);
  if (!dialed) {
    result.outcome = DirectTcpOutcome::kFailed;
    result.error = dialed.error();
    co_return result;
  }
  if (!dialed.value()) {
    result.outcome = DirectTcpOutcome::kFailed;
    result.error = UV_ECONNRESET;
    co_return result;
  }
  result.outcome = DirectTcpOutcome::kConnected;
  result.error = 0;
  result.stream = std::move(dialed.value());
  co_return result;
}

#if defined(UVPP_HAS_DNS) && UVPP_HAS_DNS && defined(UVPP_HAS_TLS) && UVPP_HAS_TLS
Task<Result<std::shared_ptr<Stream>>> DialP2pTlsTcp(std::shared_ptr<Dialer> dialer,
                                                    std::shared_ptr<TlsContext> tls,
                                                    Endpoint peer, CancelToken token) {
  if (!dialer || !tls || !peer.valid()) co_return Error(UV_EINVAL);
  auto dialed = co_await dialer->DialEndpoint(peer, token);
  if (!dialed) co_return Error(dialed.error());
  int err = 0;
  auto tls_stream = TlsStream::Create(dialed.value().stream, tls, &err);
  if (!tls_stream) co_return Error(err < 0 ? err : UV_ENOMEM);
  auto hs = co_await tls_stream->Handshake(token);
  if (!hs) co_return Error(hs.error());
  co_return std::static_pointer_cast<Stream>(tls_stream);
}
#endif

Result<std::shared_ptr<TcpDirectTransport>> TcpDirectTransport::Create(
    Endpoint peer, std::shared_ptr<Stream> stream, SecurityMode security) {
  if (!peer.valid() || !stream) return Error(UV_EINVAL);
  if (security != SecurityMode::kTransportNative &&
      security != SecurityMode::kAead) {
    return Error(UV_EACCES);
  }
  return std::shared_ptr<TcpDirectTransport>(
      new TcpDirectTransport(peer, std::move(stream), security));
}

Loop* TcpDirectTransport::loop() const noexcept { return stream_->loop(); }

std::size_t TcpDirectTransport::WriteQueueSize() const noexcept {
  return stream_->WriteQueueSize();
}

DataTransportStats TcpDirectTransport::stats() const {
  DataTransportStats s;
  s.link = metrics_;
  return s;
}

void TcpDirectTransport::SetLinkMetrics(const LinkMetrics& metrics) noexcept {
  metrics_ = metrics;
}

Task<Result<void>> TcpDirectTransport::Migrate(const Endpoint& new_peer, CancelToken token) {
  (void)new_peer;
  (void)token;
  co_return Error(UV_ENOTSUP);
}

void TcpDirectTransport::Abort() noexcept {
  if (stream_) stream_->Close();
}

}  // namespace p2p
}  // namespace uvpp

#endif  // UVPP_HAS_P2P_NEGOTIATION
