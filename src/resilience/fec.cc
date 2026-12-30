// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/fec.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <utility>

namespace uvpp {

namespace fec {

namespace {

// ---------------------------------------------------------------------------
// GF(256)
// ---------------------------------------------------------------------------
//
// x^8 + x^4 + x^3 + x^2 + 1 (0x11d), generator 2. Both tables are 512/256 bytes of
// constant data, so multiplication is two loads and an add - no dependency, no
// table that has to be built at startup, and no floating point anywhere near the
// codec.
struct Gf {
  std::array<std::uint8_t, 512> exp{};
  std::array<std::uint8_t, 256> log{};

  constexpr Gf() {
    int value = 1;
    for (int i = 0; i < 255; ++i) {
      exp[i] = static_cast<std::uint8_t>(value);
      log[value] = static_cast<std::uint8_t>(i);
      value <<= 1;
      if ((value & 0x100) != 0) value ^= 0x11d;
    }
    for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
  }

  std::uint8_t Mul(std::uint8_t a, std::uint8_t b) const {
    if (a == 0 || b == 0) return 0;
    return exp[static_cast<int>(log[a]) + static_cast<int>(log[b])];
  }

  std::uint8_t Inv(std::uint8_t a) const {
    // log[1] == 0, so 255 - 0 wraps to 255 == exp[0] == 1 through the doubled table.
    return exp[255 - static_cast<int>(log[a])];
  }
};

constexpr Gf kGf{};

// Systematic Cauchy construction: the identity rows are the sources, and repair
// row i is `C[i][j] = 1 / (x_i ^ y_j)` with `x_i = i + 1`, `y_j = r + 1 + j`.
// Every square submatrix of a Cauchy matrix is nonsingular, so *any* k of the k + r
// rows are independent - which is exactly the erasure-decoding property we need.
//
// The two value ranges must not intersect: x in [1, r], y in [r + 1, r + k], hence
// k + r <= 254 (the config limits are far below that).
std::uint8_t Coeff(Scheme scheme, int k, int r, int row, int column) {
  if (scheme == Scheme::kXor) {
    (void)k;
    (void)r;
    (void)row;
    (void)column;
    return 1;  // XOR of every source: one loss per block is recoverable
  }
  const auto x = static_cast<std::uint8_t>(row + 1);
  const auto y = static_cast<std::uint8_t>(r + 1 + column);
  return kGf.Inv(static_cast<std::uint8_t>(x ^ y));
}

/// Inverts an n x n matrix over GF(256) (row major). Returns false when singular,
/// which the MDS construction rules out - it is a guard against a corrupted
/// header, not an expected path.
bool Invert(int n, const std::vector<std::uint8_t>& matrix, std::vector<std::uint8_t>* inverse) {
  std::vector<std::uint8_t> a = matrix;
  std::vector<std::uint8_t> inv(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), 0);
  for (int i = 0; i < n; ++i) inv[static_cast<std::size_t>(i) * n + i] = 1;

  for (int column = 0; column < n; ++column) {
    int pivot = -1;
    for (int row = column; row < n; ++row) {
      if (a[static_cast<std::size_t>(row) * n + column] != 0) {
        pivot = row;
        break;
      }
    }
    if (pivot < 0) return false;

    if (pivot != column) {
      for (int c = 0; c < n; ++c) {
        std::swap(a[static_cast<std::size_t>(pivot) * n + c],
                  a[static_cast<std::size_t>(column) * n + c]);
        std::swap(inv[static_cast<std::size_t>(pivot) * n + c],
                  inv[static_cast<std::size_t>(column) * n + c]);
      }
    }

    const std::uint8_t pivot_value = a[static_cast<std::size_t>(column) * n + column];
    if (pivot_value != 1) {
      const std::uint8_t scale = kGf.Inv(pivot_value);
      for (int c = 0; c < n; ++c) {
        a[static_cast<std::size_t>(column) * n + c] =
            kGf.Mul(a[static_cast<std::size_t>(column) * n + c], scale);
        inv[static_cast<std::size_t>(column) * n + c] =
            kGf.Mul(inv[static_cast<std::size_t>(column) * n + c], scale);
      }
    }

    for (int row = 0; row < n; ++row) {
      if (row == column) continue;
      const std::uint8_t factor = a[static_cast<std::size_t>(row) * n + column];
      if (factor == 0) continue;
      for (int c = 0; c < n; ++c) {
        a[static_cast<std::size_t>(row) * n + c] ^= kGf.Mul(
            factor, a[static_cast<std::size_t>(column) * n + c]);
        inv[static_cast<std::size_t>(row) * n + c] ^= kGf.Mul(
            factor, inv[static_cast<std::size_t>(column) * n + c]);
      }
    }
  }

