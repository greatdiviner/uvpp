// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

// The filesystem module is optional: configure with -DUVPP_FS=OFF to drop it.
#if defined(UVPP_HAS_FS)

#include <uv.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Fs;
class Loop;

namespace fs {

/// Portable subset of open(2) flags.
///
/// libuv wants the platform's own O_* values and those are macros with
/// different values on Windows and POSIX, so uvpp declares its own flags and
/// translates them in one place. Combine them with `|`:
///
///     fs::kWriteOnly | fs::kCreate | fs::kTruncate
enum OpenFlags : unsigned {
  kReadOnly = 1u << 0,
  kWriteOnly = 1u << 1,
  kReadWrite = kReadOnly | kWriteOnly,
  kCreate = 1u << 2,
  kExclusive = 1u << 3,
  kTruncate = 1u << 4,
  kAppend = 1u << 5,
};

/// Access modes for Fs::Access() - the raw POSIX F_OK/R_OK/W_OK/X_OK values,
/// which libuv forwards unchanged on every platform.
enum AccessMode : int {
  kExists = 0,
  kExecutable = 1,
  kWritable = 2,
  kReadable = 4,
};

/// Flags for Fs::CopyFile().
enum CopyFlags : unsigned {
  kCopyExclusive = 1u << 0,  ///< fail when the destination already exists
  kCopyClone = 1u << 1,      ///< try a copy-on-write reflink, fall back to a copy
  kCopyCloneForce = 1u << 2  ///< require the reflink, fail instead of copying
};

/// "Use the descriptor's current position" - pass as Fs::Read()/Write() offset.
constexpr std::int64_t kCurrentOffset = -1;

}  // namespace fs

/// A mutable byte range owned by the caller.
///
/// uvpp never copies file data: the memory must stay valid until the completion
/// callback ran, and one buffer may not exceed 4 GiB (uv_buf_t::len is 32 bit
/// on Windows).
struct Buffer {
  char* data = nullptr;
  std::size_t size = 0;

  Buffer() = default;
  Buffer(char* data, std::size_t size) : data(data), size(size) {}

  static Buffer Of(char* data, std::size_t size) { return Buffer(data, size); }
};

/// The portable part of struct stat.
struct FileStat {
  std::uint64_t dev = 0;
  std::uint64_t mode = 0;
  std::uint64_t nlink = 0;
  std::uint64_t uid = 0;
  std::uint64_t gid = 0;
  std::uint64_t ino = 0;
  std::uint64_t size = 0;
  double atime = 0;
  double mtime = 0;
  double ctime = 0;
  double birthtime = 0;

  /// st_mode tests that work everywhere: libuv fills st_mode with the POSIX
  /// S_IF* bits on Windows as well.
  bool IsFile() const noexcept { return (mode & 0xF000u) == 0x8000u; }
  bool IsDir() const noexcept { return (mode & 0xF000u) == 0x4000u; }
  bool IsSymlink() const noexcept { return (mode & 0xF000u) == 0xA000u; }
};

enum class FileType : unsigned char {
  kUnknown = 0,
  kFile,
  kDirectory,
  kLink,
  kFifo,
  kSocket,
  kCharacter,
  kBlock,
};

struct DirEntry {
  std::string name;
  FileType type = FileType::kUnknown;
};

namespace detail {

/// In-flight counter shared by an Fs and its requests, so Pending() stays valid
/// even when a request outlives the Fs object.
struct FsState {
  std::atomic<int> pending{0};
};

}  // namespace detail

