// uvpp - 跨节点 push 帧传输与接收实现（PLAN-SIGNALING §14 L9 第十七片）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/push_node_link.h>

#include <cstring>
#include <utility>

namespace uvpp {
namespace signaling {

namespace {

constexpr char kMagic[4] = {'U', 'V', 'P', 'N'};
constexpr std::uint8_t kBatchVersion = 1;
constexpr std::size_t kBatchHeaderBytes = 11;  // 4 魔数 + 1 版本 + 2 保留 + 4 条数

void PutU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFFu));
  out.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void PutU32(std::string& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<char>((value >> shift) & 0xFFu));
  }
}

std::uint16_t ReadU16(const char* bytes) {
  return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[0])) |
         static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[1]) << 8);
}

std::uint32_t ReadU32(const char* bytes) {
  std::uint32_t value = 0;
  for (int index = 3; index >= 0; --index) {
    value = (value << 8) | static_cast<unsigned char>(bytes[index]);
  }
  return value;
}

}  // namespace

std::string PushInboxChannel(std::string_view node_id) {
  return std::string(kPushInboxChannelPrefix) + std::string(node_id);
}

Result<std::string> EncodePushNodeBatch(const std::vector<wire::PushDeliver>& batch) {
  if (batch.size() > kPushNodeMaxBatchDeliveries) {
    return Error(UV_E2BIG);
  }
  std::string out;
  out.reserve(kBatchHeaderBytes + batch.size() * 64);
  out.append(kMagic, sizeof(kMagic));
  out.push_back(static_cast<char>(kBatchVersion));
  PutU16(out, 0);  // 保留：留给"整批走 protobuf 还是 wire"这类标志
  PutU32(out, static_cast<std::uint32_t>(batch.size()));
  for (const auto& deliver : batch) {
    auto encoded = wire::EncodePushDeliver(deliver);
    if (!encoded) {
      return Error(encoded.error());
    }
    if (encoded->size() > 0xFFFFFFFFull) {
      return Error(UV_E2BIG);
    }
    PutU32(out, static_cast<std::uint32_t>(encoded->size()));
    out.append(encoded.value());
  }
  return out;
}

Result<std::vector<wire::PushDeliver>> DecodePushNodeBatch(std::string_view bytes) {
  if (bytes.size() < kBatchHeaderBytes) {
    return Error(UV_EPROTO);
  }
  if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) {
    return Error(UV_EPROTO);
  }
  if (static_cast<std::uint8_t>(bytes[4]) != kBatchVersion) {
    return Error(UV_EPROTO);
  }
  // 头部布局：魔数 4 + 版本 1 + 保留 2 → 条数从第 7 字节开始。
  const std::uint32_t count = ReadU32(bytes.data() + 7);
  if (count > kPushNodeMaxBatchDeliveries) {
    return Error(UV_EPROTO);
  }

  std::vector<wire::PushDeliver> batch;
  batch.reserve(count);
  std::size_t offset = kBatchHeaderBytes;
  for (std::uint32_t index = 0; index < count; ++index) {
    if (bytes.size() - offset < 4) {
      return Error(UV_EPROTO);
    }
    const std::uint32_t length = ReadU32(bytes.data() + offset);
    offset += 4;
    if (bytes.size() - offset < length) {
      return Error(UV_EPROTO);
    }
    auto decoded = wire::DecodePushDeliver(bytes.substr(offset, length));
    if (!decoded) {
      return Error(UV_EPROTO);
    }
    batch.push_back(std::move(decoded.value()));
    offset += length;
  }
  if (offset != bytes.size()) {
    return Error(UV_EPROTO);  // 一帧一消息：多出来的字节说明发送方编码错了
  }
  return batch;
}

// ---------------------------------------------------------------------------
// ClusterBusPushTransport
// ---------------------------------------------------------------------------

ClusterBusPushTransport::ClusterBusPushTransport(std::shared_ptr<ClusterBus> bus,
                                                 ClusterBusPushOptions options)
    : bus_(std::move(bus)), options_(std::move(options)) {
  if (options_.max_batch_bytes == 0) options_.max_batch_bytes = kPushNodeMaxBatchBytes;
  if (options_.max_batch_deliveries == 0) {
    options_.max_batch_deliveries = kPushNodeMaxBatchDeliveries;
  }
}

