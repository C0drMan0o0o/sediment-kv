// Runs long random workloads against a DB and a std::map side by side. Any
// difference between them is a bug in the DB.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>

#include "sediment/db.h"
#include "sediment/iterator.h"
#include "sediment/options.h"

namespace sediment {
namespace {

using Model = std::map<std::string, std::string>;

// Across the ten seeds this makes two million operations.
constexpr int kOperations = 200'000;
constexpr int kReopens = 5;
// Few enough keys that most writes overwrite or delete an earlier version.
constexpr uint32_t kKeys = 5'000;
constexpr uint32_t kMaxValueBytes = 100;
// Small enough for each seed to flush a few dozen tables.
constexpr size_t kMemTableBytes = size_t{512} << 10U;

class DBOracleTest : public testing::TestWithParam<uint32_t> {
 protected:
  void SetUp() override {
    path_ = (std::filesystem::temp_directory_path() /
             ("sediment_db_oracle_test_" + std::to_string(GetParam())))
                .string();
    std::filesystem::remove_all(path_);
    Open();
  }

  void TearDown() override {
    snapshot_.reset();
    db_.reset();
    std::filesystem::remove_all(path_);
  }

  void Open() {
    Options options;
    options.memtable_bytes = kMemTableBytes;
    const Status s = DB::Open(options, path_, &db_);
    ASSERT_TRUE(s.ok()) << s.ToString();
  }

  void Reopen() {
    // An iterator must not outlive its DB.
    ASSERT_NO_FATAL_FAILURE(CheckSnapshot());
    snapshot_.reset();
    db_.reset();
    ASSERT_NO_FATAL_FAILURE(Open());
    ASSERT_NO_FATAL_FAILURE(CheckFullScan());
  }

  uint32_t Uniform(uint32_t n) { return static_cast<uint32_t>(rng_() % n); }

  // Not zero-padded, so keys vary in length and some are prefixes of others.
  std::string RandomKey() { return "k" + std::to_string(Uniform(kKeys)); }

  std::string RandomValue() {
    return std::string(Uniform(kMaxValueBytes + 1),
                       static_cast<char>('a' + Uniform(26)));
  }

  void Put() {
    const std::string key = RandomKey();
    const std::string value = RandomValue();
    const Status s = db_->Put(key, value);
    ASSERT_TRUE(s.ok()) << s.ToString();
    model_[key] = value;
  }

  void Delete() {
    const std::string key = RandomKey();
    const Status s = db_->Delete(key);
    ASSERT_TRUE(s.ok()) << s.ToString();
    model_.erase(key);
  }

  void CheckGet() {
    const std::string key = RandomKey();
    std::string value;
    const Status s = db_->Get(key, &value);
    const auto expected = model_.find(key);
    if (expected == model_.end()) {
      ASSERT_TRUE(s.IsNotFound()) << key << ": " << s.ToString();
    } else {
      ASSERT_TRUE(s.ok()) << key << ": " << s.ToString();
      ASSERT_EQ(value, expected->second) << key;
    }
  }

  // Compare up to `limit` entries of `it`, from its current position, with
  // those of `model` from `expected`.
  static void CheckEntries(Iterator* it, const Model& model,
                           Model::const_iterator expected, size_t limit) {
    for (size_t i = 0; i < limit && expected != model.end(); ++i) {
      ASSERT_TRUE(it->Valid()) << "ended before " << expected->first << ": "
                               << it->status().ToString();
      ASSERT_EQ(it->key(), expected->first);
      ASSERT_EQ(it->value(), expected->second) << expected->first;
      it->Next();
      ++expected;
    }
    if (expected == model.end()) {
      ASSERT_FALSE(it->Valid()) << "extra key " << it->key();
      ASSERT_TRUE(it->status().ok()) << it->status().ToString();
    }
  }

  void CheckShortScan() {
    const std::string start = RandomKey();
    const std::unique_ptr<Iterator> it = db_->NewIterator();
    it->Seek(start);
    CheckEntries(it.get(), model_, model_.lower_bound(start), 20);
  }

  void CheckFullScan() {
    const std::unique_ptr<Iterator> it = db_->NewIterator();
    it->SeekToFirst();
    CheckEntries(it.get(), model_, model_.begin(), model_.size());
  }

  void TakeSnapshot() {
    snapshot_ = db_->NewIterator();
    snapshot_model_ = model_;
  }

  // The snapshot must still show what the database held when it was taken,
  // whatever has been written or flushed since.
  void CheckSnapshot() {
    if (snapshot_ != nullptr) {
      snapshot_->SeekToFirst();
      CheckEntries(snapshot_.get(), snapshot_model_, snapshot_model_.begin(),
                   snapshot_model_.size());
    }
  }

  void RunRandomOperation() {
    const uint32_t dice = Uniform(10'000);
    if (dice < 5'500) {
      Put();
    } else if (dice < 7'500) {
      Delete();
    } else if (dice < 9'900) {
      CheckGet();
    } else if (dice < 9'998) {
      CheckShortScan();
    } else {
      ASSERT_NO_FATAL_FAILURE(CheckFullScan());
      ASSERT_NO_FATAL_FAILURE(CheckSnapshot());
      TakeSnapshot();
    }
  }

  // Seeded with the test parameter, so that a failure can be repeated.
  std::mt19937 rng_{GetParam()};
  std::string path_;
  std::unique_ptr<DB> db_;
  Model model_;
  std::unique_ptr<Iterator> snapshot_;
  Model snapshot_model_;
};

TEST_P(DBOracleTest, MatchesStdMapAcrossFlushesAndReopens) {
  for (int i = 0; i < kOperations; ++i) {
    SCOPED_TRACE("operation " + std::to_string(i));
    ASSERT_NO_FATAL_FAILURE(RunRandomOperation());
    if (Uniform(kOperations / kReopens) == 0) {
      ASSERT_NO_FATAL_FAILURE(Reopen());
    }
  }
  ASSERT_NO_FATAL_FAILURE(Reopen());

  // Guard against settings under which the test would only cover the memtable.
  const auto files = std::filesystem::directory_iterator(path_);
  const auto tables = std::ranges::count_if(files, [](const auto& entry) {
    return entry.path().extension() == ".sst";
  });
  EXPECT_GE(tables, 10);
}

INSTANTIATE_TEST_SUITE_P(Seeds, DBOracleTest, testing::Range(1U, 11U));

}  // namespace
}  // namespace sediment
