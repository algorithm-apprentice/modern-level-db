# 11. Comparing Storage Engines and Transferring Designs

[Learning path](README.md)

This comparison uses the project's pinned Google LevelDB revision
`7ee830d02b623e8ffe0b95d59a74db1e58da04c5`, not the assumption that every
LevelDB release has identical capabilities.
Modern's current public headers and engine implementation are the other
side of the comparison.

The remaining feature suggestions below are **unapproved proposals**, not
API promises or implementation tasks. Adding one still requires a concrete
requirement, an ADR, and sequential development.

Prerequisites: the logical history in [lesson 01](01-the-engine-map.md),
read visibility in [lesson 06](06-reads-and-iterators.md), and the evidence
distinctions in [lesson 09](09-verification-and-performance.md).

## Define what the comparison is allowed to conclude

The problem is not to make two feature lists identical. It is to decide
whether a mechanism preserves a required contract, solves an actual need,
and earns its complexity under the relevant cost model.

Separate four claims before inspecting an implementation:

| Claim | Observable question | Evidence that does not establish it |
|---|---|---|
| Semantics | Do comparable histories and read views produce the required values/errors? | Matching method names |
| Representation | Can the other reader interpret these bytes and metadata? | Matching values in an in-memory test |
| Generated work | Which calls, copies, ownership operations, or barriers remain? | Similar pseudocode or object sizes |
| Workload outcome | Does fixed comparable work improve under stated policies? | A shorter isolated function or one favorable sample |

For a bounded semantic exercise, choose an ordered binary-key map, a stable
comparator, permitted operations, and read sequence S. Define the reference
answer as the last operation at or below S, with a deletion meaning absence.
Both engines must produce that answer for every tested history.

This supplies a reusable oracle, not a proof that every operation, failure
mode, and configuration of both engines is equivalent. Normalize only
incidental differences, such as diagnostic wording. Do not normalize away
promised result order, error status, or visibility.

For example, Native can emulate an ordered batch read by acquiring one
snapshot and performing Gets against it. Comparing Modern MultiGet against
uncoordinated latest Native Gets would instead compare different contracts:
a concurrent batch could fall between the Native calls. The missing
convenience API does not mean Native lacks snapshot visibility.

The same separation applies to format changes. A reader can ignore optional
filter metadata and still read the data correctly, while losing the filter's
exclusion benefit. Compatibility of data access and equivalence of work
are different claims.

## Derive a transfer decision

Start with the simplest implementation satisfying the chosen contract.
Then identify the remaining cost: source probes, bytes decoded, cache
misses, ownership operations, or durable barriers. Transfer the mechanism
only after stating which cost it removes and which new invariant it needs.

A cache policy can reduce hit maintenance while increasing misses.
A trusted decoder can remove repeated checks only after a checked boundary
proves validity for the object's whole immutable lifetime. A new filesystem
can expose identical method names while supplying weaker persistence.
Each is a counterexample to transferring a design by copying its interface.

Use four gates: required semantics, valid lifetime/failure assumptions,
bounded implementation cost, and independent evidence. A failed gate is a
reason to revise the design or retain the simpler baseline, not to invent
a favorable measurement.

## The core storage engine is already present

Modern is not missing the basic LSM pipeline:

