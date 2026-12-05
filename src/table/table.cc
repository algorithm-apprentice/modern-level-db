#include "table/table.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "base/bytes_internal.h"
#include "base/coding_internal.h"
#include "base/result_internal.h"
#include "format/internal_key.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/comparator.h"
#include "modern_leveldb/base/result.h"
#include "platform/file_system.h"
#include "table/block.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/filter_block.h"
#include "table/full_filter.h"

namespace modern_leveldb {
namespace {

// Reads output.size() bytes, repeating short reads.
Status ReadExactly(const RandomAccessFile& file, std::uint64_t offset, MutableByteView output) {
    while (!output.empty()) {
        const Result<std::size_t> read = file.Read(offset, output);
        if (!read.has_value()) {
            return std::unexpected(read.error());
        }
        if (*read > output.size()) {
            return std::unexpected(
                Error::Io("random-access file returned an oversized table read"));
        }
        if (*read == 0) {
            return std::unexpected(Error::Corruption("table file is truncated"));
        }
        offset += *read;
        output = output.subspan(*read);
    }
    return {};
}

// Reports whether the block and its trailer end before the footer and fit in
// memory.
bool InBlockRegion(BlockHandle handle, std::uint64_t blocks_end) noexcept {
    if (handle.offset > blocks_end) {
        return false;
    }
    const std::uint64_t available = std::min<std::uint64_t>(
        blocks_end - handle.offset, std::numeric_limits<std::size_t>::max());
    return available >= BlockTrailerSize && handle.size <= available - BlockTrailerSize;
}

Result<BlockContents> ReadStoredBlock(const RandomAccessFile& file, std::uint64_t blocks_end,
                                      BlockHandle handle) {
    if (!InBlockRegion(handle, blocks_end)) {
        return std::unexpected(Error::Corruption("table block lies outside the file"));
    }
    const std::size_t stored_size = static_cast<std::size_t>(handle.size) + BlockTrailerSize;
    if (const std::optional<ByteView> view = file.TryReadView(handle.offset, stored_size);
        view.has_value()) {
        return DecodeStoredBlock(*view);
    }
    std::vector<std::byte> stored(stored_size);
    const Status read = ReadExactly(file, handle.offset, stored);
    if (!read.has_value()) {
        return std::unexpected(read.error());
    }
    return DecodeStoredBlock(std::move(stored));
}

Result<Block> ReadBlock(const RandomAccessFile& file, std::uint64_t blocks_end,
                        BlockHandle handle) {
    Result<BlockContents> contents = ReadStoredBlock(file, blocks_end, handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    return Block::Create(std::move(*contents));
}

Result<Block> DecodeOwnedBlockFromSlice(ByteView stored) {
    Result<BlockContents> contents = DecodeStoredBlock(stored);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    if (!contents->cacheable()) {
        const ByteView data = contents->data();
        return Block::Create(BlockContents::Owned(std::vector<std::byte>(data.begin(), data.end())));
    }
    return Block::Create(std::move(*contents));
}

// Decodes an index value, which Open validated.
BlockHandle IndexHandle(ByteView value) {
    const std::byte* input = value.data();
    const std::uint64_t offset = ConsumeVarint64Trusted(input);
    const std::uint64_t size = ConsumeVarint64Trusted(input);
    return {.offset = offset, .size = size};
}

std::array<std::byte, 2 * sizeof(std::uint64_t)> BlockCacheKey(
    std::uint64_t cache_id, std::uint64_t block_offset) noexcept {
    std::array<std::byte, 2 * sizeof(std::uint64_t)> key{};
    EncodeFixedTrusted(std::span(key).first<sizeof(std::uint64_t)>(), cache_id);
    EncodeFixedTrusted(std::span(key).last<sizeof(std::uint64_t)>(), block_offset);
    return key;
}

constexpr std::uint64_t IndexCacheKeyOffset = 0;
constexpr std::uint64_t FilterCacheKeyOffset = 1;
constexpr std::uint64_t PrefixFilterCacheKeyOffset = 2;

bool CanCacheBlock(const BlockCache* cache, const TableReadOptions& options,
                   const Block& block) noexcept {
    return cache != nullptr && options.fill_cache && block.cacheable();
}

// Checks that the index values are handles of blocks before the footer that
// follow one another without overlapping, so that an offset identifies a block
// in the block cache.
Status ValidateIndex(const Block& index, std::uint64_t blocks_end,
                     BlockKeyFormat block_key_format) {
    std::uint64_t next_offset = 0;
    const Block::EntryVisitor visitor =
        [&](ByteView key,                        // GCOVR_EXCL_LINE: GCC 13 misses lambda invocation
            ByteView encoded_value) -> Status {  // GCOVR_EXCL_LINE: GCC 13 misses invocation
        if (block_key_format == BlockKeyFormat::Internal) {
            const Result<InternalKeyView> parsed = ParseInternalKey(key);
            if (!parsed.has_value()) {
                return std::unexpected(parsed.error());
            }
        }
        ByteView value = encoded_value;
        const Result<BlockHandle> handle = ConsumeBlockHandle(value);
        if (!handle.has_value() || !value.empty() || !InBlockRegion(*handle, blocks_end)) {
            return std::unexpected(Error::Corruption("table index value is not a block handle"));
        }
        if (handle->offset < next_offset) {
            return std::unexpected(Error::Corruption("table index blocks overlap"));
        }
        next_offset = handle->offset + handle->size + BlockTrailerSize;
        return {};
    };
    return index.ValidateEntries(visitor);
}

Result<Footer> ReadFooter(const RandomAccessFile& file, std::uint64_t blocks_end) {
    std::array<std::byte, FooterSize> bytes{};
    const Status read = ReadExactly(file, blocks_end, bytes);
    if (!read.has_value()) {
        return std::unexpected(read.error());
    }
    Result<Footer> footer = DecodeFooter(bytes);
    if (!footer.has_value()) {
        return std::unexpected(footer.error());
    }
    return footer;
}

Result<Block> ReadValidatedIndex(const RandomAccessFile& file, std::uint64_t blocks_end,
                                 BlockHandle handle, BlockKeyFormat key_format) {
    Result<Block> index = ReadBlock(file, blocks_end, handle);
    if (!index.has_value()) {
        return index;
    }
    const Status valid = ValidateIndex(*index, blocks_end, key_format);
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return index;
}

Result<Block> ReadValidatedMetaindex(const RandomAccessFile& file, std::uint64_t blocks_end,
                                     BlockHandle handle) {
    Result<Block> meta = ReadBlock(file, blocks_end, handle);
    if (!meta.has_value()) {
        return std::unexpected(meta.error());
    }
    const Status valid = meta->ValidateEntries([](ByteView, ByteView) -> Status { return {}; });
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return meta;
}

std::string FilterMetaindexKey(BloomFilterPolicy policy) {
    std::string key = "filter.";
    key.append(policy.Name());
    return key;
}

Result<BlockHandle> DecodeFilterHandle(ByteView value) {
    const Result<BlockHandle> handle = ConsumeBlockHandle(value);
    if (!handle.has_value() || !value.empty()) {
        return std::unexpected(Error::Corruption("table filter handle is malformed"));
    }
    return *handle;
}

Result<std::optional<BlockHandle>> FindFilterHandle(const Block& meta, std::string_view key) {
    Block::Iterator entry(meta, BytewiseComparator());
    const Status sought = entry.Seek(AsBytes(key));
    // GCOVR_EXCL_START: full physical validation makes metaindex seek infallible
    if (!sought.has_value()) {
        return std::unexpected(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (!entry.valid() || AsStringView(entry.key()) != key) {
        return std::nullopt;
    }

    Result<BlockHandle> handle = DecodeFilterHandle(entry.value());
    if (!handle.has_value()) {
        return std::unexpected(std::move(handle).error());
    }
    return std::optional<BlockHandle>(*handle);
}

Result<FilterBlockReader> ReadFilterBlock(const RandomAccessFile& file, std::uint64_t blocks_end,
                                          BlockHandle handle, BloomFilterPolicy policy) {
    Result<BlockContents> contents = ReadStoredBlock(file, blocks_end, handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    return FilterBlockReader::Create(std::move(*contents), policy);
}

struct TableFilters {
    std::optional<FilterBlockReader> legacy;
    std::optional<FullFilterReader> full;
    std::optional<RibbonFilterReader> ribbon;
    std::optional<Block> partitioned_index;
    bool partitioned_is_ribbon = false;
    std::optional<BlockHandle> handle;
    std::optional<FullFilterReader> prefix;
    std::optional<BlockHandle> prefix_handle;
};

Status ValidatePartitionedFilterIndex(const Block& filter_index, std::uint64_t blocks_end,
                                      bool is_ribbon) {
    std::uint64_t next_offset = 0;
    const Block::EntryVisitor visitor =
        [&](ByteView,                            // GCOVR_EXCL_LINE: GCC 13 misses lambda invocation
            ByteView encoded_value) -> Status {  // GCOVR_EXCL_LINE: GCC 13 misses invocation
        ByteView value = encoded_value;
        const Result<BlockHandle> handle = ConsumeBlockHandle(value);
        if (!handle.has_value() || !value.empty() || !InBlockRegion(*handle, blocks_end)) {
            return std::unexpected(
                Error::Corruption("partitioned filter index value is not a block handle"));
        }
        if (handle->offset < next_offset) {
            return std::unexpected(Error::Corruption("partitioned filter blocks overlap"));
        }
        const bool valid_size =
            is_ribbon ? IsRibbonFilterBlockSize(handle->size) : IsFullFilterBlockSize(handle->size);
        if (!valid_size) {
            return std::unexpected(Error::Corruption("partitioned filter block size is invalid"));
        }
        next_offset = handle->offset + handle->size + BlockTrailerSize;
        return {};
    };
    return filter_index.ValidateEntries(visitor);
}

Result<Block> ReadValidatedPartitionedFilterIndex(const RandomAccessFile& file,
                                                  std::uint64_t blocks_end, BlockHandle handle,
                                                  bool is_ribbon) {
    Result<Block> index = ReadBlock(file, blocks_end, handle);
    if (!index.has_value()) {
        return index;
    }
    const Status valid = ValidatePartitionedFilterIndex(*index, blocks_end, is_ribbon);
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return index;
}

Status ReadNamedPartitionedFilter(const RandomAccessFile& file, std::uint64_t blocks_end,
                                  const Block& meta, std::string_view key, bool is_ribbon,
                                  std::optional<BlockHandle>& handle_out,
                                  std::optional<Block>& index_out) {
    Result<std::optional<BlockHandle>> handle = FindFilterHandle(meta, key);
    if (!handle.has_value()) {
        return std::unexpected(std::move(handle).error());
    }
    if (!handle->has_value()) {
        return {};
    }
    Result<Block> index =
        ReadValidatedPartitionedFilterIndex(file, blocks_end, **handle, is_ribbon);
    if (!index.has_value()) {
        return std::unexpected(std::move(index).error());
    }
    handle_out = **handle;
    index_out.emplace(std::move(*index));
    return {};
}

Result<bool> ReadTwoLevelIndexFlag(const Block& meta) {
    Block::Iterator entry(meta, BytewiseComparator());
    const Status sought = entry.Seek(AsBytes(TwoLevelIndexMetaKey));
    // GCOVR_EXCL_START: full physical validation makes metaindex seek infallible
    if (!sought.has_value()) {
        return std::unexpected(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (!entry.valid() || AsStringView(entry.key()) != TwoLevelIndexMetaKey) {
        return false;
    }
    if (AsStringView(entry.value()) != TwoLevelIndexMetaValue) {
        return std::unexpected(Error::Corruption("table index type is invalid"));
    }
    return true;
}

Status ReadNamedRibbonFilter(const RandomAccessFile& file, std::uint64_t blocks_end,
                             const Block& meta, std::string_view key,
                             std::optional<BlockHandle>& handle_out,
                             std::optional<RibbonFilterReader>& reader_out) {
    Result<std::optional<BlockHandle>> handle = FindFilterHandle(meta, key);
    if (!handle.has_value()) {
        return std::unexpected(std::move(handle).error());
    }
    if (!handle->has_value()) {
        return {};
    }
    if (!IsRibbonFilterBlockSize((**handle).size)) {
        return std::unexpected(Error::Corruption("ribbon filter block size is invalid"));
    }
    Result<BlockContents> contents = ReadStoredBlock(file, blocks_end, **handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    Result<RibbonFilterReader> reader = RibbonFilterReader::Create(std::move(*contents));
    if (!reader.has_value()) {
        return std::unexpected(std::move(reader).error());
    }
    handle_out = **handle;
    reader_out.emplace(std::move(*reader));
    return {};
}

Status ReadNamedFullFilter(const RandomAccessFile& file, std::uint64_t blocks_end,
                           const Block& meta, std::string_view key,
                           std::optional<BlockHandle>& handle_out,
                           std::optional<FullFilterReader>& reader_out) {
    Result<std::optional<BlockHandle>> handle = FindFilterHandle(meta, key);
    if (!handle.has_value()) {
        return std::unexpected(std::move(handle).error());
    }
    if (!handle->has_value()) {
        return {};
    }
    if (!IsFullFilterBlockSize((**handle).size)) {
        return std::unexpected(Error::Corruption("full filter block size is invalid"));
    }
    Result<BlockContents> contents = ReadStoredBlock(file, blocks_end, **handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    Result<FullFilterReader> reader = FullFilterReader::Create(std::move(*contents));
    if (!reader.has_value()) {
        return std::unexpected(std::move(reader).error());
    }
    handle_out = **handle;
    reader_out.emplace(std::move(*reader));
    return {};
}

// Select one recognized whole-key filter layout and, when configured, the
// matching prefix filter; unselected metadata is not decoded.
Status ReadFiltersFromMeta(const RandomAccessFile& file, std::uint64_t blocks_end,
                           const Block& meta, BloomFilterPolicy policy,
                           const PrefixExtractor* prefix_extractor, TableFilters& filters) {
    Status part_ribbon =
        ReadNamedPartitionedFilter(file, blocks_end, meta, PartitionedRibbonMetaKey, true,
                                   filters.handle, filters.partitioned_index);
    if (!part_ribbon.has_value()) {
        return std::unexpected(std::move(part_ribbon).error());
    }
    if (filters.partitioned_index.has_value()) {
        filters.partitioned_is_ribbon = true;
    } else {
        Status part_full =
            ReadNamedPartitionedFilter(file, blocks_end, meta, PartitionedFullFilterMetaKey, false,
                                       filters.handle, filters.partitioned_index);
        if (!part_full.has_value()) {
            return std::unexpected(std::move(part_full).error());
        }
    }
    if (!filters.partitioned_index.has_value()) {
        Status ribbon = ReadNamedRibbonFilter(file, blocks_end, meta, FullRibbonMetaKey,
                                              filters.handle, filters.ribbon);
        if (!ribbon.has_value()) {
            return std::unexpected(std::move(ribbon).error());
        }
    }
    if (!filters.partitioned_index.has_value() && !filters.ribbon.has_value()) {
        Status full = ReadNamedFullFilter(file, blocks_end, meta, FullFilterMetaKey, filters.handle,
                                          filters.full);
        if (!full.has_value()) {
            return std::unexpected(std::move(full).error());
        }
    }
    if (!filters.partitioned_index.has_value() && !filters.ribbon.has_value() &&
        !filters.full.has_value()) {
        Result<std::optional<BlockHandle>> handle =
            FindFilterHandle(meta, FilterMetaindexKey(policy));
        if (!handle.has_value()) {
            return std::unexpected(std::move(handle).error());
        }
        if (handle->has_value()) {
            Result<FilterBlockReader> reader = ReadFilterBlock(file, blocks_end, **handle, policy);
            if (!reader.has_value()) {
                return std::unexpected(std::move(reader).error());
            }
            filters.handle = **handle;
            filters.legacy.emplace(std::move(*reader));
        }
    }
    if (prefix_extractor != nullptr) {
        Status prefix =
            ReadNamedFullFilter(file, blocks_end, meta,
                                PrefixFilterMetaKey(prefix_extractor->Name()),
                                filters.prefix_handle, filters.prefix);
        if (!prefix.has_value()) {
            return std::unexpected(std::move(prefix).error());
        }
    }
    return {};
}

struct RangeDelCollector {
    std::vector<RangeTombstone>* raw;

    Status operator()(ByteView key, ByteView value) const {
        const Result<InternalKeyView> parsed = ParseInternalKey(key);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        if (parsed->kind != ValueKind::RangeDeletion) {
            return std::unexpected(
                Error::Corruption("range deletion block contains non-range-deletion entry"));
        }
        raw->push_back({.start = std::vector<std::byte>(parsed->user_key.begin(),
                                                        parsed->user_key.end()),
                        .end = std::vector<std::byte>(value.begin(), value.end()),
                        .sequence = parsed->sequence});
        return {};
    }
};

Result<std::shared_ptr<const FragmentedRangeTombstoneList>> ReadRangeDeletionsFromMeta(
    const RandomAccessFile& file, std::uint64_t blocks_end, const Block& meta,
    const Comparator& user_comparator) {
    Result<std::optional<BlockHandle>> handle = FindFilterHandle(meta, RangeDelMetaKey);
    if (!handle.has_value()) {
        return std::unexpected(std::move(handle).error());
    }
    if (!handle->has_value()) {
        return std::shared_ptr<const FragmentedRangeTombstoneList>();
    }
    Result<Block> block = ReadBlock(file, blocks_end, **handle);
    if (!block.has_value()) {
        return std::unexpected(std::move(block).error());
    }
    std::vector<RangeTombstone> raw;
    const Status valid = block->ValidateEntries(RangeDelCollector{&raw});
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    auto list = std::make_shared<FragmentedRangeTombstoneList>(raw, user_comparator);
    if (list->empty()) {
        return std::shared_ptr<const FragmentedRangeTombstoneList>();
    }
    return std::shared_ptr<const FragmentedRangeTombstoneList>(std::move(list));
}

}  // namespace

Result<std::unique_ptr<Table>> Table::Open(std::unique_ptr<RandomAccessFile> file,
                                           std::uint64_t file_size,
                                           const InternalKeyComparator& comparator,
                                           const TableOptions& options) {
    if (file == nullptr) {
        return std::unexpected(Error::InvalidArgument("table has no file"));
    }
    if (options.prefix_extractor != nullptr && options.prefix_extractor->Name().empty()) {
        return std::unexpected(Error::InvalidArgument("prefix extractor name must not be empty"));
    }
    if (file_size < FooterSize) {
        return std::unexpected(Error::Corruption("file is too short to be a table"));
    }
    const std::uint64_t blocks_end = file_size - FooterSize;
    Result<Footer> footer = ReadFooter(*file, blocks_end);
    if (!footer.has_value()) {
        return std::unexpected(std::move(footer).error());
    }

    Result<Block> index =
        ReadValidatedIndex(*file, blocks_end, footer->index, options.block_key_format);
    if (!index.has_value()) {
        return std::unexpected(std::move(index).error());
    }

    TableFilters filters;
    std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstones;
    bool two_level_index = false;
    if (options.filter_policy.has_value() || options.load_range_deletions ||
        options.load_partitioned_index) {
        Result<Block> meta = ReadValidatedMetaindex(*file, blocks_end, footer->metaindex);
        if (!meta.has_value()) {
            return std::unexpected(std::move(meta).error());
        }
        Result<bool> two_level = ReadTwoLevelIndexFlag(*meta);
        if (!two_level.has_value()) {
            return std::unexpected(two_level.error());
        }
        two_level_index = *two_level;
        if (options.filter_policy.has_value()) {
            const Status loaded = ReadFiltersFromMeta(*file, blocks_end, *meta,
                                                      *options.filter_policy,
                                                      options.prefix_extractor, filters);
            if (!loaded.has_value()) {
                return std::unexpected(loaded.error());
            }
        }
        Result<std::shared_ptr<const FragmentedRangeTombstoneList>> loaded_rdel =
            ReadRangeDeletionsFromMeta(*file, blocks_end, *meta, comparator.user_comparator());
        if (!loaded_rdel.has_value()) {
            return std::unexpected(std::move(loaded_rdel).error());
        }
        range_tombstones = std::move(*loaded_rdel);
    }

    const std::uint64_t cache_id =
        options.block_cache != nullptr ? options.block_cache->NewId() : 0;
    const bool cache_meta =
        options.cache_index_and_filter_blocks && options.block_cache != nullptr;
    const std::uint64_t meta_cache_id = cache_meta ? options.block_cache->NewId() : 0;

    std::optional<Block> inline_index;
    if (cache_meta && index->cacheable()) {
        const std::size_t charge = index->size();
        auto owned = std::make_unique<const Block>(std::move(*index));
        const auto key = BlockCacheKey(meta_cache_id, IndexCacheKeyOffset);
        static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
            BlockCache::FixedKey(key), std::move(owned), charge)));
    } else {
        inline_index.emplace(std::move(*index));
    }

    std::optional<BlockHandle> cached_filter_handle;
    std::optional<FilterBlockMetadata> cached_filter_meta;
    std::optional<FullFilterMetadata> cached_full_filter_meta;
    std::optional<RibbonFilterMetadata> cached_ribbon_filter_meta;
    bool has_cached_partitioned_filter_index = false;
    std::optional<BlockHandle> cached_prefix_filter_handle;
    std::optional<FullFilterMetadata> cached_prefix_filter_meta;
    if (cache_meta) {
        if (filters.partitioned_index.has_value() && filters.partitioned_index->cacheable()) {
            cached_filter_handle = filters.handle;
            has_cached_partitioned_filter_index = true;
            const std::size_t charge = filters.partitioned_index->size();
            auto owned = std::make_unique<const Block>(std::move(*filters.partitioned_index));
            const auto key = BlockCacheKey(meta_cache_id, FilterCacheKeyOffset);
            static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
                BlockCache::FixedKey(key), std::move(owned), charge)));
            filters.partitioned_index.reset();
        } else if (filters.ribbon.has_value() && filters.ribbon->cacheable()) {
            cached_filter_handle = filters.handle;
            cached_ribbon_filter_meta = filters.ribbon->metadata();
            Block raw = Block::CreateRaw(std::move(*filters.ribbon).ReleaseContents());
            const std::size_t charge = raw.size();
            auto owned = std::make_unique<const Block>(std::move(raw));
            const auto key = BlockCacheKey(meta_cache_id, FilterCacheKeyOffset);
            static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
                BlockCache::FixedKey(key), std::move(owned), charge)));
            filters.ribbon.reset();
        } else if (filters.full.has_value() && filters.full->cacheable()) {
            cached_filter_handle = filters.handle;
            cached_full_filter_meta = filters.full->metadata();
            Block raw = Block::CreateRaw(std::move(*filters.full).ReleaseContents());
            const std::size_t charge = raw.size();
            auto owned = std::make_unique<const Block>(std::move(raw));
            const auto key = BlockCacheKey(meta_cache_id, FilterCacheKeyOffset);
            static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
                BlockCache::FixedKey(key), std::move(owned), charge)));
            filters.full.reset();
        } else if (filters.legacy.has_value() && filters.legacy->cacheable()) {
            cached_filter_handle = filters.handle;
            cached_filter_meta = filters.legacy->metadata();
            Block raw = Block::CreateRaw(std::move(*filters.legacy).ReleaseContents());
            const std::size_t charge = raw.size();
            auto owned = std::make_unique<const Block>(std::move(raw));
            const auto key = BlockCacheKey(meta_cache_id, FilterCacheKeyOffset);
            static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
                BlockCache::FixedKey(key), std::move(owned), charge)));
            filters.legacy.reset();
        }
        if (filters.prefix.has_value() && filters.prefix->cacheable()) {
            cached_prefix_filter_handle = filters.prefix_handle;
            cached_prefix_filter_meta = filters.prefix->metadata();
            Block raw = Block::CreateRaw(std::move(*filters.prefix).ReleaseContents());
            const std::size_t charge = raw.size();
            auto owned = std::make_unique<const Block>(std::move(raw));
            const auto key = BlockCacheKey(meta_cache_id, PrefixFilterCacheKeyOffset);
            static_cast<void>(TakeTrusted(options.block_cache->InsertFixed(
                BlockCache::FixedKey(key), std::move(owned), charge)));
            filters.prefix.reset();
        }
    }

    // GCOVR_EXCL_START: allocation failure propagates as an exception
    auto table = std::unique_ptr<Table>(new Table(
        std::move(file), blocks_end, comparator, options.block_key_format, two_level_index,
        std::move(inline_index), footer->index, std::move(filters.legacy), std::move(filters.full),
        std::move(filters.ribbon), std::move(filters.partitioned_index),
        filters.partitioned_is_ribbon, has_cached_partitioned_filter_index,
        std::move(filters.prefix), cached_filter_handle, cached_filter_meta,
        cached_full_filter_meta, cached_ribbon_filter_meta, cached_prefix_filter_handle,
        cached_prefix_filter_meta, std::move(range_tombstones), options.block_cache, cache_id,
        meta_cache_id));
    // GCOVR_EXCL_STOP
    return table;
}

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
Table::Table(std::unique_ptr<RandomAccessFile> file, std::uint64_t blocks_end,
             const InternalKeyComparator& comparator, BlockKeyFormat block_key_format,
             bool two_level_index, std::optional<Block> index, BlockHandle index_handle,
             std::optional<FilterBlockReader> filter, std::optional<FullFilterReader> full_filter,
             std::optional<RibbonFilterReader> ribbon_filter,
             std::optional<Block> partitioned_filter_index, bool partitioned_filter_is_ribbon,
             bool has_cached_partitioned_filter_index,
             std::optional<FullFilterReader> prefix_filter,
             std::optional<BlockHandle> cached_filter_handle,
             std::optional<FilterBlockMetadata> cached_filter_meta,
             std::optional<FullFilterMetadata> cached_full_filter_meta,
             std::optional<RibbonFilterMetadata> cached_ribbon_filter_meta,
             std::optional<BlockHandle> cached_prefix_filter_handle,
             std::optional<FullFilterMetadata> cached_prefix_filter_meta,
             std::shared_ptr<const FragmentedRangeTombstoneList> range_tombstones,
             BlockCache* block_cache, std::uint64_t cache_id,
             std::uint64_t meta_cache_id) noexcept
    : file_(std::move(file)),
      blocks_end_(blocks_end),
      comparator_(&comparator),
      block_comparator_(block_key_format == BlockKeyFormat::Internal
                            ? static_cast<const Comparator*>(comparator_)
                            : &BytewiseComparator()),
      block_key_format_(block_key_format),
      two_level_index_(two_level_index),
      index_(std::move(index)),
      index_handle_(index_handle),
      filter_(std::move(filter)),
      full_filter_(std::move(full_filter)),
      ribbon_filter_(std::move(ribbon_filter)),
      partitioned_filter_index_(std::move(partitioned_filter_index)),
      partitioned_filter_is_ribbon_(partitioned_filter_is_ribbon),
      has_cached_partitioned_filter_index_(has_cached_partitioned_filter_index),
      prefix_filter_(std::move(prefix_filter)),
      cached_filter_handle_(cached_filter_handle),
      cached_filter_meta_(cached_filter_meta),
      cached_full_filter_meta_(cached_full_filter_meta),
      cached_ribbon_filter_meta_(cached_ribbon_filter_meta),
      cached_prefix_filter_handle_(cached_prefix_filter_handle),
      cached_prefix_filter_meta_(cached_prefix_filter_meta),
      range_tombstones_(std::move(range_tombstones)),
      block_cache_(block_cache),
      cache_id_(cache_id),
      meta_cache_id_(meta_cache_id) {}
