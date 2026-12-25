// Tests for uvpp::Process (uv_spawn): exit codes, pipes, env, cwd, kill, Wait().
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::ExitStatus;
using uvpp::LoopThread;
using uvpp::Pipe;
using uvpp::Process;
using uvpp::ProcessOptions;
using uvpp::Result;
using uvpp::StdioMode;
using uvpp::Task;

#if defined(_WIN32)
const char* const kShell = "cmd";
#else
const char* const kShell = "sh";
#endif

std::vector<std::string> ShellArgs(const std::string& script) {
#if defined(_WIN32)
  return {"/c", script};
#else
  return {"-c", script};
#endif
}

/// Runs |script| through the platform shell with stdout piped.
ProcessOptions ShellOptions(const std::string& script) {
  ProcessOptions options;
  options.file = kShell;
  options.args = ShellArgs(script);
  options.stdout_mode = StdioMode::kCreatePipe;
  return options;
}

/// Collects everything a pipe delivers, and remembers why the read ended.
struct PipeReader {
  std::string data;
  std::atomic<bool> ended{false};
  std::atomic<int> status{0};

  void Start(const std::shared_ptr<Pipe>& pipe) {
    pipe->ReadStart([this](int read_status, std::string_view chunk) {
      if (read_status == 0) {
        data.append(chunk.data(), chunk.size());
        return;
      }
      status.store(read_status);
      ended.store(true);
    });
  }
};

/// Trailing CR/LF and blanks: `echo hello` ends with "\n" on POSIX and "\r\n" on
/// Windows, and neither is interesting to the assertions.
std::string Trim(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  return text;
}

struct ExitOutcome {
  std::atomic<bool> called{false};
  ExitStatus status;
};

Task<void> AwaitExit(Process* child, std::atomic<int>* error, ExitStatus* status, std::atomic<bool>* done) {
  Result<ExitStatus> waited = co_await child->Wait();
  if (!waited) {
    error->store(waited.error());
    done->store(true);
    co_return;
  }
  *status = *waited;
  done->store(true);
}

}  // namespace

UVPP_TEST(process, exit_code_is_reported) {
  LoopThread thread("uvpp.process.exit");
  CHECK_EQ(thread.Start(), 0);

  int error = 1;
  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), ShellOptions("exit 7"), &error);
  }));
  CHECK_EQ(error, 0);
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }
  CHECK_TRUE(child->Pid() != 0);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return child->HasExited(); }, 10s));
  CHECK_EQ(child->status().code, std::int64_t{7});
  CHECK_EQ(child->status().signal, 0);
  CHECK_TRUE(child->status().Exited());
  CHECK_FALSE(child->status().Signaled());
  CHECK_FALSE(child->status().Ok());
  CHECK_EQ(child->status().ToString(), std::string("exit 7"));

  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, stdout_pipe_carries_the_output) {
  LoopThread thread("uvpp.process.stdout");
  CHECK_EQ(thread.Start(), 0);

  int error = 1;
  std::shared_ptr<Process> child;
  PipeReader reader;
  std::shared_ptr<Pipe> out;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), ShellOptions("echo hello"), &error);
    if (child) {
      out = child->StdoutPipe();
      reader.Start(out);
    }
  }));
  CHECK_EQ(error, 0);
  CHECK_TRUE(out != nullptr);
  if (!out) {
    thread.Stop();
    thread.Join();
    return;
  }

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader.ended.load() && child->HasExited(); }, 10s));
  CHECK_EQ(reader.status.load(), static_cast<int>(UV_EOF));
  CHECK_EQ(Trim(reader.data), std::string("hello"));
  // The child's pipes are the parent's handles: close them explicitly, the child
  // end went away with the process.
  CHECK_TRUE(out->CloseAndWait(5s));
  CHECK_TRUE(child->CloseAndWait(5s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, exit_callback_runs_on_the_loop_thread) {
  LoopThread thread("uvpp.process.exit_cb");
  CHECK_EQ(thread.Start(), 0);

  ExitOutcome outcome;
  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), ShellOptions("exit 3"), nullptr);
    if (child) {
      child->OnExit([&outcome](ExitStatus status) {
        outcome.status = status;
        outcome.called.store(true);
      });
    }
  }));
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.called.load(); }, 10s));
  CHECK_EQ(outcome.status.code, std::int64_t{3});
  CHECK_EQ(outcome.status.signal, 0);

  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, wait_coroutine_resolves_on_exit) {
  LoopThread thread("uvpp.process.wait");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), ShellOptions("exit 0"), nullptr);
  }));
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::atomic<int> error{0};
  std::atomic<bool> done{false};
  ExitStatus status;
  UVPP_GO(thread.loop(), AwaitExit(child.get(), &error, &status, &done));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load(); }, 10s));
  CHECK_EQ(error.load(), 0);
  CHECK_TRUE(status.Ok());
  CHECK_EQ(status.ToString(), std::string("exit 0"));

  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, environment_and_cwd_are_applied) {
  LoopThread thread("uvpp.process.env");
  CHECK_EQ(thread.Start(), 0);

  std::string tmpdir;
  CHECK_EQ(uvpp::Tmpdir(&tmpdir), 0);

  ProcessOptions options;
  options.file = kShell;
#if defined(_WIN32)
  options.args = ShellArgs("cd & echo %UVPP_TEST_ENV%");
  // A replaced environment must still let cmd.exe start: it needs SystemRoot.
  std::string system_root;
  if (uvpp::GetEnv("SystemRoot", &system_root) == 0) {
    options.env.emplace_back("SystemRoot", system_root);
  }
#else
  options.args = ShellArgs("pwd; printf '%s' \"$UVPP_TEST_ENV\"");
  options.env.emplace_back("PATH", "/usr/bin:/bin");
#endif
  options.env.emplace_back("UVPP_TEST_ENV", "uvpp-value");
  options.cwd = tmpdir;
  options.stdout_mode = StdioMode::kCreatePipe;

  std::shared_ptr<Process> child;
  PipeReader reader;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), options, nullptr);
    if (child) {
      reader.Start(child->StdoutPipe());
    }
  }));
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader.ended.load() && child->HasExited(); }, 10s));
  CHECK_TRUE(child->status().Ok());
  const std::string output = reader.data;
  CHECK_TRUE(output.find("uvpp-value") != std::string::npos);
  // The child's pwd/cd must be the requested directory. Compare on the tail so a
  // symlinked /tmp (macOS: /var -> /private/var) still matches.
  const std::string wanted = Trim(tmpdir);
  const std::size_t separator = wanted.find_last_of("/\\");
  const std::string leaf = separator == std::string::npos ? wanted : wanted.substr(separator + 1);
  CHECK_TRUE(output.find(wanted) != std::string::npos || output.find(leaf) != std::string::npos);

  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, kill_terminates_a_running_child) {
  LoopThread thread("uvpp.process.kill");
  CHECK_EQ(thread.Start(), 0);

#if defined(_WIN32)
  ProcessOptions options = ShellOptions("ping -n 30 127.0.0.1 > nul");
#else
  ProcessOptions options = ShellOptions("sleep 30");
#endif

  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), options, nullptr);
  }));
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }
  CHECK_FALSE(child->HasExited());

  int kill_error = 1;
  CHECK_TRUE(thread.RunInLoopSync([&]() { kill_error = child->Kill(); }));
  CHECK_EQ(kill_error, 0);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return child->HasExited(); }, 10s));
  // POSIX reports a signal, Windows a non-zero exit code - both are "not Ok()".
  CHECK_FALSE(child->status().Ok());

  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(process, missing_program_is_enoent) {
  LoopThread thread("uvpp.process.enoent");
  CHECK_EQ(thread.Start(), 0);

  ProcessOptions options;
  options.file = "uvpp-no-such-program-9f3a";
  options.args = {};

  int error = 0;
  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), options, &error);
  }));
  CHECK_TRUE(child == nullptr);
  CHECK_EQ(error, static_cast<int>(UV_ENOENT));

  thread.Stop();
  thread.Join();
}

