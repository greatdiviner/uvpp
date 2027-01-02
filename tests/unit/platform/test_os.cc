// Machine facts: paths, environment, uname, cpu, memory.
//
// SPDX-License-Identifier: MIT

#include <cerrno>
#include <csignal>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "test_framework.h"
#include "test_support.h"

namespace {

bool IsAbsolutePath(const std::string& path) {
  if (path.empty()) {
    return false;
  }
#if defined(_WIN32)
  const bool drive = path.size() >= 3 && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
  const bool unc = path.size() >= 2 && path[0] == '\\' && path[1] == '\\';
  return drive || unc;
#else
  return path[0] == '/';
#endif
}

/// tmpdir may or may not come back with a trailing separator depending on the
/// platform; compare the normalised forms.
std::string NormalizeDir(std::string path) {
  while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
    path.pop_back();
  }
  return path;
}

}  // namespace

UVPP_TEST(os, hostname_and_uname_describe_this_machine) {
  std::string host;
  CHECK_EQ(uvpp::Hostname(&host), 0);
  CHECK_FALSE(host.empty());

  uvpp::Uname info;
  CHECK_EQ(uvpp::GetUname(&info), 0);
  CHECK_FALSE(info.sysname.empty());
  CHECK_FALSE(info.machine.empty());
#if defined(__linux__)
  CHECK_EQ(info.sysname, std::string("Linux"));
#elif defined(__APPLE__)
  CHECK_EQ(info.sysname, std::string("Darwin"));
#endif
}

UVPP_TEST(os, standard_directories_are_absolute) {
  std::string home;
  std::string tmp;
  std::string exe;
  std::string cwd;
  CHECK_EQ(uvpp::Homedir(&home), 0);
  CHECK_TRUE(IsAbsolutePath(home));
  CHECK_EQ(uvpp::Tmpdir(&tmp), 0);
  CHECK_TRUE(IsAbsolutePath(tmp));
  CHECK_EQ(uvpp::ExePath(&exe), 0);
  CHECK_TRUE(IsAbsolutePath(exe));
  CHECK_EQ(uvpp::Cwd(&cwd), 0);
  CHECK_TRUE(IsAbsolutePath(cwd));
  // The test binary is the running executable, so the name has to appear in it.
  CHECK_TRUE(exe.find("uvpp_tests") != std::string::npos);
}

UVPP_TEST(os, chdir_round_trip_leaves_the_process_where_it_was) {
  std::string before;
  CHECK_EQ(uvpp::Cwd(&before), 0);
  std::string tmp;
  CHECK_EQ(uvpp::Tmpdir(&tmp), 0);

  CHECK_EQ(uvpp::Chdir(tmp), 0);
  std::string inside;
  CHECK_EQ(uvpp::Cwd(&inside), 0);
  CHECK_EQ(NormalizeDir(inside), NormalizeDir(tmp));

  // Restore before asserting anything else, so a failure cannot poison later
  // cases that rely on relative paths.
  CHECK_EQ(uvpp::Chdir(before), 0);
  std::string after;
  CHECK_EQ(uvpp::Cwd(&after), 0);
  CHECK_EQ(NormalizeDir(after), NormalizeDir(before));

  CHECK_EQ(uvpp::Chdir(""), UV_EINVAL);
}

UVPP_TEST(os, environment_round_trip_distinguishes_unset_from_empty) {
  const std::string name = "UVPP_TEST_ENV_VAR";
  CHECK_EQ(uvpp::UnsetEnv(name), 0);

  std::string value = "sentinel";
  CHECK_EQ(uvpp::GetEnv(name, &value), UV_ENOENT);  // unset, and not "empty"
  CHECK_EQ(value, std::string("sentinel"));        // untouched on failure

  CHECK_EQ(uvpp::SetEnv(name, "42"), 0);
  CHECK_EQ(uvpp::GetEnv(name, &value), 0);
  CHECK_EQ(value, std::string("42"));

  CHECK_EQ(uvpp::SetEnv(name, ""), 0);  // empty is a value, not a removal
  value = "sentinel";
  CHECK_EQ(uvpp::GetEnv(name, &value), 0);
  CHECK_EQ(value, std::string(""));

  CHECK_EQ(uvpp::UnsetEnv(name), 0);
  CHECK_EQ(uvpp::GetEnv(name, &value), UV_ENOENT);

  CHECK_EQ(uvpp::SetEnv("", "x"), UV_EINVAL);
}