| Capability | Pinned LevelDB | Modern LevelDB |
|---|---|---|
| Ordered binary keys and Put/Get/Delete | Yes | Yes, plus native half-open `DeleteRange(begin, end)` with fragmented range tombstones and compaction reclamation |
| Atomic Put/Delete batches | Yes | Yes (`Put`, `Delete`, `DeleteRange`), plus an explicitly exclusive batch path |
| Ordered one-sequence batch reads | No public MultiGet | Lock-free, bounded synchronous `MultiGet` with wait-free `PinnedTableCache`, SSTable/data-block coalescing, and on-demand worker pool |
| Snapshots and bidirectional iteration | Yes | Yes, with RAII child lifetimes, lock-free `SuperVersion` setup, min/max-heap merging, adaptive sequential readahead, `[lower, upper)` bounds, and `prefix_same_as_start` pruning |
| WAL, MANIFEST, CURRENT, SSTable formats | Yes | Compatible core formats with golden/differential tests, 64 MiB MANIFEST rotation, and optional `"modern_leveldb.range_del"` metablocks |
| Bloom and Ribbon filters | Legacy block-range layout, configurable policy | Built-in Legacy, persisted full-table (`FullBloom1`), 64-bit bit-sliced Ribbon (`FullRibbon1`), and `PrefixBloom1` prefix layouts; automatic reader detection |
| None/Snappy block compression | Yes | Yes |
| Zstd block compression | Yes | Yes |
| Leveled and seek-triggered compaction | Yes | Yes, plus dual Flush/Compaction channels, optional dynamic level bytes, parallel subcompactions, and clock-driven background rate limiting |
| Concurrent API callers and grouped writes | Yes | Yes, with 16-shard lock-free Arena, CAS concurrent SkipList MemTable, pipelined multi-core write groups, and bounded FIFO immutable queues (`max_write_buffer_number`) |
| Table/block caches and native mapped reads | Yes | Yes on admitted POSIX and Windows backends, with copied-read control and optional `cache_index_and_filter_blocks` |
| Block-cache replacement | Sharded LRU | Automatic remains LRU; explicit CLOCK is available through the checked options factory |
| Point-read table-reader reuse | Shared table-cache lookup | Same baseline, with optional bounded weak hints that default off |
| Public state/properties | Formatted string `GetProperty` | Typed owning `DatabaseStateSnapshot` (`GetState`) and lock-free cumulative `DatabaseStats` (`GetStats`); no arbitrary property strings |
| Storage-file diagnostics | `DumpFile` and `leveldbutil dump` | Versioned `modern_leveldb_tool dump` for WAL/MANIFEST/SSTable files and `summary` for closed database directories |
| Explicit lifecycle and manual flush | Destructor close; no public Flush | Explicit `Database::Close()` (surfaces WAL/sticky errors) and `Database::Flush()` |
| Approximate disk usage by key range | `GetApproximateSizes` | Lock-free `Database::GetApproximateSizes` (`Table::ApproximateOffsetOf`) |
| Manual range compaction | `CompactRange` | `Database::CompactRange(begin, end)` |
| Destroy and lossy repair helpers | `DestroyDB`, `RepairDB` | Exclusive-locked `DestroyDatabase` and streaming offline `RepairDatabase` with `lost/` archival |
| Public environment/cache/filter extension objects | Yes | Separate filesystem/clock/executor interfaces, a shared opaque block cache, `PrefixExtractor`, and built-in Bloom configuration |

Read-path and write-path baseline parity are recorded as complete in
[ADR-0053](../adr/0053-leveldb-read-path-parity.md) and
[ADR-0060](../adr/0060-leveldb-write-path-parity.md).
That does not mean identical performance on every workload or identical
source APIs.
[ADR-0091](../adr/0091-native-get-cost-model-parity.md) separately records
alignment of generated read work: pin transfers, view forwarding, complete-word
operations, and decoding of validated index handles. Algorithmic similarity
alone does not establish the same calls, ownership cost, or timing.