// GCOVR_EXCL_STOP

struct Table::PartitionedFilterCursor final {
    std::optional<BlockReference> index_holder;
    std::optional<BlockHandle> part_handle;
    std::optional<BlockReference> part_block;
};

SequenceNumber Table::RangeTombstoneSeq(const LookupKey& key) const noexcept {
    if (range_tombstones_ == nullptr) {
        return 0;
    }
    const SequenceNumber snapshot =
        DecodeInternalKeySequence(DecodeInternalKeyTrailer(key.internal_key()));
    return range_tombstones_->MaxCoveringTombstoneSeq(key.user_key(), snapshot);
}

Result<const Block*> Table::AcquirePartitionedFilterIndex(
    const TableReadOptions& options, std::optional<BlockReference>& holder) const {
    if (partitioned_filter_index_.has_value()) {
        return &*partitioned_filter_index_;
    }
    if (!holder.has_value()) {
        const auto cache_key = BlockCacheKey(meta_cache_id_, FilterCacheKeyOffset);
        if (std::optional<BlockCache::Handle> cached =
                block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
            cached.has_value()) {
            holder.emplace(std::move(*cached));
        } else {
            Result<Block> reloaded = ReadValidatedPartitionedFilterIndex(
                *file_, blocks_end_, *cached_filter_handle_, partitioned_filter_is_ribbon_);
            if (!reloaded.has_value()) {
                return std::unexpected(std::move(reloaded).error());
            }
            if (CanCacheBlock(block_cache_, options, *reloaded)) {
                const std::size_t charge = reloaded->size();
                auto owned = std::make_unique<const Block>(std::move(*reloaded));
                holder.emplace(TakeTrusted(block_cache_->InsertFixed(
                    BlockCache::FixedKey(cache_key), std::move(owned), charge)));
            } else {
                holder.emplace(std::move(*reloaded));
            }
        }
    }
    return &holder->block();
}

