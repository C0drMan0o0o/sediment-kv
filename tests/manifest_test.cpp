#include "sediment/manifest.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sediment/file.h"
#include "sediment/filename.h"
#include "sediment/internal_key.h"
#include "sediment/version_edit.h"
#include "sediment/wal.h"

namespace sediment {
namespace {

std::string Key(std::string_view user_key, SequenceNumber sequence) {
  std::string out;
  AppendInternalKey(
      &out,
      {.user_key = user_key, .sequence = sequence, .type = ValueType::kValue});
  return out;
}

// An edit like a flush makes: one new level-0 table.
VersionEdit FlushEdit(uint64_t table_number, SequenceNumber last_sequence) {
  VersionEdit edit;
  edit.last_sequence = last_sequence;
  edit.next_file_number = table_number + 1;
  edit.added_files = {{.level = 0,
                       .file = {.number = table_number,
                                .file_size = 4096,
                                .smallest_key = Key("a", last_sequence),
                                .largest_key = Key("m", 1)}}};
  return edit;
}

class ManifestTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto* info = testing::UnitTest::GetInstance()->current_test_info();
    dir_ = std::filesystem::temp_directory_path() /
           (std::string("sediment_manifest_test_") + info->name());
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string Db() const { return dir_.string(); }

  // Create manifest `number` holding `edits`, the first as its snapshot.
  void WriteManifest(uint64_t number, const std::vector<VersionEdit>& edits) {
    std::unique_ptr<ManifestWriter> manifest;
    Status s = ManifestWriter::Create(Db(), number, edits.at(0), &manifest);
    ASSERT_TRUE(s.ok()) << s.ToString();
    for (size_t i = 1; i < edits.size(); ++i) {
      s = manifest->Append(edits[i]);
      ASSERT_TRUE(s.ok()) << s.ToString();
    }
  }

  void WriteRaw(const std::string& path, std::string_view contents) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << contents;
    ASSERT_TRUE(out.good());
  }

  std::string ReadRaw(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }

  // Expect CURRENT to name manifest `number`, and that to hold `edits`, with a
  // torn edit after them if `torn`.
  void ExpectCurrent(uint64_t number, const std::vector<VersionEdit>& edits,
                     bool torn = false) {
    uint64_t current = 0;
    Status s = ReadCurrentFile(Db(), &current);
    ASSERT_TRUE(s.ok()) << s.ToString();
    EXPECT_EQ(current, number);
    std::vector<VersionEdit> read;
    bool tail_dropped = !torn;
    s = ReadManifest(Db(), current, &read, &tail_dropped);
    ASSERT_TRUE(s.ok()) << s.ToString();
    EXPECT_EQ(read, edits);
    EXPECT_EQ(tail_dropped, torn);
  }

  std::filesystem::path dir_;
};

TEST_F(ManifestTest, EditsReadBackInOrder) {
  VersionEdit compaction;
  compaction.next_file_number = 9;
  compaction.deleted_files = {{.level = 0, .number = 5},
                              {.level = 0, .number = 7}};
  compaction.added_files = {{.level = 1,
                             .file = {.number = 8,
                                      .file_size = 8192,
                                      .smallest_key = Key("a", 20),
                                      .largest_key = Key("m", 1)}}};
  const std::vector<VersionEdit> edits = {FlushEdit(5, 10), FlushEdit(7, 20),
                                          compaction};
  WriteManifest(3, edits);
  ExpectCurrent(3, edits);
}

TEST_F(ManifestTest, EmptySnapshotIsAnEdit) {
  // A new database has no tables, but its manifest still has a first record.
  WriteManifest(1, {VersionEdit()});
  ExpectCurrent(1, {VersionEdit()});
}

