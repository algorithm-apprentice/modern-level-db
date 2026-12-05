# API and Options

[User reference](README.md)

The public facade is move-only and RAII-owned. Fallible operations return
`Result<T>` or `Status`; normal storage errors are values rather than
exceptions.

## Database operations

| Operation | Contract |
|---|---|
| `Database::Open` | Opens or creates one owned database directory |
| `Put` / `Delete` | Applies one update, optionally with a WAL sync |
| `DeleteRange` | Atomically deletes all keys in the half-open interval `[begin, end)` (`begin >= end` is a no-op) with MVCC snapshot isolation and bottommost compaction space reclamation ([ADR-0108](../adr/0108-delete-range-and-fragmented-range-tombstones.md)) |
| `Write` | Copies and atomically applies a `WriteBatch` (supporting `Put`, `Delete`, and `DeleteRange`) |
| `WriteExclusive` | Exclusively borrows a batch during the call; no concurrent access to that batch |
| `Get` | Returns presence plus reusable or owning value output |
| `MultiGet` | Evaluates a batch of keys at one consistent sequence using sorted SSTable/data-block coalescing and a bounded read worker pool |
| `NewIterator` | Creates an initially invalid bidirectional iterator |
| `GetSnapshot` | Returns an RAII visibility pin |
| `GetState` | Returns an owning, no-I/O snapshot of LSM and maintenance state |
| `GetStats` | Returns cumulative, lock-free maintenance, batch-read, and write-backpressure counters |
| `GetApproximateSizes` | Estimates approximate on-disk SSTable bytes for each half-open `KeyRange` `[start, limit)` without reading data blocks or re-caching evicted index blocks |
| `Flush` | Forces the active memtable to flush to an immutable SSTable |
| `CompactRange` | Runs bounded manual compaction across overlapping levels for `[begin, end]` |
| `Close` | Explicitly closes the WAL, drains background maintenance, and surfaces any close or latched sticky error; the directory lock is released once all live child handles are destroyed |

Free operational functions `DestroyDatabase(options, directory)` and
`RepairDatabase(options, directory)` (also declared in
[`db.h`](../../include/modern_leveldb/db.h)) acquire the exclusive `LOCK` file
(returning `Busy` while a database is open). `DestroyDatabase` removes
recognized database files without touching unrecognized user files and removes
the directory when empty (succeeding idempotently if missing). `RepairDatabase`
converts surviving WAL batches, scans/salvages intact, filter-damaged, or
partially readable SSTables, merges overlapping key ranges into strictly
disjoint Level 1 SSTables, installs a fresh `MANIFEST` and `CURRENT`, and
archives superseded or damaged files under `directory / "lost"` with unique
names. See [ADR-0101](../adr/0101-approximate-sizes-destroy-and-repair.md).

`GetState()` returns a `DatabaseStateSnapshot`, an independent point-in-time
value that remains valid after later database activity or destruction.
Its fields can be modified without affecting the database. Unlike the
`Snapshot` returned by `GetSnapshot()`, it does not pin read visibility and
cannot be supplied through `ReadOptions`.

An iterator is initially invalid. Call `SeekToFirst`, `SeekToLast`, or `Seek`
before reading it; `key()` and `value()` require `valid()==true`. Their
`ByteView` values remain valid only until the iterator moves or is destroyed.
Do not operate on one iterator concurrently from several threads.

Keep a snapshot alive for every read that names it, and do not move or destroy
it concurrently with those reads. `Database`, `Iterator`, and `WriteBatch`
operations reject their moved-from state; a moved-from snapshot is rejected
when supplied through `ReadOptions`.

### Write completion and uncertain failures

A successful non-sync write waits for the complete WAL record to be submitted
and the complete batch to become visible. `WriteOptions::sync=true` additionally
requires the WAL content barrier; neither mode overrides the backend's
[namespace durability boundary](platform-support-and-durability.md).

An uncertain commit or maintenance failure stops new writes, background-task
admission, and obsolete-file selection. Already-admitted work can finish its
safe completion obligations. A failed write can appear in full after recovery;
failure is not a promise that no bytes reached storage.

