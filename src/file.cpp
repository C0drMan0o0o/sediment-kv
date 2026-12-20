#include "sediment/file.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sediment {
namespace {

// macOS rejects a single read(2), write(2) or pread(2) of more than INT_MAX
// bytes with EINVAL, so larger transfers are split. Every caller already loops
// on short transfers.
constexpr size_t kMaxIoBytes = size_t{1} << 30U;

Status PosixError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::strerror(err));
}

// Owns a file descriptor and the path it was opened from (for messages).
class PosixFd {
 public:
  PosixFd(std::string path, int fd) : path_(std::move(path)), fd_(fd) {}
  PosixFd(PosixFd&& other) noexcept
      : path_(std::move(other.path_)), fd_(std::exchange(other.fd_, -1)) {}
  PosixFd(const PosixFd&) = delete;
  PosixFd& operator=(const PosixFd&) = delete;
  PosixFd& operator=(PosixFd&&) = delete;
  ~PosixFd() {
    if (fd_ >= 0) {
      ::close(fd_);  // Failure is only reportable through an explicit Close().
    }
  }

  const std::string& path() const { return path_; }
  int fd() const { return fd_; }

  Status Close() {
    if (fd_ < 0) {
      return Status::OK();
    }
    const int fd = fd_;
    fd_ = -1;  // Never retry close(2): the descriptor is gone even on EINTR.
    if (::close(fd) != 0) {
      return PosixError(path_, errno);
    }
    return Status::OK();
  }

 private:
  std::string path_;
  int fd_;
};

Status SyncFd(const PosixFd& file) {
#ifdef __APPLE__
  // On macOS fsync(2) only pushes data to the drive, which may keep it in a
  // volatile write cache. F_FULLFSYNC asks the drive to flush that cache too.
  // Some file systems and devices reject it (/dev/null with ENODEV, for
  // example), so fall back to fsync there. Errors meaning the data did not
  // reach storage are returned instead: a later fsync could succeed and report
  // writes as durable that were lost.
  int rc = 0;
  do {
    rc = ::fcntl(file.fd(), F_FULLFSYNC);
  } while (rc != 0 && errno == EINTR);
  if (rc == 0) {
    return Status::OK();
  }
  if (errno == EIO || errno == ENOSPC || errno == EDQUOT) {
    return PosixError(file.path(), errno);
  }
#endif
  while (::fsync(file.fd()) != 0) {
    if (errno != EINTR) {
      return PosixError(file.path(), errno);
    }
  }
  return Status::OK();
}

class PosixWritableFile final : public WritableFile {
 public:
  explicit PosixWritableFile(PosixFd file) : file_(std::move(file)) {}

  Status Append(std::string_view data) override {
    if (file_.fd() < 0) {
      return Status::InvalidArgument(file_.path() + ": file is closed");
    }
    while (!data.empty()) {
      const ssize_t written =
          ::write(file_.fd(), data.data(), std::min(data.size(), kMaxIoBytes));
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return PosixError(file_.path(), errno);
      }
      data.remove_prefix(static_cast<size_t>(written));
    }
    return Status::OK();
  }

  Status Sync() override {
    if (file_.fd() < 0) {
      return Status::InvalidArgument(file_.path() + ": file is closed");
    }
    return SyncFd(file_);
  }

  Status Close() override { return file_.Close(); }

 private:
  PosixFd file_;
};

class PosixSequentialFile final : public SequentialFile {
 public:
  explicit PosixSequentialFile(PosixFd file) : file_(std::move(file)) {}

  Status Read(size_t n, char* scratch, std::string_view* result) override {
    for (;;) {
      const ssize_t got = ::read(file_.fd(), scratch, std::min(n, kMaxIoBytes));
      if (got < 0) {
        if (errno == EINTR) {
          continue;
        }
        *result = {};
        return PosixError(file_.path(), errno);
      }
      *result = std::string_view(scratch, static_cast<size_t>(got));
      return Status::OK();
    }
  }

  Status Skip(uint64_t n) override {
    if (::lseek(file_.fd(), static_cast<off_t>(n), SEEK_CUR) < 0) {
      return PosixError(file_.path(), errno);
    }
    return Status::OK();
  }

 private:
  PosixFd file_;
};

class PosixRandomAccessFile final : public RandomAccessFile {
 public:
  explicit PosixRandomAccessFile(PosixFd file) : file_(std::move(file)) {}

