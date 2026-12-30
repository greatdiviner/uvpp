// uvpp - transport: coroutine awaiters for TCP/Pipe connect and accept.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/pipe_stream.h>
#include <uvpp/transport/tcp_stream.h>

#include <uvpp/core/error.h>

#include <utility>

namespace uvpp {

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
  slot->Arm(handle);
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
  slot->Arm(handle);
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
  slot->Arm(handle);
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


}  // namespace uvpp
