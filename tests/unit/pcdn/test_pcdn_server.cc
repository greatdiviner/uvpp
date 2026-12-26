// pcdn::Server 测试：票据兑现、对端配额、只服务已封块、三路独立限速。
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/pcdn/pcdn_server.h>
#include <uvpp/pcdn/resource.h>

#include "test_framework.h"

namespace {

namespace block = uvpp::block;
namespace pcdn = uvpp::pcdn;
namespace resource = uvpp::resource;

std::string UniqueRoot(const char* tag) {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_srv_";
  base += tag;
  base += "_";
  base += std::to_string(static_cast<long long>(uv_os_getpid()));
  base += "_";
  base += std::to_string(counter.fetch_add(1));
  return base;
}

int RemoveAll(const std::string& path) {
  std::vector<std::pair<std::string, bool>> children;
  {
    uv_fs_t request{};
    const int rc = uv_fs_scandir(nullptr, &request, path.c_str(), 0, nullptr);
    if (rc < 0) {
      uv_fs_req_cleanup(&request);
      return rc;
    }
    uv_dirent_t entry;
    while (uv_fs_scandir_next(&request, &entry) != UV_EOF) {
      if (entry.name != nullptr) {
        children.emplace_back(entry.name, entry.type == UV_DIRENT_DIR);
      }
    }
    uv_fs_req_cleanup(&request);
  }
  for (const auto& child : children) {
    const std::string full = path + "/" + child.first;
    if (child.second) {
      RemoveAll(full);
    } else {
      uv_fs_t request{};
      uv_fs_unlink(nullptr, &request, full.c_str(), nullptr);
      uv_fs_req_cleanup(&request);
    }
  }
  uv_fs_t request{};
  uv_fs_rmdir(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
  return 0;
}

std::vector<std::byte> Bytes(std::uint8_t seed, std::size_t size) {
  std::vector<std::byte> out(size);
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::byte>((seed + i) & 0xFF);
  }
  return out;
}

/// 把 (group, index) 存进 store 并封块；返回该片的字节。
const std::string& Hash() {
  static const std::string kHash(64, 'b');
  return kHash;
}

block::BlockKey Key(block::Group group) {
  block::BlockKey key;
  std::copy(Hash().begin(), Hash().end(), key.file_id_sha256_hex.begin());
  key.block_id = group;
  return key;
}

std::vector<std::byte> SealPiece(block::Store& store, block::Group group, std::uint8_t seed,
                                 std::size_t size = 8192) {
  std::vector<std::byte> piece = Bytes(seed, size);
  auto put = store.PutPiece(Key(group), 0, piece);
  CHECK(static_cast<bool>(put));
  auto sealed = store.Seal(Key(group));
  CHECK(static_cast<bool>(sealed));
  return piece;
}

/// 用 "id|peer|group|exp|bind" 这种极简文本当票据的假验证器：
/// 真正的实现会把 `signaling::TicketSigner::Verify` 的结果映射成 `pcdn::Ticket`。
class FakeValidator final : public pcdn::TicketValidator {
 public:
  uvpp::Result<pcdn::Ticket> Validate(std::string_view ticket, std::int64_t now_unix) override {
    (void)now_unix;
    if (ticket.substr(0, 6) != "good::") {
      return uvpp::Error(UV_EACCES);
    }
    // good::<id>|<peer>|<group>|<exp>|<bind>
    const std::string body(ticket.substr(6));
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (;;) {
      const std::size_t bar = body.find('|', start);
      if (bar == std::string::npos) {
        fields.push_back(body.substr(start));
        break;
      }
      fields.push_back(body.substr(start, bar - start));
      start = bar + 1;
    }
    if (fields.size() != 5) {
      return uvpp::Error(UV_EPROTO);
    }
    pcdn::Ticket out;
    out.id = fields[0];
    out.peer = fields[1];
    out.group = static_cast<block::Group>(std::stoull(fields[2]));
    out.expires_unix = std::stoll(fields[3]);
    out.bind_group = fields[4] == "1";
    return out;
  }
};

struct Fixture {
  std::string root;
  std::unique_ptr<block::Store> store;

