# ADR-0104: GenMC Weak-Memory Formal Verification of Lock-Free Concurrency Protocols

- Status: Implemented
- Date: 2026-12-05

## Context

Modern LevelDB relies on six custom lock-free / atomic C++23 concurrency
protocols on its hot read, cache, and teardown paths:

1. `TableCache::ReuseShard` (`src/engine/table_cache.{h,cc}`)
2. `SuperVersion::PinnedTableCache` (`src/engine/super_version.{h,cc}`)
3. `SuperVersionCache` Dekker `Acquire`/`Release`/`Install`/`SweepIdle` and
   `~ThreadSlotRegistry`/`Shutdown` synchronization (`src/engine/super_version.cc`)
4. `DatabaseEngine::MultiGet` waiter-bit `HelperCompletion` (`src/engine/database_read.cc`)
5. `ClockBlockCache` optimistic pin / erase / second-chance eviction protocol
   (`src/table/clock_block_cache_protocol.h`, `src/table/clock_block_cache.cc`)
6. `SkipList` single-writer / concurrent-reader publication (`src/memory/skiplist.h`)

Dynamic testing and ThreadSanitizer (`tsan`) inspect only the specific schedules
observed on the host CPU (predominantly x86-64 TSO). They cannot prove the
absence of rare weak-memory reorderings (e.g., store buffering on ARM64 / Apple
Silicon, missing release-acquire edges, or narrow teardown use-after-free
windows).

## Decision

Add stateless weak-memory model checking via **GenMC v0.17.0** (LLVM 18.1.3)
under the full C++23 **RC11** memory model (`--rc11`, which strictly subsumes
SC, x86 TSO, ARM64, POWER, and RISC-V) in `formal/genmc/`:

- **13 independent formal verification scenarios across all 6 protocols**
  (`formal/genmc/run.sh`):
  - `reuse_shard_check.cc` (2 scenarios): capacity saturation monotonicity and
    terminal generation closure before `UINT64_MAX`.
  - `pinned_table_cache_check.cc` (3 scenarios): 3-thread cold race, error
    `ClaimRollback` recovery, and 3-way hash-collision slot uniqueness.
  - `super_version_dekker_check.cc` (3 scenarios): Dekker `Release()` vs
    `Install()`/`SweepIdle()`, `~ThreadSlotRegistry()` `teardown_mutex` vs
    `Shutdown()` + immediate `TableCache` destruction, and full
    `Acquire()`/`Release()` vs `Install()` lifecycle.
  - `helper_completion_check.cc` (2 scenarios): 2-helper normal completion +
    idempotent `Wait()` and `DropUnsubmitted()` unwind, both executing
    immediate `std::free()` after `Wait()` so GenMC's UAF detector proves zero
    stack use-after-return.
  - `clock_block_cache_protocol_check.cc` (2 scenarios): 2-reader `Erase` +
    `ErasedClaim` + slot reuse and 2-reader CLOCK second-chance `Visited`-clear
    + `LiveClaim` + slot reuse.
  - `skiplist_check.cc` (1 scenario): writer growing height `1 -> 2 -> 3`
    concurrently with forward and seek/reverse readers.
- **8 negative bug-injection self-tests (`--self-test`)**: Every harness
  includes deliberate weak-memory or teardown bug macros (`-DGENMC_INJECT_*`)
  verified to fail under GenMC, proving non-vacuity and sensitivity.
- **CI integration**: Add `formal-genmc` job in `.github/workflows/ci.yml`
  (Ubuntu 24.04, cached GenMC `v0.17.0` pinned to commit
  `29b03a66402c4453fc77901ef3be90bb55707cd4`) running
  `bash formal/genmc/run.sh --self-test` on every full CI run.

## Consequences

- Every PR and push to `main` exhaustively verifies 5,000+ distinct RC11
  weak-memory executions across all six core concurrency protocols in ~5 seconds
  (after GenMC binary cache warm), catching weak-memory ordering, ABA, Dekker,
  and teardown UAF regressions deterministically before merge.
- Production `src/` and `include/` code require zero runtime changes or
  verification dependencies.
