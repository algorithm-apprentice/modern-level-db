#ifndef MODERN_LEVELDB_TABLE_TABLE_H_
#define MODERN_LEVELDB_TABLE_TABLE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "format/internal_key.h"
#include "format/range_tombstone.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/block.h"
#include "table/block_cache.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/filter_block.h"
#include "table/full_filter.h"
#include "table/ribbon_filter.h"

namespace modern_leveldb {

struct TableOptions {
    // Used only if the table was built with the same policy. A policy requires a
    // user comparator that considers keys equal only when their bytes are equal.
    std::optional<BloomFilterPolicy> filter_policy;
    // Not owned; must outlive every table that uses it.
    BlockCache* block_cache = nullptr;
    // Production tables contain internal keys. Direct format tests may select
    // arbitrary bytewise keys explicitly.
    BlockKeyFormat block_key_format = BlockKeyFormat::Internal;
    // Places heap-allocated index and filter blocks in block_cache rather than
    // pinning them inline on each Table. Zero-copy mmap-borrowed blocks stay inline.
    bool cache_index_and_filter_blocks = false;
    // Non-owning; when set alongside filter_policy, loads a matching prefix
    // Bloom filter keyed by the extractor's Name() if present in the table.
    const PrefixExtractor* prefix_extractor = nullptr;
    // When true, inspects the metaindex for `"modern_leveldb.range_del"` even
    // when filter_policy is nullopt.
    bool load_range_deletions = false;
    // When true, inspects the metaindex for `"modern_leveldb.index_type"` even
    // when filter_policy is nullopt and load_range_deletions is false.
    bool load_partitioned_index = false;
};

struct TableReadOptions {
    // Whether blocks read from the file enter the block cache.
    bool fill_cache = true;
    // Explicit sequential readahead window in bytes for non-mapped Table::Iterator
    // scans. 0 enables adaptive automatic readahead when auto_readahead is true.
    std::size_t readahead_size = 0;
    // Enables adaptive exponential sequential readahead on non-mapped scans.
    bool auto_readahead = true;
};

enum class TableLookupKind {
    Missing,
    Value,
    Deletion,
};

// One entry in a sorted Table::MultiGet batch. `key` and `value` must be
// non-null; `result` receives the per-key lookup outcome or error.
struct TableMultiGetItem {
    const LookupKey* key = nullptr;
    std::vector<std::byte>* value = nullptr;
    Result<TableLookupKind> result = TableLookupKind::Missing;
};

// An immutable SSTable of internal keys. Its const members are safe for
// concurrent calls.
// Open checks the footer and index topology. Metaindex/filter validation requires
// a configured filter policy; data entries are checked only when read. The owned
// file also retains any borrowed mapped block bytes.
class Table final {
private:
    class BlockReference;
    struct ReadaheadState;

public:
    class Iterator;

    // The comparator and optional block cache must outlive the table. External
    // mutation/truncation of its backing file is outside the immutable-file contract.
    [[nodiscard]] static Result<std::unique_ptr<Table>> Open(
        std::unique_ptr<RandomAccessFile> file, std::uint64_t file_size,
        const InternalKeyComparator& comparator, const TableOptions& options);
    static Result<std::unique_ptr<Table>> Open(std::unique_ptr<RandomAccessFile> file,
                                               std::uint64_t file_size,
                                               const InternalKeyComparator&& comparator,
                                               const TableOptions& options) = delete;

    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    Table(Table&&) = delete;
    Table& operator=(Table&&) = delete;
    ~Table() = default;

    // Returns the first entry not less than the lookup key if it has the
    // lookup's user key: the newest version visible at the lookup's sequence.
    [[nodiscard]] Result<TableLookupKind> Get(const LookupKey& key, std::vector<std::byte>& value,
                                              const TableReadOptions& options = {}) const;
    // Batched lookup over items ordered in non-decreasing order of
    // key->internal_key() under the table's block comparator
    // (InternalKeyComparator for BlockKeyFormat::Internal; BytewiseComparator
    // for BlockKeyFormat::Arbitrary). Reuses the index iterator and coalesces
    // consecutive keys that land in the same data block into one block read/lookup.
    void MultiGet(std::span<TableMultiGetItem> items, const TableReadOptions& options = {}) const;

