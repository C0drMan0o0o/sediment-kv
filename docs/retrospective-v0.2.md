# v0.2 retrospective

v0.2 puts the engine on disk and makes it a database: CRC32C, the file layer, the write-ahead log and its recovery, SSTables, and a `DB` with `Put`, `Delete`, `Get`, flushes and ordered scans. There is no manifest or compaction yet, so level-0 tables only accumulate.

## What went well

- **Building bottom-up paid off again.** The log, blocks and tables were each tested alone before `DB` existed, so opening, writing, flushing, reading and scanning each fitted in one focused pull request.
- **One rule carries the read path.** Every table holds only writes newer than the tables before it, so `Get` can stop at the first version it finds. Writing that rule down also exposed the case that broke it: a log restored by a power loss could be replayed over newer versions in a table. Recovery now skips entries that a table already holds.
- **The oracle test covers the whole stack.** Ten seeds of 200,000 random operations match `std::map` across flushes, reopens and scans, with a snapshot held open throughout. Breaking the iterator code on purpose confirmed that the tests notice.
- **Performance changes came with numbers.** Writing each log record with one `write(2)` call roughly halved the time of small unsynced appends. The arena and memtable changes gained only a few per cent on memtable inserts, and the commits say so.

## What went badly

- **Durability bugs were merged, then found later.** The log reader treated damage in the middle of a log as a torn tail and silently dropped acknowledged writes after it. `Sync()` could hide a real storage error behind a fallback `fsync`, or report a damaged log as durable. A new table's directory entry was never synced. All of this passed its tests, because the tests checked what the code did, not what a caller is promised. Lesson: write down the failure cases before the code, and test those.
- **The memtable oracle test never happened.** v0.1 said to add one before the write path relied on the memtable. Instead, the table lookup test used the memtable as its oracle, so an unproven component was the standard for another. The database oracle test now covers it, but only since the end of this release.
- **clang-tidy still ran late.** Running it locally before every push was the other v0.1 action, yet five more pull requests needed follow-up commits for its findings. None has since the table iterator.
- **Randomised tests do not find every bug.** The scan code passed the oracle test under ASan with a use-after-free in it: seeking to a view of the iterator's own key read freed memory. Review caught it before the merge. The oracle always seeks to a fresh string, so it could never have hit this.
- **The lint job depended on one flaky host.** It took three pull requests to stop fighting `apt.llvm.org`: two rounds of retries, the second of which finally printed the error, and then a switch to pinned PyPI wheels. Lesson: make the failure visible before working around it.

## Known gaps

- **Power loss is argued, not tested.** The order of syncs is reasoned through in `DESIGN.md`, but no test drops unsynced data. The `kill -9` test drives the log directly rather than through `DB`, and does not run in CI.
- **Costs grow with the number of tables.** Opening a database reads every table in full, a missing key costs one block read per table, and every table keeps a file descriptor open. The manifest, Bloom filters and compaction address these in turn.
- **CI is slower.** The oracle test makes the ASan + UBSan job take about eight minutes, even with tests running in parallel.

## Carry forward

- For each on-disk change, list what a crash or a bad byte can do at every step, and turn that list into tests in the same pull request.
- Move the `kill -9` test onto `DB`, so that it covers flushes as well as the log.
- Keep running clang-tidy locally before every push.
- Next: version edits and the manifest, which replace the full table scan on open.
