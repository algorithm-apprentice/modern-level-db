# ADR-0100: Dynamic Level Bytes and Clock-Driven Background I/O Rate Limiter

- Status: Implemented
- Date: 2026-12-04

## Context

Two classic LSM-tree maintenance controls were still missing from Modern LevelDB:

1. **Static level budgets (`10 MiB * 10^(level - 1)`)**: Static geometric
   targets can leave upper levels oversized relative to the bottommost level
   (driving space amplification toward 10x after large deletions or when dataset
   size lands just past a level boundary), and always force Level-0 compactions
   through Level-1 even when Levels 1–5 are empty.
2. **Unbounded background write bursts**: Concurrent flush and parallel
   subcompaction threads ([ADR-0095](0095-multi-core-read-and-background-scalability.md),
   [ADR-0098](0098-parallel-subcompactions.md)) could saturate storage write
   bandwidth and induce tail-latency spikes on foreground reads and WAL commits.

## Decision

1. **Append-only public configuration (`include/modern_leveldb/options.h`)**:
   - Append `bool level_compaction_dynamic_level_bytes = false;`,
     `std::uint64_t max_bytes_for_level_base = 10 MiB;`,
     `double max_bytes_for_level_multiplier = 10.0;`, and
     `std::uint64_t background_write_rate_bytes_per_sec = 0;` at the end of
     `Options`, preserving legacy positional aggregate member order and keeping
     default behavior bit-for-bit identical.
   - Clamp `max_bytes_for_level_base` to `[1 MiB, 10 GiB]` and
     `max_bytes_for_level_multiplier` to `[2.0, 100.0]` (with non-finite values
     falling back to `10.0`) inside `DatabaseEngineOptions::Sanitize()`.
2. **Dynamic Level Bytes (`ComputeLevelTargets` + `Compaction::output_level`)**:
   - Add `CompactionPolicy`, `LevelTargets`, and `ComputeLevelTargets()` in
     `src/engine/compaction_picker.{h,cc}`, and add explicit
     `Compaction::output_level`.
   - In dynamic mode (`level_compaction_dynamic_level_bytes = true`), scale
     level byte targets backward from `max(TotalFileSize(L6), base_bytes)` by
     `multiplier` until `cur_level_size <= base_bytes`, yielding `target_base`.
   - Cap `base_level = min(target_base, first_non_empty_level)` so Level-0
     compactions (both automatic and manual `CompactRange`) NEVER jump over an
     existing non-empty shallower level (preserving MVCC version precedence when
     switching an existing database into dynamic mode). Non-empty levels above
     `target_base` receive a target of `0` and finite score
     `1.0 + level_bytes / base_bytes` so they drain cleanly downward without
     divide-by-zero or `Inf`/`NaN`.
   - Keep memtable flushes in Level-0 when dynamic mode is active so flushes do
     not pollute levels above `base_level`, and thread `Compaction::output_level`
     through `CompactionEdit`, `AppendCompactionInputs`, `BaseLevel` tombstone
     dropping (`first_level_ = output_level + 1`), `BuildCompactionEdit`, and
     `InstallTrivialCompaction`.
3. **Clock-driven background I/O rate limiter (`src/engine/rate_limiter.{h,cc}`)**:
   - Implement a thread-safe debt-reservation token-bucket `RateLimiter` paced
     via `Clock::Now()` and interruptible `Clock::SleepFor(duration, stop_token)`
     (default 100 ms burst cap, max single-sleep cap, and debt refund on
     cancellation), together with `NewRateLimitedWritableFile()`.
   - When `background_write_rate_bytes_per_sec > 0`, `DatabaseEngine` constructs
     one shared `RateLimiter` backed by its `Clock` dependency and wraps
     background SSTable `WritableFile`s in `BuildTable` (flushes) and
     `Compaction` (sequential and parallel subcompactions). Foreground WAL
     writes and recovery WAL replay never consult the limiter.
   - `DatabaseEngine::Close()` triggers `background_stop_.request_stop()`,
     immediately interrupting any sleeping rate-limited flush or compaction
     (including parallel subcompaction workers linked via `std::stop_callback`)
     without recording a spurious `Aborted` sticky error.

## Consequences

- Workloads enabling `level_compaction_dynamic_level_bytes = true` compact
  Level-0 directly into the active base level (as deep as `L6` when shallower
  levels are empty), immediately drop tombstones at `L6`, and automatically
  drain upper levels when live dataset size shrinks.
- Workloads setting `background_write_rate_bytes_per_sec > 0` bound aggregate
  background SSTable write throughput across flushes and parallel
  subcompactions with deterministic `Clock` testability and instant `Close()`
  cancellation, while defaults (`false`, `10 MiB`, `10.0`, `0`) preserve zero
  overhead and exact legacy behavior.
