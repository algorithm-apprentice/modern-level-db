# ADR-0095: Multi-Core Read and Background Maintenance Scalability

- Status: Implemented
- Date: 2026-12-03

## Context

Prior to Phase 3 of
[architecture-remediation-roadmap.md](../development/architecture-remediation-roadmap.md),
three serialization bottlenecks limited multi-core throughput:

1. `Database::MultiGet` (`src/api/multi_get.cc`) spawned and joined fresh
   `std::jthread` workers per call and acquired `DatabaseEngine::mutex_` twice
   per key.
2. `DatabaseEngine` serialized memtable flushes and SSTable compactions behind
   one `background_scheduled_` flag and a single immutable memtable slot, forcing
   writers to stall whenever a long compaction ran.
3. Every `DatabaseEngine::Get` acquired `DatabaseEngine::mutex_` twice to manage
   `MemTable::read_pins_` and decrement non-atomic `FileMetadata::allowed_seeks`.

This record amends [ADR-0057](0057-leveldb-version-output-parity.md),
[ADR-0074](0074-database-engine-coordination-structure.md),
[ADR-0089](0089-bounded-snapshot-consistent-multiget.md), and
[ADR-0091](0091-native-get-cost-model-parity.md).

## Decision

### 1. Engine-level `MultiGet` with sorted locality and bounded `ReadWorkerPool`

- Implement `DatabaseEngine::MultiGet` (`src/engine/database_read.cc`) acquiring
  one `SuperVersion` lease for the entire batch regardless of `max_concurrency`.
- Sort batch key indices by `comparator_.user_comparator()` whenever
  `keys.size() > 8` (`SortThreshold = 8`) so adjacent probes visit the same
  SSTables and blocks sequentially, then scatter results back into caller order.
- Dispatch helper slices (for `max_concurrency > 1`) onto a lazily started,
  database-owned `ReadWorkerPool` bounded database-wide (`MaxWorkers = 15`,
  yielding at most 16 concurrent readers including the caller thread), keeping
  `max_concurrency == 1` inline on the caller thread with zero pool interaction.

### 2. Dual Flush/Compaction lanes and FIFO write-buffer queue

- Replace the single immutable slot in `WriteBufferState` with a `noexcept`
  bounded FIFO ring controlled by `Options::max_write_buffer_number` (default 2,
  preserving legacy memory footprint while allowing deeper buffering).
- Run independent Flush and Compaction `SerialExecutor` lanes by default
  (preserving Flush-priority scheduling when a caller injects a single shared
  `BackgroundExecutor`), serialized cleanly at MANIFEST installation by
  `VersionSet::LogAndApply(edit, lock)` ([ADR-0094](0094-architecture-remediation-representation-durability-and-packaging.md)).
- Drain immutables strictly in FIFO order so WAL `log_number` advances
  monotonically, coordinate deeper-level flush placement against active
  compactions via `flush_committing_deeper_level_`, and replace per-entry
  synchronous compaction flush preemption with an atomic `stop_compaction_` check.

### 3. Lock-free thread-local `SuperVersionCache` and atomic seek budgets

- Introduce immutable ref-counted `SuperVersion` objects (`src/engine/super_version.h`,
  `src/engine/super_version.cc`) holding the active mutable memtable, queued
  immutables (4 inline pointers plus overflow vector), and current `Version`.
- Cache each reader thread's `SuperVersion*` in a per-thread slot swapped via an
  atomic `in_use` sentinel and Dekker `seq_cst` protocol paired with `Install()`
  and `SweepIdle()`, allowing steady-state `Get` and `MultiGet` to acquire and
  release read sources with zero global mutex acquisitions and zero shared
  cache-line atomic contention across reader cores.
- Make `VersionSet::last_sequence_` atomic (`std::atomic<SequenceNumber>`) and
  wrap `FileMetadata::allowed_seeks` in an atomic `SeekBudget` so point reads
  only take `DatabaseEngine::mutex_` on the exact zero-crossing transition that
  schedules seek compaction.

## Consequences

- Multi-core point reads scale without serializing on `DatabaseEngine::mutex_`,
  and re-entrant same-thread reads fall back safely without corrupting TLS slots.
- Writers continue rotating and flushing memtables while background compaction
  runs concurrently, with full crash recovery preserved across multi-immutable
  FIFO flushes and MANIFEST rotations (`PowerLossTest.ManifestRotationAndQueuedImmutablesPreserveAcknowledgedBatchesAtEveryCut`).
- All concurrency paths are verified under ThreadSanitizer (`tsan`) and 100%
  changed-line/branch coverage (`coverage`).