UVPP_TEST(os, environment_snapshot_contains_what_we_just_set) {
  const std::string name = "UVPP_TEST_ENV_SNAPSHOT";
  CHECK_EQ(uvpp::SetEnv(name, "snapshot"), 0);

  std::vector<std::pair<std::string, std::string>> vars;
  CHECK_EQ(uvpp::Environment(&vars), 0);
  CHECK_GE(vars.size(), static_cast<std::size_t>(1));

  bool found = false;
  for (const auto& var : vars) {
    if (var.first == name) {
      found = var.second == "snapshot";
    }
  }
  CHECK_TRUE(found);
  CHECK_EQ(uvpp::UnsetEnv(name), 0);
}

UVPP_TEST(os, cpu_info_and_parallelism_are_consistent) {
  const int parallelism = uvpp::AvailableParallelism();
  CHECK_GE(parallelism, 1);

  std::vector<uvpp::Cpu> cpus;
  CHECK_EQ(uvpp::CpuInfo(&cpus), 0);
  CHECK_GE(cpus.size(), static_cast<std::size_t>(1));
  for (const uvpp::Cpu& cpu : cpus) {
    // idle time accumulates on every platform we support; a fresh boot is still
    // non-zero after the first tick.
    CHECK_TRUE(cpu.times.idle + cpu.times.user + cpu.times.sys > 0);
    CHECK_GE(cpu.speed_mhz, 0);
  }
  // Parallelism is a cgroup/affinity-aware count, so it never exceeds the
  // logical CPU count.
  CHECK_GE(static_cast<int>(cpus.size()), parallelism);
}

UVPP_TEST(os, uptime_load_and_rss_are_plausible) {
  double uptime = 0;
  CHECK_EQ(uvpp::Uptime(&uptime), 0);
  CHECK_TRUE(uptime > 0);

  double load[3] = {-1, -1, -1};
  CHECK_EQ(uvpp::LoadAvg(load), 0);
  for (double value : load) {
    CHECK_TRUE(value >= 0);
  }
#if defined(_WIN32)
  CHECK_TRUE(load[0] == 0.0);  // libuv has no load average on Windows
#endif

  std::uint64_t rss = 0;
  CHECK_EQ(uvpp::ResidentSetMemory(&rss), 0);
  CHECK_TRUE(rss > 0);
}

UVPP_TEST(os, pid_and_ppid_are_live_numbers) {
  const int pid = uvpp::Pid();
  const int ppid = uvpp::Ppid();
  CHECK_TRUE(pid > 0);
#if !defined(_WIN32)
  CHECK_TRUE(ppid > 0);
  CHECK_TRUE(ppid != pid);
#endif
}

UVPP_TEST(os, null_and_empty_arguments_are_refused) {
  CHECK_EQ(uvpp::Hostname(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::GetUname(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::CpuInfo(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::Environment(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::Uptime(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::ResidentSetMemory(nullptr), UV_EINVAL);
  CHECK_EQ(uvpp::GetEnv("", nullptr), UV_EINVAL);
  std::string value;
  CHECK_EQ(uvpp::GetEnv("", &value), UV_EINVAL);
}

/// SIGPIPE 的默认处置会把"对端已经走掉"这种日常情况变成进程死亡——`uvppd` 在 QUIC
/// 竞速压测里就是这么消失的（`EXIT=141`，一行日志都没有）。这条用例同时验两面：
/// 处置确实变成 SIG_IGN，且真的写到一个已关闭的对端上时拿到的是错误而不是信号。
///
/// 注意：这里改的是**本进程**的处置，之后不会被恢复——这正是 `IgnoreSigPipe()` 的语义，
/// 也是服务端的正确用法（一次，启动时）。
UVPP_TEST(os, ignore_sig_pipe_turns_a_dead_peer_into_an_error) {
  CHECK_EQ(uvpp::IgnoreSigPipe(), 0);
  CHECK_EQ(uvpp::IgnoreSigPipe(), 0);  // 幂等
#if !defined(_WIN32)
  struct sigaction current {};
  CHECK_EQ(::sigaction(SIGPIPE, nullptr, &current), 0);
  CHECK_TRUE(current.sa_handler == SIG_IGN);

  int fds[2] = {-1, -1};
  CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
  ::close(fds[1]);  // 对端走掉
  const char byte = 'x';
  const ssize_t written = ::write(fds[0], &byte, 1);
  CHECK_TRUE(written < 0);
  CHECK_TRUE(errno == EPIPE || errno == ECONNRESET);
  ::close(fds[0]);
#endif
}
