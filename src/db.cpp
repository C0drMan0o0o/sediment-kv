#include "sediment/db.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sediment/db_iterator.h"
#include "sediment/filename.h"
#include "sediment/recovery.h"
#include "sediment/table_builder.h"
#include "sediment/table_reader.h"

namespace sediment {
namespace {

// Lengths are stored as varint32; see EncodeLogEntry and MemTable::Add.
constexpr size_t kMaxValueSize = UINT32_MAX;

// The directory containing `path`: "." for a bare name, "/" for a top-level
// one. Trailing slashes on `path` are ignored.
std::string ParentDir(std::string path) {
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  const size_t slash = path.rfind('/');
  if (slash == std::string::npos) {
    return ".";
  }
  return slash == 0 ? "/" : path.substr(0, slash);
}

// The numbered files in a database directory, each list in ascending order.
struct DirContents {
  std::vector<uint64_t> logs;
  std::vector<uint64_t> tables;
  std::vector<uint64_t> temps;
  // The number for the next new file: one past every numbered file, so that
  // no existing file is overwritten.
  uint64_t next_number = 0;
};

Status ScanDir(const std::string& dir, DirContents* contents) {
  std::vector<std::string> children;
  Status s = GetChildren(dir, &children);
  if (!s.ok()) {
    return s;
  }
  uint64_t max_number = 0;
  for (const std::string& name : children) {
    uint64_t file_number = 0;
    FileType type{};
    if (!ParseFileName(name, &file_number, &type)) {
      continue;
    }
    max_number = std::max(max_number, file_number);
    switch (type) {
      case FileType::kWal:
        contents->logs.push_back(file_number);
        break;
      case FileType::kTable:
        contents->tables.push_back(file_number);
        break;
      case FileType::kTemp:
        contents->temps.push_back(file_number);
        break;
      case FileType::kManifest:
        break;  // Not read yet, but its number must not be reused.
    }
  }
  if (max_number == std::numeric_limits<uint64_t>::max()) {
    // Wrapping to 0 would truncate any existing file numbered 0.
    return Status::Corruption(dir + ": file numbers exhausted");
  }
  std::ranges::sort(contents->logs);
  std::ranges::sort(contents->tables);
  std::ranges::sort(contents->temps);
  contents->next_number = max_number + 1;
  return Status::OK();
}

// Replay the logs numbered `logs`, in order, into `mem`, and raise
// `*last_sequence` to the highest sequence number found. On entry it is the
// highest in any table, and log entries up to it are skipped. A table holds
// every write up to its highest, so they are in a table already, and if the
// log has lost its tail they may be older than the versions there. The
// memtable is searched first, so replaying them would hide those versions.
Status ReplayLogs(const std::string& dir, const std::vector<uint64_t>& logs,
                  MemTable* mem, SequenceNumber* last_sequence) {
  const SequenceNumber flushed_sequence = *last_sequence;
  for (const uint64_t number : logs) {
    RecoveryStats stats;
    Status s =
        RecoverFromLog(WalFileName(dir, number), mem, &stats, flushed_sequence);
    if (!s.ok()) {
      return s;
    }
    *last_sequence = std::max(*last_sequence, stats.last_sequence);
  }
  return Status::OK();
}

Status OpenTable(const std::string& path, std::unique_ptr<Table>* table) {
  uint64_t size = 0;
  std::unique_ptr<RandomAccessFile> file;
  Status s = GetFileSize(path, &size);
  if (s.ok()) {
    s = NewRandomAccessFile(path, &file);
  }
  if (s.ok()) {
    s = Table::Open(std::move(file), size, CompareInternalKeys, table);
  }
  return s;
}

// Raise `*last_sequence` to the highest sequence number in `table`. Reads the
// whole table, so a damaged block anywhere is Corruption.
Status ScanTableSequences(const Table& table, SequenceNumber* last_sequence) {
  Table::Iterator it = table.NewIterator();
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    ParsedInternalKey key;
    Status s = ParseInternalKey(it.key(), &key);
    if (!s.ok()) {
      return s;
    }
    *last_sequence = std::max(*last_sequence, key.sequence);
  }
  return it.status();
}

// Write `mem` to the table numbered `number`. It is written under a temporary
// name and renamed into place once synced, so a .sst file is always complete.
// On failure the temporary file may be left behind for DB::Open to delete.
Status WriteLevel0Table(const MemTable& mem, const std::string& dbname,
                        uint64_t number) {
  const std::string temp = TempFileName(dbname, number);
  TableInfo info;
  Status s = WriteMemTableToTable(mem, TableBuilderOptions(), temp, &info);
  if (s.ok()) {
    s = RenameFile(temp, TableFileName(dbname, number));
  }
  if (s.ok()) {
    s = SyncDir(dbname);
  }
  return s;
}

bool IsEmpty(const MemTable& mem) {
  MemTable::Iterator it(&mem);
  it.SeekToFirst();
  return !it.Valid();
}

}  // namespace

