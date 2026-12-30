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
#include "sediment/version_edit.h"
#include "sediment/version_set.h"

namespace sediment {
namespace {

// Lengths are stored as varint32; see EncodeLogEntry and MemTable::Add.
constexpr size_t kMaxValueSize = UINT32_MAX;

// Whether fewer than two file numbers are left, given the next one. Opening a
// database and flushing a memtable each take two. Checking first means that
// numbers never wrap to 0, which could name an existing file.
bool FileNumbersExhausted(uint64_t next_number) {
  return next_number > std::numeric_limits<uint64_t>::max() - 2;
}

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
  std::vector<uint64_t> manifests;
  bool has_current = false;
  // One past every numbered file, so that no existing file is overwritten.
  uint64_t next_number = 0;
};

Status ScanDir(const std::string& dir, DirContents* contents) {
  std::vector<std::string> children;
  Status s = GetChildren(dir, &children);
  if (!s.ok()) {
    return s;
  }
  uint64_t max_number = 0;
  const std::string current = CurrentFileName("").substr(1);  // drop the slash
  for (const std::string& name : children) {
    if (name == current) {
      contents->has_current = true;
      continue;
    }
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
        contents->manifests.push_back(file_number);
        break;
      case FileType::kOrphan:
        break;  // Never touched, but its number must not be reused.
    }
  }
  if (max_number == std::numeric_limits<uint64_t>::max()) {
    // Wrapping to 0 would truncate any existing file numbered 0.
    return Status::Corruption(dir + ": file numbers exhausted");
  }
  std::ranges::sort(contents->logs);
  std::ranges::sort(contents->tables);
  std::ranges::sort(contents->temps);
  std::ranges::sort(contents->manifests);
  contents->next_number = max_number + 1;
  return Status::OK();
}

// Replay the logs numbered `logs`, in order, into `mem`, and raise
// `*last_sequence` to the highest sequence number found. On entry it is the
// highest in any table, and log entries up to it are skipped. A table holds
// every write up to its highest, so they are in a table already, and if the
// log has lost its tail they may be older than the versions there. The
// memtable is searched first, so replaying them would hide those versions.
//
// The logs that turn out to be obsolete, because they are empty or every entry
// was skipped, are added to `*obsolete_logs`. One with a damaged tail is not:
// what the tail held may not be in any table.
Status ReplayLogs(const std::string& dir, const std::vector<uint64_t>& logs,
                  MemTable* mem, SequenceNumber* last_sequence,
                  std::vector<uint64_t>* obsolete_logs) {
  const SequenceNumber flushed_sequence = *last_sequence;
  for (const uint64_t number : logs) {
    RecoveryStats stats;
    Status s =
        RecoverFromLog(WalFileName(dir, number), mem, &stats, flushed_sequence);
    if (!s.ok()) {
      return s;
    }
    *last_sequence = std::max(*last_sequence, stats.last_sequence);
    if (stats.records == 0 && stats.dropped_bytes == 0) {
      obsolete_logs->push_back(number);
    }
  }
  return Status::OK();
}

Status OpenTable(const std::string& dbname, const FileMetadata& file,
                 std::unique_ptr<Table>* table) {
  std::unique_ptr<RandomAccessFile> contents;
  Status s = NewRandomAccessFile(TableFileName(dbname, file.number), &contents);
  if (s.ok()) {
    s = Table::Open(std::move(contents), file.file_size, CompareInternalKeys,
                    table);
  }
  return s;
}

// Load the set of live tables from the manifest in `dir`, or leave `*versions`
// empty if the directory holds no database yet.
Status RecoverVersions(const std::string& dir, const DirContents& contents,
                       VersionSet* versions) {
  if (contents.has_current) {
    return versions->Recover();
  }
  // DB::Open creates CURRENT before the first log, so a crash cannot leave a
  // log or table without it. The files are of no use without knowing which are
  // live, but treating the database as new would delete them.
  if (!contents.logs.empty() || !contents.tables.empty()) {
    return Status::Corruption(dir + ": has logs or tables but no CURRENT file");
  }
  return Status::OK();
}

// Open every live table, in the order DB::tables_ needs: deeper levels hold
// older writes, and level 0 is in the order it was flushed.
Status OpenLiveTables(const std::string& dir, const DirContents& contents,
                      const VersionSet& versions,
                      std::vector<std::shared_ptr<const Table>>* tables) {
  for (uint32_t level = kNumLevels; level-- > 0;) {
    for (const auto& [number, file] : versions.files(level)) {
      if (!std::ranges::binary_search(contents.tables, number)) {
        return Status::Corruption(TableFileName(dir, number) +
                                  ": in the manifest but missing");
      }
      std::unique_ptr<Table> table;
      Status s = OpenTable(dir, file, &table);
      if (!s.ok()) {
        return s;
      }
      tables->push_back(std::move(table));
    }
  }
  return Status::OK();
}