    // Returns whether this table loaded a prefix Bloom filter matching the
    // PrefixExtractor supplied to Table::Open.
    [[nodiscard]] bool has_prefix_filter() const noexcept {
        return prefix_filter_.has_value() || cached_prefix_filter_meta_.has_value();
    }

    // Returns false only if this table has a matching prefix Bloom filter that
    // proves no key in the table has `prefix`. Returns true when no prefix
    // filter is loaded or when the filter indicates a possible match.
    [[nodiscard]] Result<bool> PrefixMayMatch(const ByteView& prefix,
                                              const TableReadOptions& options = {}) const;

    // Estimates the byte offset within this table where `key` (ordered under the
    // table's block comparator) would appear. Returns blocks_end_ for keys past
    // the last indexed data block.
    [[nodiscard]] Result<std::uint64_t> ApproximateOffsetOf(
        const ByteView& key, const TableReadOptions& options = {}) const;

    // Returns whether this table uses a two-level partitioned index block.
    [[nodiscard]] bool has_two_level_index() const noexcept { return two_level_index_; }

    // Returns whether this table uses a partitioned whole-key filter.
    [[nodiscard]] bool has_partitioned_filter() const noexcept {
        return partitioned_filter_index_.has_value() || has_cached_partitioned_filter_index_;
    }

    // Returns whether this table contains any range deletions.
    [[nodiscard]] bool has_range_deletions() const noexcept { return range_tombstones_ != nullptr; }

    // Returns the table's immutable fragmented range tombstone list, or nullptr
    // when the table has no `"modern_leveldb.range_del"` block.
    [[nodiscard]] std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstones()
        const noexcept {
        return range_tombstones_;
    }

private:
    struct PartitionedFilterCursor;

    Table(std::unique_ptr<RandomAccessFile> file, std::uint64_t blocks_end,
          const InternalKeyComparator& comparator, BlockKeyFormat block_key_format,
          bool two_level_index, std::optional<Block> index, BlockHandle index_handle,
          std::optional<FilterBlockReader> filter, std::optional<FullFilterReader> full_filter,
          std::optional<RibbonFilterReader> ribbon_filter,
          std::optional<Block> partitioned_filter_index, bool partitioned_filter_is_ribbon,
          bool has_cached_partitioned_filter_index, std::optional<FullFilterReader> prefix_filter,
          std::optional<BlockHandle> cached_filter_handle,
          std::optional<FilterBlockMetadata> cached_filter_meta,
          std::optional<FullFilterMetadata> cached_full_filter_meta,
          std::optional<RibbonFilterMetadata> cached_ribbon_filter_meta,
          std::optional<BlockHandle> cached_prefix_filter_handle,
          std::optional<FullFilterMetadata> cached_prefix_filter_meta,
          std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstones,
          BlockCache* block_cache, std::uint64_t cache_id, std::uint64_t meta_cache_id) noexcept;