Allocation and user-callback exceptions retain the ordinary throwing model.
`Error` uses an 8-byte intrusive reference-counted immutable payload
(`sizeof(Status) == 16`), so copying an error into a returned value or
`GetState()` is unconditionally `noexcept` and allocation-free. The terminal
state itself does not require a new allocation: if constructing a detailed
error fails under allocation exhaustion, an immortal static `Aborted` fallback
diagnostic remains latched. Close and reopen through normal recovery rather
than continuing writes on an uncertain owner.

Calling `Database::Close()` explicitly stops new writes, closes the active WAL,
waits for scheduled background work to finish, and surfaces any WAL close
failure or previously latched sticky error; the directory lock is released once
all live `Snapshot` and `Iterator` handles retaining the database state are
destroyed. Subsequent operations on an explicitly closed handle return an error;
`~Database()` still performs best-effort cleanup if `Close()` was not called. `Database::Flush()` forces a
memtable rotation and waits until that immutable memtable is durably installed.
`Database::CompactRange(begin, end)` flushes first, rejects `begin > end` with
`InvalidArgument`, and compacts overlapping ranges level by level without
starving behind background compaction.

The protocol deliberately assumes that the 56-bit sequence space is not
exhausted in practical operation, matching pinned LevelDB. Exhaustion is not
a promised runtime `Aborted` or replay `Corruption` condition. This premise
does not relax checked batch framing or replay sequence ordering.

## `Options`

| Field | Default | Meaning |
|---|---:|---|
| `comparator` | null | Uses the bytewise comparator; a custom shared comparator is retained |
| `create_if_missing` | `false` | Create an absent database |
| `error_if_exists` | `false` | Reject opening an existing database |
| `write_buffer_size` | 4 MiB | Soft memtable arena-memory threshold |
| `max_file_size` | 2 MiB | Target compaction output size |
| `max_open_files` | 1000 | Database open-file budget before non-table reservations |
| `allow_mmap_reads` | `true` | Permit exact-size immutable table mappings |
| `block_size` | 4 KiB | Approximate uncompressed data-block size |
| `block_restart_interval` | 16 | Keys between full-key restart entries |
| `bloom_bits_per_key` | 10 | Filter density; explicit `std::nullopt` disables filters |
| `compression` | Snappy | None, Snappy, or Zstd |
| `zstd_compression_level` | 1 | Zstd level in the supported -5 through 22 range |
| `sync_wal_creation` | `true` | Sync the initial empty WAL and request the backend namespace barrier before it accepts writes; later rotation requests the namespace barrier |
| `allow_weak_namespace_durability` | `false` | Required for the owned native Windows backend |
| `file_system` | null | Retain and use a supplied filesystem instead of creating a native backend |
| `block_cache` | null | Retain a supplied decoded-block cache instead of creating an 8 MiB cache |
| `clock` | null | Retain a supplied monotonic clock instead of using the system clock |
| `executor` | null | Retain a supplied executor instead of creating separate Flush and Compaction serial workers |
| `bloom_filter_layout` | Automatic | Full-table filtering for the known bytewise comparator; explicit `BlockBased`, `FullTable`, or `Ribbon` (`FullRibbon1`, ~22-26% smaller filters) selects the writer layout; readers auto-detect all three ([ADR-0109](../adr/0109-range-scan-and-ribbon-filter-optimizations.md)) |
| `reuse_table_readers` | `false` | Bounded weak point-read hints; false preserves ordinary table-cache maintenance |
| `max_write_buffer_number` | `2` | Total write-buffer count (1 active mutable memtable plus queued immutables flushed FIFO); clipped to 2 through 64 |
| `cache_index_and_filter_blocks` | `false` | Store heap-allocated SSTable index and filter blocks inside `block_cache` (subject to eviction) rather than pinning them inline per open `Table` |
| `max_subcompactions` | `1` | Maximum parallel subcompaction workers per rewrite compaction; clipped to 1 through 16 |
| `prefix_extractor` | null | Optional `PrefixExtractor` (`NewFixedPrefixExtractor` / `NewCappedPrefixExtractor` or custom) for SSTable prefix Bloom filters and `ReadOptions::prefix_same_as_start` scans |
| `level_compaction_dynamic_level_bytes` | `false` | Dynamically scales L1..L(n-1) targets backward from L6 and compacts L0 directly into the active base level |
| `max_bytes_for_level_base` | 10 MiB | Base non-zero level byte budget; clipped to 1 MiB through 10 GiB |
| `max_bytes_for_level_multiplier` | `10.0` | Geometric byte-budget multiplier between levels; clipped to 2.0 through 100.0 (non-finite falls back to 10.0) |
| `background_write_rate_bytes_per_sec` | `0` | Aggregate background SSTable write ceiling (bytes/sec) paced via `clock`; 0 disables rate limiting (WAL writes are never throttled) |

