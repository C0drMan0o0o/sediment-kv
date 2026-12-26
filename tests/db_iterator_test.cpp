#include "sediment/db_iterator.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "sediment/db.h"
#include "sediment/file.h"
#include "sediment/filename.h"
#include "sediment/internal_key.h"
#include "sediment/iterator.h"
#include "sediment/memtable.h"
#include "sediment/options.h"
#include "sediment/table_builder.h"
#include "sediment/table_reader.h"

namespace sediment {
namespace {

using Entries = std::vector<std::pair<std::string, std::string>>;

// Every entry from the iterator's current position to the end.
Entries ScanFromHere(Iterator* it) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(it->key(), it->value());
  }
  EXPECT_TRUE(it->status().ok()) << it->status().ToString();
  return out;
}

Entries Scan(const DB& db) {
  const std::unique_ptr<Iterator> it = db.NewIterator();
  it->SeekToFirst();
  return ScanFromHere(it.get());
}

class DBIteratorTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto* info = testing::UnitTest::GetInstance()->current_test_info();
    root_ = std::filesystem::temp_directory_path() /
            (std::string("sediment_db_iterator_test_") + info->name());
    std::filesystem::remove_all(root_);
    std::filesystem::create_directories(root_);
    path_ = (root_ / "db").string();
  }

  void TearDown() override {
    db_.reset();
    std::filesystem::remove_all(root_);
  }

  // Open the database with the default memtable size, so that nothing below
  // fills it and every write stays in memory.
  void OpenInMemory() { ASSERT_TRUE(DB::Open(Options(), path_, &db_).ok()); }

  // Open the database so that every write first flushes the one before it:
  // each table holds one write, and the memtable holds the newest.
  void OpenOneWritePerTable() {
    Options options;
    options.memtable_bytes = 1;
    ASSERT_TRUE(DB::Open(options, path_, &db_).ok());
  }

  void Put(const std::string& key, const std::string& value) {
    ASSERT_TRUE(db_->Put(key, value).ok());
  }
  void Delete(const std::string& key) { ASSERT_TRUE(db_->Delete(key).ok()); }

  std::filesystem::path root_;
  std::string path_;
  std::unique_ptr<DB> db_;
};

TEST_F(DBIteratorTest, EmptyDatabaseHasNoEntries) {
  OpenInMemory();
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  EXPECT_FALSE(it->Valid());
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek("a");
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST_F(DBIteratorTest, HidesOldVersionsAndTombstonesInTheMemTable) {
  OpenInMemory();
  Put("b", "old");
  Put("c", "gone");
  Put("a", "1");
  Put("b", "new");
  Delete("c");
  Delete("never-written");
  EXPECT_EQ(Scan(*db_), (Entries{{"a", "1"}, {"b", "new"}}));
}

TEST_F(DBIteratorTest, HidesOldVersionsAndTombstonesAcrossTables) {
  OpenOneWritePerTable();
  Put("b", "old");
  Put("c", "gone");
  Put("d", "first");
  Put("a", "1");
  Put("b", "new");
  Delete("c");
  Delete("d");
  Put("d", "again");
  const Entries expected = {{"a", "1"}, {"b", "new"}, {"d", "again"}};
  EXPECT_EQ(Scan(*db_), expected);
  db_.reset();
  OpenOneWritePerTable();
  EXPECT_EQ(Scan(*db_), expected);
}

TEST_F(DBIteratorTest, EveryKeyDeletedIsEmpty) {
  OpenOneWritePerTable();
  Put("a", "1");
  Put("b", "2");
  Delete("a");
  Delete("b");
  EXPECT_EQ(Scan(*db_), Entries{});
}

// "" is the smallest key, so it is the first one compared with the last key
// seen, before there is one.
TEST_F(DBIteratorTest, EmptyKeyIsReturnedOnceAndCanBeDeleted) {
  OpenOneWritePerTable();
  Put("", "old");
  Put("", "new");
  Put("a", "1");
  EXPECT_EQ(Scan(*db_), (Entries{{"", "new"}, {"a", "1"}}));
  Delete("");
  EXPECT_EQ(Scan(*db_), (Entries{{"a", "1"}}));
}

// The bytes after a user key in its internal key must not affect the order.
TEST_F(DBIteratorTest, BinaryKeysAreOrderedBytewise) {
  OpenOneWritePerTable();
  const std::string nul(1, '\0');
  Put("a\xff", "4");
  Put("a" + nul, "2");
  Put("a", "1");
  Put("a" + nul + nul, "3");
  Put("\xff", "5");
  EXPECT_EQ(Scan(*db_), (Entries{{"a", "1"},
                                 {"a" + nul, "2"},
                                 {"a" + nul + nul, "3"},
                                 {"a\xff", "4"},
                                 {"\xff", "5"}}));
}

TEST_F(DBIteratorTest, SeekFindsTheFirstLiveKeyNotLessThanTheTarget) {
  OpenOneWritePerTable();
  Put("b", "old");
  Put("b", "2");
  Put("d", "gone");
  Put("f", "6");
  Delete("d");
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  it->Seek("b");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"b", "2"}, {"f", "6"}}));
  it->Seek("c");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"f", "6"}}));
  it->Seek("d");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"f", "6"}}));
  it->Seek("g");
  EXPECT_FALSE(it->Valid());
  // Seeking to the key last returned, or before it, returns it again.
  it->Seek("f");
  it->Seek("f");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"f", "6"}}));
  it->Seek("");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"b", "2"}, {"f", "6"}}));
  EXPECT_TRUE(it->status().ok());
}

