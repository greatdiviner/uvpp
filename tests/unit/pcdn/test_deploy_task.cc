// deploy::TaskManager 测试：队列与优先级、状态机、取消回收、断点跳过、seq + 退避上报。
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/pcdn/deploy_task.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace block = uvpp::block;
namespace deploy = uvpp::deploy;
namespace resource = uvpp::resource;
using deploy::Group;

std::string UniqueRoot(const char* tag) {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_deploy_";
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

struct StoreFixture {
  std::string root;
  std::unique_ptr<block::Store> store;

  explicit StoreFixture(const char* tag) {
    root = UniqueRoot(tag);
    auto opened = block::Store::Open(block::Options{root, 64, 16ull << 20});
    store = std::move(opened).value();
  }
  ~StoreFixture() { RemoveAll(root); }

  void SealBlock(block::Group group) {
    block::BlockKey key;
    const std::string hash(64, 'a');
    std::copy(hash.begin(), hash.end(), key.file_id_sha256_hex.begin());
    key.block_id = group;
    std::vector<std::byte> piece(8192, std::byte{0x5A});
    auto put = store->PutPiece(key, 0, piece);
    CHECK(static_cast<bool>(put));
    auto sealed = store->Seal(key);
    CHECK(static_cast<bool>(sealed));
  }
};

deploy::TaskSpec Spec(std::string id, std::uint32_t blocks, std::uint64_t block_size = 1024,
                      Group first = 0, int priority = 0) {
  deploy::TaskSpec spec;
  spec.file_id = std::move(id);
  spec.first_group = first;
  spec.file_id_sha256_hex = std::string(64, 'a');
  spec.block_count = blocks;
  spec.block_size = block_size;
  spec.priority = priority;
  return spec;
}

/// 把一块回执成成功（断言成功），带传输名。
void Complete(deploy::TaskManager& mgr, deploy::TaskId task, Group group,
              std::string_view transport = "kcp") {
  auto rc = mgr.OnBlock(task, group, /*ok=*/true, transport);
  CHECK_TRUE(static_cast<bool>(rc));
}

/// 起一个待跑任务并断言成功，返回值。不能写 `CHECK_EQ(StartedOk(mgr), x)`：
/// 临时 optional 析构后引用悬垂（ASan 会抓 stack-use-after-scope）。
deploy::TaskId StartedOk(deploy::TaskManager& mgr) {
  auto started = mgr.StartNext();
  CHECK_TRUE(started.has_value());
  return started ? *started : deploy::TaskId{};
}

/// 取下一块并断言成功，返回值。
deploy::BlockRequest NextOk(deploy::TaskManager& mgr, deploy::TaskId task) {
  auto request = mgr.NextBlock(task);
  CHECK_TRUE(static_cast<bool>(request));
  return request ? *request : deploy::BlockRequest{};
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 提交 → 启动 → 逐块取 → 全部成功
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, submit_start_and_finish_all_blocks) {
  deploy::TaskManager mgr(nullptr);
  auto id = mgr.Submit(Spec("file-a", 3, 1000));
  CHECK_TRUE(static_cast<bool>(id));
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(1));
  CHECK_EQ(mgr.RunningCount(), static_cast<std::size_t>(0));

  auto started = mgr.StartNext();
  CHECK_TRUE(started.has_value());
  CHECK_EQ(*started, *id);
  CHECK_EQ(mgr.RunningCount(), static_cast<std::size_t>(1));
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(0));

  for (Group g = 0; g < 3; ++g) {
    const deploy::BlockRequest request = NextOk(mgr, *id);
    CHECK_EQ(request.group, g);
    CHECK_EQ(request.attempt, static_cast<std::uint32_t>(1));
    CHECK_EQ(request.file_id, std::string("file-a"));
    Complete(mgr, *id, g, "kcp");
  }

  auto status = mgr.Query(*id);
  CHECK_TRUE(static_cast<bool>(status));
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kSuccess));
  CHECK_EQ(status->blocks_done, static_cast<std::uint32_t>(3));
  CHECK_EQ(status->bytes_done, static_cast<std::uint64_t>(3000));
  CHECK_EQ(status->bytes_total, static_cast<std::uint64_t>(3000));
  CHECK_EQ(status->transport, std::string("kcp"));
  CHECK_EQ(mgr.stats().blocks_done, static_cast<std::uint64_t>(3));
  CHECK_EQ(mgr.stats().succeeded, static_cast<std::uint64_t>(1));
  CHECK_EQ(mgr.RunningCount(), static_cast<std::size_t>(0));

  // 任务到终态后不能再取块，也不能再回执。
  auto more = mgr.NextBlock(*id);
  CHECK_EQ(more.error(), UV_EINVAL);
  auto late = mgr.OnBlock(*id, 0, true, "kcp");
  CHECK_EQ(late.error(), UV_EINVAL);
}

