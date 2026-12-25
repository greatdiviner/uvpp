// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/fs.h>

#include <fcntl.h>

#include <cstdint>
#include <utility>

#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

// open(2) flags are macros with different spellings and values per platform.
// Everything else in uvpp is flag-clean; the translation lives here and only
// here.
#if defined(_WIN32)
constexpr int kSysReadOnly = _O_RDONLY;
constexpr int kSysWriteOnly = _O_WRONLY;
constexpr int kSysReadWrite = _O_RDWR;
constexpr int kSysCreate = _O_CREAT;
constexpr int kSysExclusive = _O_EXCL;
constexpr int kSysTruncate = _O_TRUNC;
constexpr int kSysAppend = _O_APPEND;
#else
constexpr int kSysReadOnly = O_RDONLY;
constexpr int kSysWriteOnly = O_WRONLY;
constexpr int kSysReadWrite = O_RDWR;
constexpr int kSysCreate = O_CREAT;
constexpr int kSysExclusive = O_EXCL;
constexpr int kSysTruncate = O_TRUNC;
constexpr int kSysAppend = O_APPEND;
#endif

/// Returns the platform flags, or -1 when the combination is invalid.
int ToSystemOpenFlags(unsigned flags) {
  int system_flags = 0;
  switch (flags & fs::kReadWrite) {
    case fs::kReadOnly:
      system_flags = kSysReadOnly;
      break;
    case fs::kWriteOnly:
      system_flags = kSysWriteOnly;
      break;
    case fs::kReadWrite:
      system_flags = kSysReadWrite;
      break;
    default:
      return -1;  // neither read-only, write-only nor read-write
  }

  if ((flags & fs::kCreate) != 0) {
    system_flags |= kSysCreate;
  }
  if ((flags & fs::kExclusive) != 0) {
    system_flags |= kSysExclusive;
  }
  if ((flags & fs::kTruncate) != 0) {
    system_flags |= kSysTruncate;
  }
  if ((flags & fs::kAppend) != 0) {
    system_flags |= kSysAppend;
  }
  return system_flags;
}

int ToCopyFileFlags(unsigned flags) {
  int out = 0;
  if ((flags & fs::kCopyExclusive) != 0) {
    out |= UV_FS_COPYFILE_EXCL;
  }
  if ((flags & fs::kCopyClone) != 0) {
    out |= UV_FS_COPYFILE_FICLONE;
  }
  if ((flags & fs::kCopyCloneForce) != 0) {
    out |= UV_FS_COPYFILE_FICLONE_FORCE;
  }
  return out;
}

double ToSeconds(const uv_timespec_t& value) {
  return static_cast<double>(value.tv_sec) + static_cast<double>(value.tv_nsec) / 1e9;
}

FileStat ToFileStat(const uv_stat_t& raw) {
  FileStat out;
  out.dev = raw.st_dev;
  out.mode = raw.st_mode;
  out.nlink = raw.st_nlink;
  out.uid = raw.st_uid;
  out.gid = raw.st_gid;
  out.ino = raw.st_ino;
  out.size = raw.st_size;
  out.atime = ToSeconds(raw.st_atim);
  out.mtime = ToSeconds(raw.st_mtim);
  out.ctime = ToSeconds(raw.st_ctim);
  out.birthtime = ToSeconds(raw.st_birthtim);
  return out;
}

FileType ToFileType(uv_dirent_type_t type) {
  switch (type) {
    case UV_DIRENT_FILE:
      return FileType::kFile;
    case UV_DIRENT_DIR:
      return FileType::kDirectory;
    case UV_DIRENT_LINK:
      return FileType::kLink;
    case UV_DIRENT_FIFO:
      return FileType::kFifo;
    case UV_DIRENT_SOCKET:
      return FileType::kSocket;
    case UV_DIRENT_CHAR:
      return FileType::kCharacter;
    case UV_DIRENT_BLOCK:
      return FileType::kBlock;
    default:
      return FileType::kUnknown;
  }
}

/// One in-flight uv_fs_t.
///
/// Not a handle: libuv cannot close or cancel it, it always reports back (or the
/// process is gone). The memory therefore has to survive until the completion
/// callback - which is exactly what heap allocating it buys us. uv_fs_t must be
/// the first member so the pointer libuv hands back can be cast to FsRequest
/// again.
struct FsRequest {
  uv_fs_t request{};
  uv_buf_t single{};
  std::vector<uv_buf_t> many;
  std::function<void(int, uv_fs_t*)> done;
  std::shared_ptr<detail::FsState> state;

