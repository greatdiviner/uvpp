// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_RESOURCE_CODEC_H_
#define UVPP_PCDN_RESOURCE_RESOURCE_CODEC_H_

/// @file resource_codec.h
/// @brief 资源面 TLV 字段编解码：`Tag u16_be | Length u32_be | Value`（§3.2）。
///
/// 与 `uvpp::tlv` 的差别只有字节布局（定长 vs varint），所以这里不重造一套编解码内核：
/// 定长读写全部走 `uvpp::util::codec`，本文件只负责分帧、边界和重复 Tag 规则。
///
/// 三条硬规则：
///
/// 1. **未知 Tag 跳过**：`Next()` 只吐 `(tag, value)`，不认识的 Tag 由调用方 `continue`，
///    这样新字段对老解码器是可透过的。
/// 2. **关键字段重复 = 协议错误**：`RequireFirst(tag)` 第二次见到同一 Tag 返回 `UV_EPROTO`。
///    没有这条，攻击者可以发两个 `BlockId` 让不同层各取一个。
/// 3. **Length 先验后读**：每个字段在读取前检查 `len <= remaining`，越界即 `UV_EPROTO`，
///    不存在"先取指针再判越界"的窗口。
///
/// @code
/// resource::TlvWriter body;
/// body.u32(0x0002, block_id).str(0x0001, file_id).digest(0x0003, hash);
/// auto bytes = body.take();               // payload
///
/// resource::TlvReader reader(bytes);
/// while (auto more = reader.Next()) {
///   if (!*more) break;
///   switch (reader.tag()) {
///     case 0x0002: block_id = reader.AsU32().value(); break;
///     default: break;                      // 未知 Tag：跳过
///   }
/// }
/// @endcode

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/util/codec.h>

namespace uvpp {
namespace pcdn {
namespace resource {

struct UVPP_API TlvLimits {
  /// 单字段 value 上限。超过即 `UV_EMSGSIZE`：长度字段已不可信。
  std::size_t max_field_bytes = 1u << 20;
  /// 字段数上限。重复检测是线性扫描，无上限会被小包打成平方复杂度。
  std::size_t max_fields = 1024;
  /// 嵌套 TLV 的**逻辑**深度上限。本层不递归解码，深度由调用方按层数自己把关；
  /// 这里只提供一个常量给上层做统一预算。
  std::size_t max_depth = 8;
  /// 写入总字节上限。
  std::size_t max_bytes = 4u << 20;
};

/// TLV 写入器：把字段追加到调用方缓冲。错误是 sticky 的，链式调用写完再查一次。
class UVPP_API TlvWriter {
 public:
  /// `out` 为空时使用内部缓冲（单条消息构包的最常见用法）；传入外部缓冲可复用分配。
  explicit TlvWriter(std::vector<std::uint8_t>* out = nullptr, TlvLimits limits = {}) noexcept
      : out_(out), limits_(limits) {}

  bool ok() const noexcept { return error_ == 0; }
  int error() const noexcept { return error_; }
  std::size_t size() const noexcept { return out_ != nullptr ? out_->size() : owned_.size(); }

  TlvWriter& u8(std::uint16_t tag, std::uint8_t v);
  TlvWriter& u16(std::uint16_t tag, std::uint16_t v);
  TlvWriter& u32(std::uint16_t tag, std::uint32_t v);
  TlvWriter& u64(std::uint16_t tag, std::uint64_t v);
  /// `u32` 长度前缀 + UTF-8 字节（§3.1 的 `string`）。
  TlvWriter& str(std::uint16_t tag, std::string_view text);
  /// 原始字节，不做转义、不加长度前缀以外的元数据。
  TlvWriter& bytes(std::uint16_t tag, std::span<const std::uint8_t> data);
  /// 定长 32 字节摘要；长度不符即 `UV_EINVAL`（写侧是编程错误，不是协议错误）。
  TlvWriter& digest(std::uint16_t tag, std::span<const std::uint8_t> sha256);
  /// 嵌套 TLV：把已编码的子体原样作为 value 写入。
  TlvWriter& record(std::uint16_t tag, std::span<const std::uint8_t> child);
  TlvWriter& record(std::uint16_t tag, const std::vector<std::uint8_t>& child) {
    return record(tag, std::span<const std::uint8_t>(child));
  }

  /// 取出编码结果（移动），之后 writer 不可再用。
  std::vector<std::uint8_t> take();

 private:
  TlvWriter& Put(std::uint16_t tag, std::span<const std::uint8_t> value);
  TlvWriter& Fail(int code) noexcept;
  std::vector<std::uint8_t>& Target() noexcept {
    return out_ != nullptr ? *out_ : owned_;
  }

  std::vector<std::uint8_t>* out_ = nullptr;
  std::vector<std::uint8_t> owned_;
  TlvLimits limits_{};
  int error_ = 0;
};

/// TLV 读取器：逐字段迭代，零分配、零拷贝。
class UVPP_API TlvReader {
 public:
  explicit TlvReader(std::span<const std::uint8_t> body, TlvLimits limits = {}) noexcept
      : body_(body), limits_(limits) {}

  /// 前进一个字段。`true` = 已填充 `tag()`/`value()`；`false` = 正常结束。
  ///
  /// 错误：`UV_EPROTO`（截断、长度越界）、`UV_EMSGSIZE`（单字段超大）、`UV_E2BIG`（字段过多）。
  Result<bool> Next();

  std::uint16_t tag() const noexcept { return tag_; }
  std::span<const std::uint8_t> value() const noexcept { return value_; }
  std::size_t fields() const noexcept { return fields_; }
  std::size_t remaining() const noexcept {
    return pos_ <= body_.size() ? body_.size() - pos_ : 0;
  }
  /// 整个 body 是否已被读完（含"读完后没有垃圾"）。
  bool done() const noexcept { return pos_ == body_.size(); }

  /// 当前字段的强类型读取；长度不符返回 `UV_EPROTO`（不是 `UV_EINVAL`：这是线上数据）。
  Result<std::uint8_t> AsU8() const;
  Result<std::uint16_t> AsU16() const;
  Result<std::uint32_t> AsU32() const;
  Result<std::uint64_t> AsU64() const;
  Result<std::string_view> AsString() const;
  Result<std::span<const std::uint8_t>> AsBytes() const { return value_; }
  Result<std::span<const std::uint8_t>> AsDigest() const;

  /// 关键字段的重复检测。同一 Tag 第二次调用返回 `UV_EPROTO`。
  Result<void> RequireFirst(std::uint16_t tag);

 private:
  std::span<const std::uint8_t> body_;
  TlvLimits limits_{};
  std::size_t pos_ = 0;
  std::size_t fields_ = 0;
  std::uint16_t tag_ = 0;
  std::span<const std::uint8_t> value_{};
  std::vector<std::uint16_t> seen_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_RESOURCE_CODEC_H_