/// uv_fs_* exposed as an asynchronous, request based API.
///
///     auto fs = loop->MakeFs(&rc);
///     if (fs == nullptr) return rc;
///
///     static char buf[4096];                       // must outlive the read
///     fs->Open(path, fs::kReadOnly, 0, [fs](int status, int fd) {
///       if (status < 0) return;                    // status == UV_ENOENT, ...
///       fs->Read(fd, Buffer(buf, sizeof buf), 0, [fs, fd](int rc, std::size_t n) {
///         if (rc == 0) { /* buf holds n bytes read at offset 0 */ }
///         fs->Close(fd);
///       });
///     });
///
/// A call returns 0 when the request was queued, and a negative libuv code when
/// it could not even be started. The real result arrives in the callback as
/// `status` (0 or negative). The work itself runs on libuv's thread pool, the
/// callback runs on the loop thread.
///
/// Efficiency contract
/// -------------------
/// - **No copies.** |Buffer| points at caller memory; uvpp stores the pointer.
///   The only per-request allocation is the small request struct.
/// - **Pass an explicit offset** (`>= 0`) to get pread/pwrite semantics. Several
///   requests may then run on the same descriptor in parallel on the pool with
///   no seek race and no lock inside uvpp. `fs::kCurrentOffset` gives you plain
///   read/write on the shared file position instead.
/// - **ReadV()/WriteV()** map to a single readv/writev call for scatter/gather.
/// - The 4 GiB per-buffer ceiling comes from uv_buf_t, not from uvpp.
///
/// Threading / lifetime
/// --------------------
/// - Call every method on the loop thread (or before the loop runs).
/// - Requests are not handles: they cannot be closed or cancelled, and libuv
///   always reports them back. Do not destroy the Loop while Pending() > 0 -
///   uv_loop_close() refuses (UV_EBUSY) and the loop memory is leaked rather
///   than freed under a live request.
/// - Closing a descriptor while a request on it is still in flight is a race;
///   wait for the callback first.
class UVPP_API Fs {
 public:
  using StatusCallback = std::function<void(int status)>;
  /// |transferred| is the number of bytes read or written, 0 on error.
  using IoCallback = std::function<void(int status, std::size_t transferred)>;
  /// |stat| is zero filled when |status| < 0.
  using StatCallback = std::function<void(int status, FileStat stat)>;
  /// |fd| is -1 when |status| < 0.
  using OpenCallback = std::function<void(int status, int fd)>;
  using PathCallback = std::function<void(int status, std::string path)>;
  using ScandirCallback = std::function<void(int status, std::vector<DirEntry> entries)>;

  static std::shared_ptr<Fs> Create(Loop* loop, int* error = nullptr);
  ~Fs();

  Fs(const Fs&) = delete;
  Fs& operator=(const Fs&) = delete;

  Loop* loop() const noexcept { return loop_; }

  /// Requests submitted and not yet completed.
  int Pending() const noexcept;

  // --- descriptors -----------------------------------------------------------

  /// Asynchronous open(2). |mode| is only used together with fs::kCreate.
  int Open(std::string path, unsigned flags, int mode, OpenCallback done);
  int Close(int fd, StatusCallback done = {});

  // --- data ------------------------------------------------------------------

  /// |offset| >= 0 reads at that absolute position; fs::kCurrentOffset reads at
  /// the descriptor's shared position.
  int Read(int fd, Buffer buffer, std::int64_t offset, IoCallback done = {});
  /// Scatter read: one readv() covering |count| buffers. The total of all
  /// buffer lengths is what gets read.
  int ReadV(int fd, const Buffer* buffers, unsigned count, std::int64_t offset,
            IoCallback done = {});
  int Write(int fd, Buffer buffer, std::int64_t offset, IoCallback done = {});
  /// Gather write: one writev() over |count| buffers.
  int WriteV(int fd, const Buffer* buffers, unsigned count, std::int64_t offset,
             IoCallback done = {});
  /// Copies |length| bytes between two descriptors (sendfile / CopyFile range).
  int SendFile(int out_fd, int in_fd, std::int64_t offset, std::size_t length,
               IoCallback done = {});

  int Fsync(int fd, StatusCallback done = {});
  int Fdatasync(int fd, StatusCallback done = {});
  int Ftruncate(int fd, std::int64_t size, StatusCallback done = {});
  int Fstat(int fd, StatCallback done);

  // --- paths -----------------------------------------------------------------

