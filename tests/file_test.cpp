#include "sediment/file.h"

#include <gtest/gtest.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sediment {
namespace {

class FileTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto* info = testing::UnitTest::GetInstance()->current_test_info();
    dir_ = std::filesystem::temp_directory_path() /
           (std::string("sediment_file_test_") + info->name());
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::string Path(const std::string& name) const {
    return (dir_ / name).string();
  }

  // Write `data` to `name`, syncing and closing it.
  void WriteFile(const std::string& name, std::string_view data) {
    std::unique_ptr<WritableFile> file;
    ASSERT_TRUE(NewWritableFile(Path(name), &file).ok());
    ASSERT_TRUE(file->Append(data).ok());
    ASSERT_TRUE(file->Sync().ok());
    ASSERT_TRUE(file->Close().ok());
  }

  std::filesystem::path dir_;
};

TEST_F(FileTest, WriteSyncReopenAndReadBackSequentially) {
  WriteFile("a", "hello, world");

  std::unique_ptr<SequentialFile> file;
  ASSERT_TRUE(NewSequentialFile(Path("a"), &file).ok());
  std::array<char, 64> scratch;
  std::string_view result;
  ASSERT_TRUE(file->Read(5, scratch.data(), &result).ok());
  EXPECT_EQ(result, "hello");
  ASSERT_TRUE(file->Read(scratch.size(), scratch.data(), &result).ok());
  EXPECT_EQ(result, ", world");
  ASSERT_TRUE(file->Read(scratch.size(), scratch.data(), &result).ok());
  EXPECT_TRUE(result.empty());
}

TEST_F(FileTest, MultipleAppendsAreConcatenated) {
  std::unique_ptr<WritableFile> file;
  ASSERT_TRUE(NewWritableFile(Path("a"), &file).ok());
  ASSERT_TRUE(file->Append("abc").ok());
  ASSERT_TRUE(file->Append("").ok());
  ASSERT_TRUE(file->Append("def").ok());
  ASSERT_TRUE(file->Close().ok());

  EXPECT_EQ(std::filesystem::file_size(Path("a")), 6U);
  std::unique_ptr<RandomAccessFile> reader;
  ASSERT_TRUE(NewRandomAccessFile(Path("a"), &reader).ok());
  std::array<char, 8> scratch;
  std::string_view result;
  ASSERT_TRUE(reader->Read(0, 6, scratch.data(), &result).ok());
  EXPECT_EQ(result, "abcdef");
}

TEST_F(FileTest, LargeAppendRoundTrips) {
  std::string data(size_t{3} * 1024 * 1024, '\0');
  for (size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<char>(i * 31 + i / 256);
  }
  WriteFile("big", data);

  std::unique_ptr<RandomAccessFile> file;
  ASSERT_TRUE(NewRandomAccessFile(Path("big"), &file).ok());
  std::string scratch(data.size(), '\0');
  std::string_view result;
  ASSERT_TRUE(file->Read(0, data.size(), scratch.data(), &result).ok());
  EXPECT_EQ(result, data);
}

// macOS rejects a single write(2) of more than INT_MAX bytes with EINVAL, so
// Append must split it. /dev/null and untouched anonymous pages (which read as
// zeros) keep this cheap: no real memory or disk is used.
TEST_F(FileTest, AppendOverTwoGiBSucceeds) {
  const size_t size = (size_t{1} << 31U) + 1;
  // NOLINTNEXTLINE(bugprone-signed-bitwise): MAP_* flags are int macros.
  void* pages = mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
  ASSERT_NE(pages, MAP_FAILED);
  std::unique_ptr<WritableFile> file;
  ASSERT_TRUE(NewWritableFile("/dev/null", &file).ok());
  const Status s = file->Append({static_cast<const char*>(pages), size});
  EXPECT_TRUE(s.ok()) << s.ToString();
  EXPECT_TRUE(file->Close().ok());
  munmap(pages, size);
}

TEST_F(FileTest, NewWritableFileTruncatesExistingFile) {
  WriteFile("a", "old contents that are long");
  WriteFile("a", "new");
  EXPECT_EQ(std::filesystem::file_size(Path("a")), 3U);
}