The full-table filter uses optional metadata, not a replacement for the core
SST format. Native can read its data while ignoring the unknown filter;
it does not receive the new exclusion benefit. See
[lesson 05](05-tables-filters-and-caches.md#bloom-filters) for the layout and
comparator-equality requirements.

## Intentional differences are not automatically gaps

Modern uses explicit expected-based errors, typed byte views, owned
comparators, and RAII snapshots/iterators.
Children can retain the engine after the original Database handle is
destroyed. Source/ABI compatibility with LevelDB is a non-goal.

Modern also retains named safety/durability differences, including default
WAL-creation namespace durability and explicit sticky uncertain-write
handling. Production table reads verify stored block checksums rather than
exposing LevelDB's per-read `verify_checksums` switch.

Filesystem, cache, clock, and executor injection are available through public
options, with supplied owners retained for the complete engine/child lifetime.
This is not a combined Env or arbitrary cache/filter plugin framework; see
[API reference](../reference/api-and-options.md#supplying-runtime-dependencies)
and [ADR-0079](../adr/0079-public-runtime-dependency-injection.md).

Snappy, Zstd, snapshots, Bloom filters, and compaction should not be proposed
as new features: they are already implemented.

## Prioritize learning value

For this project's educational purpose, a useful extension should make a
hidden invariant or transition observable without making the engine much
harder to understand. The operational boundaries below were added sequentially
under dedicated ADRs rather than copied wholesale as an unchecked checklist:

| Capability | Knowledge made visible | Delivered boundary |
|---|---|---|
| Public deterministic flush & close | WAL/memtable/table transitions, installation barriers, and surfaced close errors | `Database::Flush()` and `Database::Close()` ([ADR-0094](../adr/0094-architecture-remediation-representation-durability-and-packaging.md)) |
| Manual range compaction & subcompactions | Input selection, tombstone retention, key-range partitioning, and physical reclamation | `Database::CompactRange()` ([ADR-0094](../adr/0094-architecture-remediation-representation-durability-and-packaging.md)) and `Options::max_subcompactions` ([ADR-0098](../adr/0098-parallel-subcompactions.md)) |
| Approximate range disk sizes, destroy, and repair | Logical versus compressed physical space, exclusive directory locks, and lossy salvage boundaries | `Database::GetApproximateSizes()`, `DestroyDatabase()`, and `RepairDatabase()` ([ADR-0101](../adr/0101-approximate-sizes-destroy-and-repair.md)) |
| Cumulative runtime stats & offline DB summary | Lock-free operational counters vs offline MANIFEST/on-disk `.ldb` cross-checks | `Database::GetStats()` ([ADR-0096](../adr/0096-lockfree-iterators-range-bounds-and-runtime-stats.md)) and `modern_leveldb_tool summary` ([ADR-0102](../adr/0102-offline-summary-expanded-verification-and-multicore-benchmarks.md)) |

### Typed state inspection is now implemented

`Database::GetState` exposes per-level file counts/bytes, the published
sequence, explicit snapshot retention, write-queue depth, mutable/immutable
memtable arena reservations, protected output numbers, accepted background
work, and the recorded sticky error. `Database::GetStats` complements it with
lock-free cumulative counters for flushes, compactions, subcompactions,
rate-limiter wait time, `MultiGet` batches, and write backpressure.
Together they answer questions such as:

```text
Why did this write slow down?
Why did deleting half the keys not halve disk usage?
Why are old tables still present?
Did this workload leave maintenance debt?
```

Those facts are more useful to a learner than many tuning knobs. `GetState()`
is an owning on-demand snapshot, and `GetStats()` is a lightweight counter
snapshot—neither adds per-key instrumentation to single-key `Get()` or `Put()`.

Ordinary profiling reports and CPU capture remain available.
Fine-grained read diagnostics were retired under
[ADR-0076](../adr/0076-textbook-source-composition.md).
The production state API does not add expensive read instrumentation.

### Read-only storage diagnostics are now implemented

`modern_leveldb_tool dump` decodes canonical WAL, MANIFEST, and SSTable files
through existing production readers, and `modern_leveldb_tool summary` reads
`CURRENT`, replays the active MANIFEST offline, and cross-checks live table
numbers against on-disk `.ldb` files. They show escaped binary keys and values,
batch sequences, VersionEdit fields, visible table history, and missing/orphan
tables without opening the engine or acquiring `LOCK`.
This directly connects lessons 02, 04, and 05 without adding online engine
state.

Use the tool on a closed disposable database or an already consistent offline
copy. Blindly copying an actively changing database directory does not create a
consistent backup.
Encountered corruption remains a non-success result even when safe partial
text is available. The diagnostic tool is not restore input, a whole-file
verification certificate, or automatic repair (offline best-effort salvage is
instead exposed explicitly through `RepairDatabase`, which archives damaged or
superseded files under `lost/`).

### Operational maintenance boundaries are explicit

`Database::Flush()` exposes the deterministic flush barrier with explicit
blocking and error contracts, while `Database::Close()` stops new writes,
closes the active WAL, waits for background maintenance, and surfaces any close
or latched sticky error that a destructor cannot return.

`Database::CompactRange(begin, end)` flushes first, rejects `begin > end` with
`InvalidArgument`, and compacts overlapping ranges level by level without
starving behind background compaction. Neither `Flush()` nor `CompactRange()`
can promise immediate deletion of old files still pinned by live snapshots or
iterators.

### Cache capacity is a budget

Capacity is already configurable through the shared public cache factories.
The checked options factory also selects LRU or CLOCK; Automatic remains LRU.
The retained block charge is not RSS: pinned blocks, mapped pages, table
metadata (unless budgeted via `Options::cache_index_and_filter_blocks`),
memtables, and allocator/cache metadata complicate a hard-memory
claim. A policy with cheaper hit maintenance can still lose through a worse
miss pattern. Do not turn the explicit CLOCK or reader-reuse options into
default recommendations without the relevant workload evidence.

## Features to defer

| Feature | Reason to defer for the current learning scope |
|---|---|
| Live checkpoint/backup | Requires a consistent hard-link/WAL boundary across live writes; not a primitive in the pinned LevelDB DB API |
| Additional Windows platforms and storage | Native x64/MSVC local-NTFS opening, LevelDB-aligned mappings, diagnostics, benchmarks and profiling are implemented; strict namespace durability, other architectures/toolchains and non-NTFS/network storage remain outside the admitted scope |
| Transactions, column families, merge operators | Expand the storage model and are explicit current non-goals |
| TTL and range deletion (`DeleteRange`) | Add visibility/retention semantics across memtables, SSTables, and compaction, not just convenience methods |
| Pipelined/concurrent memtable writes or asynchronous writes | Introduce multi-stage write ordering, concurrent skip-list publication, and shutdown complexity; evaluate only after measured write-path bottlenecks |
| Partitioned index/filter blocks | Adds two-level metadata layout complexity beyond whole-table cached index/filter blocks |
| SQL, replication, remote storage | Change the product category rather than illuminate this small embedded engine |

For performance work, prefer a measured, bounded investigation.
The retained production `mixed50` regression in
[ADR-0060](../adr/0060-leveldb-write-path-parity.md) is an example of a valid
research question, not a reason to invent another feature or discard
unfavorable measurements.

## A useful next-step sequence

For study, finish the learning path and existing labs first.
If extending the engine afterward, start from measured benchmark/profiling
evidence or one bounded invariant (for example, a live checkpoint boundary,
offline whole-DB verification, or range tombstones) rather than implementing
every row above simply to match an API checklist.

The decision rule remains [need-driven simplicity](../adr/0010-need-driven-simplicity.md):
identify the caller, invariant, lifetime, failure model, and verification
before adding a capability.

## Exercises: compare contracts before copying mechanisms

1. **Classify:** "the bytes match," "the snapshot results match," "the
   wrapper is inlined," and "the workload is faster" belong to which four
   claims above? Which implications are invalid?
2. **Counterexample:** put two keys in one atomic batch between two latest
   Gets. Explain why comparing those Gets with a one-sequence MultiGet can
   report a false compatibility failure.
3. **Derive:** design a test for a reader that ignores an unknown optional
   filter. Separate successful data reads from saved I/O.
4. **Transfer:** propose moving the installation protocol to a remote store.
   State the required name, content, selection, and failure guarantees
   without assuming that a method called `Sync` supplies them.
5. **Design:** choose one proposed feature below the core capability table.
   Specify a caller, an invariant made visible, a counterexample, and the
   smallest independently testable boundary. Explain why adding a knob is
   not itself the learning outcome.

<details>
<summary>Answer checks and design rubric</summary>

1. Representation, semantics, generated work, and workload outcome.
   None alone establishes all the others.
2. The first Get can observe the old batch boundary and the second the new
   one. That mixed pair is legal for separate latest reads, not evidence
   that either engine violated atomic publication.
3. Use matching comparator semantics and literal compatible table contents.
   Check present and absent queries with and without the optional filter.
   Instrumented reads can demonstrate saved probes; correct results alone
   cannot.
4. Define which acknowledged objects and selectors survive which failures,
   plus atomicity and ordering assumptions. Object replacement and eventual
   visibility do not automatically implement a local directory barrier.
5. A valid design names observable completion and errors, retained resources,
   and a rejecting test. Prefer one explicit contract over an unchecked
   checklist of upstream methods.

</details>

## Comparison sources

- [Pinned LevelDB database API](https://github.com/google/leveldb/blob/7ee830d02b623e8ffe0b95d59a74db1e58da04c5/include/leveldb/db.h)
- [Pinned LevelDB options](https://github.com/google/leveldb/blob/7ee830d02b623e8ffe0b95d59a74db1e58da04c5/include/leveldb/options.h)
- [Modern database API](../../include/modern_leveldb/db.h)
- [Modern options](../../include/modern_leveldb/options.h)
- [Internal engine and existing flush barrier](../../src/engine/database.h)
- [Read-diagnostic retirement](../adr/0076-textbook-source-composition.md)
- [Platform support and durability](../reference/platform-support-and-durability.md)