// ---------------------------------------------------------------------------
// 2. 优先级与并发上限：高优先级先跑；同优先级按提交序；满了返回空
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, priority_order_and_running_cap) {
  deploy::TaskManagerOptions options;
  options.max_running = 2;
  deploy::TaskManager mgr(nullptr, options);

  const auto a = mgr.Submit(Spec("a", 1, 1, 0, /*priority=*/1)).value();
  const auto b = mgr.Submit(Spec("b", 1, 1, 0, /*priority=*/5)).value();
  const auto c = mgr.Submit(Spec("c", 1, 1, 0, /*priority=*/5)).value();
  const auto d = mgr.Submit(Spec("d", 1, 1, 0, /*priority=*/3)).value();

  CHECK_EQ(StartedOk(mgr), b);  // 5，且 id 小的先
  CHECK_EQ(StartedOk(mgr), c);  // 5
  CHECK_FALSE(mgr.StartNext().has_value());  // running 已到 2

  // 取消一个正在跑的，空出名额：下一个应是优先级 3 的 d，不是 1 的 a。
  CHECK_TRUE(static_cast<bool>(mgr.Cancel(b)));
  CHECK_EQ(StartedOk(mgr), d);
  CHECK_TRUE(static_cast<bool>(mgr.Cancel(c)));
  CHECK_EQ(StartedOk(mgr), a);
}

// ---------------------------------------------------------------------------
// 3. 每任务在途块上限：满了 UV_EAGAIN；失败放回原块，下次还先取它
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, per_task_inflight_cap_and_retry_same_block) {
  deploy::TaskManager mgr(nullptr);
  deploy::TaskSpec spec = Spec("file-b", 4, 500);
  spec.max_inflight_blocks = 2;
  const auto id = mgr.Submit(spec).value();
  CHECK_EQ(StartedOk(mgr), id);

  const deploy::BlockRequest first = NextOk(mgr, id);
  const deploy::BlockRequest second = NextOk(mgr, id);
  CHECK_EQ(first.group, static_cast<Group>(0));
  CHECK_EQ(second.group, static_cast<Group>(1));

  auto capped = mgr.NextBlock(id);
  CHECK_EQ(capped.error(), UV_EAGAIN);
  auto status = mgr.Query(id);
  CHECK_EQ(status->inflight, static_cast<std::uint32_t>(2));

  // 块 0 失败 → 放回待取集合（小号优先），下一次还取 0，attempt=2。
  auto failed = mgr.OnBlock(id, 0, false, "kcp", "timeout");
  CHECK_TRUE(static_cast<bool>(failed));
  CHECK_EQ(mgr.stats().blocks_retried, static_cast<std::uint64_t>(1));
  const deploy::BlockRequest retry = NextOk(mgr, id);
  CHECK_EQ(retry.group, static_cast<Group>(0));
  CHECK_EQ(retry.attempt, static_cast<std::uint32_t>(2));
  status = mgr.Query(id);
  CHECK_EQ(status->blocks_failed, static_cast<std::uint32_t>(1));
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kRunning));
}

