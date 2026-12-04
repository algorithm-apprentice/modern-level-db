# ADR-0098: Parallel Subcompactions

- Status: Implemented
- Date: 2026-12-04

## Context

After [ADR-0095](0095-multi-core-read-and-background-scalability.md), background
flushes and compactions run on separate execution lanes so flushes no longer
stall behind active compactions. However, each individual rewrite compaction
(such as consolidating overlapping Level-0 tables into Level-1 or rewriting
large Level-1/Level-2 runs) still ran single-threaded on one core, bottlenecking
CPU-heavy merge, compression (Snappy/Zstd), CRC32C, and Bloom-filter building
during heavy write workloads.

## Decision

1. **Opt-in public option**: Append `std::size_t max_subcompactions = 1;` to
   `Options` (`include/modern_leveldb/options.h`, preserving legacy positional
   aggregate order), `DatabaseEngineOptions` (clamped to `[1, 16]` in
   `Sanitize()`), and `CompactionOptions`, and carry it on `EnginePolicy`. The
   default of `1` preserves exact single-threaded compaction behavior with zero
   extra threads.
2. **Zero-I/O user-key boundary planning (`PlanSubcompactions`)**:
   - Collect all `smallest.user_key()` and `largest.user_key()` endpoints across
     `compaction.inputs[0]`, `compaction.inputs[1]`, and `compaction.grandparents`,
     sort and deduplicate under `user_comparator`, weight atomic intervals by
     overlapping input file sizes in overflow-free floating-point accumulation
     (skipping zero-weight gap intervals), and choose up to
     `min(max_subcompactions - 1, interval_count - 1)` strictly increasing
     interior user-key split points.
   - Partitioning on strict half-open user-key intervals `[lower, upper)`
     guarantees every MVCC version and tombstone of a given user key routes to
     the same worker, preserving identical snapshot visibility and tombstone
     dropping (`VisibleHistory` + `BaseLevel`) and producing strictly disjoint,
     globally sorted output SSTables.
3. **Parallel execution & atomic publication (`RunParallelCompaction`)**:
   - Each worker builds a range-pruned `NewCompactionIterator(..., lower, upper)`
     (skipping non-overlapping L0 and L1+ files via `AppendLevelIterators`),
     seeks to `LookupKey(*lower, MaxSequenceNumber)` when bounded below, and
     stops cleanly at `LookupKey(*upper, MaxSequenceNumber)` when bounded above.
   - When only 1 subrange is planned (including `max_subcompactions == 1` or
     fewer than 3 unique endpoints), `RunParallelCompaction` runs directly on
     the caller thread without spawning threads.
   - When multiple subranges are planned, `std::jthread` workers run in parallel
     with a shared `local_stop` cancellation flag and thread-safe
     `hooks.new_file_number` (which already acquires `DatabaseEngine::mutex_`
     and registers each output in `pending_outputs_`).
   - All helper threads are joined before inspecting results. Escaping
     exceptions are rethrown; non-`Aborted` root-cause errors take precedence
     over sibling cancellation `Aborted` statuses; and on full success the
     directory is synced once and all outputs are installed in global key order
     in a single atomic `VersionEdit`.

## Consequences

- Large rewrite compactions (both background and manual `CompactRange`) can
  parallelize merge, compression, filter building, and SSTable writes across up
  to 16 workers when `Options::max_subcompactions > 1`, while keeping atomic
  MANIFEST publication and crash consistency unchanged.
- Default `max_subcompactions = 1` incurs zero overhead and keeps all existing
  single-threaded compaction contracts unchanged.
