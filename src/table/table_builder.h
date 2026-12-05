#ifndef MODERN_LEVELDB_TABLE_TABLE_BUILDER_H_
#define MODERN_LEVELDB_TABLE_TABLE_BUILDER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "format/internal_key.h"
#include "format/range_tombstone.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/prefix_extractor.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/block_builder.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/compression.h"
#include "table/filter_block.h"
#include "table/full_filter.h"
#include "table/ribbon_filter.h"

namespace modern_leveldb {

struct TableBuilderOptions {
    // A data block is written once its size estimate reaches this size.
    std::size_t block_size = 4 * 1024;
    // Must be at least one.
    std::uint32_t restart_interval = 16;
    // Without a policy, the table has no filter block. A policy requires a user
    // comparator that considers keys equal only when their bytes are equal.
    std::optional<BloomFilterPolicy> filter_policy;
    BlockCompression compression = BlockCompression::None;
    int zstd_compression_level = 1;
    FilterLayout filter_layout = FilterLayout::BlockBased;
    // Non-owning; when set alongside filter_policy, builds a whole-table prefix
    // Bloom filter keyed by the extractor's Name().
    const PrefixExtractor* prefix_extractor = nullptr;
    // Emits a two-level partitioned index and (for FullTable/Ribbon filter layouts)
    // partitioned filter blocks sized to `metadata_block_size`.
    bool partition_filters_and_index = false;
    std::size_t metadata_block_size = 4 * 1024;
};

// Writes one SSTable of internal keys, which must strictly increase under the
// comparator. The first error is kept, and later calls return it without
// further writes. Destroying the builder without Finish abandons the table;
// the caller deletes the file. Allocation, comparator callbacks, or file
// implementations may throw; after any exception the builder must not be used again.
// The index stores separators between data blocks, not necessarily actual keys.
// A pending entry waits for the next block's first key so its separator stays below it.
class TableBuilder final {
public:
    // The comparator must outlive the builder. A null file makes every call
    // return InvalidArgument.
    TableBuilder(std::unique_ptr<WritableFile> file, const InternalKeyComparator& comparator,
                 const TableBuilderOptions& options);
    TableBuilder(std::unique_ptr<WritableFile> file, const InternalKeyComparator&& comparator,
                 const TableBuilderOptions& options) = delete;

    TableBuilder(const TableBuilder&) = delete;
    TableBuilder& operator=(const TableBuilder&) = delete;
    TableBuilder(TableBuilder&&) = delete;
    TableBuilder& operator=(TableBuilder&&) = delete;
    ~TableBuilder() = default;

    [[nodiscard]] Status Add(ByteView internal_key, ByteView value);
    // The key must be a valid internal key that strictly follows every key
    // already added.
    [[nodiscard]] Status AddTrusted(ByteView internal_key, ByteView value);
    // Records a range tombstone [begin, end) at `sequence` for emission into the
    // optional `"modern_leveldb.range_del"` metablock at Finish(). Empty/inverted
    // ranges (begin >= end) are ignored.
    [[nodiscard]] Status AddRangeDeletion(ByteView begin, ByteView end, SequenceNumber sequence);

    // Writes the remaining blocks and the footer, then syncs and closes the
    // file. After an earlier error it only closes the file. Returns the first
    // error. Every call after Finish returns InvalidArgument.
    [[nodiscard]] Status Finish();

    [[nodiscard]] std::uint64_t entry_count() const noexcept { return entry_count_; }
    [[nodiscard]] std::uint64_t range_deletion_count() const noexcept {
        return range_deletions_.size();
    }

    // Bytes appended so far: the written data blocks before Finish, and the
    // whole table after it succeeds.
    [[nodiscard]] std::uint64_t file_size() const noexcept { return file_size_; }

private:
    // Keeps the first error and reports whether status succeeded.
    bool Record(Status status);
    [[nodiscard]] Status FirstError() const;
    [[nodiscard]] Status AddValid(ByteView internal_key, ByteView value);
    [[nodiscard]] bool AddFilterKey(ByteView internal_key, bool same_user_key);
    void FinishPendingIndexEntry(ByteView next_key);
    void AppendDataEntry(ByteView internal_key, ByteView value);
    [[nodiscard]] bool FlushDataBlockIfNeeded();
    void AddPendingIndexEntry();
    void FlushIndexPartition();
    void FlushFilterPartition();
    void WriteDataBlock();
    void WriteBlock(ByteView contents, BlockHandle& handle);
    void WriteRawBlock(ByteView contents, BlockCompression type, BlockHandle& handle);
    void AddFilterIndexEntry(BlockBuilder& metaindex);
    void AddRangeDeletionIndexEntry(BlockBuilder& metaindex);
    void AddFinalIndexEntry();
    [[nodiscard]] BlockHandle WriteMetaindex();
    [[nodiscard]] BlockHandle WriteIndex();
    void WriteFooter(BlockHandle metaindex_handle, BlockHandle index_handle);
    void WriteTail();

    std::unique_ptr<WritableFile> file_;
    const InternalKeyComparator* comparator_;
    std::size_t block_size_;
    std::uint32_t restart_interval_;
    BlockCompression compression_;
    int zstd_compression_level_;
    BlockBuilder data_block_;
    BlockBuilder index_block_;
    BlockBuilder top_index_block_;
    BlockBuilder filter_index_block_;
    bool partition_filters_and_index_ = false;
    bool partitioned_filter_ = false;
    std::size_t metadata_block_size_ = 4 * 1024;
    std::optional<BloomFilterPolicy> filter_policy_;
    std::size_t partition_filter_keys_ = 0;
    std::size_t partition_filter_key_limit_ = 0;
    std::vector<std::byte> last_index_key_;
    std::vector<std::byte> last_filter_user_key_;
    std::optional<FilterBlockBuilder> filter_block_;
    std::optional<FullFilterBuilder> full_filter_;
    std::optional<RibbonFilterBuilder> ribbon_filter_;
    // The metaindex key of the whole-key filter block.
    std::string filter_key_;
    const PrefixExtractor* prefix_extractor_ = nullptr;
    std::optional<FullFilterBuilder> prefix_filter_;
    // The metaindex key of the prefix filter block.
    std::string prefix_filter_key_;
    std::vector<std::byte> last_prefix_;
    bool has_last_prefix_ = false;
    ZstdCompressionContext zstd_context_;
    std::vector<std::byte> compressed_output_;
    std::vector<std::byte> last_key_;
    std::vector<RangeTombstone> range_deletions_;
    // The last written data block, whose index entry waits for the next key.
    BlockHandle pending_handle_{};
    bool pending_index_entry_ = false;
    std::uint64_t entry_count_ = 0;
    std::uint64_t file_size_ = 0;
    std::optional<Error> first_error_;
    bool finished_ = false;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_TABLE_TABLE_BUILDER_H_
