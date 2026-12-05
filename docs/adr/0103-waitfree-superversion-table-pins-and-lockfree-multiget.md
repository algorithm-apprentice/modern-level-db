# ADR-0103: Wait-Free SuperVersion Table Pins and Lock-Free MultiGet

- Status: Implemented
- Date: 2026-12-05

## Context

Multi-core Release profiling (`modern_leveldb_multicore_bench` on an 8-core /
16-thread AMD EPYC 7763) exposed two remaining read-scalability bottlenecks
after [ADR-0095](0095-multi-core-read-and-background-scalability.md) and
[ADR-0097](0097-table-multiget-coalescing-and-cached-metadata-blocks.md):

1. **TableCache shard-mutex convoy on concurrent `Get()`**: Every default point
   `Get()` (`reuse_table_readers = false`) called `TableCache::Get()`, acquiring
   a `ShardedLruCache<Table>` shard mutex twice (lookup pin + release unpin) per
   probed SSTable. Under 16 concurrent reader threads, aggregate `Get()`
   throughput dropped below 1-thread throughput (0.80x scaling, ~551k ops/s vs
   ~689k ops/s at 1T).
2. **Global mutex, single-helper saturation, and heap churn on `MultiGet()`**:
   - `detail::ReadBatch()` (`src/api/multi_get.cc`) still allocated a temporary
     `SnapshotRegistration` on every implicit `MultiGet`, acquiring
     `DatabaseEngine::mutex_` twice (register + release) even though
     `DatabaseEngine::MultiGet()` already holds one lock-free `SuperVersionGuard`
     and sequence for the entire batch.
   - `ReadWorkerPool::EnsureWorkers()` locked `mutex_` on every batch and only
     sized workers to the single caller's `max_concurrency - 1` (e.g., 1 worker
     when 16 concurrent callers each passed `max_concurrency = 2`), serializing
     50% of aggregate work onto one helper thread and capping `MultiGet` at ~1M
     ops/s.
   - `DatabaseEngine::MultiGet()` and `LookupValues()` performed ~19 heap
     allocations per 32-key batch (`std::stable_sort`, `overflow_order`, worker
     vectors, per-slice vectors, `LookupValues` working buffers, and non-SBO
     `std::function` captures) plus double-locked completion waits and
     `std::condition_variable_any` stop-token overhead.

This record amends [ADR-0061](0061-typed-database-state-inspection.md),
[ADR-0089](0089-bounded-snapshot-consistent-multiget.md),
[ADR-0095](0095-multi-core-read-and-background-scalability.md), and
[ADR-0097](0097-table-multiget-coalescing-and-cached-metadata-blocks.md).

## Decision

### 1. Wait-free write-once `PinnedTableCache` owned by `SuperVersion`

- Add `PinnedTableCache` (`src/engine/super_version.h`, `src/engine/super_version.cc`)
  embedded directly inside `SuperVersion` (declared strictly after
  `std::shared_ptr<const Version> version` so all pinned `TableCache::Handle`s
  release before dropping the `Version` reference, preserving `VersionSet::LiveFiles()`
  liveness across the entire pin lifetime).
- `DatabaseEngine::InstallSuperVersion()` stays `noexcept` and zero-allocation
  ([ADR-0093](0093-reference-write-protocol-alignment.md)), enabling
  `pinned_tables` only when `0 < live_files <= table_cache_.capacity() / 2`.
  This guarantees at most half of `TableCache`'s target capacity can be pinned
  per `SuperVersion` (leaving full headroom during overlapping old/new
  `SuperVersion` transitions and keeping zero-capacity or constrained-open-file
  caches on ordinary LRU eviction).
