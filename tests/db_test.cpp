#include "sediment/db.h"

#include <gtest/gtest.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sediment/file.h"
#include "sediment/filename.h"
#include "sediment/internal_key.h"
#include "sediment/memtable.h"
#include "sediment/table_builder.h"
#include "sediment/table_reader.h"
#include "sediment/version_edit.h"
#include "sediment/version_set.h"

namespace sediment {
namespace {

class DBTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto* info = testing::UnitTest::GetInstance()->current_test_info();
    root_ = std::filesystem::temp_directory_path() /
            (std::string("sediment_db_test_") + info->name());
    std::filesystem::remove_all(root_);
    std::filesystem::create_directories(root_);
    path_ = (root_ / "db").string();
  }

  void TearDown() override { std::filesystem::remove_all(root_); }

  std::vector<std::string> Children() const {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(path_)) {
      names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
  }

  // Numbers of the files of `type` in the database directory, ascending.
  std::vector<uint64_t> FileNumbers(FileType type) const {
    std::vector<uint64_t> numbers;
    for (const std::string& name : Children()) {
      uint64_t number = 0;
      FileType parsed{};
      if (ParseFileName(name, &number, &parsed) && parsed == type) {
        numbers.push_back(number);
      }
    }
    std::ranges::sort(numbers);
    return numbers;
  }

  std::filesystem::path root_;
  std::string path_;
};

// One decoded entry of a flushed table.
struct TableEntry {
  std::string user_key;
  SequenceNumber sequence = 0;
  ValueType type = ValueType::kValue;
  std::string value;

  friend bool operator==(const TableEntry&, const TableEntry&) = default;
  friend void PrintTo(const TableEntry& e, std::ostream* os) {
    *os << "{" << e.user_key << " @" << e.sequence
        << (e.type == ValueType::kValue ? " put " : " del ") << e.value << "}";
  }
};

// Every entry of the table at `path`, in order. Records a test failure and
// returns what was read so far if the table cannot be read.
std::vector<TableEntry> ReadTable(const std::string& path) {
  std::vector<TableEntry> entries;
  uint64_t size = 0;
  std::unique_ptr<RandomAccessFile> file;
  std::unique_ptr<Table> table;
  Status s = GetFileSize(path, &size);
  if (s.ok()) {
    s = NewRandomAccessFile(path, &file);
  }
  if (s.ok()) {
    s = Table::Open(std::move(file), size, CompareInternalKeys, &table);
  }
  if (!s.ok()) {
    ADD_FAILURE() << path << ": " << s.ToString();
    return entries;
  }
  Table::Iterator it = table->NewIterator();
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    ParsedInternalKey key;
    if (!ParseInternalKey(it.key(), &key).ok()) {
      ADD_FAILURE() << path << ": bad internal key";
      return entries;
    }
    entries.push_back({.user_key = std::string(key.user_key),
                       .sequence = key.sequence,
                       .type = key.type,
                       .value = std::string(it.value())});
  }
  EXPECT_TRUE(it.status().ok()) << path << ": " << it.status().ToString();
  return entries;
}

// Options whose memtable is flushed once it holds `bytes` of memory. With a
// limit of 1, every write that finds the memtable non-empty flushes it first,
// so each table holds exactly the one write before it.
Options WithMemTableBytes(size_t bytes) {
  Options options;
  options.memtable_bytes = bytes;
  return options;
}

// The value Get returns for `key`, or "NOT_FOUND". Any other status fails the
// test.
std::string GetOrNotFound(DB* db, std::string_view key) {
  std::string value;
  const Status s = db->Get(key, &value);
  if (s.IsNotFound()) {
    return "NOT_FOUND";
  }
  EXPECT_TRUE(s.ok()) << s.ToString();
  return value;
}

TEST_F(DBTest, OpenCreatesDirectoryWithManifestAndFirstWal) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000002.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, SecondOpenOfSameDirectoryFailsCleanly) {
  std::unique_ptr<DB> first;
  ASSERT_TRUE(DB::Open(Options(), path_, &first).ok());

  std::unique_ptr<DB> second;
  const Status s = DB::Open(Options(), path_, &second);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_NE(s.message().find("LOCK"), std::string::npos) << s.ToString();
  EXPECT_EQ(second, nullptr);
  // The failed open left no new files behind.
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000002.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, OpenFromAnotherProcessFailsWhileDirectoryIsHeld) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());

  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    std::unique_ptr<DB> child_db;
    const Status s = DB::Open(Options(), path_, &child_db);
    ::_exit(s.IsIOError() && child_db == nullptr ? 0 : 1);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST_F(DBTest, ReopenReplacesTheManifestAndAnEmptyWal) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  db.reset();
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000003.manifest", "000004.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, ReopenKeepsAWalWhoseWritesAreNotInATable) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  db.reset();
  // The second reopen finds log 4 empty, but log 2 is still needed.
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
    EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
    db.reset();
  }
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000002.wal", "000005.manifest",
                                      "000006.wal", "CURRENT", "LOCK"}));
}

