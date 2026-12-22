// Asynchronous filesystem tests (uvpp::Fs / uvpp::File).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Buffer;
using uvpp::File;
using uvpp::FileStat;
using uvpp::Fs;
using uvpp::LoopThread;

/// "callback has not run yet" sentinel; a real status is 0 or negative.
constexpr int kPending = 1;
constexpr std::size_t kChunk = 64 * 1024;

std::string UniquePath(const char* tag, const char* suffix = "") {
  static std::atomic<int> counter{0};
  char tmp[512];
  std::size_t length = sizeof(tmp);
  std::string base = uv_os_tmpdir(tmp, &length) == 0 ? std::string(tmp) : std::string(".");
  base += "/uvpp_fs_";
  base += tag;
  base += "_";
  base += std::to_string(static_cast<long long>(uv_os_getpid()));
  base += "_";
  base += std::to_string(counter.fetch_add(1));
  base += suffix;
  return base;
}

/// Synchronous helpers, only used to set up and tear down the fixtures.
void RemoveFile(const std::string& path) {
  uv_fs_t request{};
  uv_fs_unlink(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
}

void MakeDir(const std::string& path) {
  uv_fs_t request{};
  uv_fs_mkdir(nullptr, &request, path.c_str(), 0755, nullptr);
  uv_fs_req_cleanup(&request);
}

bool FileExists(const std::string& path) {
  uv_fs_t request{};
  const int rc = uv_fs_access(nullptr, &request, path.c_str(), 0, nullptr);
  uv_fs_req_cleanup(&request);
  return rc == 0;
}

}  // namespace

