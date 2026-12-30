// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Type-length-value: the message body format of `signaling::` (docs/PLAN-SIGNALING.md §3),
// usable on its own for any binary protocol whose fields are numbered.
//
//     tag(varint) len(varint) value(len bytes)
//
// Why TLV and not a struct dump or protobuf:
//
//   * Numbered fields mean a new field is a new tag, and an old decoder that does not
//     know the tag can copy it through untouched. That is the only forward compatibility
//     that actually holds: a whitelist decoder (fixed struct, fixed offsets) has to be
//     recompiled in lockstep with the sender, and a reflection/codegen pipeline buys the
//     same property at the cost of a build step - see §17.32's STUN attributes, which
//     survive for exactly this reason.
//   * Two varints per field: an integer field costs 3 bytes, not 12. A 64 KiB message
//     limit is a *protocol* limit (signaling §3), so overhead per field is not free.
//
// What this header deliberately does not do:
//
//   * No schema, no defaults beyond what the caller passes, no required-field checking.
//     Which tags are mandatory is a property of a *message type*, and only the message
//     layer (`signaling::Message`) knows those. A generic "required" flag here would be
//     decoration that nobody can enforce correctly.
//   * No compression, no encryption, no checksum: those are `filter::` stages, and they
//     belong on the wire, not in a field codec.
//   * No exceptions and no allocation on the decode path: `Reader`/`Map` return views into
//     the buffer they were handed. `Writer` appends to a caller-owned `std::string`, so a
//     hot loop can reuse one buffer for every message.
//
// Two strictness rules that exist for correctness, not for taste:
//
//   * **Canonical varints.** `0x80 0x00` and `0x00` both decode to 0. If both are accepted,
//     the same field has two encodings, "re-encode byte for byte" stops being a property
//     you can test, and duplicate-tag detection can be defeated. Overlong encodings are
//     rejected with `UV_EPROTO`.
//   * **Tag 0 is invalid.** Zero-filled memory and an unwritten tag then decode as an
//     error instead of as "field 0 with an empty value", which is what a truncated or
//     uninitialised buffer actually means.
//
// SPDX-License-Identifier: MIT
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace tlv {

/// Tags `0x00..0xFF` are reserved for the protocol that owns the format; `0x100` and up
/// are free for extensions. The split is a convention of the message layer (signaling §3);
/// this header only provides the predicate, so both sides agree on what "protocol tag" means.
inline constexpr std::uint32_t kProtocolTagMax = 0xFF;

struct Limits;
struct Field;
class Reader;
class Writer;
class Map;

struct UVPP_API Limits {
  /// One field's value. A length above this is not a big field but a desynchronised
  /// stream - the length bytes were never a length - so it fails with `UV_EMSGSIZE`.
  std::size_t max_field_bytes = 1u << 20;
  /// Fields per body. Bounds the duplicate scan in `Map::Parse` (it is linear in the
  /// field count, so an unbounded count would make a tiny packet quadratic).
  std::size_t max_fields = 1024;
  /// Total bytes a `Writer` may append. The frame layer has its own limit
  /// (`max_message_bytes`); this one stops a builder from growing past what the frame
  /// can carry *before* it has finished building.
  std::size_t max_bytes = 4u << 20;
};

/// One decoded field. Both views point into the buffer the `Reader` was constructed from,
/// so they stay valid exactly as long as that buffer does.
struct UVPP_API Field {
  std::uint32_t tag = 0;
  /// The value bytes, exactly `len` of them.
  std::string_view value;
  /// The whole field - tag + length + value - as it appeared on the wire. Re-appending
  /// this (`Writer::WriteRaw`) reproduces the original bytes, which is how an unknown
  /// field survives a decode/re-encode round trip.
  std::string_view raw;

  bool IsProtocolTag() const noexcept { return tag <= kProtocolTagMax; }
  [[deprecated("use IsProtocolTag")]] bool is_protocol_tag() const noexcept { return IsProtocolTag(); }
};

/// Iterates a body one field at a time, with a view of each field and no allocation.
///
///     tlv::Reader reader(body);
///     tlv::Field field;
///     while (true) {
///       auto more = reader.Next(&field);
///       if (!more) co_return Error(more.error());
///       if (!*more) break;                    // end of body
///       ...
///     }
///
/// Errors: `UV_EPROTO` for a malformed body (tag 0, overlong varint, truncated value,
/// trailing garbage is *not* an error - it is simply the next field), `UV_EMSGSIZE` for a
/// field over `max_field_bytes`, `UV_E2BIG` past `max_fields`.
class UVPP_API Reader {
 public:
  explicit Reader(std::string_view body, Limits limits = Limits{});

  /// True = |field| was filled, false = end of body. The body is consumed strictly left to
  /// right; on error the reader is left where it stopped and `Next` should not be retried.
  Result<bool> Next(Field* field);

  std::size_t remaining() const noexcept { return body_.size() - pos_; }
  std::size_t fields() const noexcept { return fields_; }

 private:
  std::string_view body_;
  std::size_t pos_ = 0;
  Limits limits_;
  std::size_t fields_ = 0;
};

/// Builds a body into a caller-owned string.
///
/// Failure is sticky: after the first error every further call is a no-op and `ok()` stays
/// false, because a half-written body is worse than no body. A call that fails appends
/// nothing at all (the size is computed before any byte is appended), so the output string
/// is always either "the fields that succeeded" or untouched.
class UVPP_API Writer {
 public:
  explicit Writer(std::string* out, Limits limits = Limits{});

  bool ok() const noexcept { return error_ == 0; }
  int error() const noexcept { return error_; }
  /// Bytes appended by this writer so far.
  std::size_t size() const noexcept { return size_; }

  /// `tag` must be non-zero. `value` is copied verbatim.
  void WriteBytes(std::uint32_t tag, std::string_view value);
  /// Same as `WriteBytes`: a string field is a byte field that happens to be UTF-8.
  void WriteString(std::uint32_t tag, std::string_view text) { WriteBytes(tag, text); }
  /// Encodes |value| as a varint into the value bytes (3 bytes total for a small number).
  void WriteUint(std::uint32_t tag, std::uint64_t value);
  /// Appends an already-encoded field verbatim - the passthrough path (`Field::raw` from a
  /// body this code did not fully understand). The bytes are validated as exactly one
  /// field, so this cannot be used to smuggle malformed data into an outgoing message.
  void WriteRaw(std::string_view raw);

 private:
  void Fail(int code) noexcept;

  std::string* out_;
  Limits limits_;
  std::size_t size_ = 0;
  int error_ = 0;
};

/// A whole body, parsed once: ordered fields plus tag lookup.
///
/// Every `Field` in the map is a view into the buffer handed to `Parse`, so **that buffer
/// must outlive the map**. This is the one lifetime rule in the header, and it is not
/// optional:
///
///     auto bad  = tlv::Map::Parse(tlv::EncodeSomething());   // dangling: the temporary dies
///     const std::string body = tlv::EncodeSomething();       // correct: body outlives `map`
///     auto good = tlv::Map::Parse(body);
///
/// A parser that copies would have to allocate per message on the hot path, and the copy
/// would then be a second owner of data the caller usually already keeps alive (a frame
/// buffer, a receive buffer). Views keep decode allocation-free; the price is this rule.
class UVPP_API Map {
 public:
  /// `allow_repeated` exists because some protocols legitimately repeat a tag (a list of
  /// addresses). The default is strict: a duplicate tag is almost always a bug on the
  /// encode side, and finding it in a unit test is much cheaper than finding it in a
  /// forwarding loop.
  static Result<Map> Parse(std::string_view body, Limits limits = Limits{},
                           bool allow_repeated = false);

  const std::vector<Field>& fields() const noexcept { return fields_; }
  std::size_t size() const noexcept { return fields_.size(); }

  const Field* Find(std::uint32_t tag) const noexcept;
  bool Has(std::uint32_t tag) const noexcept { return Find(tag) != nullptr; }

  /// The value bytes of |tag|; `UV_ENOENT` when the tag is absent.
  Result<std::string_view> GetBytes(std::uint32_t tag) const;
  /// The varint in |tag|'s value; `UV_ENOENT` absent, `UV_EPROTO` when the value is not
  /// exactly one varint (fixed-width integers need their own accessor at the message layer,
  /// not a lenient decode here).
  Result<std::uint64_t> GetUint(std::uint32_t tag) const;
  /// |fallback| when |tag| is absent; malformed values still fail.
  std::uint64_t GetUint(std::uint32_t tag, std::uint64_t fallback) const;

 private:
  std::vector<Field> fields_;
};

/// Copies every field of |from| whose tag is not listed in |known| into |to|, verbatim.
///
/// This is the whole point of the format: a handler that understands ten of twelve tags
/// re-encodes the message for a forwarder or an audit sink without losing the two it does
/// not know. |to| must already contain the fields the handler wants to write.
void UVPP_API CopyUnknown(const Map& from, const std::vector<std::uint32_t>& known,
                          Writer* to);

}  // namespace tlv
}  // namespace uvpp