// Nothing in the log can be replayed, but its damaged record is not in a table
// either, so the log is not known to be obsolete.
TEST_F(DBTest, ReopenKeepsAWalWithOnlyADamagedRecord) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  db.reset();
  const std::string log = WalFileName(path_, 2);
  std::filesystem::resize_file(log, std::filesystem::file_size(log) - 1);

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "NOT_FOUND");
  EXPECT_EQ(FileNumbers(FileType::kWal), (std::vector<uint64_t>{2, 4}));
}

TEST_F(DBTest, OpenRemovesFilesNotInTheManifest) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  // A table whose flush was never recorded, a manifest that never became
  // current and a file that was never renamed into place.
  std::ofstream(TableFileName(path_, 7)) << "stray table";
  std::ofstream(ManifestFileName(path_, 8)) << "stray manifest";
  std::ofstream(TempFileName(path_, 9)) << "partial file";
  std::ofstream(path_ + "/notes.txt") << "ignored";

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  // The live table and unflushed log are kept, and no number is reused.
  EXPECT_EQ(Children(), (std::vector<std::string>{
                            "000003.wal", "000004.sst", "000010.manifest",
                            "000011.wal", "CURRENT", "LOCK", "notes.txt"}));
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
}

// A flush that ran out of space leaves files that must be deleted before
// anything new can be written, or no later open could ever succeed.
TEST_F(DBTest, StrayFilesAreRemovedEvenIfNothingCanBeWritten) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  db.reset();
  std::ofstream(TableFileName(path_, 7)) << "stray table";
  std::ofstream(TempFileName(path_, 8)) << "partial table";

  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    // Make every write to a file fail, as on a full disk.
    const rlimit limit = {.rlim_cur = 0, .rlim_max = 0};
    const bool limited = std::signal(SIGXFSZ, SIG_IGN) != SIG_ERR &&
                         ::setrlimit(RLIMIT_FSIZE, &limit) == 0;
    std::unique_ptr<DB> child_db;
    const Status s = DB::Open(Options(), path_, &child_db);
    ::_exit(limited && s.IsIOError() ? 0 : 1);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  EXPECT_TRUE(FileNumbers(FileType::kTable).empty());
  EXPECT_TRUE(FileNumbers(FileType::kTemp).empty());
  // Logs are only deleted once a new manifest is durable, even empty ones.
  EXPECT_EQ(FileNumbers(FileType::kWal), std::vector<uint64_t>{2});
  // The old manifest is still there and current.
  EXPECT_TRUE(DB::Open(Options(), path_, &db).ok());
}

TEST_F(DBTest, OpenAfterACrashBeforeTheFirstCurrentStartsAfresh) {
  std::filesystem::create_directory(path_);
  std::ofstream(ManifestFileName(path_, 1)) << "manifest";
  std::ofstream(TempFileName(path_, 1)) << "000001.man";

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000002.manifest", "000003.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, OpenFailsRatherThanWrapTheFileNumber) {
  std::filesystem::create_directory(path_);
  std::ofstream(WalFileName(path_, UINT64_MAX)) << "log";
  std::ofstream(WalFileName(path_, 0)) << "log";

  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsCorruption());
  EXPECT_EQ(db, nullptr);
  EXPECT_EQ(std::filesystem::file_size(WalFileName(path_, 0)), 3U);
}

TEST_F(DBTest, OpenWithTrailingSlashWorks) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_ + "/", &db).ok());
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000002.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, OpenWithMissingParentIsIOError) {
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(Options(), (root_ / "missing" / "db").string(), &db)
                  .IsIOError());
  EXPECT_EQ(db, nullptr);
}

TEST_F(DBTest, OpenOnRegularFileIsIOError) {
  std::ofstream(path_) << "not a directory";
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsIOError());
  EXPECT_EQ(db, nullptr);
}