// The target views the iterator's own key, which the seek replaces with a
// longer one, reallocating it.
TEST_F(DBIteratorTest, SeekAcceptsAViewOfTheCurrentKey) {
  OpenInMemory();
  const std::string long_key(500, 'a');
  const std::string short_key = "a" + std::string(40, 'b');
  Put(long_key, "1");
  Put(short_key, "2");
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  it->Seek(short_key);
  ASSERT_TRUE(it->Valid());
  it->Seek(it->key().substr(0, 1));
  EXPECT_EQ(ScanFromHere(it.get()),
            (Entries{{long_key, "1"}, {short_key, "2"}}));
}

TEST_F(DBIteratorTest, DoesNotSeeLaterWritesToTheMemTable) {
  OpenInMemory();
  Put("a", "1");
  Put("c", "3");
  Put("e", "5");
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  it->SeekToFirst();
  // These land in the memtable being iterated, around the current position.
  Put("a", "new");
  Put("b", "new");
  Delete("c");
  Put("e", "new");
  EXPECT_EQ(ScanFromHere(it.get()),
            (Entries{{"a", "1"}, {"c", "3"}, {"e", "5"}}));
  it->Seek("b");
  EXPECT_EQ(ScanFromHere(it.get()), (Entries{{"c", "3"}, {"e", "5"}}));
  EXPECT_EQ(Scan(*db_), (Entries{{"a", "new"}, {"b", "new"}, {"e", "new"}}));
}

// Without shared ownership the first flush would free the memtable under the
// iterator.
TEST_F(DBIteratorTest, SurvivesFlushesWhileInUse) {
  OpenOneWritePerTable();
  Put("a", "1");
  Put("b", "2");
  Put("c", "3");
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  it->SeekToFirst();
  Entries seen;
  for (; it->Valid(); it->Next()) {
    seen.emplace_back(it->key(), it->value());
    Delete(std::string(it->key()));
    Put("z", "new");
  }
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(seen, (Entries{{"a", "1"}, {"b", "2"}, {"c", "3"}}));
  EXPECT_EQ(Scan(*db_), (Entries{{"z", "new"}}));
}

TEST_F(DBIteratorTest, DamagedTableStopsTheScanWithCorruption) {
  OpenOneWritePerTable();
  Put("k", "old");
  Put("k", "new");
  Put("z", "x");
  // Tables 3 and 5 hold "old" and "new". Damage the newer one in place.
  {
    std::fstream f(TableFileName(path_, 5),
                   std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(0);
    f.put('\xff');
  }
  const std::unique_ptr<Iterator> it = db_->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().IsCorruption()) << it->status().ToString();
  // The error is sticky.
  it->Seek("z");
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().IsCorruption());
}

// The block CRC is good, but the key is too short to be an internal key.
TEST_F(DBIteratorTest, MalformedInternalKeyIsCorruption) {
  const std::string file_name = (root_ / "bad.sst").string();
  std::unique_ptr<WritableFile> out;
  ASSERT_TRUE(NewWritableFile(file_name, &out).ok());
  TableBuilder builder(TableBuilderOptions(), out.get());
  builder.Add("short", "v");
  ASSERT_TRUE(builder.Finish().ok());
  ASSERT_TRUE(out->Close().ok());
  std::unique_ptr<RandomAccessFile> in;
  ASSERT_TRUE(NewRandomAccessFile(file_name, &in).ok());
  std::unique_ptr<Table> table;
  ASSERT_TRUE(Table::Open(std::move(in), std::filesystem::file_size(file_name),
                          CompareInternalKeys, &table)
                  .ok());

  DBIterator it(std::make_shared<MemTable>(), {std::move(table)}, 1);
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().IsCorruption());
}

}  // namespace
}  // namespace sediment
