// uvpp - store::postgres result view.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/postgres/pg_result.h>

#include <libpq-fe.h>

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace uvpp {
namespace store {
namespace postgres {
namespace {

std::atomic<std::uint64_t> g_oob_access{0};

}  // namespace

std::uint64_t OobAccessCount() noexcept { return g_oob_access.load(std::memory_order_relaxed); }

// ---------------------------------------------------------------- Value

Value Value::Bool(bool value) noexcept {
  Value v;
  v.kind_ = Kind::kBool;
  v.bool_ = value;
  return v;
}

Value Value::Int(std::int64_t value) noexcept {
  Value v;
  v.kind_ = Kind::kInt;
  v.int_ = value;
  return v;
}

Value Value::Float(double value) noexcept {
  Value v;
  v.kind_ = Kind::kFloat;
  v.float_ = value;
  return v;
}

Value Value::Text(std::string_view text) {
  Value v;
  v.kind_ = Kind::kText;
  v.bytes_.assign(text);
  return v;
}

Value Value::Bytes(std::string_view bytes) {
  Value v;
  v.kind_ = Kind::kBytes;
  v.bytes_.assign(bytes);
  return v;
}

Value Value::Timestamp(std::int64_t epoch_micros) noexcept {
  Value v;
  v.kind_ = Kind::kTimestamp;
  v.int_ = epoch_micros;
  return v;
}

Value Value::Raw(Oid type, std::string_view bytes) {
  Value v;
  v.kind_ = Kind::kRaw;
  v.raw_oid_ = type;
  v.bytes_.assign(bytes);
  return v;
}

std::int64_t Value::AsInt() const noexcept { return kind_ == Kind::kInt ? int_ : 0; }

bool Value::AsBool() const noexcept { return kind_ == Kind::kBool ? bool_ : false; }

double Value::AsFloat() const noexcept {
  if (kind_ == Kind::kFloat) return float_;
  if (kind_ == Kind::kInt) return static_cast<double>(int_);
  return 0.0;
}

std::string_view Value::Text() const noexcept {
  if (kind_ == Kind::kText) return bytes_;
  return {};
}

std::string_view Value::Bytes() const noexcept {
  if (kind_ == Kind::kBytes || kind_ == Kind::kRaw) return bytes_;
  return {};
}

std::int64_t Value::EpochMicros() const noexcept {
  return kind_ == Kind::kTimestamp ? int_ : 0;
}

// ------------------------------------------------------------ ResultSet

ResultSet ResultSet::Adopt(PgResult* res) noexcept {
  ResultSet set;
  set.res_ = res;
  return set;
}

ResultSet::~ResultSet() {
  if (res_ != nullptr) PQclear(res_);
}

ResultSet::ResultSet(ResultSet&& other) noexcept : res_(other.res_) { other.res_ = nullptr; }

ResultSet& ResultSet::operator=(ResultSet&& other) noexcept {
  if (this != &other) {
    if (res_ != nullptr) PQclear(res_);
    res_ = other.res_;
    other.res_ = nullptr;
  }
  return *this;
}

bool ResultSet::is_command() const noexcept {
  return res_ != nullptr && PQresultStatus(res_) == PGRES_COMMAND_OK;
}

std::uint64_t ResultSet::affected_rows() const noexcept {
  if (res_ == nullptr) return 0;
  const char* text = PQcmdTuples(res_);
  if (text == nullptr || text[0] == '\0') return 0;
  return std::strtoull(text, nullptr, 10);
}

std::size_t ResultSet::rows() const noexcept {
  if (res_ == nullptr) return 0;
  const int count = PQntuples(res_);
  return count > 0 ? static_cast<std::size_t>(count) : 0;
}

std::size_t ResultSet::cols() const noexcept {
  if (res_ == nullptr) return 0;
  const int count = PQnfields(res_);
  return count > 0 ? static_cast<std::size_t>(count) : 0;
}

std::string_view ResultSet::column_name(std::size_t col) const noexcept {
  if (res_ == nullptr || col >= cols()) return {};
  const char* name = PQfname(res_, static_cast<int>(col));
  return name != nullptr ? std::string_view(name) : std::string_view{};
}

Oid ResultSet::column_type(std::size_t col) const noexcept {
  if (res_ == nullptr || col >= cols()) return 0;
  return PQftype(res_, static_cast<int>(col));
}

// PG1 骨架：解码表（bool / int2 / int4 / int8 / float4 / float8 / text / varchar /
// bytea hex / timestamp / timestamptz）在 PG3（任务书 T4）落地。骨架期只给最稳的两类：
// NULL 与文本直取，其余一律 kRaw（带 OID 的原始字节），绝不静默返回 0。
Value ResultSet::At(std::size_t row, std::size_t col) const {
  if (res_ == nullptr || row >= rows() || col >= cols()) {
    if (res_ != nullptr) g_oob_access.fetch_add(1, std::memory_order_relaxed);
    return Value::Null();
  }
  const int irow = static_cast<int>(row);
  const int icol = static_cast<int>(col);
  if (PQgetisnull(res_, irow, icol)) return Value::Null();
  const char* text = PQgetvalue(res_, irow, icol);
  if (text == nullptr) return Value::Null();
  const int length = PQgetlength(res_, irow, icol);
  const std::string_view bytes(text, length > 0 ? static_cast<std::size_t>(length) : 0u);
  const Oid type = PQftype(res_, icol);
  if (type == oid::kText || type == oid::kVarchar || type == oid::kName || type == oid::kUnknown) {
    return Value::Text(bytes);
  }
  return Value::Raw(type, bytes);
}

Value ResultSet::At(std::size_t row, std::string_view col) const {
  if (res_ == nullptr) return Value::Null();
  const std::string name(col);
  const int index = PQfnumber(res_, name.c_str());
  if (index < 0) {
    g_oob_access.fetch_add(1, std::memory_order_relaxed);
    return Value::Null();
  }
  return At(row, static_cast<std::size_t>(index));
}

PgResult* ResultSet::handle() const noexcept { return res_; }

// ----------------------------------------------------------- QueryResult

const ResultSet& QueryResult::Empty() noexcept {
  static const ResultSet empty;
  return empty;
}

const ResultSet& QueryResult::At(std::size_t index) const {
  if (index >= sets_.size()) return Empty();
  return sets_[index];
}

const ResultSet& QueryResult::Single() const noexcept {
  if (sets_.size() != 1) return Empty();
  return sets_.front();
}

}  // namespace postgres
}  // namespace store
}  // namespace uvpp