The engine clips `max_open_files` to 74 through 50,000,
`write_buffer_size` to 64 KiB through 1 GiB, `max_file_size` to 1 MiB through
1 GiB, `block_size` to 1 KiB through 4 MiB, `max_write_buffer_number` to 2
through 64, `max_subcompactions` to 1 through 16, `max_bytes_for_level_base` to
1 MiB through 10 GiB, and `max_bytes_for_level_multiplier` to 2.0 through 100.0
(non-finite values fall back to 10.0). Unsupported compression
values, invalid Zstd levels, and invalid table/filter settings return explicit
errors. See [`options.h`](../../include/modern_leveldb/options.h) for public
types and defaults.

`write_buffer_size` is measured using memtable arena reservations, including
per-block pointer accounting. It is not exact payload size or a hard allocation
cap; one write group can exceed the threshold.

Reader reuse uses one fixed 64-slot weak hint array per thread across cache
instances, not permanent file pins. Each fallback retains the ordinary table
cache pin through the read. Explicit evictions return shard capacity through
`ReuseShard::RecordEvict` while invalidating stale hints, so long-running
resident workloads across normal flushes and compactions do not permanently
close the hint gate; only genuine over-capacity open pressure disables hints.
Skipping promotions can change the initial pressure-handoff victim, so this
is not exact LRU-history preservation. Iterator and maintenance pins retain
their existing mapping/lifetime contracts. Ownership is selected once: disabling
reuse selects Unique ownership; enabling it selects Shared ownership even after
a pressure gate closes. Keep the default `false` unless the workload benefits.
Matched resident concurrent reads improved, but constrained-open-file reads
included repeatable losses, and disabled controls did not establish universal
performance neutrality. See
[ADR-0087](../adr/0087-bounded-table-reader-reuse.md).

## Supplying runtime dependencies

The four dependency fields are independent `shared_ptr` values. Opening copies
or moves those owners into the database's retained state. Iterators and
snapshots retain that state too, so supplied services can safely outlive the
original `Database` handle without requiring the caller to keep another owner.
The engine closes before those retained owners are released. Sharing protects
lifetime, not the thread safety of a custom implementation.

The public contracts are
[`file_system.h`](../../include/modern_leveldb/file_system.h),
[`clock.h`](../../include/modern_leveldb/clock.h), and
[`background_executor.h`](../../include/modern_leveldb/background_executor.h).
Implementations can derive from these interfaces. `CreateDefaultFileSystem`
returns an admitted native backend that a wrapper can delegate to; its returned
exclusive owner can also be moved into `Options::file_system`.

An injected filesystem controls its own mapping, admission, and durability
policy. `allow_mmap_reads` and `allow_weak_namespace_durability` configure the
default backend, not a replacement backend. All returned file handles must
be destroyed before their backend.

An executor must accept work for deferred, exactly-once eventual execution,
including during database shutdown. It must never run work inline in
`Schedule`; a failed or throwing schedule must not retain or execute it.
Do not destroy a database while blocking the only event loop that can run its
accepted work. The engine waits for its tasks but does not stop a supplied
executor that other owners may still use.

Create an opaque block cache through
[`block_cache.h`](../../include/modern_leveldb/block_cache.h):

```cpp
modern_leveldb::Options options;
options.block_cache = modern_leveldb::CreateBlockCache(16 * 1024 * 1024);
auto second_database_options = options;
```