Result<Table::BlockReference> Table::ReadPartitionedFilterBlock(
    BlockHandle part_handle, const TableReadOptions& options) const {
    std::array<std::byte, 2 * sizeof(std::uint64_t)> cache_key{};
    if (block_cache_ != nullptr) {
        cache_key = BlockCacheKey(cache_id_, part_handle.offset);
        if (std::optional<BlockCache::Handle> cached =
                block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
            cached.has_value()) {
            return BlockReference(std::move(*cached));
        }
    }
    Result<BlockContents> contents = ReadStoredBlock(*file_, blocks_end_, part_handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    std::optional<Block> block;
    if (partitioned_filter_is_ribbon_) {
        Result<RibbonFilterReader> reader = RibbonFilterReader::Create(std::move(*contents));
        if (!reader.has_value()) {
            return std::unexpected(std::move(reader).error());
        }
        block.emplace(Block::CreateRaw(std::move(*reader).ReleaseContents()));
    } else {
        Result<FullFilterReader> reader = FullFilterReader::Create(std::move(*contents));
        if (!reader.has_value()) {
            return std::unexpected(std::move(reader).error());
        }
        block.emplace(Block::CreateRaw(std::move(*reader).ReleaseContents()));
    }
    if (CanCacheBlock(block_cache_, options, *block)) {
        const std::size_t charge = block->size();
        auto owned = std::make_unique<const Block>(std::move(*block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(*block));
}

Result<bool> Table::PartitionedFilterMayMatch(const ByteView& user_key,
                                              const TableReadOptions& options,
                                              PartitionedFilterCursor& cursor) const {
    const Result<const Block*> filter_index =
        AcquirePartitionedFilterIndex(options, cursor.index_holder);
    if (!filter_index.has_value()) {
        return std::unexpected(filter_index.error());
    }
    Block::Iterator it(**filter_index, comparator_->user_comparator(), BlockKeyFormat::Arbitrary);
    const Status sought = it.Seek(user_key);
    // GCOVR_EXCL_START: validated filter-partition index makes this seek infallible
    if (!sought.has_value()) {
        return std::unexpected(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (!it.valid()) {
        return false;
    }
    const BlockHandle part_handle = IndexHandle(it.value());
    if (!cursor.part_handle.has_value() || cursor.part_handle->offset != part_handle.offset) {
        Result<BlockReference> loaded = ReadPartitionedFilterBlock(part_handle, options);
        if (!loaded.has_value()) {
            return std::unexpected(std::move(loaded).error());
        }
        cursor.part_handle = part_handle;
        cursor.part_block.emplace(std::move(*loaded));
    }
    const ByteView raw = cursor.part_block->block().raw_contents();
    if (partitioned_filter_is_ribbon_) {
        return RibbonFilterReader::KeyMayMatch(raw, RibbonFilterReader::MetadataTrusted(raw),
                                               user_key);
    }
    return FullFilterReader::KeyMayMatch(raw, FullFilterReader::MetadataTrusted(raw), user_key);
}

Result<bool> Table::WholeTableFilterMayMatch(const ByteView& user_key,
                                             const TableReadOptions& options,
                                             std::optional<BlockReference>& cached_filter,
                                             PartitionedFilterCursor& partitioned_cursor) const {
    if (has_partitioned_filter()) {
        return PartitionedFilterMayMatch(user_key, options, partitioned_cursor);
    }
    if (ribbon_filter_.has_value()) {
        return ribbon_filter_->KeyMayMatch(user_key);
    }
    if (full_filter_.has_value()) {
        return full_filter_->KeyMayMatch(user_key);
    }
    if (cached_ribbon_filter_meta_.has_value() || cached_full_filter_meta_.has_value()) {
        if (!cached_filter.has_value()) {
            Result<BlockReference> loaded = ReadCachedFilterBlock(options);
            if (!loaded.has_value()) {
                return std::unexpected(std::move(loaded).error());
            }
            cached_filter.emplace(std::move(*loaded));
        }
        if (cached_ribbon_filter_meta_.has_value()) {
            return RibbonFilterReader::KeyMayMatch(cached_filter->block().raw_contents(),
                                                   *cached_ribbon_filter_meta_, user_key);
        }
        return FullFilterReader::KeyMayMatch(cached_filter->block().raw_contents(),
                                             *cached_full_filter_meta_, user_key);
    }
    return true;
}

Result<TableLookupKind> Table::Get(const LookupKey& key, std::vector<std::byte>& value,
                                   const TableReadOptions& options) const {
    const SequenceNumber tomb_seq = RangeTombstoneSeq(key);
    const TableLookupKind miss_kind =
        tomb_seq > 0 ? TableLookupKind::Deletion : TableLookupKind::Missing;

    std::optional<BlockReference> cached_filter;
    PartitionedFilterCursor partitioned_cursor;
    const Result<bool> may_match =
        WholeTableFilterMayMatch(key.user_key(), options, cached_filter, partitioned_cursor);
    if (!may_match.has_value()) {
        return std::unexpected(may_match.error());
    }
    if (!*may_match) {
        return miss_kind;
    }

    std::optional<BlockReference> cached_index;
    const Result<const Block*> index_block = AcquireIndex(options, cached_index);
    if (!index_block.has_value()) {
        return std::unexpected(index_block.error());
    }
    Block::Iterator index(**index_block, *block_comparator_, block_key_format_);
    const Status index_sought = index.Seek(key.internal_key());
    // GCOVR_EXCL_START: full physical index validation makes this seek infallible
    if (!index_sought.has_value()) {
        return std::unexpected(index_sought.error());
    }
    // GCOVR_EXCL_STOP
    if (!index.valid()) {
        return miss_kind;
    }
    BlockHandle handle = IndexHandle(index.value());
    if (two_level_index_) {
        const Result<BlockReference> leaf_block = ReadLeafIndexBlock(handle, options);
        if (!leaf_block.has_value()) {
            return std::unexpected(leaf_block.error());
        }
        Block::Iterator leaf(leaf_block->block(), *block_comparator_, block_key_format_);
        const Status leaf_sought = leaf.Seek(key.internal_key());
        // GCOVR_EXCL_START: validated leaf index makes this seek infallible
        if (!leaf_sought.has_value()) {
            return std::unexpected(leaf_sought.error());
        }
        // GCOVR_EXCL_STOP
        if (!leaf.valid()) {
            return miss_kind;
        }
        handle = IndexHandle(leaf.value());
    }
    if (filter_.has_value()) {
        if (!filter_->KeyMayMatch(handle.offset, key.user_key())) {
            return miss_kind;
        }
    } else if (cached_filter_meta_.has_value()) {
        const Result<BlockReference> filter_block = ReadCachedFilterBlock(options);
        if (!filter_block.has_value()) {
            return std::unexpected(filter_block.error());
        }
        if (!FilterBlockReader::KeyMayMatch(filter_block->block().raw_contents(),
                                            *cached_filter_meta_, handle.offset, key.user_key())) {
            return miss_kind;
        }
    }

    const Result<BlockReference> block = ReadDataBlock(handle, options);
    if (!block.has_value()) {
        return std::unexpected(block.error());
    }
    return LookupDataBlock(block->block(), key, value, tomb_seq);
}

void Table::MultiGet(std::span<TableMultiGetItem> items, const TableReadOptions& options) const {
    if (items.empty()) {
        return;
    }
    std::optional<BlockReference> cached_filter;
    PartitionedFilterCursor partitioned_cursor;
    std::optional<BlockReference> cached_index;
    std::optional<Block::Iterator> index;
    bool index_positioned = false;
    bool index_past_end = false;
    std::optional<BlockHandle> current_leaf_handle;
    std::optional<BlockReference> current_leaf_block;
    std::optional<Block::Iterator> leaf_index;
    bool leaf_positioned = false;
    std::optional<BlockHandle> current_handle;
    std::optional<BlockReference> current_block;
    std::optional<Block::Iterator> data_iter;

    for (TableMultiGetItem& item : items) {
        const LookupKey& key = *item.key;
        const SequenceNumber tomb_seq = RangeTombstoneSeq(key);
        const TableLookupKind miss_kind =
            tomb_seq > 0 ? TableLookupKind::Deletion : TableLookupKind::Missing;
        const Result<bool> may_match =
            WholeTableFilterMayMatch(key.user_key(), options, cached_filter, partitioned_cursor);
        if (!may_match.has_value()) {
            item.result = std::unexpected(may_match.error());
            continue;
        }
        if (!*may_match) {
            item.result = miss_kind;
            continue;
        }
        if (index_past_end) {
            item.result = miss_kind;
            continue;
        }
        if (!index.has_value()) {
            const Result<const Block*> index_block = AcquireIndex(options, cached_index);
            if (!index_block.has_value()) {
                item.result = std::unexpected(index_block.error());
                continue;
            }
            index.emplace(**index_block, *block_comparator_, block_key_format_);
        }
        if (!index_positioned || block_comparator_->Compare(key.internal_key(), index->key()) > 0) {
            const Status index_sought = index->Seek(key.internal_key());
            // GCOVR_EXCL_START: full physical index validation makes this seek infallible
            if (!index_sought.has_value()) {
                index_positioned = false;
                item.result = std::unexpected(index_sought.error());
                continue;
            }
            // GCOVR_EXCL_STOP
            index_positioned = true;
            if (!index->valid()) {
                index_past_end = true;
                if (data_iter.has_value()) {
                    data_iter->Detach();
                }
                current_handle.reset();
                current_block.reset();
                item.result = miss_kind;
                continue;
            }
        }
        BlockHandle handle = IndexHandle(index->value());
        if (two_level_index_) {
            if (!current_leaf_handle.has_value() || current_leaf_handle->offset != handle.offset) {
                Result<BlockReference> leaf_block = ReadLeafIndexBlock(handle, options);
                if (!leaf_block.has_value()) {
                    item.result = std::unexpected(std::move(leaf_block).error());
                    continue;
                }
                if (leaf_index.has_value()) {
                    leaf_index->Detach();
                }
                current_leaf_handle = handle;
                current_leaf_block.emplace(std::move(*leaf_block));
                if (leaf_index.has_value()) {
                    leaf_index->Reset(current_leaf_block->block());
                } else {
                    leaf_index.emplace(current_leaf_block->block(), *block_comparator_,
                                       block_key_format_);
                }
                leaf_positioned = false;
            }
            if (!leaf_positioned ||
                block_comparator_->Compare(key.internal_key(), leaf_index->key()) > 0) {
                const Status leaf_sought = leaf_index->Seek(key.internal_key());
                // GCOVR_EXCL_START: validated leaf index makes this seek infallible
                if (!leaf_sought.has_value()) {
                    leaf_positioned = false;
                    item.result = std::unexpected(leaf_sought.error());
                    continue;
                }
                // GCOVR_EXCL_STOP
                leaf_positioned = leaf_index->valid();
                if (!leaf_positioned) {
                    item.result = miss_kind;
                    continue;
                }
            }
            handle = IndexHandle(leaf_index->value());
        }
        if (filter_.has_value()) {
            if (!filter_->KeyMayMatch(handle.offset, key.user_key())) {
                item.result = miss_kind;
                continue;
            }
        } else if (cached_filter_meta_.has_value()) {
            if (!cached_filter.has_value()) {
                Result<BlockReference> loaded = ReadCachedFilterBlock(options);
                if (!loaded.has_value()) {
                    item.result = std::unexpected(std::move(loaded).error());
                    continue;
                }
                cached_filter.emplace(std::move(*loaded));
            }
            if (!FilterBlockReader::KeyMayMatch(cached_filter->block().raw_contents(),
                                                *cached_filter_meta_, handle.offset,
                                                key.user_key())) {
                item.result = miss_kind;
                continue;
            }
        }
        if (!current_handle.has_value() || current_handle->offset != handle.offset) {
            Result<BlockReference> block = ReadDataBlock(handle, options);
            if (!block.has_value()) {
                item.result = std::unexpected(std::move(block).error());
                continue;
            }
            if (data_iter.has_value()) {
                data_iter->Detach();
            }
            current_handle = handle;
            current_block.emplace(std::move(*block));
            if (data_iter.has_value()) {
                data_iter->Reset(current_block->block());
            } else {
                data_iter.emplace(current_block->block(), *block_comparator_, block_key_format_);
            }
        }
        item.result = LookupInBlockIterator(*data_iter, key, *item.value, tomb_seq);
    }
}

Result<TableLookupKind> Table::LookupDataBlock(const Block& block, const LookupKey& key,
                                               std::vector<std::byte>& value,
                                               SequenceNumber tomb_seq) const {
    Block::Iterator entry(block, *block_comparator_, block_key_format_);
    return LookupInBlockIterator(entry, key, value, tomb_seq);
}

Result<TableLookupKind> Table::LookupInBlockIterator(Block::Iterator& entry, const LookupKey& key,
                                                     std::vector<std::byte>& value,
                                                     SequenceNumber tomb_seq) const {
    const TableLookupKind miss_kind =
        tomb_seq > 0 ? TableLookupKind::Deletion : TableLookupKind::Missing;
    const Status data_sought = entry.Seek(key.internal_key());
    if (!data_sought.has_value()) {
        return std::unexpected(data_sought.error());
    }
    if (!entry.valid()) {
        return miss_kind;
    }
    const Result<InternalKeyView> parsed = ParseInternalKey(entry.key());
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    if (comparator_->user_comparator().Compare(parsed->user_key, key.user_key()) != 0) {
        return miss_kind;
    }
    if (parsed->kind == ValueKind::Deletion || tomb_seq > parsed->sequence) {
        return TableLookupKind::Deletion;
    }
    CopyLookupValue(entry.value(), value);
    return TableLookupKind::Value;
}

Result<Table::BlockReference> Table::ReadIndexBlock(const TableReadOptions& options) const {
    const auto cache_key = BlockCacheKey(meta_cache_id_, IndexCacheKeyOffset);
    if (std::optional<BlockCache::Handle> cached =
            block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
        cached.has_value()) {
        return BlockReference(std::move(*cached));
    }
    Result<Block> block =
        ReadValidatedIndex(*file_, blocks_end_, index_handle_, block_key_format_);
    if (!block.has_value()) {
        return std::unexpected(std::move(block).error());
    }
    if (CanCacheBlock(block_cache_, options, *block)) {
        const std::size_t charge = block->size();
        auto owned = std::make_unique<const Block>(std::move(*block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(*block));
}

Result<Table::BlockReference> Table::ReadLeafIndexBlock(BlockHandle leaf_handle,
                                                        const TableReadOptions& options) const {
    std::array<std::byte, 2 * sizeof(std::uint64_t)> cache_key{};
    if (block_cache_ != nullptr) {
        cache_key = BlockCacheKey(cache_id_, leaf_handle.offset);
        if (std::optional<BlockCache::Handle> cached =
                block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
            cached.has_value()) {
            return BlockReference(std::move(*cached));
        }
    }
    Result<Block> block =
        ReadValidatedIndex(*file_, blocks_end_, leaf_handle, block_key_format_);
    if (!block.has_value()) {
        return std::unexpected(std::move(block).error());
    }
    if (block->empty()) {
        return std::unexpected(Error::Corruption("table leaf index block is empty"));
    }
    if (CanCacheBlock(block_cache_, options, *block)) {
        const std::size_t charge = block->size();
        auto owned = std::make_unique<const Block>(std::move(*block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(*block));
}

Result<bool> Table::PrefixMayMatch(const ByteView& prefix, const TableReadOptions& options) const {
    if (prefix_filter_.has_value()) {
        return prefix_filter_->KeyMayMatch(prefix);
    }
    if (cached_prefix_filter_meta_.has_value()) {
        const Result<BlockReference> filter_block = ReadCachedFullFilterBlock(
            PrefixFilterCacheKeyOffset, *cached_prefix_filter_handle_, *cached_prefix_filter_meta_,
            options);
        if (!filter_block.has_value()) {
            return std::unexpected(filter_block.error());
        }
        return FullFilterReader::KeyMayMatch(filter_block->block().raw_contents(),
                                             *cached_prefix_filter_meta_, prefix);
    }
    return true;
}

Result<std::uint64_t> Table::ApproximateOffsetOf(const ByteView& key,
                                                 const TableReadOptions& options) const {
    if (block_key_format_ == BlockKeyFormat::Internal) {
        const Result<InternalKeyView> parsed = ParseInternalKey(key);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
    }
    std::optional<BlockReference> cached_index;
    const Result<const Block*> index_block = AcquireIndex(options, cached_index);
    if (!index_block.has_value()) {
        return std::unexpected(index_block.error());
    }
    Block::Iterator index(**index_block, *block_comparator_, block_key_format_);
    const Status sought = index.Seek(key);
    // GCOVR_EXCL_START: validated index bytes and target make this seek infallible
    if (!sought.has_value()) {
        return std::unexpected(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (index.valid()) {
        const BlockHandle handle = IndexHandle(index.value());
        if (!two_level_index_) {
            return handle.offset;
        }
        const Result<BlockReference> leaf_block = ReadLeafIndexBlock(handle, options);
        if (!leaf_block.has_value()) {
            return std::unexpected(leaf_block.error());
        }
        Block::Iterator leaf(leaf_block->block(), *block_comparator_, block_key_format_);
        const Status leaf_sought = leaf.Seek(key);
        // GCOVR_EXCL_START: validated leaf index bytes and target make this seek infallible
        if (!leaf_sought.has_value()) {
            return std::unexpected(leaf_sought.error());
        }
        // GCOVR_EXCL_STOP
        if (leaf.valid()) {
            return IndexHandle(leaf.value()).offset;
        }
    }
    return blocks_end_;
}

Result<Table::BlockReference> Table::ReadCachedFullFilterBlock(
    std::uint64_t key_offset, BlockHandle handle, const FullFilterMetadata& expected_meta,
    const TableReadOptions& options) const {
    const auto cache_key = BlockCacheKey(meta_cache_id_, key_offset);
    if (std::optional<BlockCache::Handle> cached =
            block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
        cached.has_value()) {
        return BlockReference(std::move(*cached));
    }
    Result<BlockContents> contents = ReadStoredBlock(*file_, blocks_end_, handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    Result<FullFilterReader> reader = FullFilterReader::Create(std::move(*contents));
    if (!reader.has_value() || !reader->metadata().SameLayout(expected_meta)) {
        return std::unexpected(Error::Corruption("reloaded full filter block is invalid"));
    }
    Block block = Block::CreateRaw(std::move(*reader).ReleaseContents());
    if (CanCacheBlock(block_cache_, options, block)) {
        const std::size_t charge = block.size();
        auto owned = std::make_unique<const Block>(std::move(block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(block));
}

Result<Table::BlockReference> Table::ReadCachedRibbonFilterBlock(
    BlockHandle handle, const RibbonFilterMetadata& expected_meta,
    const TableReadOptions& options) const {
    const auto cache_key = BlockCacheKey(meta_cache_id_, FilterCacheKeyOffset);
    if (std::optional<BlockCache::Handle> cached =
            block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
        cached.has_value()) {
        return BlockReference(std::move(*cached));
    }
    Result<BlockContents> contents = ReadStoredBlock(*file_, blocks_end_, handle);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    Result<RibbonFilterReader> reader = RibbonFilterReader::Create(std::move(*contents));
    if (!reader.has_value() || !reader->metadata().SameLayout(expected_meta)) {
        return std::unexpected(Error::Corruption("reloaded ribbon filter block is invalid"));
    }
    Block block = Block::CreateRaw(std::move(*reader).ReleaseContents());
    if (CanCacheBlock(block_cache_, options, block)) {
        const std::size_t charge = block.size();
        auto owned = std::make_unique<const Block>(std::move(block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(block));
}

Result<Table::BlockReference> Table::ReadCachedFilterBlock(const TableReadOptions& options) const {
    if (cached_ribbon_filter_meta_.has_value()) {
        return ReadCachedRibbonFilterBlock(*cached_filter_handle_, *cached_ribbon_filter_meta_,
                                           options);
    }
    if (cached_full_filter_meta_.has_value()) {
        return ReadCachedFullFilterBlock(FilterCacheKeyOffset, *cached_filter_handle_,
                                         *cached_full_filter_meta_, options);
    }
    const auto cache_key = BlockCacheKey(meta_cache_id_, FilterCacheKeyOffset);
    if (std::optional<BlockCache::Handle> cached =
            block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
        cached.has_value()) {
        return BlockReference(std::move(*cached));
    }
    Result<BlockContents> contents = ReadStoredBlock(*file_, blocks_end_, *cached_filter_handle_);
    if (!contents.has_value()) {
        return std::unexpected(std::move(contents).error());
    }
    Result<FilterBlockReader> reader =
        FilterBlockReader::Create(std::move(*contents), cached_filter_meta_->policy);
    if (!reader.has_value() || !reader->metadata().SameLayout(*cached_filter_meta_)) {
        return std::unexpected(Error::Corruption("reloaded filter block is invalid"));
    }
    Block block = Block::CreateRaw(std::move(*reader).ReleaseContents());
    if (CanCacheBlock(block_cache_, options, block)) {
        const std::size_t charge = block.size();
        auto owned = std::make_unique<const Block>(std::move(block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(block));
}

Result<const Block*> Table::AcquireIndex(const TableReadOptions& options,
                                         std::optional<BlockReference>& holder) const {
    if (index_.has_value()) {
        return &*index_;
    }
    Result<BlockReference> loaded = ReadIndexBlock(options);
    if (!loaded.has_value()) {
        return std::unexpected(std::move(loaded).error());
    }
    holder.emplace(std::move(*loaded));
    return &holder->block();
}

Result<Table::BlockReference> Table::ReadDataBlock(BlockHandle handle,
                                                   const TableReadOptions& options,
                                                   ReadaheadState* readahead) const {
    std::array<std::byte, 2 * sizeof(std::uint64_t)> cache_key{};
    if (block_cache_ != nullptr) {
        cache_key = BlockCacheKey(cache_id_, handle.offset);
        std::optional<BlockCache::Handle> cached =
            block_cache_->LookupFixed(BlockCache::FixedKey(cache_key));
        if (cached.has_value()) {
            return BlockReference(std::move(*cached));
        }
    }

    auto read_uncached = [&]() -> Result<Block> {
        if (readahead == nullptr) {
            return ReadBlock(*file_, blocks_end_, handle);
        }
        const std::size_t stored_size = static_cast<std::size_t>(handle.size) + BlockTrailerSize;
        if (const std::optional<ByteView> view = file_->TryReadView(handle.offset, stored_size);
            view.has_value()) {
            Result<BlockContents> contents = DecodeStoredBlock(*view);
            if (!contents.has_value()) {
                return std::unexpected(std::move(contents).error());
            }
            return Block::Create(std::move(*contents));
        }
        if (const std::optional<ByteView> buffered =
                readahead->TrySlice(handle.offset, stored_size);
            buffered.has_value()) {
            readahead->expected_offset = handle.offset + stored_size;
            return DecodeOwnedBlockFromSlice(*buffered);
        }
        std::size_t target_window = options.readahead_size;
        if (target_window == 0 && options.auto_readahead) {
            if (handle.offset == readahead->expected_offset) {
                ++readahead->consecutive_reads;
                if (readahead->consecutive_reads >= ReadaheadState::SequentialTriggerCount) {
                    readahead->window_size =
                        readahead->window_size == 0
                            ? ReadaheadState::InitialSize
                            : std::min(readahead->window_size * 2U, ReadaheadState::MaxSize);
                    target_window = readahead->window_size;
                }
            } else {
                readahead->consecutive_reads = 1;
                readahead->window_size = 0;
            }
        }
        readahead->expected_offset = handle.offset + stored_size;
        if (target_window > stored_size) {
            const auto read_len = static_cast<std::size_t>(
                std::min<std::uint64_t>(target_window, blocks_end_ - handle.offset));
            readahead->buf.resize(read_len);
            const Status read = ReadExactly(*file_, handle.offset, readahead->buf);
            if (!read.has_value()) {
                readahead->buf.clear();
                return std::unexpected(read.error());
            }
            readahead->buf_offset = handle.offset;
            return DecodeOwnedBlockFromSlice(ByteView(readahead->buf).first(stored_size));
        }
        return ReadBlock(*file_, blocks_end_, handle);
    };

    Result<Block> block = read_uncached();
    if (!block.has_value()) {
        return std::unexpected(std::move(block).error());
    }
    if (block->empty()) {
        return std::unexpected(Error::Corruption("table data block is empty"));
    }
    if (CanCacheBlock(block_cache_, options, *block)) {
        const std::size_t charge = block->size();
        auto owned = std::make_unique<const Block>(std::move(*block));
        return BlockReference(TakeTrusted(
            block_cache_->InsertFixed(BlockCache::FixedKey(cache_key), std::move(owned), charge)));
    }
    return BlockReference(std::move(*block));
}

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
Table::Iterator::Iterator(const Table& table, const TableReadOptions& options) noexcept
    : table_(&table), options_(options) {
    if (table.index_.has_value()) {
        index_.emplace(*table.index_, *table.block_comparator_, table.block_key_format_);
    }
}
// GCOVR_EXCL_STOP

Status Table::Iterator::EnsureIndex() {
    if (index_.has_value()) {
        return {};
    }
    Result<BlockReference> loaded = table_->ReadIndexBlock(options_);
    if (!loaded.has_value()) {
        return std::unexpected(std::move(loaded).error());
    }
    index_block_.emplace(std::move(*loaded));
    index_.emplace(index_block_->block(), *table_->block_comparator_, table_->block_key_format_);
    return {};
}

ByteView Table::Iterator::key() const noexcept { return data_->key(); }

ByteView Table::Iterator::value() const noexcept { return data_->value(); }

Status Table::Iterator::SeekToFirst() {
    readahead_.Reset();
    if (const Status ready = EnsureIndex(); !ready.has_value()) {
        return Fail(ready.error());
    }
    const Status sought = index_->SeekToFirst();
    // GCOVR_EXCL_START: full physical index validation makes this move infallible
    if (!sought.has_value()) {
        return Fail(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (table_->two_level_index_) {
        if (const Status leaf = LoadLeafIndex(Edge::First); !leaf.has_value()) {
            return Fail(leaf.error());
        }
    }
    return EnterBlock(Edge::First);
}

Status Table::Iterator::SeekToLast() {
    readahead_.Reset();
    if (const Status ready = EnsureIndex(); !ready.has_value()) {
        return Fail(ready.error());
    }
    const Status sought = index_->SeekToLast();
    // GCOVR_EXCL_START: full physical index validation makes this move infallible
    if (!sought.has_value()) {
        return Fail(sought.error());
    }
    // GCOVR_EXCL_STOP
    if (table_->two_level_index_) {
        if (const Status leaf = LoadLeafIndex(Edge::Last); !leaf.has_value()) {
            return Fail(leaf.error());
        }
    }
    return EnterBlock(Edge::Last);
}

Status Table::Iterator::Seek(const ByteView& target) {
    readahead_.Reset();
    if (table_->block_key_format_ == BlockKeyFormat::Internal) {
        const Result<InternalKeyView> parsed = ParseInternalKey(target);
        if (!parsed.has_value()) {
            return Fail(parsed.error());
        }
    }
    if (const Status ready = EnsureIndex(); !ready.has_value()) {
        return Fail(ready.error());
    }
    const Status index_sought = index_->Seek(target);
    // GCOVR_EXCL_START: validated index bytes and target make this seek infallible
    if (!index_sought.has_value()) {
        return Fail(index_sought.error());
    }
    // GCOVR_EXCL_STOP
    if (table_->two_level_index_) {
        if (const Status leaf = LoadLeafIndex(std::nullopt); !leaf.has_value()) {
            return Fail(leaf.error());
        }
        if (!leaf_index_active_) {
            DetachData();
            return {};
        }
        const Status leaf_sought = leaf_index_->Seek(target);
        // GCOVR_EXCL_START: validated leaf index bytes and target make this seek infallible
        if (!leaf_sought.has_value()) {
            return Fail(leaf_sought.error());
        }
        // GCOVR_EXCL_STOP
        if (!leaf_index_->valid()) {
            const Status next_top = index_->Next();
            // GCOVR_EXCL_START: full physical index validation makes this move infallible
            if (!next_top.has_value()) {
                return Fail(next_top.error());
            }
            // GCOVR_EXCL_STOP
            if (const Status next_leaf = LoadLeafIndex(Edge::First); !next_leaf.has_value()) {
                return Fail(next_leaf.error());
            }
            return EnterBlock(Edge::First);
        }
    }
    const Status loaded = LoadBlock();
    if (!loaded.has_value()) {
        return Fail(loaded.error());
    }
    if (!data_active_) {
        return {};
    }
    const Status data_sought = data_->Seek(target);
    if (!data_sought.has_value()) {
        return Fail(data_sought.error());
    }
    if (data_->valid()) {
        return {};
    }
    // The target follows the block's last key, and the next block starts after
    // the target.
    if (const Status advanced = AdvanceIndex(); !advanced.has_value()) {
        return Fail(advanced.error());
    }
    return EnterBlock(Edge::First);
}

Status Table::Iterator::Next() {
    const Status advanced_data = data_->Next();
    if (!advanced_data.has_value()) {
        return Fail(advanced_data.error());
    }
    if (data_->valid()) {
        return {};
    }
    if (const Status advanced_index = AdvanceIndex(); !advanced_index.has_value()) {
        return Fail(advanced_index.error());
    }
    return EnterBlock(Edge::First);
}

Status Table::Iterator::Prev() {
    const Status retreated_data = data_->Prev();
    if (!retreated_data.has_value()) {
        return Fail(retreated_data.error());
    }
    if (data_->valid()) {
        return {};
    }
    readahead_.Reset();
    if (const Status retreated_index = RetreatIndex(); !retreated_index.has_value()) {
        return Fail(retreated_index.error());
    }
    return EnterBlock(Edge::Last);
}

void Table::Iterator::DetachData() noexcept {
    if (data_.has_value()) {
        data_->Detach();
    }
    block_.reset();
    block_handle_ = {};
    data_active_ = false;
}

void Table::Iterator::DetachLeafIndex() noexcept {
    DetachData();
    if (leaf_index_.has_value()) {
        leaf_index_->Detach();
    }
    leaf_index_block_.reset();
    leaf_index_handle_ = {};
    leaf_index_active_ = false;
}

Block::Iterator& Table::Iterator::ActiveIndex() noexcept {
    return table_->two_level_index_ ? *leaf_index_ : *index_;
}

Status Table::Iterator::LoadLeafIndex(std::optional<Edge> edge) {
    if (!index_->valid()) {
        DetachLeafIndex();
        return {};
    }
    const ByteView handle = index_->value();
    const bool same_leaf = leaf_index_active_ && handle.size() == leaf_index_handle_.size() &&
                           std::memcmp(handle.data(), leaf_index_handle_.data(), handle.size()) == 0;
    if (!same_leaf) {
        DetachLeafIndex();
        Result<BlockReference> loaded = table_->ReadLeafIndexBlock(IndexHandle(handle), options_);
        if (!loaded.has_value()) {
            return std::unexpected(std::move(loaded).error());
        }
        leaf_index_block_.emplace(std::move(*loaded));
        if (leaf_index_.has_value()) {
            leaf_index_->Reset(leaf_index_block_->block());
        } else {
            leaf_index_.emplace(leaf_index_block_->block(), *table_->block_comparator_,
                                table_->block_key_format_);
        }
        leaf_index_handle_ = handle;
        leaf_index_active_ = true;
    }
    if (edge.has_value()) {
        const Status positioned =
            *edge == Edge::First ? leaf_index_->SeekToFirst() : leaf_index_->SeekToLast();
        // GCOVR_EXCL_START: validated non-empty leaf index makes edge seek infallible
        if (!positioned.has_value()) {
            return std::unexpected(positioned.error());
        }
        // GCOVR_EXCL_STOP
    }
    return {};
}

Status Table::Iterator::AdvanceIndex() {
    if (!table_->two_level_index_) {
        const Status advanced = index_->Next();
        // GCOVR_EXCL_START: full physical index validation makes this move infallible
        if (!advanced.has_value()) {
            return std::unexpected(advanced.error());
        }
        // GCOVR_EXCL_STOP
        return {};
    }
    const Status advanced_leaf = leaf_index_->Next();
    // GCOVR_EXCL_START: validated leaf index makes this move infallible
    if (!advanced_leaf.has_value()) {
        return std::unexpected(advanced_leaf.error());
    }
    // GCOVR_EXCL_STOP
    if (leaf_index_->valid()) {
        return {};
    }
    const Status advanced_top = index_->Next();
    // GCOVR_EXCL_START: full physical index validation makes this move infallible
    if (!advanced_top.has_value()) {
        return std::unexpected(advanced_top.error());
    }
    // GCOVR_EXCL_STOP
    return LoadLeafIndex(Edge::First);
}

Status Table::Iterator::RetreatIndex() {
    if (!table_->two_level_index_) {
        const Status retreated = index_->Prev();
        // GCOVR_EXCL_START: full physical index validation makes this move infallible
        if (!retreated.has_value()) {
            return std::unexpected(retreated.error());
        }
        // GCOVR_EXCL_STOP
        return {};
    }
    const Status retreated_leaf = leaf_index_->Prev();
    // GCOVR_EXCL_START: validated leaf index makes this move infallible
    if (!retreated_leaf.has_value()) {
        return std::unexpected(retreated_leaf.error());
    }
    // GCOVR_EXCL_STOP
    if (leaf_index_->valid()) {
        return {};
    }
    const Status retreated_top = index_->Prev();
    // GCOVR_EXCL_START: full physical index validation makes this move infallible
    if (!retreated_top.has_value()) {
        return std::unexpected(retreated_top.error());
    }
    // GCOVR_EXCL_STOP
    return LoadLeafIndex(Edge::Last);
}

Status Table::Iterator::LoadBlock() {
    if (table_->two_level_index_ && !leaf_index_active_) {
        DetachData();
        return {};
    }
    Block::Iterator& active = ActiveIndex();
    if (!active.valid()) {
        DetachData();
        return {};
    }
    const ByteView handle = active.value();
    // Validated index handles are non-empty, so both data pointers are non-null.
    if (data_active_ && handle.size() == block_handle_.size() &&
        std::memcmp(handle.data(), block_handle_.data(), handle.size()) == 0) {
        return {};
    }
    DetachData();
    Result<BlockReference> block =
        table_->ReadDataBlock(IndexHandle(handle), options_, &readahead_);
    if (!block.has_value()) {
        return std::unexpected(std::move(block).error());
    }
    block_.emplace(std::move(*block));
    if (data_.has_value()) {
        data_->Reset(block_->block());
    } else {
        data_.emplace(block_->block(), *table_->block_comparator_, table_->block_key_format_);
    }
    block_handle_ = handle;
    data_active_ = true;
    return {};
}

Status Table::Iterator::EnterBlock(Edge edge) {
    const Status loaded = LoadBlock();
    if (!loaded.has_value()) {
        return Fail(loaded.error());
    }
    if (data_active_) {
        Status positioned;
        if (edge == Edge::First) {
            positioned = data_->SeekToFirst();
        } else {
            positioned = data_->SeekToLast();
        }
        if (!positioned.has_value()) {
            return Fail(positioned.error());
        }
        if (!data_->valid()) {
            return Fail(Error::Corruption("table data block has no reachable entry"));
        }
        return {};
    }
    return {};
}

Status Table::Iterator::Fail(Error error) {
    DetachLeafIndex();
    return std::unexpected(std::move(error));
}

}  // namespace modern_leveldb