TEST_F(ManifestTest, AppendedEditIsReadableWhileTheWriterIsOpen) {
  std::unique_ptr<ManifestWriter> manifest;
  ASSERT_TRUE(ManifestWriter::Create(Db(), 1, VersionEdit(), &manifest).ok());
  ASSERT_TRUE(manifest->Append(FlushEdit(2, 5)).ok());
  ExpectCurrent(1, {VersionEdit(), FlushEdit(2, 5)});
}

TEST_F(ManifestTest, CreateLeavesOnlyTheManifestAndCurrent) {
  WriteManifest(4, {VersionEdit()});
  EXPECT_EQ(ReadRaw(CurrentFileName(Db())), "000004.manifest\n");
  std::vector<std::string> names;
  ASSERT_TRUE(GetChildren(Db(), &names).ok());
  EXPECT_EQ(names.size(), 2U);
  EXPECT_TRUE(std::filesystem::exists(ManifestFileName(Db(), 4)));
}

TEST_F(ManifestTest, NewManifestReplacesCurrentAndKeepsTheOldFile) {
  WriteManifest(1, {FlushEdit(2, 5)});
  WriteManifest(3, {FlushEdit(2, 5), FlushEdit(4, 9)});
  ExpectCurrent(3, {FlushEdit(2, 5), FlushEdit(4, 9)});
  std::vector<VersionEdit> old;
  bool tail_dropped = false;
  ASSERT_TRUE(ReadManifest(Db(), 1, &old, &tail_dropped).ok());
  EXPECT_EQ(old, std::vector<VersionEdit>{FlushEdit(2, 5)});
}

TEST_F(ManifestTest, FailureBeforeTheRenameKeepsTheOldManifestCurrent) {
  WriteManifest(1, {FlushEdit(2, 5)});
  // A directory in the way of the temporary file stops CURRENT being written.
  std::filesystem::create_directory(TempFileName(Db(), 3));
  std::unique_ptr<ManifestWriter> manifest;
  EXPECT_TRUE(
      ManifestWriter::Create(Db(), 3, FlushEdit(2, 9), &manifest).IsIOError());
  EXPECT_EQ(manifest, nullptr);
  ExpectCurrent(1, {FlushEdit(2, 5)});
}

TEST_F(ManifestTest, CreateInAMissingDirectoryIsAnIOError) {
  std::unique_ptr<ManifestWriter> manifest;
  EXPECT_TRUE(
      ManifestWriter::Create(Db() + "/none", 1, VersionEdit(), &manifest)
          .IsIOError());
  EXPECT_EQ(manifest, nullptr);
}

TEST_F(ManifestTest, MissingFilesAreIOErrors) {
  uint64_t number = 7;
  EXPECT_TRUE(ReadCurrentFile(Db(), &number).IsIOError());
  EXPECT_EQ(number, 7U);
  std::vector<VersionEdit> edits = {FlushEdit(2, 5)};
  bool tail_dropped = false;
  EXPECT_TRUE(ReadManifest(Db(), 1, &edits, &tail_dropped).IsIOError());
  EXPECT_EQ(edits, std::vector<VersionEdit>{FlushEdit(2, 5)});
}

TEST_F(ManifestTest, MalformedCurrentIsCorruption) {
  for (const std::string_view contents : {
           std::string_view(""),
           std::string_view("\n"),
           std::string_view("000001.manifest"),  // cut short: no newline
           std::string_view("000001.manif"),
           std::string_view("000001.sst\n"),
           std::string_view("LOCK\n"),
           std::string_view("000001.manifest\n\n"),
           std::string_view("000001.manifest\n000002.manifest\n"),
           std::string_view("../000001.manifest\n"),
           std::string_view("000001.manifest\0\n", 17),
       }) {
    SCOPED_TRACE(testing::PrintToString(contents));
    WriteRaw(CurrentFileName(Db()), contents);
    uint64_t number = 7;
    EXPECT_TRUE(ReadCurrentFile(Db(), &number).IsCorruption());
    EXPECT_EQ(number, 7U);
  }
}