// ---------------------------------------------------------------------------
// 4. 重试次数用尽 → 任务 failed，带失败原因；之后的回执被拒
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, block_failure_exhausts_attempts_and_fails_the_task) {
  deploy::TaskManagerOptions options;
  options.max_block_attempts = 2;
  deploy::TaskManager mgr(nullptr, options);
  const auto id = mgr.Submit(Spec("file-c", 1, 4096)).value();
  CHECK_EQ(StartedOk(mgr), id);

  CHECK_EQ(NextOk(mgr, id).attempt, static_cast<std::uint32_t>(1));
  CHECK_TRUE(static_cast<bool>(mgr.OnBlock(id, 0, false, "tcp", "connect refused")));
  auto status = mgr.Query(id);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kRunning));

  CHECK_EQ(NextOk(mgr, id).attempt, static_cast<std::uint32_t>(2));
  CHECK_TRUE(static_cast<bool>(mgr.OnBlock(id, 0, false, "tcp", "connect refused")));
  status = mgr.Query(id);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kFailed));
  CHECK_EQ(status->failure, std::string("connect refused"));
  CHECK_EQ(status->inflight, static_cast<std::uint32_t>(0));
  CHECK_EQ(mgr.stats().failed, static_cast<std::uint64_t>(1));
  CHECK_EQ(mgr.stats().blocks_retried, static_cast<std::uint64_t>(1));  // 只有第一次失败进了重试

  auto late = mgr.OnBlock(id, 0, true, "tcp");
  CHECK_EQ(late.error(), UV_EINVAL);
  CHECK_EQ(mgr.stats().blocks_rejected, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 5. 断点跳过：已 Sealed 的块在 Submit 时直接算完成
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, sealed_blocks_are_skipped_at_submit) {
  StoreFixture fixture("skip");
  fixture.SealBlock(10);
  fixture.SealBlock(12);

  deploy::TaskManager mgr(fixture.store.get());
  const auto id = mgr.Submit(Spec("file-d", 4, 100, /*first=*/10)).value();
  auto status = mgr.Query(id);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kPending));
  CHECK_EQ(status->blocks_skipped, static_cast<std::uint32_t>(2));
  CHECK_EQ(status->bytes_done, static_cast<std::uint64_t>(200));
  CHECK_EQ(mgr.stats().blocks_skipped, static_cast<std::uint64_t>(2));

  CHECK_EQ(StartedOk(mgr), id);
  const deploy::BlockRequest first = NextOk(mgr, id);
  CHECK_EQ(first.group, static_cast<Group>(11));
  const deploy::BlockRequest second = NextOk(mgr, id);
  CHECK_EQ(second.group, static_cast<Group>(13));
  auto none = mgr.NextBlock(id);
  CHECK_EQ(none.error(), UV_EOF);

  Complete(mgr, id, 11);
  Complete(mgr, id, 13);
  status = mgr.Query(id);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kSuccess));
  CHECK_EQ(status->blocks_done, static_cast<std::uint32_t>(2));
  CHECK_EQ(status->blocks_skipped, static_cast<std::uint32_t>(2));
  CHECK_EQ(status->bytes_done, static_cast<std::uint64_t>(400));
}

// ---------------------------------------------------------------------------
// 6. 所有块都已 Sealed：提交即成功，不占并发名额
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, fully_sealed_task_succeeds_without_starting) {
  StoreFixture fixture("alldone");
  fixture.SealBlock(20);
  fixture.SealBlock(21);

  deploy::TaskManager mgr(fixture.store.get());
  const auto id = mgr.Submit(Spec("file-e", 2, 64, /*first=*/20)).value();
  auto status = mgr.Query(id);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kSuccess));
  CHECK_EQ(status->blocks_skipped, static_cast<std::uint32_t>(2));
  CHECK_EQ(status->bytes_done, static_cast<std::uint64_t>(128));
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(0));
  CHECK_FALSE(mgr.StartNext().has_value());
}