TEST_F(DBTest, GetOnEmptyDatabaseIsNotFound) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "missing"), "NOT_FOUND");
}

TEST_F(DBTest, PutThenGetReturnsTheValue) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
  EXPECT_EQ(GetOrNotFound(db.get(), "c"), "NOT_FOUND");
}

TEST_F(DBTest, EmptyKeyAndValueAreStored) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("", "").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), ""), "");
}

TEST_F(DBTest, PutOverwritesAnEarlierValue) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "old").ok());
  ASSERT_TRUE(db->Put("k", "new").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "new");
}

TEST_F(DBTest, DeleteHidesTheValueAndPutRestoresIt) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "v1").ok());
  ASSERT_TRUE(db->Delete("k").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "NOT_FOUND");
  ASSERT_TRUE(db->Put("k", "v2").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "v2");
}

TEST_F(DBTest, DeleteOfMissingKeySucceeds) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_TRUE(db->Delete("never-written").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "never-written"), "NOT_FOUND");
}

// Writes `count` keys, overwrites every third and deletes every fifth, so a
// reopen has to replay values, overwrites and tombstones in order.
void WriteMixedWorkload(DB* db, int count) {
  for (int i = 0; i < count; ++i) {
    ASSERT_TRUE(
        db->Put("key" + std::to_string(i), "v" + std::to_string(i)).ok());
  }
  for (int i = 0; i < count; i += 3) {
    ASSERT_TRUE(
        db->Put("key" + std::to_string(i), "w" + std::to_string(i)).ok());
  }
  for (int i = 0; i < count; i += 5) {
    ASSERT_TRUE(db->Delete("key" + std::to_string(i)).ok());
  }
}

void CheckMixedWorkload(DB* db, int count) {
  for (int i = 0; i < count; ++i) {
    const std::string key = "key" + std::to_string(i);
    std::string expected = "v" + std::to_string(i);
    if (i % 3 == 0) {
      expected = "w" + std::to_string(i);
    }
    if (i % 5 == 0) {
      expected = "NOT_FOUND";
    }
    EXPECT_EQ(GetOrNotFound(db, key), expected) << key;
  }
}

TEST_F(DBTest, WritesSurviveReopen) {
  constexpr int kCount = 1000;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  WriteMixedWorkload(db.get(), kCount);
  db.reset();

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  CheckMixedWorkload(db.get(), kCount);
}

TEST_F(DBTest, SyncedWritesSurviveReopen) {
  constexpr int kCount = 50;
  Options options;
  options.sync_writes = true;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(options, path_, &db).ok());
  WriteMixedWorkload(db.get(), kCount);
  db.reset();

  ASSERT_TRUE(DB::Open(options, path_, &db).ok());
  CheckMixedWorkload(db.get(), kCount);
}

TEST_F(DBTest, WritesAfterReopenAreNewerThanReplayedOnes) {
  // Each open replays every earlier log, so a write made after a reopen must
  // get a sequence number past the replayed ones to win on the next replay.
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "first").ok());
  ASSERT_TRUE(db->Put("gone", "x").ok());
  db.reset();

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "second").ok());
  ASSERT_TRUE(db->Delete("gone").ok());
  db.reset();

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "second");
  EXPECT_EQ(GetOrNotFound(db.get(), "gone"), "NOT_FOUND");
  ASSERT_TRUE(db->Put("gone", "back").ok());
  db.reset();

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "second");
  EXPECT_EQ(GetOrNotFound(db.get(), "gone"), "back");
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000002.wal", "000004.wal", "000006.wal",
                                      "000007.manifest", "000008.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, WritesSurviveAProcessThatExitsWithoutClosing) {
  // The child skips the DB destructor, as a crash would. Unsynced writes are
  // already in the page cache, so they must still be replayed.
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    std::unique_ptr<DB> child_db;
    bool ok = DB::Open(Options(), path_, &child_db).ok();
    for (int i = 0; ok && i < 100; ++i) {
      ok = child_db->Put("key" + std::to_string(i), "v" + std::to_string(i))
               .ok();
    }
    ::_exit(ok ? 0 : 1);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(GetOrNotFound(db.get(), "key" + std::to_string(i)),
              "v" + std::to_string(i));
  }
}

