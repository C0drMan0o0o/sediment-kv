#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/file.h"
#include "sediment/internal_key.h"
#include "sediment/iterator.h"
#include "sediment/memtable.h"
#include "sediment/options.h"
#include "sediment/status.h"
#include "sediment/table_reader.h"
#include "sediment/version_set.h"
#include "sediment/wal.h"

namespace sediment {

// A database stored in one directory. Only one DB may have a directory open at
// a time, across all processes. Not thread-safe.
class DB {
 public:
  // Open the database in directory `path`, creating the directory (but not its
  // parents) if it is missing. Loads the set of live tables from the manifest,
  // replays every existing write-ahead log, oldest first, then starts a new
  // manifest and log. Deletes logs whose writes are all in tables, and any
  // table that is not live, or keeps the table as a .orphan file if the end of
  // the manifest was damaged. Fails with IOError if another DB holds the
  // directory, and with Corruption if the manifest or a log is damaged anywhere
  // but its tail, a live table is missing or has a damaged footer or index, or
  // there are logs or tables but no CURRENT file. Damage elsewhere in a table
  // is reported by reads. On failure `*db` is null.
  static Status Open(const Options& options, const std::string& path,
                     std::unique_ptr<DB>* db);

  // Set `key` to `value`. The write is in the log before it is applied, and
  // is synced first if Options::sync_writes is set. If the memtable is full it
  // is flushed to a table first. Returns InvalidArgument if the key is
  // 4 GiB - 8 bytes or longer or the value is 4 GiB or longer. After a failed
  // log write or flush every later write fails with the same error. A write
  // that returns an IOError may still be in the log and reappear on reopen.
  Status Put(std::string_view key, std::string_view value);

  // Remove `key`, if present. Logged and synced as Put is.
  Status Delete(std::string_view key);

  // Set `*value` to the newest value of `key`. Returns NotFound if the key was
  // never written or its newest write is a Delete, and Corruption or IOError if
  // a table that may hold the newest write cannot be read. `*value` is set only
  // on OK.
  Status Get(std::string_view key, std::string* value) const;

  // Ordered iterator over every key that has a value, starting invalid. It is a
  // snapshot: writes made after this call are not seen, and do not disturb it.
  // Its Seek takes a user key. A table that cannot be read stops it with
  // Corruption or IOError; check status() once Valid() is false. It keeps the
  // memtable it started from in memory, and must be destroyed before the DB.
  std::unique_ptr<Iterator> NewIterator() const;

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  DB(DB&&) = delete;
  DB& operator=(DB&&) = delete;
  ~DB() = default;

 private:
  DB(const Options& options, std::string dbname, std::unique_ptr<FileLock> lock,
     VersionSet versions, std::vector<uint64_t> logs,
     std::unique_ptr<wal::Writer> log, std::shared_ptr<MemTable> mem,
     std::vector<std::shared_ptr<const Table>> tables,
     SequenceNumber last_sequence, uint64_t next_file_number);

  Status Write(ValueType type, std::string_view key, std::string_view value);

  // Start a new log, write the memtable to a new table, record it in the
  // manifest, then delete the logs whose writes the table now holds. If the
  // table cannot be written, opened and recorded, the memtable and those logs
  // are kept. If only deleting a log fails, the table already holds its writes.
  // Either way, no acknowledged write is lost.
  Status FlushMemTable();

  const Options options_;
  const std::string dbname_;
  // Declared before the log so it is released after the log is closed.
  std::unique_ptr<FileLock> lock_;
  VersionSet versions_;
  // Numbers of the logs whose writes are not yet in a table, oldest first.
  // The last one is log_'s.
  std::vector<uint64_t> logs_;
  std::unique_ptr<wal::Writer> log_;
  // Shared with iterators, which may outlast the flush that replaces it.
  std::shared_ptr<MemTable> mem_;
  // Every table in versions_, oldest writes first: level 0 comes last, in file
  // number order. For any key, each table's versions are newer than those in
  // the tables before it and older than those in mem_, so the first version
  // found searching from the newest end is the newest.
  std::vector<std::shared_ptr<const Table>> tables_;
  // Sequence number of the newest write, 0 before the first.
  SequenceNumber last_sequence_;
  // Number for the next new log or table.
  uint64_t next_file_number_;
  // The first failed log write or flush, returned by every later write.
  Status error_;
  // Encoded log entry being written, kept to reuse its capacity.
  std::string entry_;
};

}  // namespace sediment