TEST_F(FileTest, SequentialSkip) {
  WriteFile("a", "0123456789");
  std::unique_ptr<SequentialFile> file;
  ASSERT_TRUE(NewSequentialFile(Path("a"), &file).ok());
  ASSERT_TRUE(file->Skip(4).ok());
  std::array<char, 16> scratch;
  std::string_view result;
  ASSERT_TRUE(file->Read(3, scratch.data(), &result).ok());
  EXPECT_EQ(result, "456");
  ASSERT_TRUE(file->Skip(100).ok());
  ASSERT_TRUE(file->Read(3, scratch.data(), &result).ok());
  EXPECT_TRUE(result.empty());
}

TEST_F(FileTest, RandomAccessReadsAtOffsets) {
  WriteFile("a", "0123456789");
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_TRUE(NewRandomAccessFile(Path("a"), &file).ok());
  std::array<char, 16> scratch;
  std::string_view result;

  ASSERT_TRUE(file->Read(7, 2, scratch.data(), &result).ok());
  EXPECT_EQ(result, "78");
  ASSERT_TRUE(file->Read(0, 3, scratch.data(), &result).ok());
  EXPECT_EQ(result, "012");
}

TEST_F(FileTest, RandomAccessReadPastEndIsShortNotAnError) {
  WriteFile("a", "0123456789");
  std::unique_ptr<RandomAccessFile> file;
  ASSERT_TRUE(NewRandomAccessFile(Path("a"), &file).ok());
  std::array<char, 16> scratch;
  std::string_view result;

  ASSERT_TRUE(file->Read(8, 10, scratch.data(), &result).ok());
  EXPECT_EQ(result, "89");
  ASSERT_TRUE(file->Read(10, 4, scratch.data(), &result).ok());
  EXPECT_TRUE(result.empty());
  ASSERT_TRUE(file->Read(1000, 4, scratch.data(), &result).ok());
  EXPECT_TRUE(result.empty());
}

TEST_F(FileTest, OpeningMissingFileForReadingReturnsIOError) {
  std::unique_ptr<SequentialFile> seq;
  const Status s1 = NewSequentialFile(Path("missing"), &seq);
  EXPECT_TRUE(s1.IsIOError());
  EXPECT_EQ(seq, nullptr);
  EXPECT_NE(s1.message().find("missing"), std::string_view::npos);

  std::unique_ptr<RandomAccessFile> rnd;
  EXPECT_TRUE(NewRandomAccessFile(Path("missing"), &rnd).IsIOError());
  EXPECT_EQ(rnd, nullptr);
}

TEST_F(FileTest, CreatingFileInMissingDirectoryReturnsIOError) {
  std::unique_ptr<WritableFile> file;
  EXPECT_TRUE(NewWritableFile(Path("no/such/dir/a"), &file).IsIOError());
  EXPECT_EQ(file, nullptr);
}

TEST_F(FileTest, UseAfterCloseReturnsInvalidArgumentAndCloseIsIdempotent) {
  std::unique_ptr<WritableFile> file;
  ASSERT_TRUE(NewWritableFile(Path("a"), &file).ok());
  ASSERT_TRUE(file->Close().ok());
  EXPECT_TRUE(file->Close().ok());
  EXPECT_TRUE(file->Append("x").IsInvalidArgument());
  EXPECT_TRUE(file->Sync().IsInvalidArgument());
}

TEST_F(FileTest, SyncDirSucceedsOnADirectory) {
  WriteFile("a", "x");
  EXPECT_TRUE(SyncDir(dir_.string()).ok());
}

TEST_F(FileTest, SyncDirOnMissingDirectoryIsIOError) {
  EXPECT_TRUE(SyncDir(Path("missing")).IsIOError());
}

TEST_F(FileTest, SyncDirOnRegularFileIsIOError) {
  WriteFile("a", "x");
  EXPECT_TRUE(SyncDir(Path("a")).IsIOError());
}

TEST_F(FileTest, CreateDirIfMissingCreatesOnceThenAcceptsTheExistingOne) {
  ASSERT_TRUE(CreateDirIfMissing(Path("d")).ok());
  EXPECT_TRUE(std::filesystem::is_directory(Path("d")));
  EXPECT_TRUE(CreateDirIfMissing(Path("d")).ok());
}

