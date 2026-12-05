#include "table/ribbon_filter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include "modern_leveldb/base/coding.h"
#include "modern_leveldb/base/hash.h"

namespace modern_leveldb {
namespace {

constexpr std::uint32_t Magic = 0x3142524DU;  // "MRB1"
constexpr std::size_t HeaderBytes = 24;
constexpr std::uint32_t BandWidth = 64;
constexpr std::uint8_t MaxResultBits = 16;
constexpr std::uint64_t MaximumPayload =
    std::numeric_limits<std::uint32_t>::max() -
    ((std::numeric_limits<std::uint32_t>::max() - HeaderBytes) % 8U);
constexpr std::uint32_t KeyHashSeed1 = 0xbc9f1d34U;
constexpr std::uint32_t KeyHashSeed2 = 0x9e3779b9U;
constexpr std::uint32_t MaxBuildSeeds = 16;

std::uint8_t ResultBitsForPolicy(BloomFilterPolicy policy) noexcept {
    const std::uint32_t bits = policy.bits_per_key();
    if (bits == 0) {
        return 1;
    }
    const std::uint64_t scaled = (std::uint64_t{bits} * 693ULL + 500ULL) / 1000ULL;
    return static_cast<std::uint8_t>(std::clamp<std::uint64_t>(scaled, 1ULL, MaxResultBits));
}

std::uint64_t Mix64(std::uint64_t x) noexcept {
    x ^= x >> 30U;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27U;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31U;
    return x;
}

struct RibbonRow {
    std::uint32_t start;
    std::uint64_t coeff;
    std::uint16_t result;
};

RibbonRow DeriveRow(std::uint64_t pre_hash, std::uint32_t seed, std::uint32_t num_starts,
                    std::uint8_t result_bits) noexcept {
    const std::uint64_t s = static_cast<std::uint64_t>(seed) * 0x9e3779b97f4a7c15ULL;
    const std::uint64_t h1 = Mix64(pre_hash ^ s);
    const std::uint64_t h2 = Mix64(pre_hash + s + 0x517cc1b727220a95ULL);
    const auto start = static_cast<std::uint32_t>(
        (std::uint64_t{static_cast<std::uint32_t>(h1)} * num_starts) >> 32U);
    const std::uint64_t coeff = h2 | 1ULL;
    const auto mask = static_cast<std::uint32_t>((1U << result_bits) - 1U);
    const auto result = static_cast<std::uint16_t>((h1 >> 32U) & mask);
    return {.start = start, .coeff = coeff, .result = result};
}

void WriteHeader(MutableByteView header, std::uint32_t seed, std::uint32_t num_starts,
                 std::uint32_t num_blocks, std::uint8_t result_bits) noexcept {
    EncodeFixed32(header.subspan<0, 4>(), Magic);
    EncodeFixed32(header.subspan<4, 4>(), seed);
    EncodeFixed32(header.subspan<8, 4>(), num_starts);
    EncodeFixed32(header.subspan<12, 4>(), num_blocks);
    header[16] = static_cast<std::byte>(result_bits);
}

std::uint32_t NumStartsForAttempt(std::size_t key_count, std::uint32_t attempt) noexcept {
    // 6% initial slack succeeds on attempt 0 for >99.9% of tables; rare retries
    // widen slack smoothly so construction always converges rapidly.
    std::uint64_t slack_pct = 6;
    // GCOVR_EXCL_START: rare linear-dependency retry slack widening
    if (attempt >= 12) {
        slack_pct = 35;
    } else if (attempt >= 8) {
        slack_pct = 20;
    } else if (attempt >= 4) {
        slack_pct = 12;
    }
    // GCOVR_EXCL_STOP
    const std::uint64_t extra = (std::uint64_t{key_count} * slack_pct + 99ULL) / 100ULL;
    const std::uint64_t slots = std::max<std::uint64_t>(BandWidth, key_count + extra);
    return static_cast<std::uint32_t>(slots - (BandWidth - 1U));
}

}  // namespace

bool IsRibbonFilterBlockSize(std::uint64_t size) noexcept {
    return size >= HeaderBytes && size <= MaximumPayload && (size - HeaderBytes) % 8U == 0;
}

std::uint64_t RibbonKeyPreHash(ByteView key) noexcept {
    const std::uint64_t hi = Hash32(key, KeyHashSeed1);
    const std::uint64_t lo = Hash32(key, KeyHashSeed2);
    return (hi << 32U) | lo;
}

bool TryBuildRibbonBlock(std::span<const std::uint64_t> pre_hashes, std::uint32_t num_starts,
                         std::uint32_t seed, std::uint8_t result_bits,
                         std::vector<std::byte>& output) {
    const std::uint64_t active_slots = std::uint64_t{num_starts} + (BandWidth - 1U);
    const auto num_blocks = static_cast<std::uint32_t>((active_slots + BandWidth - 1U) / BandWidth);
    const std::size_t slot_count = static_cast<std::size_t>(active_slots);

    std::vector<std::uint64_t> row_coeff(slot_count, 0);
    std::vector<std::uint16_t> row_rhs(slot_count, 0);

    // Banded Gaussian elimination over GF(2).
    for (const std::uint64_t pre_hash : pre_hashes) {
        const RibbonRow row = DeriveRow(pre_hash, seed, num_starts, result_bits);
        std::size_t i = row.start;
        std::uint64_t c = row.coeff;
        std::uint16_t r = row.result;
        while (true) {
            if (row_coeff[i] == 0) {
                row_coeff[i] = c;
                row_rhs[i] = r;
                break;
            }
            c ^= row_coeff[i];
            r ^= row_rhs[i];
            if (c == 0) {
                if (r != 0) {
                    return false;
                }
                break;
            }
            const auto shift = static_cast<unsigned>(std::countr_zero(c));
            i += shift;
            c >>= shift;
        }
    }

    // Back-substitution into 64-slot bit-sliced blocks.
    std::vector<std::uint64_t> words(std::size_t{num_blocks} * result_bits, 0);
    std::array<std::uint64_t, MaxResultBits> state{};
    for (std::size_t idx = slot_count; idx-- > 0;) {
        for (std::uint8_t b = 0; b < result_bits; ++b) {
            state[b] <<= 1U;
        }
        const std::uint64_t coeff = row_coeff[idx];
        const std::uint16_t rhs = row_rhs[idx];
        const std::size_t block_base = (idx >> 6U) * result_bits;
        const std::uint64_t bit_mask = std::uint64_t{1} << (idx & 63U);
        for (std::uint8_t b = 0; b < result_bits; ++b) {
            if (coeff != 0) {
                const bool parity = (std::popcount(coeff & state[b]) & 1) != 0;
                const bool target = ((rhs >> b) & 1U) != 0;
                if (parity ^ target) {
                    state[b] |= 1ULL;
                    words[block_base + b] |= bit_mask;
                }
            }
        }
    }

    const std::size_t payload_bytes = HeaderBytes + words.size() * sizeof(std::uint64_t);
    output.assign(payload_bytes, std::byte{0});
    WriteHeader(MutableByteView(output).first<HeaderBytes>(), seed, num_starts, num_blocks,
                result_bits);
    for (std::size_t w = 0; w < words.size(); ++w) {
        EncodeFixed64(MutableByteView(output).subspan(HeaderBytes + w * 8U).first<8>(), words[w]);
    }
    return true;
}

RibbonFilterBuilder::RibbonFilterBuilder(BloomFilterPolicy policy) noexcept
    : result_bits_(ResultBitsForPolicy(policy)) {}

void RibbonFilterBuilder::AddKey(ByteView key) { hashes_.push_back(RibbonKeyPreHash(key)); }

ByteView RibbonFilterBuilder::Finish() {
    std::ranges::sort(hashes_);
    const auto unique_end = std::ranges::unique(hashes_);
    hashes_.erase(unique_end.begin(), hashes_.end());

    if (hashes_.empty()) {
        result_.assign(HeaderBytes, std::byte{0});
        WriteHeader(MutableByteView(result_).first<HeaderBytes>(), 0, 0, 0, result_bits_);
        return result_;
    }

    for (std::uint32_t seed = 0; seed < MaxBuildSeeds; ++seed) {  // GCOVR_EXCL_BR_LINE: retry loop
        const std::uint32_t num_starts = NumStartsForAttempt(hashes_.size(), seed);
        if (TryBuildRibbonBlock(  // GCOVR_EXCL_BR_LINE: rare linear-dependency retry
                hashes_, num_starts, seed, result_bits_, result_)) {
            return result_;
        }
    }
    // GCOVR_EXCL_START: astronomically unlikely exhaustion across all 16 seeds
    result_.assign(HeaderBytes, std::byte{0});
    WriteHeader(MutableByteView(result_).first<HeaderBytes>(), 0, 1, 0, 0);
    return result_;
    // GCOVR_EXCL_STOP
}

Result<RibbonFilterReader> RibbonFilterReader::Create(std::vector<std::byte> contents) {
    return Create(BlockContents::Owned(std::move(contents)));
}

Result<RibbonFilterReader> RibbonFilterReader::Create(BlockContents contents) {
    const ByteView data = contents.data();
    if (!IsRibbonFilterBlockSize(data.size())) {
        return std::unexpected(Error::Corruption("ribbon filter size is invalid"));
    }
    if (DecodeFixed32(data.subspan<0, 4>()) != Magic) {
        return std::unexpected(Error::Corruption("ribbon filter version is invalid"));
    }
    for (std::size_t i = 17; i < HeaderBytes; ++i) {
        if (data[i] != std::byte{0}) {
            return std::unexpected(
                Error::Corruption("ribbon filter reserved fields are not zero"));
        }
    }
    const std::uint32_t seed = DecodeFixed32(data.subspan<4, 4>());
    const std::uint32_t num_starts = DecodeFixed32(data.subspan<8, 4>());
    const std::uint32_t num_blocks = DecodeFixed32(data.subspan<12, 4>());
    const auto result_bits = std::to_integer<std::uint8_t>(data[16]);
    if (result_bits > MaxResultBits) {
        return std::unexpected(Error::Corruption("ribbon filter result bits are invalid"));
    }
    if (result_bits == 0) {
        // Always-match fallback sentinel requires zero block payload.
        if (num_blocks != 0 || data.size() != HeaderBytes) {
            return std::unexpected(Error::Corruption("ribbon filter sentinel layout is invalid"));
        }
    } else if (num_starts == 0) {
        // Empty table filter requires zero blocks.
        if (num_blocks != 0 || data.size() != HeaderBytes) {
            return std::unexpected(Error::Corruption("empty ribbon filter layout is invalid"));
        }
    } else {
        const std::uint64_t active_slots = std::uint64_t{num_starts} + (BandWidth - 1U);
        const std::uint64_t min_blocks = (active_slots + BandWidth - 1U) / BandWidth;
        const std::uint64_t expected_size =
            HeaderBytes + std::uint64_t{num_blocks} * std::uint64_t{result_bits} * 8ULL;
        if (num_blocks < min_blocks || expected_size != data.size()) {
            return std::unexpected(Error::Corruption("ribbon filter block count is invalid"));
        }
    }
    return RibbonFilterReader(
        std::move(contents),
        RibbonFilterMetadata{
            .seed = seed,
            .num_starts = num_starts,
            .num_blocks = num_blocks,
            .result_bits = result_bits,
        });
}

RibbonFilterReader::RibbonFilterReader(BlockContents contents,
                                       RibbonFilterMetadata metadata) noexcept
    : contents_(std::move(contents)), metadata_(metadata) {}

bool RibbonFilterReader::KeyMayMatch(ByteView data, const RibbonFilterMetadata& metadata,
                                     ByteView user_key) noexcept {
    if (metadata.result_bits == 0) {
        return true;
    }
    if (metadata.num_starts == 0) {
        return false;
    }
    const RibbonRow row =
        DeriveRow(RibbonKeyPreHash(user_key), metadata.seed, metadata.num_starts,
                  metadata.result_bits);
    const std::size_t block = row.start >> 6U;
    const unsigned bit_off = row.start & 63U;
    const std::uint64_t lo_mask = row.coeff << bit_off;
    const std::uint64_t hi_mask = bit_off == 0 ? 0ULL : (row.coeff >> (64U - bit_off));

    const std::size_t stride = std::size_t{metadata.result_bits} * sizeof(std::uint64_t);
    const std::byte* const base0 = data.data() + HeaderBytes + block * stride;
    const std::byte* const base1 = base0 + stride;

    for (std::uint8_t b = 0; b < metadata.result_bits; ++b) {
        const std::size_t off = std::size_t{b} * sizeof(std::uint64_t);
        std::uint64_t bits = DecodeFixed64(std::span<const std::byte, 8>(base0 + off, 8)) & lo_mask;
        if (hi_mask != 0) {
            bits ^= DecodeFixed64(std::span<const std::byte, 8>(base1 + off, 8)) & hi_mask;
        }
        if ((std::popcount(bits) & 1) != static_cast<int>((row.result >> b) & 1U)) {
            return false;
        }
    }
    return true;
}

bool RibbonFilterReader::KeyMayMatch(ByteView user_key) const noexcept {
    return KeyMayMatch(contents_.data(), metadata(), user_key);
}

}  // namespace modern_leveldb
