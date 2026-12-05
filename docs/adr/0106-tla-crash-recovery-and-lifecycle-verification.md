# ADR-0106: TLA+/TLC Crash-Safety, Lifecycle Deadlock-Freedom, and C++ Trace Validation

- Status: Implemented
- Date: 2026-12-05

## Context

Modern LevelDB coordinates two high-risk protocol families above individual
lock-free primitives and binary codecs:

1. **Two-plane POSIX crash consistency across WAL, SSTables, MANIFEST, CURRENT,
   and obsolete-file GC** (`src/metadata/version_set.cc`,
   `src/engine/database_write.cc`, `src/engine/database_background.cc`,
   `src/engine/recovery.cc`, `src/engine/flush.cc`): file-byte durability
   (`Sync()`) and namespace durability (`SyncDirectory()`, `RenameFile()`) are
   separate failure boundaries, and uncertain metadata persistence failures must
   latch `sticky_error_` to forbid premature reclamation.
2. **Multi-lane engine lifecycle and condition-variable coordination**
   (`src/engine/write_path.cc`, `src/engine/database_write.cc`,
   `src/engine/database_background.cc`, `src/engine/database.cc`): concurrent
   `WriteQueue` leader/follower stalls, dual-lane `FlushImmutable` and
   `BackgroundCompaction`, deeper-level flush gating
   (`flush_committing_deeper_level_`), `CompactRange` manual compaction waiting,
   `VersionSet::LogAndApply` manifest serialization, and `Close()` shutdown
   draining must remain free of mutual-exclusion bugs, missed wakeups,
   starvation, and deadlocks.

## Decision

Add executable **TLA+ / TLC 2.19** (`tla2tools-v1.7.4.jar`, pinned by SHA-256)
specifications, real C++ engine trace validation, and CI gating in
`formal/tla/`:

- **`formal/tla/CrashRecovery.tla` (`CrashRecovery.cfg`)**: Exhaustively checks
  5,788 distinct states (12,653 generated, depth 22, 100% action coverage across
  WAL writes, memtable rotations, SSTable flushes, MANIFEST appends & rotations,
  atomic `CURRENT` installs, compaction rewrites, uncertain metadata failures,
  pinned-version releases, `RemoveObsoleteFiles`, and instantaneous power-loss
  crashes), proving `Inv_NoMissingManifest`, `Inv_NoDanglingTableReference`,
  `Inv_NoAckedWriteLoss`, and `Inv_LiveTablesNeverUnlinked`.
- **`formal/tla/EngineLifecycle.tla` (`EngineLifecycle.cfg`)**: Exhaustively
  checks 4,496 distinct states (14,551 generated, depth 21) and 5 temporal
  liveness branches (22,480 product states) across 3 concurrent writers, dual-lane
  flush and compaction, manual `CompactRange`, and `Close()`, proving
  `Inv_SingleCompaction`, `Inv_NoDeeperFlushCompactionOverlap`,
  `Inv_ManifestOwnership`, deadlock freedom, `Prop_WritersEventuallyFinish`,
  `Prop_ManualEventuallyFinishes`, and `Prop_CloseEventuallyCompletes`.
- **C++ engine-to-TLA+ trace validation (`formal/tla/trace_emitter.cc` +
  `formal/tla/CrashRecoveryTrace.tla`)**: Builds against the real
  `modern_leveldb` static library via `formal/tla/CMakeLists.txt`, runs a real
  `DatabaseEngine` through synchronous writes, memtable rotations, SSTable
  flushes, MANIFEST rotations (`max_manifest_file_size = 1`), automatic L0
  compaction, obsolete-file GC, and simulated power-loss crash recovery, emits
  all 133 real filesystem events into `TraceData.tla`, and verifies via TLC that
  every barrier precondition (`TEMP_NOT_SYNCED_BEFORE_CURRENT_RENAME`,
  `MANIFEST_BYTES_NOT_SYNCED_BEFORE_CURRENT_RENAME`,
  `MANIFEST_DIR_NOT_SYNCED_BEFORE_CURRENT_RENAME`,
  `TABLE_NOT_DURABLE_BEFORE_MANIFEST_SYNC`, `ACTIVE_MANIFEST_UNLINKED`) holds
  across the entire real execution trace.
- **5 negative fault-injection self-tests (`formal/tla/run.sh --self-test`)**:
  Verifies TLC catches missing `SyncDirectory` before `CURRENT` rename, GC
  ignoring `sticky_error_`, deeper-level flush overlapping active compaction,
  `Close()` circular-wait deadlock, and a corrupted filesystem trace.
- **CI integration**: Add `formal-tla` job to `.github/workflows/ci.yml`
  (`ubuntu-24.04`, cached SHA-256-pinned `tla2tools-v1.7.4.jar`) running
  `bash formal/tla/run.sh --self-test` on every full CI run.

## Consequences

- Every PR and push to `main` formally verifies crash consistency, dual-lane
  deadlock freedom and liveness, and conformance of real `DatabaseEngine`
  filesystem traces against the TLA+ crash model, with zero changes to
  production `src/` or `include/` hot paths.
