#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/status.h"

namespace sediment {

// Thin wrappers over POSIX file descriptors. Every operation returns a Status;
// nothing throws. Files close their descriptor on destruction, but only an
// explicit Close() reports a failure.

// A file opened for appending. Data goes straight to write(2): it reaches the
// operating system's page cache but is not durable until Sync() succeeds.
class WritableFile {
 public:
  virtual ~WritableFile() = default;

  virtual Status Append(std::string_view data) = 0;

  // Force everything appended so far to stable storage. On macOS this uses
  // fcntl(F_FULLFSYNC); see DESIGN.md.
  virtual Status Sync() = 0;

  virtual Status Close() = 0;
};

// A file read from start to end.
class SequentialFile {
 public:
  virtual ~SequentialFile() = default;

  // Read up to `n` bytes into `scratch`, which must hold at least `n` bytes.
  // `*result` views the bytes read (inside `scratch`); it is empty at end of
  // file. A short result is not an error.
  virtual Status Read(size_t n, char* scratch, std::string_view* result) = 0;

  // Skip `n` bytes. Skipping past the end of file is not an error.
  virtual Status Skip(uint64_t n) = 0;
};

// A file read at arbitrary offsets. Reads do not move any shared cursor.
class RandomAccessFile {
 public:
  virtual ~RandomAccessFile() = default;

  // Read up to `n` bytes starting at `offset` into `scratch`, which must hold
  // at least `n` bytes. `*result` views the bytes read (inside `scratch`); it
  // is shorter than `n` only at end of file.
  virtual Status Read(uint64_t offset, size_t n, char* scratch,
                      std::string_view* result) const = 0;
};

// Create (or truncate) `path` for writing.
Status NewWritableFile(const std::string& path,
                       std::unique_ptr<WritableFile>* result);

// Open the existing file `path` for sequential reading.
Status NewSequentialFile(const std::string& path,
                         std::unique_ptr<SequentialFile>* result);

// Open the existing file `path` for random-access reading.
Status NewRandomAccessFile(const std::string& path,
                           std::unique_ptr<RandomAccessFile>* result);

// Force the directory `path` to stable storage, so that files created in or
// renamed into it survive a crash. Syncing a file makes its contents durable
// but not its directory entry. Returns IOError if `path` is not a directory.
Status SyncDir(const std::string& path);

// Create the directory `path` if it does not exist; its parent must exist.
// Any existing entry at `path` counts, even a regular file; operations inside
// it then fail.
Status CreateDirIfMissing(const std::string& path);

// Replace `*names` with the names of the entries in directory `path`, in no
// particular order, without "." and "..".
Status GetChildren(const std::string& path, std::vector<std::string>* names);

// Delete the file `path`.
Status RemoveFile(const std::string& path);

// Rename `from` to `to`, atomically replacing any file already at `to`. Like
// creating a file, the rename is durable only once the directory is synced.
Status RenameFile(const std::string& from, const std::string& to);

// Set `*size` to the length of the file `path` in bytes.
Status GetFileSize(const std::string& path, uint64_t* size);

// An exclusive lock on a file, released when the object is destroyed.
class FileLock {
 public:
  virtual ~FileLock() = default;
};

// Create `path` if needed and take an exclusive flock(2) on it, without
// waiting. Fails with IOError if any other open of the file holds the lock,
// in this process or another. See DESIGN.md.
Status LockFile(const std::string& path, std::unique_ptr<FileLock>* lock);

}  // namespace sediment
