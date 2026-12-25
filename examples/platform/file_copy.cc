// Parallel, chunked file copy on top of uvpp::Fs.
//
// SPDX-License-Identifier: MIT
//
// usage: uvpp_example_file_copy [src dst [parallel]]
//
// Without arguments the example generates a 64 MiB file in the temp directory,
// copies it with |parallel| concurrent pread/pwrite pairs, prints the achieved
// throughput, samples a few chunks to prove the copy is byte identical, and
// finally removes both files.
//
// Why this shape: every chunk carries an explicit offset, so the reads and the
// writes of one descriptor may overlap on libuv's thread pool. Nothing is
// copied inside uvpp; the chunk buffers are reused across the whole copy and
// the in-flight window is bounded by |parallel|.

#include <uvpp/uvpp.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace {

using uvpp::Buffer;
using uvpp::FileStat;
using uvpp::Fs;
using uvpp::LoopThread;

constexpr std::size_t kChunk = 1024 * 1024;
constexpr std::size_t kGeneratedSize = 64 * 1024 * 1024;
constexpr std::size_t kSamples = 4;

char PatternAt(std::uint64_t offset) {
  return static_cast<char>((offset * 31 + 7) & 0xFF);
}

void FillPattern(char* data, std::uint64_t offset, std::size_t length) {
  for (std::size_t i = 0; i < length; ++i) {
    data[i] = PatternAt(offset + i);
  }
}

bool WaitFor(const std::function<bool()>& predicate, std::chrono::seconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    uv_sleep(5);
  }
  return true;
}

/// Windowed copier: keeps |parallel| chunk transfers in flight and reuses one
/// buffer per slot.
class Copier {
 public:
  Copier(std::shared_ptr<Fs> fs, int src_fd, int dst_fd, std::uint64_t size,
         std::size_t parallel)
      : fs_(std::move(fs)),
        src_fd_(src_fd),
        dst_fd_(dst_fd),
        size_(size),
        parallel_(parallel < 1 ? 1 : parallel),
        buffers_(parallel_),
        busy_(parallel_, false) {
    for (auto& buffer : buffers_) {
      buffer.resize(kChunk);
    }
  }

  void Start(std::function<void(int error)> done) {
    done_ = std::move(done);
    started_ = std::chrono::steady_clock::now();
    Pump();
    MaybeFinish();
  }

  std::uint64_t bytes() const { return written_; }

  double ElapsedMs() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started_)
        .count();
  }

 private:
  void Pump() {
    while (error_ == 0 && in_flight_ < parallel_ && next_offset_ < size_) {
      std::size_t slot = 0;
      while (slot < busy_.size() && busy_[slot]) {
        ++slot;
      }
      if (slot == busy_.size()) {
        return;
      }

      const std::uint64_t offset = next_offset_;
      const std::size_t length =
          static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, size_ - offset));
      next_offset_ += length;
      busy_[slot] = true;
      ++in_flight_;

      fs_->Read(src_fd_, Buffer(buffers_[slot].data(), length),
                static_cast<std::int64_t>(offset),
                [this, slot, offset, length](int status, std::size_t count) {
                  if (status < 0 || count != length) {
                    Fail(status < 0 ? status : UV_EIO);
                    return;
                  }
                  fs_->Write(dst_fd_, Buffer(buffers_[slot].data(), length),
                             static_cast<std::int64_t>(offset),
                             [this, slot, length](int write_status, std::size_t written) {
                               if (write_status < 0 || written != length) {
                                 Fail(write_status < 0 ? write_status : UV_EIO);
                                 return;
                               }
                               busy_[slot] = false;
                               --in_flight_;
                               written_ += length;
                               Pump();
                               MaybeFinish();
                             });
                });
    }
  }

  void Fail(int error) {
    if (error_ == 0) {
      error_ = error;
    }
    MaybeFinish();
  }

  void MaybeFinish() {
    if (done_ == nullptr) {
      return;
    }
    if (error_ != 0 || (in_flight_ == 0 && next_offset_ >= size_)) {
      auto done = std::move(done_);
      done_ = nullptr;
      done(error_);
    }
  }

  std::shared_ptr<Fs> fs_;
  int src_fd_ = -1;
  int dst_fd_ = -1;
  std::uint64_t size_ = 0;
  std::size_t parallel_ = 1;
  std::vector<std::vector<char>> buffers_;
  std::vector<bool> busy_;
  std::uint64_t next_offset_ = 0;
  std::uint64_t written_ = 0;
  std::size_t in_flight_ = 0;
  int error_ = 0;
  std::function<void(int)> done_;
  std::chrono::steady_clock::time_point started_{};
};

/// Result of the sampled comparison, shared between the copy of the data and
/// the lambdas that outlive this stack frame.
struct Verification {
  std::vector<std::vector<char>> from_source;
  std::vector<std::vector<char>> from_copy;
  std::vector<std::uint64_t> offsets;
  int pending = 0;
  int error = 0;
};