TEST_F(DBTest, TornTailOfTheLogIsDroppedOnReopen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("kept", "1").ok());
  ASSERT_TRUE(db->Put("torn", "2").ok());
  db.reset();

  // Cut the last record in half, as a crash partway through an append would.
  const std::string log = WalFileName(path_, 2);
  std::filesystem::resize_file(log, std::filesystem::file_size(log) - 4);

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "kept"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "torn"), "NOT_FOUND");
  // The dropped record's sequence number is reused, which is safe because it
  // was never applied.
  ASSERT_TRUE(db->Put("after", "3").ok());
  db.reset();

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "kept"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "torn"), "NOT_FOUND");
  EXPECT_EQ(GetOrNotFound(db.get(), "after"), "3");
}

TEST_F(DBTest, CorruptLogFailsOpen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();

  // Flip a byte in the first record's payload. The intact record after it
  // rules out a torn tail, so dropping it silently would lose a write.
  const std::string log = WalFileName(path_, 2);
  {
    std::fstream f(log, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(12);
    f.put('\xff');
  }

  const Status s = DB::Open(Options(), path_, &db);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  EXPECT_EQ(db, nullptr);
  // The failed open created no new files.
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000002.wal",
                                      "CURRENT", "LOCK"}));
}

TEST_F(DBTest, FullMemTableIsFlushedToATableAndItsWalDeleted) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  // An empty memtable is never flushed, whatever the limit.
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000002.wal",
                                      "CURRENT", "LOCK"}));

  ASSERT_TRUE(db->Put("b", "2").ok());
  // The flush started log 3, wrote the memtable to table 4 and deleted log 2,
  // whose only write is now in the table. "b" went to the new log.
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000001.manifest", "000003.wal",
                                      "000004.sst", "CURRENT", "LOCK"}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 4)),
            (std::vector<TableEntry>{{"a", 1, ValueType::kValue, "1"}}));
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
}

TEST_F(DBTest, DeletesAreFlushedAsTombstones) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Delete("a").ok());
  ASSERT_TRUE(db->Put("z", "2").ok());

  EXPECT_EQ(Children(), (std::vector<std::string>{
                            "000001.manifest", "000004.sst", "000005.wal",
                            "000006.sst", "CURRENT", "LOCK"}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 4)),
            (std::vector<TableEntry>{{"a", 1, ValueType::kValue, "1"}}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 6)),
            (std::vector<TableEntry>{{"a", 2, ValueType::kDeletion, ""}}));
}

TEST_F(DBTest, FlushesSplitWritesAcrossTablesInSequenceOrder) {
  constexpr int kCount = 3000;
  const std::string value(100, 'v');
  auto key = [](int i) {
    std::string k = std::to_string(i);
    return std::string(5 - k.size(), '0') + k;
  };
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(size_t{64} << 10U), path_, &db).ok());
  for (int i = 0; i < kCount; ++i) {
    ASSERT_TRUE(db->Put(key(i), value + std::to_string(i)).ok());
  }

  const std::vector<uint64_t> tables = FileNumbers(FileType::kTable);
  EXPECT_GE(tables.size(), 3U);
  EXPECT_EQ(FileNumbers(FileType::kWal).size(), 1U);
  // Keys were written in order, so the tables hold the writes in sequence
  // order with no gaps or repeats: write i has sequence i + 1.
  SequenceNumber next = 1;
  for (const uint64_t number : tables) {
    const std::vector<TableEntry> entries =
        ReadTable(TableFileName(path_, number));
    EXPECT_FALSE(entries.empty()) << number;
    for (const TableEntry& entry : entries) {
      const int i = static_cast<int>(next - 1);
      ASSERT_EQ(entry, (TableEntry{key(i), next, ValueType::kValue,
                                   value + std::to_string(i)}));
      ++next;
    }
  }
  // The rest are still in the memtable.
  ASSERT_LE(next, SequenceNumber{kCount});
  for (int i = static_cast<int>(next - 1); i < kCount; ++i) {
    EXPECT_EQ(GetOrNotFound(db.get(), key(i)), value + std::to_string(i));
  }
}

TEST_F(DBTest, GetReadsFlushedWritesAcrossReopen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "").ok());
  ASSERT_TRUE(db->Put("c", "3").ok());
  ASSERT_EQ(FileNumbers(FileType::kTable).size(), 2U);
  for (int round = 0; round < 2; ++round) {
    EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
    EXPECT_EQ(GetOrNotFound(db.get(), "b"), "");
    EXPECT_EQ(GetOrNotFound(db.get(), "c"), "3");
    EXPECT_EQ(GetOrNotFound(db.get(), "missing"), "NOT_FOUND");
    db.reset();
    ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  }
}

