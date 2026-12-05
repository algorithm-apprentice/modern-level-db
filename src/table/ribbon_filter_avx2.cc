#include <immintrin.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "table/ribbon_filter_probe.h"

namespace modern_leveldb::ribbon_filter_detail::avx2 {
namespace {

// Maps a 4-bit expected parity nibble `e` to bit positions {0, 8, 16, 24} so
// it compares directly against `_mm256_movemask_epi8(par) & 0x01010101U`
// without a dependent multiply/shift on the critical path.
constexpr std::array<std::uint32_t, 16> ExpectedMoveMask = [] {
    std::array<std::uint32_t, 16> table{};
    for (std::uint32_t e = 0; e < 16U; ++e) {
        table[e] = ((e & 1U) << 0U) | (((e >> 1U) & 1U) << 8U) | (((e >> 2U) & 1U) << 16U) |
                   (((e >> 3U) & 1U) << 24U);
    }
    return table;
}();

// Computes parity bits at positions {0, 8, 16, 24} for 4 contiguous 64-bit
// bit-planes using pure AVX2 instructions (no hardware POPCNT required).
inline std::uint32_t FourPlaneParityMask(__m256i words, __m256i nibble_mask,
                                         __m256i parity_lut) noexcept {
    words = _mm256_xor_si256(words, _mm256_srli_epi64(words, 32));
    words = _mm256_xor_si256(words, _mm256_srli_epi64(words, 16));
    words = _mm256_xor_si256(words, _mm256_srli_epi64(words, 8));
    const __m256i nib =
        _mm256_and_si256(_mm256_xor_si256(words, _mm256_srli_epi64(words, 4)), nibble_mask);
    const __m256i par = _mm256_shuffle_epi8(parity_lut, nib);
    return static_cast<std::uint32_t>(_mm256_movemask_epi8(par)) & 0x01010101U;
}

inline bool MatchFourPlanes(const std::byte* p0, const std::byte* p1, __m256i v_lo, __m256i v_hi,
                            bool has_hi, std::uint32_t expected_4bits, __m256i nibble_mask,
                            __m256i parity_lut) noexcept {
    __m256i acc =
        _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p0)), v_lo);
    if (has_hi) {
        acc = _mm256_xor_si256(
            acc,
            _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p1)), v_hi));
    }
    return FourPlaneParityMask(acc, nibble_mask, parity_lut) == ExpectedMoveMask[expected_4bits];
}

}  // namespace

bool MayMatch(const std::byte* base0, const std::byte* base1, std::uint64_t lo_mask,
              std::uint64_t hi_mask, std::uint16_t expected, std::uint8_t result_bits) noexcept {
    if (result_bits < 4U) {
        return ScalarMayMatch(base0, base1, lo_mask, hi_mask, expected, result_bits);
    }
    const __m256i v_lo = _mm256_set1_epi64x(static_cast<long long>(lo_mask));
    const __m256i v_hi = _mm256_set1_epi64x(static_cast<long long>(hi_mask));
    const __m256i nibble_mask = _mm256_set1_epi8(0x0F);
    // Bit 7 set iff popcount(nibble) is odd: 0,1,1,0, 1,0,0,1, 1,0,0,1, 0,1,1,0.
    const __m256i parity_lut = _mm256_setr_epi8(
        0, -128, -128, 0, -128, 0, 0, -128, -128, 0, 0, -128, 0, -128, -128, 0, 0, -128, -128, 0,
        -128, 0, 0, -128, -128, 0, 0, -128, 0, -128, -128, 0);
    const bool has_hi = hi_mask != 0U;

    for (std::uint8_t b = 0; b + 4U <= result_bits; b += 4U) {
        const std::size_t off = std::size_t{b} * sizeof(std::uint64_t);
        if (!MatchFourPlanes(base0 + off, base1 + off, v_lo, v_hi, has_hi,
                             (static_cast<std::uint32_t>(expected) >> b) & 0xFU, nibble_mask,
                             parity_lut)) {
            return false;
        }
    }
    if ((result_bits & 3U) != 0U) {
        // Overlapping final 4-plane window stays strictly within [0, result_bits * 8).
        const auto tail_b = static_cast<std::uint8_t>(result_bits - 4U);
        const std::size_t off = std::size_t{tail_b} * sizeof(std::uint64_t);
        if (!MatchFourPlanes(base0 + off, base1 + off, v_lo, v_hi, has_hi,
                             (static_cast<std::uint32_t>(expected) >> tail_b) & 0xFU, nibble_mask,
                             parity_lut)) {
            return false;
        }
    }
    return true;
}

}  // namespace modern_leveldb::ribbon_filter_detail::avx2
