// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/process.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/detail/handle_core.h>
#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/transport/pipe.h>
#include <uvpp/core/task.h>

namespace uvpp {
namespace {

struct ProcessCore : HandleCore {
  uv_process_t process{};
  ExitStatus status;
  std::atomic<bool> exited{false};
  /// Set once on exit; `Wait()` awaits it. Shared so a coroutine can hold it
  /// across the suspension without keeping the whole core reachable.
  std::shared_ptr<Event> exit_event;
  std::function<void(ExitStatus)> callback;  // guarded by |mutex|

  std::shared_ptr<Pipe> in_pipe;
  std::shared_ptr<Pipe> out_pipe;
  std::shared_ptr<Pipe> err_pipe;

  /// argv/envp backing store. uv_spawn() only reads them during the call, but
  /// keeping them here costs nothing and makes a re-spawn-shaped bug impossible.
  std::vector<std::string> argv_storage;
  std::vector<char*> argv;
  std::vector<std::string> env_storage;
  std::vector<char*> envp;
};

/// uv_spawn() reports the exit here, on the loop thread.
void OnProcessExit(uv_process_t* handle, std::int64_t exit_status, int term_signal) {
  auto* core = static_cast<ProcessCore*>(handle->data);
  if (core == nullptr) {
    return;
  }
  core->status.code = exit_status;
  core->status.signal = term_signal;
  core->exited.store(true, std::memory_order_release);

  std::function<void(ExitStatus)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->callback;
  }
  // Wake the coroutine first: the callback is user code and may close things.
  if (core->exit_event) {
    core->exit_event->Set();
  }
  if (callback) {
    callback(core->status);
  }
}

}  // namespace

Process::Process(Loop* loop, int* error) noexcept
    : Handle(loop, HandleType::kProcess, new ProcessCore()) {
  auto* core = core_as<ProcessCore>();
  core->exit_event = std::make_shared<Event>();

  // libuv has no uv_process_init(): uv_spawn() initialises the handle, so the
  // node is attached only after a successful spawn (see Spawn()).
  (void)loop;
  detail::StoreError(error, 0);
}

std::shared_ptr<Process> Process::Spawn(Loop* loop, const ProcessOptions& options, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr || options.file.empty()) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }

  std::shared_ptr<Process> process(new Process(loop, error));
  if (process->core() == nullptr) {
    return nullptr;
  }
  auto* core = process->core_as<ProcessCore>();

  // Pipes first: uv_spawn() needs their handles, and a failure here must not
  // leave a half-spawned child behind.
  const auto make_pipe = [&](StdioMode mode, std::shared_ptr<Pipe>* out) {
    if (mode != StdioMode::kCreatePipe) {
      return 0;
    }
    int pipe_error = 0;
    std::shared_ptr<Pipe> pipe = Pipe::Create(loop, &pipe_error);
    if (!pipe) {
      return pipe_error != 0 ? pipe_error : UV_ENOMEM;
    }
    *out = std::move(pipe);
    return 0;
  };
  int rc = make_pipe(options.stdin_mode, &core->in_pipe);
  if (rc == 0) {
    rc = make_pipe(options.stdout_mode, &core->out_pipe);
  }
  if (rc == 0) {
    rc = make_pipe(options.stderr_mode, &core->err_pipe);
  }
  if (rc != 0) {
    detail::StoreError(error, rc);
    process->AbortInit();
    return nullptr;
  }

  // argv: libuv requires argv[0], and passing |file| twice is the POSIX default.
  core->argv_storage.reserve(options.args.size() + 1);
  core->argv_storage.push_back(options.file);
  for (const std::string& arg : options.args) {
    core->argv_storage.push_back(arg);
  }
  core->argv.reserve(core->argv_storage.size() + 1);
  for (std::string& arg : core->argv_storage) {
    core->argv.push_back(arg.data());
  }
  core->argv.push_back(nullptr);

  if (!options.env.empty()) {
    core->env_storage.reserve(options.env.size());
    for (const auto& entry : options.env) {
      core->env_storage.push_back(entry.first + "=" + entry.second);
    }
    core->envp.reserve(core->env_storage.size() + 1);
    for (std::string& entry : core->env_storage) {
      core->envp.push_back(entry.data());
    }
    core->envp.push_back(nullptr);
  }

  uv_stdio_container_t stdio[3];
  // Note: UV_INHERIT_FD wants *our* descriptor number, which is 0/1/2 by
  // definition for the three standard streams.
  stdio[0].flags = options.stdin_mode == StdioMode::kInherit ? UV_INHERIT_FD : UV_IGNORE;
  stdio[0].data.fd = 0;
  stdio[1].flags = options.stdout_mode == StdioMode::kInherit ? UV_INHERIT_FD : UV_IGNORE;
  stdio[1].data.fd = 1;
  stdio[2].flags = options.stderr_mode == StdioMode::kInherit ? UV_INHERIT_FD : UV_IGNORE;
  stdio[2].data.fd = 2;
  // UV_*_PIPE names the CHILD's end: the child reads its stdin (UV_READABLE_PIPE)
  // and writes its stdout/stderr (UV_WRITABLE_PIPE). libuv then hands the parent
  // the opposite capability - that is what StdoutPipe()->ReadStart() uses.
  if (options.stdin_mode == StdioMode::kCreatePipe) {
    stdio[0].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_READABLE_PIPE);
    stdio[0].data.stream = reinterpret_cast<uv_stream_t*>(core->in_pipe->raw_handle());
  }
  if (options.stdout_mode == StdioMode::kCreatePipe) {
    stdio[1].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
    stdio[1].data.stream = reinterpret_cast<uv_stream_t*>(core->out_pipe->raw_handle());
  }
  if (options.stderr_mode == StdioMode::kCreatePipe) {
    stdio[2].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
    stdio[2].data.stream = reinterpret_cast<uv_stream_t*>(core->err_pipe->raw_handle());
  }

  uv_process_options_t spawn{};
  spawn.exit_cb = &OnProcessExit;
  spawn.file = options.file.c_str();
  spawn.args = core->argv.data();
  spawn.env = options.env.empty() ? nullptr : core->envp.data();
  spawn.cwd = options.cwd.empty() ? nullptr : options.cwd.c_str();
  spawn.stdio = stdio;
  spawn.stdio_count = 3;
  spawn.uid = static_cast<uv_uid_t>(options.uid);
  spawn.gid = static_cast<uv_gid_t>(options.gid);
  spawn.flags = options.detached ? UV_PROCESS_DETACHED : 0;

  const int spawn_rc = uv_spawn(loop->raw(), &core->process, &spawn);
  if (spawn_rc < 0) {
    // libuv has already initialised the uv_process_t (it is queued in the loop),
    // so it has to be closed or uv_loop_close() would report UV_EBUSY forever.
    // Attach first and let AbortInit() close it: an unspawned handle's internal
    // queue is self-linked, which makes that close a no-op on the child list.
    core->process.data = core;
    detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->process));
    detail::StoreError(error, spawn_rc);
    process->AbortInit();
    return nullptr;
  }
  // uv_spawn() has just initialised the handle (it clears `data`), so publish the
  // node now: the bookkeeping and the exit callback's `data` both need it.
  core->process.data = core;
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->process));
  return process;
}

