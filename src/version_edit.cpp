#include "sediment/version_edit.h"

#include <cassert>
#include <utility>

#include "sediment/coding.h"

namespace sediment {

namespace {

// The numeric values are part of the on-disk format; do not reuse or reorder.
enum class Tag : uint32_t {
  kLastSequence = 1,
  kNextFileNumber = 2,
  kDeletedFile = 3,
  kAddedFile = 4,
};

void PutTag(std::string* dst, Tag tag) {
  PutVarint32(dst, static_cast<uint32_t>(tag));
}

Status GetLevel(std::string_view* input, uint32_t* level) {
  Status s = GetVarint32(input, level);
  if (s.ok() && *level >= kNumLevels) {
    return Status::Corruption("version edit level out of range");
  }
  return s;
}

Status GetInternalKey(std::string_view* input, std::string* key) {
  std::string_view encoded;
  Status s = GetLengthPrefixed(input, &encoded);
  if (!s.ok()) {
    return s;
  }
  ParsedInternalKey parsed;
  s = ParseInternalKey(encoded, &parsed);
  if (s.ok()) {
    key->assign(encoded);
  }
  return s;
}

Status DecodeLastSequence(std::string_view* input, VersionEdit* edit) {
  if (edit->last_sequence.has_value()) {
    return Status::Corruption("version edit repeats last sequence");
  }
  SequenceNumber sequence = 0;
  Status s = GetVarint64(input, &sequence);
  if (!s.ok()) {
    return s;
  }
  if (sequence > kMaxSequenceNumber) {
    return Status::Corruption("version edit sequence out of range");
  }
  edit->last_sequence = sequence;
  return Status::OK();
}

Status DecodeNextFileNumber(std::string_view* input, VersionEdit* edit) {
  if (edit->next_file_number.has_value()) {
    return Status::Corruption("version edit repeats next file number");
  }
  uint64_t number = 0;
  Status s = GetVarint64(input, &number);
  if (s.ok()) {
    edit->next_file_number = number;
  }
  return s;
}

Status DecodeDeletedFile(std::string_view* input, VersionEdit* edit) {
  DeletedFile deleted;
  Status s = GetLevel(input, &deleted.level);
  if (s.ok()) {
    s = GetVarint64(input, &deleted.number);
  }
  if (s.ok()) {
    edit->deleted_files.push_back(deleted);
  }
  return s;
}

Status DecodeAddedFile(std::string_view* input, VersionEdit* edit) {
  AddedFile added;
  FileMetadata& file = added.file;
  Status s = GetLevel(input, &added.level);
  if (s.ok()) {
    s = GetVarint64(input, &file.number);
  }
  if (s.ok()) {
    s = GetVarint64(input, &file.file_size);
  }
  if (s.ok()) {
    s = GetInternalKey(input, &file.smallest_key);
  }
  if (s.ok()) {
    s = GetInternalKey(input, &file.largest_key);
  }
  if (!s.ok()) {
    return s;
  }
  if (CompareInternalKeys(file.smallest_key, file.largest_key) > 0) {
    return Status::Corruption("version edit key range is reversed");
  }
  edit->added_files.push_back(std::move(added));
  return Status::OK();
}

Status DecodeField(std::string_view* input, VersionEdit* edit) {
  uint32_t tag = 0;
  Status s = GetVarint32(input, &tag);
  if (!s.ok()) {
    return s;
  }
  switch (static_cast<Tag>(tag)) {
    case Tag::kLastSequence:
      return DecodeLastSequence(input, edit);
    case Tag::kNextFileNumber:
      return DecodeNextFileNumber(input, edit);
    case Tag::kDeletedFile:
      return DecodeDeletedFile(input, edit);
    case Tag::kAddedFile:
      return DecodeAddedFile(input, edit);
  }
  return Status::Corruption("version edit has unknown tag");
}

}  // namespace

void VersionEdit::EncodeTo(std::string* dst) const {
  if (last_sequence.has_value()) {
    assert(*last_sequence <= kMaxSequenceNumber);
    PutTag(dst, Tag::kLastSequence);
    PutVarint64(dst, *last_sequence);
  }
  if (next_file_number.has_value()) {
    PutTag(dst, Tag::kNextFileNumber);
    PutVarint64(dst, *next_file_number);
  }
  for (const DeletedFile& deleted : deleted_files) {
    assert(deleted.level < kNumLevels);
    PutTag(dst, Tag::kDeletedFile);
    PutVarint32(dst, deleted.level);
    PutVarint64(dst, deleted.number);
  }
  for (const AddedFile& added : added_files) {
    assert(added.level < kNumLevels);
    PutTag(dst, Tag::kAddedFile);
    PutVarint32(dst, added.level);
    PutVarint64(dst, added.file.number);
    PutVarint64(dst, added.file.file_size);
    PutLengthPrefixed(dst, added.file.smallest_key);
    PutLengthPrefixed(dst, added.file.largest_key);
  }
}

Status VersionEdit::DecodeFrom(std::string_view input, VersionEdit* edit) {
  VersionEdit result;
  while (!input.empty()) {
    Status s = DecodeField(&input, &result);
    if (!s.ok()) {
      return s;
    }
  }
  *edit = std::move(result);
  return Status::OK();
}

}  // namespace sediment
