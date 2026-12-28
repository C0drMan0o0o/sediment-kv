#include "sediment/version_set.h"

#include <algorithm>
#include <cassert>
#include <utility>
#include <vector>

namespace sediment {

VersionSet::VersionSet(std::string dbname) : dbname_(std::move(dbname)) {}

Status VersionSet::Recover() {
  uint64_t manifest_number = 0;
  Status s = ReadCurrentFile(dbname_, &manifest_number);
  std::vector<VersionEdit> edits;
  bool tail_dropped = false;
  if (s.ok()) {
    s = ReadManifest(dbname_, manifest_number, &edits, &tail_dropped);
  }
  State state;
  for (const VersionEdit& edit : edits) {
    if (s.ok()) {
      s = Apply(edit, &state);
    }
  }
  if (s.ok()) {
    state_ = std::move(state);
    manifest_tail_dropped_ = tail_dropped;
  }
  return s;
}

Status VersionSet::StartManifest(uint64_t number) {
  assert(number >= state_.next_file_number);
  state_.next_file_number = number + 1;
  VersionEdit snapshot;
  snapshot.last_sequence = state_.last_sequence;
  snapshot.next_file_number = state_.next_file_number;
  for (uint32_t level = 0; level < kNumLevels; ++level) {
    for (const auto& [file_number, file] : files(level)) {
      snapshot.added_files.push_back({.level = level, .file = file});
    }
  }
  return ManifestWriter::Create(dbname_, number, snapshot, &manifest_);
}

Status VersionSet::LogAndApply(const VersionEdit& edit) {
  assert(manifest_ != nullptr);
  // Apply to a copy first: an edit that does not fit must not be logged, since
  // every later Recover() would fail on it.
  State next = state_;
  Status s = Apply(edit, &next);
  if (s.ok()) {
    s = manifest_->Append(edit);
  }
  if (s.ok()) {
    state_ = std::move(next);
  }
  return s;
}

bool VersionSet::IsLive(const State& state, uint64_t number) {
  return std::ranges::any_of(state.levels, [number](const Files& files) {
    return files.contains(number);
  });
}

Status VersionSet::Apply(const VersionEdit& edit, State* state) {
  if (edit.last_sequence.has_value()) {
    if (*edit.last_sequence < state->last_sequence) {
      return Status::Corruption("version edit lowers the last sequence");
    }
    state->last_sequence = *edit.last_sequence;
  }
  if (edit.next_file_number.has_value()) {
    if (*edit.next_file_number < state->next_file_number) {
      return Status::Corruption("version edit lowers the next file number");
    }
    state->next_file_number = *edit.next_file_number;
  }
  // Deletions come first, so that an edit can move a table between levels.
  for (const DeletedFile& deleted : edit.deleted_files) {
    if (state->levels.at(deleted.level).erase(deleted.number) == 0) {
      return Status::Corruption(
          "version edit deletes a table that is not live");
    }
  }
  for (const AddedFile& added : edit.added_files) {
    if (added.file.number >= state->next_file_number) {
      return Status::Corruption("version edit adds a table numbered too high");
    }
    if (IsLive(*state, added.file.number)) {
      return Status::Corruption("version edit adds a table that is live");
    }
    state->levels.at(added.level).emplace(added.file.number, added.file);
  }
  return Status::OK();
}

}  // namespace sediment
