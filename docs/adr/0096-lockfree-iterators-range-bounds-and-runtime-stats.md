# ADR-0096: Lock-Free Iterators, Bounded Scans, and Runtime Maintenance Stats

- Status: Implemented
- Date: 2026-12-04

## Context

After [ADR-0094](0094-architecture-remediation-representation-durability-and-packaging.md)
and [ADR-0095](0095-multi-core-read-and-background-scalability.md), point reads
(`Get`) and batch reads (`MultiGet`) ran without acquiring `DatabaseEngine::mutex_`,
but four concrete architectural gaps remained in the read, scan, modularity, and
observability paths:

1. `DatabaseEngine::NewIterator()` and `DatabaseEngine::RecordReadSample()`
   still locked `DatabaseEngine::mutex_` on every iterator creation and read
   sample, serializing short-lived concurrent scans.
2. Iterators lacked range bounds (`[iterate_lower_bound, iterate_upper_bound)`),
   forcing bounded range scans to include non-overlapping L0 and L1+ SSTables in
   `MergingIterator` and scan past the caller's upper bound.
3. `ReadWorkerPool` was nested inside `DatabaseEngine` (`src/engine/database.h`
   and `src/engine/database_read.cc`), inflating the coordinator class.
4. `Database::GetState()` reported only point-in-time topology snapshots, with
   no cumulative maintenance, batch-read, or write-backpressure counters.

## Decision

### 1. Lock-free iterator creation and read-sample seek charging

- Expose `SuperVersion::immutable_owners()` (`src/engine/super_version.h`) so
  `DatabaseEngine::NewIterator()` acquires its read snapshot via
  `SuperVersionGuard` + `CaptureReadSequence` without acquiring
  `DatabaseEngine::mutex_`.
- Convert `DatabaseEngine::seed_` to `std::atomic<std::uint32_t>` for lock-free
  read-sampling period seeding.
- Route `DatabaseEngine::RecordReadSample()` through `SuperVersionGuard` +
  `ChargeSeekLockFree()`, taking `DatabaseEngine::mutex_` only when a sampled
  file's atomic `allowed_seeks` budget is depleted (`<= 0`) and no seek hint has
  yet been recorded for the active `Version`.

### 2. Owned half-open iterator bounds with SSTable pruning

- Append optional `iterate_lower_bound` (inclusive) and `iterate_upper_bound`
  (exclusive) to `ReadOptions` (`include/modern_leveldb/options.h`). Bounds are
  copied into owned storage during `NewIterator()`, so caller buffers need only
  outlive `NewIterator()` (and `DbIterator`'s constructor remains `noexcept` by
  receiving pre-copied `std::optional<std::vector<std::byte>>` owners).
- In `NewInternalIterator()` / `AppendLevelIterators()` (`src/engine/iterators.cc`),
  prune L0 files with `largest < lower` or `smallest >= upper` and binary-search
  disjoint L1+ runs to the overlapping file subspan before constructing child
  iterators. When `lower >= upper`, return an empty iterator without pinning
  memtables or attaching SSTables.
- Keep `DatabaseEngineReadOptions` unchanged (24 bytes) for `Get`/`MultiGet` by
  passing optional bounds directly to `DatabaseEngine::NewIterator()`.
- Enforce `[lower, upper)` across `SeekToFirst`, `SeekToLast`, `Seek`, `Next`,
  and `Prev` in `DbIterator` (`src/engine/db_iterator.cc`).

### 3. Extract `ReadWorkerPool` collaborator

- Extract `ReadWorkerPool` into `src/engine/read_worker_pool.h` and
  `src/engine/read_worker_pool.cc` as an independent Layer-6 collaborator with
  direct unit tests (`tests/unit/engine/read_worker_pool_test.cc`).

### 4. Zero-hot-path-cost cumulative `DatabaseStats`

- Add `include/modern_leveldb/database_stats.h`, Layer-6 internal
  `src/engine/engine_stats.h`, and `Database::GetStats()` returning cumulative
  relaxed-atomic counters (`flushes_completed`, `flush_bytes_written`,
  `compactions_completed`, `compaction_trivial_moves`, `compaction_bytes_read`,
  `compaction_bytes_written`, `manifest_rotations`, `write_delays`,
  `write_stalls`, `multiget_calls`, `multiget_keys`, `obsolete_files_removed`).
- Counters are updated exclusively on maintenance, backpressure, or non-empty
  batch-read boundaries, adding zero atomic writes to hot single-key `Get()` or
  `Put()` paths and requiring no changes to `Options`. Counters start at zero on
  engine initialization (so recovery cleanup during `Open()` may be reflected)
  and are sampled independently with relaxed atomics.

## Consequences

- Steady-state `Get`, `MultiGet`, `NewIterator`, and `RecordReadSample` all
  execute without acquiring `DatabaseEngine::mutex_`.
- Bounded range scans avoid opening non-overlapping SSTables and stop at the
  exclusive upper bound in both forward and reverse traversal.
- Operators and benchmarks can observe flush/compaction amplification, MANIFEST
  rotations, write delays/stalls, and obsolete-file reclamation via
  `Database::GetStats()` without impacting single-key read/write parity.