  const uv_buf_t* buffers() noexcept { return many.empty() ? &single : many.data(); }
  unsigned count() const noexcept {
    return many.empty() ? 1u : static_cast<unsigned>(many.size());
  }
};

/// uv_fs_* only returns 0 or a negative code for "queued" / "not queued"; the
/// counter is bumped only for requests libuv accepted.
int Post(const std::shared_ptr<detail::FsState>& state, FsRequest* request, int rc) {
  if (rc == 0) {
    state->pending.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  delete request;
  return rc;
}

/// uv_buf_init() takes an unsigned length and uv_buf_t::len is 32 bit on
/// Windows, so uvpp rejects oversized buffers instead of silently truncating.
bool ValidBuffers(const Buffer* buffers, unsigned count) {
  if (buffers == nullptr || count == 0) {
    return false;
  }
  for (unsigned i = 0; i < count; ++i) {
    if (buffers[i].size > 0xFFFFFFFFu) {
      return false;
    }
    if (buffers[i].data == nullptr && buffers[i].size != 0) {
      return false;
    }
  }
  return true;
}

uv_buf_t ToUvBuf(const Buffer& buffer) {
  return uv_buf_init(buffer.data, static_cast<unsigned>(buffer.size));
}

/// Copies the per-call buffers into the request. The 1-buffer case (by far the
/// common one) avoids the vector allocation entirely.
int FillBuffers(FsRequest* request, const Buffer* buffers, unsigned count) {
  if (!ValidBuffers(buffers, count)) {
    return UV_EINVAL;
  }
  if (count == 1) {
    request->single = ToUvBuf(buffers[0]);
    return 0;
  }
  request->many.resize(count);
  for (unsigned i = 0; i < count; ++i) {
    request->many[i] = ToUvBuf(buffers[i]);
  }
  return 0;
}

/// The request is freed (and cleaned up) here, whatever the outcome.
void CompleteRequest(uv_fs_t* raw) {
  std::unique_ptr<FsRequest> holder(reinterpret_cast<FsRequest*>(raw));
  // libuv puts the *result* in req->result: the descriptor for open(), the byte
  // count for read()/write()/sendfile(), the entry count for scandir(), 0 for
  // the rest - and the negative error code when something went wrong. Only the
  // sign is a status, so normalise it here once instead of in 25 callbacks.
  const int status = raw->result < 0 ? static_cast<int>(raw->result) : 0;
  if (holder->state) {
    holder->state->pending.fetch_sub(1, std::memory_order_relaxed);
  }
  if (holder->done) {
    holder->done(status, raw);
  }
  // Frees req->path / req->ptr / the scandir entry array. Runs after the user
  // callback so it can still read statbuf and dirents.
  uv_fs_req_cleanup(raw);
}

const char* PathFromRequest(uv_fs_t* raw) {
  const char* path = static_cast<const char*>(uv_fs_get_ptr(raw));
  return path != nullptr ? path : "";
}

}  // namespace

// --- Fs ----------------------------------------------------------------------

std::shared_ptr<Fs> Fs::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  return std::shared_ptr<Fs>(new Fs(loop));
}

Fs::Fs(Loop* loop) noexcept
    : loop_(loop), state_(std::make_shared<detail::FsState>()) {}

Fs::~Fs() = default;

int Fs::Pending() const noexcept {
  return state_ != nullptr ? state_->pending.load(std::memory_order_relaxed) : 0;
}

void Fs::OnFs(uv_fs_t* raw) { CompleteRequest(raw); }

// --- descriptors --------------------------------------------------------------

int Fs::Open(std::string path, unsigned flags, int mode, OpenCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }
  const int system_flags = ToSystemOpenFlags(flags);
  if (system_flags < 0) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? -1 : static_cast<int>(raw->result));
    }
  };
  return Post(state_, request,
              uv_fs_open(loop_->raw(), &request->request, path.c_str(), system_flags, mode,
                         &Fs::OnFs));
}

int Fs::Close(int fd, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_close(loop_->raw(), &request->request, static_cast<uv_file>(fd), &Fs::OnFs));
}

// --- data ---------------------------------------------------------------------

int Fs::Read(int fd, Buffer buffer, std::int64_t offset, IoCallback done) {
  return ReadV(fd, &buffer, 1, offset, std::move(done));
}