Result<std::shared_ptr<ClusterBusPushTransport>> ClusterBusPushTransport::Create(
    std::shared_ptr<ClusterBus> bus, ClusterBusPushOptions options) {
  if (!bus) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<ClusterBusPushTransport>(
      new ClusterBusPushTransport(std::move(bus), std::move(options)));
}

bool ClusterBusPushTransport::Connected(std::string_view node_id) const {
  if (node_id.empty()) return false;
  if (!options_.presence) return true;
  return options_.presence(node_id);
}

Task<Result<void>> ClusterBusPushTransport::Send(std::string_view node_id,
                                                 const std::vector<wire::PushDeliver>& batch) {
  if (node_id.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (batch.empty()) {
    co_return Result<void>{};  // 空批次是成功的空操作，别往总线上灌空帧
  }
  if (batch.size() > options_.max_batch_deliveries) {
    ++stats_.oversize_batches;
    co_return Error(UV_EMSGSIZE);
  }
  auto encoded = EncodePushNodeBatch(batch);
  if (!encoded) {
    ++stats_.encode_failures;
    co_return Error(encoded.error());
  }
  if (encoded->size() > options_.max_batch_bytes) {
    ++stats_.oversize_batches;
    co_return Error(UV_EMSGSIZE);
  }
  auto published = co_await bus_->Publish(PushInboxChannel(node_id), encoded.value());
  if (!published) {
    ++stats_.publish_failures;
    co_return Error(published.error());
  }
  ++stats_.sent_batches;
  stats_.sent_frames += batch.size();
  stats_.sent_bytes += encoded->size();
  co_return Result<void>{};
}

// ---------------------------------------------------------------------------
// PushNodeInbox
// ---------------------------------------------------------------------------

PushNodeInbox::PushNodeInbox(std::shared_ptr<ClusterBus> bus, std::string node_id,
                             LocalPushDispatcher* dispatcher)
    : bus_(std::move(bus)), node_id_(std::move(node_id)), dispatcher_(dispatcher) {}

Result<std::shared_ptr<PushNodeInbox>> PushNodeInbox::Create(std::shared_ptr<ClusterBus> bus,
                                                             std::string node_id,
                                                             LocalPushDispatcher* dispatcher) {
  if (!bus || node_id.empty() || dispatcher == nullptr) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<PushNodeInbox>(
      new PushNodeInbox(std::move(bus), std::move(node_id), dispatcher));
}

void PushNodeInbox::Start() {
  if (attached_) return;
  auto self = shared_from_this();
  bus_->Subscribe(PushInboxChannel(node_id_),
                  [self](std::string_view payload) -> Task<void> {
                    co_await OnPayload(self, payload);
                  });
  attached_ = true;
}

void PushNodeInbox::Stop() {
  if (!attached_) return;
  bus_->Unsubscribe(PushInboxChannel(node_id_));
  attached_ = false;
}

Task<void> PushNodeInbox::OnPayload(std::shared_ptr<PushNodeInbox> self, std::string_view payload) {
  ++self->stats_.batches;
  auto decoded = DecodePushNodeBatch(payload);
  if (!decoded) {
    // 坏帧只计数：总线上的垃圾字节不该把订阅搞挂，重连只会丢更多合法帧。
    ++self->stats_.malformed;
    co_return;
  }
  self->stats_.frames += decoded->size();
  if (decoded->empty()) {
    co_return;
  }
  auto delivered = self->dispatcher_->DeliverBatch(decoded.value());
  if (!delivered) {
    ++self->stats_.dispatch_failures;
    co_return;
  }
  self->stats_.delivered += delivered->accepted;
  self->stats_.dropped += delivered->dropped_new + delivered->dropped_oldest;
  self->stats_.offline += delivered->not_online;
  self->stats_.rejected += delivered->rejected + delivered->malformed;
  co_return;
}

}  // namespace signaling
}  // namespace uvpp