// Delete the files in `contents` that no manifest refers to: temporary files
// and tables that are not live. Either was left by a flush or a change of
// CURRENT that did not finish.
//
// If the end of the manifest was dropped, the tables are renamed to orphans
// instead: the lost edit may have been complete, with the logs already gone.
// Leaving them under their own names would not do, since the next open reads a
// new, undamaged manifest and would delete them. The renames are durable before
// that manifest is current, because StartManifest syncs the directory first.
Status RemoveStrayFiles(const std::string& dir, const DirContents& contents,
                        const VersionSet& versions) {
  for (const uint64_t number : contents.temps) {
    Status s = RemoveFile(TempFileName(dir, number));
    if (!s.ok()) {
      return s;
    }
  }
  for (const uint64_t number : contents.tables) {
    if (versions.IsLive(number)) {
      continue;
    }
    const std::string table = TableFileName(dir, number);
    Status s = versions.manifest_tail_dropped()
                   ? RenameFile(table, OrphanFileName(dir, number))
                   : RemoveFile(table);
    if (!s.ok()) {
      return s;
    }
  }
  return Status::OK();
}

// Write `mem` to the table numbered `number` and describe it in `*file`. It is
// written under a temporary name and renamed into place once synced, so a .sst
// file is always complete. On failure the temporary file may be left behind for
// DB::Open to delete.
Status WriteLevel0Table(const MemTable& mem, const std::string& dbname,
                        uint64_t number, FileMetadata* file) {
  const std::string temp = TempFileName(dbname, number);
  TableInfo info;
  Status s = WriteMemTableToTable(mem, TableBuilderOptions(), temp, &info);
  if (s.ok()) {
    s = RenameFile(temp, TableFileName(dbname, number));
  }
  if (s.ok()) {
    s = SyncDir(dbname);
  }
  if (s.ok()) {
    *file = {.number = number,
             .file_size = info.file_size,
             .smallest_key = std::move(info.smallest_key),
             .largest_key = std::move(info.largest_key)};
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
       std::unique_ptr<FileLock> lock, VersionSet versions,
       std::vector<uint64_t> logs, std::unique_ptr<wal::Writer> log,
       std::shared_ptr<MemTable> mem,
       std::vector<std::shared_ptr<const Table>> tables,
       SequenceNumber last_sequence, uint64_t next_file_number)
    : options_(options),
      dbname_(std::move(dbname)),
      lock_(std::move(lock)),
      versions_(std::move(versions)),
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

  DirContents contents;
  s = ScanDir(path, &contents);
  VersionSet versions(path);
  if (s.ok()) {
    s = RecoverVersions(path, contents, &versions);
  }
  const uint64_t manifest_number =
      std::max(contents.next_number, versions.next_file_number());
  if (s.ok() && FileNumbersExhausted(manifest_number)) {
    s = Status::Corruption(path + ": file numbers exhausted");
  }
  const uint64_t log_number = manifest_number + 1;
  std::vector<std::shared_ptr<const Table>> tables;
  if (s.ok()) {
    s = OpenLiveTables(path, contents, versions, &tables);
  }
  // Logs with entries in the memtable are kept: until it is flushed to a table
  // they hold its only durable copy.
  SequenceNumber last_sequence = versions.last_sequence();
  auto mem = std::make_shared<MemTable>();
  std::vector<uint64_t> obsolete_logs;
  if (s.ok()) {
    s = ReplayLogs(path, contents.logs, mem.get(), &last_sequence,
                   &obsolete_logs);
  }
  // Nothing is created or deleted until everything above has succeeded. Stray
  // files go first, since they may have filled the disk. The manifest comes
  // before the log, so that a database with a log always has CURRENT too; see
  // RecoverVersions.
  if (s.ok()) {
    s = RemoveStrayFiles(path, contents, versions);
  }
  if (s.ok()) {
    s = versions.StartManifest(manifest_number);
  }
  // Only now is no older manifest needed.
  for (const uint64_t number : contents.manifests) {
    if (s.ok()) {
      s = RemoveFile(ManifestFileName(path, number));
    }
  }
  // Nor are these logs, but not before: after a process crash, the edit that
  // made one obsolete may have been read back from the old manifest without
  // ever having been synced. The new manifest is.
  for (const uint64_t number : obsolete_logs) {
    if (s.ok()) {
      s = RemoveFile(WalFileName(path, number));
      std::erase(contents.logs, number);
    }
  }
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
  db->reset(new DB(options, path, std::move(lock), std::move(versions),
                   std::move(contents.logs),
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
  if (FileNumbersExhausted(next_file_number_)) {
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
  FileMetadata file;
  std::unique_ptr<Table> table;
  s = WriteLevel0Table(*mem_, dbname_, table_number, &file);
  if (s.ok()) {
    s = OpenTable(dbname_, file, &table);
  }
  // Until this edit is synced the table does not count: a reopen would delete
  // it and replay the logs.
  if (s.ok()) {
    VersionEdit edit;
    edit.last_sequence = last_sequence_;
    edit.next_file_number = next_file_number_;
    edit.added_files.push_back({.level = 0, .file = std::move(file)});
    s = versions_.LogAndApply(edit);
  }
  if (!s.ok()) {
    return s;
  }
  tables_.push_back(std::move(table));
  mem_ = std::make_shared<MemTable>();

  // The table and its edit are durable, so the older logs are no longer needed.
  // If a crash undoes a deletion, the next open skips the log's entries, since
  // a table has them.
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
