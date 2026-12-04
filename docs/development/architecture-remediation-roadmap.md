# Architecture Remediation Design and Roadmap

## Purpose and audit discipline

This document records a whole-codebase architectural audit of Modern LevelDB,
verifies every finding against the actual source, unit/allocation tests, and
accepted ADRs, and defines a sequential remediation roadmap.

Following [ADR-0010](../adr/0010-need-driven-simplicity.md),
[ADR-0063](../adr/0063-audit-contract-and-validation-repairs.md), and
[Document-First Development](document-first-development.md):

- Every finding is verified against current source and test contracts before
  entering the implementation backlog.
- Findings that were partially misdiagnosed during initial inspection are
  explicitly narrowed or withdrawn rather than silently rewritten.
- Items that amend an existing ADR or change a public contract are separated
  from zero-risk structural repairs so they receive explicit sign-off before
  code changes begin.
- Tasks execute sequentially: one coherent boundary at a time, test-first,
  with full local validation before moving to the next task.

## Verified findings ledger

Each candidate finding from the initial review was re-audited against source
code, existing tests, and ADRs.

| ID | Candidate finding | Verification status | Evidence and disposition |
|---|---|---|---|
| F1 | `DatabaseEngine::mutex_` held during WAL rotation I/O and obsolete-file `ListDirectory` | **Confirmed** | `src/engine/database_write.cc` (`PrepareRotation`, `CloseOldLogForRotation`) executes `OpenWritable`, `SyncDirectory`, and old WAL `Close` under `mutex_`. `src/engine/database_background.cc` (`CollectObsoleteFiles`) executes `ListDirectory` under `mutex_`. Safe to move outside `mutex_` without changing durability or sticky-error contracts. |
| F2 | Layer 3 `MemTable` depends upward on Layer 6 `WriteBufferState` | **Confirmed** | `src/memory/memtable.h` forward-declares and befriends `WriteBufferState` purely to inspect `read_pins_`. Replace with a `MemTable` accessor (`has_read_pins()`). |
| F3 | Unchecked 16-byte cast in `BlockCache::ClockKey` | **Confirmed** | `src/table/block_cache.h` constructs `std::span<const std::byte, 16>(key.data(), 16)` from an arbitrary `ByteView` without a compile-time or runtime size contract. Tighten the internal key boundary. |
| F4 | No automated build or CI gate enforces the 8-layer module DAG | **Confirmed** | `CMakeLists.txt` compiles all 8 layers into one static target with `PRIVATE src/`. Add a dedicated `tools/check_layer_dag.py` validator and CI hook; optionally follow with CMake internal layer targets. |
| F5 | Cache shards lack cache-line alignment (false sharing) | **Confirmed (with test constraint)** | Both `ShardedLruCacheCore::Shard` (`src/cache/sharded_lru_cache_core.h`) and `clock_cache_detail::Shard` (`src/table/clock_block_cache.cc`) sit contiguously in `std::array<Shard, 16>`. **Audit catch:** `alignas(64)` makes `DatabaseEngine` and `BlockCache` over-aligned allocations (`std::align_val_t`), so `tests/unit/engine/write_allocation_failure_test.cc` must first add over-aligned `operator new`/`delete` overrides (matching `cache_allocation_test.cc`). |
| F6 | Uncached `BlockReference` heap-allocates `Block` on every read | **Confirmed (narrowed)** | `src/table/table.cc` (`ReadDataBlock`) calls `std::make_unique<const Block>` even when `CanCacheDataBlock` is false (every uncompressed mmap block, `fill_cache = false` scan, and uncached DB). Storing `Block` inline in `BlockReference` eliminates this allocation. **Correction:** looking up `BlockCache` before `ReadBlock` is *not* a bug—because compression falls back per-block, `Table` cannot know whether a block is compressed without reading its trailer first ([ADR-0056](../adr/0056-leveldb-table-mmap-parity.md)). |
| F7 | `LevelZeroCandidates` heap-allocates and sorts on every L0 point read | **Confirmed** | `src/engine/lookup.cc` allocates `std::vector<const Version::File*>` and runs `std::ranges::sort` on every `Get` whenever L0 is nonempty. Replace with a small stack buffer (or pre-sorted L0 order by file number in `Version`). |
| F8 | Zstd block compression/decompression recreates contexts per block | **Confirmed** | `src/table/compression.cc` calls one-shot `ZSTD_compress` and `ZSTD_decompress` per 4 KiB block, allocating and freeing internal `ZSTD_CCtx`/`ZSTD_DCtx` buffers repeatedly. Reuse `ZSTD_CCtx` in `TableBuilder` and lazy `thread_local` `ZSTD_DCtx` on reads. |
| F9 | `FullFilterBuilder` hashes duplicate consecutive `user_key`s across MVCC versions | **Confirmed (minor ADR-0086 clarification)** | `src/table/table_builder.cc` passes every internal entry's `user_key` to `FullFilterBuilder::AddKey`, double-hashing and inflating `region_count` when one user key has many versions. Deduplicating consecutive equal `user_key`s in `TableBuilder` preserves identical filter bits with zero false negatives while keeping `FullFilterBuilder` itself pure. |
| F10 | Duplicated 64 KiB `WritableFile` buffer and mmap-view read logic across POSIX and Windows | **Confirmed** | `src/platform/posix_file_system.cc` and `src/platform/windows_file_system.cc` duplicate the buffered append/flush/first-error state machine and mapped-slice `Read`/`TryReadView` logic. Extract shared platform-neutral helpers. |
| F11 | `CMakeLists.txt` declares `$<INSTALL_INTERFACE:include>` with no `install()`/`export()` rules | **Confirmed** | Add standard CMake package install/export rules and a consumer test. |
| F12 | `Error` (64B) / `Status` (72B) imposes cross-layer ABI sret overhead | **Confirmed (requires sign-off)** | Compacting `Error` to an 8-byte intrusive ref-counted immutable payload shrinks `Status` from 72B to 16B and makes `Error` copy `noexcept`. **Trade-off caught in audit:** constructing a short non-empty error allocates on the failure path (unlike `std::string` SSO) and requires an explicit OOM fallback rep; `tests/unit/base/result_test.cc` currently asserts pointer inequality on copied error messages and must be updated to test immutability/lifetime independence. |
| F13 | `VersionSet` never rotates MANIFEST and assumes single-caller `LogAndApply` across unlocked I/O | **Confirmed (amends ADR-0027)** | `src/metadata/version_set.cc` appends to one MANIFEST forever while open, and unlocks `DatabaseEngine::mutex_` during MANIFEST I/O with no internal writer serialization. Add size-triggered rotation and an explicit manifest-writer queue. |
| F14 | Dual-backend `std::variant` complexity in `BlockCache` and `TableCache` | **Confirmed (amends ADR-0087 / ADR-0088)** | `TableCache::ReuseShard::opens` counts lifetime opens monotonically, permanently disabling `reuse_table_readers` after `shard_capacity` opens in any write-active DB while leaving `SharedTables` overhead active, and `Lookup` leaks `uses_shared_readers()` / `FindUniqueForPoint()`. `BlockCache` embeds inactive `ShardedLruCache` storage by value (`OwnerFootprint` workaround), and `ClockBlockCache::Entry` embeds a 104B `Slot standalone` in every entry. Needs explicit design choice before editing. |
| F15 | `MultiGet` spawns `std::jthread` per call and acquires `mutex_` 2N times | **Confirmed (extends ADR-0089)** | `src/api/multi_get.cc` creates/joins threads per call (15–45% slower than persistent workers in ADR-0089) and loops over `engine.Get`. Push `MultiGet` into `DatabaseEngine` with one `ReadSources` pin, sorted-key SST/block locality, and a bounded reusable worker pool. |
| F16 | Single-channel background maintenance (Flush blocked by Compaction) + single `immutable_` | **Confirmed (amends ADR-0074)** | `DatabaseEngine` uses one `background_scheduled_` flag, one `immutable_` slot, and per-entry `BeforeCompactionEntry` flush preemption. Split into concurrent Flush and Compaction channels with a bounded immutable queue once F13 is complete. |
| F17 | `DatabaseEngine::Get` acquires global `mutex_` twice per lookup; non-atomic `allowed_seeks` | **Confirmed (amends ADR-0057 / ADR-0074 / ADR-0091)** | Multi-core point reads serialize on `DatabaseEngine::mutex_` twice per `Get`, and `FileMetadata::allowed_seeks` is non-atomic `mutable`. Replace with `SuperVersion` + thread-local cached pin + `std::atomic<std::int64_t>` `allowed_seeks`. |
| F18 | Missing additive operational APIs (`Database::Close`, `Flush`, `CompactRange`) | **Confirmed (additive API)** | Destructor currently swallows final WAL `Close()` errors (`src/engine/database.cc`); `FlushMemTable` exists internally but has no public facade. |
| F19 | Mandatory CRC32C on every read (`ReadOptions::verify_checksums`) | **Intentional contract — deferred** | Always verifying block checksums is an explicit safety default, not a defect. Adding an opt-out knob is optional and excluded from default remediation unless explicitly requested. |
| F20 | `Options` flat aggregate order and `ByteView` vs `const ByteView&` public signature split | **Breaking API — excluded unless requested** | `PublicOptionsTest.PreservesTheLegacyAggregateMemberOrder` explicitly locks positional `Options` layout, and [ADR-0091](../adr/0091-native-get-cost-model-parity.md) intentionally chose `const ByteView&` on hot boundaries after MSVC x64 measurement. Do not break these without explicit product approval. |

