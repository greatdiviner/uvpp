// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/coro_io.h>

#include <uvpp/error.h>
#include <uvpp/work.h>

#include <atomic>
#include <utility>
#include <vector>

namespace uvpp {

// Every await_suspend() below shares one shape, and it is the shape libuv forces
// on you:
//
//   1. arm the libuv call with a callback that owns a shared_ptr to a slot
//      (never `this`), so an abandoned frame cannot be resumed;
//   2. if the call failed synchronously, return false - the coroutine keeps
//      running and await_resume() reports that error;
//   3. otherwise park the handle in the slot and register the cancellation hook;
//   4. never resume from inside await_suspend().
//
// The hook is registered *after* arming, so a cancel that lands in between still
// completes the slot exactly once.

// --- Tcp / Pipe connect -------------------------------------------------------

TcpConnectAwaiter::TcpConnectAwaiter(Tcp* tcp, Endpoint remote) noexcept
    : tcp_(tcp), remote_(std::move(remote)) {}

TcpConnectAwaiter::TcpConnectAwaiter(Tcp* tcp, Endpoint remote, CancelToken token) noexcept
    : tcp_(tcp), remote_(std::move(remote)), token_(std::move(token)) {}

TcpConnectAwaiter::~TcpConnectAwaiter() {
  hook_.Reset();
  if (slot_) {
    slot_->Abandon();
  }
}

bool TcpConnectAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (tcp_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;
  }
  auto slot = std::make_shared<detail::StatusSlot>();
  slot->handle = handle;
  const int rc = tcp_->Connect(remote_, [slot](int status) {
    if (slot->aborted) {
      return;  // the coroutine already observed UV_ECANCELED
    }
    slot->error = status;
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  if (token_.valid()) {
    hook_ = detail::HookRegistration(token_.state(), [slot]() { slot->Cancel(); });
  }
  return true;
}

Result<void> TcpConnectAwaiter::await_resume() const noexcept {
  if (!slot_) {
    return token_.cancelled() ? Result<void>(Error(UV_ECANCELED)) : Result<void>{};
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  return slot_->error < 0 ? Result<void>(Error(slot_->error)) : Result<void>{};
}

PipeConnectAwaiter::PipeConnectAwaiter(Pipe* pipe, std::string name)
    : pipe_(pipe), name_(std::move(name)) {}

PipeConnectAwaiter::~PipeConnectAwaiter() {
  hook_.Reset();
  if (slot_) {
    slot_->Abandon();
  }
}

bool PipeConnectAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (pipe_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;
  }
  auto slot = std::make_shared<detail::StatusSlot>();
  slot->handle = handle;
  const int rc = pipe_->Connect(name_, [slot](int status) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  if (token_.valid()) {
    hook_ = detail::HookRegistration(token_.state(), [slot]() { slot->Cancel(); });
  }
  return true;
}

Result<void> PipeConnectAwaiter::await_resume() const noexcept {
  if (!slot_) {
    return token_.cancelled() ? Result<void>(Error(UV_ECANCELED)) : Result<void>{};
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  return slot_->error < 0 ? Result<void>(Error(slot_->error)) : Result<void>{};
}

// --- accept -------------------------------------------------------------------

AcceptAwaiter::~AcceptAwaiter() {
  hook_.Reset();
  if (slot_) {
    if (server_ != nullptr) {
      server_->DropAccept(slot_);
    }
    slot_->Abandon();
  }
}

bool AcceptAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (server_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;
  }
  auto slot = std::make_shared<detail::AcceptSlot>();
  slot->handle = handle;
  const int rc = server_->Accept(slot);
  if (rc < 0) {
    slot->Abandon();
    slot->status = rc;
    slot_ = std::move(slot);
    slot_->completed = true;  // await_resume() reports |status|
    return false;
  }
  slot_ = std::move(slot);
  if (token_.valid()) {
    auto* server = server_;
    hook_ = detail::HookRegistration(token_.state(), [server, slot = slot_]() {
      server->DropAccept(slot);
      slot->cancelled = true;
      slot->Complete();
    });
  }
  return true;
}

Result<std::shared_ptr<Tcp>> AcceptAwaiter::await_resume() noexcept {
  if (!slot_) {
    return token_.cancelled() ? Result<std::shared_ptr<Tcp>>(Error(UV_ECANCELED))
                             : Result<std::shared_ptr<Tcp>>(Error(UV_EBADF));
  }
  if (slot_->cancelled) {
    return Error(UV_ECANCELED);
  }
  if (slot_->status < 0 || !slot_->connection) {
    return Error(slot_->status < 0 ? slot_->status : UV_EIO);
  }
  return std::move(slot_->connection);
}

// --- signals ------------------------------------------------------------------

SignalAwaiter::~SignalAwaiter() {
  hook_.Reset();
  if (slot_) {
    if (signal_ != nullptr) {
      signal_->Unpark(slot_);
    }
    slot_->Abandon();
  }
}

bool SignalAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (signal_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;
  }
  auto slot = std::make_shared<detail::SignalSlot>();
  slot->handle = handle;
  const int rc = signal_->Park(slot);
  if (rc < 0) {
    slot->Abandon();
    slot->status = rc;
    slot_ = std::move(slot);
    slot_->completed = true;  // await_resume() reports |status|
    return false;
  }
  slot_ = std::move(slot);
  if (token_.valid()) {
    auto* signal = signal_;
    hook_ = detail::HookRegistration(token_.state(), [signal, slot = slot_]() {
      signal->Unpark(slot);
      slot->cancelled = true;
      slot->Complete();
    });
  }
  return true;
}

Result<int> SignalAwaiter::await_resume() noexcept {
  if (!slot_) {
    return token_.cancelled() ? Result<int>(Error(UV_ECANCELED)) : Result<int>(Error(UV_EBADF));
  }
  if (slot_->cancelled) {
    return Error(UV_ECANCELED);
  }
  if (slot_->status < 0) {
    return Error(slot_->status);
  }
  return slot_->signum;
}

#if defined(UVPP_HAS_DNS)

// --- DNS ----------------------------------------------------------------------

ResolveAwaiter::ResolveAwaiter(Resolver* resolver, std::string host, std::string service)
    : resolver_(resolver), host_(std::move(host)) {
  options_.service = std::move(service);
}

ResolveAwaiter::ResolveAwaiter(Resolver* resolver, std::string host, ResolveOptions options)
    : resolver_(resolver), host_(std::move(host)), options_(std::move(options)) {}

ResolveAwaiter::~ResolveAwaiter() {
  hook_.Reset();
  if (slot_) {
    slot_->Abandon();
  }
}

bool ResolveAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (resolver_ == nullptr) {
    return false;
  }
  if (token_.cancelled()) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::vector<Address>>>();
  slot->handle = handle;

  int error = 0;
  auto request = resolver_->Resolve(
      host_, options_,
      [slot](int status, std::vector<Address> addresses) {
        if (slot->aborted) {
          return;
        }
        slot->error = status;
        slot->result = std::move(addresses);
        slot->Complete();
      },
      &error);
  if (!request) {
    slot->error = error != 0 ? error : UV_EINVAL;
    return false;
  }
  slot_ = slot;
  request_ = std::move(request);
  if (token_.valid()) {
    auto cancel_request = request_;
    hook_ = detail::HookRegistration(token_.state(), [slot, cancel_request]() {
      if (cancel_request) {
        cancel_request->Cancel();
      }
      slot->Cancel();
    });
  }
  return true;
}

Result<std::vector<Address>> ResolveAwaiter::await_resume() noexcept {
  if (!slot_) {
    return token_.cancelled() ? Result<std::vector<Address>>(Error(UV_ECANCELED))
                              : Result<std::vector<Address>>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return std::move(slot_->result);
}

ReverseAwaiter::ReverseAwaiter(Resolver* resolver, std::string ip)
    : resolver_(resolver), ip_(std::move(ip)) {}

ReverseAwaiter::~ReverseAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool ReverseAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (resolver_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::string>>();
  slot->handle = handle;
  const int rc = resolver_->Reverse(ip_, [slot](int status, std::string host) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = std::move(host);
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<std::string> ReverseAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<std::string>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return std::move(slot_->result);
}

#endif  // UVPP_HAS_DNS

// --- thread pool --------------------------------------------------------------

namespace {
struct BlockingState {
  std::function<int()> work;
  std::atomic<int> status{0};
};
}  // namespace

BlockingAwaiter::~BlockingAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool BlockingAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (!work_ || loop_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::StatusSlot>();
  slot->handle = handle;

  auto state = std::make_shared<BlockingState>();
  state->work = std::move(work_);

  std::shared_ptr<Work> work = Work::Submit(
      loop_,
      [state]() { state->status.store(state->work()); },
      [slot, state](int status) {
        if (slot->aborted) {
          return;
        }
        slot->error = status < 0 ? status : state->status.load();
        slot->Complete();
      });
  if (!work) {
    slot->error = UV_EINVAL;
    return false;
  }
  work_handle_ = std::move(work);
  slot_ = slot;
  return true;
}

// --- files --------------------------------------------------------------------

#if defined(UVPP_HAS_FS)

FsOpenAwaiter::~FsOpenAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsOpenAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (fs_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::shared_ptr<File>>>();
  slot->handle = handle;
  const int rc = File::Open(fs_, path_, flags_, mode_, [slot](int status, std::shared_ptr<File> file) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = std::move(file);
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<std::shared_ptr<File>> FsOpenAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<std::shared_ptr<File>>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return std::move(slot_->result);
}

FsReadAwaiter::~FsReadAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsReadAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (file_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::size_t>>();
  slot->handle = handle;
  const int rc = file_->Read(buffer_, offset_, [slot](int status, std::size_t transferred) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = transferred;
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<std::size_t> FsReadAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<std::size_t>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return slot_->result;
}

FsWriteAwaiter::~FsWriteAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsWriteAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (file_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::size_t>>();
  slot->handle = handle;
  const int rc = file_->Write(buffer_, offset_, [slot](int status, std::size_t transferred) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = transferred;
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<std::size_t> FsWriteAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<std::size_t>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return slot_->result;
}

FsStatAwaiter::~FsStatAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsStatAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (fs_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<FileStat>>();
  slot->handle = handle;
  auto done = [slot](int status, FileStat stat) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = stat;
    slot->Complete();
  };
  const int rc = follow_ ? fs_->Stat(path_, done) : fs_->Lstat(path_, done);
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<FileStat> FsStatAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<FileStat>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return slot_->result;
}

FsScandirAwaiter::~FsScandirAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsScandirAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (fs_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::IoSlot<std::vector<DirEntry>>>();
  slot->handle = handle;
  const int rc = fs_->Scandir(path_, [slot](int status, std::vector<DirEntry> entries) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->result = std::move(entries);
    slot->Complete();
  });
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<std::vector<DirEntry>> FsScandirAwaiter::await_resume() noexcept {
  if (!slot_) {
    return Result<std::vector<DirEntry>>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  if (slot_->error < 0) {
    return Error(slot_->error);
  }
  return std::move(slot_->result);
}

FsStatusAwaiter::~FsStatusAwaiter() {
  if (slot_) {
    slot_->Abandon();
  }
}

bool FsStatusAwaiter::await_suspend(std::coroutine_handle<> handle) {
  if (fs_ == nullptr) {
    return false;
  }
  auto slot = std::make_shared<detail::StatusSlot>();
  slot->handle = handle;
  auto done = [slot](int status) {
    if (slot->aborted) {
      return;
    }
    slot->error = status;
    slot->Complete();
  };

  int rc = 0;
  switch (op_) {
    case Op::kMkdir:
      rc = fs_->Mkdir(first_, arg_, done);
      break;
    case Op::kUnlink:
      rc = fs_->Unlink(first_, done);
      break;
    case Op::kRmdir:
      rc = fs_->Rmdir(first_, done);
      break;
    case Op::kRename:
      rc = fs_->Rename(first_, second_, done);
      break;
    case Op::kCopyFile:
      rc = fs_->CopyFile(first_, second_, flags_, done);
      break;
    case Op::kAccess:
      rc = fs_->Access(first_, arg_, done);
      break;
  }
  if (rc < 0) {
    slot->error = rc;
    return false;
  }
  slot_ = slot;
  return true;
}

Result<void> FsStatusAwaiter::await_resume() const noexcept {
  if (!slot_) {
    return Result<void>(Error(UV_EINVAL));
  }
  if (slot_->aborted) {
    return Error(UV_ECANCELED);
  }
  return slot_->error < 0 ? Result<void>(Error(slot_->error)) : Result<void>{};
}

// --- file helpers -------------------------------------------------------------

namespace {
constexpr std::size_t kFileChunk = 64 * 1024;
}

Task<Result<std::string>> ReadFile(Fs* fs, std::string path) {
  if (fs == nullptr) {
    co_return Error(UV_EINVAL);
  }
  // Awaiters are bound to locals instead of living in the co_await expression:
  // a temporary awaiter that owns a smart pointer is the construct GCC releases
  // twice once the frame is destroyed, so library code never relies on it.
  FsOpenAwaiter open_awaiter(fs, std::move(path), fs::kReadOnly, 0);
  auto opened = co_await open_awaiter;
  if (!opened) {
    co_return Error(opened.error());
  }
  std::shared_ptr<File> file = std::move(*opened);

  std::string buffer(kFileChunk, '\0');
  std::string content;
  for (;;) {
    FsReadAwaiter read_awaiter(file.get(), Buffer::Of(buffer.data(), buffer.size()),
                               fs::kCurrentOffset);
    auto read = co_await read_awaiter;
    if (!read) {
      co_return Error(read.error());
    }
    if (*read == 0) {
      break;
    }
    content.append(buffer.data(), *read);
  }
  co_return content;
}

Task<Result<void>> WriteFile(Fs* fs, std::string path, std::string data, unsigned flags) {
  if (fs == nullptr) {
    co_return Error(UV_EINVAL);
  }
  // kWriteOnly matters: without it libuv opens the descriptor read-only and the
  // truncate succeeds while every write fails with UV_EINVAL.
  FsOpenAwaiter open_awaiter(fs, std::move(path), flags | fs::kWriteOnly | fs::kCreate | fs::kTruncate,
                             0644);
  auto opened = co_await open_awaiter;
  if (!opened) {
    co_return Error(opened.error());
  }
  std::shared_ptr<File> file = std::move(*opened);

  std::size_t written = 0;
  while (written < data.size()) {
    FsWriteAwaiter write_awaiter(file.get(),
                                 Buffer::Of(data.data() + written, data.size() - written),
                                 fs::kCurrentOffset);
    auto wrote = co_await write_awaiter;
    if (!wrote) {
      co_return Error(wrote.error());
    }
    if (*wrote == 0) {
      co_return Error(UV_EIO);
    }
    written += *wrote;
  }
  co_return Result<void>{};
}

Task<Result<void>> EnsureDir(Fs* fs, std::string path, int mode) {
  if (fs == nullptr) {
    co_return Error(UV_EINVAL);
  }
  FsStatusAwaiter mkdir_awaiter(fs, FsStatusAwaiter::Op::kMkdir, path, {}, mode);
  auto result = co_await mkdir_awaiter;
  if (!result && result.error() != UV_EEXIST) {
    co_return Error(result.error());
  }
  co_return Result<void>{};
}

#endif  // UVPP_HAS_FS

}  // namespace uvpp