- `PinnedTableCache` uses 128 two-probe write-once slots indexed by 64-bit
  multiplicative hashing (`(file_number * 0x9e3779b97f4a7c15ULL) >> 57U`) with
  hot atomic `{state, const Table*}` entries separated from cold
  `std::optional<TableCache::Handle>` owners:
  - Steady-state hits execute a single acquire load on a read-only shared cache
    line with zero mutex locks and zero atomic read-modify-writes.
  - On first miss, a reader claims an empty slot via CAS (`Empty -> Claiming`),
    opens via `TableCache::Find()`, and publishes `file_number` with release
    semantics. Errors and exceptions roll back `Claiming -> Empty` via RAII and
    are never cached; concurrent readers observing `Claiming` or double
    collision fall back immediately to `TableCache` without blocking.
  - `SuperVersionCache` (`database.h`) is destroyed strictly before `table_cache_`,
    and `SuperVersionCache::Install()` synchronously sweeps idle TLS slots before
    `RemoveObsoleteFiles()`, ensuring timely file handle release (including for
    Windows unlink semantics).

### 2. Lock-free implicit `MultiGet` (amending ADR-0061 and ADR-0089)

- On the production `MultiGet` path (`!runtime.read && !runtime.start` in
  `src/api/multi_get.cc`), when no explicit `Snapshot` is supplied, bypass
  `SnapshotRegistration` entirely and delegate directly to
  `DatabaseEngine::MultiGet()`.
- `DatabaseEngine::MultiGet()` retains one lock-free `SuperVersionGuard` and
  consistent `SequenceNumber` across the caller and all helper slices until
  every slice joins, providing identical snapshot consistency to implicit
  `Database::Get()` and `Database::NewIterator()` without acquiring
  `DatabaseEngine::mutex_` or incrementing `DatabaseStateSnapshot::snapshot_count`.
- Explicit `ReadOptions::snapshot` registrations and custom test-hook runtimes
  retain their existing registration and `snapshot_count` behavior.

### 3. Zero-allocation small-batch `MultiGet`, waiter-bit completion, and demand-scaled `ReadWorkerPool`

- Replace `std::ranges::stable_sort` in `DatabaseEngine::MultiGet()` with
  zero-allocation `std::ranges::sort` breaking ties by original input index
  (preserving exact duplicate order), increase `InlineOrderCapacity` to 64, and
  add stack-backed small buffers in `DatabaseEngine::MultiGet()` (16 worker
  slots / tasks, 32-key slice buffers) and `LookupValues()` (32-key working
  buffers), with automatic vector overflow for larger batches or concurrency.
- Submit single-pointer (`8`-byte) `SliceTask*` lambdas to `ReadWorkerPool` so
  `std::function<void()>` stays strictly within small-buffer optimization on
  MSVC, GCC, and Clang.
- Replace the double-locked `completion_mutex` / `completion_cv` wait with a
  waiter-bit atomic `HelperCompletion` protocol: when helpers finish before the
  caller waits, neither side acquires the mutex; when the caller waits, the last
  helper observes `WaitingBit` and signals under `mutex`, preventing stack
  use-after-return on destruction.
- Add an atomic `worker_count_` fast path to `ReadWorkerPool::EnsureWorkers()`,
  replace `std::condition_variable_any` + `stop_token` with plain
  `std::condition_variable`, and track `active_workers_` under `mutex_` so
  `Submit()` lazily spawns additional workers up to `MaxWorkers = 15` when
  concurrent `MultiGet` callers saturate the existing worker count.

## Consequences

- Concurrent point `Get()` throughput on 8C/16T jumps from a 0.80x lock convoy
  (~551k ops/s at 16T, ~744k at 8T) to >3.3M ops/s at 8T (4.5x+ scaling) and
  >2.2M ops/s at 16T, while also accelerating single-threaded `Get()` by ~5%.
- Concurrent `MultiGet()` scales from a ~1.0M ops/s single-worker ceiling to
  ~3.0M–4.0M ops/s across 8–16 threads.
- `DatabaseStateSnapshot::snapshot_count` now reflects active explicit
  `Snapshot` registrations (consistent with implicit `Get()` and
  `NewIterator()`).