// ---------------------------------------------------------------------------
// 7. 取消回收：名额归还、在途作废、迟到回执被拒；被拒的任务随后能启动
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, cancel_releases_resources_and_rejects_late_callbacks) {
  resource::Options registry_options;
  registry_options.kinds[resource::Index(resource::Kind::kConnection)] = resource::Limits{0, 1};
  resource::Registry registry(registry_options);

  deploy::TaskManager mgr(nullptr, deploy::TaskManagerOptions{}, &registry);
  const auto t1 = mgr.Submit(Spec("file-f", 2, 100)).value();
  const auto t2 = mgr.Submit(Spec("file-g", 1, 100)).value();

  CHECK_EQ(StartedOk(mgr), t1);
  CHECK_EQ(registry.Current(resource::Kind::kConnection), static_cast<std::uint64_t>(1));
  CHECK_EQ(registry.Tagged(resource::Kind::kConnection, "file-f"), static_cast<std::uint64_t>(1));

  // 名额被 t1 占着：t2 启动不了，留在 pending，并记一次 denied_resource。
  CHECK_FALSE(mgr.StartNext().has_value());
  CHECK_EQ(mgr.stats().denied_resource, static_cast<std::uint64_t>(1));
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(1));

  const deploy::BlockRequest request = NextOk(mgr, t1);
  CHECK_EQ(request.group, static_cast<Group>(0));

  CHECK_TRUE(static_cast<bool>(mgr.Cancel(t1)));
  auto status = mgr.Query(t1);
  CHECK_EQ(static_cast<int>(status->state), static_cast<int>(deploy::TaskState::kCancelled));
  CHECK_EQ(status->failure, std::string("cancelled"));
  CHECK_EQ(status->inflight, static_cast<std::uint32_t>(0));
  CHECK_EQ(registry.Current(resource::Kind::kConnection), static_cast<std::uint64_t>(0));
  CHECK_EQ(registry.Tagged(resource::Kind::kConnection, "file-f"), static_cast<std::uint64_t>(0));

  // 取消后：再取消是幂等的；取块、迟到回执都被拒且不改状态。
  CHECK_TRUE(static_cast<bool>(mgr.Cancel(t1)));
  auto block_after = mgr.NextBlock(t1);
  CHECK_EQ(block_after.error(), UV_EINVAL);
  auto late = mgr.OnBlock(t1, 0, true, "kcp");
  CHECK_EQ(late.error(), UV_EINVAL);
  CHECK_EQ(mgr.stats().cancelled, static_cast<std::uint64_t>(1));
  CHECK_EQ(mgr.RunningCount(), static_cast<std::size_t>(0));

  // 名额空出来了：t2 现在能启动；跑完归还名额。
  CHECK_EQ(StartedOk(mgr), t2);
  CHECK_EQ(registry.Current(resource::Kind::kConnection), static_cast<std::uint64_t>(1));
  const deploy::BlockRequest r2 = NextOk(mgr, t2);
  Complete(mgr, t2, r2.group);
  CHECK_EQ(registry.Current(resource::Kind::kConnection), static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 8. 状态机单向门：取消 pending 合法；取消 success/failed 被拒
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, state_machine_rejects_illegal_transitions) {
  deploy::TaskManagerOptions options;
  options.max_running = 1;
  deploy::TaskManager mgr(nullptr, options);

  auto missing = mgr.Query(999);
  CHECK_EQ(missing.error(), UV_ENOENT);
  auto cancel_missing = mgr.Cancel(999);
  CHECK_EQ(cancel_missing.error(), UV_ENOENT);
  auto next_missing = mgr.NextBlock(999);
  CHECK_EQ(next_missing.error(), UV_ENOENT);

  const auto first = mgr.Submit(Spec("first", 1, 1)).value();    // id 1，优先级 0
  const auto second = mgr.Submit(Spec("second", 1, 1)).value();  // id 2，优先级 0

  // 同优先级按提交序：先启动 id 小的 first。
  CHECK_EQ(StartedOk(mgr), first);
  CHECK_FALSE(mgr.StartNext().has_value());  // max_running = 1

  // pending 的任务可以直接取消（不需要先启动）。
  CHECK_TRUE(static_cast<bool>(mgr.Cancel(second)));
  CHECK_EQ(static_cast<int>(mgr.Query(second)->state),
           static_cast<int>(deploy::TaskState::kCancelled));
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(0));

  // running 的跑完 → success；此后取消是非法转移。
  const deploy::BlockRequest request = NextOk(mgr, first);
  Complete(mgr, first, request.group);
  CHECK_EQ(static_cast<int>(mgr.Query(first)->state),
           static_cast<int>(deploy::TaskState::kSuccess));
  CHECK_EQ(mgr.Cancel(first).error(), UV_EINVAL);
  CHECK_EQ(static_cast<int>(mgr.Query(first)->state),
           static_cast<int>(deploy::TaskState::kSuccess));  // 状态没被改坏

  // pending 与 running 都空：启动返回空而不是崩。
  CHECK_FALSE(mgr.StartNext().has_value());
  CHECK_EQ(mgr.Tasks().size(), static_cast<std::size_t>(2));
}

