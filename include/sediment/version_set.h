#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "sediment/internal_key.h"
#include "sediment/manifest.h"
#include "sediment/status.h"
#include "sediment/version_edit.h"

namespace sediment {

// The live tables of a database at each level, with the counters saved beside
// them. It is what replaying the manifest gives, and it logs every later change
// there before applying it. Single-threaded.
//
// Use: Recover() if the database exists, then StartManifest(), then any number
// of calls to LogAndApply().
class VersionSet {
 public:
  // The tables of one level, by file number.
  using Files = std::map<uint64_t, FileMetadata>;

  // Starts with no tables and both counters 0, as for a new database.
  explicit VersionSet(std::string dbname);

  // Load the tables and counters from the manifest that CURRENT names. Returns
  // Corruption or IOError as ReadCurrentFile and ReadManifest do, and
  // Corruption if an edit does not fit the edits before it; see LogAndApply.
  // On failure nothing is loaded.
  Status Recover();

  // Start a manifest numbered `number` with a snapshot of the current tables
  // and make it the current one. `number` must be higher than that of every
  // existing file. Once this returns OK, any other manifest may be deleted.
  Status StartManifest(uint64_t number);

  // Append `edit` to the manifest, sync it, then apply it. Files that it
  // replaces may be deleted once this returns OK. Requires StartManifest.
  //
  // Returns Corruption, without logging it, if the edit deletes a table that is
  // not at that level, adds one that is already live, lowers a counter, or adds
  // a table numbered at or past the next file number. If the append fails the
  // edit is not applied here, but may still be seen by a reopen.
  Status LogAndApply(const VersionEdit& edit);

  // `level` must be below kNumLevels.
  const Files& files(uint32_t level) const { return state_.levels.at(level); }
  // Whether the table numbered `number` is live at any level.
  bool IsLive(uint64_t number) const { return IsLive(state_, number); }
  // Highest sequence number in any table, 0 if there are none.
  SequenceNumber last_sequence() const { return state_.last_sequence; }
  // Whether Recover() dropped the end of the manifest as a torn edit. It may
  // instead have been a complete edit that was damaged later, so tables that
  // are not live may hold the only copy of their writes.
  bool manifest_tail_dropped() const { return manifest_tail_dropped_; }
  // Saved by the last edit, so files created since may have higher numbers.
  uint64_t next_file_number() const { return state_.next_file_number; }

 private:
  struct State {
    std::array<Files, kNumLevels> levels;
    SequenceNumber last_sequence = 0;
    uint64_t next_file_number = 0;
  };

  static bool IsLive(const State& state, uint64_t number);
  // On failure `*state` is left partly changed.
  static Status Apply(const VersionEdit& edit, State* state);

  std::string dbname_;
  State state_;
  bool manifest_tail_dropped_ = false;
  std::unique_ptr<ManifestWriter> manifest_;
};

}  // namespace sediment