TEST_F(ManifestTest, OverlongCurrentIsCorruption) {
  // The first 64 bytes, all that is read, would be valid on their own.
  WriteRaw(CurrentFileName(Db()), std::string(53, '0') + "1.manifest\n" + "x");
  uint64_t number = 7;
  EXPECT_TRUE(ReadCurrentFile(Db(), &number).IsCorruption());
  EXPECT_EQ(number, 7U);
}

TEST_F(ManifestTest, LargestFileNumberRoundTripsThroughCurrent) {
  WriteManifest(UINT64_MAX, {VersionEdit()});
  ExpectCurrent(UINT64_MAX, {VersionEdit()});
}

// A crash can cut the last append short anywhere. That edit was never
// acknowledged, so it is dropped and the earlier ones are kept.
TEST_F(ManifestTest, TornFinalEditIsDropped) {
  const std::vector<VersionEdit> kept = {FlushEdit(2, 5), FlushEdit(3, 9)};
  WriteManifest(1, kept);
  const std::string path = ManifestFileName(Db(), 1);
  const size_t kept_size = ReadRaw(path).size();
  WriteManifest(1, {kept[0], kept[1], FlushEdit(4, 12)});
  const std::string bytes = ReadRaw(path);
  ASSERT_GT(bytes.size(), kept_size);
  for (size_t size = kept_size; size < bytes.size(); ++size) {
    SCOPED_TRACE(size);
    WriteRaw(path, std::string_view(bytes).substr(0, size));
    // Cut exactly between two edits, the manifest looks complete.
    ExpectCurrent(1, kept, /*torn=*/size > kept_size);
  }
}

// The first edit is synced before CURRENT names the manifest, so no crash can
// lose it. Without it the file set is unknown, not empty.
TEST_F(ManifestTest, ManifestWithoutAnIntactFirstEditIsCorruption) {
  WriteManifest(1, {FlushEdit(2, 5)});
  const std::string path = ManifestFileName(Db(), 1);
  const std::string bytes = ReadRaw(path);
  for (size_t size = 0; size < bytes.size(); ++size) {
    SCOPED_TRACE(size);
    WriteRaw(path, std::string_view(bytes).substr(0, size));
    std::vector<VersionEdit> edits;
    bool tail_dropped = false;
    EXPECT_TRUE(ReadManifest(Db(), 1, &edits, &tail_dropped).IsCorruption());
  }
}

TEST_F(ManifestTest, DamageBeforeTheLastEditIsCorruption) {
  WriteManifest(1, {FlushEdit(2, 5), FlushEdit(3, 9)});
  const std::string path = ManifestFileName(Db(), 1);
  std::string bytes = ReadRaw(path);
  bytes[wal::kHeaderSize] = '\x7f';  // first payload byte of the first edit
  WriteRaw(path, bytes);
  std::vector<VersionEdit> edits = {FlushEdit(8, 8)};
  bool tail_dropped = false;
  EXPECT_TRUE(ReadManifest(Db(), 1, &edits, &tail_dropped).IsCorruption());
  EXPECT_EQ(edits, std::vector<VersionEdit>{FlushEdit(8, 8)});
}

TEST_F(ManifestTest, IntactRecordThatIsNotAnEditIsCorruption) {
  std::unique_ptr<WritableFile> file;
  ASSERT_TRUE(NewWritableFile(ManifestFileName(Db(), 1), &file).ok());
  wal::Writer log(std::move(file));
  std::string record;
  FlushEdit(2, 5).EncodeTo(&record);
  ASSERT_TRUE(log.AddRecord(record).ok());
  ASSERT_TRUE(log.AddRecord("\x7f").ok());
  ASSERT_TRUE(log.Close().ok());
  std::vector<VersionEdit> edits;
  bool tail_dropped = false;
  EXPECT_TRUE(ReadManifest(Db(), 1, &edits, &tail_dropped).IsCorruption());
  EXPECT_TRUE(edits.empty());
}

}  // namespace
}  // namespace sediment
