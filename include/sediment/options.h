#pragma once

#include <cstddef>

namespace sediment {

// Settings for DB::Open. Each setting is added with the feature it controls,
// so that every field here has an effect.
struct Options {
  // If true, Put and Delete sync the write-ahead log before returning, so an
  // acknowledged write survives power loss. If false, an acknowledged write
  // survives a process crash but may be lost if the machine stops.
  bool sync_writes = false;

  // A write that finds the memtable holding at least this many bytes of
  // memory first flushes it to a new table and starts a new write-ahead log.
  // Larger values mean fewer, larger tables and a longer replay after a crash.
  size_t memtable_bytes = size_t{4} << 20U;
};

}  // namespace sediment