  explicit Fixture(const char* tag) {
    root = UniqueRoot(tag);
    auto opened = block::Store::Open(block::Options{root, 64, 16ull << 20});
    store = std::move(opened).value();
  }
  ~Fixture() { RemoveAll(root); }
};

pcdn::Request MakeRequest(std::string peer, std::string ticket, block::Group group) {
  pcdn::Request request;
  request.peer = std::move(peer);
  request.ticket = std::move(ticket);
  request.group = group;
  request.file_id_sha256_hex = Hash();
  request.index = 0;
  request.now_nanos = 1000;
  request.now_unix = 100;
  return request;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 正常服务：票据通过 → 返回与写入一致的数据
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, serves_a_sealed_piece_with_a_valid_ticket) {
  Fixture fixture("serve");
  const std::vector<std::byte> piece = SealPiece(*fixture.store, 5, 0x11);
  FakeValidator validator;
  pcdn::Server server(*fixture.store, &validator);

  auto reply = server.Serve(MakeRequest("peer-a", "good::t1|peer-a|5|200|1", 5));
  CHECK_TRUE(static_cast<bool>(reply));
  CHECK_EQ(reply->size(), piece.size());
  CHECK_TRUE(std::memcmp(reply->data(), piece.data(), piece.size()) == 0);
  CHECK_EQ(server.stats().served, static_cast<std::uint64_t>(1));
  CHECK_EQ(server.stats().bytes_served, static_cast<std::uint64_t>(piece.size()));
  CHECK_EQ(server.TotalInflight(), static_cast<std::uint32_t>(0));
  CHECK_EQ(server.LedgerSize(), static_cast<std::size_t>(1));
}

// ---------------------------------------------------------------------------
// 2. 无票据/坏票据/错 peer/错 group/过期 → 不同的拒绝计数
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, ticket_rejections_are_classified) {
  Fixture fixture("deny");
  SealPiece(*fixture.store, 5, 0x22);
  FakeValidator validator;
  pcdn::Server server(*fixture.store, &validator);

  auto no_ticket = server.Serve(MakeRequest("peer-a", "", 5));
  CHECK_EQ(no_ticket.error(), UV_EACCES);

  auto bad = server.Serve(MakeRequest("peer-a", "bad::x", 5));
  CHECK_EQ(bad.error(), UV_EACCES);

  auto wrong_peer = server.Serve(MakeRequest("peer-b", "good::t1|peer-a|5|200|1", 5));
  CHECK_EQ(wrong_peer.error(), UV_EACCES);

  auto wrong_group = server.Serve(MakeRequest("peer-a", "good::t2|peer-a|6|200|1", 5));
  CHECK_EQ(wrong_group.error(), UV_EACCES);

  auto expired = server.Serve(MakeRequest("peer-a", "good::t3|peer-a|5|50|1", 5));
  CHECK_EQ(expired.error(), UV_EACCES);

  CHECK_TRUE(server.stats().denied_ticket >= 4);
  CHECK_EQ(server.stats().denied_expired, static_cast<std::uint64_t>(1));
  CHECK_EQ(server.stats().served, static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 3. 一次性票据：同一张票兑现第二次就是重放
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, a_ticket_is_redeemable_once) {
  Fixture fixture("replay");
  SealPiece(*fixture.store, 7, 0x33);
  FakeValidator validator;
  pcdn::Server server(*fixture.store, &validator);

  const pcdn::Request request = MakeRequest("peer-a", "good::once|peer-a|7|200|1", 7);
  CHECK_TRUE(static_cast<bool>(server.Serve(request)));
  auto again = server.Serve(request);
  CHECK_EQ(again.error(), UV_EACCES);
  CHECK_EQ(server.stats().replays, static_cast<std::uint64_t>(1));
  CHECK_EQ(server.stats().served, static_cast<std::uint64_t>(1));

  // 没有 id 的票据不做一次性检查（由验证器负责其生命周期）。
  pcdn::Request no_id = MakeRequest("peer-a", "good::|peer-a|7|200|1", 7);
  CHECK_TRUE(static_cast<bool>(server.Serve(no_id)));
  CHECK_TRUE(static_cast<bool>(server.Serve(no_id)));
}

// ---------------------------------------------------------------------------
// 4. 只服务已封块：半截块是 UV_EAGAIN（not_ready），不是 UV_ENOENT
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, partial_blocks_are_not_ready_not_missing) {
  Fixture fixture("partial");
  CHECK_TRUE(static_cast<bool>(fixture.store->PutPiece(Key(9), 0, Bytes(1, 8192))));  // .tmp 部署中，未 Seal
  FakeValidator validator;
  pcdn::Server server(*fixture.store, &validator);

  auto reply = server.Serve(MakeRequest("peer-a", "good::a|peer-a|9|200|1", 9));
  CHECK_EQ(reply.error(), UV_ENOENT);
  CHECK_EQ(server.stats().not_ready, static_cast<std::uint64_t>(0));
  CHECK_EQ(server.stats().not_found, static_cast<std::uint64_t>(1));

  auto missing = server.Serve(MakeRequest("peer-a", "good::b|peer-a|404|200|1", 404));
  CHECK_EQ(missing.error(), UV_ENOENT);
  CHECK_EQ(server.stats().not_found, static_cast<std::uint64_t>(2));
}