DB::DB(const Options& options, std::string dbname,
       std::unique_ptr<FileLock> lock, std::vector<uint64_t> logs,
       std::unique_ptr<wal::Writer> log, std::shared_ptr<MemTable> mem,
       std::vector<std::shared_ptr<const Table>> tables,
       SequenceNumber last_sequence, uint64_t next_file_number)
    : options_(options),
      dbname_(std::move(dbname)),
      lock_(std::move(lock)),
      logs_(std::move(logs)),
      log_(std::move(log)),
      mem_(std::move(mem)),
      tables_(std::move(tables)),
      last_sequence_(last_sequence),
      next_file_number_(next_file_number) {}

Status DB::Open(const Options& options, const std::string& path,
                std::unique_ptr<DB>* db) {
  db->reset();

  // The directory's entry lives in its parent, so sync the parent for the
  // directory itself to survive a crash. This happens on every open, not only
  // when the directory is new: an earlier open may have created it and then
  // failed or crashed before its sync.
  Status s = CreateDirIfMissing(path);
  if (s.ok()) {
    s = SyncDir(ParentDir(path));
  }
  if (!s.ok()) {
    return s;
  }

  std::unique_ptr<FileLock> lock;
  s = LockFile(LockFileName(path), &lock);
  if (!s.ok()) {
    return s;
  }

  // Replayed logs are kept: until the memtable is flushed to a table they hold
  // its only durable copy. Numbering past them keeps them from being truncated
  // by the new log.
  DirContents contents;
  s = ScanDir(path, &contents);
  // A temporary file is a table whose flush did not finish, or a CURRENT that
  // was never renamed into place. A table's writes are still in the logs, which
  // are only deleted once the table is in place.
  for (const uint64_t number : contents.temps) {
    if (s.ok()) {
      s = RemoveFile(TempFileName(path, number));
    }
  }
  // A flush deletes the logs it replaces, so the newest sequence number may
  // survive only in a table. Reusing it would give a new write the internal
  // key of an older one. Until the manifest records the last sequence number,
  // every table is read to find it.
  std::vector<std::shared_ptr<const Table>> tables;
  SequenceNumber last_sequence = 0;
  for (const uint64_t number : contents.tables) {
    std::unique_ptr<Table> table;
    if (s.ok()) {
      s = OpenTable(TableFileName(path, number), &table);
    }
    if (s.ok()) {
      s = ScanTableSequences(*table, &last_sequence);
    }
    if (s.ok()) {
      tables.push_back(std::move(table));
    }
  }
  auto mem = std::make_shared<MemTable>();
  if (s.ok()) {
    s = ReplayLogs(path, contents.logs, mem.get(), &last_sequence);
  }
  const uint64_t log_number = contents.next_number;
  std::unique_ptr<WritableFile> log_file;
  if (s.ok()) {
    s = NewWritableFile(WalFileName(path, log_number), &log_file);
  }
  // Make the new log's directory entry durable before any write to it is
  // acknowledged.
  if (s.ok()) {
    s = SyncDir(path);
  }
  if (!s.ok()) {
    return s;
  }

  contents.logs.push_back(log_number);
  // If the log took the largest number, log_number + 1 wraps to 0, which
  // FlushMemTable treats as exhausted.
  db->reset(new DB(options, path, std::move(lock), std::move(contents.logs),
                   std::make_unique<wal::Writer>(std::move(log_file)),
                   std::move(mem), std::move(tables), last_sequence,
                   log_number + 1));
  return Status::OK();
}

Status DB::Put(std::string_view key, std::string_view value) {
  return Write(ValueType::kValue, key, value);
}

