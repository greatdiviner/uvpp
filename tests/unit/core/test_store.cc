// MetadataStore abstraction and Memory/SQLite/SQLCipher plugins.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/store.h>

#include <uv.h>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "test_framework.h"

namespace {

using uvpp::IsError;
using uvpp::Result;
using uvpp::store::Backend;
using uvpp::store::Entry;
using uvpp::store::MetadataStore;
using uvpp::store::Mutation;
using uvpp::store::OpenStore;
using uvpp::store::StoreOptions;

std::vector<std::byte> Bytes(std::string_view text) {
  std::vector<std::byte> out(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    out[i] = static_cast<std::byte>(static_cast<unsigned char>(text[i]));
  }
  return out;
}

std::string Text(std::span<const std::byte> bytes) {
  std::string out;
  out.resize(bytes.size());
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    out[i] = static_cast<char>(static_cast<unsigned char>(bytes[i]));
  }
  return out;
}

std::int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::filesystem::path TempDbPath(const char* tag) {
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("uvpp_store_") + tag + "_" + std::to_string(stamp) + ".db");
}

void RemoveDb(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::remove(path, ec);
  std::filesystem::remove(path.string() + "-wal", ec);
  std::filesystem::remove(path.string() + "-shm", ec);
}

void RunContract(Backend backend, const std::string& path) {
  StoreOptions options;
  options.backend = backend;
  options.path = path;
  options.max_value_bytes = 32;
  auto opened = OpenStore(options);
  if (!opened) {
    CHECK_TRUE(false);
    return;
  }
  auto store = opened.value();
  CHECK_TRUE(store != nullptr);
  CHECK_TRUE(store->backend() == backend);
  CHECK_TRUE(store->healthy());

  auto missing = store->Get("ns", "missing");
  CHECK_TRUE(IsError(missing, UV_ENOENT));

  auto put1 = store->Put("ns", "k", Bytes("v1"));
  if (!put1) {
    CHECK_TRUE(false);
    return;
  }
  CHECK_EQ(put1.value(), 1u);
  auto got1 = store->Get("ns", "k");
  if (!got1) {
    CHECK_TRUE(false);
    return;
  }
  CHECK_TRUE(Text(got1.value().value) == "v1");
  CHECK_EQ(got1.value().version, 1u);
  CHECK_EQ(got1.value().expires_at_unix_ms, 0);

  auto put2 = store->Put("ns", "k", Bytes("v2"));
  CHECK_TRUE(put2.has_value());
  if (put2) {
    CHECK_EQ(put2.value(), 2u);
  }
  CHECK_TRUE(store->Put("ns", "empty", std::span<const std::byte>{}).has_value());
  auto empty = store->Get("ns", "empty");
  CHECK_TRUE(empty.has_value());
  if (empty) {
    CHECK_TRUE(empty.value().value.empty());
  }

  // Prefix list ordering and limits.
  CHECK_TRUE(store->Put("ns", "p:b", Bytes("b")).has_value());
  CHECK_TRUE(store->Put("ns", "p:a", Bytes("a")).has_value());
  CHECK_TRUE(store->Put("ns", "p:c", Bytes("c")).has_value());
  CHECK_TRUE(store->Put("ns", "x:z", Bytes("z")).has_value());
  auto list = store->List("ns", "p:", 2);
  if (!list) {
    CHECK_TRUE(false);
    return;
  }
  CHECK_EQ(list.value().size(), 2u);
  if (list.value().size() == 2) {
    CHECK_TRUE(list.value()[0].key == "p:a");
    CHECK_TRUE(list.value()[1].key == "p:b");
  }
  auto all = store->List("ns", "p:", 0);
  CHECK_TRUE(all.has_value());
  if (all) {
    CHECK_EQ(all.value().size(), 3u);
    CHECK_TRUE(all.value()[0].key == "p:a");
    CHECK_TRUE(all.value()[2].key == "p:c");
  }

  auto del_missing = store->Delete("ns", "none");
  CHECK_TRUE(del_missing.has_value() && !del_missing.value());
  auto del = store->Delete("ns", "p:b");
  CHECK_TRUE(del.has_value() && del.value());
  CHECK_TRUE(IsError(store->Get("ns", "p:b"), UV_ENOENT));

  // CAS conflict and success.
  Mutation cas;
  cas.op = Mutation::Op::kCompareAndSwap;
  cas.key = "p:a";
  cas.value = Bytes("new-a");
  cas.expected_version = 9;
  auto bad_cas = store->Batch("ns", {cas});
  CHECK_TRUE(IsError(bad_cas, UV_EAGAIN));
  cas.expected_version = 1;
  auto good_cas = store->Batch("ns", {cas});
  CHECK_TRUE(good_cas.has_value());
  auto a_after = store->Get("ns", "p:a");
  CHECK_TRUE(a_after.has_value());
  if (a_after) {
    CHECK_TRUE(Text(a_after.value().value) == "new-a");
    CHECK_EQ(a_after.value().version, 2u);
  }

  // Batch atomic rollback: Put + CAS conflict must leave no trace.
  Mutation put_batch;
  put_batch.op = Mutation::Op::kPut;
  put_batch.key = "batch";
  put_batch.value = Bytes("should-not-stick");
  Mutation stale_cas;
  stale_cas.op = Mutation::Op::kCompareAndSwap;
  stale_cas.key = "p:a";
  stale_cas.value = Bytes("stale");
  stale_cas.expected_version = 1;
  auto rolled = store->Batch("ns", {put_batch, stale_cas});
  CHECK_TRUE(IsError(rolled, UV_EAGAIN));
  CHECK_TRUE(IsError(store->Get("ns", "batch"), UV_ENOENT));

  // Successful mixed batch.
  Mutation del_batch;
  del_batch.op = Mutation::Op::kDelete;
  del_batch.key = "p:c";
  Mutation good_cas2;
  good_cas2.op = Mutation::Op::kCompareAndSwap;
  good_cas2.key = "p:a";
  good_cas2.value = Bytes("a-v3");
  good_cas2.expected_version = a_after.has_value() ? a_after.value().version : 2;
  auto committed = store->Batch("ns", {put_batch, good_cas2, del_batch});
  CHECK_TRUE(committed.has_value());
  auto batch_got = store->Get("ns", "batch");
  CHECK_TRUE(batch_got.has_value() && batch_got.value().version == 1u);
  CHECK_TRUE(IsError(store->Get("ns", "p:c"), UV_ENOENT));

  // TTL: expired values read as ENOENT and disappear from list.
  CHECK_TRUE(store->Put("ns", "expired", Bytes("x"), NowMs() - 1000).has_value());
  CHECK_TRUE(IsError(store->Get("ns", "expired"), UV_ENOENT));
  auto listed = store->List("ns", "expired", 0);
  CHECK_TRUE(listed.has_value() && listed.value().empty());

  // Validation and size limits.
  CHECK_TRUE(IsError(store->Put("", "k", Bytes("v")), UV_EINVAL));
  CHECK_TRUE(IsError(store->Put("ns", "", Bytes("v")), UV_EINVAL));
  CHECK_TRUE(IsError(store->Put("ns", "k", std::vector<std::byte>(33)), UV_EMSGSIZE));
  CHECK_TRUE(IsError(store->Put("ns", "k", Bytes("v"), -1), UV_EINVAL));
  std::string long_ns(uvpp::store::kMaxNamespaceBytes + 1, 'n');
  CHECK_TRUE(IsError(store->Put(long_ns, "k", Bytes("v")), UV_EINVAL));
  CHECK_TRUE(IsError(store->List("ns", std::string(uvpp::store::kMaxKeyBytes + 1, 'p'), 0),
                     UV_EINVAL));
  Mutation bad_op;
  bad_op.op = static_cast<Mutation::Op>(99);
  bad_op.key = "k";
  CHECK_TRUE(IsError(store->Batch("ns", {bad_op}), UV_EINVAL));
  CHECK_TRUE(store->Flush().has_value());
  CHECK_TRUE(store->healthy());
}



}  // namespace

