# ADR-0102: Offline Database Summary Diagnostics, Expanded Verification, and Multi-Core Benchmarks

- Status: Implemented
- Date: 2026-12-04

## Context

Following Phases 5A–5D ([ADR-0098](0098-parallel-subcompactions.md)–[ADR-0101](0101-approximate-sizes-destroy-and-repair.md)),
three operational, verification, and measurement gaps remained:

1. **Offline directory summary**: `modern_leveldb_tool dump` decoded individual
   WAL, MANIFEST, and SSTable files, but operators lacked a single read-only
   offline command to inspect a closed database directory's active `CURRENT` /
   `MANIFEST` counters, per-level live file counts and bytes, and on-disk
   missing/orphan SSTable anomalies without acquiring `LOCK` or depending on
   the engine layer.
2. **Continuous verification of Phase 4–5 features**: The libFuzzer database
   harness (`fuzz/database_fuzzer.cc`), seeded model oracle
   (`tests/model/database_model_test.cc`), and concurrent stress runner
   (`stress/concurrent_stress.cc`) did not yet exercise parallel subcompactions,
   prefix Bloom filters / prefix-pruned scans, bounded scans, CLOCK block cache,
   dynamic level bytes, `MultiGet`, `GetApproximateSizes`, or `RepairDatabase`.
3. **Multi-core scaling measurement**: The comparative `db_bench` harness
   measures single-threaded write/read/scan parity against upstream LevelDB
   under a frozen JSON schema (`tools/check_benchmark.py`); a separate
   multi-core benchmark was needed to measure multi-threaded `Get`, batched
   `MultiGet`, prefix-pruned scans, and mixed RW + parallel subcompactions
   without altering `db_bench`'s schema.

## Decision

1. **Offline read-only summary (`modern_leveldb_tool summary DIR...`)**:
   - Add `SummarizeDatabase` (`src/diagnostics/summary_database.{h,cc}`) and
     wire `summary DIR...` into `RunDiagnosticTool` / `RunNativeDiagnosticTool`
     (`src/diagnostics/dump_command.cc`) alongside `dump FILE...`.
   - Remains strictly read-only, acquires no `LOCK`, and respects the 8-layer
     DAG (`diagnostics` depends only on `metadata`, `wal`, `format`, `platform`,
     `base` — never `engine`).
   - Replays the active `MANIFEST` named by `CURRENT` via `WalReader` +
     `VersionEdit::Decode` (working offline for any comparator name, including
     custom comparators), guards against oversized `CURRENT` and `uint64_t`
     live-byte overflow, cross-checks live table numbers against on-disk `.ldb`
     files to report `missing_tables` and `orphan_tables`, and emits version-1
     escaped text lines matching `dump`'s exit-status and broken-pipe rules.
2. **Expanded fuzz, model, and concurrent stress verification**:
   - Expand `fuzz/database_fuzzer.cc` and `tools/run_fuzz.py` seeds to vary
     `BlockCachePolicy::Clock`/`Lru`, `cache_index_and_filter_blocks`,
     `PrefixExtractor`, `dynamic_level_bytes`, and `max_subcompactions`, and to
     exercise bounded/prefix-pruned iterators, synchronous `MultiGet`,
     `GetApproximateSizes`, and `CURRENT`-loss `RepairDatabaseEngine` against
     the reference map model.
   - Add `DatabaseModelTest.MatchesModelWithPhase5FeaturesAndRepair` in
     `tests/model/database_model_test.cc` covering CLOCK cache, dynamic level
     bytes, `max_subcompactions = 4`, `PrefixExtractor`, rate limiting,
     `MultiGet`, prefix-pruned and bounded scans, `GetApproximateSizes`,
     `CompactRange`, and offline `RepairDatabase`.
   - Expand `stress/concurrent_stress.cc` to exercise `prefix_extractor`,
     `max_subcompactions = 2`, `level_compaction_dynamic_level_bytes = true`,
     concurrent snapshot `MultiGet`, bounded prefix-pruned scans, and concurrent
     `GetApproximateSizes` alongside concurrent atomic batch writers while
     preserving all existing CLI and artifact contracts.
3. **Dedicated multi-core benchmark (`modern_leveldb_multicore_bench`)**:
   - Add `benchmarks/multicore_bench.cc` (built under
     `MODERN_LEVELDB_BUILD_BENCHMARKS`) measuring 1-thread vs N-thread `Get`
     scaling, concurrent `MultiGet`, present vs missing prefix-pruned scans,
     and mixed RW + parallel subcompactions with full read verification and
     structured JSON output, plus CTest `benchmark.multicore_smoke`.
4. **CI execution efficiency, redundancy elimination, and macOS queue de-congestion**:
   - Add PR `concurrency` cancellation (`cancel-in-progress` on `pull_request`,
     never on `main`), replace hardcoded `--parallel 2` builds with full-core
     `cmake --build --parallel`, and enable `ctest --parallel 4` on non-timing
     suites (`unit`, `coverage`, `asan`, `tsan`, `compatibility`,
     `windows-compatibility`).
   - Run nested `cmake.*` packaging/consumer sub-builds in Release `unit` jobs
     only (Debug `unit` runs `-L unit`), eliminating 3× redundant nested CMake
     builds per PR while preserving full Debug and Release C++ test coverage on
     Linux, macOS, and Windows.
   - Run `tsan` on `ubuntu-24.04` with LLVM 19 `clang-19` (natively supporting
     Linux ASLR without weakening host ASLR, refining
     [ADR-0041](0041-engine-hardening-gates.md)'s macOS workaround), building
     and testing `modern_leveldb_unit_tests`, `modern_leveldb_public_api_tests`,
     and `modern_leveldb_model_tests` while excluding single-threaded
     `alloc_hook`/`codec_unit`/`script`/`tool`/`cmake` targets (whose global
     `operator new` overrides conflict with static Linux TSan runtime and do
     not exercise concurrency).

## Consequences

- Operators gain zero-lock offline directory health inspection (including
  missing/orphan table detection) across POSIX and Windows Unicode paths.
- Every Phase 4–5 engine feature is continuously exercised under libFuzzer,
  ASan/UBSan, TSan, model testing, and multi-core benchmark smoke checks
  without changing `db_bench`'s comparative schema or violating the 8-layer DAG.
