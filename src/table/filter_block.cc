#include "table/filter_block.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <utility>
#include <vector>

#include "base/coding_internal.h"
#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/result.h"
#include "table/bloom_filter.h"

namespace modern_leveldb {
namespace {

// Each filter covers the data blocks that start in one 2 KiB range.
constexpr unsigned int FilterRangeShift = 11;
constexpr std::size_t Fixed32Size = sizeof(std::uint32_t);
// The array offset and the range shift end the block.
constexpr std::size_t FilterTrailerSize = Fixed32Size + 1;
constexpr std::uint64_t MaximumBlockSize = std::numeric_limits<std::uint32_t>::max();

enum class FilterLayoutIssue {
    None,
    TooShort,
    UnsupportedRange,
    MalformedArray,
};

struct FilterBlockLayout {
    std::size_t array_offset;
    std::size_t filter_count;
};

std::unexpected<Error> BlockTooLarge() {
    return std::unexpected(Error::InvalidArgument("filter block would exceed uint32 size"));
}

FilterLayoutIssue DecodeFilterLayout(ByteView data, FilterBlockLayout& layout) noexcept {
    if (data.size() < FilterTrailerSize) {
        return FilterLayoutIssue::TooShort;
    }
    if (std::to_integer<unsigned int>(data.back()) != FilterRangeShift) {
        return FilterLayoutIssue::UnsupportedRange;
    }
    const std::size_t offsets_end = data.size() - FilterTrailerSize;
    const std::size_t array_offset =
        DecodeFixedTrusted<std::uint32_t>(data.subspan(offsets_end).first<Fixed32Size>());
    if (array_offset > offsets_end || (offsets_end - array_offset) % Fixed32Size != 0) {
        return FilterLayoutIssue::MalformedArray;
    }
    const FilterBlockLayout complete{
        .array_offset = array_offset,
        .filter_count = (offsets_end - array_offset) / Fixed32Size,
    };
    layout = complete;
    return FilterLayoutIssue::None;
}

}  // namespace

Status FilterBlockBuilder::StartBlock(std::uint64_t block_offset) {
    const std::uint64_t filter_index = block_offset >> FilterRangeShift;
    if (filter_index == filter_offsets_.size()) {
        return {};
    }

    // Every earlier range gets a filter, starting with the pending keys.
    const std::uint64_t pending_size =
        key_starts_.empty() ? 0 : policy_.FilterSize(key_starts_.size());
    const std::uint64_t finished_size =
        pending_size + result_.size() + Fixed32Size * filter_index + FilterTrailerSize;
    if (finished_size > MaximumBlockSize) {
        return BlockTooLarge();
    }
    while (filter_offsets_.size() < filter_index) {
        GenerateFilter();
    }
    return {};
}

Status FilterBlockBuilder::AddKey(ByteView key) {
    const std::uint64_t finished_size =
        std::uint64_t{policy_.FilterSize(key_starts_.size() + 1)} + result_.size() +
        Fixed32Size * (filter_offsets_.size() + 1) + FilterTrailerSize;
    if (finished_size > MaximumBlockSize) {
        return BlockTooLarge();
    }
    key_starts_.push_back(keys_.size());
    keys_.insert(keys_.end(), key.begin(), key.end());
    return {};
}

ByteView FilterBlockBuilder::Finish() {
    if (!key_starts_.empty()) {
        GenerateFilter();
    }
    const auto array_offset = static_cast<std::uint32_t>(result_.size());
    for (const std::uint32_t offset : filter_offsets_) {
        AppendFixed32(result_, offset);
    }
    AppendFixed32(result_, array_offset);
    result_.push_back(static_cast<std::byte>(FilterRangeShift));
    return result_;
}

void FilterBlockBuilder::GenerateFilter() {
    filter_offsets_.push_back(static_cast<std::uint32_t>(result_.size()));
    if (key_starts_.empty()) {
        return;
    }

    key_starts_.push_back(keys_.size());  // Ends the last key.
    std::vector<ByteView> keys;
    keys.reserve(key_starts_.size() - 1);
    const ByteView flattened = keys_;
    for (std::size_t index = 0; index + 1 < key_starts_.size(); ++index) {
        keys.push_back(
            flattened.subspan(key_starts_[index], key_starts_[index + 1] - key_starts_[index]));
    }
    policy_.CreateFilter(keys, result_);
    keys_.clear();
    key_starts_.clear();
}

Result<FilterBlockReader> FilterBlockReader::Create(std::vector<std::byte> contents,
                                                    BloomFilterPolicy policy) {
    return Create(BlockContents::Owned(std::move(contents)), policy);
}

Result<FilterBlockReader> FilterBlockReader::Create(BlockContents contents,
                                                    BloomFilterPolicy policy) {
    const ByteView data = contents.data();
    FilterBlockLayout layout;
    const FilterLayoutIssue issue = DecodeFilterLayout(data, layout);
    if (issue == FilterLayoutIssue::TooShort) {
        return std::unexpected(Error::Corruption("filter block is too short"));
    }
    if (issue == FilterLayoutIssue::UnsupportedRange) {
        return std::unexpected(Error::Corruption("filter block has an unsupported range size"));
    }
    if (issue == FilterLayoutIssue::MalformedArray) {
        return std::unexpected(Error::Corruption("filter block offset array is malformed"));
    }

    FilterBlockReader reader(std::move(contents), policy, layout.array_offset, layout.filter_count);
    if (!reader.OffsetsAreValid()) {
        return std::unexpected(Error::Corruption("filter block offsets are invalid"));
    }
    return reader;
}

// GCOVR_EXCL_START: GCC emits duplicate constructor ABI clones
FilterBlockReader::FilterBlockReader(BlockContents contents, BloomFilterPolicy policy,
                                     std::size_t array_offset, std::size_t filter_count) noexcept
    : contents_(std::move(contents)),
      policy_(policy),
      array_offset_(array_offset),
      filter_count_(filter_count) {}
// GCOVR_EXCL_STOP

std::uint32_t FilterBlockReader::FilterOffset(std::size_t index) const noexcept {
    return DecodeFixedTrusted<std::uint32_t>(
        contents_.data().subspan(array_offset_ + Fixed32Size * index).first<Fixed32Size>());
}

bool FilterBlockReader::OffsetsAreValid() const noexcept {
    // Filters start at zero, do not decrease, and end at the array offset.
    std::uint32_t previous = 0;
    for (std::size_t index = 0; index <= filter_count_; ++index) {
        const std::uint32_t offset = FilterOffset(index);
        if ((index == 0 && offset != 0) || offset < previous) {
            return false;
        }
        previous = offset;
    }
    return true;
}

bool FilterBlockReader::KeyMayMatch(ByteView data, const FilterBlockMetadata& metadata,
                                    std::uint64_t block_offset, const ByteView& key) noexcept {
    const std::uint64_t index = block_offset >> FilterRangeShift;
    if (index >= metadata.filter_count) {
        return true;
    }
    const auto offset_at = [&](std::size_t pos) noexcept {
        return DecodeFixedTrusted<std::uint32_t>(
            data.subspan(metadata.array_offset + Fixed32Size * pos).first<Fixed32Size>());
    };
    const std::uint32_t start = offset_at(static_cast<std::size_t>(index));
    const std::uint32_t limit = offset_at(static_cast<std::size_t>(index) + 1);
    return metadata.policy.KeyMayMatch(key, data.subspan(start, limit - start));
}

bool FilterBlockReader::KeyMayMatch(std::uint64_t block_offset,
                                    const ByteView& key) const noexcept {
    return KeyMayMatch(contents_.data(), metadata(), block_offset, key);
}

}  // namespace modern_leveldb
