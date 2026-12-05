# ADR-0108: Native DeleteRange(begin, end) with Fragmented Range Tombstones and CBMC Verification

- Status: Implemented
- Date: 2026-12-05

## Context

Deleting contiguous key ranges (e.g., tenant eviction, TTL partition drops, or
time-series window truncation) via point `Delete()` requires scanning every key
in `[begin, end)` and writing $O(N)$ point tombstones to WAL, MemTable, and
SSTables, inflating write amplification and degrading scans with tombstone
buildup. Modern LSM engines (RocksDB, Pebble) provide native $O(1)$
`DeleteRange(begin, end)` using range tombstones stored out-of-band from point
data blocks so workloads that do not use range deletions pay zero overhead.

## Decision

Implement native half-open **`DeleteRange(begin, end)`** across the full storage
stack while preserving LevelDB wire compatibility for existing databases and
zero overhead when range deletions are unused:

1. **Public API (`include/modern_leveldb/db.h`, `include/modern_leveldb/write_batch.h`)**:
   - Add `Status WriteBatch::DeleteRange(ByteView begin, ByteView end)` and
     `Status Database::DeleteRange(ByteView begin, ByteView end, const WriteOptions& options = {})`.
   - Half-open semantics `[begin, end)` under the database's `Comparator`; empty
     or inverted ranges (`begin >= end`) are valid no-ops.
2. **Binary Wire Tag & Fragmented Range Tombstone Index (`src/format/internal_key.h`,
   `src/format/write_batch.{h,cc}`, `src/format/range_tombstone.{h,cc}`)**:
   - Introduce `ValueKind::RangeDeletion = 7` (matching RocksDB's
     `kTypeRangeDeletion = 0x07`, keeping `0x02` invalid and `SeekValueKind = Value = 1`
     unchanged).
   - Encode `RangeDeletion` in `WriteBatch` as `0x07 || LengthPrefixed(begin) || LengthPrefixed(end)`.
   - Implement immutable `FragmentedRangeTombstoneList` via sweep-line
     fragmentation into sorted, pairwise-disjoint intervals with strictly
     descending per-fragment sequence lists, contiguous byte arena storage,
     $O(\log R)$ binary-search `MaxCoveringTombstoneSeq(user_key, snapshot)`,
     and snapshot/range-aware `ClipToRange(...)`.
3. **Zero-Overhead MemTable & SSTable Storage (`src/memory/memtable.{h,cc}`,
   `src/table/table_builder.{h,cc}`, `src/table/table.{h,cc}`, `src/engine/build_table.cc`)**:
   - Store MemTable range tombstones in a lazily populated mutex-guarded vector
     with cached immutable `FragmentedRangeTombstoneList` gated by a single
     `std::atomic<bool> has_range_deletions_` (zero extra bytes in `Arena` and
     zero locks when unused).
   - Emit SSTable range tombstones into an optional CRC32C-verified
     `"modern_leveldb.range_del"` metablock (sorting bytewise after all
     `"filter.*"` entries) with `FileMetadata` `[smallest, largest]` extended
     using sentinel `InternalKey(endpoint, MaxSequenceNumber, ValueKind::RangeDeletion)`
     so `InternalKey(cut, MaxSequenceNumber, RangeDeletion) < InternalKey(cut, seq, Value)`
     keeps split output files strictly non-overlapping under `InternalKeyComparator`.
   - Check `Table::RangeTombstoneSeq(key)` before Bloom filter early exit in
     `Table::Get` and `Table::MultiGet` so deleted ranges short-circuit cleanly
     even when no point entry exists in the table.
4. **Lazy Iterator Filtering & Compaction Space Reclamation
   (`src/engine/iterators.cc`, `src/engine/db_iterator.{h,cc}`,
   `src/engine/database_read.cc`, `src/engine/compaction.{h,cc}`,
   `src/diagnostics/dump_file.cc`)**:
   - Allow `LevelIterator` to advance cleanly across range-tombstone-only
     SSTables (`has_range_deletions() == true`) without raising `EmptyTable`
     corruption, and continue `SeekPrefix` past range-tombstone-only files.
   - Inject a lazy per-level-cached `RangeDeletionProbe` into `DbIterator`
     performing zero I/O in `NewIterator()`, filtering covered entries across
     forward, reverse, direction-reversal, bounded, and `prefix_same_as_start`
     scans without MANIFEST schema changes.
   - Collect input range tombstones in `RunParallelCompaction`, drop shadowed
     point keys `<= smallest_snapshot` in `VisibleHistory`, drop range
     tombstones at bottommost levels (`!HasDeeperOverlap`), and split surviving
     range tombstones seamlessly across output file boundaries and parallel
     subcompactions.
   - Support `delete_range` / `range_deletion` formatting in `DumpFile`.
5. **Bounded Symbolic Formal Verification (`formal/cbmc/range_tombstone_check.c`)**:
   - Add CBMC 5.95.1 SAT/SMT proof verifying sweep-line fragmentation invariants
     and exact functional equivalence of `MaxCoveringTombstoneSeq` against the
     brute-force specification oracle over all symbolic overlapping, nested,
     duplicate, and inverted tombstones, plus extend `write_batch_check.c` and
     `table_format_and_internal_key_check.c` for `ValueKind::RangeDeletion = 7`
     and the `MaxSequenceNumber` boundary sentinel ordering.

## Consequences

- Callers can delete arbitrarily large contiguous key ranges in $O(1)$ write
  time with full MVCC snapshot isolation, crash durability, and bottommost
  compaction space reclamation, while workloads without range deletions incur
  no extra memory allocation, I/O, or format changes.
