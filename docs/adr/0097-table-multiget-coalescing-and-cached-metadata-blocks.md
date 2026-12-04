# ADR-0097: Batched SSTable MultiGet Coalescing and BlockCache-Budgeted Index/Filter Blocks

- Status: Implemented
- Date: 2026-12-04

## Context

After [ADR-0095](0095-multi-core-read-and-background-scalability.md) and
[ADR-0096](0096-lockfree-iterators-range-bounds-and-runtime-stats.md),
`DatabaseEngine::MultiGet` ran on a single `SuperVersionGuard` pin and bounded
`ReadWorkerPool`, but two read-amplification and memory-budgeting gaps remained:

1. Each worker slice in `DatabaseEngine::MultiGet()` still invoked single-key
   `LookupValue` per key. When multiple keys in a sorted slice fell into the
   same SSTable or the same 4 KiB data block, the engine repeated `TableCache`
   lookups, L0 candidate sorting, L1+ binary searches from `files.begin()`,
   index seeks, and data-block reads/CRC32C checks/decompressions for every key.
2. Every open `Table` unconditionally owned its decoded index and filter blocks
   inline, outside `BlockCache`'s byte budget. Databases with many open tables
   (especially with `allow_mmap_reads=false` or compressed index blocks) could
   not bound index and filter heap usage through `BlockCache`.

## Decision

### 1. Sorted-batch SSTable & data-block coalescing (`Table::MultiGet`, `TableCache::MultiGet`, `LookupValues`)

- Add `TableMultiGetItem` and `Table::MultiGet()` (`src/table/table.{h,cc}`)
  operating on keys ordered in non-decreasing order of `key->internal_key()`
  under the table's block comparator (`InternalKeyComparator` for
  `BlockKeyFormat::Internal`; `BytewiseComparator` for
  `BlockKeyFormat::Arbitrary`). `Table::MultiGet()` acquires any cached
  filter/index block once, reuses one `Block::Iterator` across the batch
  (skipping index re-seeks while subsequent keys remain within the current index
  entry and short-circuiting keys past EOF), and pins the last loaded
  `BlockReference` so consecutive keys landing in the same data block execute
  one `ReadDataBlock()` call instead of one per key. Transient `ReadDataBlock()`
  failures are never cached, preserving per-key error parity with `Table::Get()`.
- Add `TableCache::MultiGet()` (`src/engine/table_cache.{h,cc}`) sharing one
  table lookup (`UniqueTables` or `SharedTables` TLS `ReaderHint` via a shared
  non-template `FindSharedTable` helper) across the entire sub-batch hitting a
  file.
- Add `BatchLookupRequest` and `LookupValues()` (`src/engine/lookup.{h,cc}`)
  sweeping memtables once, overlapping L0 files newest-to-oldest once, and
  disjoint L1+ files monotonically with an advancing `partition_point` cursor
  while preserving exact `LookupValue` `SeekCharge` and per-key error semantics.
- Route `DatabaseEngine::MultiGet()` (`src/engine/database_read.cc`) through
  sorted slices (using an inline 16-entry stack permutation buffer for small
  batches) and `LookupValues()` for slices of 2+ keys (keeping single-key slices
  on zero-allocation `LookupValue`).

### 2. Opt-in `BlockCache`-budgeted index & filter blocks (`Options::cache_index_and_filter_blocks`)

- Append `bool cache_index_and_filter_blocks = false;` to `Options`
  (`include/modern_leveldb/options.h`, preserving legacy positional aggregate
  order), `DatabaseEngineOptions`, and `TableOptions`.
- Keep `sizeof(Block)` and `ClockBlockCache` untouched by adding
  `Block::CreateRaw(BlockContents)` / `Block::raw_contents()` for opaque
  validated filter payloads and static metadata-driven `KeyMayMatch()` helpers
  on `FilterBlockReader` and `FullFilterReader`.
- When `cache_index_and_filter_blocks=true` and `block_cache != nullptr`:
  - `Table::Open()` validates the index and selected filter block once, allocates
    a dedicated `meta_cache_id = block_cache->NewId()`, and inserts heap-owned
    (`cacheable() == true`) index and filter payloads into `BlockCache` under
    collision-free keys `{meta_cache_id, 0}` (index) and `{meta_cache_id, 1}`
    (filter), then drops the handles so `BlockCache` can evict them under either
    LRU or CLOCK capacity pressure.
  - Zero-copy mmap-borrowed blocks (`cacheable() == false`) remain inline with
    zero `BlockCache` charge.
  - On eviction, `Table::Get()`, `Table::MultiGet()`, and `Table::Iterator`
    (whose constructor remains `noexcept` via lazy `EnsureIndex()`) reload the
    evicted index/filter block with CRC32C verification and full structural
    re-validation (`ReadValidatedIndex` / filter layout verification) and
    re-insert when `fill_cache=true`.
- When `cache_index_and_filter_blocks=false` (default), index and filter blocks
  stay inline on `Table` with zero extra cache lookups and zero impact on
  single-key `Get()` or `total_charge()` contracts.

## Consequences

- `MultiGet` batches with spatial locality reduce `TableCache` lookups, index
  seeks, block-cache lookups, and (when cold or `fill_cache=false`) file reads,
  CRC32C checks, and Snappy/Zstd decompressions to one per touched SSTable and
  one per touched data block per worker slice.
- Operators can bound heap memory spent on SSTable index and filter blocks under
  the existing `BlockCache` (both LRU and CLOCK policies) by enabling
  `Options::cache_index_and_filter_blocks = true`.
