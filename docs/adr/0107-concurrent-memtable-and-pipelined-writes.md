# ADR-0107: Lock-Free Concurrent MemTable Insertion and Pipelined Multi-Core Writes

- Status: Implemented
- Date: 2026-12-05

## Context

Following PR #320 and PR #321 ([ADR-0103](0103-waitfree-superversion-table-pins-and-lockfree-multiget.md)),
Modern LevelDB's read path scales 4.1x–4.4x across 8–16 cores via wait-free
`SuperVersion` table pins and lock-free `MultiGet`. However, concurrent writers
remained fully serialized through a single `WriteQueue` group leader executing
both WAL I/O and sequential single-writer `SkipList::Insert()` while all queued
follower threads slept idle and the next WAL group waited for MemTable CPU work
to finish.

## Decision

Introduce **lock-free concurrent MemTable insertion** combined with **pipelined
WAL + parallel group MemTable writes** while preserving zero overhead on
single-threaded writes:

1. **16-Shard Adaptive Lock-Free Concurrent `Arena` (`src/memory/arena.{h,cc}`)**:
   - Keep single-writer `Allocate()` / `AllocateAligned()` unchanged.
   - Add `AllocateConcurrent()` / `AllocateAlignedConcurrent()` backed by 16
     cache-line-aligned (`alignas(64)`) thread-hashed `ShardSlot` bump allocators
     with lock-free atomic `offset.fetch_add` fast path and adaptive refill block
     growth (4 KiB `< 64 KiB`, 16 KiB `< 512 KiB`, 64 KiB `>= 512 KiB`) so
     small memtables never prematurely rotate while large memtables avoid refill
     mutex contention.
   - Store `memory_usage_` as `std::atomic<std::size_t>` (`memory_order_relaxed`).
2. **Lock-Free CAS `SkipList::InsertConcurrently` (`src/memory/skiplist.h`)**:
   - Keep single-writer `Insert()` unchanged.
   - Add bottom-up lock-free CAS linking (`level 0` through `height - 1`) with
     `CasNext(..., memory_order_release, memory_order_relaxed)`, monotonic
     `AdvanceAtLevel` forward re-walk on CAS contention, CAS-grown `max_height_`,
     and branchless thread-local PRNG height selection.
   - Add `MemTable::AddConcurrent()` (`src/memory/memtable.{h,cc}`) and
     immutable-batch `WriteBatchReader::OpenTrusted(batch, sequence)`
     (`src/format/write_batch.{h,cc}`).
3. **Pipelined WAL + Lock-Free Atomic State Signaling + Parallel Group MemTable
   Commits (`src/engine/write_path.{h,cc}`, `src/engine/database_write.cc`,
   `src/engine/database.cc`)**:
   - **Adaptive post-WAL single-writer fast path**: When a single writer
     completes WAL with no followers, an idle pipeline, and no arriving writers
     (`writers_.size() == 1 && memtable_pipeline_.empty()`), it executes
     non-concurrent `MemTable::Add` with zero extra allocation or atomics. If
     another writer arrived during WAL, it immediately pops off the WAL queue and
     hands off WAL to the next leader so MemTable insertion overlaps concurrently.
   - **3-phase lock-free writer state signaling (`WaiterBucket`)**: Replace
     per-stack `std::condition_variable` with atomic `state`/`remaining` words
     using brief CPU spin (`64` pauses) + cooperative `std::this_thread::yield()`
     (`128` yields) + 64 cache-line-aligned queue-owned `WaiterBucket` fallback
     (`StateSleepingBit` / `RemainingSleepingBit`). Followers never re-acquire
     `DatabaseEngine::mutex_` on wake or completion and never touch stack-owned
     `Writer`/`PipelineGroup` memory after releasing `exchange`/`fetch_sub`.
   - **Adaptive intra-group parallel fan-out**: Groups with
     `total_count >= DefaultParallelInsertMinEntries` (16 entries) fan out
     `InsertBatchConcurrent()` across all group follower cores while the next
     WAL group runs concurrently; tiny groups (`< 16` entries) pipeline
     Stage 1 WAL || Stage 2 MemTable across groups while avoiding extra follower
     wakes.
   - **Ordered sequence publication & rotation barrier**: `DatabaseEngine`
     tracks `allocated_sequence_` separately from published
     `versions_->last_sequence()` and tracks `pipeline_insert_failed_` so a
     later WAL group failure cannot fail an earlier already-persisted group,
     while any MemTable insertion OOM latches terminal failure without exposing
     gaps. Stage 3 advances `last_sequence_` strictly in FIFO WAL order through
     `memtable_pipeline_`, and `MakeRoomForWrite` / `Close()` drain the pipeline
     before WAL close or MemTable rotation.
4. **Formal Verification & Benchmarking**:
   - Add **GenMC C++23 RC11** weak-memory proofs
     `formal/genmc/concurrent_skiplist_check.cc` (454 complete RC11 executions)
     and `formal/genmc/pipelined_write_check.cc` (90 complete RC11 executions
     proving ordered sequence publication, `SleepingBit`/`WaiterBucket`
     zero-lost-wakeup, and immediate stack-frame `free()` zero-UAF) plus negative
     bug-injection self-tests wired into `formal/genmc/run.sh --self-test`.
   - Extend `benchmarks/multicore_bench.cc` with `put_1t`/`put_nt`/`put_scaling`
     and `batch_put_1t`/`batch_put_nt`/`batch_put_scaling` alongside
     `mixed_rw_subcompaction`.

## Measured Performance

- **Isolated `MemTable::AddConcurrent` (Linux Release, 200k random keys)**:
  1T `678k` -> 4T `2.23M` (**3.29x**) -> 8T `3.34M` (**4.93x**) -> 16T `5.12M`
  (**7.55x**) keys/sec.
- **End-to-end `Database::WriteExclusive` (Linux Release, 200k random keys,
  WAL enabled)**:
  - 32-key batches: 1T `568k` -> 8T `1.49M` keys/sec (**2.62x**).
  - 128-key batches: 1T `652k` -> 4T–8T `1.86M–1.90M` keys/sec (**2.85x–2.91x**).
- **Windows Release `modern_leveldb_multicore_bench` (8T & 16T, 32-key batches)**:
  - `batch_put`: 1T `845k–916k` -> 8T `1.58M` (**1.80x**), 16T `1.72M` (**1.91x**).
  - `put`: 8T `247k` ops/sec (**1.31x** over 1T).
  - `mixed_rw_subcompaction` (8T): `103.4k` ops/sec (**+19%** over ~87k baseline),
    while preserving 8T `get_scaling` at **4.12x–4.47x** (`3.81M` ops/sec).

## Consequences

- Multi-core write and mixed read/write workloads scale across cores without
  compromising single-threaded latency, LevelDB WAL format compatibility,
  linearizable snapshot visibility, or deterministic OOM sticky error latching.