TEST_F(DBTest, GetReturnsTheNewestVersionAcrossTables) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  // Every write flushes the one before it, so each version of "k" is first
  // read from the memtable and then from the newest of several tables.
  for (const std::string value : {"v1", "v2", "v3"}) {
    ASSERT_TRUE(db->Put("k", value).ok());
    EXPECT_EQ(GetOrNotFound(db.get(), "k"), value);
    ASSERT_TRUE(db->Put("other", "x").ok());
    EXPECT_EQ(GetOrNotFound(db.get(), "k"), value);
  }
  db.reset();
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "v3");
}

TEST_F(DBTest, TombstoneHidesValuesInOlderTables) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "v1").ok());
  // The tombstone is in the memtable, the value in a table.
  ASSERT_TRUE(db->Delete("k").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "NOT_FOUND");
  // Now both are in tables.
  ASSERT_TRUE(db->Put("other", "x").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "NOT_FOUND");
  db.reset();
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "NOT_FOUND");
  // A later put is visible again, from the memtable and then from a table.
  ASSERT_TRUE(db->Put("k", "v2").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "v2");
  ASSERT_TRUE(db->Put("other", "y").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "v2");
}

TEST_F(DBTest, MixedWorkloadReadsCorrectlyAcrossFlushesAndReopen) {
  constexpr int kCount = 1000;
  const Options options = WithMemTableBytes(size_t{16} << 10U);
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(options, path_, &db).ok());
  WriteMixedWorkload(db.get(), kCount);
  EXPECT_GE(FileNumbers(FileType::kTable).size(), 3U);
  CheckMixedWorkload(db.get(), kCount);
  db.reset();

  ASSERT_TRUE(DB::Open(options, path_, &db).ok());
  CheckMixedWorkload(db.get(), kCount);
}

TEST_F(DBTest, DamagedTableFailsGetRatherThanReturnAnOlderValue) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "old").ok());
  ASSERT_TRUE(db->Put("k", "new").ok());
  ASSERT_TRUE(db->Put("z", "x").ok());
  // Tables 4 and 6 hold "old" and "new". Damage the newer one in place.
  {
    std::fstream f(TableFileName(path_, 6),
                   std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(0);
    f.put('\xff');
  }
  std::string value = "untouched";
  const Status s = db->Get("k", &value);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  EXPECT_EQ(value, "untouched");
  // The memtable is searched first, so its keys are still readable.
  EXPECT_EQ(GetOrNotFound(db.get(), "z"), "x");
}

TEST_F(DBTest, StaleLogDoesNotHideNewerVersionsInATable) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("k", "old").ok());
  const std::string saved = (root_ / "saved.wal").string();
  std::filesystem::copy_file(WalFileName(path_, 2), saved);
  ASSERT_TRUE(db->Put("k", "new").ok());
  db.reset();
  // Flush both versions to table 6 and delete logs 2 and 4.
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("z", "x").ok());
  db.reset();
  ASSERT_FALSE(std::filesystem::exists(WalFileName(path_, 2)));
  // Bring back log 2 without its last record, as if power loss had undone its
  // deletion and also lost its unsynced tail.
  std::filesystem::copy_file(saved, WalFileName(path_, 2));

  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "new");
  // Nor may the next flush write the old version to a newer table.
  ASSERT_TRUE(db->Put("y", "x").ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "new");
}

TEST_F(DBTest, WritesStayReadableWhenAFlushCannotDeleteItsLog) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  // A directory in place of log 2 makes its deletion fail, after the table is
  // written and the memtable replaced.
  std::filesystem::remove(WalFileName(path_, 2));
  std::filesystem::create_directory(WalFileName(path_, 2));
  EXPECT_TRUE(db->Put("b", "2").IsIOError());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "NOT_FOUND");
}

TEST_F(DBTest, FirstFlushDeletesEveryReplayedWal) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  ASSERT_TRUE(db->Put("x", "1").ok());
  db.reset();
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  db.reset();

  // Log 2 is replayed into the memtable, empty log 4 is deleted and log 6 is
  // started.
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("y", "2").ok());
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000005.manifest", "000007.wal",
                                      "000008.sst", "CURRENT", "LOCK"}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 8)),
            (std::vector<TableEntry>{{"x", 1, ValueType::kValue, "1"}}));
}

