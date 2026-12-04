# ADR-0099: Prefix Bloom Filters and Prefix-Pruned Scans

- Status: Implemented
- Date: 2026-12-04

## Context

Whole-key Bloom filters ([ADR-0023](0023-sstable-filter-blocks.md),
[ADR-0086](0086-persisted-full-table-filters.md)) eliminate unnecessary SSTable
reads for point lookups (`Get` / `MultiGet`), and half-open iterator bounds
([ADR-0096](0096-lockfree-iterators-range-bounds-and-runtime-stats.md)) prune
SSTables whose `[smallest, largest]` key ranges do not overlap the scan window.
However, prefix-scoped range scans (`Seek("tenant:0042:")`) over tables whose
key ranges span many prefixes still had to inspect the index block and at least
one data block of every overlapping Level-0 and Level-1+ SSTable even when none
of those SSTables contained a single key with the target prefix.

## Decision

1. **Public `PrefixExtractor` base contract (`include/modern_leveldb/base/prefix_extractor.h`)**:
   - Place `PrefixExtractor` (`Name()`, `InDomain(const ByteView&)`,
     `Transform(const ByteView&)`) in `pub:base` alongside `Comparator`, with
     built-in `NewFixedPrefixExtractor(std::size_t)` and
     `NewCappedPrefixExtractor(std::size_t)` factories in
     `src/base/prefix_extractor.cc`. Placing it in `pub:base` allows `table`,
     `engine`, `api`, and `pub:api` to share the contract without altering the
     8-layer DAG.
   - Append `std::shared_ptr<const PrefixExtractor> prefix_extractor{};` to
     `Options` and `bool prefix_same_as_start = false;` to `ReadOptions`
     (`include/modern_leveldb/options.h`), preserving legacy positional
     aggregate member order and keeping single-key `Get()`/`Put()` completely
     unchanged.
   - Reject empty `PrefixExtractor::Name()` at `Database::Open`,
     `DatabaseEngine::Open`, `TableBuilder`, and `Table::Open`, and reject
     `ReadOptions::prefix_same_as_start = true` in `Database::NewIterator` when
     `Options::prefix_extractor` is null.
2. **Versioned, extractor-scoped SSTable prefix filters (`PrefixBloom1`)**:
   - When both `filter_policy` and `prefix_extractor` are configured,
     `TableBuilder` builds a cache-line-aligned `FullFilterBuilder` over
     deduplicated consecutive in-domain prefixes alongside the table's whole-key
     filter (`FullBloom1` or legacy `BuiltinBloomFilter2`) and records it in the
     metaindex under `"filter.modern_leveldb.PrefixBloom1." + extractor.Name()`.
     This key sorts strictly after both whole-key filter keys bytewise, keeping
     metaindex construction strictly ascending.
   - `Table::Open` loads the matching prefix filter from the same metaindex
     block (validating block size, CRC32C trailer, and header) and integrates it
     with `Options::cache_index_and_filter_blocks`
     ([ADR-0097](0097-table-multiget-coalescing-and-cached-metadata-blocks.md))
     using a dedicated `PrefixFilterCacheKeyOffset = 2` slot.
   - Tables lacking a matching metaindex entry (legacy tables, tables written
     before enabling a prefix extractor, or tables written under a different
     `PrefixExtractor::Name()`) leave prefix filtering inactive and return
     `PrefixMayMatch() == true` conservatively so changing extractors across
     reopens never introduces false negatives.
3. **Explicit prefix-pruned seek path (`InternalIterator::SeekPrefix`)**:
   - Keep `InternalIterator::Seek()` a total-order seek so internal direction
     reversals (`MergingIterator::TurnForward` / `TurnBackward`) never falsely
     prune tables using out-of-prefix keys.
   - Add virtual `InternalIterator::SeekPrefix(const ByteView& target, const ByteView& prefix)`
     defaulting to `Seek(target)`. `MergingIterator::SeekPrefix` forwards to all
     children, and `LevelIterator::SeekPrefix` checks `Table::PrefixMayMatch`
     before `Table::Iterator` seeks index or data blocks (on open `TableCache`
     handles; a cold `TableCache::Find` miss still validates the table header
     and index once during `Table::Open`). On a negative match it closes the
     table immediately with zero `Table::Iterator` index/data reads. By the
     prefix-order contiguity contract, no later non-overlapping file in a sorted
     level can contain `prefix` once the first file with `largest >= target`
     proves `prefix` is absent.
   - In `DbIterator`, `Seek(user_key)` activates prefix mode for in-domain seek
     targets (evaluating `[iterate_lower_bound, iterate_upper_bound)` first and
     short-circuiting immediately when `user_key < lower_bound` cannot share a
     prefix with `lower_bound`), uses `SeekPrefix`, and bounds both forward
     (`Next`) and backward (`Prev`) stepping to the active prefix. Out-of-domain
     seeks, `SeekToFirst()`, and `SeekToLast()` clear prefix mode and preserve
     total-order semantics.

## Consequences

- Prefix-scoped scans (`ReadOptions::prefix_same_as_start = true`) prune
  non-matching L0 and L1+ SSTables with a single cache-line Bloom probe and zero
  index/data-block reads, while participating in `BlockCache` memory budgeting
  when `Options::cache_index_and_filter_blocks = true`.
- Legacy readers safely ignore unknown `PrefixBloom1` metaindex entries,
  extractor changes across reopens remain false-negative-free, and default
  configuration (`prefix_extractor == nullptr`) adds zero overhead to point
  reads, writes, or total-order scans.