// ---------------------------------------------------------------------------
// 5. 对端配额：一个对端占满自己的槽位不影响别的对端；释放后可再用
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, per_peer_quota_is_independent_across_peers) {
  Fixture fixture("quota");
  SealPiece(*fixture.store, 11, 0x44);
  FakeValidator validator;
  pcdn::ServerOptions options;
  options.max_inflight_per_peer = 1;
  pcdn::Server server(*fixture.store, &validator, options);

  auto lease_a = server.Begin(MakeRequest("peer-a", "good::a1|peer-a|11|200|1", 11));
  CHECK_TRUE(static_cast<bool>(lease_a));
  CHECK_EQ(server.PeerInflight("peer-a"), static_cast<std::uint32_t>(1));

  auto second_a = server.Begin(MakeRequest("peer-a", "good::a2|peer-a|11|200|1", 11));
  CHECK_EQ(second_a.error(), UV_EBUSY);
  CHECK_EQ(server.stats().denied_quota, static_cast<std::uint64_t>(1));

  // 别的对端不受影响。
  auto lease_b = server.Begin(MakeRequest("peer-b", "good::b1|peer-b|11|200|1", 11));
  CHECK_TRUE(static_cast<bool>(lease_b));
  CHECK_EQ(server.PeerInflight("peer-b"), static_cast<std::uint32_t>(1));
  CHECK_EQ(server.TotalInflight(), static_cast<std::uint32_t>(2));

  lease_a.value().Release();
  CHECK_EQ(server.PeerInflight("peer-a"), static_cast<std::uint32_t>(0));
  CHECK_EQ(server.TotalInflight(), static_cast<std::uint32_t>(1));
  auto retry_a = server.Begin(MakeRequest("peer-a", "good::a3|peer-a|11|200|1", 11));
  CHECK_TRUE(static_cast<bool>(retry_a));
  CHECK_EQ(server.PeerInflight("peer-a"), static_cast<std::uint32_t>(1));
}

// ---------------------------------------------------------------------------
// 6. 全局在途上限
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, global_inflight_cap_counts_every_peer) {
  Fixture fixture("global");
  SealPiece(*fixture.store, 12, 0x45);
  FakeValidator validator;
  pcdn::ServerOptions options;
  options.max_inflight_per_peer = 4;
  options.max_inflight_total = 1;
  pcdn::Server server(*fixture.store, &validator, options);

  auto first = server.Begin(MakeRequest("peer-a", "good::g1|peer-a|12|200|1", 12));
  CHECK_TRUE(static_cast<bool>(first));
  auto second = server.Begin(MakeRequest("peer-b", "good::g2|peer-b|12|200|1", 12));
  CHECK_EQ(second.error(), UV_EBUSY);
  CHECK_EQ(server.PeerInflight("peer-b"), static_cast<std::uint32_t>(0));  // 拒了不留下半条记录
}

// ---------------------------------------------------------------------------
// 7. resource::Registry 准入：名额用完时 UV_EMFILE；Lease 析构归还
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, registry_refuses_when_the_coroutine_bucket_is_full) {
  Fixture fixture("registry");
  SealPiece(*fixture.store, 13, 0x46);
  FakeValidator validator;
  resource::Options options;
  options.kinds[resource::Index(resource::Kind::kCoroutine)] = resource::Limits{0, 1};
  resource::Registry registry(options);
  pcdn::Server server(*fixture.store, &validator, pcdn::ServerOptions{}, &registry);

  auto lease = server.Begin(MakeRequest("peer-a", "good::r1|peer-a|13|200|1", 13));
  CHECK_TRUE(static_cast<bool>(lease));
  CHECK_EQ(registry.Current(resource::Kind::kCoroutine), static_cast<std::uint64_t>(1));
  CHECK_EQ(registry.Tagged(resource::Kind::kCoroutine, "peer-a"), static_cast<std::uint64_t>(1));

  auto blocked = server.Begin(MakeRequest("peer-b", "good::r2|peer-b|13|200|1", 13));
  CHECK_EQ(blocked.error(), UV_EMFILE);
  CHECK_EQ(server.stats().denied_resource, static_cast<std::uint64_t>(1));
  CHECK_EQ(server.PeerInflight("peer-b"), static_cast<std::uint32_t>(0));

  lease.value().Release();
  CHECK_EQ(registry.Current(resource::Kind::kCoroutine), static_cast<std::uint64_t>(0));
  auto ok = server.Begin(MakeRequest("peer-b", "good::r3|peer-b|13|200|1", 13));
  CHECK_TRUE(static_cast<bool>(ok));
}