Status DB::Delete(std::string_view key) {
  return Write(ValueType::kDeletion, key, {});
}

Status DB::Get(std::string_view key, std::string* value) const {
  // Put rejects such a key, and MemTable::Get cannot encode it.
  if (key.size() > kMaxKeySize) {
    return Status::NotFound();
  }
  // Search from the newest source to the oldest and stop at the first version
  // of the key, even if it is a tombstone: any others are older.
  switch (mem_->Get(key, last_sequence_, value)) {
    case MemTable::GetResult::kFound:
      return Status::OK();
    case MemTable::GetResult::kDeleted:
      return Status::NotFound();
    case MemTable::GetResult::kNotFound:
      break;
  }
  for (const auto& table : std::views::reverse(tables_)) {
    Table::LookupResult result{};
    Status s = table->Get(key, last_sequence_, value, &result);
    if (!s.ok()) {
      // An older table might have a version, but returning it could hide a
      // newer one that this table failed to give.
      return s;
    }
    switch (result) {
      case Table::LookupResult::kFound:
        return Status::OK();
      case Table::LookupResult::kDeleted:
        return Status::NotFound();
      case Table::LookupResult::kNotFound:
        break;
    }
  }
  return Status::NotFound();
}

std::unique_ptr<Iterator> DB::NewIterator() const {
  return std::make_unique<DBIterator>(mem_, tables_, last_sequence_);
}

Status DB::Write(ValueType type, std::string_view key, std::string_view value) {
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key too large");
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value too large");
  }

  if (!error_.ok()) {
    return error_;
  }
  // An empty memtable is never flushed, however small the limit: its arena
  // already holds the skiplist's head node.
  if (mem_->ApproximateMemoryUsage() >= options_.memtable_bytes &&
      !IsEmpty(*mem_)) {
    Status s = FlushMemTable();
    if (!s.ok()) {
      error_ = s;
      return s;
    }
  }

  // Log first, so the memtable never holds a write the log might lack.
  const SequenceNumber sequence = last_sequence_ + 1;
  entry_.clear();
  EncodeLogEntry(&entry_, sequence, type, key, value);
  Status s = log_->AddRecord(entry_, options_.sync_writes);
  if (!s.ok()) {
    error_ = s;
    return s;
  }
  mem_->Add(sequence, type, key, value);
  last_sequence_ = sequence;
  return Status::OK();
}

Status DB::FlushMemTable() {
  // Two numbers are needed. Wrapping to 0 could name an existing file.
  if (next_file_number_ == 0 ||
      next_file_number_ == std::numeric_limits<uint64_t>::max()) {
    return Status::Corruption(dbname_ + ": file numbers exhausted");
  }
  const uint64_t log_number = next_file_number_++;
  const uint64_t table_number = next_file_number_++;

  // Start the new log first, so that once the table is in place every older
  // log holds only writes the table has. As in Open, the new log's directory
  // entry is synced before any write to it can be acknowledged.
  std::unique_ptr<WritableFile> log_file;
  Status s = NewWritableFile(WalFileName(dbname_, log_number), &log_file);
  if (s.ok()) {
    s = SyncDir(dbname_);
  }
  if (s.ok()) {
    s = log_->Close();
  }
  if (!s.ok()) {
    return s;
  }
  log_ = std::make_unique<wal::Writer>(std::move(log_file));
  logs_.push_back(log_number);

  // Open the table before dropping the memtable, so that its writes stay
  // readable if that fails.
  std::unique_ptr<Table> table;
  s = WriteLevel0Table(*mem_, dbname_, table_number);
  if (s.ok()) {
    s = OpenTable(TableFileName(dbname_, table_number), &table);
  }
  if (!s.ok()) {
    return s;
  }
  tables_.push_back(std::move(table));
  mem_ = std::make_shared<MemTable>();

  // The table is durable, so the older logs are no longer needed. If a crash
  // undoes a deletion, the next open skips the log's entries, since a table
  // has them.
  while (logs_.size() > 1) {
    s = RemoveFile(WalFileName(dbname_, logs_.front()));
    if (!s.ok()) {
      return s;
    }
    logs_.erase(logs_.begin());
  }
  return Status::OK();
}

}  // namespace sediment