TEST_F(FileTest, CreateDirIfMissingWithMissingParentIsIOError) {
  EXPECT_TRUE(CreateDirIfMissing(Path("missing/d")).IsIOError());
}

TEST_F(FileTest, GetChildrenListsEntriesWithoutDotEntries) {
  WriteFile("a", "x");
  WriteFile("b", "y");
  std::filesystem::create_directory(Path("sub"));
  std::vector<std::string> names = {"stale"};
  ASSERT_TRUE(GetChildren(dir_.string(), &names).ok());
  std::ranges::sort(names);
  EXPECT_EQ(names, (std::vector<std::string>{"a", "b", "sub"}));
}

TEST_F(FileTest, GetChildrenOnMissingDirectoryIsIOError) {
  std::vector<std::string> names;
  EXPECT_TRUE(GetChildren(Path("missing"), &names).IsIOError());
}

TEST_F(FileTest, RemoveFileDeletesIt) {
  WriteFile("a", "data");
  ASSERT_TRUE(RemoveFile(Path("a")).ok());
  EXPECT_FALSE(std::filesystem::exists(Path("a")));
}

TEST_F(FileTest, RemoveMissingFileIsIOError) {
  EXPECT_TRUE(RemoveFile(Path("missing")).IsIOError());
}

TEST_F(FileTest, RenameFileReplacesTheTarget) {
  WriteFile("from", "new");
  WriteFile("to", "old contents");
  ASSERT_TRUE(RenameFile(Path("from"), Path("to")).ok());
  EXPECT_FALSE(std::filesystem::exists(Path("from")));
  uint64_t size = 0;
  ASSERT_TRUE(GetFileSize(Path("to"), &size).ok());
  EXPECT_EQ(size, 3U);
}

TEST_F(FileTest, RenameMissingFileIsIOError) {
  EXPECT_TRUE(RenameFile(Path("missing"), Path("to")).IsIOError());
}

TEST_F(FileTest, GetFileSizeReportsBytesWritten) {
  WriteFile("a", "hello");
  WriteFile("empty", "");
  uint64_t size = 7;
  ASSERT_TRUE(GetFileSize(Path("a"), &size).ok());
  EXPECT_EQ(size, 5U);
  ASSERT_TRUE(GetFileSize(Path("empty"), &size).ok());
  EXPECT_EQ(size, 0U);
}

TEST_F(FileTest, GetFileSizeOfMissingFileIsIOError) {
  uint64_t size = 7;
  EXPECT_TRUE(GetFileSize(Path("missing"), &size).IsIOError());
  EXPECT_EQ(size, 7U);
}

TEST_F(FileTest, LockFileIsExclusiveUntilReleased) {
  std::unique_ptr<FileLock> first;
  ASSERT_TRUE(LockFile(Path("LOCK"), &first).ok());
  ASSERT_NE(first, nullptr);

  // flock(2) locks belong to an open of the file, so a second open in the
  // same process conflicts too.
  std::unique_ptr<FileLock> second;
  const Status s = LockFile(Path("LOCK"), &second);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_EQ(second, nullptr);

  first.reset();
  EXPECT_TRUE(LockFile(Path("LOCK"), &second).ok());
}

TEST_F(FileTest, LockFileInMissingDirectoryIsIOError) {
  std::unique_ptr<FileLock> lock;
  EXPECT_TRUE(LockFile(Path("missing/LOCK"), &lock).IsIOError());
}

#ifdef __APPLE__
// /dev/null rejects F_FULLFSYNC with ENODEV but accepts fsync, so Sync() must
// fall back rather than report the rejection as a failure.
TEST_F(FileTest, SyncFallsBackToFsyncWhenFullFsyncIsUnsupported) {
  std::unique_ptr<WritableFile> file;
  ASSERT_TRUE(NewWritableFile("/dev/null", &file).ok());
  ASSERT_TRUE(file->Append("x").ok());
  EXPECT_TRUE(file->Sync().ok());
  EXPECT_TRUE(file->Close().ok());
}
#endif

}  // namespace
}  // namespace sediment
