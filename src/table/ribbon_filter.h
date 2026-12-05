#ifndef MODERN_LEVELDB_TABLE_RIBBON_FILTER_H_
#define MODERN_LEVELDB_TABLE_RIBBON_FILTER_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "modern_leveldb/base/bytes.h"
#include "modern_leveldb/base/result.h"
#include "table/block_format.h"
#include "table/bloom_filter.h"
#include "table/ribbon_filter_probe.h"

namespace modern_leveldb {

// Sorts bytewise after FullBloom1 and before PartBloom1 / PartRibbon1 / PrefixBloom1.
inline constexpr std::string_view FullRibbonMetaKey = "filter.modern_leveldb.FullRibbon1";
inline constexpr std::string_view PartitionedRibbonMetaKey = "filter.modern_leveldb.PartRibbon1";

// Size-only admission precedes any selected filter payload read or allocation.
[[nodiscard]] bool IsRibbonFilterBlockSize(std::uint64_t size) noexcept;

// Computes the 64-bit pre-hash of a user key for Ribbon filter construction.
[[nodiscard]] std::uint64_t RibbonKeyPreHash(ByteView key) noexcept;

// Attempts to build a 64-bit-banded bit-sliced Ribbon filter over `pre_hashes`
// with exact parameters `(num_starts, seed, result_bits)`. Returns false only
// if Gaussian elimination encounters a linearly dependent contradiction.
[[nodiscard]] bool TryBuildRibbonBlock(std::span<const std::uint64_t> pre_hashes,
                                       std::uint32_t num_starts, std::uint32_t seed,
                                       std::uint8_t result_bits,
                                       std::vector<std::byte>& output);

// Collects user-key pre-hashes for one immutable table and constructs a compact
// 64-bit Ribbon filter (~26-30% smaller than Blocked Bloom at equal or lower FPR).
// Finish is called once; its view stays valid until destruction.
class RibbonFilterBuilder final {
public:
    explicit RibbonFilterBuilder(BloomFilterPolicy policy) noexcept;

    void AddKey(ByteView key);
    [[nodiscard]] ByteView Finish();

private:
    std::uint8_t result_bits_;
    std::vector<std::uint64_t> hashes_;
    std::vector<std::byte> result_;
};

// Validated metadata extracted once during Table::Open so cached raw blocks can
// be probed directly from BlockCache without re-validating headers.
struct RibbonFilterMetadata {
    std::uint32_t seed = 0;
    std::uint32_t num_starts = 0;
    std::uint32_t num_blocks = 0;
    std::uint8_t result_bits = 0;
    ribbon_filter_detail::Probe probe = &ribbon_filter_detail::ScalarMayMatch;

    [[nodiscard]] bool SameLayout(const RibbonFilterMetadata& other) const noexcept {
        return seed == other.seed && num_starts == other.num_starts &&
               num_blocks == other.num_blocks && result_bits == other.result_bits;
    }
};

// Reads a whole-table 64-bit bit-sliced Ribbon filter.
class RibbonFilterReader final {
public:
    [[nodiscard]] static Result<RibbonFilterReader> Create(std::vector<std::byte> contents);
    [[nodiscard]] static Result<RibbonFilterReader> Create(BlockContents contents);

    [[nodiscard]] bool KeyMayMatch(ByteView user_key) const noexcept;
    [[nodiscard]] static bool KeyMayMatch(ByteView data, const RibbonFilterMetadata& metadata,
                                          ByteView user_key) noexcept;
    // Extracts metadata from already-validated Ribbon bytes (e.g., cached leaf partition).
    [[nodiscard]] static RibbonFilterMetadata MetadataTrusted(ByteView data) noexcept;

    [[nodiscard]] bool cacheable() const noexcept { return contents_.cacheable(); }
    [[nodiscard]] RibbonFilterMetadata metadata() const noexcept { return metadata_; }
    [[nodiscard]] BlockContents ReleaseContents() && noexcept { return std::move(contents_); }

private:
    RibbonFilterReader(BlockContents contents, RibbonFilterMetadata metadata) noexcept;

    BlockContents contents_;
    RibbonFilterMetadata metadata_;
};

}  // namespace modern_leveldb

#endif  // MODERN_LEVELDB_TABLE_RIBBON_FILTER_H_
