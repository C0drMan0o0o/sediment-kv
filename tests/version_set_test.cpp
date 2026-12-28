#include "sediment/version_set.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/filename.h"
#include "sediment/internal_key.h"
#include "sediment/manifest.h"
#include "sediment/version_edit.h"

namespace sediment {
namespace {

std::string Key(std::string_view user_key, SequenceNumber sequence) {
  std::string out;
  AppendInternalKey(
      &out,
      {.user_key = user_key, .sequence = sequence, .type = ValueType::kValue});
  return out;
}

FileMetadata File(uint64_t number) {
  return {.number = number,
          .file_size = 1000 + number,
          .smallest_key = Key("a", number),
          .largest_key = Key("m", 1)};
}

// An edit like a flush makes: one new level-0 table.
VersionEdit Flush(uint64_t number, SequenceNumber last_sequence) {
  VersionEdit edit;
  edit.last_sequence = last_sequence;
  edit.next_file_number = number + 1;
  edit.added_files = {{.level = 0, .file = File(number)}};
  return edit;
}

std::vector<uint64_t> Numbers(const VersionSet& versions, uint32_t level) {
  std::vector<uint64_t> numbers;
  for (const auto& [number, file] : versions.files(level)) {
    EXPECT_EQ(file, File(number));
    numbers.push_back(number);
  }
  return numbers;
}

using FileNumbers = std::vector<uint64_t>;

class VersionSetTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto* info = testing::UnitTest::GetInstance()->current_test_info();
    dir_ = std::filesystem::temp_directory_path() /
           (std::string("sediment_version_set_test_") + info->name());
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string Db() const { return dir_.string(); }

  // Expect a fresh recovery to give exactly what `versions` holds.
  void ExpectRecovers(const VersionSet& versions) {
    VersionSet recovered(Db());
    const Status s = recovered.Recover();
    ASSERT_TRUE(s.ok()) << s.ToString();
    for (uint32_t level = 0; level < kNumLevels; ++level) {
      EXPECT_EQ(recovered.files(level), versions.files(level)) << level;
    }
    EXPECT_EQ(recovered.last_sequence(), versions.last_sequence());
    EXPECT_EQ(recovered.next_file_number(), versions.next_file_number());
  }

  std::filesystem::path dir_;
};

TEST_F(VersionSetTest, NewDatabaseHasNoTables) {
  VersionSet versions(Db());
  ASSERT_TRUE(versions.StartManifest(1).ok());
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    EXPECT_TRUE(versions.files(level).empty()) << level;
  }
  EXPECT_EQ(versions.last_sequence(), 0U);
  EXPECT_EQ(versions.next_file_number(), 2U);
  ExpectRecovers(versions);
}

TEST_F(VersionSetTest, RecoverRebuildsEachLevelFromTheEdits) {
  VersionSet versions(Db());
  ASSERT_TRUE(versions.StartManifest(1).ok());
  ASSERT_TRUE(versions.LogAndApply(Flush(2, 10)).ok());
  ASSERT_TRUE(versions.LogAndApply(Flush(3, 20)).ok());
  ASSERT_TRUE(versions.LogAndApply(Flush(4, 30)).ok());
  // Merge tables 2 and 3 into level 1.
  VersionEdit compaction;
  compaction.next_file_number = 7;
  compaction.deleted_files = {{.level = 0, .number = 2},
                              {.level = 0, .number = 3}};
  compaction.added_files = {{.level = 1, .file = File(5)},
                            {.level = 1, .file = File(6)}};
  ASSERT_TRUE(versions.LogAndApply(compaction).ok());
  // Move table 6 down a level.
  VersionEdit move;
  move.deleted_files = {{.level = 1, .number = 6}};
  move.added_files = {{.level = 2, .file = File(6)}};
  ASSERT_TRUE(versions.LogAndApply(move).ok());

  EXPECT_EQ(Numbers(versions, 0), FileNumbers{4});
  EXPECT_EQ(Numbers(versions, 1), FileNumbers{5});
  EXPECT_EQ(Numbers(versions, 2), FileNumbers{6});
  EXPECT_FALSE(versions.IsLive(2));
  EXPECT_TRUE(versions.IsLive(4));
  EXPECT_TRUE(versions.IsLive(6));
  EXPECT_EQ(versions.last_sequence(), 30U);
  EXPECT_EQ(versions.next_file_number(), 7U);
  ExpectRecovers(versions);
}