TEST_F(DBTest, ReopenContinuesPastSequenceNumbersOnlyInTables) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  // Empty the log, as if the process had died after the flush but before
  // "b" reached it. Sequence 1 now survives only in table 4.
  std::filesystem::resize_file(WalFileName(path_, 3), 0);

  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("c", "3").ok());
  ASSERT_TRUE(db->Put("d", "4").ok());
  // Reusing sequence 1 would give "c" the same internal key as "a"'s version.
  EXPECT_EQ(ReadTable(TableFileName(path_, 8)),
            (std::vector<TableEntry>{{"c", 2, ValueType::kValue, "3"}}));
}

TEST_F(DBTest, WalWhoseWritesAreAlsoInATableIsDeletedOnOpen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  db.reset();
  const std::string saved = (root_ / "saved.wal").string();
  std::filesystem::copy_file(WalFileName(path_, 2), saved);

  // Replays log 2 and starts log 4. The flush starts log 5, writes table 6
  // and deletes logs 2 and 4.
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  // Bring log 2 back, as if a crash had undone its deletion.
  std::filesystem::copy_file(saved, WalFileName(path_, 2));

  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
  // Log 2 is gone again. Log 5 has the only copy of "b".
  EXPECT_EQ(Children(), (std::vector<std::string>{
                            "000005.wal", "000006.sst", "000007.manifest",
                            "000008.wal", "CURRENT", "LOCK"}));
  // The next flush (log 9, table 10) does not write "a" again, and deletes
  // every older log.
  ASSERT_TRUE(db->Put("c", "3").ok());
  EXPECT_EQ(Children(), (std::vector<std::string>{
                            "000006.sst", "000007.manifest", "000009.wal",
                            "000010.sst", "CURRENT", "LOCK"}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 6)),
            (std::vector<TableEntry>{{"a", 1, ValueType::kValue, "1"}}));
  EXPECT_EQ(ReadTable(TableFileName(path_, 10)),
            (std::vector<TableEntry>{{"b", 2, ValueType::kValue, "2"}}));
  EXPECT_EQ(GetOrNotFound(db.get(), "c"), "3");
}

TEST_F(DBTest, TableWithADamagedFooterFailsOpen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  const std::string table = TableFileName(path_, 4);
  std::filesystem::resize_file(table, std::filesystem::file_size(table) - 1);
  const std::vector<std::string> before = Children();

  const Status s = DB::Open(Options(), path_, &db);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  EXPECT_EQ(db, nullptr);
  EXPECT_EQ(Children(), before);
}

// Open reads only a table's footer and index, so damage to its data is found
// by the first read of that block instead.
TEST_F(DBTest, DamagedDataBlockFailsReadsButNotOpen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  {
    std::fstream f(TableFileName(path_, 4),
                   std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(0);
    f.put('\xff');
  }

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  std::string value;
  EXPECT_TRUE(db->Get("a", &value).IsCorruption());
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
}

TEST_F(DBTest, ReopenAfterManyFlushesRestoresTheSameTables) {
  constexpr int kCount = 1000;
  const Options options = WithMemTableBytes(size_t{16} << 10U);
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(options, path_, &db).ok());
  WriteMixedWorkload(db.get(), kCount);
  db.reset();
  const std::vector<uint64_t> tables = FileNumbers(FileType::kTable);
  ASSERT_GE(tables.size(), 3U);
  VersionSet before(path_);
  ASSERT_TRUE(before.Recover().ok());
  ASSERT_EQ(before.files(0).size(), tables.size());

  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(DB::Open(options, path_, &db).ok());
    CheckMixedWorkload(db.get(), kCount);
    db.reset();
    EXPECT_EQ(FileNumbers(FileType::kTable), tables);
    VersionSet after(path_);
    ASSERT_TRUE(after.Recover().ok());
    for (uint32_t level = 0; level < kNumLevels; ++level) {
      EXPECT_EQ(after.files(level), before.files(level)) << level;
    }
    EXPECT_EQ(after.last_sequence(), before.last_sequence());
  }
}