    [[nodiscard]] SequenceNumber RangeTombstoneSeq(const LookupKey& key) const noexcept;
    [[nodiscard]] Result<bool> WholeTableFilterMayMatch(
        const ByteView& user_key, const TableReadOptions& options,
        std::optional<BlockReference>& cached_filter,
        PartitionedFilterCursor& partitioned_cursor) const;
    [[nodiscard]] Result<bool> PartitionedFilterMayMatch(
        const ByteView& user_key, const TableReadOptions& options,
        PartitionedFilterCursor& cursor) const;
    [[nodiscard]] Result<const Block*> AcquirePartitionedFilterIndex(
        const TableReadOptions& options, std::optional<BlockReference>& holder) const;
    [[nodiscard]] Result<BlockReference> ReadPartitionedFilterBlock(
        BlockHandle part_handle, const TableReadOptions& options) const;
    [[nodiscard]] Result<BlockReference> ReadIndexBlock(const TableReadOptions& options) const;
    [[nodiscard]] Result<BlockReference> ReadLeafIndexBlock(
        BlockHandle leaf_handle, const TableReadOptions& options) const;
    [[nodiscard]] Result<BlockReference> ReadCachedFullFilterBlock(
        std::uint64_t key_offset, BlockHandle handle, const FullFilterMetadata& expected_meta,
        const TableReadOptions& options) const;
    [[nodiscard]] Result<BlockReference> ReadCachedRibbonFilterBlock(
        BlockHandle handle, const RibbonFilterMetadata& expected_meta,
        const TableReadOptions& options) const;
    [[nodiscard]] Result<BlockReference> ReadCachedFilterBlock(
        const TableReadOptions& options) const;
    [[nodiscard]] Result<const Block*> AcquireIndex(const TableReadOptions& options,
                                                    std::optional<BlockReference>& holder) const;
    [[nodiscard]] Result<BlockReference> ReadDataBlock(
        BlockHandle handle, const TableReadOptions& options,
        ReadaheadState* readahead = nullptr) const;
    [[nodiscard]] Result<TableLookupKind> LookupDataBlock(const Block& block, const LookupKey& key,
                                                          std::vector<std::byte>& value,
                                                          SequenceNumber tomb_seq) const;
    [[nodiscard]] Result<TableLookupKind> LookupInBlockIterator(Block::Iterator& entry,
                                                                const LookupKey& key,
                                                                std::vector<std::byte>& value,
                                                                SequenceNumber tomb_seq) const;

    std::unique_ptr<RandomAccessFile> file_;
    // Offset of the footer, which follows every block.
    std::uint64_t blocks_end_;
    const InternalKeyComparator* comparator_;
    const Comparator* block_comparator_;
    BlockKeyFormat block_key_format_;
    bool two_level_index_;
    std::optional<Block> index_;
    BlockHandle index_handle_;
    std::optional<FilterBlockReader> filter_;
    std::optional<FullFilterReader> full_filter_;
    std::optional<RibbonFilterReader> ribbon_filter_;
    std::optional<Block> partitioned_filter_index_;
    bool partitioned_filter_is_ribbon_;
    bool has_cached_partitioned_filter_index_;
    std::optional<FullFilterReader> prefix_filter_;
    std::optional<BlockHandle> cached_filter_handle_;
    std::optional<FilterBlockMetadata> cached_filter_meta_;
    std::optional<FullFilterMetadata> cached_full_filter_meta_;
    std::optional<RibbonFilterMetadata> cached_ribbon_filter_meta_;
    std::optional<BlockHandle> cached_prefix_filter_handle_;
    std::optional<FullFilterMetadata> cached_prefix_filter_meta_;
    std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstones_;
    BlockCache* block_cache_;
    std::uint64_t cache_id_;
    std::uint64_t meta_cache_id_;
};

// Keeps a data block alive: through its cache handle, or by owning it inline.
class Table::BlockReference final {
public:
    explicit BlockReference(BlockCache::Handle handle) noexcept
        : storage_(std::in_place_type<BlockCache::Handle>, std::move(handle)) {}
    explicit BlockReference(Block block) noexcept
        : storage_(std::in_place_type<Block>, std::move(block)) {}

    [[nodiscard]] const Block& block() const noexcept {
        if (const auto* handle = std::get_if<BlockCache::Handle>(&storage_)) {
            return handle->value();
        }
        return std::get<Block>(storage_);
    }

private:
    std::variant<BlockCache::Handle, Block> storage_;
};

// Per-iterator sequential readahead buffer for non-mapped SSTable scans.
struct Table::ReadaheadState final {
    static constexpr std::size_t InitialSize = 8 * 1024;
    static constexpr std::size_t MaxSize = 256 * 1024;
    static constexpr std::size_t SequentialTriggerCount = 2;