Both option sets share the same cache budget; table-specific namespace IDs
keep entries from different databases distinct. Capacity is an eviction
target, not an exact memory cap, and pinned entries can postpone eviction.
Zero capacity disables cache retention. `BlockCacheCharge` observes retained
block charges, not total process or allocator memory. Private decoded blocks
and custom eviction-policy plugins are not part of this public interface.

`CreateBlockCacheWithOptions(const BlockCacheOptions&)` additionally selects a
built-in policy. Its options contain `capacity` (default zero) and `policy`
(`Automatic`, `Lru`, or `Clock`, default Automatic). Unlike the capacity-only
factory, it returns `Result<shared_ptr<BlockCache>>`: check the result before
assigning its owner to `Options::block_cache`. An unknown policy returns
InvalidArgument; allocation failures retain the ordinary throwing model.
The distinct function name keeps existing capacity calls, including
`CreateBlockCache({})` and function-address uses, unambiguous.

Automatic currently selects LRU, including the cache created when no owner is
supplied. Explicit CLOCK uses bounded reference-bit replacement and optimistic
pin acquisition instead of ordinary LRU hit/release maintenance. Contention or
index refresh may decline a cache hit; the database then performs its normal
checked table read, not a missing-key result. Existing leases remain valid
across replacement/eviction. CLOCK is not a strict RSS limit or a promise of
better hit rates on every access pattern. See
[ADR-0088](../adr/0088-read-efficient-clock-block-cache.md).
Production measurements support a workload-dependent resident-read option,
not a default switch: pressured concurrent reads and hot/scan/shift traces
include repeatable losses. Keeping Automatic on LRU preserves policy, not a
promise of identical facade cost; the original/LRU/CLOCK controls are retained
in that ADR.

## Read and write options

`ReadOptions` selects an optional live snapshot, whether newly read blocks
may enter the block cache, and optional half-open iterator bounds
`[iterate_lower_bound, iterate_upper_bound)` (inclusive lower bound, exclusive
upper bound). Existing cache hits, the table cache, and the OS cache remain
available when `fill_cache=false`. `Database::NewIterator` copies any supplied
bounds into owned iterator storage (so caller bound buffers need only outlive
the `NewIterator` call), prunes non-overlapping L0 and L1+ SSTables before
building child iterators, and treats `lower >= upper` as an empty range. Bounds
are ignored by `Get` and `MultiGet`. Setting `prefix_same_as_start=true`
requires `Options::prefix_extractor` (otherwise `NewIterator` returns
`InvalidArgument`), restricts `Seek()` and subsequent `Next()`/`Prev()` steps to
keys sharing an in-domain seek target's prefix, and prunes open SSTables via
`PrefixBloom1` before iterator index or data-block seeks; out-of-domain seeks,
`SeekToFirst()`, and `SeekToLast()` preserve total-order scanning. Setting
`readahead_size` configures an explicit per-iterator sequential readahead
window in bytes for non-mapped SSTable scans; leaving `readahead_size = 0`
enables automatic exponential readahead (`8 KiB` up to `256 KiB` after two
consecutive adjacent non-cached block reads, resetting on `Seek*`/`Prev()` and
bypassed for zero-copy mmap or `BlockCache` hits). See
[ADR-0096](../adr/0096-lockfree-iterators-range-bounds-and-runtime-stats.md),
[ADR-0099](../adr/0099-prefix-bloom-filters.md), and
[ADR-0109](../adr/0109-range-scan-and-ribbon-filter-optimizations.md).

`WriteOptions::sync=true` flushes the committed WAL contents before the write
is acknowledged. It does not turn the whole database into a transaction and
does not strengthen a backend's namespace guarantee.

### Bounded owning batch reads

`OwningReadResult` names the existing owning Get result:
`Result<optional<vector<byte>>>`. `Database::MultiGet` returns
`Result<vector<OwningReadResult>>`, preserving exact input order and duplicates.
An empty optional is missing/deleted; an engaged empty vector is an empty
stored value. Per-key Io/Corruption remains that entry's error, not absence.
Preparation errors such as a moved database, invalid concurrency or a
foreign/moved snapshot use the outer Result.

