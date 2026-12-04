# ADR-0101: Approximate Range Sizes, DestroyDatabase, and RepairDatabase

- Status: Implemented
- Date: 2026-12-04

## Context

Three operational APIs from standard LevelDB remained absent from Modern
LevelDB's public surface:

1. **Range disk-usage estimation (`GetApproximateSizes`)**: Callers partitioning
   scans, planning sharding splits, or monitoring per-prefix disk footprints had
   no way to estimate on-disk SSTable bytes for key ranges without scanning data
   blocks.
2. **Safe database teardown (`DestroyDatabase`)**: Callers needed a locked,
   idempotent teardown API that removes recognized database files (never user
   files) and deletes the directory when empty while refusing (`ErrorCode::Busy`)
   to touch an open database.
3. **Offline metadata/table recovery (`RepairDatabase`)**: When `CURRENT` or
   `MANIFEST-*` is missing or damaged, or an SSTable suffers partial data-block
   or filter-block corruption, normal `Database::Open()` refuses to proceed by
   design; operators needed a best-effort repair routine that salvages surviving
   WAL batches and readable SSTable entries into a fresh `MANIFEST` and
   `CURRENT` while archiving damaged/replaced files under `lost/`.

## Decision

1. **Lock-free approximate range sizing (`GetApproximateSizes`)**:
   - Add `Table::ApproximateOffsetOf(const ByteView& key, const TableReadOptions& options)`
     (`src/table/table.{h,cc}`), returning the starting offset of the index block
     entry for `key` (or `blocks_end_` when `key` lies past the last data block,
     guaranteeing monotonic offsets bounded strictly below `file_size`).
   - Add `DatabaseEngine::GetApproximateSizes` (`src/engine/database_read.cc`),
     pinning the current `Version` lock-free via `SuperVersionGuard` and summing
     per-level file/offset differences across `[start, limit)` with
     `fill_cache = false` so estimation reads no data blocks and never re-caches
     evicted index blocks (cold `TableCache` opens still follow
     `Options::cache_index_and_filter_blocks`), clamping non-positive deltas to
     `0` and guarding against `uint64_t` overflow.
   - Expose `struct KeyRange` and `Database::GetApproximateSizes(std::span<const KeyRange>)`
     in `include/modern_leveldb/db.h`. Empty/inverted ranges (`start >= limit`)
     yield `0`.
2. **Exclusive-locked database destruction (`DestroyDatabase`)**:
   - Add `DestroyDatabaseEngine` (`src/engine/maintenance.{h,cc}`) and public
     `DestroyDatabase(Options, std::filesystem::path)`.
   - Returns OK idempotently when the directory (or its parent on Windows) does
     not exist; otherwise acquires the exclusive `LOCK` file first (returning
     `Busy` if open), lists the directory under the lock, removes only files
     recognized by `ParseNativeFileName`, unlinks `LOCK` while holding it on
     POSIX (and immediately after closing the handle on Windows), and removes
     `directory` only when no unrecognized entries remain.
3. **Best-effort offline recovery (`RepairDatabase`)**:
   - Add `RepairDatabaseEngine` (`src/engine/maintenance.{h,cc}`) and public
     `RepairDatabase(Options, std::filesystem::path)`.
   - Uses copied reads (`allow_mmap_reads = false`) to prevent mapped-page
     faults on truncated/corrupt files, acquires `LOCK`, and discovers all
     surviving `.log` and `.ldb` files.
   - Converts readable, 56-bit-bounded, monotonic batches from `.log` files into
     verified SSTables (respecting `memtable_size_threshold` and skipping
     physically damaged WAL chunks, malformed batches, and out-of-range or
     duplicate sequence numbers).
   - Scans every `.ldb` table with O(1) memory: intact tables are kept in place;
     tables with corrupted filter blocks (legacy, full, or prefix) fall back to
     filterless reads and rewrite fresh verified tables with rebuilt filters;
     partially damaged tables stream their readable prefix into fresh verified
     tables; unreadable or empty tables are queued for archival. Transient
     non-`Corruption` I/O errors fail repair and clean up newly created outputs
     without archiving healthy files.
   - Partitions salvaged tables by user-key overlap: disjoint intact tables stay
     untouched, while overlapping components (from L0/L1/L2 files, converted
     logs, or rewritten tables) are stream-merged via `NewMergingIterator` in
     strict `(user_key ASC, sequence DESC, kind DESC)` order (deduplicating
     identical `(user_key, sequence)` entries and splitting only on user-key
     boundaries at `max_file_size`) so all resulting tables are strictly
     disjoint and preserve exact overwrite/tombstone recency across `Get()`,
     `MultiGet()`, and `NewIterator()`.
   - Validates/creates `directory / "lost"` before modifying `CURRENT`, writes a
     fresh `MANIFEST` placing all disjoint tables at Level 1 with
     `log_number = manifest_number` (so a crash or post-install archival error
     can never replay old converted `.log` files), atomically installs `CURRENT`,
     drops open `TableCache` handles prior to cleanup/archival (for Windows
     rename safety), removes superseded intermediate outputs, and archives
     superseded `MANIFEST-*`, `.dbtmp`, converted `.log`, and replaced/damaged
     `.ldb` files into `directory / "lost"` with collision-safe unique names.

## Consequences

- `Database::GetApproximateSizes` provides lock-free, cache-friendly disk usage
  estimates across L0 and L1+ SSTables with zero overhead on point reads/writes.
- `DestroyDatabase` and `RepairDatabase` complete the operational lifecycle
  contract across POSIX, Windows, and injected `FileSystem` backends while
  preserving the 8-layer DAG.