TEST_F(VersionSetTest, NewManifestStartsWithEveryRecoveredTable) {
  {
    VersionSet versions(Db());
    ASSERT_TRUE(versions.StartManifest(1).ok());
    ASSERT_TRUE(versions.LogAndApply(Flush(2, 10)).ok());
    VersionEdit deep;
    deep.next_file_number = 4;
    deep.added_files = {{.level = kNumLevels - 1, .file = File(3)}};
    ASSERT_TRUE(versions.LogAndApply(deep).ok());
  }
  VersionSet versions(Db());
  ASSERT_TRUE(versions.Recover().ok());
  ASSERT_TRUE(versions.StartManifest(8).ok());
  std::filesystem::remove(ManifestFileName(Db(), 1));
  EXPECT_EQ(versions.next_file_number(), 9U);
  ExpectRecovers(versions);
  ASSERT_TRUE(versions.LogAndApply(Flush(9, 20)).ok());
  EXPECT_EQ(Numbers(versions, 0), (FileNumbers{2, 9}));
  EXPECT_EQ(Numbers(versions, kNumLevels - 1), FileNumbers{3});
  ExpectRecovers(versions);
}

// Edits that contradict the tables and counters after Flush(2, 10).
std::vector<VersionEdit> ContradictoryEdits() {
  VersionEdit deletes_missing;
  deletes_missing.deleted_files = {{.level = 0, .number = 1}};
  VersionEdit deletes_at_wrong_level;
  deletes_at_wrong_level.deleted_files = {{.level = 1, .number = 2}};
  VersionEdit adds_live;
  adds_live.added_files = {{.level = 0, .file = File(2)}};
  VersionEdit adds_live_at_another_level;
  adds_live_at_another_level.added_files = {{.level = 1, .file = File(2)}};
  VersionEdit adds_past_next_number;
  adds_past_next_number.added_files = {{.level = 0, .file = File(3)}};
  VersionEdit lowers_sequence;
  lowers_sequence.last_sequence = 9;
  VersionEdit lowers_file_number;
  lowers_file_number.next_file_number = 2;
  return {deletes_missing,
          deletes_at_wrong_level,
          adds_live,
          adds_live_at_another_level,
          adds_past_next_number,
          lowers_sequence,
          lowers_file_number};
}

TEST_F(VersionSetTest, ContradictoryEditIsNeitherLoggedNorApplied) {
  VersionSet versions(Db());
  ASSERT_TRUE(versions.StartManifest(1).ok());
  ASSERT_TRUE(versions.LogAndApply(Flush(2, 10)).ok());
  for (const VersionEdit& edit : ContradictoryEdits()) {
    EXPECT_TRUE(versions.LogAndApply(edit).IsCorruption());
    EXPECT_EQ(Numbers(versions, 0), FileNumbers{2});
    EXPECT_TRUE(versions.files(1).empty());
    ExpectRecovers(versions);
  }
  // The manifest is still usable.
  ASSERT_TRUE(versions.LogAndApply(Flush(3, 20)).ok());
  ExpectRecovers(versions);
}

TEST_F(VersionSetTest, ContradictoryEditInTheManifestIsCorruption) {
  for (const VersionEdit& edit : ContradictoryEdits()) {
    std::unique_ptr<ManifestWriter> manifest;
    ASSERT_TRUE(ManifestWriter::Create(Db(), 1, Flush(2, 10), &manifest).ok());
    ASSERT_TRUE(manifest->Append(edit).ok());
    VersionSet versions(Db());
    EXPECT_TRUE(versions.Recover().IsCorruption());
    EXPECT_TRUE(versions.files(0).empty());
    EXPECT_EQ(versions.last_sequence(), 0U);
  }
}

TEST_F(VersionSetTest, RecoverWithoutAManifestFails) {
  VersionSet versions(Db());
  EXPECT_TRUE(versions.Recover().IsIOError());

  ASSERT_TRUE(versions.StartManifest(1).ok());
  std::filesystem::remove(ManifestFileName(Db(), 1));
  EXPECT_TRUE(VersionSet(Db()).Recover().IsIOError());
}

}  // namespace
}  // namespace sediment