  Status Read(uint64_t offset, size_t n, char* scratch,
              std::string_view* result) const override {
    size_t total = 0;
    while (total < n) {
      const ssize_t got =
          ::pread(file_.fd(), scratch + total, std::min(n - total, kMaxIoBytes),
                  static_cast<off_t>(offset + total));
      if (got < 0) {
        if (errno == EINTR) {
          continue;
        }
        *result = {};
        return PosixError(file_.path(), errno);
      }
      if (got == 0) {
        break;  // End of file.
      }
      total += static_cast<size_t>(got);
    }
    *result = std::string_view(scratch, total);
    return Status::OK();
  }

 private:
  PosixFd file_;
};

class PosixFileLock final : public FileLock {
 public:
  // Closing the descriptor releases the lock.
  explicit PosixFileLock(PosixFd file) : file_(std::move(file)) {}

 private:
  PosixFd file_;
};

// open(2) `path` with `flags`, retrying on EINTR. Returns -1 with errno set.
int OpenRetrying(const std::string& path, int flags) {
  int fd = -1;
  do {
    // NOLINTNEXTLINE(bugprone-signed-bitwise): O_* flags are int macros.
    fd = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
  } while (fd < 0 && errno == EINTR);
  return fd;
}

// Open `path` with `flags` and wrap the descriptor in an `Impl`.
template <typename Impl, typename Base>
Status OpenAs(const std::string& path, int flags,
              std::unique_ptr<Base>* result) {
  const int fd = OpenRetrying(path, flags);
  if (fd < 0) {
    result->reset();
    return PosixError(path, errno);
  }
  *result = std::make_unique<Impl>(PosixFd(path, fd));
  return Status::OK();
}

}  // namespace

Status NewWritableFile(const std::string& path,
                       std::unique_ptr<WritableFile>* result) {
  return OpenAs<PosixWritableFile>(path, O_WRONLY | O_CREAT | O_TRUNC, result);
}

Status NewSequentialFile(const std::string& path,
                         std::unique_ptr<SequentialFile>* result) {
  return OpenAs<PosixSequentialFile>(path, O_RDONLY, result);
}

Status NewRandomAccessFile(const std::string& path,
                           std::unique_ptr<RandomAccessFile>* result) {
  return OpenAs<PosixRandomAccessFile>(path, O_RDONLY, result);
}

Status SyncDir(const std::string& path) {
  // NOLINTNEXTLINE(bugprone-signed-bitwise): O_* flags are int macros.
  const int fd = OpenRetrying(path, O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    return PosixError(path, errno);
  }
  PosixFd dir(path, fd);
  Status s = SyncFd(dir);
  if (s.ok()) {
    s = dir.Close();
  }
  return s;
}

Status CreateDirIfMissing(const std::string& path) {
  if (::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST) {
    return Status::OK();
  }
  return PosixError(path, errno);
}

Status GetChildren(const std::string& path, std::vector<std::string>* names) {
  names->clear();
  DIR* dir = ::opendir(path.c_str());
  if (dir == nullptr) {
    return PosixError(path, errno);
  }
  const std::unique_ptr<DIR, int (*)(DIR*)> closer(dir, ::closedir);
  while (true) {
    errno = 0;  // readdir(3) returns null both at the end and on error.
    const dirent* entry = ::readdir(dir);
    if (entry == nullptr) {
      break;
    }
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..") {
      names->emplace_back(name);
    }
  }
  if (errno != 0) {
    return PosixError(path, errno);
  }
  return Status::OK();
}

Status RemoveFile(const std::string& path) {
  if (::unlink(path.c_str()) != 0) {
    return PosixError(path, errno);
  }
  return Status::OK();
}

Status RenameFile(const std::string& from, const std::string& to) {
  if (::rename(from.c_str(), to.c_str()) != 0) {
    return PosixError(from + " -> " + to, errno);
  }
  return Status::OK();
}

Status GetFileSize(const std::string& path, uint64_t* size) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return PosixError(path, errno);
  }
  *size = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

Status LockFile(const std::string& path, std::unique_ptr<FileLock>* lock) {
  lock->reset();
  // NOLINTNEXTLINE(bugprone-signed-bitwise): O_* flags are int macros.
  const int fd = OpenRetrying(path, O_RDWR | O_CREAT);
  if (fd < 0) {
    return PosixError(path, errno);
  }
  PosixFd file(path, fd);
  int rc = 0;
  do {
    // NOLINTNEXTLINE(bugprone-signed-bitwise): LOCK_* flags are int macros.
    rc = ::flock(file.fd(), LOCK_EX | LOCK_NB);
  } while (rc != 0 && errno == EINTR);
  if (rc != 0) {
    if (errno == EWOULDBLOCK) {
      return Status::IOError(path + ": already locked by another handle");
    }
    return PosixError(path + ": flock", errno);
  }
  *lock = std::make_unique<PosixFileLock>(std::move(file));
  return Status::OK();
}

}  // namespace sediment