// ---------------------------------------------------------------------------
// 9. 进度上报：seq 单调、重试同 seq、指数退避、旧回执无效
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, reports_carry_seq_and_back_off_exponentially) {
  deploy::TaskManagerOptions options;
  options.report_backoff_base_nanos = 100;
  options.report_backoff_max_nanos = 1000;
  deploy::TaskManager mgr(nullptr, options);
  const auto id = mgr.Submit(Spec("report-1", 2, 1000)).value();

  CHECK_FALSE(mgr.NextReport(0).has_value());  // 还没开始，没有要上报的
  CHECK_FALSE(mgr.HasPendingReport());

  CHECK_EQ(StartedOk(mgr), id);
  Complete(mgr, id, NextOk(mgr, id).group);

  auto report = mgr.NextReport(0);
  CHECK_TRUE(report.has_value());
  CHECK_EQ(report->seq, static_cast<std::uint64_t>(1));
  CHECK_EQ(report->attempts, static_cast<std::uint32_t>(0));
  CHECK_EQ(report->blocks_done, static_cast<std::uint32_t>(1));
  CHECK_EQ(report->blocks_total, static_cast<std::uint32_t>(2));
  CHECK_EQ(report->bytes_done, static_cast<std::uint64_t>(1000));
  CHECK_EQ(report->task, id);
  CHECK_EQ(mgr.PendingReportSeq(), static_cast<std::uint64_t>(1));

  // 第一次失败 → 退避 100ns：50 时取不到，100 时能取到同一条（seq 不变，attempts=1）。
  CHECK_TRUE(static_cast<bool>(mgr.OnReport(1, /*ok=*/false, 0)));
  CHECK_EQ(mgr.ReportAttempts(), static_cast<std::uint32_t>(1));
  CHECK_FALSE(mgr.NextReport(50).has_value());
  auto retry = mgr.NextReport(100);
  CHECK_TRUE(retry.has_value());
  CHECK_EQ(retry->seq, static_cast<std::uint64_t>(1));
  CHECK_EQ(retry->attempts, static_cast<std::uint32_t>(1));

  // 第二次失败 → 退避翻倍（200ns）：250 取不到，300 取到，attempts=2。
  CHECK_TRUE(static_cast<bool>(mgr.OnReport(1, false, 100)));
  CHECK_FALSE(mgr.NextReport(250).has_value());
  auto retry2 = mgr.NextReport(300);
  CHECK_TRUE(retry2.has_value());
  CHECK_EQ(retry2->attempts, static_cast<std::uint32_t>(2));
  CHECK_EQ(mgr.stats().reports_failed, static_cast<std::uint64_t>(2));

  // 成功 → 未确认清空；此时没有新进度，就取不到东西。
  CHECK_TRUE(static_cast<bool>(mgr.OnReport(1, /*ok=*/true, 300)));
  CHECK_FALSE(mgr.HasPendingReport());
  CHECK_EQ(mgr.stats().reports_acked, static_cast<std::uint64_t>(1));
  CHECK_FALSE(mgr.NextReport(300).has_value());

  // 第二块完成 → 新 seq=2，内容是最新状态（两块都完成、任务 success）。
  Complete(mgr, id, NextOk(mgr, id).group);
  auto final_report = mgr.NextReport(400);
  CHECK_TRUE(final_report.has_value());
  CHECK_EQ(final_report->seq, static_cast<std::uint64_t>(2));
  CHECK_EQ(final_report->blocks_done, static_cast<std::uint32_t>(2));
  CHECK_EQ(static_cast<int>(final_report->state),
           static_cast<int>(deploy::TaskState::kSuccess));

  // 旧 seq 的回执（1）不能清掉当前未确认的 seq（2）；未知 seq 一律 UV_EINVAL。
  CHECK_EQ(mgr.OnReport(1, true, 400).error(), UV_EINVAL);
  CHECK_EQ(mgr.OnReport(999, true, 400).error(), UV_EINVAL);
  CHECK_EQ(mgr.PendingReportSeq(), static_cast<std::uint64_t>(2));
  CHECK_TRUE(static_cast<bool>(mgr.OnReport(2, true, 400)));
}

