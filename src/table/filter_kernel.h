#ifndef MODERN_LEVELDB_TABLE_FILTER_KERNEL_H_
#define MODERN_LEVELDB_TABLE_FILTER_KERNEL_H_

/*
 * Shared C11 / C++23 FullFilter (cache-line Bloom) and 64-bit bit-sliced Ribbon
 * filter geometry, Lemire fast-range, and adaptive-slack sizing kernel.
 *
 * Included directly by production C++ (`src/table/full_filter.cc`,
 * `src/table/ribbon_filter.cc`) and CBMC harnesses (`formal/cbmc/full_filter_check.c`,
 * `ribbon_filter_check.c`, `partitioned_index_filter_check.c`).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef MLDB_CAST
#ifdef __cplusplus
#define MLDB_CAST(T, expr) static_cast<T>(expr)
#else
#define MLDB_CAST(T, expr) ((T)(expr))
#endif
#endif

/* ---- FullFilter (cache-line Bloom / PrefixBloom1 / PartBloom1) ---- */
#define MLDB_FULL_FILTER_MAGIC 0x31464c4dU
#define MLDB_FULL_FILTER_HEADER_BYTES 16ULL
#define MLDB_FULL_FILTER_REGION_BYTES 64ULL
#define MLDB_FULL_FILTER_REGION_BITS (MLDB_FULL_FILTER_REGION_BYTES * 8ULL)
#define MLDB_FULL_FILTER_MAX_REGIONS \
    ((UINT32_MAX - MLDB_FULL_FILTER_HEADER_BYTES) / MLDB_FULL_FILTER_REGION_BYTES)
#define MLDB_FULL_FILTER_MAX_PAYLOAD \
    (MLDB_FULL_FILTER_HEADER_BYTES + MLDB_FULL_FILTER_MAX_REGIONS * MLDB_FULL_FILTER_REGION_BYTES)
#define MLDB_FULL_FILTER_PROBE_MULTIPLIER 0x9e3779b9U

static inline bool mldb_is_full_filter_block_size(uint64_t size) {
    return size >= MLDB_FULL_FILTER_HEADER_BYTES + MLDB_FULL_FILTER_REGION_BYTES &&
           size <= MLDB_FULL_FILTER_MAX_PAYLOAD &&
           (size - MLDB_FULL_FILTER_HEADER_BYTES) % MLDB_FULL_FILTER_REGION_BYTES == 0ULL;
}

static inline uint32_t mldb_full_filter_region_of(uint32_t hash, uint32_t regions) {
#ifdef MLDB_CBMC_INJECT_FULL_FILTER_BUG
    /* Negative self-test fault: shift by 31 allows region >= regions. */
    return MLDB_CAST(uint32_t,
                     (MLDB_CAST(uint64_t, hash) * MLDB_CAST(uint64_t, regions)) >> 31U);
#else
    return MLDB_CAST(uint32_t,
                     (MLDB_CAST(uint64_t, hash) * MLDB_CAST(uint64_t, regions)) >> 32U);
#endif
}

static inline size_t mldb_full_filter_max_key_count(uint32_t bits_per_key) {
    if (bits_per_key == 0U) {
        return SIZE_MAX;
    }
    uint64_t limit = (MLDB_FULL_FILTER_MAX_REGIONS * MLDB_FULL_FILTER_REGION_BITS) / bits_per_key;
    return limit > MLDB_CAST(uint64_t, SIZE_MAX) ? SIZE_MAX : MLDB_CAST(size_t, limit);
}

static inline uint32_t mldb_full_filter_compute_regions(uint64_t num_keys, uint32_t bits_per_key) {
    uint64_t bits = num_keys * MLDB_CAST(uint64_t, bits_per_key);
    uint64_t regions = (bits + MLDB_FULL_FILTER_REGION_BITS - 1ULL) / MLDB_FULL_FILTER_REGION_BITS;
    return MLDB_CAST(uint32_t, regions < 1ULL ? 1ULL : regions);
}