std::string TempPath(const char* name) {
  char dir[512];
  std::size_t length = sizeof(dir);
  const std::string base = uv_os_tmpdir(dir, &length) == 0 ? std::string(dir) : std::string(".");
  return base + "/" + name + "_" + std::to_string(static_cast<long long>(uv_os_getpid()));
}

void RemoveFileSync(const std::string& path) {
  uv_fs_t request{};
  uv_fs_unlink(nullptr, &request, path.c_str(), nullptr);
  uv_fs_req_cleanup(&request);
}

}  // namespace

int main(int argc, char** argv) {
  bool generated = argc < 3;
  std::string src;
  std::string dst;
  std::size_t parallel = 4;

  // A single numeric argument means "generated file, this parallelism".
  if (argc == 2) {
    const long value = std::strtol(argv[1], nullptr, 10);
    if (value > 0) {
      generated = true;
      parallel = static_cast<std::size_t>(value);
    }
  }

  if (generated) {
    src = TempPath("uvpp_copy_src");
    dst = TempPath("uvpp_copy_dst");
  } else {
    src = argv[1];
    dst = argv[2];
    if (argc >= 4) {
      const long value = std::strtol(argv[3], nullptr, 10);
      if (value > 0) {
        parallel = static_cast<std::size_t>(value);
      }
    }
  }

  LoopThread thread("uvpp.fs.copy");
  const int start_status = thread.Start();
  if (start_status < 0) {
    std::printf("loop start failed: %s\n", uvpp::StrError(start_status).c_str());
    return 1;
  }

  std::shared_ptr<Fs> fs;
  std::unique_ptr<Copier> copier;
  std::vector<std::vector<char>> chunks;
  int make_status = 0;
  int open_status = 1;  // 1 == "callback has not run yet"
  int src_fd = -1;
  int dst_fd = -1;
  std::uint64_t src_size = 0;
  std::uint64_t dst_size = 0;
  int copy_done = 0;
  int copy_error = 0;
  int exit_code = 0;

  const bool submitted = thread.RunInLoopSync([&]() {
    fs = thread.loop()->MakeFs(&make_status);
    if (!fs) {
      return;
    }
    if (!generated) {
      fs->Open(src, uvpp::fs::kReadOnly, 0, [&](int status, int fd) {
        open_status = status;
        src_fd = fd;
      });
      return;
    }

    // Phase 1: generate the source, every chunk submitted at once. The counter
    // lives on the heap because the completion lambdas outlive this frame.
    chunks.resize(kGeneratedSize / kChunk);
    auto remaining = std::make_shared<int>(static_cast<int>(chunks.size()));
    fs->Open(src, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
             [&, remaining](int status, int fd) {
               open_status = status;
               src_fd = fd;
               if (status < 0) {
                 return;
               }
               for (std::size_t i = 0; i < chunks.size(); ++i) {
                 chunks[i].resize(kChunk);
                 FillPattern(chunks[i].data(), static_cast<std::uint64_t>(i) * kChunk, kChunk);
                 const int rc = fs->Write(
                     fd, Buffer(chunks[i].data(), kChunk),
                     static_cast<std::int64_t>(i) * static_cast<std::int64_t>(kChunk),
                     [remaining](int write_status, std::size_t) {
                       if (write_status < 0) {
                         std::printf("generate failed: %s\n",
                                     uvpp::StrError(write_status).c_str());
                       }
                       --(*remaining);
                     });
                 if (rc < 0) {
                   std::printf("generate submit failed: %s\n", uvpp::StrError(rc).c_str());
                   --(*remaining);
                 }
               }
             });
  });

  if (!submitted) {
    std::printf("the loop is not available\n");
    thread.Stop();
    thread.Join();
    return 1;
  }
  if (make_status < 0) {
    std::printf("MakeFs failed: %s\n", uvpp::StrError(make_status).c_str());
    thread.Stop();
    thread.Join();
    return 1;
  }

  if (!WaitFor([&]() { return open_status != 1; }, std::chrono::seconds(30))) {
    std::printf("open timed out\n");
    exit_code = 1;
  } else if (open_status < 0) {
    std::printf("open %s failed: %s\n", src.c_str(), uvpp::StrError(open_status).c_str());
    exit_code = 1;
  }

  // Wait for the fixture (when generated) to be flushed through the same cache.
  if (exit_code == 0 && generated) {
    if (!WaitFor([&]() { return fs->Pending() == 0; }, std::chrono::seconds(60))) {
      std::printf("generation timed out\n");
      exit_code = 1;
    }
  }

  // Phase 2: stat, open the destination and start the copy.
  if (exit_code == 0) {
    thread.RunInLoopSync([&]() {
      fs->Fstat(src_fd, [&, fs](int status, FileStat value) {
        if (status < 0) {
          copy_error = status;
          ++copy_done;
          return;
        }
        src_size = value.size;
        fs->Open(dst, uvpp::fs::kReadWrite | uvpp::fs::kCreate | uvpp::fs::kTruncate, 0644,
                 [&, fs](int open_result, int fd) {
                   if (open_result < 0) {
                     copy_error = open_result;
                     ++copy_done;
                     return;
                   }
                   dst_fd = fd;
                   copier.reset(new Copier(fs, src_fd, dst_fd, src_size, parallel));
                   copier->Start([&](int error) {
                     copy_error = error;
                     ++copy_done;
                   });
                 });
      });
    });
    if (!WaitFor([&]() { return copy_done > 0; }, std::chrono::seconds(120))) {
      std::printf("copy timed out\n");
      exit_code = 1;
    } else if (copy_error != 0) {
      std::printf("copy failed: %s\n", uvpp::StrError(copy_error).c_str());
      exit_code = 1;
    }
  }

  // Phase 3: compare sizes and a handful of chunks, then close everything.
  auto verification = std::make_shared<Verification>();
  int verify_started = 0;
  int verify_error = 0;

  if (exit_code == 0) {
    verification->from_source.resize(kSamples);
    verification->from_copy.resize(kSamples);
    const std::uint64_t chunk_size = std::min<std::uint64_t>(kChunk, src_size);
    const std::uint64_t step =
        src_size > chunk_size ? (src_size - chunk_size) / (kSamples - 1) : 0;
    for (std::size_t i = 0; i < kSamples; ++i) {
      verification->offsets.push_back(step * i);
    }

    thread.RunInLoopSync([&, verification]() {
      fs->Fstat(dst_fd, [&, verification](int status, FileStat value) {
        if (status < 0) {
          verify_error = status;
          ++verify_started;
          return;
        }
        dst_size = value.size;
        verification->pending = static_cast<int>(kSamples * 2);
        ++verify_started;
        for (std::size_t i = 0; i < kSamples; ++i) {
          const std::uint64_t offset = verification->offsets[i];
          const std::size_t length = static_cast<std::size_t>(
              std::min<std::uint64_t>(kChunk, src_size - offset));
          verification->from_source[i].resize(length);
          verification->from_copy[i].resize(length);

          fs->Read(src_fd, Buffer(verification->from_source[i].data(), length),
                   static_cast<std::int64_t>(offset),
                   [verification, i, length](int read_status, std::size_t count) {
                     if (read_status < 0 || count != length) {
                       verification->error = read_status < 0 ? read_status : UV_EIO;
                     }
                     --verification->pending;
                   });
          fs->Read(dst_fd, Buffer(verification->from_copy[i].data(), length),
                   static_cast<std::int64_t>(offset),
                   [verification, i, length](int read_status, std::size_t count) {
                     if (read_status < 0 || count != length) {
                       verification->error = read_status < 0 ? read_status : UV_EIO;
                     }
                     --verification->pending;
                   });
        }
      });
    });
    if (!WaitFor([&]() { return verify_started > 0 && verification->pending == 0; },
                 std::chrono::seconds(60))) {
      std::printf("verification timed out\n");
      exit_code = 1;
    }
  }

  thread.RunInLoopSync([&]() {
    if (src_fd >= 0) {
      fs->Close(src_fd);
    }
    if (dst_fd >= 0) {
      fs->Close(dst_fd);
    }
  });

  if (exit_code == 0) {
    int compare_error = verify_error != 0 ? verify_error : verification->error;
    for (std::size_t i = 0; i < kSamples && compare_error == 0; ++i) {
      if (verification->from_source[i] != verification->from_copy[i]) {
        compare_error = UV_EIO;
      }
    }
    if (compare_error != 0) {
      std::printf("verification failed: %s\n", uvpp::StrError(compare_error).c_str());
      exit_code = 1;
    } else if (dst_size != src_size) {
      std::printf("size mismatch: %llu != %llu\n", static_cast<unsigned long long>(dst_size),
                  static_cast<unsigned long long>(src_size));
      exit_code = 1;
    } else {
      const double seconds = copier->ElapsedMs() / 1000.0;
      const double bytes = static_cast<double>(copier->bytes());
      const bool use_MiB = bytes >= 1024.0 * 1024.0;
      const double value = use_MiB ? bytes / (1024.0 * 1024.0) : bytes / 1024.0;
      const double rate = seconds > 0 ? value / seconds : 0.0;
      std::printf("copied %.1f %s in %.1f ms -> %.1f %s/s (parallel=%zu)\n", value,
                  use_MiB ? "MiB" : "KiB", copier->ElapsedMs(), rate, use_MiB ? "MiB" : "KiB",
                  parallel);
      std::printf("%zu sampled chunks of %llu bytes are identical\n", kSamples,
                  static_cast<unsigned long long>(src_size < kChunk ? src_size : kChunk));
    }
  }

  thread.Stop();
  thread.Join();

  if (generated) {
    RemoveFileSync(src);
    RemoveFileSync(dst);
  }
  return exit_code;
}