// ---------------------------------------------------------------------------
// 10. 提交校验：空 file_id、零块、块号区间回绕
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, submit_validates_the_spec) {
  deploy::TaskManager mgr(nullptr);

  auto empty_id = mgr.Submit(Spec("", 1, 10));
  CHECK_EQ(empty_id.error(), UV_EINVAL);

  auto zero_blocks = mgr.Submit(Spec("zero", 0, 10));
  CHECK_EQ(zero_blocks.error(), UV_EINVAL);

  auto wrap = mgr.Submit(Spec("wrap", 2, 10, /*first=*/0xFFFFFFFFu));
  CHECK_EQ(wrap.error(), UV_EINVAL);

  // 正好顶到最后一个块号是合法的。
  auto edge = mgr.Submit(Spec("edge", 2, 10, /*first=*/0xFFFFFFFEu));
  CHECK_TRUE(static_cast<bool>(edge));
  const auto ok = mgr.Submit(Spec("ok", 1, 10));
  CHECK_TRUE(static_cast<bool>(ok));
  CHECK_EQ(*ok, static_cast<deploy::TaskId>(2));  // 被拒的提交不占 id
  CHECK_EQ(mgr.PendingCount(), static_cast<std::size_t>(2));

  // 优先级不影响合法性；block_size 为 0 只是进度不涨，不拦。
  deploy::TaskSpec no_size = Spec("no-size", 1, 0, 0, -5);
  CHECK_TRUE(static_cast<bool>(mgr.Submit(no_size)));
}

// ---------------------------------------------------------------------------
// 11. 上报与任务解耦：任务取消也要上报（终态要能推出去）
// ---------------------------------------------------------------------------

UVPP_TEST(deploy_task, cancel_is_reported_as_a_terminal_state) {
  deploy::TaskManager mgr(nullptr);
  const auto id = mgr.Submit(Spec("cancel-me", 3, 10)).value();
  CHECK_EQ(StartedOk(mgr), id);
  Complete(mgr, id, NextOk(mgr, id).group);
  CHECK_TRUE(static_cast<bool>(mgr.Cancel(id)));

  auto report = mgr.NextReport(0);
  CHECK_TRUE(report.has_value());
  CHECK_EQ(static_cast<int>(report->state), static_cast<int>(deploy::TaskState::kCancelled));
  CHECK_EQ(report->failure, std::string("cancelled"));
  CHECK_EQ(report->blocks_done, static_cast<std::uint32_t>(1));
  CHECK_EQ(report->blocks_total, static_cast<std::uint32_t>(3));
}