## Roadmap overview

The remediation is organized into three phases ordered by risk, dependency
direction, and reviewability.

```text
Phase 1: Structural Hygiene & Zero-Contract-Risk Fixes (No ADR amendments)
  Task 1.1 -> Layer DAG validator, MemTable inversion fix, BlockCache key contract
  Task 1.2 -> Move WAL rotation I/O & ListDirectory outside DatabaseEngine::mutex_
  Task 1.3 -> Zero-alloc BlockReference, stack L0 lookup, reusable Zstd contexts, FullFilter dedup
  Task 1.4 -> Cache shard alignas(64) + over-aligned allocation test parity
  Task 1.5 -> Shared platform BufferedWritableFile/MappedByteViewFile + CMake install/export

Phase 2: Core Representation, Durability & Consolidation (Targeted ADR amendments)
  Task 2.1 -> Compact 8B immutable Error / 16B Status representation
  Task 2.2 -> VersionSet MANIFEST size rotation + concurrent LogAndApply serialization
  Task 2.3 -> BlockCache / TableCache dual-backend simplification & lifetime-gate repair
  Task 2.4 -> Additive public operational APIs (Database::Close, Flush, CompactRange)

Phase 3: Multi-Core Scalability Evolution (Dedicated concurrency ADRs + TSan/benchmark gates)
  Task 3.1 -> Engine-level MultiGet (single ReadSources pin + key sort + reusable worker pool)
  Task 3.2 -> Concurrent Flush & Compaction channels + bounded immutable queue
  Task 3.3 -> SuperVersion read path (thread-local cached pin) + atomic allowed_seeks
```

## Detailed design by phase

### Phase 1: Structural hygiene and lock-held I/O removal

Phase 1 preserves all existing public APIs, persistent file formats, durability
barriers, and sticky-error semantics.

#### Task 1.1: Automated layer DAG gate and boundary repairs

- **Problem**:
  - `src/memory/memtable.h` declares `friend class WriteBufferState;` (Layer 3 referencing Layer 6).
  - `src/table/block_cache.h` blindly casts arbitrary `ByteView` to 16-byte `ClockBlockCache::Key`.
  - No automated check enforces the 8-layer module graph in [architecture.md](../architecture.md).