static inline bool mldb_full_filter_regions_match_size(uint32_t regions, uint64_t data_size) {
    return regions > 0U &&
           MLDB_CAST(uint64_t, regions) * MLDB_FULL_FILTER_REGION_BYTES +
                   MLDB_FULL_FILTER_HEADER_BYTES ==
               data_size;
}

/* ---- RibbonFilter (64-bit bit-sliced Ribbon / PartRibbon1) ---- */
#define MLDB_RIBBON_MAGIC 0x3142524dU
#define MLDB_RIBBON_HEADER_BYTES 24ULL
#define MLDB_RIBBON_BAND_WIDTH 64ULL
#define MLDB_RIBBON_MAX_RESULT_BITS 16U
#define MLDB_RIBBON_MAX_PAYLOAD \
    (UINT32_MAX - ((UINT32_MAX - MLDB_RIBBON_HEADER_BYTES) % 8ULL))

static inline bool mldb_is_ribbon_filter_block_size(uint64_t size) {
    return size >= MLDB_RIBBON_HEADER_BYTES && size <= MLDB_RIBBON_MAX_PAYLOAD &&
           (size - MLDB_RIBBON_HEADER_BYTES) % 8ULL == 0ULL;
}

static inline uint32_t mldb_ribbon_start_of(uint32_t hash_lo, uint32_t num_starts) {
    return MLDB_CAST(uint32_t,
                     (MLDB_CAST(uint64_t, hash_lo) * MLDB_CAST(uint64_t, num_starts)) >> 32U);
}

static inline uint64_t mldb_ribbon_initial_slack_percent(size_t key_count) {
    if (key_count <= 32768U) {
        return 5ULL;
    }
    if (key_count <= 131072U) {
        return 8ULL;
    }
    if (key_count <= 524288U) {
        return 10ULL;
    }
    return 12ULL;
}

static inline uint32_t mldb_ribbon_num_starts_for_attempt(size_t key_count, uint32_t attempt) {
    uint64_t slack_pct = mldb_ribbon_initial_slack_percent(key_count);
    if (attempt >= 12U) {
        uint64_t boosted = slack_pct + 25ULL;
        slack_pct = boosted > 35ULL ? boosted : 35ULL;
    } else if (attempt >= 8U) {
        uint64_t boosted = slack_pct + 10ULL;
        slack_pct = boosted > 20ULL ? boosted : 20ULL;
    } else if (attempt >= 4U) {
        uint64_t boosted = slack_pct + 4ULL;
        slack_pct = boosted > 12ULL ? boosted : 12ULL;
    }
    uint64_t extra = (MLDB_CAST(uint64_t, key_count) * slack_pct + 99ULL) / 100ULL;
    uint64_t slots = MLDB_CAST(uint64_t, key_count) + extra;
    if (slots < MLDB_RIBBON_BAND_WIDTH) {
        slots = MLDB_RIBBON_BAND_WIDTH;
    }
    return MLDB_CAST(uint32_t, slots - (MLDB_RIBBON_BAND_WIDTH - 1ULL));
}

static inline bool mldb_ribbon_geometry_valid(uint64_t data_size, uint32_t num_starts,
                                              uint32_t num_blocks, uint8_t result_bits) {
    uint64_t active_slots = MLDB_CAST(uint64_t, num_starts) + (MLDB_RIBBON_BAND_WIDTH - 1ULL);
    uint64_t min_blocks = (active_slots + MLDB_RIBBON_BAND_WIDTH - 1ULL) / MLDB_RIBBON_BAND_WIDTH;
    uint64_t expected_size = MLDB_RIBBON_HEADER_BYTES +
                             MLDB_CAST(uint64_t, num_blocks) * MLDB_CAST(uint64_t, result_bits) *
                                 8ULL;
    return MLDB_CAST(uint64_t, num_blocks) >= min_blocks && expected_size == data_size;
}

static inline uint64_t mldb_ribbon_block_byte_offset(uint64_t block_index, uint8_t result_bits) {
    return MLDB_RIBBON_HEADER_BYTES + block_index * (MLDB_CAST(uint64_t, result_bits) * 8ULL);
}

#endif  // MODERN_LEVELDB_TABLE_FILTER_KERNEL_H_
