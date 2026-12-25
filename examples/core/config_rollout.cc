// 配置快照热更新、灰度表达式与回滚演示（v3.55）。
// SPDX-License-Identifier: MIT
#include <cstdio>

#include <uvpp/core/config.h>

int main() {
  using namespace uvpp::config;
  SnapshotStore store;
  Snapshot v1;
  v1.version = 1;
  v1.gray = "canary";
  v1.values = {{"timeout_ms", "1000"}, {"cc", "cubic"}};
  auto first = store.Apply(v1.Serialize());
  if (!first) {
    std::fprintf(stderr, "apply v1 failed: %d\n", first.error());
    return 1;
  }

  Snapshot v2;
  v2.version = 2;
  v2.gray = "canary || region=cn-xa";
  v2.values = {{"timeout_ms", "1500"}, {"cc", "bbr"}};
  auto second = store.Apply(v2.Serialize());
  if (!second) {
    std::fprintf(stderr, "apply v2 failed: %d\n", second.error());
    return 1;
  }

  Attributes canary{{"canary", "1"}};
  Attributes normal{{"region", "cn-sh"}};
  std::printf("v%llu timeout=%s gray(canary)=%d gray(normal)=%d\n",
              static_cast<unsigned long long>(store.Current()->version),
              store.Current()->Find("timeout_ms")->c_str(),
              store.Current()->Matches(canary) ? 1 : 0,
              store.Current()->Matches(normal) ? 1 : 0);

  auto rolled = store.Rollback();
  if (!rolled) {
    std::fprintf(stderr, "rollback failed: %d\n", rolled.error());
    return 1;
  }
  std::printf("rolled back to v%llu cc=%s history=%zu rejected=%llu\n",
              static_cast<unsigned long long>(store.Current()->version),
              store.Current()->Find("cc")->c_str(), store.HistoryDepth(),
              static_cast<unsigned long long>(store.Rejected()));
  return 0;
}
