# Sediment: Design Notes

Decisions are recorded here as they are made, with the alternatives that were rejected.

## Trade-offs

| Area | Chosen | Rejected | Why |
|------|--------|----------|-----|
| Byte views | `std::string_view` | A custom `Slice` class | See [Byte views](#byte-views) |
| Error reporting | `Status` return values, `[[nodiscard]]` | Exceptions | See [Error handling](#error-handling) |
| Memtable structure | Skiplist over an arena | Red-black tree, `std::map` | See [Memtable](#memtable) |
| Key versions | Internal key = user key + (sequence, type) tag | Overwrite in place | See [Key encoding](#key-encoding) |
| Directory lock | `flock(2)` on a `LOCK` file | `fcntl(F_SETLK)` record locks | See [Database directory](#database-directory) |
| Point reads | Newest source first, stopping at the first version found | Search every source and compare sequence numbers | See [Read path](#read-path) |
| Ordered scans | Heap merge over every source, filtered by sequence number | Linear search for the smallest source at each step | See [Range scans](#range-scans) |
| Iterator lifetime | Snapshot that shares ownership of the memtable and tables | Any write invalidates iterators | See [Range scans](#range-scans) |
| Memtable flush | In the write that fills the memtable | A background thread with an immutable memtable | See [Flush](#flush) |
| Version edit format | Tagged binary fields | Fixed layout, JSON or text | See [Version edits](#version-edits) |
| Unlisted tables after a damaged manifest end | Kept as `.orphan` files | Delete them as unfinished flushes | See [Manifest](#manifest) |
| Manifest | Log of edits in the WAL's framing, named by `CURRENT` | Rewrite the whole file list on every change | See [Manifest](#manifest) |

## Byte views

Keys and values are arbitrary bytes, passed around as `std::string_view`.

LevelDB and RocksDB use their own `Slice` because they predate C++17. The standard type gives the same non-owning (pointer, length) semantics, is binary-safe (the length is stored, so embedded `\0` bytes are fine), and works with `std::string`, comparison, hashing and the rest of the standard library without any code to write or maintain. A custom `Slice` would add a class and no capability we need.

Rules that follow from this:

- Never build a `string_view` from a `const char*` without an explicit length. That stops at the first `\0` and silently truncates binary data.
- A view does not own its bytes. Anything that holds a view past the call that produced it must be able to say who owns the underlying storage (memtable arena, cached block, caller's buffer). Types that outlive their inputs, such as `Status`, copy the bytes into a `std::string`.

## Error handling

Every fallible operation returns a `Status`: a code (`OK`, `NotFound`, `Corruption`, `IOError`, `InvalidArgument`) plus an optional message. No exceptions cross the public API.

- `Status` is `[[nodiscard]]`, so ignoring a returned error is a compile error under `-Werror`. For a storage engine, a dropped error is silent data loss.
- The message is stored as a `std::string`, so a `Status` can safely outlive the buffers it was built from.
- The success path is cheap: an OK `Status` holds an empty message.

What each code means:

| Code | Meaning | Example | Expected? |
|------|---------|---------|-----------|
| `OK` | The operation succeeded. | `Put` accepted and logged. | Yes |
| `NotFound` | The key does not exist, or a tombstone hides it. | `Get` on a deleted key. | Yes, a normal lookup result |
| `Corruption` | Stored bytes failed an integrity check. | Bad block CRC, bad magic number, truncated record. | No, but possible after a crash or disk fault |
| `IOError` | The operating system refused an operation; the data may be fine. | `open`, `write` or `fsync` failed; disk full. | No |
| `InvalidArgument` | The caller passed something the API forbids. | A key or value too long to store, or an append to a closed file. | No, it is a caller bug |

Rules for choosing a code:

- `NotFound` is not an error of the engine. Callers branch on it, so never return it for anything but a missing key. A missing file is `IOError`; otherwise a lost table could pass for an absent key.
- `Corruption` and `IOError` are different failures. If the read succeeded and the bytes are wrong, it is `Corruption`; if the read itself failed, it is `IOError`. A reader must never hand back garbage in place of either.
- A torn tail in the write-ahead log is not `Corruption`. Recovery stops at the first bad record and treats the rest as never acknowledged. Damage anywhere else in the log is `Corruption`, because skipping it would silently drop acknowledged writes.

## Key encoding

The engine never overwrites or removes an entry in memory or in an SSTable. Every write is a new version identified by an internal key:

```
internal key = user_key bytes | fixed64 LE ( sequence << 8 | type )
```

- `sequence` is a 56-bit number assigned to each write, increasing. `type` is `kValue` (1) or `kDeletion` (0). The numeric values are part of the on-disk format.
- Ordering: user key ascending (bytewise), then sequence **descending**, so the newest version of a key comes first. A lookup seeks to `(key, read_sequence)` and the first entry at or after it is the newest version visible to that reader.
- The comparator never reads outside its arguments. Keys reach it from SSTable blocks and from callers, so a corrupt file or a bare user key passed by mistake can hand it fewer than 8 bytes. That input compares as a user key with tag 0 (sequence 0, `kDeletion`) instead of being read out of bounds. This keeps the ordering consistent, and a short key sorts after every real version of the same bytes. A comparator cannot return an error, so reporting the malformed key is left to `ParseInternalKey`.
- A delete is a `kDeletion` entry (a tombstone), not a removal. It must outlive the values it hides, because older versions may still sit in lower levels. Dropping tombstones is a compaction decision.
- Sequence numbers are what make snapshots possible later: a reader pins a sequence and ignores anything newer.

Rejected: overwriting in place. It cannot represent deletes across files, and it makes the memtable's contents depend on write order in ways that break snapshots and recovery.

## Memtable

The memtable is the in-memory write buffer. Writes go to the WAL first, then into the memtable; when it reaches `memtable_bytes` it is flushed to an SSTable and replaced by an empty one (see [Flush](#flush)).

**Structure: skiplist over an arena.**

- A skiplist keeps entries sorted, which is exactly what the flush needs (SSTables are written in key order) and gives ordered iteration for free.
- Nodes and entry bytes live in an `Arena`: allocation is a pointer bump, memory is freed all at once when the memtable is dropped, and `MemoryUsage()` gives the flush trigger without walking the structure.
- Red-black trees and `std::map` were rejected: per-node `new`/`delete`, worse locality, and no path to lock-free concurrent reads. A skiplist with a single writer needs only release/acquire on the next-pointers to allow readers during writes; that is a later extension, and v0.1 is single-threaded.

**Entry layout** (one arena allocation per write; the skiplist stores a pointer to it):

```
varint32 internal_key_len | internal key | varint32 value_len | value
```

**API.**

- `Add(sequence, type, key, value)` inserts a new version. Adding the same `(key, sequence)` twice is a caller bug.
- `Get(key, sequence, &value)` returns one of three results: `kFound` (value copied out), `kDeleted` (a tombstone is the newest visible version), `kNotFound` (no visible version in this memtable).
- `kDeleted` and `kNotFound` must stay distinct. `kNotFound` means "ask the next, older source" (the SSTables, newest first); `kDeleted` means "stop, the key is gone". Collapsing them would resurrect deleted keys.
- `ApproximateMemoryUsage()` is the arena's total, including slack in partially filled blocks. It grows in 4 KB steps, which is fine for a flush threshold of megabytes.

**Size limits.** Key and value lengths are stored as varint32 in memtable entries, WAL entries and SSTable blocks, so each must be under 4 GiB, and a memtable key must leave room for the 8-byte tag. `MemTable::Add`, `EncodeLogEntry` and `BlockBuilder::Add` cannot report an error, so they only `assert` this. In a release build, a longer key or value would have its length silently cut to 32 bits. `DB::Put` and `DB::Delete` therefore reject such input with `InvalidArgument` before it reaches them, as `wal::Writer::AddRecord` does for records over 4 GiB.

## Files and durability

`WritableFile`, `SequentialFile` and `RandomAccessFile` (`sediment/file.h`) are thin wrappers over POSIX file descriptors. Every call returns a `Status`; `IOError` messages carry the path and `strerror`.

**Appends are unbuffered.** `WritableFile::Append` goes straight to `write(2)`, retrying on `EINTR` and short writes. Every `read(2)`, `write(2)` and `pread(2)` call asks for at most 1 GiB, because macOS rejects a single call of more than `INT_MAX` bytes with `EINVAL`; larger transfers take several calls. Data is then in the operating system's page cache, which survives a process crash (`kill -9`) but not power loss. Only `Sync()` makes it durable.

**The macOS `fsync` caveat.** On macOS, `fsync(2)` only hands data to the drive; the drive may keep it in a volatile write cache and lose it on power failure, so `fsync` does not meet the durability promise `sync_writes` makes. `Sync()` therefore calls `fcntl(fd, F_FULLFSYNC)`, which also flushes the drive's cache. It is slower, and some file systems and devices reject it, so `Sync()` falls back to `fsync` when `F_FULLFSYNC` fails. The exceptions are `EIO`, `ENOSPC` and `EDQUOT`, which mean the data did not reach storage; those are returned as `IOError`, because a following `fsync` could succeed and report lost writes as durable. `EINTR` is retried.

The fallback uses a denylist of real failures rather than an allowlist of "unsupported" codes. A rejected `F_FULLFSYNC` does not always report the same code (`/dev/null` gives `ENODEV`, not `ENOTSUP`), and an unrecognised code on an allowlist would make `Sync()` fail on a file system where `fsync` works. LevelDB and SQLite fall back on any failure; the denylist keeps that tolerance but stops masking errors that mean lost data. On Linux, `fsync(2)` already waits for the device to report the data durable, so it is used directly.

**Directory entries.** `Sync()` makes a file's contents durable but not its name: the entry in the parent directory is separate metadata, and a crash can lose it, leaving a synced file that no longer exists. `SyncDir(path)` opens the directory and syncs it with the same `F_FULLFSYNC`/`fsync` logic as files. Anything that creates or renames a file and then relies on it surviving a crash must call it. `WriteMemTableToTable` does so after closing the new table, `DB::Open` after creating the database directory and its WAL (see [Database directory](#database-directory)), and a flush after starting a new WAL and after renaming its table into place (see [Flush](#flush)). `ManifestWriter::Create` does so after creating a manifest and again after renaming `CURRENT` into place (see [Manifest](#manifest)).

## Write-ahead log

`wal::Writer` (`sediment/wal.h`) appends records to a log file. Each record is one frame:

```
[masked crc32c: 4][length: 4][type: 1][payload: length]
```

Fixed-width fields are little-endian. The CRC (masked, as in LevelDB) covers the type byte and payload. `type` is always `kFull` (1) today; 0 is reserved so a zero-filled tail from a torn write never parses as a valid record.

**Length-prefixed, not block-fragmented.** LevelDB splits records across 32 KB blocks so a reader can resynchronise at the next block boundary after corruption. Sediment skips that: a record is a single frame of any size, which keeps the writer and reader simple. The cost is that after a bad frame the reader cannot find the next one, so recovery stops at the first damaged record. That is acceptable for a torn write, which can only damage the tail; damage further back is reported as `Corruption` instead of being skipped. The `type` byte leaves room to add fragment types later without changing the header.

**Durability.** `AddRecord(payload, sync)` writes the whole frame with a single unbuffered append (see below), then calls `Sync()` only if `sync` is true. After any failed append the log may end in a partial frame, so the writer returns the same error for all later appends rather than writing valid frames behind garbage. `Sync()` returns that error too, so a caller can't sync a damaged log and treat it as durable. A failed sync is sticky in the same way: after an `fsync` error the kernel may have dropped the unsynced pages, and a retried `fsync` can then succeed without them.

**One write per record.** The writer used to append the header and the payload separately, which cost two `write(2)` calls per record. Without a sync, those system calls are most of an append's cost: copying the payload is cheap next to a trip into the kernel. `AddRecord` now copies the header and payload into a buffer it keeps between calls, and appends that once. Measured with 1M unsynced `AddRecord` calls in an optimised build on an Apple M5 Mac (APFS), as the median of 7 runs, in 3 rounds alternating between the two versions:

| Payload | Two writes | One write | Change |
|---------|------------|-----------|--------|
| 30 B | 2637–2668 ms | 1337–1356 ms | about 2× faster |
| 100 B | 2921–3015 ms | 1540–1560 ms | about 1.9× faster |
| 1000 B | 4732–5263 ms | 3264–3387 ms | about 30% faster |

The gain shrinks as records grow, because the copy grows with the payload while the system call saved stays the same. Synced appends gain little: their time goes on `F_FULLFSYNC`, which this does not change. One side effect is that a `kill -9` now almost never tears a record, so the kill test splits each record into two writes itself (see [Recovery](#recovery)).

**Reading and torn writes.** `wal::Reader` returns records in order and stops at the first frame that is damaged: a short header, a short payload, a reserved or unknown type byte (a zero-filled tail lands here), or a CRC mismatch. It never returns a damaged record. After stopping it reads the rest of the file, for two reasons: to tell a torn tail from corruption, which depends on whether only zeros follow the damaged frame (see below), and so `dropped_bytes()` reports exactly how much was discarded. `stop_reason()` says why it stopped. Taking the count from the file size instead would save reading only on logs that then fail with `Corruption` anyway. A torn tail after a crash usually ends inside the damaged frame, leaving nothing more to read, and a zero-filled tail has to be read to check that it is all zeros.

**Torn tail or corruption.** A torn tail is the expected result of a crash, so it is not an error: `status()` stays OK. But a bit flip or bad sector in the middle of the log also produces a bad frame, and treating that as a torn tail would silently drop every acknowledged write after it. The reader therefore accepts damage as a torn tail only if it has the shape an interrupted final append leaves:

- the file ends partway through a frame (short header or short payload), or
- the last frame fails its checksum and only zeros, or nothing, follow it, or
- the header and everything after it are zeros (a zero-filled tail).

Anything else, such as a bad frame with more data after it or a non-zero header with an unknown type, sets `status()` to `Corruption`; a failing `read(2)` sets `IOError`. One case slips through: a flipped length field that makes a frame run past the end of the file looks exactly like a short payload, so it is still treated as a torn tail.

The rule assumes only the final append can be torn. That holds for a process crash, and for power loss once every write is synced. With unsynced writes, power loss can damage more than the last frame, and the log then fails to open with `Corruption` instead of losing those writes quietly. A recovery-mode option (as in RocksDB's `wal_recovery_mode`) could relax this later if it proves too strict. Payloads are read in 64 KB chunks, so a corrupted length field on a small file ends in a short read instead of a multi-gigabyte allocation.

## Recovery

A WAL record holds one write:

```
[sequence: fixed64][type: 1][key_len: varint32][key][value_len: varint32][value]
```

`RecoverFromLog` (`sediment/recovery.h`) replays the log into a memtable in order and returns `RecoveryStats`: entries applied, the highest sequence seen (where the next write continues from), and the bytes dropped at a damaged tail with the reason. A torn tail is expected after a crash and is not an error; damage that is not a torn tail is `Corruption` (see above). An intact frame (CRC verified) whose entry will not decode is `Corruption`, because a torn write cannot produce a valid CRC over bad contents.

**Kill test.** To run it (100 iterations here):

```bash
cmake -S . -B build && cmake --build build
tools/kill_recover.sh build/crash_demo 100
tools/kill_recover.sh build/crash_demo 100 nosync
```

`tools/kill_recover.sh` runs `crash_demo write`, which appends synced puts and prints `ack <n>` once each is durable. The script sends `kill -9` after a random 20-220 ms, then `crash_demo verify` replays the log and checks that every acknowledged write was recovered with the right value. Recovering one more write than was acknowledged is fine: the process can die after the sync but before the print. `kill -9` only proves the log survives a process crash, since the page cache outlives the process; surviving power loss needs the fault-injecting file layer.

The writer makes one `write(2)` per record, which a `kill -9` almost never interrupts, so the default `sync` mode practically never produces a torn tail (none in 100 iterations in one run). `nosync` mode keeps the writer out of `fsync` and has `crash_demo` split each record into two writes, so kills often land between them and leave a torn frame (29 in 100 in one run). The run then also fails unless at least one iteration recovered past a torn tail, which shows the torn-tail path was exercised.

## SSTable blocks

A data block holds sorted entries with shared-prefix compression, in the LevelDB layout. Each entry is `[shared][non_shared][value_length]` as varint32s, then the key suffix and the value. Every 16th entry (the restart interval) stores its key in full and its offset goes into the restart array, so a reader can binary search the restarts and then scan at most 16 entries.

The block ends with the restart offsets (fixed32 each), the restart count (fixed32) and a masked CRC32C over everything before it. `BlockBuilder` compares nothing: the caller adds keys in comparator order, and prefix sharing is bytewise.

**Reading.** `BlockReader` is a non-owning view over a finished block; the bytes must outlive it and its iterators. Opening it verifies the CRC and that the restart count fits in the block, so a flipped byte or truncation gives `Corruption` and iterators are never valid. `Seek` binary-searches the restart points (each holds a full key, so it can be compared directly) for the last one below the target, then scans forward at most one restart interval. `SeekToFirst` and `Next` decode entries in order, rebuilding each key from the previous one's shared prefix. An entry whose lengths run past the block ends iteration with `Corruption` instead of reading out of bounds. The comparator is a function pointer defaulting to bytewise, and it must order keys the way the block's writer did.

## SSTable files

A table file is the data blocks back to back, then one index block, then a fixed 28-byte footer:

```
[data block 0] ... [data block N-1] [index block] [footer]
```

Every block is a `BlockBuilder` block, so each carries its own CRC and there is no separate per-block trailer. `TableBuilder` appends entries to the current data block and finishes it once it reaches `block_size` (4 KB by default). The block is then written and its position recorded as a handle (`offset`, `size`, where `size` includes the block's CRC).

The index block has one entry per data block: the key is the block's last key, the value is the handle as two varint64s. A reader can binary search the index for the first block whose last key is >= the target, and read only that block. LevelDB shortens these keys to the shortest separator between neighbouring blocks to save space; Sediment stores the exact last key, which is simpler and costs little at 4 KB blocks.

The footer holds the index handle (two fixed64s), a format version (fixed32) and a magic number (fixed64, which spells `sediment` in the file). A reader seeks to `file_size - 28`, so it needs nothing else to find the index. A wrong length, magic number or version is `Corruption`.

`TableBuilder` records the smallest and largest key and the entry count, which the manifest records for each table. Keys must arrive in strictly increasing order. The builder does not sync or close the file; `WriteMemTableToTable` does that after `Finish()` and then syncs the table's directory, so a memtable flush can treat a successful return as durable. Table keys are encoded internal keys, so tombstones and older versions are written as they are; hiding them is the job of the read path and compaction.

**Reading a table.** `Table::Open` reads the footer from the last 28 bytes, then the whole index block into memory; a bad footer or an index block that fails its CRC fails the open. `Table::Seek` binary searches the index for the first block whose last key is >= the target, reads only that block, and checks its CRC through `BlockReader` before searching it. It returns the first entry >= the target, which is always in that block. Handles are bounds-checked against the data area, so a corrupt offset or a truncated file gives `Corruption` instead of a stray read. `Table::Seek` is a thin wrapper over the table iterator below.

**Iterating a table.** `Table::Iterator` is a two-level iterator: a `BlockReader` iterator over the in-memory index picks each data block in turn, and a second one walks the entries inside it. `Seek(target)` seeks the index to the first block whose last key is >= the target and then seeks inside that block; `SeekToFirst` starts at the first block; `Next` moves to the next block whenever the current one runs out. Only the current data block is held in memory, read and CRC-checked as the iterator enters it, so a full scan reads the file once, in order. The block contents, its reader and its iterator live together on the heap, because the block iterator points at the reader and the reader views the contents; that keeps `Table::Iterator` safely movable. A damaged block, a bad handle or a failed read stops iteration with `Corruption` or `IOError`. The error is sticky, matching `BlockReader::Iterator`, so a scan cannot skip a damaged block and silently return a partial result as if it were complete.

**Lookups.** Two `Get`s are built on `Seek`:

- `Get(key, &value)` matches a key exactly in comparator order. It suits bytewise tables, and the block and table tests use it.
- `Get(user_key, sequence, &value, &result)` is the read path's lookup on a table of internal keys. It seeks to `(user_key, sequence, kValue)`, the same probe `MemTable::Get` uses, which sorts before every version of the key visible at `sequence`. The first entry at or after it then decides the result: a different user key is `kNotFound` (ask the next, older table), a tombstone is `kDeleted` (stop), and anything else is `kFound` with its value. Real failures come back as a non-OK `Status`, so `Corruption` and `IOError` stay separate from the three normal outcomes. Because the result mirrors `MemTable::GetResult`, the read path can treat the memtables and every table in the same way, newest first.

## Database directory

A database is one directory. `DB::Open(options, path, &db)` creates it if it is missing (but not its parents), locks it, loads the set of live tables from the [manifest](#manifest), replays its existing WALs and starts a new manifest and WAL:

```
db/
├── CURRENT            # names the manifest in use
├── LOCK               # held for as long as a DB has the directory open
├── 000003.manifest    # which tables are live
├── 000005.wal         # older write-ahead log, deleted once 000008.sst is recorded
├── 000006.sst         # table
├── 000007.wal         # current write-ahead log
└── 000008.tmp         # table being flushed, renamed to 000008.sst once complete
```

**File names.** Logs, tables, manifests and temporary files are named by a number, zero-padded to six digits, and an extension for the type (`sediment/filename.h`). Numbers past 999999 simply get more digits, so a plain listing sorts in creation order only up to there; code compares parsed numbers, not names. They share one counter, so no two logs, tables or manifests have the same number. A temporary file takes the number of the table or manifest it is written for. `DB::Open` starts from whichever is higher: the next number saved in the manifest, or one past the highest number in the directory, since a file may have been created after the last edit. A new file therefore never truncates an existing file, which `NewWritableFile` would otherwise do. Files it does not recognise are left alone. An open and a flush each take two numbers, and fail with `Corruption` rather than let the counter wrap to 0.

**Locking.** `DB::Open` takes an exclusive, non-blocking `flock(2)` on `LOCK` and holds it until the `DB` is destroyed; a second `DB::Open` on the same directory fails with `IOError` and creates nothing. The lock lives on the open file description, so it conflicts with every other open of the file, whether from another process or from the same one, and the kernel drops it when the process dies, so a crash never leaves a stale lock behind. LevelDB uses `fcntl(F_SETLK)` record locks instead. Those belong to the process, so a second open in the same process succeeds, and closing any descriptor for the file releases them. LevelDB keeps a table of the files it has locked to cover the first gap. With `flock` neither problem arises and no table is needed. The cost is that `flock` is unreliable on some network file systems, which Sediment does not support. The descriptor is opened with `O_CLOEXEC` so a program started by `exec` does not inherit the lock; a child created by `fork` alone shares it until the child closes it.

**Directory syncs.** Creating a file or directory adds an entry to its parent, and that entry is only durable once the parent is synced (see [Files and durability](#files-and-durability)). `DB::Open` syncs the parent after creating the database directory, and the database directory after creating the WAL, before any write could be acknowledged. It syncs the parent on every open, not only when it has just created the directory: an earlier open may have created it and then failed or crashed before the sync, and a retry that skipped it would leave the whole directory at risk. That costs one extra sync per open. Without the second sync, a crash could lose the log's name even after its records had been synced.

**Replay on open.** `DB::Open` replays every WAL in the directory into a fresh memtable, in file-number order, before it creates any file. Logs are numbered in creation order and each holds a run of sequence numbers higher than every earlier log's, so replaying them in order rebuilds the memtable exactly, and the next write continues one past the highest sequence number in the manifest or any log. Entries that a table already holds are skipped (see [Read path](#read-path)). A torn tail on any log is dropped, as in [Recovery](#recovery); any other damage fails the open with `Corruption` rather than silently losing the writes after it, and no new log is created. A log with entries in the memtable is kept: until the memtable is flushed to a table it is their only durable copy, so each reopen replays it again. Any other log is obsolete and is deleted (see step 6 below).

**Tables on open.** `DB::Open` works in this order:

1. Read `CURRENT` and replay the manifest it names, giving the live tables at each level and the last sequence number in any of them.
2. Open every live table. A missing table is `Corruption`.
3. Replay the logs, skipping entries at or below that sequence number.
4. Delete every `.tmp` file and every `.sst` that is not live. If the end of the manifest was dropped, rename those tables to `.orphan` instead (see [Manifest](#manifest)).
5. Start a new manifest whose snapshot holds the same tables, and make it current. Then delete the older manifests.
6. Delete every obsolete log: one that is empty, or whose entries were all skipped in step 3.
7. Create the new log.

Nothing is created or deleted until the first three steps have succeeded, so a failed recovery leaves the directory as it was. A table that is not live comes from a flush that crashed before its edit was recorded, so its writes are still in the logs (see [Flush](#flush)). Such files are deleted before the new manifest is written because they may be what filled the disk: a flush that ran out of space leaves a partial table, and if the manifest had to be written first, every later open could fail for lack of space.

Obsolete logs have to wait until the new manifest is durable. A process can crash after writing the edit that makes a log obsolete but before syncing it; the next open still reads that edit, from the page cache. If the log were deleted straight away, a power loss could then undo the edit but not the deletion, and the writes would be in no live table and no log. The snapshot in step 5 is synced and lists the table, which closes that gap. A log with a damaged tail is kept even if nothing in it was replayed, since what the tail held may not be in any table; the next flush deletes it. Without this step, every open that writes nothing would leave an empty log behind, and each later open would read them all.

The last sequence number matters because a flush deletes the logs it replaces, so the newest one may survive only in a table. Starting again from the logs alone would reuse sequence numbers, giving a new write the same internal key as an older one. The snapshot in step 5 must record the last sequence number in a table, not the last one replayed: the replayed writes are only in the logs, and the next open would skip them.

Opening a table reads its footer and index but not its data blocks, so the cost of an open grows with the number of tables rather than the size of the database. A damaged data block is reported by the first read that needs it, not by the open.

**No `CURRENT`.** The first open creates `CURRENT` before the first log, so a crash cannot leave a log or table without it. A directory with neither is a new database, or one whose first open crashed. Logs or tables without `CURRENT` are `Corruption`: nothing says which tables are live, and treating the directory as a new database, as LevelDB does with `create_if_missing`, would delete them all. Directories written before the manifest existed fail to open for the same reason.

**Write path.** `Put` and `Delete` are one `Write(type, key, value)`: check the key and value sizes, take the next sequence number, append the entry to the WAL, then add it to the memtable. The log comes first so the memtable never holds a write the log could lose. If the append or its sync fails, the memtable is left alone, the sequence number is not used, and every later write fails with the same error (see [Write-ahead log](#write-ahead-log)). The `DB` keeps that error itself, so a flush cannot start a fresh log behind a damaged one. The entry may still have reached the log, though, so a write that returned an error can reappear after a reopen: an error means the outcome is unknown, not that the write did not happen.

## Flush

Before a write is logged, `DB::Write` checks the memtable. If it holds at least `Options::memtable_bytes` (4 MiB by default) of arena memory and at least one entry, it is flushed first:

1. Start a new WAL and sync the directory, so its name is durable before any write to it is acknowledged. Close the old WAL.
2. Write the memtable to a level-0 table under a temporary name (`000046.tmp`), sync it, rename it to `000046.sst` and sync the directory.
3. Append an edit to the [manifest](#manifest) that adds the table and saves the last sequence number, and sync it.
4. Replace the memtable with an empty one.
5. Delete every older WAL, including any replayed by `DB::Open`: the table now holds all of their writes.

The order is what makes a crash safe at any point. A WAL is deleted only after the table holding its writes and the edit that makes it live are durable, so the writes are never without a copy that a reopen will use. A crash before the rename leaves a `.tmp` file, which `DB::Open` deletes because its writes are still in the logs; a `.sst` file is therefore always complete. A crash after the rename but before the edit is durable leaves a table that is not live, which is deleted for the same reason, or kept as an orphan if the edit was torn (see [Manifest](#manifest)). A crash after the edit but before every deletion is durable leaves a WAL whose writes are also in a table. The next open skips those writes when it replays the log, then deletes it.

**Why the temporary name.** Writing under another name and renaming once synced means that a partial table is only ever a `.tmp` file. It dates from before the manifest, when nothing else told a table cut short by a crash from one damaged later. The manifest makes it unnecessary, since a table it does not list is deleted whether or not it is complete, but keeping it costs only one directory sync per flush.

**In the write, not in the background.** The flush runs inside the write that finds the memtable full, so that write waits for a full table to be written and synced. No other write can reach the memtable meanwhile, so it needs no separate immutable memtable. LevelDB instead hands the full memtable to a background thread as an immutable memtable and carries on with a fresh one, which needs locking between the writer, the flush and readers. That fits the concurrency work planned after v1; until then, the simpler design keeps a flush and the writes around it in a fixed order.

**Failures.** If any step fails, the flush stops and the error becomes sticky: every later write returns it. If the table was not written or its edit was not recorded, the memtable and the older WALs are kept, so `Get` still sees every acknowledged write and a reopen recovers them. A failed append may still have reached the manifest; the reopen then finds the table live and skips the log entries it holds. If only deleting an old WAL failed, the writes are already in the durable table, where `Get` finds them; a reopen skips them in whatever logs remain and deletes those logs, as after a crash. A `.tmp` file left behind is deleted by the next open. Like a failed log write, a failed flush leaves the `DB` read-only until it is reopened.

**Durability contract.** With `Options::sync_writes` off, a write is in the operating system's page cache when `Put` or `Delete` returns. It survives the process crashing (`kill -9`, a failed assertion) but may be lost if the machine loses power or the kernel crashes. The kernel may also write unsynced pages back out of order, so after power loss the log can hold a hole followed by intact records; replay reports that as `Corruption` rather than guess which writes survived. With `sync_writes` on, the log is synced (`F_FULLFSYNC` on macOS) before the call returns, so an acknowledged write also survives power loss. The cost is one sync per write. The new log's directory entry is synced before any write to it is accepted, by `DB::Open` or by the flush that started it, so the contract does not depend on a later directory sync.

## Read path

`DB::Get` looks for a key in the memtable, then in the level-0 tables from newest to oldest, always at the latest sequence number. It stops at the first version it finds: a value is returned, and a tombstone gives `NotFound` without looking further, because anything older is what the delete was meant to hide. There is no immutable memtable to search, since a flush finishes inside the write that starts it (see [Flush](#flush)).

**Why the first version is the newest.** Level-0 tables can overlap in keys, so only their age says which version wins. Each flush writes the whole memtable, so every table holds only sequence numbers above those in the tables before it, and the memtable only ones above every table. File numbers increase with each flush, so sorting tables by number sorts them by age. The alternative, searching every source and keeping the highest sequence number, needs no such rule but would make every read as slow as a miss.

**Keeping that true after a crash.** A flush deletes its logs after the table is durable, but a power loss can undo a deletion, and with `sync_writes` off the restored log may also have lost its unsynced tail. The log could then hold an old version of a key whose newer version is in the table. Replaying it would put the old version in the memtable, where it would be found first, and the next flush would write it to a newer table for good. `DB::Open` therefore skips every log entry at or below the last sequence number saved in the manifest. Nothing is lost, since a table holds every write up to its own highest sequence number that an earlier table does not.

**Errors.** If a table cannot be read, `Get` returns the `Corruption` or `IOError` rather than carry on to older tables. An older table might have a version of the key, but returning it could silently bring back a value that was overwritten or deleted.

**Cost.** `DB` keeps every table open with its index block in memory, so each table searched costs one block read. A key that is missing, or only in the oldest table, costs one read per table. Bloom filters will skip most of those reads and compaction will bound the number of tables. Until compaction exists, open tables also count against the process's file descriptor limit (256 by default on macOS). Reaching it makes a flush, or the next open, fail with `IOError`; no acknowledged write is lost, and raising the limit (`ulimit -n`) and reopening recovers.

## Range scans

`DB::NewIterator` returns an ordered iterator over the live keys. It is built in layers, each with one job:

1. **Sources.** `MemTable::Iterator` and `Table::Iterator` each yield their own entries in internal key order. Both implement the abstract `Iterator` interface (`iterator.h`), and so do the two layers above.
2. **`MergingIterator`** merges the sources into one sequence in internal key order. It drops nothing and knows nothing about versions, so compaction can reuse it.
3. **`DBIterator`** turns internal entries into user keys. Versions of a key arrive newest first, so the first one visible decides: a value is returned, a tombstone hides the key, and every later entry for the same key is skipped.

**Heap, not linear search.** The merge keeps the sources in a binary heap by current key, so each step costs `O(log n)` comparisons for `n` sources. LevelDB scans all children at each step, which is simpler and fine when compaction keeps their number small. Here there is one source per level-0 table and no compaction yet, so there can be dozens.

**Snapshot.** An iterator records the latest sequence number when it is created and skips anything newer, so it shows the database as it was at that moment. Writes made during a scan can land in the memtable being iterated: a skiplist insert never moves or frees a node, so the iterator stays valid and the sequence check hides the new entry.

A flush is the harder case, because it replaces the memtable. The `DB` and its iterators therefore hold the memtable and tables through `std::shared_ptr`, and a replaced memtable is freed when the last iterator using it goes. The alternative, declaring that any write invalidates every iterator, needs no reference counts, but makes "scan and delete as you go" a use-after-free that shows up only when a write happens to trigger a flush. The cost is that a long-lived iterator keeps its memtable in memory. An iterator must still be destroyed before its `DB`.

**Seek.** `Seek(user_key)` seeks every source to `(user_key, snapshot sequence, kValue)`, the same probe the point lookups use, then moves on to the first live key.

**Errors.** If any source fails, the whole scan stops with its `Corruption` or `IOError`, and the error is sticky. Carrying on without the failed table could return values that it held a newer version or a tombstone for. As with every iterator here, the caller must check `status()` once `Valid()` turns false to tell the end from an error.

**Cost.** Positioning reads one data block from every table, and each open iterator holds one block per table in memory. Old versions and tombstones are read and skipped, so a scan costs in proportion to the entries stored rather than the entries returned, until compaction removes them.

**Testing.** `db_oracle_test.cpp` runs random puts, deletes, gets, seeks and scans against a `DB` and a `std::map` side by side, with reopens at random points and a snapshot iterator held across writes and flushes. It runs ten fixed seeds of 200,000 operations each, and any difference fails the test.

## Version edits

A `VersionEdit` (`sediment/version_edit.h`) describes one change to the set of live tables: the files added and deleted, the last sequence number and the next file number. The [manifest](#manifest) is a log of these edits, and replaying them rebuilds the file set.

An edit is encoded as a sequence of fields, each a varint32 tag followed by its contents:

| Tag | Field | Contents |
|-----|-------|----------|
| 1 | Last sequence | varint64 |
| 2 | Next file number | varint64 |
| 3 | Deleted file | varint32 level, varint64 number |
| 4 | Added file | varint32 level, varint64 number, varint64 file size, smallest key, largest key |

Keys are encoded internal keys, each preceded by its length as a varint32.

**Why tags.** Most edits set only some of the fields, and a flush and a compaction set different ones. Tags let an edit leave a field out, which is not the same as setting it to 0, and let a later version add a field without changing how existing manifests are read. A fixed layout would need a presence flag for each field anyway. JSON or text would be easier to read by eye but would need escaping, since keys are arbitrary bytes.

**Decoding is strict.** Every field is checked before the edit is accepted: an unknown tag, a repeated single-value field, a level outside 0 to 6, a sequence number above the 56-bit limit, a malformed internal key or a smallest key after the largest key is `Corruption`, and the caller's edit is left unchanged. A wrong file list can lose data or bring deleted keys back, so failing the open is better than guessing. Unknown tags are not skipped because an older version cannot tell whether the field it does not know matters.

**No checksum.** An edit cannot detect every damaged byte, nor being cut off exactly between two fields. The log record that holds it has a length and a CRC32C, which cover both.

**Order within an edit.** Deletions apply before additions, so one edit can move a file to another level by deleting it from the old level and adding it to the new one.

## Manifest

The manifest (`sediment/manifest.h`) records which tables are live. It is a log of version edits in the same framing as the write-ahead log, one edit per record, written and read with `wal::Writer` and `wal::Reader`. `DB::Open` starts a new one each time (see [Database directory](#database-directory)) and each flush appends an edit to it.

```
db/
├── CURRENT            # "000006.manifest\n"
└── 000006.manifest    # [snapshot edit] [edit] [edit] ...
```

The first edit is a snapshot: every live table and both counters at the time the manifest was created. Each later edit is one change, so a flush or a compaction costs one small synced append, however many tables there are. Rewriting the whole list each time would need no replay, but would cost more with every table added. Manifests take their numbers from the same counter as logs and tables.

**Why `CURRENT`.** A manifest cannot be appended to after a reopen: `wal::Writer` needs a fresh file, and a torn tail would sit in front of anything added after it. A new manifest is started instead, and `CURRENT` says which one is in use. Taking the highest-numbered manifest would not do, since a crash can leave a new one incomplete.

**Switching manifests.** `ManifestWriter::Create` makes a new manifest current in this order:

1. Write the snapshot to the new manifest and sync it.
2. Sync the directory, so the manifest's name is durable.
3. Write the manifest's name to a temporary file (`000006.tmp`) and sync it.
4. Rename the temporary file to `CURRENT`.
5. Sync the directory again, so the rename is durable.

A rename is atomic, so `CURRENT` always names either the old manifest or the new one, and whichever it names is complete. Without step 2, a crash could keep the rename but lose the manifest it refers to. Without step 5, it could bring the old `CURRENT` back after the old manifest, or tables only it lists, had been deleted. If a step fails, `CURRENT` may name either manifest, so neither may be deleted before a reopen.

**Every append is synced**, whatever `Options::sync_writes` says. An edit allows files to be deleted: the logs a flush replaces, or the tables a compaction merged. If the edit could be lost after that, the data would be lost with it. As with the write-ahead log, a failed append is sticky and leaves the outcome unknown until a reopen.

**Reading.** `ReadCurrentFile` accepts only a manifest name followed by a newline. `ReadManifest` returns every edit in order. A final edit torn by a crash is dropped, since its append never returned and nothing was deleted because of it. Other damage, or an intact record that does not decode, is `Corruption`. So is a manifest with no intact first edit: the snapshot is synced before `CURRENT` names the manifest, so a crash cannot lose it, and treating it as an empty database would discard every table.

**Version set.** `VersionSet` (`sediment/version_set.h`) is the manifest's contents in memory: the live tables at each level and both counters. `Recover` builds it by applying every edit in order, `StartManifest` writes it out as a snapshot, and `LogAndApply` appends an edit and then applies it. An edit that contradicts the tables before it is `Corruption`: deleting a table that is not at that level, adding one that is already live, lowering a counter, or adding a table numbered at or past the next file number. `LogAndApply` checks this on a copy before it logs anything, because a contradictory edit in the manifest would make every later open fail.

**What it cannot detect.** Some later damage looks exactly like a torn tail (see [Write-ahead log](#write-ahead-log)), and would silently drop acknowledged edits: any damage to the last record, which fails its checksum with nothing after it, and a flipped length field that makes an earlier frame run past the end of the file. Those writes then disappear from the database, although the open succeeds. `CURRENT` has no checksum, so damage that turns one manifest number into another is noticed only if no manifest has that number.

**Orphans.** A dropped edit may therefore have been complete, with its logs already deleted, and the table it added is then the only copy of its writes. So if `ReadManifest` drops the end of the manifest, `DB::Open` keeps each table that is not live by renaming it, from `000008.sst` to `000008.orphan`. Leaving it under its own name would not be enough: the same open starts a new, undamaged manifest that does not list it, so the next open would delete it. Orphans are never read or deleted, and their numbers are not reused. An orphan is an ordinary table file, so its writes can be recovered by hand.

The cost is that a crash partway through an append also leaves an orphan, which holds nothing the logs do not. `DB::Open` cannot tell the two cases apart from the manifest alone, so removing it is left to the user. An orphan also keeps its disk space, so if a full disk is what tore the edit, some space may have to be freed by hand before the database opens. Damage that ends the manifest exactly between two edits leaves nothing to notice, and the tables of the missing edits are deleted.

## Resources

Background reading on key-value storage engines.

### Tutorials

- [mini-lsm](https://skyzh.github.io/mini-lsm/): a course that builds an LSM-tree KV store from scratch (memtable, SSTables, compaction, WAL, MVCC).
- [Let's Build a Simple Database](https://cstack.github.io/db_tutorial/): an on-disk B-tree, step by step.
- [Bitcask paper](https://riak.com/assets/bitcask-intro.pdf): an append-only log with an in-memory hash index.

### Papers

- [Bigtable](https://research.google/pubs/bigtable-a-distributed-storage-system-for-structured-data/): the memtable/SSTable design.
- [The Log-Structured Merge-Tree](https://www.cs.umb.edu/~poneil/lsmtree.pdf) (O'Neil et al., 1996).
- [WiscKey](https://www.usenix.org/system/files/conference/fast16/fast16-papers-lu.pdf): separating keys from values to reduce write amplification.

### Codebases and docs

- [LevelDB](https://github.com/google/leveldb): small, readable C++; see `doc/impl.md` and `doc/table_format.md`.
- [RocksDB wiki](https://github.com/facebook/rocksdb/wiki): compaction styles, the write path and tuning.