- **Design**:
  1. Remove `class WriteBufferState;` and `friend class WriteBufferState;` from `src/memory/memtable.h`. Expose `[[nodiscard]] bool has_read_pins() const noexcept { return read_pins_ != 0; }` on `MemTable` and update `src/engine/write_buffer_state.cc` to call `has_read_pins()`.
  2. Restrict `BlockCache::Lookup` and `BlockCache::Insert` in `src/table/block_cache.h` to either validate key length or accept a typed `BlockCacheKey = std::span<const std::byte, 16>` where all production callers (`Table`) already construct 16-byte `{cache_id, block_offset}` keys, while keeping arbitrary-length `ByteView` overloads only on generic `ShardedLruCache<T>` (or explicitly returning `InvalidArgument` / `std::nullopt` in `BlockCache` when `policy == Clock && key.size() != 16`). Check all direct `BlockCache` unit tests (`tests/unit/table/block_cache_test.cc`) to decide between typed 16-byte facade vs checked length guard.
  3. Add `tools/check_layer_dag.py` and `tests/tools/check_layer_dag_test.py`:
     - Parses all `#include "..."` directives and `friend class` declarations under `include/` and `src/`.
     - Enforces the exact allowed module edges defined in [architecture.md](../architecture.md):
       - `base` -> `pub:base`
       - `cache` -> `base`
       - `platform` -> `base`, `pub:platform`
       - `format` -> `base`
       - `wal` -> `format`, `platform`, `base`
       - `memory` -> `format`, `base`
       - `table` -> `cache`, `format`, `platform`, `base`, `pub:block_cache`
       - `metadata` -> `wal`, `format`, `platform`, `base`
       - `engine` -> `metadata`, `table`, `wal`, `memory`, `format`, `cache`, `platform`, `base`
       - `diagnostics` -> `metadata`, `table`, `wal`, `format`, `platform`, `base`
       - `api` -> `engine`, `table`, `format`, `base`, `pub:*`
     - Rejects any upward `friend class` referencing a symbol declared in a higher layer.
     - Wire into `.github/workflows/ci.yml` (`changes` job) alongside `tools/check_documentation.py`.
- **Acceptance criteria**:
  - The new layer-DAG validator script fails on current `main` (reproducing F2), then passes after the fix.
  - All existing unit tests pass without behavior change.

#### Task 1.2: Remove blocking syscalls from `DatabaseEngine::mutex_`

- **Problem**:
  - `DatabaseEngine::SwitchMemTable()` (`src/engine/database_write.cc`) holds `mutex_` across `OpenWritable`, `SyncDirectory`, and old WAL `Close`.
  - `DatabaseEngine::CollectObsoleteFiles()` (`src/engine/database_background.cc`) holds `mutex_` across `ListDirectory`.
