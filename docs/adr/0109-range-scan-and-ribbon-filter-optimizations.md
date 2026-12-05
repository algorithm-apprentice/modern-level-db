# ADR-0109: Range-Scan Min-Heap, Adaptive Sequential Readahead, and 64-Bit Ribbon Filters

- Status: Implemented
- Date: 2026-12-05

## Context

Under multi-L0 and multi-level LSM topologies, three bottlenecks dominate range
scans and large-scale memory usage:

1. **O(K) linear merge selection**: `MergingIterator` previously scanned all
   $K$ child iterators (`MemTable` + immutables + L0 files + sorted levels) on
   every `Next()` and `Prev()`, doing $K - 1$ internal-key comparisons per
   record.
2. **Per-block I/O on non-mapped sequential scans**: When `allow_mmap_reads` is
   `false` (or during compaction streams and cold non-mapped reads),
   `Table::Iterator::LoadBlock()` issued one `RandomAccessFile::Read` call per
   4 KiB data block.
3. **SSTable Bloom filter memory footprint**: Blocked Bloom filters
   (`FullBloom1`) consume 10–15 bits/key to achieve 0.8%–0.1% false-positive
   rates, representing a significant share of RAM and `BlockCache` budget across
   large datasets.

## Decision

Deliver three orthogonal, backward-compatible optimizations while preserving
legacy `Options`/`ReadOptions` positional aggregate layouts, always-verify
CRC32C, zero heap allocations on cached/mapped block switches, and the 8-layer
DAG:

1. **Binary Min-Heap / Max-Heap `MergingIterator` (`src/engine/iterators.cc`)**:
   - Maintain a pre-reserved `std::vector<IteratorChild*> heap_` of valid
     children (0 dynamic allocations after construction) with deterministic
     tie-breaking identical to the previous linear scan (lower child index wins
     forward ties; higher child index wins reverse ties).
   - `Next()` / `Prev()` perform in-place `SiftDown(0)` in $O(\log K)$ worst
     case (and only 1–2 comparisons when consecutive keys come from the same
     child). `Seek*` and direction reversals use Floyd's $O(K)$ bottom-up
     `BuildHeap()`.
2. **Adaptive Exponential Sequential Readahead (`include/modern_leveldb/options.h`,
   `src/table/table.{h,cc}`, `src/api/database.cc`, `src/engine/database_read.cc`)**:
   - Append `std::size_t readahead_size = 0` to `ReadOptions` (0 enables
     automatic adaptive readahead; non-zero selects an explicit per-iterator
     window).
   - Embed a lightweight `Table::ReadaheadState` inside `Table::Iterator`
     (zero-allocation on mmap or `BlockCache` hits). After 2 consecutive
     physically adjacent non-cached block reads on a non-mapped file, the
     iterator prefetches contiguous file bytes starting at `8 KiB` and doubling
     up to `256 KiB` (clamped to `blocks_end_`), resetting cleanly on `Seek*`
     and `Prev()`.
   - Blocks sliced from the readahead buffer still pass through always-verify
     CRC32C `DecodeStoredBlock()` and own their decoded storage cleanly for
     `BlockCache` insertion without double-copying compressed blocks.
3. **64-Bit Bit-Sliced Ribbon Filter (`include/modern_leveldb/options.h`,
   `src/table/ribbon_filter.{h,cc}`, `src/table/table_builder.{h,cc}`,
   `src/table/table.{h,cc}`)**:
   - Append `BloomFilterLayout::Ribbon` (`FilterLayout::Ribbon`) emitting a
     CRC32C-verified `"filter.modern_leveldb.FullRibbon1"` metablock (sorting
     bytewise between `"FullBloom1"` and `"PrefixBloom1."` so Ribbon whole-key
     filters compose seamlessly with `PrefixExtractor` prefix filters).
   - Construct via 64-bit-banded GF(2) Gaussian elimination with automatic seed
     and slack widening (`~6%` initial overhead, deduplicating repeated user
     keys) and reverse back-substitution into 64-slot bit-sliced `uint64_t`
     blocks (`r = round(bits_per_key * ln 2)` bit-planes, e.g. `r = 7` at
     `bits_per_key = 10` for `0.78%` FPR in `~7.4` bits/key — **~26%–30%
     smaller** than `FullBloom1` at equal or lower FPR).
   - Probe via bit-parallel `and` + `std::popcount` with early exit on the
     first mismatched bit-plane (expected `< 2` `uint64_t` planes evaluated per
     negative lookup), with full `BlockCache` integration when
     `Options::cache_index_and_filter_blocks = true`. Readers automatically
     recognize `FullRibbon1`, `FullBloom1`, and legacy `BuiltinBloomFilter2`.
4. **CBMC Formal Verification (`formal/cbmc/ribbon_filter_check.c`)**:
   - Add CBMC 5.95.1 SAT proof verifying exact 64-bit header/block-stride
     memory bounds (including cross-block `hi_mask` safety whenever
     `start & 63 != 0`) and proving **zero false negatives** over symbolic
     banded Gaussian elimination, bit-sliced back-substitution, and query
     (103 SAT VCCs, 0 failed + negative `rc=10` self-test).

## Measured Results (Windows x64 MSVC Release, NTFS)

- **Adaptive Sequential Readahead** (~16 MiB logical Snappy SSTable, `allow_mmap_reads = false`, `fill_cache = false`, best of 5 trials):
  - `auto_readahead = false`: `41.44 ms` (`378.4 MiB/s`)
  - `auto_readahead = true` (default `8 KiB -> 256 KiB`): **`6.97 ms` (`2,250.9 MiB/s`, 5.95x faster)**
  - Explicit `readahead_size = 64 KiB`: **`6.64 ms` (`2,362.6 MiB/s`, 6.24x faster)**
- **64-Bit Ribbon Filter vs `FullBloom1`** (200,000 keys, 500,000 absent probes):
  - `bits_per_key = 10`: `FullBloom1` `250,064 B` (`10.00 b/k`, `0.975%` FPR) vs `FullRibbon1` **`196,024 B` (`7.84 b/k`, `-21.6%` size) at `0.773%` FPR (`-20.7%` lower FPR)**; at 10,000 keys (typical L0/L1 SSTable), `FullRibbon1` uses **`~7.4 b/k` (`-26%` size)**.
  - `bits_per_key = 15`: `FullBloom1` `375,056 B` (`15.00 b/k`, `0.130%` FPR) vs `FullRibbon1` **`280,024 B` (`11.20 b/k`, `-25.3%` size) at `0.100%` FPR (`-23.1%` lower FPR)**.
- **Multi-L0 Min-Heap Range Scan** (16 overlapping L0 SSTables, 80,000 keys, non-mmap NTFS, `fill_cache = false`): **`20.45 ms` (`3.91M keys/s`)**.

## Consequences

- Multi-source forward and reverse range scans scale logarithmically in child
  count ($O(\log K)$ per step) with zero extra allocations.
- Cold non-mapped sequential scans coalesce OS read syscalls and achieve ~6x
  higher sequential scan throughput while preserving zero-allocation
  mmap/cache-hit fast paths and always-verify CRC32C.
- Opting into `BloomFilterLayout::Ribbon` reduces SSTable filter RAM and disk
  footprint by ~22%–26% while simultaneously reducing false-positive rate by
  ~21%–23%, and remains transparently readable under
  `BloomFilterLayout::Automatic`.