UVPP_TEST(fs, write_then_read_back_at_offset) {
  LoopThread thread("uvpp.fs.basic");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("basic");

  std::shared_ptr<Fs> fs;
  int make_status = 0;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> fd{-1};
  uvpp_test::Cell<int> write_status{kPending};
  uvpp_test::Cell<std::size_t> written{0};
  uvpp_test::Cell<int> fsync_status{kPending};
  uvpp_test::Cell<int> stat_status{kPending};
  uvpp_test::Guarded<FileStat> stat;
  uvpp_test::Cell<int> read_status{kPending};
  uvpp_test::Cell<std::size_t> read_bytes{0};
  uvpp_test::Cell<int> close_status{kPending};
  uvpp_test::Cell<int> unlink_status{kPending};

  char out[] = "hello world";
  char in[32] = {0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs(&make_status);
    if (!fs) {
      return;
    }
    CHECK_EQ(fs->Pending(), 0);
    CHECK_EQ(fs->Open(path, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
                      [&](int status, int opened) {
                        fd = opened;
                        open_status = status;  // flag last: it publishes |fd|
                      }),
             0);
  }));
  CHECK_EQ(make_status, 0);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);
  CHECK(fd >= 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(fs->Write(fd, Buffer(out, sizeof(out) - 1), 0,
                       [&](int status, std::size_t count) {
                         written = count;
                         write_status = status;  // flag last: publishes |written|
                       }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status != kPending; }));
  CHECK_EQ(write_status, 0);
  CHECK_EQ(written.get(), std::size_t{11});
  CHECK_EQ(fs->Pending(), 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(fs->Fsync(fd, [&](int status) { fsync_status = status; }), 0);
    CHECK_EQ(fs->Fstat(fd, [&](int status, FileStat value) {
               stat.with([&](FileStat& slot) { slot = value; });
               stat_status = status;  // flag last: it publishes |stat|
             }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return fsync_status != kPending && stat_status != kPending; }));
  CHECK_EQ(fsync_status, 0);
  CHECK_EQ(stat_status, 0);
  CHECK_EQ(stat.with([](const FileStat& value) { return value.size; }), std::uint64_t{11});
  CHECK_TRUE(stat.with([](const FileStat& value) { return value.IsFile(); }));

  // Positioned read: 5 bytes starting at offset 6.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(fs->Read(fd, Buffer(in, 5), 6,
                      [&](int status, std::size_t count) {
                        read_bytes = count;
                        read_status = status;  // flag last: publishes |read_bytes|
                      }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_status != kPending; }));
  CHECK_EQ(read_status, 0);
  CHECK_EQ(read_bytes.get(), std::size_t{5});
  // |in| is filled by the thread pool, so it is read on the loop thread.
  thread.RunInLoopSync([&]() { CHECK_EQ(std::string(in, 5), std::string("world")); });

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(fs->Close(fd, [&](int status) { close_status = status; }), 0);
    CHECK_EQ(fs->Unlink(path, [&](int status) { unlink_status = status; }), 0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return close_status != kPending && unlink_status != kPending; }));
  CHECK_EQ(close_status, 0);
  CHECK_EQ(unlink_status, 0);
  CHECK_FALSE(FileExists(path));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, parallel_chunk_writes_and_reads_share_one_descriptor) {
  LoopThread thread("uvpp.fs.parallel");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("parallel");
  constexpr int kChunks = 4;

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> fd{-1};
  uvpp_test::Cell<int> writes_done{0};
  uvpp_test::Cell<int> reads_done{0};
  uvpp_test::Cell<int> write_error{0};
  uvpp_test::Cell<int> read_error{0};
  uvpp_test::Cell<std::uint64_t> final_size{0};

  std::vector<char> source[kChunks];
  std::vector<char> target[kChunks];
  for (int i = 0; i < kChunks; ++i) {
    source[i].assign(kChunk, static_cast<char>('A' + i));
    target[i].assign(kChunk, 0);
  }

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    if (!fs) {
      return;
    }
    fs->Open(path, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
             [&](int status, int opened) {
               open_status = status;
               fd = opened;
               if (status < 0) {
                 return;
               }
               // Four independent writes on the same descriptor, each with its
               // own offset: they run concurrently on the thread pool.
               for (int i = 0; i < kChunks; ++i) {
                 const std::int64_t offset = static_cast<std::int64_t>(i) * kChunk;
                 fs->Write(fd, Buffer(source[i].data(), source[i].size()), offset,
                           [&](int result, std::size_t count) {
                             if (result != 0 || count != kChunk) {
                               write_error = result != 0 ? result : UV_EIO;
                             }
                             writes_done = writes_done.get() + 1;
                           });
               }
             });
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);
  CHECK(fd.get() >= 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return writes_done.get() == kChunks; }));
  CHECK_EQ(write_error.get(), 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Fstat(fd, [&](int status, FileStat value) {
      if (status == 0) {
        final_size = value.size;
      }
    });
    for (int i = 0; i < kChunks; ++i) {
      const std::int64_t offset = static_cast<std::int64_t>(i) * kChunk;
      fs->Read(fd, Buffer(target[i].data(), target[i].size()), offset,
               [&](int result, std::size_t count) {
                 if (result != 0 || count != kChunk) {
                   read_error = result != 0 ? result : UV_EIO;
                 }
                 reads_done = reads_done.get() + 1;
               });
    }
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return reads_done.get() == kChunks && final_size.get() != 0;
  }));
  CHECK_EQ(read_error.get(), 0);
  CHECK_EQ(final_size.get(), static_cast<std::uint64_t>(kChunks) * kChunk);
  // |target| is filled by the thread pool, so it is compared on the loop thread.
  thread.RunInLoopSync([&]() {
    for (int i = 0; i < kChunks; ++i) {
      CHECK(source[i] == target[i]);
    }
    CHECK_EQ(fs->Pending(), 0);
  });

  CHECK_TRUE(thread.RunInLoopSync([&]() { fs->Close(fd); }));
  RemoveFile(path);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, vectored_write_and_read) {
  LoopThread thread("uvpp.fs.vectored");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("vectored");

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> fd{-1};
  uvpp_test::Cell<int> write_status{kPending};
  uvpp_test::Cell<std::size_t> written{0};
  uvpp_test::Cell<int> read_status{kPending};
  uvpp_test::Cell<std::size_t> read_bytes{0};

  char alpha[] = "alpha";
  char dash[] = "-";
  char beta[] = "beta";
  char first[8] = {0};
  char second[8] = {0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    fs->Open(path, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
             [&](int status, int opened) {
               open_status = status;
               fd = opened;
             });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    Buffer parts[3] = {Buffer(alpha, 5), Buffer(dash, 1), Buffer(beta, 4)};
    // One writev() for the three buffers.
    CHECK_EQ(fs->WriteV(fd, parts, 3, 0,
                        [&](int status, std::size_t count) {
                          written = count;
                          write_status = status;  // flag last: publishes |written|
                        }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status != kPending; }));
  CHECK_EQ(write_status, 0);
  CHECK_EQ(written.get(), std::size_t{10});

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    Buffer parts[2] = {Buffer(first, 5), Buffer(second, 5)};
    // One readv() into two buffers.
    CHECK_EQ(fs->ReadV(fd, parts, 2, 0,
                       [&](int status, std::size_t count) {
                         read_bytes = count;
                         read_status = status;  // flag last: publishes |read_bytes|
                       }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_status != kPending; }));
  CHECK_EQ(read_status, 0);
  CHECK_EQ(read_bytes.get(), std::size_t{10});
  // The readv() payload is filled by the thread pool: compare on the loop thread.
  thread.RunInLoopSync([&]() {
    CHECK_EQ(std::string(first, 5), std::string("alpha"));
    CHECK_EQ(std::string(second, 5), std::string("-beta"));
  });

  CHECK_TRUE(thread.RunInLoopSync([&]() { fs->Close(fd); }));
  RemoveFile(path);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, append_mode_writes_at_the_end) {
  LoopThread thread("uvpp.fs.append");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("append");

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> fd{-1};
  uvpp_test::Cell<int> writes_done{0};
  uvpp_test::Cell<int> write_error{0};
  uvpp_test::Cell<std::uint64_t> size{0};

  char one[] = "one";
  char two[] = "two";

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    fs->Open(path, uvpp::fs::kWriteOnly | uvpp::fs::kCreate | uvpp::fs::kAppend, 0644,
             [&](int status, int opened) {
               open_status = status;
               fd = opened;
               if (status < 0) {
                 return;
               }
               for (char* piece : {one, two}) {
                 const std::size_t length = std::strlen(piece);
                 fs->Write(fd, Buffer(piece, length), uvpp::fs::kCurrentOffset,
                           [&](int result, std::size_t count) {
                             if (result != 0 || count == 0) {
                               write_error = result != 0 ? result : UV_EIO;
                             }
                             writes_done = writes_done.get() + 1;
                           });
               }
             });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return writes_done.get() == 2; }));
  CHECK_EQ(write_error.get(), 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Fstat(fd, [&](int status, FileStat value) {
      if (status == 0) {
        size = value.size;
      }
    });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return size.get() != 0; }));
  CHECK_EQ(size.get(), std::uint64_t{6});

  CHECK_TRUE(thread.RunInLoopSync([&]() { fs->Close(fd); }));
  RemoveFile(path);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, sendfile_copies_the_source) {
  LoopThread thread("uvpp.fs.sendfile");
  CHECK_EQ(thread.Start(), 0);

  const std::string from = UniquePath("sendfile_src");
  const std::string to = UniquePath("sendfile_dst");

  std::shared_ptr<Fs> fs;
  int from_fd = -1;
  int to_fd = -1;
  std::atomic<int> opened{0};
  std::atomic<int> copied{kPending};
  std::atomic<std::size_t> copied_bytes{0};
  std::atomic<std::uint64_t> size{0};
  std::atomic<int> read_status{kPending};

  std::string payload = "the quick brown fox jumps over the lazy dog";
  char check[64] = {0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    const unsigned create_flags = uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate;
    fs->Open(from, create_flags, 0644, [&, fs, create_flags](int status, int fd) {
      from_fd = fd;
      if (status < 0) {
        return;
      }
      // SendFile() reads from_fd and runs on the same thread pool as Write():
      // issuing it before the write completed made this test copy a half
      // written file once in every few dozen runs. Chain it on the write.
      fs->Write(fd, Buffer(&payload[0], payload.size()), 0,
                [&, fs, create_flags](int write_status, std::size_t) {
                  if (write_status < 0) {
                    return;
                  }
                  fs->Open(to, create_flags, 0644, [&, fs](int status2, int fd2) {
                    to_fd = fd2;
                    if (status2 < 0) {
                      return;
                    }
                    opened.store(1);
                    // sendfile: the copy happens inside the kernel, no user space buffer.
                    fs->SendFile(fd2, from_fd, 0, payload.size(),
                                 [&](int result, std::size_t count) {
                                   copied_bytes.store(count);
                                   copied.store(result);
                                 });
                  });
                });
    });
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return opened.load() == 1 && copied.load() != kPending; }));
  CHECK_EQ(copied.load(), 0);
  CHECK_EQ(copied_bytes.load(), payload.size());

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Fstat(to_fd, [&](int status, FileStat value) {
      if (status == 0) {
        size.store(value.size);
      }
    });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return size.load() != 0; }));
  CHECK_EQ(size.load(), static_cast<std::uint64_t>(payload.size()));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Read(to_fd, Buffer(check, payload.size()), 0,
             [&](int status, std::size_t transferred) {
               read_status.store(status == 0 && transferred == payload.size() ? 0 : -1);
             });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_status.load() != kPending; }));
  CHECK_EQ(read_status.load(), 0);
  CHECK_EQ(std::string(check, payload.size()), payload);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Close(from_fd);
    fs->Close(to_fd);
  }));
  RemoveFile(from);
  RemoveFile(to);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, mkdir_scandir_copyfile_rename_and_rmdir) {
  LoopThread thread("uvpp.fs.tree");
  CHECK_EQ(thread.Start(), 0);

  const std::string dir = UniquePath("tree");
  const std::string extra = dir + "_extra";
  const std::string a = dir + "/a.txt";
  const std::string b = dir + "/b.txt";
  const std::string copy = dir + "/a.copy";
  const std::string renamed = dir + "/c.txt";
  MakeDir(dir);

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> mkdir_status{kPending};
  uvpp_test::Cell<int> status_open{0};
  uvpp_test::Cell<int> created{0};
  uvpp_test::Cell<int> scandir_status{kPending};
  uvpp_test::Guarded<std::vector<uvpp::DirEntry>> entries;
  uvpp_test::Cell<int> copy_status{kPending};
  uvpp_test::Cell<int> rename_status{kPending};
  uvpp_test::Cell<int> unlink_status{kPending};
  uvpp_test::Cell<int> rmdir_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    fs->Mkdir(extra, 0755, [&](int status) { mkdir_status = status; });
    fs->Open(a, uvpp::fs::kWriteOnly | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
             [&](int status, int fd) {
               status_open = status;
               if (status < 0) {
                 return;
               }
               created = created.get() + 1;
               fs->Close(fd);
             });
    fs->Open(b, uvpp::fs::kWriteOnly | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
             [&](int status, int fd) {
               if (status < 0) {
                 status_open = status;
                 return;
               }
               created = created.get() + 1;
               fs->Close(fd);
             });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return created.get() == 2 && mkdir_status != kPending;
  }));
  CHECK_EQ(status_open.get(), 0);
  CHECK_EQ(mkdir_status, 0);
  CHECK_TRUE(FileExists(extra));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Scandir(dir, [&](int status, std::vector<uvpp::DirEntry> list) {
      scandir_status = status;
      entries.with([&](std::vector<uvpp::DirEntry>& slot) { slot = std::move(list); });
    });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return scandir_status != kPending; }));
  CHECK_EQ(scandir_status, 0);
  entries.with([](const std::vector<uvpp::DirEntry>& list) {
    CHECK_EQ(list.size(), std::size_t{2});
    for (const auto& entry : list) {
      CHECK_TRUE(entry.name == "a.txt" || entry.name == "b.txt");
      CHECK_TRUE(entry.type == uvpp::FileType::kFile);
    }
  });

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->CopyFile(a, copy, 0, [&](int status) { copy_status = status; });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return copy_status != kPending; }));
  CHECK_EQ(copy_status, 0);
  CHECK_TRUE(FileExists(copy));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs->Rename(copy, renamed, [&](int status) { rename_status = status; });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return rename_status != kPending; }));
  CHECK_EQ(rename_status, 0);
  CHECK_TRUE(FileExists(renamed));
  CHECK_FALSE(FileExists(copy));

  // The counters live on the heap: the callbacks run after RunInLoopSync()
  // returned, so a stack local captured by reference would dangle.
  auto unlink_remaining = std::make_shared<int>(3);
  auto unlink_error = std::make_shared<int>(0);
  CHECK_TRUE(thread.RunInLoopSync([&, unlink_remaining, unlink_error]() {
    auto on_unlink = [&, unlink_remaining, unlink_error](int status) {
      if (status != 0) {
        *unlink_error = status;
      }
      if (--(*unlink_remaining) == 0) {
        unlink_status = *unlink_error;
      }
    };
    fs->Unlink(a, on_unlink);
    fs->Unlink(b, on_unlink);
    fs->Unlink(renamed, on_unlink);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return unlink_status != kPending; }));
  CHECK_EQ(unlink_status, 0);

  auto rmdir_remaining = std::make_shared<int>(2);
  auto rmdir_error = std::make_shared<int>(0);
  CHECK_TRUE(thread.RunInLoopSync([&, rmdir_remaining, rmdir_error]() {
    auto on_rmdir = [&, rmdir_remaining, rmdir_error](int status) {
      if (status != 0) {
        *rmdir_error = status;
      }
      if (--(*rmdir_remaining) == 0) {
        rmdir_status = *rmdir_error;
      }
    };
    fs->Rmdir(dir, on_rmdir);
    fs->Rmdir(extra, on_rmdir);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return rmdir_status != kPending; }));
  CHECK_EQ(rmdir_status, 0);
  CHECK_FALSE(FileExists(dir));
  CHECK_FALSE(FileExists(extra));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, missing_paths_report_enoent) {
  LoopThread thread("uvpp.fs.enoent");
  CHECK_EQ(thread.Start(), 0);

  const std::string missing = UniquePath("missing", ".nope");
  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> stat_status{kPending};
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> access_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    fs->Stat(missing, [&](int status, FileStat) { stat_status = status; });
    fs->Open(missing, uvpp::fs::kReadOnly, 0,
             [&](int status, int) { open_status = status; });
    fs->Access(missing, uvpp::fs::kReadable, [&](int status) { access_status = status; });
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return stat_status != kPending && open_status != kPending && access_status != kPending;
  }));
  CHECK_EQ(stat_status, UV_ENOENT);
  CHECK_EQ(open_status, UV_ENOENT);
  CHECK_EQ(access_status, UV_ENOENT);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, invalid_arguments_are_rejected_with_error_codes) {
  LoopThread thread("uvpp.fs.invalid");
  CHECK_EQ(thread.Start(), 0);

  int create_status = 0;
  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> open_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_TRUE(Fs::Create(nullptr, &create_status) == nullptr);
    CHECK_EQ(create_status, UV_EINVAL);

    fs = thread.loop()->MakeFs();
    CHECK_TRUE(fs != nullptr);

    // No access bits at all.
    CHECK_EQ(fs->Open("whatever", 0, 0644, [&](int status, int) { open_status = status; }),
             UV_EINVAL);
    // Empty path.
    CHECK_EQ(fs->Open("", uvpp::fs::kReadOnly, 0, {}), UV_EINVAL);
    // Closed descriptor.
    CHECK_EQ(fs->Write(-1, Buffer(), 0, {}), UV_EBADF);
    // No buffers.
    CHECK_EQ(fs->ReadV(0, nullptr, 0, 0, {}), UV_EINVAL);
    // Nothing was queued.
    CHECK_EQ(fs->Pending(), 0);
  }));
  CHECK_EQ(open_status, kPending);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, file_raii_closes_the_descriptor) {
  LoopThread thread("uvpp.fs.file");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("file");

  std::shared_ptr<Fs> fs;
  std::shared_ptr<File> file;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> unlink_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    File::Open(fs.get(), path, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
               [&](int status, std::shared_ptr<File> opened) {
                 open_status = status;
                 file = std::move(opened);
               });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);
  // |file| is handed over by the loop-thread callback: inspect it there.
  thread.RunInLoopSync([&]() {
    CHECK_TRUE(file != nullptr);
    CHECK_TRUE(file->IsOpen());
    CHECK_EQ(fs->Pending(), 0);
  });

  // The File forwards to its Fs.
  uvpp_test::Cell<int> write_status{kPending};
  char data[] = "abc";
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(file->Write(Buffer(data, 3), uvpp::fs::kCurrentOffset, [&](int status, std::size_t) { write_status = status; }),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status != kPending; }));
  CHECK_EQ(write_status, 0);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    file->Close();
    CHECK_FALSE(file->IsOpen());
    CHECK_EQ(file->Read(Buffer(data, 3)), UV_EBADF);
    file.reset();
    // Windows refuses to unlink an open file, so a successful unlink proves the
    // destructor closed the descriptor.
    fs->Unlink(path, [&](int status) { unlink_status = status; });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return unlink_status != kPending; }));
  CHECK_EQ(unlink_status, 0);
  CHECK_FALSE(FileExists(path));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, file_destructor_closes_an_unclosed_descriptor) {
  LoopThread thread("uvpp.fs.file_dtor");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniquePath("file_dtor");

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> open_status{kPending};
  uvpp_test::Cell<int> unlink_status{kPending};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    File::Open(fs.get(), path, uvpp::fs::kWriteOnly | uvpp::fs::kCreate, 0644,
               [&](int status, std::shared_ptr<File> opened) {
                 open_status = status;
                 // Dropping the only owner without Close() must still release
                 // the descriptor (the destructor closes it).
                 opened.reset();
                 fs->Unlink(path, [&](int result) { unlink_status = result; });
               });
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return open_status != kPending; }));
  CHECK_EQ(open_status, 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return unlink_status != kPending; }));
  CHECK_EQ(unlink_status, 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(fs, pending_counts_in_flight_requests) {
  LoopThread thread("uvpp.fs.pending");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Fs> fs;
  uvpp_test::Cell<int> observed{-1};
  uvpp_test::Cell<int> done{0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs();
    fs->Stat(".", [&](int, FileStat) { done = done.get() + 1; });
    fs->Stat(".", [&](int, FileStat) { done = done.get() + 1; });
    observed = fs->Pending();
  }));
  CHECK_EQ(observed.get(), 2);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.get() == 2; }));
  // Pending() reads loop-owned bookkeeping: ask on the loop thread.
  thread.RunInLoopSync([&]() { CHECK_EQ(fs->Pending(), 0); });

  thread.Stop();
  thread.Join();
}