- **Design**:
  1. **Unlocked WAL rotation (`SwitchMemTable(std::unique_lock<std::mutex>& lock)`)**:
     - Caller invariant: only the front writer in `WriteQueue` invokes `MakeRoomForWrite` -> `SwitchMemTable`, and `MakeRoomForWrite` already proved `!write_buffers_.has_immutable()` and `!sticky_error_.has_value()`.
     - Step 1 (locked): allocate `const std::uint64_t number = versions_->NewFileNumber();` and capture `const std::filesystem::path path = LogFileName(directory_, number);` and `WalWriter& old_log = write_buffers_.log();`.
       - Safety proof: because `number > versions_->log_number()`, `KeepFile` always retains this log file against any concurrent `RemoveObsoleteFiles`.
     - Step 2 (unlocked, exception-safe relock): execute `OpenWritable(path)`, construct `WalWriter` and new `MemTable`, and if `policy_.sync_wal_creation` run `SyncDirectory(directory_)`.
       - If any step returns an error or throws, relock `mutex_` and propagate without modifying `write_buffers_` or setting `sticky_error_` (preserving `ReturnsTheErrorOfANewLogThatCannotBeCreated`).
     - Step 3 (relocked): re-check `if (sticky_error_.has_value()) return StickyError();` (a background compaction could have latched a sticky error while unlocked; discard the prepared unused log without closing the old log).
     - Step 4 (unlocked, exception-safe relock): call `old_log.Close()`.
       - Safe because the queue leader is the exclusive writer of `old_log`, `FlushImmutable` cannot run (`!has_immutable()`), and destruction cannot race active `Write()`.
       - If `old_log.Close()` throws: relock `mutex_`, call `RecordException("old WAL close threw during rotation")`, and rethrow without calling `InstallRotation` (preserving `StopsWritesWhenClosingTheOldLogThrows`).
     - Step 5 (relocked): if `old_log.Close()` returned an error, call `RecordStickyError(closed.error())`. Then call `write_buffers_.InstallRotation(...)` and `MaybeScheduleBackgroundWork()` (matching [ADR-0074](../adr/0074-database-engine-coordination-structure.md) invariant #6).
  2. **Unlocked directory listing (`RemoveObsoleteFiles(std::unique_lock<std::mutex>& lock)`)**:
     - Step 1 (locked): if `sticky_error_.has_value()`, return immediately.
     - Step 2 (unlocked, exception-safe relock): call `file_system_.get()->ListDirectory(directory_)`.
     - Step 3 (relocked): **re-check `if (sticky_error_.has_value()) return;`** (preserving [ADR-0093](../adr/0093-reference-write-protocol-alignment.md): no new deletion batch may be selected after a terminal failure).
     - If `!children.has_value()`, return.
     - Under lock: compute `live = versions_->LiveFiles() ∪ pending_outputs_`, filter `*children` via `KeepFile(*parsed, live, versions_->log_number(), versions_->manifest_file_number())`, evict obsolete tables from `table_cache_`, and collect paths.
       - Safety proof: any file created *during* unlocked `ListDirectory` either (a) was not seen by `ListDirectory`, (b) is a new WAL with `number >= versions_->log_number()`, or (c) registered its number in `pending_outputs_` under `mutex_` before file creation, so Step 3 retains it.
     - Step 4 (unlocked, exception-safe relock): unlink collected paths, then relock.
- **Acceptance criteria**:
  - New concurrency tests in `tests/unit/engine/database_write_test.cc` and `database_background_test.cc`:
    - Pause `SyncDirectory` during WAL rotation; verify concurrent `Get`, `GetSnapshot`, and `GetState` complete immediately without blocking.
    - Pause `ListDirectory` during `RemoveObsoleteFiles`; verify concurrent `Get`, `Put`, and `GetState` complete immediately, AND verify that a foreground error occurring while `ListDirectory` is paused aborts selection/deletion upon relock.
    - Background error latching while `PrepareRotation` is unlocked aborts rotation cleanly without closing the old WAL.
  - All existing rotation, cleanup, allocation-failure, and crash tests remain green.

#### Task 1.3: Hot-path structural allocation and codec cleanup

- **Design**:
  1. **Zero-allocation `Table::BlockReference` (`src/table/table.h`, `src/table/table.cc`)**:
     - Change `Table::BlockReference` storage from `{std::optional<BlockCache::Handle>, std::unique_ptr<const Block>}` to `std::variant<BlockCache::Handle, Block>`.
     - In `Table::ReadDataBlock`, only allocate `std::make_unique<const Block>(std::move(*block))` inside the `if (CanCacheDataBlock(block_cache_, options, *block))` branch; otherwise return `BlockReference(std::move(*block))` directly with zero heap allocation.
     - Preserve `Block` move stability (`BlockContents::data()` address stability guaranteed by `block.h`).
  2. **Zero-allocation L0 candidate selection (`src/engine/lookup.cc`)**:
     - Replace eager heap `std::vector<const Version::File*>` in `LevelZeroCandidates` with an inline small buffer (`std::array<const Version::File*, 16>` plus overflow `std::vector` only when `level0.size() > 16`, or maintain a pre-sorted-by-number-descending L0 index inside `Version` built once at `Version` creation).
     - Maintaining L0 sorted-by-number-descending or using a stack buffer of 16 eliminates both heap allocation and sorting on all normal L0 depths (write stalls occur at 12 files).
  3. **Reusable Zstd contexts (`src/table/compression.h`, `src/table/compression.cc`, `src/table/table_builder.h/.cc`)**:
     - Add an internal RAII `ZstdCompressionContext` (wrapping `ZSTD_CCtx*` via `ZSTD_createCCtx`/`ZSTD_freeCCtx`, allocated lazily only when `BlockCompression::Zstd` is first used) owned by `TableBuilder`, and pass it into `TryCompressBlock` using `ZSTD_compressCCtx`.
     - For `DecompressZstdBlock`, use a lazily initialized `thread_local` RAII `ZSTD_DCtx` wrapper with `ZSTD_decompressDCtx` (zero allocation for threads that never read Zstd blocks; falls back safely on allocation failure).
  4. **Deduplicate consecutive `user_key`s in `TableBuilder::AddFilterKey` (`src/table/table_builder.cc`)**:
     - When `full_filter_.has_value()` and `entry_count_ > 0`, compare `user_key` against the previous `last_key_`'s `user_key` (`ByteView` equality, valid because Bloom filters already require byte-equal comparator semantics). Skip calling `full_filter_->AddKey` if identical.
     - Keep `FullFilterBuilder` itself unchanged (accepting all keys passed directly in unit tests). Add a brief dated note to [ADR-0086](../adr/0086-persisted-full-table-filters.md) clarifying that `TableBuilder` deduplicates adjacent byte-identical user keys while preserving every tombstone and distinct user key.
- **Acceptance criteria**:
  - Allocation-counting test proving an uncompressed mmap `Table::Get` performs zero heap allocations inside `ReadDataBlock`.
  - Unit tests verifying L0 lookup with 0, 1, 12, and >16 overlapping L0 files matches newest-first order.
  - Compression unit tests verifying repeated Zstd compress/decompress cycles (including error/corrupt frames resetting context state cleanly) produce identical results to one-shot Zstd.
  - TableBuilder test verifying multiple MVCC versions of the same user key produce a valid full filter with `key_count` equal to distinct user keys and zero false negatives.

#### Task 1.4: Cache shard cache-line alignment (`alignas(64)`)

- **Problem**:
  - `ShardedLruCacheCore::Shard` and `clock_cache_detail::Shard` have no cache-line alignment, causing false sharing across adjacent shards under concurrent multi-threaded reads/writes.
- **Design**:
  1. First, extend `tests/unit/engine/write_allocation_failure_test.cc` to override over-aligned `operator new` / `operator delete` (`std::align_val_t`), matching `tests/unit/cache/cache_allocation_test.cc` (using `_aligned_malloc`/`_aligned_free` on Windows and `posix_memalign`/`free` on POSIX) so over-aligned `DatabaseEngine`/`BlockCache` allocations remain under deterministic fault control.
  2. Apply `alignas(64)` to `ShardedLruCacheCore::Shard` and `clock_cache_detail::Shard`.
  3. Verify `ClockBlockCache`'s `MinimumMetadataAllowance` `static_assert`s and all `clock_block_cache_test.cc` + `cache_allocation_test.cc` + `write_allocation_failure_test.cc` cases remain green.
- **Acceptance criteria**:
  - `static_assert(alignof(Shard) >= 64)` verified in both cache implementations.
  - Full unit suite + `cache_allocation_test` + `write_allocation_failure_test` pass in Debug and Release.

#### Task 1.5: Platform helper deduplication and CMake install/export packaging

- **Design**:
  1. Extract two small internal headers under `src/platform/`:
     - `buffered_writable_file.h`: owns the 64 KiB `std::array<std::byte, 64 * 1024>` buffer, append batching, `Flush`, `Sync`, `Close`, destructor best-effort drain, and `first_error_` latching, delegating only raw `WriteAll` / `SyncRaw` / `CloseRaw` to the OS backend (`PosixWritableFile`, `WindowsWritableFile`).
     - `mapped_random_access_file.h`: shared `Read` / `TryReadView` bounds checking and `memcpy` over an owned mapped-region concept (`data()`, `length()`), eliminating duplicate bounds logic across POSIX and Windows.
  2. Add CMake `install(TARGETS modern_leveldb EXPORT modern_leveldbTargets ...)`, `install(DIRECTORY include/ ...)`, `install(EXPORT ...)`, and `modern_leveldbConfig.cmake` generation in `CMakeLists.txt`, plus a CMake consumer install test under `tests/cmake/`.
- **Acceptance criteria**:
  - All POSIX/Windows filesystem tests pass with zero duplicated 64 KiB buffering state machine.
  - `cmake --install` produces a consumable `find_package(modern_leveldb CONFIG REQUIRED)` package verified by CTest.

---

### Phase 2: Core representation, long-running durability, and backend consolidation

Phase 2 items touch durable internal contracts or amend existing ADRs and
therefore require explicit confirmation before implementation.

#### Task 2.1: Compact immutable `Error` representation (64B -> 8B `Error`, 72B -> 16B `Status`)

- **Problem**:
  - `sizeof(Error) == 64` and `sizeof(Status) == 72` cause every `Status` / `Result<T>` boundary to pass via hidden stack buffers (`sret`) and required a separate `TerminalError` fallback wrapper because copying `Error`'s `std::string` can throw `std::bad_alloc`.
- **Design**:
  1. Replace `Error`'s inline `{ErrorCode, std::string, std::source_location}` with a single pointer `const Detail* detail_` (`sizeof(Error) == sizeof(void*)`, `sizeof(Status) == 16` on 64-bit).
  2. `Detail` holds `{std::atomic<std::uint32_t> refs; ErrorCode code; std::source_location location; std::size_t size; /* trailing message bytes or std::string */}`:
     - Immortal static fallback `Detail` objects (with `refs = 0` sentinel) per `ErrorCode` never allocate or deallocate; if allocating a dynamic `Detail` fails with `std::bad_alloc` inside a `noexcept` fallback path (or if we keep throwing construction on `Error::Io(...)` while providing a `noexcept` fallback factory for `TerminalError`), OOM behavior remains deterministic and leak-free.
     - Copying `Error` increments `refs` atomically and is **`noexcept`**; moving transfers the pointer (`noexcept`); destroying `Result<T>` on the success path never touches `Error`'s destructor at all.
  3. Simplify `TerminalError` (`src/base/result_internal.h`): copying/snapshotting a latched `Error` is now unconditionally `noexcept` and allocation-free.
  4. Update `tests/unit/base/result_test.cc` where pointer inequality (`EXPECT_NE(a.message().data(), b.message().data())`) was used as a proxy for value independence, replacing it with lifetime/reassignment independence assertions.
- **Decision required**: confirm whether constructing an `Error` under OOM should (a) continue propagating `std::bad_alloc` (preserving existing exception model while `Copy`/`TerminalError` become `noexcept`), or (b) fall back to the static immortal `Detail` for that `ErrorCode`. (Recommended: **(a)** for ordinary `Error::*` factories, static fallback only inside `TerminalError::RecordException`.)

#### Task 2.2: `VersionSet` MANIFEST rotation and concurrent `LogAndApply` serialization

- **Problem**:
  - `VersionSet` never rotates `MANIFEST-*` while open, causing unbounded file growth and slow restarts on long-running databases.
  - `VersionSet::LogAndApply(edit, lock)` unlocks `DatabaseEngine::mutex_` during MANIFEST I/O without serializing competing `LogAndApply` calls, blocking concurrent Flush and Compaction.
- **Design**:
  1. **Manifest writer queue inside `VersionSet`**:
     - Follow LevelDB/RocksDB's manifest serialization protocol: maintain a `bool manifest_writing_` + `std::condition_variable manifest_cv_` (or writer queue) guarded by the caller's `lock`.
     - If another thread is currently in unlocked MANIFEST I/O, later callers wait on `lock` until the active writer finishes publishing its `Version` and updates `current_`, `compact_pointers_`, and `failure_`.
     - Once awakened, the waiting caller checks `failure_`, builds its delta against the *newly published* `current_`, and proceeds. This makes `VersionSet::LogAndApply` safe for concurrent Flush + Compaction without losing edits.
  2. **Size-triggered MANIFEST rotation**:
     - Track `manifest_file_size_` as records are appended to `manifest_`.
     - Add a configurable `max_manifest_file_size` threshold (default e.g. `64 MiB` in `VersionSet` / `DatabaseEngineOptions`, overridable for deterministic unit tests).
     - When `manifest_ != nullptr && manifest_file_size_ >= max_manifest_file_size_`:
       - Allocate a fresh `new_manifest_number = NewFileNumber()` before unlocking.
       - Stage a fresh snapshot of `current_` + `compact_pointers_` alongside the encoded edit.
       - Write snapshot + edit to `MANIFEST-<new_manifest_number>`, `Sync()`, `SyncDirectory()`, atomically swap `CURRENT`, `SyncDirectory()`.
       - On success, close the old `manifest_`, update `manifest_file_number_ = new_manifest_number`, reset `manifest_file_size_`, and publish the new `Version`. Subsequent `RemoveObsoleteFiles` automatically deletes the old MANIFEST because `KeepFile` checks `file.number >= versions_->manifest_file_number()`.
       - On failure/exception at any step, keep the old `manifest_file_number_` and latch `failure_` so recovery remains valid and obsolete cleanup stays disabled.
- **Acceptance criteria**:
  - Unit tests for manifest rotation at threshold, crash cuts before/after `CURRENT` rename, allocation/I/O failures during rotation, and recovery from rotated MANIFEST.
  - Concurrency test launching two overlapping `LogAndApply` calls against a gated MANIFEST `Sync`, proving both edits are preserved in order with zero lost files or overwritten `compact_pointers_`.

#### Task 2.3: Consolidate `BlockCache` / `ClockBlockCache` and `TableCache` dual-backend complexity

- **Problem**:
  - `BlockCache` embeds `ShardedLruCache<Block>` and `ClockBlockCache` in an in-place `std::variant`, carrying dead LRU storage in CLOCK mode (`OwnerFootprint` hack) and adding facade overhead to LRU mode. `ClockBlockCache::Entry` embeds a 104B `Slot standalone` in every entry.
  - `TableCache::ReuseShard::opens` monotonically counts lifetime opens and permanently disables `reuse_table_readers` once a shard opens `shard_capacity` tables across flushes/compactions, leaving the database permanently stuck paying `SharedTables` overhead. `Lookup` breaks `TableCache` encapsulation via `uses_shared_readers()` and `FindUniqueForPoint()`.
- **Design options (select before implementation)**:
  - **Option A (Refine & keep both explicit opt-ins — Recommended)**:
    1. In `BlockCache`: store the selected backend via a clean ownership boundary (or move `ShardedLruCacheCore` behind `std::unique_ptr` inside the variant so `sizeof(BlockCache)` is minimal and `OwnerFootprint` is removed), slim `ClockBlockCache::Entry` standalone fallback to a compact 16–24B descriptor instead of a full 104B `Slot`, and extract shared shard-hashing constants to `src/cache/sharding.h` so `ClockBlockCache` no longer reaches into `ShardedLruCacheCore`.
    2. In `TableCache`: replace the irreversible lifetime `opens` counter in `ReuseShard` with a live-resident count or eviction-driven pressure gate (increment on insert, decrement on erase/evict) so long-running write workloads do not permanently kill reader reuse, and restore encapsulation by keeping `Lookup` going through one `TableCache` point-lookup interface without inspecting `uses_shared_readers()`.
  - **Option B (Simplify aggressively per ADR-0010)**:
    1. Retire `reuse_table_readers` once Phase 3 (`SuperVersion` + improved sharded table cache) provides general multi-core read scaling without per-thread weak hints.
    2. Keep `ClockBlockCache` only if benchmarks show clear real-world value after `alignas(64)` is applied to `ShardedLruCacheCore`.

#### Task 2.4: Additive public operational APIs

- **Design**:
  - Add non-breaking methods to `modern_leveldb::Database` (`include/modern_leveldb/db.h`):
    - `[[nodiscard]] Status Close()`: marks the database closing, closes the active WAL (returning any close error or latched sticky error!), waits for background work, and releases the directory lock while retaining safe moved-from/closed checks on subsequent operations. `~Database()` still performs best-effort cleanup if `Close()` was not called.
    - `[[nodiscard]] Status Flush()`: exposes `DatabaseEngine::FlushMemTable()` so callers can explicitly flush mutable memory to SSTables.
    - `[[nodiscard]] Status CompactRange(std::optional<ByteView> begin, std::optional<ByteView> end)`: schedules bounded manual compaction over overlapping levels for space reclamation and benchmark/operational control.
- **Acceptance criteria**:
  - Public API tests verifying `Close()` surfaces WAL close and sticky errors, rejects post-close calls cleanly, and interacts safely with live `Snapshot`/`Iterator` handles.
  - `Flush()` and `CompactRange()` tests covering empty/full ranges, tombstone reclamation, and concurrent writes.

---

### Phase 3: Multi-core read and background maintenance scalability

Phase 3 evolves core concurrency models and requires dedicated ADRs, TSan runs,
and before/after comparative benchmarks.

#### Task 3.1: Engine-level `MultiGet` with single pin, key sorting, and bounded reusable worker pool

- **Problem**:
  - `src/api/multi_get.cc` spawns fresh `std::jthread`s per call, has no per-DB worker cap, and acquires `DatabaseEngine::mutex_` twice per key.
- **Design**:
  1. Add `DatabaseEngine::MultiGet(std::span<const ByteView> keys, const DatabaseEngineReadOptions& options, std::size_t max_concurrency)`.
  2. Pin `ReadSources` (mutable memtable, immutable memtable, current `Version`) **once** for the entire batch under `mutex_`, reducing lock acquisitions from `2N` to `2` regardless of batch size (while still retaining the snapshot registration so multi-key reads stay consistent).
  3. Build an index permutation sorting keys by `comparator_.user_comparator()` so adjacent lookups hit the same L0/L1+ SSTables and decoded data blocks sequentially; scatter results back to original caller positions.
  4. Replace per-call `std::jthread` spawning with a lazy, bounded read worker pool owned by `DatabaseEngine` (started on first concurrent `MultiGet`, shut down before `DatabaseEngine` teardown, bounded by a DB-wide worker limit so simultaneous `MultiGet` callers cannot cause thread explosion). Keep `max_concurrency == 1` inline on the caller thread with zero pool interaction.
- **Acceptance criteria**:
  - All existing `public_multiget_test.cc` and `multi_get_internal_test.cc` contracts preserved (duplicates, per-key errors, exceptions, snapshot consistency).
  - Concurrent overlapping `MultiGet` stress test + TSan clean + measurable improvement over ADR-0089's per-call `jthread` baseline.

#### Task 3.2: Concurrent Flush and Compaction channels with bounded immutable queue

- **Prerequisite**: Task 2.2 (`VersionSet` concurrent `LogAndApply` serialization).
- **Design**:
  1. Evolve `WriteBufferState` from one `immutable_` pointer to a bounded FIFO queue of immutable `MemTable`s (configurable `max_write_buffer_number`, default 2 to preserve existing memory footprint while permitting opt-in deeper buffering).
  2. Split `DatabaseEngine`'s single `background_scheduled_` into independent `flush_scheduled_` and `compaction_scheduled_` states, backed by two execution lanes (or two `SerialExecutor` workers by default; when a user injects a single `BackgroundExecutor`, both lanes submit tasks to it while `VersionSet` serializes MANIFEST publication and `pending_outputs_` tracks both lanes' output numbers).
  3. Remove per-entry `BeforeCompactionEntry` synchronous flush preemption inside `RunCompaction` (keep only the fast relaxed `closing_` check every N entries or per entry without `std::function` overhead).
  4. Preserve compaction/flush safety invariants:
     - Each `Flush` drains the oldest immutable in FIFO order so WAL numbers advance monotonically (`log_number` in MANIFEST never skips an unflushed older memtable).
     - `RemoveObsoleteFiles` retains every `Version`, every queued immutable's WAL, and every active flush/compaction output in `pending_outputs_`.