`MultiGetOptions` contains `read_options` and `max_concurrency`, default four,
accepted from one through sixteen. Every nonempty batch pins one `SuperVersion`
for the whole call and, when `keys.size() > 1`, sorts probe indices by the user
comparator (preserving duplicate order) for SSTable and block locality before
scattering results back into caller order. One executes inline on the caller
without touching the read worker pool; higher values dispatch helper slices onto
a lazily started, database-owned bounded read worker pool (capped at 15 helper
workers database-wide, scaling smoothly on demand across concurrent callers). A
valid empty batch creates no worker or implicit registration, but configuration
and a supplied snapshot are still validated.

Every key in a batch reads from one consistent `SuperVersion` and sequence.
Explicit batches retain their supplied `Snapshot` registration; implicit batches
acquire a lock-free `SuperVersion` lease (matching `Get` and `NewIterator`
without an explicit `Snapshot`), keeping every referenced memtable and `Version`
live until all helper slices finish without acquiring `DatabaseEngine::mutex_`
or incrementing `DatabaseStateSnapshot::snapshot_count`.

The call is synchronous: inputs stay alive and unchanged until return, all
submitted helper slices complete before publishing results or propagating an
exception, and no read is submitted to the background maintenance executors.
Allocation/user callback exceptions retain the existing throwing model. Worker
exceptions stop sibling slices and are rethrown after helper completion.

`max_concurrency` bounds parallelism per call within the database-owned worker
pool; it is not a cancellation deadline, result-byte limit, or retained-history
limit. See [ADR-0089](../adr/0089-bounded-snapshot-consistent-multiget.md),
[ADR-0095](../adr/0095-multi-core-read-and-background-scalability.md),
[ADR-0097](../adr/0097-table-multiget-coalescing-and-cached-metadata-blocks.md),
and [ADR-0103](../adr/0103-waitfree-superversion-table-pins-and-lockfree-multiget.md).

## Comparator and Bloom requirements

Read-path view inputs use `const ByteView&` at the public comparator, Get,
Seek, and Hash32 boundaries. `ByteView` remains a standard span, not a new
owning or reference-wrapper type. Keep both the input descriptor and its
backing storage stable until the synchronous call returns; no reference to
the descriptor is retained.

Custom comparators implement
`int Compare(const ByteView& left, const ByteView& right) const noexcept`.
The result promises only negative, zero, or positive, not an exact magnitude.
This signature migration changes the C++ source/ABI of those entry points:
update overrides and rebuild the library and consumers together. Do not mix
old comparator binaries with new headers. Persistent comparator identity,
ordering, equality, file format, and default policies are unchanged; existing
databases require no migration.
See [ADR-0091](../adr/0091-native-get-cost-model-parity.md).

A custom comparator must:

- keep the same semantic identity on every reopen;
- provide deterministic ordering and equality;
- support concurrent calls;
- preserve separator/successor bounds.

Changing its name does not migrate existing sorted data.

The default automatic mode enables persisted full-table filtering for the
built-in bytewise comparator. It disables filters for other comparator
objects, even if their Name matches the built-in name. Explicitly empty
`bloom_bits_per_key` disables filtering for every layout.

A custom comparator can explicitly select `BlockBased` or `FullTable` only
when comparator equality implies identical key bytes. Otherwise a byte-based
Bloom filter can report equivalent keys missing. Setting density alone does
not opt a custom comparator into filtering under Automatic mode.

The layout selects newly written SST metadata. Enabled readers recognize both
legacy offset-range filters and versioned full-table filters, preferring a
recognized full filter when both exist. No table scan/rewrite happens at
Open. Existing tables without filters remain readable. Native LevelDB and
older Modern readers ignore the new optional metadata and still read the
same data/index/footer; they do not obtain the full-filter exclusion benefit.

## Deliberate API differences from LevelDB

Modern uses RAII snapshots and iterators instead of manual release/delete, and
exposes typed `GetState()`/`GetStats()` inspection rather than arbitrary string
properties. Operational helpers (`Close`, `Flush`, `CompactRange`,
`GetApproximateSizes`, `DestroyDatabase`, and `RepairDatabase`) use explicit
`Status`/`Result<T>` error contracts rather than raw status pointers. The
public facade deliberately does not expose a combined `Env`, injected logger or
arbitrary filter/cache-policy plugins, log reuse, or a checksum-disable switch.