// Flushes only make level-0 tables, so build a deeper level by hand. The older
// version is in the table with the higher number, so only the level can tell
// which one is newer.
TEST_F(DBTest, LevelZeroIsNewerThanDeeperLevels) {
  std::filesystem::create_directory(path_);
  VersionEdit edit;
  edit.last_sequence = 5;
  edit.next_file_number = 4;
  auto add_table = [&](uint32_t level, uint64_t number, SequenceNumber sequence,
                       std::string_view value) {
    MemTable mem;
    mem.Add(sequence, ValueType::kValue, "k", value);
    TableInfo info;
    ASSERT_TRUE(WriteMemTableToTable(mem, TableBuilderOptions(),
                                     TableFileName(path_, number), &info)
                    .ok());
    edit.added_files.push_back({.level = level,
                                .file = {.number = number,
                                         .file_size = info.file_size,
                                         .smallest_key = info.smallest_key,
                                         .largest_key = info.largest_key}});
  };
  add_table(0, 1, 5, "new");
  add_table(1, 2, 3, "old");
  {
    VersionSet versions(path_);
    ASSERT_TRUE(versions.StartManifest(3).ok());
    ASSERT_TRUE(versions.LogAndApply(edit).ok());
  }

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "new");
}

// A crash after a flush put its table in place but before the manifest
// recorded it in full. The log still holds the writes, so the table is not
// needed, but Open cannot tell that and keeps it as an orphan.
TEST_F(DBTest, UnrecordedFlushIsUndoneAndItsLogReplayed) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  const std::string saved = (root_ / "saved.wal").string();
  std::filesystem::copy_file(WalFileName(path_, 2), saved);
  const std::string manifest = ManifestFileName(path_, 1);
  const auto size_before = std::filesystem::file_size(manifest);
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  ASSERT_EQ(FileNumbers(FileType::kTable), std::vector<uint64_t>{4});

  // Tear the edit, which lost its last byte, and restore the log.
  ASSERT_GT(std::filesystem::file_size(manifest), size_before);
  std::filesystem::resize_file(manifest,
                               std::filesystem::file_size(manifest) - 1);
  std::filesystem::copy_file(saved, WalFileName(path_, 2));

  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_TRUE(FileNumbers(FileType::kTable).empty());
  EXPECT_EQ(FileNumbers(FileType::kOrphan), std::vector<uint64_t>{4});
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "2");
}

// Damage to the last edit after it was synced looks like a torn append, but the
// flush had finished and deleted its log. The table is the only copy of its
// writes, so no later open may delete it either.
TEST_F(DBTest, TableOfADamagedLastEditIsKeptAsAnOrphan) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  ASSERT_TRUE(db->Put("c", "3").ok());
  db.reset();
  ASSERT_EQ(FileNumbers(FileType::kTable), (std::vector<uint64_t>{4, 6}));
  const std::string manifest = ManifestFileName(path_, 1);
  {
    std::fstream f(manifest, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(static_cast<std::streamoff>(std::filesystem::file_size(manifest)) -
            1);
    f.put('\x7f');
  }

  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
    EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
    EXPECT_EQ(GetOrNotFound(db.get(), "b"), "NOT_FOUND");
    EXPECT_EQ(GetOrNotFound(db.get(), "c"), "3");
    ASSERT_TRUE(db->Put("d", std::to_string(i)).ok());
    db.reset();
    EXPECT_EQ(FileNumbers(FileType::kOrphan), std::vector<uint64_t>{6});
    EXPECT_EQ(ReadTable(OrphanFileName(path_, 6)),
              (std::vector<TableEntry>{{"b", 2, ValueType::kValue, "2"}}));
  }
}

TEST_F(DBTest, OrphanNumberIsNotReused) {
  std::filesystem::create_directory(path_);
  std::ofstream(OrphanFileName(path_, 7)) << "kept table";
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(Children(),
            (std::vector<std::string>{"000007.orphan", "000008.manifest",
                                      "000009.wal", "CURRENT", "LOCK"}));
}

TEST_F(DBTest, MissingLiveTableFailsOpen) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  std::filesystem::remove(TableFileName(path_, 4));
  const std::vector<std::string> before = Children();

  const Status s = DB::Open(Options(), path_, &db);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  EXPECT_NE(s.message().find("000004.sst"), std::string::npos) << s.ToString();
  EXPECT_EQ(db, nullptr);
  EXPECT_EQ(Children(), before);
}

TEST_F(DBTest, MissingManifestFailsOpenAndDeletesNothing) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();
  std::filesystem::remove(ManifestFileName(path_, 1));
  const std::vector<std::string> before = Children();

  const Status s = DB::Open(Options(), path_, &db);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_NE(s.message().find("000001.manifest"), std::string::npos)
      << s.ToString();
  EXPECT_EQ(db, nullptr);
  EXPECT_EQ(Children(), before);
}