- **Acceptance criteria**:
  - Deterministic concurrency test proving an immutable flush completes and unblocks writers *while* a slow compaction is paused mid-table.
  - Crash/power-loss tests verifying FIFO flush log-number ordering under multiple queued immutables.
  - Full TSan and stress suites green.

#### Task 3.3: Lock-free/thread-local `SuperVersion` read path and atomic `allowed_seeks`

- **Problem**:
  - `DatabaseEngine::Get` takes global `DatabaseEngine::mutex_` twice on every point read solely to increment/decrement `read_pins_` and decrement `FileMetadata::allowed_seeks`.
- **Design**:
  1. Change `FileMetadata::allowed_seeks` (`src/metadata/version_edit.h`) from `mutable std::int64_t` to `mutable std::atomic<std::int64_t>`. On a seek charge, perform a relaxed `fetch_sub(1)`; acquire `mutex_` to record `seek_statistics_` and trigger `MaybeScheduleBackgroundWork()` **only** when the returned prior value equals `1` (the exact zero-crossing transition).
  2. Introduce an immutable `SuperVersion` object holding `{std::shared_ptr<const MemTable> mutable_mem, std::vector<std::shared_ptr<const MemTable>> immutables, std::shared_ptr<const Version> version, std::uint64_t version_number}` published whenever `WriteBufferState` or `VersionSet::current_` changes.
  3. Maintain a bounded per-database thread-local slot (with clean teardown on DB close or thread exit, using an atomic pointer swap protocol modeled on RocksDB's `ThreadLocalPtr` / `SuperVersion` swap) so steady-state `DatabaseEngine::Get` acquires and returns its `SuperVersion` with **zero global mutex acquisitions** and **zero shared cache-line atomic contention** across reader cores.
  4. On `SuperVersion` install/DB teardown, sweep thread-local slots under `mutex_` to reclaim retired `SuperVersion`s deterministically before closing files or releasing the directory lock.
- **Acceptance criteria**:
  - TSan clean under high-concurrency mixed read/write/flush/compaction stress.
  - Zero regression on 1-reader `db_bench` parity vs pinned LevelDB, and significant scaling improvement on 4/8/16-reader concurrent `Get` workloads.

## Decisions requiring sign-off before execution

Before starting implementation, please confirm these five scope decisions:

| Decision | Options | Recommendation |
|---|---|---|
| D1. Execution scope | Phase 1 only / Phase 1 + 2 / All 3 phases sequentially | Execute **Phase 1 -> Phase 2 -> Phase 3** sequentially, reviewing each completed phase before entering the next |
| D2. `Error` representation (Task 2.1) | Keep 64B inline `Error` vs Compact 8B ref-counted `Error` (throws on factory OOM, `noexcept` copy) | Adopt **Compact 8B `Error`** (high systemic payoff across the entire codebase) |
| D3. Dual backends (Task 2.3) | Option A: Keep & repair `ClockBlockCache` and `TableCache` reuse vs Option B: Simplify/retire experimental dual backends | **Option A** if you want to retain both explicit policies; **Option B** if you prefer ADR-0010 minimalism |
| D4. Breaking public API cleanups (F19 / F20) | Keep `Options` aggregate order & ADR-0091 `const ByteView&` signatures vs Break and normalize now in pre-alpha | **Keep unchanged** by default (avoid churn); only normalize if you explicitly approve breaking `PublicOptionsTest` and ADR-0091 |
| D5. `ReadOptions::verify_checksums` (F19) | Keep always-verify vs Add `bool verify_checksums = true` option | **Keep always-verify** unless you have a concrete caller needing checksum bypass |

## Execution and verification protocol

Every task in this roadmap follows the same delivery gate:

1. Read exact callers and tests for the task boundary.
2. Add failing tests (TDD) for new invariants or concurrency progress guarantees.
3. Implement the minimal, clean change adhering to [code-style.md](code-style.md)
   and [ADR-0003](../adr/0003-layered-dependency-architecture.md).
4. Run verification locally:
   - `cmake --build --preset windows-debug` and `ctest --preset windows-debug`
   - `cmake --build --preset windows-release` and `ctest --preset windows-release`
   - Allocation-fault executables (`cache_allocation_test`, `write_allocation_failure_test`) when touching cache, error, write, or metadata paths
   - Extended compatibility/crash tests (`windows-compatibility`) when touching persistence, WAL, MANIFEST, or recovery paths
   - `python tools/check_documentation.py` (plus the new layer-DAG validator once Task 1.1 lands)
5. Update affected docs (`docs/architecture.md`, ADRs, `docs/learning/concept-index.md`) in the same task before advancing to the next task.

## Completion record

All twelve approved tasks across Phases 1 through 3 have been implemented and verified:

| Task | Scope implemented | Key artifacts |
|---|---|---|
| 1.1 | Automated 8-layer DAG validator, `MemTable::has_read_pins()`, checked 16B `BlockCache` keys | `tools/check_layer_dag.py`, `tests/tools/check_layer_dag_test.py`, `.github/workflows/ci.yml`, `src/memory/memtable.h`, `src/table/block_cache.h` |
| 1.2 | Unlocked WAL rotation (`PrepareRotation`, `CloseOldLogForRotation`) and unlocked `ListDirectory` | `src/engine/database_write.cc`, `src/engine/database_background.cc` |
| 1.3 | Inline `BlockReference` (verified zero heap `Block` allocations), 16-slot stack `LevelZeroList`, reusable `ZSTD_CCtx`/`ZSTD_DCtx`, `FullFilter` user-key dedup | `src/table/table.cc`, `src/engine/lookup.cc`, `src/table/compression.cc`, `src/table/table_builder.cc`, `tests/unit/cache/cache_allocation_test.cc` |
| 1.4 | Cache-line `alignas(64)` shards + over-aligned allocation test parity | `src/cache/sharded_lru_cache_core.h`, `src/table/clock_block_cache.cc`, `tests/unit/engine/write_allocation_failure_test.cc`, `tests/unit/cache/cache_allocation_test.cc` |
| 1.5 | Shared `BufferedWritableFile` / `MappedRandomAccessFile` + full CMake package install/export (`MODERN_LEVELDB_INSTALL`, `modern_leveldbConfig.cmake`, `cmake.install_package`) | `src/platform/buffered_writable_file.h`, `src/platform/mapped_random_access_file.h`, `CMakeLists.txt`, `cmake/modern_leveldbConfig.cmake.in`, `tests/cmake/install_package.cmake` |
| 2.1 | Compact 8B intrusive ref-counted `Error` and 16B `Status` with immortal OOM fallback | `include/modern_leveldb/base/result.h`, `src/base/error.cc`, `src/base/result_internal.cc`, `src/base/result_internal.h` |
| 2.2 | 64 MiB MANIFEST size rotation, concurrent `VersionSet::LogAndApply(edit, lock)` serialization, and mutation-boundary crash recovery tests | `src/metadata/version_set.h`, `src/metadata/version_set.cc`, `tests/crash/power_loss_test.cc` |
| 2.3 | Shared `cache/sharding.h`, heap-owned LRU in `BlockCache`, 24B `LeaseBase` / 64B `ClockBlockCache::Entry`, `TableCache` `ReuseShard::RecordEvict`, and `Lookup` routing via `TableCache::Get` | `src/cache/sharding.h`, `src/table/block_cache.h`, `src/table/clock_block_cache.h`, `src/table/clock_block_cache.cc`, `src/engine/table_cache.h`, `src/engine/table_cache.cc`, `src/engine/lookup.cc` |
| 2.4 | Additive public `Database::Close()`, `Database::Flush()`, and `Database::CompactRange()` | `include/modern_leveldb/db.h`, `src/api/database.cc`, `src/engine/compaction_picker.h`, `src/engine/database_background.cc` |
| 3.1 | Engine-level `DatabaseEngine::MultiGet` with single snapshot pin, key sorting, and bounded reusable `ReadWorkerPool` | `src/engine/database.h`, `src/engine/database_read.cc`, `src/api/multi_get.cc` |
| 3.2 | Concurrent dual-lane Flush & Compaction channels, bounded FIFO immutable ring (`max_write_buffer_number`), lock-free compaction stop flag, and multi-buffer crash recovery tests | `include/modern_leveldb/options.h`, `src/engine/write_buffer_state.h`, `src/engine/database_background.cc`, `src/engine/compaction.h`, `src/engine/flush.h`, `tests/crash/power_loss_test.cc` |
| 3.3 | Lock-free thread-local `SuperVersionCache` read path + atomic `FileMetadata::allowed_seeks` (`SeekBudget`), atomic `VersionSet::last_sequence_`, and updated docs/ADRs ([ADR-0094](../adr/0094-architecture-remediation-representation-durability-and-packaging.md), [ADR-0095](../adr/0095-multi-core-read-and-background-scalability.md)) | `src/engine/super_version.h`, `src/engine/super_version.cc`, `src/metadata/version_edit.h`, `src/metadata/version_set.h`, `src/engine/seek_statistics.h`, `docs/reference/api-and-options.md`, `docs/learning/concept-index.md` |
| 4.1 | Lock-free `NewIterator()` & `RecordReadSample()` via `SuperVersionCache` + atomic `SeekBudget`, owned `[iterate_lower_bound, iterate_upper_bound)` range bounds with L0/L1+ SSTable pruning, extracted `ReadWorkerPool`, and zero-hot-path-cost `Database::GetStats()` ([ADR-0096](../adr/0096-lockfree-iterators-range-bounds-and-runtime-stats.md)) | `include/modern_leveldb/database_stats.h`, `include/modern_leveldb/options.h`, `src/engine/engine_stats.h`, `src/engine/read_worker_pool.h`, `src/engine/read_worker_pool.cc`, `src/engine/iterators.cc`, `src/engine/db_iterator.cc`, `src/engine/database_read.cc` |
| 4.2 | Batched `Table::MultiGet` / `TableCache::MultiGet` / `LookupValues` SSTable & data-block coalescing and opt-in `BlockCache`-budgeted index/filter blocks (`Options::cache_index_and_filter_blocks`, [ADR-0097](../adr/0097-table-multiget-coalescing-and-cached-metadata-blocks.md)) | `include/modern_leveldb/options.h`, `src/table/block.h`, `src/table/filter_block.h`, `src/table/full_filter.h`, `src/table/table.h`, `src/table/table.cc`, `src/engine/table_cache.h`, `src/engine/table_cache.cc`, `src/engine/lookup.h`, `src/engine/lookup.cc`, `src/engine/database_read.cc` |
| 5.1 | Parallel subcompactions (`Options::max_subcompactions`, `PlanSubcompactions`, `RunParallelCompaction`) with zero-I/O user-key partitioning and atomic `VersionEdit` publication ([ADR-0098](../adr/0098-parallel-subcompactions.md)) | `include/modern_leveldb/options.h`, `src/engine/compaction.h`, `src/engine/compaction.cc`, `src/engine/database.h`, `src/engine/database.cc`, `src/engine/database_background.cc` |
| 5.2 | Prefix Bloom filters (`PrefixExtractor`, `PrefixBloom1` metaindex format, `BlockCache` metadata integration) and `ReadOptions::prefix_same_as_start` prefix-pruned scans (`InternalIterator::SeekPrefix`, [ADR-0099](../adr/0099-prefix-bloom-filters.md)) | `include/modern_leveldb/base/prefix_extractor.h`, `src/base/prefix_extractor.cc`, `include/modern_leveldb/options.h`, `src/table/full_filter.h`, `src/table/table_builder.cc`, `src/table/table.cc`, `src/engine/internal_iterator.h`, `src/engine/iterators.cc`, `src/engine/db_iterator.cc`, `src/engine/database.cc`, `src/engine/database_read.cc`, `src/api/database.cc` |
| 5.3 | Dynamic level bytes (`level_compaction_dynamic_level_bytes`, `ComputeLevelTargets`, `Compaction::output_level`) and `Clock`-driven background SSTable write `RateLimiter` (`background_write_rate_bytes_per_sec`, [ADR-0100](../adr/0100-dynamic-level-bytes-and-background-rate-limiter.md)) | `include/modern_leveldb/options.h`, `src/engine/rate_limiter.h`, `src/engine/rate_limiter.cc`, `src/engine/compaction_picker.h`, `src/engine/compaction_picker.cc`, `src/engine/compaction.h`, `src/engine/compaction.cc`, `src/engine/build_table.h`, `src/engine/build_table.cc`, `src/engine/flush.h`, `src/engine/flush.cc`, `src/engine/database.h`, `src/engine/database.cc`, `src/engine/database_background.cc`, `src/api/database.cc` |
| 5.4 | Lock-free `Database::GetApproximateSizes` (`Table::ApproximateOffsetOf`), exclusive-locked `DestroyDatabase`, and streaming offline `RepairDatabase` with `lost/` archival ([ADR-0101](../adr/0101-approximate-sizes-destroy-and-repair.md)) | `include/modern_leveldb/db.h`, `src/table/table.h`, `src/table/table.cc`, `src/engine/database.h`, `src/engine/database_read.cc`, `src/engine/maintenance.h`, `src/engine/maintenance.cc`, `src/api/database.cc` |
| 5.5 | Offline read-only `modern_leveldb_tool summary DIR...`, expanded Phase 4–5 fuzz/model/concurrent-stress verification, and `modern_leveldb_multicore_bench` ([ADR-0102](../adr/0102-offline-summary-expanded-verification-and-multicore-benchmarks.md)) | `src/diagnostics/summary_database.h`, `src/diagnostics/summary_database.cc`, `src/diagnostics/dump_command.cc`, `fuzz/database_fuzzer.cc`, `tools/run_fuzz.py`, `tests/model/database_model_test.cc`, `stress/concurrent_stress.cc`, `benchmarks/multicore_bench.cc`, `benchmarks/CMakeLists.txt` |
