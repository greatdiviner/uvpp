// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uvpp/core/handle.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {

class Loop;
class Pipe;

template <class T>
class Task;

/// How a child process ended. `signal` is 0 for a normal exit, and the POSIX
/// signal number when the child was killed by one (Windows reports the
/// TerminateProcess code as `code` with `signal == 0`).
struct ExitStatus {
  std::int64_t code = 0;
  int signal = 0;

  bool Exited() const noexcept { return signal == 0; }
  bool Signaled() const noexcept { return signal != 0; }
  bool Ok() const noexcept { return signal == 0 && code == 0; }
  /// "exit 0" / "signal 15" - one line for logs.
  std::string ToString() const;
};

/// What to do with one of the child's standard streams.
enum class StdioMode {
  kInherit,      ///< share our own descriptor (the child writes to our console)
  kIgnore,       ///< /dev/null
  kCreatePipe,   ///< a pipe we own: `StdinPipe()`/`StdoutPipe()`/`StderrPipe()`
};

/// Everything `uv_spawn` takes, as values.
struct ProcessOptions {
  /// The program to run. No PATH search: libuv calls execvp()/CreateProcess()
  /// with exactly this string, so use "sh"/"cmd" for shell one-liners.
  std::string file;
  /// argv **without** the program name: `{"-c", "echo hi"}`. uvpp prepends
  /// `file` as argv[0] (libuv requires argv[0] to exist).
  std::vector<std::string> args;
  /// Extra environment variables. Empty means "inherit the parent's environment";
  /// a non-empty list **replaces** it, so pass what the child needs.
  std::vector<std::pair<std::string, std::string>> env;
  /// Working directory; empty inherits ours.
  std::string cwd;

  StdioMode stdin_mode = StdioMode::kIgnore;
  StdioMode stdout_mode = StdioMode::kIgnore;
  StdioMode stderr_mode = StdioMode::kIgnore;

  /// Do not tie the child's lifetime to ours (POSIX setsid(), Windows
  /// DETACHED_PROCESS): it survives the parent and gets no console.
  bool detached = false;
  /// POSIX only; 0 means "same as us". Ignored on Windows.
  unsigned uid = 0;
  unsigned gid = 0;
};

/// A child process (`uv_spawn`).
///
/// Lifetime follows the rest of uvpp: a shared_ptr owns the `uv_process_t`, the
/// loop owns it while it is open, and the wrapper never touches a closed handle.
/// The pipes are separate handles (`Pipe`) owned by this object, so reading the
/// child's stdout is the normal stream API.
///
///     uvpp::ProcessOptions options;
///     options.file = "sh";
///     options.args = {"-c", "printf hello"};
///     options.stdout_mode = uvpp::StdioMode::kCreatePipe;
///     std::shared_ptr<uvpp::Process> child = uvpp::Process::Spawn(loop, options, &rc);
///     child->StdoutPipe()->ReadStart(on_data);          // until UV_EOF
///     child->OnExit([](uvpp::ExitStatus status) { ... });
///
/// Coroutines: `auto status = co_await child->Wait();` resolves when the child
/// exits and returns `Result<ExitStatus>` (an error only when the wrapper has no
/// live process any more).
class UVPP_API Process : public Handle {
 public:
  using ExitCallback = std::function<void(ExitStatus)>;

  /// Returns null and writes the negative libuv code to |error| on failure -
  /// `UV_ENOENT` when the program does not exist, `UV_EACCES` when it is not
  /// executable, `UV_E2BIG` when argv/env do not fit.
  static std::shared_ptr<Process> Spawn(Loop* loop, const ProcessOptions& options,
                                        int* error = nullptr);

  /// The child's pid (`uv_process_t::pid`), 0 before the spawn succeeded.
  int Pid() const noexcept;

  /// The parent's ends of the pipes created for this child, or null when the
  /// matching stdio mode was not `kCreatePipe`. Each is a normal `Pipe`: read it
  /// with `ReadStart`, write to it with `Write`, and `Shutdown()`/`Close()` it to
  /// give the child EOF on stdin.
  std::shared_ptr<Pipe> StdinPipe() const;
  std::shared_ptr<Pipe> StdoutPipe() const;
  std::shared_ptr<Pipe> StderrPipe() const;

  /// Called on the loop thread when the child exits. Set it before the exit
  /// happens (i.e. right after Spawn()); an already-exited child never calls it.
  int OnExit(ExitCallback callback);

  bool HasExited() const noexcept;
  /// The status of the exit; zeroed while the child is still running.
  ExitStatus status() const noexcept;

  /// Sends |signum| (SIGTERM by default). Windows only knows SIGINT/SIGTERM/SIGKILL,
  /// which all become TerminateProcess. Returns 0 or the libuv error; the exit
  /// itself is still asynchronous - wait for OnExit()/`Wait()`.
  int Kill(int signum);
  int Kill();

  /// `co_await child->Wait()`: suspends until the child exits.
  Task<Result<ExitStatus>> Wait();

 private:
  Process(Loop* loop, int* error) noexcept;
};

}  // namespace uvpp