// Without CURRENT or its manifest nothing says which tables are live, so none
// may be deleted and the directory must not be taken for a new database.
TEST_F(DBTest, LostFileListFailsOpenAndDeletesNothing) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  ASSERT_TRUE(db->Put("b", "2").ok());
  db.reset();

  std::filesystem::resize_file(ManifestFileName(path_, 1), 0);
  std::vector<std::string> before = Children();
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsCorruption());
  EXPECT_EQ(Children(), before);

  std::filesystem::remove(CurrentFileName(path_));
  before = Children();
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsCorruption());
  EXPECT_EQ(Children(), before);

  // A log alone is enough to show that the directory was in use.
  std::filesystem::remove(TableFileName(path_, 4));
  before = Children();
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsCorruption());
  EXPECT_EQ(Children(), before);
}

TEST_F(DBTest, FailedFlushIsStickyAndKeepsWritesReadable) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  // A directory where the flush writes table 4 makes the flush fail after it
  // has started log 3.
  std::filesystem::create_directory(TempFileName(path_, 4));
  ASSERT_TRUE(db->Put("a", "1").ok());

  const Status s = db->Put("b", "2");
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_EQ(db->Put("c", "3"), s);
  EXPECT_EQ(db->Delete("a"), s);
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "NOT_FOUND");
  db.reset();

  // Log 2 was kept, so nothing acknowledged is lost.
  std::filesystem::remove(TempFileName(path_, 4));
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  EXPECT_EQ(GetOrNotFound(db.get(), "b"), "NOT_FOUND");
  EXPECT_EQ(GetOrNotFound(db.get(), "c"), "NOT_FOUND");
}

TEST_F(DBTest, FlushFailsRatherThanWrapTheFileNumber) {
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  db.reset();
  std::ofstream(TableFileName(path_, UINT64_MAX - 4)) << "stray";

  // The new manifest and log leave too few numbers for a flush.
  ASSERT_TRUE(DB::Open(WithMemTableBytes(1), path_, &db).ok());
  ASSERT_TRUE(db->Put("a", "1").ok());
  EXPECT_TRUE(db->Put("b", "2").IsCorruption());
  EXPECT_EQ(GetOrNotFound(db.get(), "a"), "1");
  db.reset();
  // Nor are there enough left to open it again.
  EXPECT_TRUE(DB::Open(Options(), path_, &db).IsCorruption());
}

// A read-only mapping of `size` zero bytes that are never touched, so a test
// can pass a key or value over 4 GiB without allocating it.
class HugeBuffer {
 public:
  explicit HugeBuffer(size_t size)
      : size_(size),
        data_(::mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0)) {
  }
  ~HugeBuffer() {
    if (data_ != MAP_FAILED) {
      ::munmap(data_, size_);
    }
  }
  HugeBuffer(const HugeBuffer&) = delete;
  HugeBuffer& operator=(const HugeBuffer&) = delete;

  bool ok() const { return data_ != MAP_FAILED; }
  std::string_view view() const {
    return {static_cast<const char*>(data_), size_};
  }

 private:
  size_t size_;
  void* data_;
};

TEST_F(DBTest, OversizedKeyOrValueIsInvalidArgument) {
  // Keys need room for the 8-byte tag within a 32-bit length.
  HugeBuffer key(size_t{UINT32_MAX} - 7);
  HugeBuffer value(size_t{UINT32_MAX} + 1);
  if (!key.ok() || !value.ok()) {
    GTEST_SKIP() << "cannot reserve 8 GiB of address space";
  }

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_TRUE(db->Put(key.view(), "v").IsInvalidArgument());
  EXPECT_TRUE(db->Put("k", value.view()).IsInvalidArgument());
  EXPECT_TRUE(db->Delete(key.view()).IsInvalidArgument());
  std::string unused;
  EXPECT_TRUE(db->Get(key.view(), &unused).IsNotFound());

  // Nothing reached the log, and the DB still accepts writes.
  ASSERT_TRUE(db->Put("k", "v").ok());
  db.reset();
  ASSERT_TRUE(DB::Open(Options(), path_, &db).ok());
  EXPECT_EQ(GetOrNotFound(db.get(), "k"), "v");
}

}  // namespace
}  // namespace sediment
