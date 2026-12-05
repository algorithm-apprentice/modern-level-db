#ifndef MODERN_LEVELDB_OPTIONS_H_
#define MODERN_LEVELDB_OPTIONS_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/prefix_extractor.h"

namespace modern_leveldb {

class BackgroundExecutor;
class BlockCache;
class Clock;
class FileSystem;
class Snapshot;

enum class Compression {
    None = 0,
    Snappy = 1,
    Zstd = 2,
};

enum class BloomFilterLayout {
    Automatic,
    BlockBased,
    FullTable,
    Ribbon,
};

struct Options {
    // Null selects BytewiseComparator. A custom comparator is retained by every
    // database and child handle that uses it.
    std::shared_ptr<const Comparator> comparator;
    bool create_if_missing = false;
    bool error_if_exists = false;
    std::size_t write_buffer_size = std::size_t{4} << 20U;
    std::uint64_t max_file_size = std::uint64_t{2} << 20U;
    std::size_t max_open_files = 1000;
    // Uses read-only mappings for exact-size immutable tables where supported.
    // Mapped page storage faults may terminate the process (POSIX SIGBUS or
    // Windows in-page errors) instead of returning typed Io. False uses copies.
    bool allow_mmap_reads = true;
    std::size_t block_size = std::size_t{4} << 10U;
    std::uint32_t block_restart_interval = 16;
    // Explicit nullopt disables filters. Automatic layout uses full-table
    // filtering only for the known built-in bytewise comparator; custom
    // comparators opt in explicitly and require comparator equality to imply
    // identical key bytes.
    std::optional<std::uint32_t> bloom_bits_per_key = 10;
    // Compression is selected per block; incompressible blocks are stored raw.
    Compression compression = Compression::Snappy;
    // Used only by Zstd; accepted levels are -5 through 22.
    int zstd_compression_level = 1;
    // Syncs the initial empty WAL and requests the backend's namespace barrier
    // before accepting writes. Windows' explicit weak-namespace mode cannot
    // persist directory entries. False omits this initial/rotation protection.
    bool sync_wal_creation = true;
    // Required by the owned Windows backend, whose directory entries are not
    // durably synchronized. File Sync still flushes bytes, but OS crash/power
    // loss may lose names and acknowledged writes. POSIX behavior is unchanged.
    bool allow_weak_namespace_durability = false;
    // Empty selects the default. Supplied services are retained by the database
    // and every iterator/snapshot that keeps its engine alive. See each service
    // header for concurrency and scheduling obligations. An injected filesystem
    // controls its own admission, mapping, and durability policy.
    std::shared_ptr<FileSystem> file_system{};
    std::shared_ptr<BlockCache> block_cache{};
    std::shared_ptr<Clock> clock{};
    std::shared_ptr<BackgroundExecutor> executor{};
    // Selects newly written filters; enabled readers recognize both layouts.
    // Appended to preserve the established positional aggregate members.
    BloomFilterLayout bloom_filter_layout = BloomFilterLayout::Automatic;
    // Bounded weak point-read hints never permanently pin table files. False
    // keeps ordinary table-cache lookup/release maintenance on every point read.
    bool reuse_table_readers = false;
    // Maximum number of write buffers (1 active mutable + remaining queued
    // immutables awaiting flush). Values outside [2, 64] are clamped during Open.
    std::size_t max_write_buffer_number = 2;
    // Places heap-allocated SSTable index and filter blocks in the BlockCache
    // (subject to its byte budget and eviction policy) rather than pinning them
    // inline per open Table. Zero-copy mmap-borrowed blocks remain inline.
    bool cache_index_and_filter_blocks = false;
    // Maximum parallel subcompaction workers for a single rewrite compaction.
    // 1 runs sequentially on the compaction thread; values outside [1, 16] are
    // clamped during Open.
    std::size_t max_subcompactions = 1;
    // Optional prefix extractor for SSTable prefix Bloom filters and
    // ReadOptions::prefix_same_as_start scans. Retained by the database and
    // child handles. Null disables prefix extraction and prefix filters.
    std::shared_ptr<const PrefixExtractor> prefix_extractor{};
    // Dynamically sizes L1..L(n-1) targets backward from the bottommost level
    // and compacts L0 directly into the shallowest active base level, reducing
    // steady-state space amplification. False keeps static geometric targets.
    bool level_compaction_dynamic_level_bytes = false;
    // Target byte budget of the base non-zero level (L1 in static mode, or the
    // shallowest active base level in dynamic mode). Clipped to [1 MiB, 10 GiB].
    std::uint64_t max_bytes_for_level_base = std::uint64_t{10} << 20U;
    // Geometric byte-budget multiplier between consecutive levels. Clipped to
    // [2.0, 100.0]; non-finite values fall back to 10.0.
    double max_bytes_for_level_multiplier = 10.0;
    // Maximum aggregate background SSTable write rate (flushes and compactions)
    // in bytes per second, paced via Options::clock. 0 disables rate limiting.
    // Foreground WAL writes are never throttled.
    std::uint64_t background_write_rate_bytes_per_sec = 0;
    // Enables two-level partitioned SSTable index blocks and partitioned whole-key
    // filter blocks (FullBloom or Ribbon per partition), bounding Table::Open
    // memory and demand-caching individual partitions in BlockCache. Readers
    // auto-detect both single-level and partitioned tables.
    bool partition_filters_and_index = false;
    // Target uncompressed size in bytes per index and filter partition block
    // when partition_filters_and_index is true. Clamped to [256 B, 4 MiB].
    std::size_t metadata_block_size = std::size_t{4} << 10U;
};

struct ReadOptions {
    // Null chooses the operation's current sequence. Otherwise the Snapshot must
    // stay live, unmoved, and belong to the database used by the operation.
    const Snapshot* snapshot = nullptr;
    // Controls new block-cache insertions, not existing hits, table reuse, or OS caching.
    bool fill_cache = true;
    // Optional inclusive lower bound and exclusive upper bound [lower, upper)
    // for Database::NewIterator. Copied during NewIterator so caller storage need
    // only outlive that call; ignored by Get and MultiGet.
    std::optional<ByteView> iterate_lower_bound{};
    std::optional<ByteView> iterate_upper_bound{};
    // Restricts Database::NewIterator Seek() and subsequent stepping to keys
    // sharing the seek target's prefix via Options::prefix_extractor, enabling
    // prefix Bloom pruning across SSTables. Requires Options::prefix_extractor
    // to be set; ignored by Get and MultiGet.
    bool prefix_same_as_start = false;
    // Explicit sequential readahead window in bytes for non-mapped SSTable
    // scans via Database::NewIterator. 0 enables adaptive automatic readahead
    // (starting at 8 KiB after consecutive sequential non-cached block reads
    // and doubling up to 256 KiB). Ignored for mmap reads, Get, and MultiGet.
    std::size_t readahead_size = 0;
};

struct MultiGetOptions {
    ReadOptions read_options{};
    // Per-call bound, not an I/O deadline or a database-wide worker budget.
    std::size_t max_concurrency = 4;
};

struct WriteOptions {
    // Requests a WAL data barrier before publishing success. Does not strengthen
    // namespace durability or guarantee rollback when a write fails.
    bool sync = false;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_OPTIONS_H_
