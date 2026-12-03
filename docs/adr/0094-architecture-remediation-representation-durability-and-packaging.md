# ADR-0094: Architecture Remediation Representation, Durability, and Packaging

- Status: Implemented
- Date: 2026-12-03

## Context

A whole-codebase audit recorded in
[architecture-remediation-roadmap.md](../development/architecture-remediation-roadmap.md)
verified structural, representation, durability, and packaging defects across the
eight-layer engine while preserving LevelDB persistent compatibility, legacy
`Options` aggregate layout, always-verified block checksums, and
[ADR-0091](0091-native-get-cost-model-parity.md) view-reference contracts.

This record captures the Phase 1 and Phase 2 contract changes that amend or
extend [ADR-0003](0003-layered-dependency-architecture.md),
[ADR-0004](0004-errors-ownership-and-runtime.md),
[ADR-0027](0027-version-set.md),
[ADR-0086](0086-persisted-full-table-filters.md),
[ADR-0087](0087-bounded-table-reader-reuse.md), and
[ADR-0088](0088-read-efficient-clock-block-cache.md).

## Decision

### 1. Automated layer DAG enforcement and structural hygiene

- Enforce the 8-layer include and upward-`friend` DAG in CI via
  `tools/check_layer_dag.py` (`tests/tools/check_layer_dag_test.py`).
- Remove `MemTable`'s upward friendship to `WriteBufferState` in favor of
  `MemTable::has_read_pins()`.
- Require 16-byte keys at `BlockCache` CLOCK boundaries (`ClockBlockCache::Key`)
  and reject non-16-byte dynamic keys cleanly instead of slicing unchecked spans.
- Move WAL rotation file creation, directory sync, and old-WAL close
  (`PrepareRotation`, `CloseOldLogForRotation`) as well as obsolete-file
  `ListDirectory` outside `DatabaseEngine::mutex_`, rechecking `sticky_error_`
  after reacquiring `mutex_` to preserve
  [ADR-0093](0093-reference-write-protocol-alignment.md).
- Store uncached `Block` values inline in `Table::BlockReference` (zero heap
  allocation on uncompressed mapped reads), collect Level 0 lookup candidates in
  a 16-entry stack buffer, reuse `ZSTD_CCtx` per `TableBuilder` and lazy
  `thread_local` `ZSTD_DCtx` per reader thread, and deduplicate adjacent
  byte-identical `user_key`s in `TableBuilder` before calling `FullFilterBuilder`.
- Align both `ShardedLruCacheCore::Shard` and `clock_cache_detail::Shard` to
  64-byte cache lines (`alignas(64)`) with full over-aligned `operator new` /
  `operator delete` test coverage.
- Share `BufferedWritableFile` and `MappedRandomAccessFile` across the POSIX and
  Windows filesystem backends, and provide opt-in CMake package installation and
  config export (`MODERN_LEVELDB_INSTALL=ON`, `find_package(modern_leveldb CONFIG REQUIRED)`).

### 2. Compact 8-byte intrusive ref-counted `Error` and 16-byte `Status`

- Replace inline `std::string` storage in `Error` (`include/modern_leveldb/base/result.h`,
  `src/base/error.cc`) with a single pointer to an immutable reference-counted
  payload (`sizeof(Error) == sizeof(void*)`, `sizeof(Status) == 16` on 64-bit).
- Keep immortal `constinit` fallback and moved-from payloads (distinguished by
  `static_message != nullptr`) so `Error` copy/move are unconditionally
  `noexcept` and allocation-free, and `TerminalError` latches without allocating.

### 3. MANIFEST size rotation and concurrent `LogAndApply` serialization

- Serialize overlapping `VersionSet::LogAndApply(edit, lock)` writers with an
  explicit manifest-writer queue (`manifest_writing_` + `manifest_written_`) so
  concurrent Flush and Compaction lanes build edits against the latest published
  `Version` without losing file additions, deletions, or `compact_pointers_`.
- Rotate `MANIFEST-*` once `manifest_file_size_` reaches
  `max_manifest_file_size` (default 64 MiB), writing a complete snapshot plus
  the new edit to `MANIFEST-<new>`, syncing the file and directory, atomically
  renaming `CURRENT`, syncing the directory, and protecting `pending_manifest_number_`
  against concurrent `CollectObsoleteFiles`.

### 4. Cache backend consolidation and additive operational APIs

- Extract shared cache sharding utilities (`src/cache/sharding.h`), heap-own the
  LRU backend inside `BlockCache` (shrinking `BlockCache` to `<= 32` bytes), slim
  `ClockBlockCache::Entry`'s standalone fallback from an 88-byte `Slot` to a
  24-byte `LeaseBase` (`sizeof(Entry) <= 64`), decrement `TableCache::ReuseShard`
  open counts on explicit `Evict` (`RecordEvict`), and route `Lookup` through
  `TableCache::Get`.
- Add non-breaking operational methods `Database::Close()`, `Database::Flush()`,
  and `Database::CompactRange(begin, end)` to `include/modern_leveldb/db.h`.

## Consequences

- Every C++ boundary returning `Status` or `Result<T>` passes in two registers
  rather than hidden stack buffers, and terminal error copying cannot throw.
- Long-running write-active databases bound MANIFEST growth and keep table-reader
  reuse active across ordinary flushes and compactions.
- Consumers can install and locate the package via standard CMake config
  packaging (`cmake.install_package` CTest).
- All persistent file formats remain backward-compatible with pinned LevelDB.
