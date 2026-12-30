# sediment-kv

[![CI](https://github.com/c0drman0o0o/sediment-kv/actions/workflows/ci.yml/badge.svg)](https://github.com/c0drman0o0o/sediment-kv/actions/workflows/ci.yml)

A persistent, crash-safe key-value store written in C++20, built on a log-structured merge-tree (LSM-tree): write-ahead log, memtable and SSTables, with levelled compaction planned.

> **Status: work in progress.** The storage building blocks exist and are tested on their own: a memtable, a write-ahead log with crash recovery, and SSTables that a memtable can be flushed to, looked up in and scanned in order. `DB::Open` creates and locks a database directory, rebuilds the set of live tables from its manifest and replays its write-ahead logs; `Put` and `Delete` are logged before they are applied, and a full memtable is flushed to a level-0 SSTable and recorded in the manifest, after which the logs it replaces are deleted. `Get` searches the memtable and then the SSTables, newest first, and `NewIterator` scans both in key order as a snapshot. There is no compaction yet, so level-0 tables only accumulate.

## Components

| Component | Header | Purpose |
|-----------|--------|---------|
| `Status` | `status.h` | Error handling without exceptions |
| Encoding helpers | `coding.h` | Fixed-width and varint encoding |
| `Arena` | `arena.h` | Block-based allocator backing the memtable |
| `SkipList` | `skiplist.h` | Ordered in-memory structure, generic over a comparator |
| Internal keys | `internal_key.h` | User key, sequence number and type, ordered by user key ascending then sequence descending |
| `MemTable` | `memtable.h` | Write buffer; deletes are stored as tombstone entries |
| CRC32C | `crc32c.h` | Checksums for log records and SSTable blocks |
| File layer | `file.h` | POSIX file wrappers that return `Status`; `Sync` (with `F_FULLFSYNC` on macOS), `SyncDir`, directory listing and file locks |
| Write-ahead log | `wal.h` | CRC-checked log records; the reader drops a torn tail and reports damage elsewhere as corruption |
| Recovery | `recovery.h` | Replays a write-ahead log into a memtable, skipping writes already in a table |
| Blocks | `block_builder.h`, `block_reader.h` | Sorted key/value blocks with prefix compression, restart points and a CRC |
| SSTables | `table_builder.h`, `table_reader.h` | Table files of data blocks, an index block and a footer; a memtable flushes to one, and lookups find the newest visible version of a user key |
| Iterators | `iterator.h`, `merging_iterator.h`, `db_iterator.h` | Common iterator interface, a merge of several sorted sources, and the user-facing scan that hides old versions and tombstones |
| Version edits | `version_edit.h` | One change to the set of live tables, with a binary encoding |
| Manifest | `manifest.h` | Synced log of version edits, and the `CURRENT` file that names the one in use |
| Version set | `version_set.h` | The live tables at each level, rebuilt by replaying the manifest and updated by logging each edit first |
| File names | `filename.h` | Numbered `.wal`, `.sst`, `.manifest` and `.orphan` names in a database directory |
| Database | `db.h`, `options.h` | `DB::Open` creates, locks and syncs the database directory, recovers its tables from the manifest, replays its write-ahead logs and deletes stray files and obsolete logs; `Put`, `Delete`, `Get` and `NewIterator`, with an optional sync on every write |

## Requirements

- CMake 4.2 or newer
- A C++20 compiler (clang or gcc)
- Ninja (optional; any CMake generator works)
- Network access on the first configure, to fetch GoogleTest

## Build and test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

Warnings are errors (`-Wall -Wextra -Wpedantic -Werror`) for the project's own targets.

### Sanitisers

Set `SEDIMENT_SANITIZE` to build with sanitisers: `address`, `undefined`, `thread`, or a comma-separated combination. `thread` cannot be combined with `address`.

```bash
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=clang++ -DSEDIMENT_SANITIZE=address,undefined
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure
```

CI runs the same steps on clang and gcc, plus an ASan + UBSan job and a clang-format + clang-tidy job pinned to LLVM 23.1.3.

## Repository layout

| Path | Contents |
|------|----------|
| `include/sediment/` | Public headers |
| `src/` | Library implementation |
| `tests/` | GoogleTest unit tests |
| `tools/` | `crash_demo` and `kill_recover.sh`, a `kill -9` crash-recovery test for the write-ahead log (see [Recovery](DESIGN.md#recovery)) |
| `docs/` | Release retrospectives |
| `bench/`, `fuzz/` | Reserved for benchmarks and fuzz targets |

## Design

Design decisions and the alternatives that were rejected are recorded in [DESIGN.md](DESIGN.md), along with background reading on key-value storage engines. Lessons from each release are in the [v0.1](docs/retrospective-v0.1.md) and [v0.2](docs/retrospective-v0.2.md) retrospectives.
