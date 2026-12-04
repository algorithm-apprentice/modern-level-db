#ifndef MODERN_LEVELDB_TABLE_FILTER_BLOCK_H_
#define MODERN_LEVELDB_TABLE_FILTER_BLOCK_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"

namespace modern_leveldb {

// Builds a table's filter block: one filter for each 2 KiB range of data block
// offsets. After any exception the builder must not be used again.
class FilterBlockBuilder final {
public:
    explicit FilterBlockBuilder(BloomFilterPolicy policy) noexcept : policy_(policy) {}

    FilterBlockBuilder(const FilterBlockBuilder&) = delete;
    FilterBlockBuilder& operator=(const FilterBlockBuilder&) = delete;
    FilterBlockBuilder(FilterBlockBuilder&&) = delete;
    FilterBlockBuilder& operator=(FilterBlockBuilder&&) = delete;
    ~FilterBlockBuilder() = default;

    // Starts the data block at block_offset; offsets must not decrease. Returns
    // InvalidArgument, leaving the builder unchanged, if the finished block
    // would exceed UINT32_MAX bytes.
    [[nodiscard]] Status StartBlock(std::uint64_t block_offset);

    // Adds a key of the current data block. Returns InvalidArgument, leaving the
    // builder unchanged, if the finished block would exceed UINT32_MAX bytes.
    [[nodiscard]] Status AddKey(ByteView key);

    // Returns the filter block, which stays valid until the builder is
    // destroyed. Must be called at most once.
    [[nodiscard]] ByteView Finish();

private:
    void GenerateFilter();

    BloomFilterPolicy policy_;
    // Flattened keys of the current range and the offset of each key.
    std::vector<std::byte> keys_;
    std::vector<std::size_t> key_starts_;
    // The generated filters, followed by the offset array once finished.
    std::vector<std::byte> result_;
    std::vector<std::uint32_t> filter_offsets_;
};

// Validated legacy filter metadata allowing zero-copy probing over cached bytes.
struct FilterBlockMetadata {
    BloomFilterPolicy policy;
    std::size_t array_offset;
    std::size_t filter_count;

    [[nodiscard]] bool SameLayout(const FilterBlockMetadata& other) const noexcept {
        return array_offset == other.array_offset && filter_count == other.filter_count;
    }
};

// Answers filter queries from validated owned or borrowed block contents.
// Borrowed backing bytes must remain alive and unchanged for the reader's lifetime;
// owning the BlockContents wrapper does not extend the backing file's lifetime.
class FilterBlockReader final {
public:
    [[nodiscard]] static Result<FilterBlockReader> Create(std::vector<std::byte> contents,
                                                          BloomFilterPolicy policy);
    [[nodiscard]] static Result<FilterBlockReader> Create(BlockContents contents,
                                                          BloomFilterPolicy policy);

    FilterBlockReader(const FilterBlockReader&) = delete;
    FilterBlockReader& operator=(const FilterBlockReader&) = delete;
    FilterBlockReader(FilterBlockReader&&) noexcept = default;
    FilterBlockReader& operator=(FilterBlockReader&&) = delete;
    ~FilterBlockReader() = default;

    // Returns false only if no key of the data block at block_offset can equal
    // key. An offset beyond the last filter may match.
    [[nodiscard]] bool KeyMayMatch(std::uint64_t block_offset, const ByteView& key) const noexcept;
    [[nodiscard]] static bool KeyMayMatch(ByteView data, const FilterBlockMetadata& metadata,
                                          std::uint64_t block_offset,
                                          const ByteView& key) noexcept;
    [[nodiscard]] FilterBlockMetadata metadata() const noexcept {
        return {.policy = policy_, .array_offset = array_offset_, .filter_count = filter_count_};
    }
    [[nodiscard]] bool cacheable() const noexcept { return contents_.cacheable(); }
    // Transfers backing bytes out for external caching; the moved-from reader
    // must only be destroyed afterward.
    [[nodiscard]] BlockContents ReleaseContents() && noexcept {
        array_offset_ = 0;
        filter_count_ = 0;
        return std::move(contents_);
    }

private:
    FilterBlockReader(BlockContents contents, BloomFilterPolicy policy, std::size_t array_offset,
                      std::size_t filter_count) noexcept;

    // Returns the start of filter index; index filter_count_ yields the array
    // offset, which ends the last filter.
    [[nodiscard]] std::uint32_t FilterOffset(std::size_t index) const noexcept;
    [[nodiscard]] bool OffsetsAreValid() const noexcept;

    BlockContents contents_;
    BloomFilterPolicy policy_;
    std::size_t array_offset_;
    std::size_t filter_count_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_TABLE_FILTER_BLOCK_H_