int Fs::ReadV(int fd, const Buffer* buffers, unsigned count, std::int64_t offset,
              IoCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  const int fill = FillBuffers(request, buffers, count);
  if (fill < 0) {
    delete request;
    return fill;
  }
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? std::size_t{0} : static_cast<std::size_t>(raw->result));
    }
  };
  return Post(state_, request,
              uv_fs_read(loop_->raw(), &request->request, static_cast<uv_file>(fd),
                         request->buffers(), request->count(), offset, &Fs::OnFs));
}

int Fs::Write(int fd, Buffer buffer, std::int64_t offset, IoCallback done) {
  return WriteV(fd, &buffer, 1, offset, std::move(done));
}

int Fs::WriteV(int fd, const Buffer* buffers, unsigned count, std::int64_t offset,
               IoCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  const int fill = FillBuffers(request, buffers, count);
  if (fill < 0) {
    delete request;
    return fill;
  }
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? std::size_t{0} : static_cast<std::size_t>(raw->result));
    }
  };
  return Post(state_, request,
              uv_fs_write(loop_->raw(), &request->request, static_cast<uv_file>(fd),
                          request->buffers(), request->count(), offset, &Fs::OnFs));
}

int Fs::SendFile(int out_fd, int in_fd, std::int64_t offset, std::size_t length,
                 IoCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (out_fd < 0 || in_fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? std::size_t{0} : static_cast<std::size_t>(raw->result));
    }
  };
  return Post(state_, request,
              uv_fs_sendfile(loop_->raw(), &request->request, static_cast<uv_file>(out_fd),
                             static_cast<uv_file>(in_fd), offset, length, &Fs::OnFs));
}

int Fs::Fsync(int fd, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_fsync(loop_->raw(), &request->request, static_cast<uv_file>(fd), &Fs::OnFs));
}

int Fs::Fdatasync(int fd, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_fdatasync(loop_->raw(), &request->request, static_cast<uv_file>(fd),
                              &Fs::OnFs));
}

int Fs::Ftruncate(int fd, std::int64_t size, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_ftruncate(loop_->raw(), &request->request, static_cast<uv_file>(fd), size,
                              &Fs::OnFs));
}

int Fs::Fstat(int fd, StatCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (fd < 0) {
    return UV_EBADF;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    FileStat stat;
    if (status == 0) {
      const uv_stat_t* native = uv_fs_get_statbuf(raw);
      if (native != nullptr) {
        stat = ToFileStat(*native);
      }
    }
    if (done) {
      done(status, stat);
    }
  };
  return Post(state_, request,
              uv_fs_fstat(loop_->raw(), &request->request, static_cast<uv_file>(fd), &Fs::OnFs));
}

// --- paths --------------------------------------------------------------------

