#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "sediment/file.h"
#include "sediment/status.h"
#include "sediment/version_edit.h"
#include "sediment/wal.h"

namespace sediment {

// A manifest is a log of VersionEdits, framed as in wal.h. Its first edit is a
// snapshot: every live table and both counters at the time it was created.
// Applying the later edits to that in order gives the current set of tables.
//
// A directory can hold several manifests. The file CURRENT holds the name of
// the one in use, followed by a newline. See DESIGN.md.

// Appends edits to a manifest. Single-threaded.
class ManifestWriter {
 public:
  // Create the manifest numbered `number`, holding `snapshot`, and then make it
  // the current one. `number` must be unused: an existing file is overwritten.
  // On failure `*manifest` is null and CURRENT names either the old manifest or
  // the complete new one, so neither may be deleted before a reopen.
  static Status Create(const std::string& dbname, uint64_t number,
                       const VersionEdit& snapshot,
                       std::unique_ptr<ManifestWriter>* manifest);

  // Append `edit` and sync it. Files that it deletes may be removed only once
  // this returns OK. After a failure the edit may or may not survive a reopen,
  // and every later call returns the same error.
  Status Append(const VersionEdit& edit);

 private:
  explicit ManifestWriter(std::unique_ptr<WritableFile> file);

  wal::Writer log_;
};

// Set `*number` to the number of the manifest that CURRENT names. Returns
// IOError if CURRENT is missing or cannot be read, and Corruption if it does
// not hold a manifest name. `*number` is set only on OK.
Status ReadCurrentFile(const std::string& dbname, uint64_t* number);

// Replace `*edits` with every edit in the manifest numbered `number`, oldest
// first. A final edit that looks torn (see wal::Reader) is dropped, and
// `*tail_dropped` tells whether one was. Returns Corruption if there is any
// other damage or no intact first edit, and IOError if the file is missing or
// cannot be read. `*edits` and `*tail_dropped` are set only on OK.
Status ReadManifest(const std::string& dbname, uint64_t number,
                    std::vector<VersionEdit>* edits, bool* tail_dropped);

}  // namespace sediment