  *inverse = std::move(inv);
  return true;
}

// ---------------------------------------------------------------------------
// Wire format
// ---------------------------------------------------------------------------
//
//  0    magic 'U'
//  1    magic 'F'
//  2    version (1)
//  3    scheme
//  4    k
//  5    r
//  6    index (source i -> i, repair i -> k + i)
//  7    flags (0, reserved)
//  8    block id, u32 big endian
//  12   symbol size, u16 big endian (payload bytes per symbol, all equal)
//  14   payload length, u16 big endian (real bytes in this block, <= k * symbol size)
//
// 16 bytes, and every symbol is self-describing: k/r/scheme/symbol_size travel per
// symbol, which is what lets the sender change parameters mid-stream without the
// receiver ever having to be told out of band.
constexpr std::uint8_t kMagic0 = 'U';
constexpr std::uint8_t kMagic1 = 'F';
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeaderSize = 16;

struct Header {
  Scheme scheme = Scheme::kReedSolomon;
  int k = 0;
  int r = 0;
  int index = 0;
  std::uint32_t block = 0;
  std::uint16_t symbol_size = 0;
  std::uint16_t payload_length = 0;
};

void StoreU16(std::string* out, std::size_t offset, std::uint16_t value) {
  (*out)[offset] = static_cast<char>(value >> 8);
  (*out)[offset + 1] = static_cast<char>(value & 0xff);
}

void StoreU32(std::string* out, std::size_t offset, std::uint32_t value) {
  (*out)[offset] = static_cast<char>((value >> 24) & 0xff);
  (*out)[offset + 1] = static_cast<char>((value >> 16) & 0xff);
  (*out)[offset + 2] = static_cast<char>((value >> 8) & 0xff);
  (*out)[offset + 3] = static_cast<char>(value & 0xff);
}

std::uint16_t LoadU16(std::string_view in, std::size_t offset) {
  const auto hi = static_cast<std::uint8_t>(in[offset]);
  const auto lo = static_cast<std::uint8_t>(in[offset + 1]);
  return static_cast<std::uint16_t>((hi << 8) | lo);
}

std::uint32_t LoadU32(std::string_view in, std::size_t offset) {
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    value = (value << 8) | static_cast<std::uint8_t>(in[offset + i]);
  }
  return value;
}

std::string EncodeSymbol(const Header& header, std::string_view payload) {
  std::string symbol(kHeaderSize + header.symbol_size, '\0');
  symbol[0] = static_cast<char>(kMagic0);
  symbol[1] = static_cast<char>(kMagic1);
  symbol[2] = static_cast<char>(kVersion);
  symbol[3] = static_cast<char>(static_cast<std::uint8_t>(header.scheme));
  symbol[4] = static_cast<char>(header.k);
  symbol[5] = static_cast<char>(header.r);
  symbol[6] = static_cast<char>(header.index);
  symbol[7] = 0;
  StoreU32(&symbol, 8, header.block);
  StoreU16(&symbol, 12, header.symbol_size);
  StoreU16(&symbol, 14, header.payload_length);
  if (!payload.empty()) {
    std::memcpy(symbol.data() + kHeaderSize, payload.data(), payload.size());
  }
  return symbol;
}

bool ParseHeader(std::string_view symbol, Header* header, int* error) {
  const auto fail = [error](int code) {
    if (error != nullptr) *error = code;
    return false;
  };
  if (symbol.size() < kHeaderSize) return fail(UV_EINVAL);
  if (static_cast<std::uint8_t>(symbol[0]) != kMagic0 ||
      static_cast<std::uint8_t>(symbol[1]) != kMagic1) {
    return fail(UV_EPROTO);
  }
  if (static_cast<std::uint8_t>(symbol[2]) != kVersion) return fail(UV_EPROTO);

  const auto scheme = static_cast<std::uint8_t>(symbol[3]);
  if (scheme != static_cast<std::uint8_t>(Scheme::kXor) &&
      scheme != static_cast<std::uint8_t>(Scheme::kReedSolomon)) {
    return fail(UV_EPROTO);
  }
  header->scheme = static_cast<Scheme>(scheme);
  header->k = static_cast<std::uint8_t>(symbol[4]);
  header->r = static_cast<std::uint8_t>(symbol[5]);
  header->index = static_cast<std::uint8_t>(symbol[6]);
  header->block = LoadU32(symbol, 8);
  header->symbol_size = LoadU16(symbol, 12);
  header->payload_length = LoadU16(symbol, 14);

  if (header->k < 1 || header->k > 64) return fail(UV_EPROTO);
  if (header->r > 32) return fail(UV_EPROTO);
  if (header->scheme == Scheme::kXor && header->r > 1) return fail(UV_EPROTO);
  if (header->index >= header->k + header->r) return fail(UV_EPROTO);
  if (header->symbol_size == 0) return fail(UV_EPROTO);
  const auto capacity = static_cast<std::size_t>(header->k) * header->symbol_size;
  if (static_cast<std::size_t>(header->payload_length) > capacity) return fail(UV_EPROTO);
  if (symbol.size() != kHeaderSize + header->symbol_size) return fail(UV_EPROTO);
  return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// Introspection
// ---------------------------------------------------------------------------

std::size_t HeaderSize() noexcept { return kHeaderSize; }

std::size_t MaxSymbolSize(const Options& config) noexcept {
  return kHeaderSize + config.symbol_size;
}

int ValidateConfig(const Options& config, bool for_sender) {
  if (for_sender) {
    if (config.source_symbols < 1 || config.source_symbols > 64) return UV_EINVAL;
    if (config.repair_symbols < 0 || config.repair_symbols > 32) return UV_EINVAL;
    if (config.scheme == Scheme::kXor && config.repair_symbols > 1) return UV_EINVAL;
    if (config.scheme != Scheme::kXor && config.scheme != Scheme::kReedSolomon) {
      return UV_EINVAL;
    }
    if (config.symbol_size < 1) return UV_EINVAL;
    // The block payload length travels in a u16, and a block holds k symbols.
    if (static_cast<std::size_t>(config.source_symbols) * config.symbol_size > 65535) {
      return UV_EINVAL;
    }
    return 0;
  }

  if (config.max_symbol_size <= kHeaderSize) return UV_EINVAL;
  if (config.max_symbol_size > 16 * 1024 * 1024) return UV_EINVAL;
  if (config.max_buffered_blocks < 1) return UV_EINVAL;
  return 0;
}

// ---------------------------------------------------------------------------
// Sender
// ---------------------------------------------------------------------------

struct Sender::Impl {
  Options config;
  std::uint32_t block = 1;
  std::vector<std::string> sources;  // sized to config.source_symbols
  int source_count = 0;
  std::size_t block_bytes = 0;  // real payload bytes in the current block
  std::string pending;          // the partial symbol being filled
  Stats stats;

  void ResetBlock() {
    for (auto& source : sources) source.clear();
    source_count = 0;
    block_bytes = 0;
    ++block;
  }

  /// `real` is the payload byte count: a flushed block's last symbol is padded to
  /// `symbol_size`, and those padding bytes are not part of the stream.
  void Store(std::string data, std::size_t real) {
    block_bytes += real;
    stats.payload_bytes += real;
    ++stats.source_symbols;
    sources[static_cast<std::size_t>(source_count)] = std::move(data);
    ++source_count;
  }

  /// Emits the block: every source symbol, then the repairs. All symbols carry the
  /// same (final) payload length, which is why a block is only emitted once its
  /// length is known - see the latency note in `docs/DESIGN.md` §17.13.
  ///
  /// `k` is the *effective* source count: after a `Flush` a block may hold fewer
  /// than `config.source_symbols` symbols, and the header must say so, otherwise
  /// the receiver would wait for symbols that were never sent.
  void EmitBlock(int k, std::vector<std::string>* out) {
    const int r = config.repair_symbols;
    const auto payload_length = static_cast<std::uint16_t>(block_bytes);
    const auto symbol_size = static_cast<std::uint16_t>(config.symbol_size);

    for (int i = 0; i < k; ++i) {
      Header header;
      header.scheme = config.scheme;
      header.k = k;
      header.r = r;
      header.index = i;
      header.block = block;
      header.symbol_size = symbol_size;
      header.payload_length = payload_length;
      out->push_back(EncodeSymbol(header, sources[static_cast<std::size_t>(i)]));
    }

    for (int i = 0; i < r; ++i) {
      std::string repair(config.symbol_size, '\0');
      for (int j = 0; j < k; ++j) {
        const std::uint8_t factor = Coeff(config.scheme, k, r, i, j);
        if (factor == 0) continue;
        const std::string& source = sources[static_cast<std::size_t>(j)];
        if (factor == 1) {
          for (std::size_t c = 0; c < repair.size(); ++c) {
            repair[c] = static_cast<char>(static_cast<std::uint8_t>(repair[c]) ^
                                         static_cast<std::uint8_t>(source[c]));
          }
          continue;
        }
        for (std::size_t c = 0; c < repair.size(); ++c) {
          repair[c] = static_cast<char>(static_cast<std::uint8_t>(repair[c]) ^
                                       kGf.Mul(factor, static_cast<std::uint8_t>(source[c])));
        }
      }

      Header header;
      header.scheme = config.scheme;
      header.k = k;
      header.r = r;
      header.index = k + i;
      header.block = block;
      header.symbol_size = symbol_size;
      header.payload_length = payload_length;
      out->push_back(EncodeSymbol(header, repair));
      ++stats.repair_symbols;
    }

    ++stats.blocks;
    ResetBlock();
  }
};

Sender::Sender() : impl_(std::make_unique<Impl>()) {}
Sender::~Sender() = default;

std::shared_ptr<Sender> Sender::Create(const Options& config, int* error) {
  const int rc = ValidateConfig(config, true);
  if (rc != 0) {
    if (error != nullptr) *error = rc;
    return nullptr;
  }
  auto sender = std::shared_ptr<Sender>(new Sender());
  sender->impl_->config = config;
  sender->impl_->sources.resize(static_cast<std::size_t>(config.source_symbols));
  if (error != nullptr) *error = 0;
  return sender;
}

Result<std::vector<std::string>> Sender::Add(std::string_view payload) {
  std::vector<std::string> out;
  std::size_t offset = 0;
  while (offset < payload.size()) {
    const std::size_t room = impl_->config.symbol_size - impl_->pending.size();
    const std::size_t take = std::min(room, payload.size() - offset);
    impl_->pending.append(payload.data() + offset, take);
    offset += take;
    if (impl_->pending.size() == impl_->config.symbol_size) {
      impl_->Store(std::move(impl_->pending), impl_->config.symbol_size);
      impl_->pending.clear();
      if (impl_->source_count == impl_->config.source_symbols) {
        impl_->EmitBlock(impl_->config.source_symbols, &out);
      }
    }
  }
  return out;
}

Result<std::vector<std::string>> Sender::Flush() {
  std::vector<std::string> out;
  if (impl_->source_count == 0 && impl_->pending.empty()) return out;

  if (!impl_->pending.empty()) {
    const std::size_t real = impl_->pending.size();
    impl_->pending.resize(impl_->config.symbol_size, '\0');  // zero padded tail
    impl_->Store(std::move(impl_->pending), real);
    impl_->pending.clear();
  }
  impl_->EmitBlock(impl_->source_count, &out);
  return out;
}

int Sender::SetConfig(const Options& config) {
  const int rc = ValidateConfig(config, true);
  if (rc != 0) return rc;
  impl_->config = config;
  impl_->sources.assign(static_cast<std::size_t>(config.source_symbols), std::string());
  impl_->source_count = 0;
  impl_->pending.clear();
  impl_->block_bytes = 0;
  return 0;
}

Options Sender::config() const { return impl_->config; }

Stats Sender::stats() const { return impl_->stats; }

// ---------------------------------------------------------------------------
// Receiver
// ---------------------------------------------------------------------------

namespace {

struct BlockState {
  std::uint32_t id = 0;
  Scheme scheme = Scheme::kReedSolomon;
  int k = 0;
  int r = 0;
  std::uint16_t symbol_size = 0;
  std::uint16_t payload_length = 0;
  std::vector<std::string> symbols;  // size k + r; empty string == not received
  int present = 0;
  int present_sources = 0;
};

struct Ready {
  std::string bytes;
  bool recovered = false;
};

}  // namespace

struct Receiver::Impl {
  Options config;
  std::map<std::uint32_t, BlockState> blocks;
  std::map<std::uint32_t, Ready> ready;
  bool started = false;
  std::uint32_t next_block = 0;
  ReceiverStats stats;

  std::uint64_t pending_lost_blocks = 0;
  std::uint64_t pending_lost_symbols = 0;

  static std::string JoinSources(const BlockState& state) {
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(state.k) * state.symbol_size);
    for (int i = 0; i < state.k; ++i) {
      const std::string& symbol = state.symbols[static_cast<std::size_t>(i)];
      if (symbol.size() != state.symbol_size) return std::string();
      bytes.append(symbol);
    }
    bytes.resize(state.payload_length);
    return bytes;
  }

  /// Erasure decoding: the rows of the symbols we actually hold, inverted. With all
  /// k sources present this degenerates to concatenation, so the matrix path only
  /// runs when repair symbols earned their keep.
  static bool Solve(const BlockState& state, std::string* bytes) {
    const int k = state.k;
    std::vector<int> chosen;
    chosen.reserve(static_cast<std::size_t>(k));
    for (int i = 0; i < k + state.r && static_cast<int>(chosen.size()) < k; ++i) {
      if (!state.symbols[static_cast<std::size_t>(i)].empty()) chosen.push_back(i);
    }
    if (static_cast<int>(chosen.size()) < k) return false;

    std::vector<std::uint8_t> matrix(static_cast<std::size_t>(k) * k, 0);
    for (int row = 0; row < k; ++row) {
      const int index = chosen[static_cast<std::size_t>(row)];
      if (index < k) {
        matrix[static_cast<std::size_t>(row) * k + index] = 1;
      } else {
        for (int column = 0; column < k; ++column) {
          matrix[static_cast<std::size_t>(row) * k + column] =
              Coeff(state.scheme, k, state.r, index - k, column);
        }
      }
    }

    std::vector<std::uint8_t> inverse;
    if (!Invert(k, matrix, &inverse)) return false;

    std::vector<std::string> sources(static_cast<std::size_t>(k),
                                     std::string(state.symbol_size, '\0'));
    for (int source = 0; source < k; ++source) {
      std::string& target = sources[static_cast<std::size_t>(source)];
      for (int row = 0; row < k; ++row) {
        const std::uint8_t factor = inverse[static_cast<std::size_t>(source) * k + row];
        if (factor == 0) continue;
        const std::string& data = state.symbols[static_cast<std::size_t>(
            chosen[static_cast<std::size_t>(row)])];
        if (factor == 1) {
          for (std::size_t c = 0; c < target.size(); ++c) {
            target[c] = static_cast<char>(static_cast<std::uint8_t>(target[c]) ^
                                         static_cast<std::uint8_t>(data[c]));
          }
          continue;
        }
        for (std::size_t c = 0; c < target.size(); ++c) {
          target[c] = static_cast<char>(static_cast<std::uint8_t>(target[c]) ^
                                       kGf.Mul(factor, static_cast<std::uint8_t>(data[c])));
        }
      }
    }

    bytes->clear();
    bytes->reserve(static_cast<std::size_t>(k) * state.symbol_size);
    for (const std::string& source : sources) bytes->append(source);
    bytes->resize(state.payload_length);
    return true;
  }

  bool TryDecode(BlockState& state) {
    std::string bytes;
    bool recovered = false;
    if (state.present_sources == state.k) {
      bytes = JoinSources(state);
      if (bytes.size() != state.payload_length) return false;
    } else if (state.present >= state.k) {
      if (!Solve(state, &bytes)) return false;
      recovered = true;
    } else {
      return false;
    }

    if (recovered) ++stats.blocks_recovered;
    stats.blocks_delivered += 1;
    stats.bytes_delivered += bytes.size();
    ready[state.id] = Ready{std::move(bytes), recovered};
    return true;
  }

  Output Take() {
    Output out;
    out.first_block = next_block;
    out.lost_blocks = pending_lost_blocks;
    out.lost_symbols = pending_lost_symbols;
    pending_lost_blocks = 0;
    pending_lost_symbols = 0;

    auto it = ready.find(next_block);
    if (it == ready.end()) return out;

    out.first_block = next_block;
    out.bytes = std::move(it->second.bytes);
    out.recovered = it->second.recovered;
    ready.erase(it);
    ++next_block;

    // Keep the byte stream contiguous and the call cheap: everything that is
    // already buffered behind the first block goes out in the same Output.
    while (!ready.empty() && ready.begin()->first == next_block) {
      auto next = ready.begin();
      out.bytes.append(next->second.bytes);
      out.recovered = out.recovered || next->second.recovered;
      ready.erase(next);
      ++next_block;
    }
    return out;
  }

  /// A hole that will not fill: give up on everything before `block`.
  void JumpTo(std::uint32_t block) {
    if (!started) return;
    if (block <= next_block) return;
    for (auto it = blocks.begin(); it != blocks.end();) {
      if (it->first < block) {
        pending_lost_symbols += static_cast<std::uint64_t>(it->second.present);
        stats.symbols_dropped += static_cast<std::uint64_t>(it->second.present);
        it = blocks.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = ready.begin(); it != ready.end();) {
      if (it->first < block) {
        it = ready.erase(it);
      } else {
        ++it;
      }
    }
    pending_lost_blocks += block - next_block;
    stats.blocks_lost += block - next_block;
    next_block = block;
  }
};

Receiver::Receiver() : impl_(std::make_unique<Impl>()) {}
Receiver::~Receiver() = default;

std::shared_ptr<Receiver> Receiver::Create(const Options& config, int* error) {
  const int rc = ValidateConfig(config, false);
  if (rc != 0) {
    if (error != nullptr) *error = rc;
    return nullptr;
  }
  auto receiver = std::shared_ptr<Receiver>(new Receiver());
  receiver->impl_->config = config;
  if (error != nullptr) *error = 0;
  return receiver;
}

Result<Receiver::Output> Receiver::Put(std::string_view symbol) {
  Header header;
  int error = 0;
  if (!ParseHeader(symbol, &header, &error)) return Error(error);
  if (symbol.size() > impl_->config.max_symbol_size) return Error(UV_EMSGSIZE);

  ++impl_->stats.symbols_received;

  if (!impl_->started) {
    impl_->started = true;
    impl_->next_block = header.block;
  }
  if (header.block < impl_->next_block) {
    ++impl_->stats.symbols_dropped;  // late: the stream already moved past it
    return impl_->Take();
  }

  auto it = impl_->blocks.find(header.block);
  if (it == impl_->blocks.end()) {
    // Both maps hold out-of-order blocks (undecodable ones and decoded ones that
    // are waiting for a hole to fill), so the bound has to count both.
    if (impl_->blocks.size() + impl_->ready.size() >= impl_->config.max_buffered_blocks) {
      std::uint32_t oldest = std::numeric_limits<std::uint32_t>::max();
      if (!impl_->blocks.empty()) oldest = impl_->blocks.begin()->first;
      if (!impl_->ready.empty()) oldest = std::min(oldest, impl_->ready.begin()->first);
      if (oldest != std::numeric_limits<std::uint32_t>::max()) impl_->JumpTo(oldest);
      if (header.block < impl_->next_block) {
        ++impl_->stats.symbols_dropped;
        return impl_->Take();
      }
    }
    BlockState state;
    state.id = header.block;
    state.scheme = header.scheme;
    state.k = header.k;
    state.r = header.r;
    state.symbol_size = header.symbol_size;
    state.payload_length = header.payload_length;
    state.symbols.resize(static_cast<std::size_t>(header.k + header.r));
    it = impl_->blocks.emplace(header.block, std::move(state)).first;
  } else {
    if (it->second.k != header.k || it->second.r != header.r ||
        it->second.scheme != header.scheme ||
        it->second.symbol_size != header.symbol_size ||
        it->second.payload_length != header.payload_length) {
      return Error(UV_EPROTO);  // same block, different layout
    }
  }

  BlockState& state = it->second;
  std::string& slot = state.symbols[static_cast<std::size_t>(header.index)];
  if (!slot.empty()) {
    ++impl_->stats.symbols_dropped;  // duplicate
    return impl_->Take();
  }

  slot.assign(symbol.data() + kHeaderSize, header.symbol_size);
  ++state.present;
  if (header.index < header.k) ++state.present_sources;

  if (state.present >= state.k && impl_->TryDecode(state)) {
    impl_->blocks.erase(it);
  }
  return impl_->Take();
}

Receiver::Output Receiver::SkipTo(std::uint32_t block) {
  impl_->JumpTo(block);
  // Deliver whatever is buffered from here on; the caller may need to call Put
  // again for a block that becomes decodable later.
  return impl_->Take();
}

void Receiver::Expect(std::uint32_t block) {
  impl_->started = true;
  impl_->next_block = block;
  impl_->blocks.clear();
  impl_->ready.clear();
  impl_->pending_lost_blocks = 0;
  impl_->pending_lost_symbols = 0;
}

std::uint32_t Receiver::next_block() const { return impl_->next_block; }

ReceiverStats Receiver::stats() const { return impl_->stats; }

// ---------------------------------------------------------------------------
// Adaptive parameters
// ---------------------------------------------------------------------------

void LossEstimator::OnBlock(int sent_symbols, int lost_symbols) {
  if (sent_symbols <= 0) return;
  if (alpha_ <= 0.0 || alpha_ > 1.0) alpha_ = 0.2;
  const int lost = std::max(0, std::min(lost_symbols, sent_symbols));
  const double sample = static_cast<double>(lost) / static_cast<double>(sent_symbols);
  rate_ = alpha_ * sample + (1.0 - alpha_) * rate_;
  sent_ += static_cast<std::uint64_t>(sent_symbols);
  lost_ += static_cast<std::uint64_t>(lost);
}

void LossEstimator::Reset() {
  rate_ = 0.0;
  sent_ = 0;
  lost_ = 0;
}

double BlockLossProbability(int k, int r, double p) {
  if (k <= 0) return 0.0;
  if (r < 0) r = 0;
  if (r >= k) return 0.0;
  if (p <= 0.0) return 0.0;
  if (p >= 1.0) return 1.0;

  // Binomial tail P(X > r), accumulated from the pmf to avoid factorials.
  const double q = 1.0 - p;
  double pmf = std::pow(q, k);  // P(X == 0)
  double tail = 0.0;
  for (int i = 0; i <= k; ++i) {
    if (i > r) tail += pmf;
    if (i == k) break;
    pmf *= (static_cast<double>(k - i) / static_cast<double>(i + 1)) * (p / q);
  }
  if (tail < 0.0) tail = 0.0;
  if (tail > 1.0) tail = 1.0;
  return tail;
}

int RequiredRepair(int k, double p, double target, int max_repair) {
  if (k <= 0) return -1;
  if (max_repair > 32) max_repair = 32;
  for (int r = 0; r <= max_repair && r < k; ++r) {
    if (BlockLossProbability(k, r, p) <= target) return r;
  }
  return -1;
}

Recommendation Recommend(const Policy& policy, const Options& current, const Feedback& feedback) {
  Recommendation result;
  result.source_symbols = current.source_symbols;
  result.repair_symbols = current.repair_symbols;
  result.overhead = static_cast<double>(current.source_symbols + current.repair_symbols) /
                    static_cast<double>(std::max(1, current.source_symbols));

  if (feedback.idle) return result;

  const int min_k = std::max(1, policy.min_source_symbols);
  const int max_k = std::max(min_k, std::min(64, policy.max_source_symbols));
  const int max_r = std::max(0, std::min(32, policy.max_repair_symbols));
  const double p = std::max(0.0, std::min(1.0, feedback.loss_rate));

  // Hysteresis, implemented as a discount on the incumbent instead of a separate
  // "did it move enough" test: the current pair competes with a handicap, so a
  // marginally better pair does not displace it, but a real change (loss went up,
  // or redundancy can be dropped) always does. One comparison, no flapping.
  const double stickiness = policy.hysteresis * result.overhead;

  int best_k = -1;
  int best_r = 0;
  double best_overhead = 0.0;
  double best_score = 0.0;

  for (int k = min_k; k <= max_k; ++k) {
    int r = RequiredRepair(k, p, policy.target_residual, max_r);
    if (r < 0) r = max_r;  // target out of reach: spend the whole budget anyway
    if (r >= k) r = k - 1;
    const double overhead = static_cast<double>(k + r) / static_cast<double>(k);
    if (overhead > policy.max_overhead + 1e-9) continue;

    double score = overhead;
    if (k == current.source_symbols && r == current.repair_symbols) score -= stickiness;

    if (best_k < 0 || score < best_score - 1e-12 ||
        (std::abs(score - best_score) <= 1e-12 && overhead < best_overhead - 1e-12)) {
      best_k = k;
      best_r = r;
      best_overhead = overhead;
      best_score = score;
    }
  }

  if (best_k < 0) {
    // Even the cheapest option busts `max_overhead`: keep the source count and
    // spend max_r, which is the best protection the budget allows.
    best_k = std::max(min_k, std::min(max_k, current.source_symbols));
    best_r = std::min(max_r, std::max(0, best_k - 1));
    best_overhead = static_cast<double>(best_k + best_r) / static_cast<double>(best_k);
  }

  result.source_symbols = best_k;
  result.repair_symbols = best_r;
  result.overhead = best_overhead;
  result.changed = best_k != current.source_symbols || best_r != current.repair_symbols;
  return result;
}

Options RecommendedConfig(const Policy& policy, const Options& current, const Feedback& feedback) {
  const Recommendation recommendation = Recommend(policy, current, feedback);
  Options config = current;
  config.source_symbols = recommendation.source_symbols;
  config.repair_symbols = recommendation.repair_symbols;
  if (ValidateConfig(config, true) != 0) return current;
  return config;
}

}  // namespace fec

}  // namespace uvpp
