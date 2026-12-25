// Child processes: run a command, read its output, then kill one on purpose.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>

namespace {

#if defined(_WIN32)
const char* const kShell = "cmd";
std::vector<std::string> ShellArgs(const std::string& script) { return {"/c", script}; }
// cmd.exe has no sleep; a ping to localhost is the portable stand-in.
const char* const kSlowCommand = "ping -n 60 127.0.0.1 > nul";
#else
const char* const kShell = "sh";
std::vector<std::string> ShellArgs(const std::string& script) { return {"-c", script}; }
const char* const kSlowCommand = "sleep 60";
#endif

uvpp::ProcessOptions ShellCommand(const std::string& script, bool capture_stdout) {
  uvpp::ProcessOptions options;
  options.file = kShell;
  options.args = ShellArgs(script);
  options.stdout_mode = capture_stdout ? uvpp::StdioMode::kCreatePipe : uvpp::StdioMode::kIgnore;
  return options;
}

}  // namespace

int main() {
  using namespace std::chrono_literals;

  auto loop = uvpp::Loop::Create();
  if (!loop) {
    std::printf("cannot create a loop\n");
    return 1;
  }

  // Both children report here; the demo ends when the second one is gone.
  int pending = 2;
  const auto finished = [&loop, &pending](const char* who, uvpp::ExitStatus status) {
    std::printf("%s: %s\n", who, status.ToString().c_str());
    if (--pending == 0) {
      loop->Stop();
    }
  };

  // 1. Run a command and stream its stdout: the pipe is an ordinary uvpp::Pipe,
  //    so ReadStart()/ReadUntil()/Shutdown() behave exactly as on a socket.
  int error = 0;
  auto child = uvpp::Process::Spawn(loop.get(), ShellCommand("echo hello-from-a-child", true), &error);
  if (!child) {
    std::printf("spawn failed: %s\n", uvpp::StrError(error).c_str());
    return 1;
  }

  std::shared_ptr<uvpp::Pipe> out = child->StdoutPipe();
  out->ReadStart([](int status, std::string_view chunk) {
    if (status == 0) {
      std::printf("child wrote: %.*s", static_cast<int>(chunk.size()), chunk.data());
    }
  });
  child->OnExit([out, finished](uvpp::ExitStatus status) {
    out->Close();
    finished("first child", status);
  });

  // 2. A child that would run for a minute, killed after 200 ms. On POSIX the
  //    status then reports the signal (default SIGTERM => 15); Windows reports a
  //    non-zero exit code instead, because TerminateProcess has no signals.
  auto slow = uvpp::Process::Spawn(loop.get(), ShellCommand(kSlowCommand, false), &error);
  if (!slow) {
    std::printf("second spawn failed: %s\n", uvpp::StrError(error).c_str());
    --pending;
  } else {
    slow->OnExit([slow, finished](uvpp::ExitStatus status) {
      slow->Close();
      finished("killed child", status);
    });
    loop->RunAfter(200ms, [slow]() {
      const int rc = slow->Kill();
      std::printf("kill() -> %d\n", rc);
    });
  }

  loop->Run();
  std::printf("process demo done\n");
  return 0;
}
