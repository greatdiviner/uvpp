// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {

/// `uv_os_uname`: what kernel we are on.
///
/// A value type - no allocation to free, no handle. On Windows libuv fills these
/// in from the version APIs, so |release| looks like "10.0.19045" rather than a
/// POSIX kernel version; treat the strings as opaque.
struct Uname {
  std::string sysname;   ///< "Linux", "Darwin", "Windows_NT"
  std::string release;   ///< kernel release / Windows build
  std::string version;   ///< kernel build string
  std::string machine;   ///< "x86_64", "arm64", "aarch64"
};

/// CPU time counters, in the same units `uv_cpu_info` reports (milliseconds).
struct CpuTimes {
  std::uint64_t user = 0;
  std::uint64_t nice = 0;
  std::uint64_t sys = 0;
  std::uint64_t idle = 0;
  std::uint64_t irq = 0;
};

/// One logical CPU, as `uv_cpu_info` reports it.
struct Cpu {
  std::string model;      ///< may be empty on some platforms
  int speed_mhz = 0;      ///< 0 when the OS does not report it
  CpuTimes times;         ///< cumulative since boot
};

/// Facts about the machine, all queried on demand (no loop, no handle, any
/// thread). Every function returns 0 or a negative libuv code; the string
/// out-parameters are only written on success, so a failed call never hands back
/// a half-filled value.
///
///     std::string exe;
///     if (uvpp::ExePath(&exe) == 0) { ... }

/// "host-01" - what a service would put in its startup log.
UVPP_API int Hostname(std::string* out);
/// Makes "the peer is gone" a normal write error (`UV_EPIPE`) instead of a fatal
/// `SIGPIPE` that kills the process.
///
/// A server that writes to a socket whose peer already closed is the ordinary
/// case, not an exceptional one - a client that abandons a handshake, a browser
/// tab that navigates away, a proxy that drops. On POSIX the default `SIGPIPE`
/// disposition turns every such write into process death, which is how a
/// long-running daemon disappears with no log line at all.
///
/// Every long-running service should call this once at startup, before it
/// accepts anything. Idempotent, process-wide, and never restores the old
/// disposition. Windows has no `SIGPIPE`; there it just returns 0.
UVPP_API int IgnoreSigPipe() noexcept;
/// The current user's home directory.
UVPP_API int Homedir(std::string* out);
/// A directory for temporary files (`$TMPDIR`, `/tmp`, `%TEMP%`).
UVPP_API int Tmpdir(std::string* out);
/// Absolute path of the running executable (Linux: `/proc/self/exe`, so it is
/// already resolved through symlinks).
UVPP_API int ExePath(std::string* out);
/// Absolute path of the working directory.
UVPP_API int Cwd(std::string* out);
/// Changes the *process* working directory. Global state - do not call it from a
/// library thread while another thread may be resolving relative paths.
UVPP_API int Chdir(const std::string& dir);

/// Reads an environment variable. Returns `UV_ENOENT` when it is not set (an
/// empty value and an unset variable are two different answers).
UVPP_API int GetEnv(const std::string& name, std::string* out);
/// Writes one variable for this process (and any child spawned later).
UVPP_API int SetEnv(const std::string& name, const std::string& value);
/// Removes one variable.
UVPP_API int UnsetEnv(const std::string& name);
/// A snapshot of the whole environment, as name/value pairs.
UVPP_API int Environment(std::vector<std::pair<std::string, std::string>>* out);

/// `uv_os_uname`.
UVPP_API int GetUname(Uname* out);

/// Number of CPUs the process may actually use: honours cgroup quotas and
/// affinity masks where libuv can see them, so it is the right number for sizing
/// a `LoopPool`, not `CpuInfo().size()`.
/// Falls back to the logical CPU count on libuv < 1.44.
UVPP_API int AvailableParallelism();

/// Per-logical-CPU model/speed/time counters.
UVPP_API int CpuInfo(std::vector<Cpu>* out);

/// Seconds since boot.
UVPP_API int Uptime(double* seconds);
/// 1/5/15 minute load averages. Windows has no such notion: libuv reports zeros.
UVPP_API int LoadAvg(double out[3]);
/// Resident set size in bytes (what the process actually holds in RAM).
UVPP_API int ResidentSetMemory(std::uint64_t* bytes);

/// Process ids. Not error-code shaped: they cannot fail.
UVPP_API int Pid();
UVPP_API int Ppid();

}  // namespace uvpp
