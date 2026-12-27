#include "sediment/version_edit.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/coding.h"
#include "sediment/internal_key.h"

namespace sediment {
namespace {

constexpr uint64_t kMaxUint64 = std::numeric_limits<uint64_t>::max();

std::string Key(std::string_view user_key, SequenceNumber sequence,
                ValueType type = ValueType::kValue) {
  std::string out;
  AppendInternalKey(&out,
                    {.user_key = user_key, .sequence = sequence, .type = type});
  return out;
}

std::string Encode(const VersionEdit& edit) {
  std::string out;
  edit.EncodeTo(&out);
  return out;
}

AddedFile File(uint32_t level, uint64_t number) {
  return {.level = level,
          .file = {.number = number,
                   .file_size = 4096,
                   .smallest_key = Key("a", 9),
                   .largest_key = Key("m", 3)}};
}

// An edit that uses every field, some more than once.
VersionEdit FullEdit() {
  VersionEdit edit;
  edit.last_sequence = 123456;
  edit.next_file_number = 42;
  edit.deleted_files = {{.level = 0, .number = 7}, {.level = 1, .number = 300}};
  edit.added_files = {File(1, 40), File(2, 41)};
  return edit;
}

void ExpectRoundTrip(const VersionEdit& edit) {
  const std::string bytes = Encode(edit);
  VersionEdit decoded;
  const Status s = VersionEdit::DecodeFrom(bytes, &decoded);
  ASSERT_TRUE(s.ok()) << s.ToString();
  EXPECT_EQ(decoded, edit);
  EXPECT_EQ(Encode(decoded), bytes);
}

void ExpectCorruption(std::string_view bytes) {
  VersionEdit edit = FullEdit();
  EXPECT_TRUE(VersionEdit::DecodeFrom(bytes, &edit).IsCorruption());
  EXPECT_EQ(edit, FullEdit()) << "a failed decode changed its output";
}

TEST(VersionEdit, EmptyEditRoundTrips) {
  EXPECT_EQ(Encode(VersionEdit()), "");
  ExpectRoundTrip(VersionEdit());
}

TEST(VersionEdit, FullEditRoundTrips) {
  ExpectRoundTrip(FullEdit());
}

TEST(VersionEdit, EachFieldRoundTripsAlone) {
  // Zero must stay distinct from absent.
  for (const uint64_t value : {uint64_t{0}, uint64_t{1}, kMaxSequenceNumber}) {
    VersionEdit edit;
    edit.last_sequence = value;
    ExpectRoundTrip(edit);
  }
  for (const uint64_t value : {uint64_t{0}, uint64_t{1}, kMaxUint64}) {
    VersionEdit edit;
    edit.next_file_number = value;
    ExpectRoundTrip(edit);
  }
  VersionEdit deleted;
  deleted.deleted_files = {{.level = kNumLevels - 1, .number = kMaxUint64}};
  ExpectRoundTrip(deleted);
  VersionEdit added;
  added.added_files = {File(kNumLevels - 1, kMaxUint64)};
  ExpectRoundTrip(added);
}

TEST(VersionEdit, BinaryAndLongKeysRoundTrip) {
  VersionEdit edit;
  AddedFile added = File(0, 1);
  added.file.smallest_key =
      Key(std::string_view("\0\xff", 2), kMaxSequenceNumber);
  added.file.largest_key =
      Key(std::string(100000, '\xff'), 0, ValueType::kDeletion);
  edit.added_files.push_back(added);
  // One entry: smallest and largest are the same, and the user key is empty.
  added.file.smallest_key = Key("", 5);
  added.file.largest_key = added.file.smallest_key;
  edit.added_files.push_back(added);
  ExpectRoundTrip(edit);
}

// The format is on disk, so changing it must be deliberate.
TEST(VersionEdit, EncodingIsStable) {
  VersionEdit edit;
  edit.last_sequence = 300;
  edit.next_file_number = 6;
  edit.deleted_files = {{.level = 0, .number = 3}};
  edit.added_files = {{.level = 1,
                       .file = {.number = 5,
                                .file_size = 128,
                                .smallest_key = Key("a", 2),
                                .largest_key = Key("b", 1)}}};
  std::string expected;
  expected += std::string_view("\x01\xAC\x02", 3);          // last sequence
  expected += std::string_view("\x02\x06", 2);              // next file number
  expected += std::string_view("\x03\x00\x03", 3);          // deleted file
  expected += std::string_view("\x04\x01\x05\x80\x01", 5);  // added file
  expected += std::string_view("\x09\x61\x01\x02\0\0\0\0\0\0", 10);
  expected += std::string_view("\x09\x62\x01\x01\0\0\0\0\0\0", 10);
  EXPECT_EQ(Encode(edit), expected);
}

TEST(VersionEdit, EncodeAppends) {
  std::string out = "prefix";
  FullEdit().EncodeTo(&out);
  EXPECT_EQ(out, "prefix" + Encode(FullEdit()));
}

TEST(VersionEdit, DecodeReplacesPreviousContents) {
  VersionEdit edit = FullEdit();
  ASSERT_TRUE(VersionEdit::DecodeFrom("", &edit).ok());
  EXPECT_EQ(edit, VersionEdit());
}

TEST(VersionEdit, TruncatedFieldIsCorruption) {
  std::vector<VersionEdit> edits(4);
  edits[0].last_sequence = 123456;
  edits[1].next_file_number = 123456;
  edits[2].deleted_files = {{.level = 1, .number = 300}};
  edits[3].added_files = {File(1, 300)};
  for (const VersionEdit& edit : edits) {
    const std::string bytes = Encode(edit);
    // Length 0 is left out: it is a valid, empty edit.
    for (size_t len = 1; len < bytes.size(); ++len) {
      SCOPED_TRACE(len);
      ExpectCorruption(std::string_view(bytes).substr(0, len));
    }
  }
}

TEST(VersionEdit, UnknownTagIsCorruption) {
  ExpectCorruption(std::string_view("\0", 1));
  ExpectCorruption("\x05");
  ExpectCorruption(Encode(FullEdit()) + "\x7f");
}

TEST(VersionEdit, RepeatedSingleFieldIsCorruption) {
  VersionEdit sequence;
  sequence.last_sequence = 1;
  ExpectCorruption(Encode(sequence) + Encode(sequence));
  VersionEdit next_file;
  next_file.next_file_number = 1;
  ExpectCorruption(Encode(next_file) + Encode(next_file));
}

TEST(VersionEdit, OutOfRangeSequenceIsCorruption) {
  std::string bytes = "\x01";
  PutVarint64(&bytes, kMaxSequenceNumber + 1);
  ExpectCorruption(bytes);
}

TEST(VersionEdit, OutOfRangeLevelIsCorruption) {
  std::string deleted = "\x03";
  PutVarint32(&deleted, kNumLevels);
  PutVarint64(&deleted, 1);
  ExpectCorruption(deleted);

  VersionEdit edit;
  edit.added_files = {File(0, 1)};
  std::string added = Encode(edit);
  added[1] = static_cast<char>(kNumLevels);
  ExpectCorruption(added);
}

TEST(VersionEdit, BadKeyRangeIsCorruption) {
  const auto encode_range = [](const std::string& smallest,
                               const std::string& largest) {
    VersionEdit edit;
    edit.added_files = {File(0, 1)};
    edit.added_files[0].file.smallest_key = smallest;
    edit.added_files[0].file.largest_key = largest;
    return Encode(edit);
  };
  const std::string good = Key("k", 5);
  std::string unknown_type = good;
  unknown_type[1] = 0x7f;
  ExpectCorruption(encode_range("short", good));
  ExpectCorruption(encode_range(good, "short"));
  ExpectCorruption(encode_range(unknown_type, good));
  ExpectCorruption(encode_range(good, unknown_type));
  ExpectCorruption(encode_range(Key("m", 1), Key("a", 1)));
  // Newer versions sort first, so sequence 5 comes before sequence 4.
  ExpectCorruption(encode_range(Key("k", 4), good));
}

// Any single damaged byte either fails cleanly or gives an edit that is itself
// valid, i.e. one that round-trips.
TEST(VersionEdit, DamagedBytesNeverGiveAnInvalidEdit) {
  const std::string good = Encode(FullEdit());
  for (size_t i = 0; i < good.size(); ++i) {
    for (int byte = 0; byte < 256; ++byte) {
      SCOPED_TRACE(testing::Message() << "byte " << i << " set to " << byte);
      std::string bytes = good;
      bytes[i] = static_cast<char>(byte);
      VersionEdit edit;
      const Status s = VersionEdit::DecodeFrom(bytes, &edit);
      if (s.ok()) {
        ExpectRoundTrip(edit);
      } else {
        EXPECT_TRUE(s.IsCorruption());
      }
    }
  }
}

}  // namespace
}  // namespace sediment