UVPP_TEST(store, memory_contract) {
#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY
  RunContract(Backend::kMemory, "");
#else
  StoreOptions options;
  options.backend = Backend::kMemory;
  CHECK_TRUE(IsError(OpenStore(options), UV_ENOTSUP));
#endif
}

UVPP_TEST(store, memory_quota_concurrency_and_read_only) {
#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY
  StoreOptions options;
  options.backend = Backend::kMemory;
  options.memory_limit_bytes = 10;
  auto opened = OpenStore(options);
  CHECK_TRUE(opened.has_value());
  if (!opened) {
    return;
  }
  auto store = opened.value();
  CHECK_TRUE(store->Put("m", "a", Bytes("1234")).has_value());
  CHECK_TRUE(store->Put("m", "b", Bytes("5678")).has_value());
  CHECK_TRUE(IsError(store->Get("m", "a"), UV_ENOENT));
  CHECK_TRUE(store->Get("m", "b").has_value());
  CHECK_TRUE(IsError(store->Put("m", "huge", Bytes("1234567890")), UV_EMSGSIZE));

  StoreOptions read_only;
  read_only.backend = Backend::kMemory;
  read_only.read_only = true;
  auto ro = OpenStore(read_only);
  CHECK_TRUE(ro.has_value());
  if (ro) {
    CHECK_TRUE(IsError(ro.value()->Put("m", "k", Bytes("v")), UV_EPERM));
  }

#ifndef _WIN32
  StoreOptions conc_opts;
  conc_opts.backend = Backend::kMemory;
  auto conc = OpenStore(conc_opts);
  CHECK_TRUE(conc.has_value());
  if (conc) {
    auto store_ptr = conc.value();
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([store_ptr, t]() {
        for (int i = 0; i < 50; ++i) {
          const std::string key = "t" + std::to_string(t) + "_" + std::to_string(i);
          auto put = store_ptr->Put("conc", key, Bytes("v"));
          CHECK_TRUE(put.has_value());
          auto got = store_ptr->Get("conc", key);
          CHECK_TRUE(got.has_value());
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    auto listed = store_ptr->List("conc", "", 0);
    CHECK_TRUE(listed.has_value());
    if (listed) {
      CHECK_EQ(listed.value().size(), 200u);
    }
  }
#endif
#else
  CHECK_TRUE(true);
#endif
}

UVPP_TEST(store, backend_availability_and_sqlcipher_key_validation) {
  StoreOptions options;
  options.backend = Backend::kSqlite;
  options.path = "/tmp/uvpp_store_unused.db";
  auto sqlite = OpenStore(options);
#if defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE
  CHECK_TRUE(sqlite.has_value());
#else
  CHECK_TRUE(IsError(sqlite, UV_ENOTSUP));
#endif

  StoreOptions cipher;
  cipher.backend = Backend::kSqlCipher;
  cipher.path = "/tmp/uvpp_store_unused_cipher.db";
  auto sqlcipher = OpenStore(cipher);
#if defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER
  CHECK_TRUE(IsError(sqlcipher, UV_EINVAL));
#else
  CHECK_TRUE(IsError(sqlcipher, UV_ENOTSUP));
#endif

#if defined(UVPP_HAS_STORE) && UVPP_HAS_STORE
  StoreOptions auto_opts;
  auto auto_store = OpenStore(auto_opts);
#if defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY && !(defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE) && \
    !(defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER)
  CHECK_TRUE(auto_store.has_value());
#elif !(defined(UVPP_HAS_STORE_MEMORY) && UVPP_HAS_STORE_MEMORY) && \
    !(defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE) && \
    !(defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER)
  CHECK_TRUE(IsError(auto_store, UV_ENOTSUP));
#else
  (void)auto_store;
#endif
#else
  StoreOptions off;
  CHECK_TRUE(IsError(OpenStore(off), UV_ENOTSUP));
#endif
}

#if defined(UVPP_HAS_STORE_SQLITE) && UVPP_HAS_STORE_SQLITE

UVPP_TEST(store, sqlite_persistence_and_contract) {
  const auto path = TempDbPath("contract");
  const std::string path_str = path.string();
  RunContract(Backend::kSqlite, path_str);

  StoreOptions reopen;
  reopen.backend = Backend::kSqlite;
  reopen.path = path_str;
  auto opened = OpenStore(reopen);
  if (!opened) {
    CHECK_TRUE(false);
    RemoveDb(path);
    return;
  }
  auto store = opened.value();
  auto got = store->Get("ns", "batch");
  CHECK_TRUE(got.has_value());
  if (got) {
    CHECK_TRUE(Text(got.value().value) == "should-not-stick");
  }
  CHECK_TRUE(store->Put("persist", "k", Bytes("survives")).has_value());
  CHECK_TRUE(store->Flush().has_value());
  store.reset();

  auto reopened = OpenStore(reopen);
  CHECK_TRUE(reopened.has_value());
  if (reopened) {
    auto persisted = reopened.value()->Get("persist", "k");
    CHECK_TRUE(persisted.has_value());
    if (persisted) {
      CHECK_TRUE(Text(persisted.value().value) == "survives");
    }

    StoreOptions read_only = reopen;
    read_only.read_only = true;
    auto ro = OpenStore(read_only);
    CHECK_TRUE(ro.has_value());
    if (ro) {
      CHECK_TRUE(ro.value()->Get("persist", "k").has_value());
      CHECK_TRUE(IsError(ro.value()->Put("persist", "k", Bytes("nope")), UV_EPERM));
      CHECK_TRUE(IsError(ro.value()->Delete("persist", "k"), UV_EPERM));
    }
  }
  RemoveDb(path);
}

UVPP_TEST(store, sqlite_auto_selects_and_corrupt_or_missing_path_errors) {
  const auto path = TempDbPath("auto");
  StoreOptions options;
  options.path = path.string();
  auto opened = OpenStore(options);
  CHECK_TRUE(opened.has_value());
  if (opened) {
    CHECK_TRUE(opened.value()->backend() == Backend::kSqlite);
  }
  RemoveDb(path);

  const auto corrupt = TempDbPath("corrupt");
  {
    std::FILE* fp = std::fopen(corrupt.string().c_str(), "wb");
    CHECK_TRUE(fp != nullptr);
    if (fp != nullptr) {
      const char junk[] = "this is not a sqlite database file at all";
      std::fwrite(junk, 1, sizeof(junk), fp);
      std::fclose(fp);
    }
  }
  StoreOptions bad;
  bad.backend = Backend::kSqlite;
  bad.path = corrupt.string();
  auto bad_result = OpenStore(bad);
  CHECK_TRUE(!bad_result.has_value());
  CHECK_TRUE(IsError(bad_result, UV_EPROTO) || IsError(bad_result, UV_EACCES));
  RemoveDb(corrupt);

  StoreOptions missing;
  missing.backend = Backend::kSqlite;
  missing.path = (std::filesystem::temp_directory_path() / "uvpp_store_missing_dir_xyz" /
                  "db.sqlite")
                     .string();
  missing.create_if_missing = false;
  auto missing_result = OpenStore(missing);
  CHECK_TRUE(!missing_result.has_value());

  StoreOptions no_schema;
  const auto empty_path = TempDbPath("empty");
  {
    std::FILE* fp = std::fopen(empty_path.string().c_str(), "wb");
    if (fp != nullptr) {
      std::fclose(fp);
    }
  }
  no_schema.backend = Backend::kSqlite;
  no_schema.path = empty_path.string();
  no_schema.read_only = true;
  auto no_schema_result = OpenStore(no_schema);
  CHECK_TRUE(IsError(no_schema_result, UV_ENOENT));
  RemoveDb(empty_path);
}

#endif  // UVPP_HAS_STORE_SQLITE

#if defined(UVPP_HAS_STORE_SQLCIPHER) && UVPP_HAS_STORE_SQLCIPHER

UVPP_TEST(store, sqlcipher_key_roundtrip_and_wrong_key) {
  const auto path = TempDbPath("cipher");
  StoreOptions options;
  options.backend = Backend::kSqlCipher;
  options.path = path.string();
  options.encryption_key = "correct-horse-battery-staple";
  auto opened = OpenStore(options);
  CHECK_TRUE(opened.has_value());
  if (!opened) {
    RemoveDb(path);
    return;
  }
  CHECK_TRUE(opened.value()->Put("ns", "k", Bytes("secret")).has_value());
  CHECK_TRUE(opened.value()->Flush().has_value());
  opened.value().reset();

  auto reopened = OpenStore(options);
  CHECK_TRUE(reopened.has_value());
  if (reopened) {
    auto got = reopened.value()->Get("ns", "k");
    CHECK_TRUE(got.has_value());
    if (got) {
      CHECK_TRUE(Text(got.value().value) == "secret");
    }
  }
  opened.value().reset();

  StoreOptions wrong = options;
  wrong.encryption_key = "wrong-key";
  auto denied = OpenStore(wrong);
  CHECK_TRUE(IsError(denied, UV_EACCES));
  RemoveDb(path);
}

#endif  // UVPP_HAS_STORE_SQLCIPHER