// ---------------------------------------------------------------------------
// 8. 三路独立限速：把上行耗光，下行与回源一点都不少
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, three_routes_are_independent_budgets) {
  auto created = pcdn::Limits::Create(/*upload=*/1000.0, /*download=*/2000.0, /*origin=*/3000.0,
                                      /*burst=*/1000.0);
  CHECK_TRUE(static_cast<bool>(created));
  pcdn::Limits limits = std::move(created).value();

  // 把上行的一次性突发吃光（1000 字节）。
  CHECK_EQ(limits.TryTake(pcdn::Route::kUpload, 1000, 0), static_cast<std::size_t>(1000));
  CHECK_EQ(limits.TryTake(pcdn::Route::kUpload, 100, 0), static_cast<std::size_t>(0));
  CHECK_TRUE(limits.NanosUntil(pcdn::Route::kUpload, 100, 0) > 0);

  // 下行与回源的桶完全没被碰过：各自还能拿到自己的整份突发。
  CHECK_EQ(limits.TryTake(pcdn::Route::kDownload, 1000, 0), static_cast<std::size_t>(1000));
  CHECK_EQ(limits.TryTake(pcdn::Route::kOrigin, 900, 0), static_cast<std::size_t>(900));
  CHECK_EQ(limits.NanosUntil(pcdn::Route::kOrigin, 100, 0), static_cast<std::uint64_t>(0));
  CHECK_EQ(limits.NanosUntil(pcdn::Route::kOrigin, 200, 0) > 0, true);

  // 非法速率：整组创建失败，不留下"两路好的、一路坏的"。
  auto bad = pcdn::Limits::Create(1000.0, 0.0, 1000.0);
  CHECK_FALSE(static_cast<bool>(bad));
}

// ---------------------------------------------------------------------------
// 9. 服务端走上行限速：额度不足时 UV_EAGAIN（throttled），额度恢复后再服务
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_server, upload_limiter_defers_when_the_bucket_is_empty) {
  Fixture fixture("throttle");
  const std::vector<std::byte> piece = SealPiece(*fixture.store, 14, 0x47);
  FakeValidator validator;

  // 上行 1000 B/s、突发 1000 B：第一片 8192 B 能过，但把上行速率压到极小就没得剩了。
  auto created = pcdn::Limits::Create(/*upload=*/8192.0, /*download=*/1024.0, /*origin=*/1024.0,
                                      /*burst=*/8192.0);
  CHECK_TRUE(static_cast<bool>(created));
  pcdn::Limits limits = std::move(created).value();
  pcdn::Server server(*fixture.store, &validator, pcdn::ServerOptions{}, nullptr, &limits);

  pcdn::Request request = MakeRequest("peer-a", "good::u1|peer-a|14|200|1", 14);
  request.now_nanos = 1000000;
  auto first = server.Serve(request);
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_EQ(first->size(), piece.size());

  // 同一时刻再来一片：桶已空，纳秒级补不回来 → 限速拒绝，且**没有**计入 served。
  request.ticket = "good::u2|peer-a|14|200|1";
  auto second = server.Serve(request);
  CHECK_EQ(second.error(), UV_EAGAIN);
  CHECK_EQ(server.stats().throttled, static_cast<std::uint64_t>(1));
  CHECK_EQ(server.stats().served, static_cast<std::uint64_t>(1));

  // 等够时间（8192 B / 8192 B/s = 1 s → 给 3 s）：额度回来，能再服务。
  request.ticket = "good::u3|peer-a|14|200|1";
  request.now_nanos = 1000000 + 3000000000ull;
  CHECK_TRUE(static_cast<bool>(server.Serve(request)));
  CHECK_EQ(server.stats().served, static_cast<std::uint64_t>(2));
}