#if !defined(_WIN32)
UVPP_TEST(process, stdin_pipe_feeds_the_child) {
  LoopThread thread("uvpp.process.stdin");
  CHECK_EQ(thread.Start(), 0);

  ProcessOptions options;
  options.file = kShell;
  options.args = ShellArgs("cat");
  options.stdin_mode = StdioMode::kCreatePipe;
  options.stdout_mode = StdioMode::kCreatePipe;

  std::shared_ptr<Process> child;
  std::shared_ptr<Pipe> in;
  PipeReader reader;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), options, nullptr);
    if (child) {
      in = child->StdinPipe();
      reader.Start(child->StdoutPipe());
    }
  }));
  CHECK_TRUE(child != nullptr);
  CHECK_TRUE(in != nullptr);
  if (!in) {
    thread.Stop();
    thread.Join();
    return;
  }

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    const int rc = in->Write(std::string_view("line-through-stdin\n"), nullptr);
    return rc == 0;
  }));
  // Shutting the write end down is what gives `cat` its EOF.
  CHECK_TRUE(thread.RunInLoopSync([&]() { in->Shutdown(); }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reader.ended.load() && child->HasExited(); }, 10s));
  CHECK_EQ(reader.data, std::string("line-through-stdin\n"));
  CHECK_TRUE(child->status().Ok());

  CHECK_TRUE(in->CloseAndWait(5s));
  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}
#endif

UVPP_TEST(process, reports_its_handle_type) {
  LoopThread thread("uvpp.process.type");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Process> child;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    child = Process::Spawn(thread.loop(), ShellOptions("exit 0"), nullptr);
  }));
  CHECK_TRUE(child != nullptr);
  if (!child) {
    thread.Stop();
    thread.Join();
    return;
  }
  CHECK_TRUE(child->type() == uvpp::HandleType::kProcess);
  CHECK_EQ(std::string(uvpp::HandleTypeName(child->type())), std::string("process"));
  CHECK_TRUE(child->IsOpen());
  CHECK_TRUE(child->raw_handle() != nullptr);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return child->HasExited(); }, 10s));
  CHECK_TRUE(child->CloseAndWait(5s));
  thread.Stop();
  thread.Join();
}
