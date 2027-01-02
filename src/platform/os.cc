// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/os.h>

#include <csignal>
#include <cstring>
#include <string>
#include <vector>

namespace uvpp {
namespace {

/// libuv's "get a string into (buffer, size)" calls all behave the same way: pass
/// a buffer and its capacity, get UV_ENOBUFS back with the required size when it
/// did not fit. One growth loop instead of eight copies of it.
///
/// Start at 256 bytes because paths, hostnames and home directories are almost
/// always shorter, and grow exactly to *reported* size plus one for the NUL.
template <typename Fn>
int GetString(Fn&& fn, std::string* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  std::size_t size = 256;
  std::string buffer(size, '\0');
  int rc = fn(buffer.data(), &size);
  if (rc == UV_ENOBUFS) {
    // |size| now holds the required capacity, NUL included.
    buffer.assign(size, '\0');
    rc = fn(buffer.data(), &size);
  }
  if (rc != 0) {
    return rc;
  }
  // Some platforms report the length without the NUL, some with it: trust the
  // terminator rather than the count.
  out->assign(buffer.c_str(), std::strlen(buffer.c_str()));
  return 0;
}

int HostnameThunk(char* buffer, std::size_t* size) {
  return uv_os_gethostname(buffer, size);
}
int HomedirThunk(char* buffer, std::size_t* size) { return uv_os_homedir(buffer, size); }
int TmpdirThunk(char* buffer, std::size_t* size) { return uv_os_tmpdir(buffer, size); }
int ExePathThunk(char* buffer, std::size_t* size) { return uv_exepath(buffer, size); }
int CwdThunk(char* buffer, std::size_t* size) { return uv_cwd(buffer, size); }

}  // namespace

int Hostname(std::string* out) { return GetString(HostnameThunk, out); }
int Homedir(std::string* out) { return GetString(HomedirThunk, out); }
int Tmpdir(std::string* out) { return GetString(TmpdirThunk, out); }
int ExePath(std::string* out) { return GetString(ExePathThunk, out); }
int Cwd(std::string* out) { return GetString(CwdThunk, out); }

int Chdir(const std::string& dir) {
  if (dir.empty()) {
    return UV_EINVAL;
  }
  return uv_chdir(dir.c_str());
}

int GetEnv(const std::string& name, std::string* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  if (name.empty()) {
    return UV_EINVAL;
  }
  return GetString([&name](char* buffer, std::size_t* size) {
    return uv_os_getenv(name.c_str(), buffer, size);
  }, out);
}

int SetEnv(const std::string& name, const std::string& value) {
  if (name.empty()) {
    return UV_EINVAL;
  }
  return uv_os_setenv(name.c_str(), value.c_str());
}

int UnsetEnv(const std::string& name) {
  if (name.empty()) {
    return UV_EINVAL;
  }
  return uv_os_unsetenv(name.c_str());
}

int Environment(std::vector<std::pair<std::string, std::string>>* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  uv_env_item_t* items = nullptr;
  int count = 0;
  const int rc = uv_os_environ(&items, &count);
  if (rc != 0) {
    return rc;
  }
  std::vector<std::pair<std::string, std::string>> fresh;
  if (items != nullptr && count > 0) {
    fresh.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
      const uv_env_item_t& item = items[i];
      fresh.emplace_back(item.name != nullptr ? item.name : "",
                         item.value != nullptr ? item.value : "");
    }
  }
  uv_os_free_environ(items, count);
  *out = std::move(fresh);
  return 0;
}

int GetUname(Uname* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  uv_utsname_t native{};
  const int rc = uv_os_uname(&native);
  if (rc != 0) {
    return rc;
  }
  out->sysname = native.sysname;
  out->release = native.release;
  out->version = native.version;
  out->machine = native.machine;
  return 0;
}

int AvailableParallelism() {
#if UV_VERSION_HEX >= 0x012C00  // 1.44
  const unsigned int count = uv_available_parallelism();
  return count > 0 ? static_cast<int>(count) : 1;
#else
  uv_cpu_info_t* infos = nullptr;
  int count = 0;
  if (uv_cpu_info(&infos, &count) != 0) {
    return 1;
  }
  uv_free_cpu_info(infos, count);
  return count > 0 ? count : 1;
#endif
}

int CpuInfo(std::vector<Cpu>* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  uv_cpu_info_t* infos = nullptr;
  int count = 0;
  const int rc = uv_cpu_info(&infos, &count);
  if (rc != 0) {
    return rc;
  }
  std::vector<Cpu> fresh;
  if (infos != nullptr && count > 0) {
    fresh.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
      const uv_cpu_info_t& info = infos[i];
      Cpu cpu;
      if (info.model != nullptr) {
        cpu.model = info.model;
      }
      cpu.speed_mhz = info.speed;
      cpu.times.user = info.cpu_times.user;
      cpu.times.nice = info.cpu_times.nice;
      cpu.times.sys = info.cpu_times.sys;
      cpu.times.idle = info.cpu_times.idle;
      cpu.times.irq = info.cpu_times.irq;
      fresh.push_back(std::move(cpu));
    }
  }
  uv_free_cpu_info(infos, count);
  *out = std::move(fresh);
  return 0;
}

int Uptime(double* seconds) {
  if (seconds == nullptr) {
    return UV_EINVAL;
  }
  return uv_uptime(seconds);
}

int LoadAvg(double out[3]) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  uv_loadavg(out);
  return 0;
}

int ResidentSetMemory(std::uint64_t* bytes) {
  if (bytes == nullptr) {
    return UV_EINVAL;
  }
  std::size_t rss = 0;
  const int rc = uv_resident_set_memory(&rss);
  if (rc != 0) {
    return rc;
  }
  *bytes = static_cast<std::uint64_t>(rss);
  return 0;
}

int Pid() { return static_cast<int>(uv_os_getpid()); }
int Ppid() { return static_cast<int>(uv_os_getppid()); }

int IgnoreSigPipe() noexcept {
#if defined(_WIN32)
  // Windows has no SIGPIPE: writes to a closed socket surface as WSAECONNRESET.
  return 0;
#else
  struct sigaction action {};
  action.sa_handler = SIG_IGN;
  // Do not block anything: this is a disposition change, not a handler that
  // needs a mask.
  (void)::sigemptyset(&action.sa_mask);
  action.sa_flags = 0;
  if (::sigaction(SIGPIPE, &action, nullptr) != 0) return UV_EINVAL;
  return 0;
#endif
}

}  // namespace uvpp
