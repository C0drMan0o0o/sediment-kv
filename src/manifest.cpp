#include "sediment/manifest.h"

#include <array>
#include <cstddef>
#include <string_view>
#include <utility>

#include "sediment/filename.h"

namespace sediment {
namespace {

// Longer than any valid CURRENT: 20 digits, ".manifest" and a newline.
constexpr size_t kCurrentReadSize = 64;

// Atomically point CURRENT at the manifest numbered `number`, which must
// already be durable, directory entry included. The new contents are written
// under a temporary name and synced before the rename, so CURRENT is never
// partly written. On failure the temporary file may be left behind for
// DB::Open to delete.
Status SetCurrentFile(const std::string& dbname, uint64_t number) {
  const std::string temp = TempFileName(dbname, number);
  std::string contents = ManifestFileName(dbname, number);
  contents.erase(0, dbname.size() + 1);
  contents += '\n';

  std::unique_ptr<WritableFile> file;
  Status s = NewWritableFile(temp, &file);
  if (s.ok()) {
    s = file->Append(contents);
  }
  if (s.ok()) {
    s = file->Sync();
  }
  if (s.ok()) {
    s = file->Close();
  }
  if (s.ok()) {
    s = RenameFile(temp, CurrentFileName(dbname));
  }
  // Until this returns, a crash can bring the old CURRENT back.
  if (s.ok()) {
    s = SyncDir(dbname);
  }
  return s;
}

}  // namespace

ManifestWriter::ManifestWriter(std::unique_ptr<WritableFile> file)
    : log_(std::move(file)) {}

Status ManifestWriter::Create(const std::string& dbname, uint64_t number,
                              const VersionEdit& snapshot,
                              std::unique_ptr<ManifestWriter>* manifest) {
  manifest->reset();
  std::unique_ptr<WritableFile> file;
  Status s = NewWritableFile(ManifestFileName(dbname, number), &file);
  if (!s.ok()) {
    return s;
  }
  std::unique_ptr<ManifestWriter> writer(new ManifestWriter(std::move(file)));
  s = writer->Append(snapshot);
  // The manifest's name must be durable before CURRENT refers to it: the
  // rename could otherwise survive a crash that the manifest does not.
  if (s.ok()) {
    s = SyncDir(dbname);
  }
  if (s.ok()) {
    s = SetCurrentFile(dbname, number);
  }
  if (s.ok()) {
    *manifest = std::move(writer);
  }
  return s;
}

Status ManifestWriter::Append(const VersionEdit& edit) {
  std::string record;
  edit.EncodeTo(&record);
  return log_.AddRecord(record, /*sync=*/true);
}

Status ReadCurrentFile(const std::string& dbname, uint64_t* number) {
  const std::string path = CurrentFileName(dbname);
  std::unique_ptr<RandomAccessFile> file;
  Status s = NewRandomAccessFile(path, &file);
  if (!s.ok()) {
    return s;
  }
  std::array<char, kCurrentReadSize> scratch;
  std::string_view contents;
  s = file->Read(0, scratch.size(), scratch.data(), &contents);
  if (!s.ok()) {
    return s;
  }
  uint64_t parsed = 0;
  FileType type{};
  if (contents.size() == scratch.size() || !contents.ends_with('\n') ||
      !ParseFileName(contents.substr(0, contents.size() - 1), &parsed, &type) ||
      type != FileType::kManifest) {
    return Status::Corruption(path + ": does not name a manifest");
  }
  *number = parsed;
  return Status::OK();
}

Status ReadManifest(const std::string& dbname, uint64_t number,
                    std::vector<VersionEdit>* edits, bool* tail_dropped) {
  const std::string path = ManifestFileName(dbname, number);
  std::unique_ptr<SequentialFile> file;
  Status s = NewSequentialFile(path, &file);
  if (!s.ok()) {
    return s;
  }
  wal::Reader reader(std::move(file));
  std::vector<VersionEdit> read;
  std::string record;
  while (reader.ReadRecord(&record)) {
    VersionEdit edit;
    s = VersionEdit::DecodeFrom(record, &edit);
    if (!s.ok()) {
      return s;
    }
    read.push_back(std::move(edit));
  }
  if (!reader.status().ok()) {
    return reader.status();
  }
  if (read.empty()) {
    // The first edit is synced before CURRENT names the manifest, so a crash
    // cannot have lost it.
    return Status::Corruption(path + ": has no intact first edit");
  }
  *edits = std::move(read);
  *tail_dropped = reader.dropped_bytes() > 0;
  return Status::OK();
}

}  // namespace sediment