int Fs::Stat(std::string path, StatCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    FileStat stat;
    if (status == 0) {
      const uv_stat_t* native = uv_fs_get_statbuf(raw);
      if (native != nullptr) {
        stat = ToFileStat(*native);
      }
    }
    if (done) {
      done(status, stat);
    }
  };
  return Post(state_, request,
              uv_fs_stat(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Lstat(std::string path, StatCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    FileStat stat;
    if (status == 0) {
      const uv_stat_t* native = uv_fs_get_statbuf(raw);
      if (native != nullptr) {
        stat = ToFileStat(*native);
      }
    }
    if (done) {
      done(status, stat);
    }
  };
  return Post(state_, request,
              uv_fs_lstat(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Unlink(std::string path, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_unlink(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Mkdir(std::string path, int mode, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_mkdir(loop_->raw(), &request->request, path.c_str(), mode, &Fs::OnFs));
}

int Fs::Rmdir(std::string path, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_rmdir(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Rename(std::string from, std::string to, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (from.empty() || to.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_rename(loop_->raw(), &request->request, from.c_str(), to.c_str(), &Fs::OnFs));
}

int Fs::CopyFile(std::string from, std::string to, unsigned flags, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (from.empty() || to.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_copyfile(loop_->raw(), &request->request, from.c_str(), to.c_str(),
                             ToCopyFileFlags(flags), &Fs::OnFs));
}

int Fs::Access(std::string path, int mode, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_access(loop_->raw(), &request->request, path.c_str(), mode, &Fs::OnFs));
}

int Fs::Chmod(std::string path, int mode, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_chmod(loop_->raw(), &request->request, path.c_str(), mode, &Fs::OnFs));
}

int Fs::Utime(std::string path, double atime, double mtime, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_utime(loop_->raw(), &request->request, path.c_str(), atime, mtime, &Fs::OnFs));
}

int Fs::Link(std::string existing, std::string new_path, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (existing.empty() || new_path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_link(loop_->raw(), &request->request, existing.c_str(), new_path.c_str(),
                         &Fs::OnFs));
}

int Fs::Symlink(std::string target, std::string link_path, unsigned flags, StatusCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (target.empty() || link_path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t*) {
    if (done) {
      done(status);
    }
  };
  return Post(state_, request,
              uv_fs_symlink(loop_->raw(), &request->request, target.c_str(), link_path.c_str(),
                            static_cast<int>(flags), &Fs::OnFs));
}

int Fs::Readlink(std::string path, PathCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? std::string() : std::string(PathFromRequest(raw)));
    }
  };
  return Post(state_, request,
              uv_fs_readlink(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Realpath(std::string path, PathCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    if (done) {
      done(status, status < 0 ? std::string() : std::string(PathFromRequest(raw)));
    }
  };
  return Post(state_, request,
              uv_fs_realpath(loop_->raw(), &request->request, path.c_str(), &Fs::OnFs));
}

int Fs::Scandir(std::string path, ScandirCallback done) {
  if (loop_ == nullptr) {
    return UV_EINVAL;
  }
  if (path.empty()) {
    return UV_EINVAL;
  }

  auto* request = new FsRequest();
  request->state = state_;
  request->done = [done](int status, uv_fs_t* raw) {
    std::vector<DirEntry> entries;
    if (status == 0) {
      uv_dirent_t native{};
      while (uv_fs_scandir_next(raw, &native) == 0) {
        DirEntry entry;
        if (native.name != nullptr) {
          entry.name.assign(native.name);
        }
        entry.type = ToFileType(native.type);
        entries.push_back(std::move(entry));
      }
    }
    if (done) {
      done(status, std::move(entries));
    }
  };
  return Post(state_, request,
              uv_fs_scandir(loop_->raw(), &request->request, path.c_str(), 0, &Fs::OnFs));
}

// --- File ---------------------------------------------------------------------

int File::Open(Fs* fs, std::string path, unsigned flags, int mode, OpenCallback done) {
  if (fs == nullptr) {
    return UV_EINVAL;
  }
  return fs->Open(std::move(path), flags, mode, [fs, done](int status, int fd) {
    if (status < 0 || fd < 0) {
      if (done) {
        done(status < 0 ? status : UV_EIO, nullptr);
      }
      return;
    }
    std::shared_ptr<File> file(new File(fs, fd));
    if (done) {
      done(0, std::move(file));
    } else {
      file->Close();
    }
  });
}

std::shared_ptr<File> File::Adopt(Fs* fs, int fd) {
  if (fs == nullptr || fd < 0) {
    return nullptr;
  }
  return std::shared_ptr<File>(new File(fs, fd));
}

File::~File() {
  if (fd_ < 0) {
    return;
  }
  // close(2) is cheap and does not touch the loop, so closing right here is
  // both the simplest and the most predictable choice - no task posted to a
  // loop that may already be stopped, no descriptor lingering.
  if (fs_ != nullptr && fs_->loop() != nullptr) {
    uv_fs_t request{};
    uv_fs_close(fs_->loop()->raw(), &request, static_cast<uv_file>(fd_), nullptr);
    uv_fs_req_cleanup(&request);
  }
  fd_ = -1;
}

int File::Read(Buffer buffer, std::int64_t offset, Fs::IoCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Read(fd_, buffer, offset, std::move(done));
}

int File::ReadV(const Buffer* buffers, unsigned count, std::int64_t offset,
                Fs::IoCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->ReadV(fd_, buffers, count, offset, std::move(done));
}

int File::Write(Buffer buffer, std::int64_t offset, Fs::IoCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Write(fd_, buffer, offset, std::move(done));
}

int File::WriteV(const Buffer* buffers, unsigned count, std::int64_t offset,
                 Fs::IoCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->WriteV(fd_, buffers, count, offset, std::move(done));
}

int File::Fsync(Fs::StatusCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Fsync(fd_, std::move(done));
}

int File::Fdatasync(Fs::StatusCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Fdatasync(fd_, std::move(done));
}

int File::Ftruncate(std::int64_t size, Fs::StatusCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Ftruncate(fd_, size, std::move(done));
}

int File::Fstat(Fs::StatCallback done) {
  if (fd_ < 0 || fs_ == nullptr) {
    return UV_EBADF;
  }
  return fs_->Fstat(fd_, std::move(done));
}

void File::Close() {
  if (fd_ < 0) {
    return;
  }
  const int fd = fd_;
  fd_ = -1;
  if (fs_ != nullptr) {
    fs_->Close(fd);
  }
}

}  // namespace uvpp