    std::uint64_t expected_offset = 0;
    std::size_t consecutive_reads = 0;
    std::size_t window_size = 0;
    std::uint64_t buf_offset = 0;
    std::vector<std::byte> buf;

    void Reset() noexcept {
        expected_offset = 0;
        consecutive_reads = 0;
        window_size = 0;
        buf_offset = 0;
        buf.clear();
    }

    [[nodiscard]] std::optional<ByteView> TrySlice(std::uint64_t offset,
                                                   std::size_t stored_size) const noexcept {
        const std::uint64_t rel = offset - buf_offset;
        if (rel > buf.size() || stored_size > buf.size() - rel) {
            return std::nullopt;
        }
        return ByteView(buf).subspan(static_cast<std::size_t>(rel), stored_size);
    }
};

// Reads a table, which must outlive the iterator. A new iterator is not
// positioned. Keys and values remain valid until the iterator moves. A failed
// positioning call leaves the iterator invalid.
class Table::Iterator final {
public:
    explicit Iterator(const Table& table, const TableReadOptions& options = {}) noexcept;
    explicit Iterator(Table&&, const TableReadOptions& = {}) = delete;
    explicit Iterator(const Table&&, const TableReadOptions& = {}) = delete;

    Iterator(const Iterator&) = delete;
    Iterator& operator=(const Iterator&) = delete;
    Iterator(Iterator&&) = delete;
    Iterator& operator=(Iterator&&) = delete;
    ~Iterator() = default;

    // Every positioning call leaves a data block iterator only at a valid entry.
    [[nodiscard]] bool valid() const noexcept { return data_active_; }
    [[nodiscard]] ByteView key() const noexcept;
    [[nodiscard]] ByteView value() const noexcept;

    [[nodiscard]] Status SeekToFirst();
    [[nodiscard]] Status SeekToLast();
    // Positions at the first entry not less than the target.
    [[nodiscard]] Status Seek(const ByteView& target);
    [[nodiscard]] Status Next();
    [[nodiscard]] Status Prev();

private:
    enum class Edge {
        First,
        Last,
    };

    void DetachData() noexcept;
    void DetachLeafIndex() noexcept;
    [[nodiscard]] Status EnsureIndex();
    [[nodiscard]] Block::Iterator& ActiveIndex() noexcept;
    [[nodiscard]] Status LoadLeafIndex(std::optional<Edge> edge);
    [[nodiscard]] Status AdvanceIndex();
    [[nodiscard]] Status RetreatIndex();
    // Reads the data block at the index position, or leaves the iterator
    // invalid if the index is.
    [[nodiscard]] Status LoadBlock();
    // Loads the block at the index position and positions at one of its edges.
    [[nodiscard]] Status EnterBlock(Edge edge);
    [[nodiscard]] Status Fail(Error error);

    const Table* table_;
    TableReadOptions options_;
    // Keeps a cached index block alive while index_ borrows it; declared before index_.
    std::optional<BlockReference> index_block_;
    std::optional<Block::Iterator> index_;
    // For two-level partitioned index tables: leaf_index_block_ outlives leaf_index_.
    ByteView leaf_index_handle_;
    std::optional<BlockReference> leaf_index_block_;
    std::optional<Block::Iterator> leaf_index_;
    bool leaf_index_active_ = false;
    // Index values borrow immutable table or cached-index bytes, so this view survives moves.
    ByteView block_handle_;
    // The current data block outlives its iterator, which is declared after it.
    std::optional<BlockReference> block_;
    std::optional<Block::Iterator> data_;
    ReadaheadState readahead_;
    bool data_active_ = false;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_TABLE_TABLE_H_
