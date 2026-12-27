#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/internal_key.h"
#include "sediment/status.h"

namespace sediment {

// Levels are numbered 0 to kNumLevels - 1.
inline constexpr uint32_t kNumLevels = 7;

// What the database needs to know about a table without opening it.
struct FileMetadata {
  uint64_t number = 0;  // names the file; see TableFileName
  uint64_t file_size = 0;
  std::string smallest_key;  // encoded internal keys
  std::string largest_key;

  friend bool operator==(const FileMetadata&, const FileMetadata&) = default;
};

struct AddedFile {
  uint32_t level = 0;
  FileMetadata file;

  friend bool operator==(const AddedFile&, const AddedFile&) = default;
};

struct DeletedFile {
  uint32_t level = 0;
  uint64_t number = 0;

  friend bool operator==(const DeletedFile&, const DeletedFile&) = default;
};

// One change to the set of live tables, and to the counters saved with it.
// Encoded as a sequence of fields, each a varint32 tag and its contents:
//
//   1  last sequence      varint64
//   2  next file number   varint64
//   3  deleted file       varint32 level, varint64 number
//   4  added file         varint32 level, varint64 number, varint64 file size,
//                         smallest key, largest key (length-prefixed)
//
// Tags 1 and 2 appear at most once, and only if set. The encoding has no
// checksum or length of its own; the log record that holds it provides both.
struct VersionEdit {
  // Highest sequence number in any table once this edit is applied.
  std::optional<SequenceNumber> last_sequence;
  // Every numbered file created so far has a lower number.
  std::optional<uint64_t> next_file_number;
  // Deletions apply before additions, so an edit can move a file to another
  // level by listing it in both.
  std::vector<DeletedFile> deleted_files;
  std::vector<AddedFile> added_files;

  // Append the encoding to `dst`. Levels must be below kNumLevels, sequence
  // numbers at most kMaxSequenceNumber, and keys valid internal keys with
  // smallest_key <= largest_key.
  void EncodeTo(std::string* dst) const;

  // Decode all of `input`, replacing `*edit`. Returns Corruption, leaving
  // `*edit` unchanged, if it is truncated, has an unknown tag or breaks a rule
  // that EncodeTo requires.
  static Status DecodeFrom(std::string_view input, VersionEdit* edit);

  friend bool operator==(const VersionEdit&, const VersionEdit&) = default;
};

}  // namespace sediment