int Process::Pid() const noexcept {
  auto* core = core_as<ProcessCore>();
  return core != nullptr ? static_cast<int>(core->process.pid) : 0;
}

std::shared_ptr<Pipe> Process::StdinPipe() const {
  auto* core = core_as<ProcessCore>();
  return core != nullptr ? core->in_pipe : nullptr;
}

std::shared_ptr<Pipe> Process::StdoutPipe() const {
  auto* core = core_as<ProcessCore>();
  return core != nullptr ? core->out_pipe : nullptr;
}

std::shared_ptr<Pipe> Process::StderrPipe() const {
  auto* core = core_as<ProcessCore>();
  return core != nullptr ? core->err_pipe : nullptr;
}

int Process::OnExit(ExitCallback callback) {
  auto* core = core_as<ProcessCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->callback = std::move(callback);
  return 0;
}

bool Process::HasExited() const noexcept {
  auto* core = core_as<ProcessCore>();
  return core != nullptr && core->exited.load(std::memory_order_acquire);
}

ExitStatus Process::status() const noexcept {
  auto* core = core_as<ProcessCore>();
  return core != nullptr ? core->status : ExitStatus{};
}

int Process::Kill(int signum) {
  auto* core = core_as<ProcessCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_process_kill(&core->process, signum);
}

int Process::Kill() { return Kill(SIGTERM); }

std::string ExitStatus::ToString() const {
  if (signal != 0) {
    return "signal " + std::to_string(signal);
  }
  return "exit " + std::to_string(code);
}

Task<Result<ExitStatus>> Process::Wait() {
  // Keep the wrapper (and through it the core) alive while suspended: the child
  // may outlive every other reference the caller holds.
  std::shared_ptr<Process> self = std::static_pointer_cast<Process>(shared_from_this());
  auto* core = core_as<ProcessCore>();
  if (core == nullptr) {
    co_return Error(UV_EBADF);
  }
  if (!core->exited.load(std::memory_order_acquire)) {
    std::shared_ptr<Event> event = core->exit_event;
    Result<void> waited = co_await event->Wait();
    if (!waited) {
      co_return Error(waited.error());
    }
  }
  co_return core->status;
}

}  // namespace uvpp
