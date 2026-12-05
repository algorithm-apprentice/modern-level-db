#ifndef MODERN_LEVELDB_TABLE_RIBBON_FILTER_PROBE_H_
#define MODERN_LEVELDB_TABLE_RIBBON_FILTER_PROBE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace modern_leveldb::ribbon_filter_detail {

// Probes `result_bits` (1..16) 64-bit bit-sliced planes starting at `base0`
// (and `base1` when `hi_mask != 0`) against `(lo_mask, hi_mask, expected)`.
// Preconditions: `result_bits` is in [1, 16]; `base0` has at least
// `result_bits * 8` readable bytes; when `hi_mask != 0`, `base1` also has at
// least `result_bits * 8` readable bytes.
using Probe = bool (*)(const std::byte* base0, const std::byte* base1, std::uint64_t lo_mask,
                       std::uint64_t hi_mask, std::uint16_t expected,
                       std::uint8_t result_bits) noexcept;

// Adaptive initial Ribbon slack percentage for 64-bit bands. Larger tables
// need slightly higher initial overhead to converge on attempt 0 without
// wasting multi-pass Gaussian elimination retries.
[[nodiscard]] std::uint64_t InitialSlackPercent(std::size_t key_count) noexcept;

// Computes `num_starts` for `key_count` keys on retry `attempt` (0..15).
[[nodiscard]] std::uint32_t NumStartsForAttempt(std::size_t key_count,
                                                std::uint32_t attempt) noexcept;

// A true argument must represent both CPU and OS YMM-state support.
[[nodiscard]] Probe SelectProbe(bool avx2_supported) noexcept;
[[nodiscard]] Probe RuntimeProbe() noexcept;

// Cache starts null or holds this detector's selection. The concurrently safe
// detector returns a nonnull, process-stable leaf; its code needs no publication.
[[nodiscard]] Probe CachedProbe(std::atomic<Probe>& cache, Probe (*detect)() noexcept) noexcept;

[[nodiscard]] bool ScalarMayMatch(const std::byte* base0, const std::byte* base1,
                                  std::uint64_t lo_mask, std::uint64_t hi_mask,
                                  std::uint16_t expected, std::uint8_t result_bits) noexcept;

namespace avx2 {

// Defined only by the AVX2 translation unit; requires CPU and OS YMM support.
[[nodiscard]] bool MayMatch(const std::byte* base0, const std::byte* base1, std::uint64_t lo_mask,
                            std::uint64_t hi_mask, std::uint16_t expected,
                            std::uint8_t result_bits) noexcept;

}  // namespace avx2

}  // namespace modern_leveldb::ribbon_filter_detail

#endif  // MODERN_LEVELDB_TABLE_RIBBON_FILTER_PROBE_H_
