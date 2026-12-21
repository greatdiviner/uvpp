// Machine facts: paths, environment, CPUs, memory - what a service logs at boot.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>

int main() {
  std::string host;
  std::string home;
  std::string tmp;
  std::string exe;
  std::string cwd;
  uvpp::Uname uname;

  uvpp::Hostname(&host);
  uvpp::Homedir(&home);
  uvpp::Tmpdir(&tmp);
  uvpp::ExePath(&exe);
  uvpp::Cwd(&cwd);
  uvpp::GetUname(&uname);

  std::printf("host      %s\n", host.c_str());
  std::printf("uname     %s %s (%s) %s\n", uname.sysname.c_str(), uname.release.c_str(),
              uname.version.c_str(), uname.machine.c_str());
  std::printf("pid       %d (parent %d)\n", uvpp::Pid(), uvpp::Ppid());
  std::printf("exe       %s\n", exe.c_str());
  std::printf("cwd       %s\n", cwd.c_str());
  std::printf("home      %s\n", home.c_str());
  std::printf("tmp       %s\n", tmp.c_str());

  // AvailableParallelism() is the number to size a LoopPool with: it already
  // honours cgroup quotas and affinity, which the logical CPU count does not.
  std::printf("cpus      %d usable\n", uvpp::AvailableParallelism());

  std::vector<uvpp::Cpu> cpus;
  if (uvpp::CpuInfo(&cpus) == 0 && !cpus.empty()) {
    const uvpp::Cpu& first = cpus.front();
    std::printf("cpu[0]    %s @ %d MHz, idle %llu ms\n", first.model.c_str(), first.speed_mhz,
                static_cast<unsigned long long>(first.times.idle));
  }

  double uptime = 0;
  double load[3] = {0, 0, 0};
  std::uint64_t rss = 0;
  uvpp::Uptime(&uptime);
  uvpp::LoadAvg(load);
  uvpp::ResidentSetMemory(&rss);
  std::printf("uptime    %.0f s, load %.2f %.2f %.2f, rss %.1f MiB\n", uptime, load[0], load[1],
              load[2], static_cast<double>(rss) / (1024.0 * 1024.0));

  std::vector<std::pair<std::string, std::string>> env;
  if (uvpp::Environment(&env) == 0) {
    std::printf("env       %zu variables\n", env.size());
  }
  return 0;
}