  int Stat(std::string path, StatCallback done);
  int Lstat(std::string path, StatCallback done);
  int Unlink(std::string path, StatusCallback done = {});
  int Mkdir(std::string path, int mode, StatusCallback done = {});
  int Rmdir(std::string path, StatusCallback done = {});
  int Rename(std::string from, std::string to, StatusCallback done = {});
  int CopyFile(std::string from, std::string to, unsigned flags = 0, StatusCallback done = {});
  /// |mode| is one of fs::kExists / kReadable / kWritable / kExecutable.
  int Access(std::string path, int mode, StatusCallback done);
  int Chmod(std::string path, int mode, StatusCallback done = {});
  /// Seconds since the epoch, matching uv_fs_utime().
  int Utime(std::string path, double atime, double mtime, StatusCallback done = {});
  int Link(std::string existing, std::string new_path, StatusCallback done = {});
  int Symlink(std::string target, std::string link_path, unsigned flags = 0,
              StatusCallback done = {});
  int Readlink(std::string path, PathCallback done);
  int Realpath(std::string path, PathCallback done);

  /// Reads the whole directory into memory in one go. Entry order is whatever
  /// the OS returns. For directories with millions of entries, prefer libuv's
  /// streaming uv_fs_opendir/readdir API (not wrapped).
  int Scandir(std::string path, ScandirCallback done);

 private:
  explicit Fs(Loop* loop) noexcept;

  static void OnFs(uv_fs_t* request);

  Loop* loop_ = nullptr;
  std::shared_ptr<detail::FsState> state_;
};

/// RAII owner of a uv_file.
///
///     File::Open(fs, path, fs::kReadOnly, 0,
///                [](int status, std::shared_ptr<File> file) { ... });
///
/// The destructor closes the descriptor with a plain close(2) on the calling
/// thread - cheap, and safe from any thread because it does not touch the loop.
/// Like every other uvpp object a File must not outlive its Loop.
class UVPP_API File : public std::enable_shared_from_this<File> {
 public:
  using OpenCallback = std::function<void(int status, std::shared_ptr<File> file)>;

  /// Asynchronous open; |done| runs on the loop thread with the file, or with
  /// (status < 0, nullptr).
  static int Open(Fs* fs, std::string path, unsigned flags, int mode = 0644,
                  OpenCallback done = {});
  /// Wraps an already open descriptor and takes ownership of it.
  static std::shared_ptr<File> Adopt(Fs* fs, int fd);

  ~File();

  File(const File&) = delete;
  File& operator=(const File&) = delete;

  int fd() const noexcept { return fd_; }
  bool IsOpen() const noexcept { return fd_ >= 0; }
  Fs* owner() const noexcept { return fs_; }

  // Convenience forwards to owner(); all return UV_EBADF once closed.
  int Read(Buffer buffer, std::int64_t offset = fs::kCurrentOffset, Fs::IoCallback done = {});
  int ReadV(const Buffer* buffers, unsigned count, std::int64_t offset = fs::kCurrentOffset,
            Fs::IoCallback done = {});
  int Write(Buffer buffer, std::int64_t offset = fs::kCurrentOffset, Fs::IoCallback done = {});
  int WriteV(const Buffer* buffers, unsigned count, std::int64_t offset = fs::kCurrentOffset,
             Fs::IoCallback done = {});
  int Fsync(Fs::StatusCallback done = {});
  int Fdatasync(Fs::StatusCallback done = {});
  int Ftruncate(std::int64_t size, Fs::StatusCallback done = {});
  int Fstat(Fs::StatCallback done);

  /// Invalidates the descriptor immediately and closes it on the thread pool.
  /// Idempotent; the close is fire and forget.
  void Close();

 private:
  File(Fs* fs, int fd) noexcept : fs_(fs), fd_(fd) {}

  Fs* fs_ = nullptr;
  int fd_ = -1;
};

}  // namespace uvpp

#endif  // UVPP_HAS_FS
