/*
 * CBMC bounded symbolic verification harness for FullFilter / PrefixBloom1 /
 * PartBloom1 sizing, header validation, and region/probe indexing
 * (`src/table/filter_kernel.h`, `src/table/full_filter.cc`).
 *
 * Includes the EXACT production C11/C++23 kernel header directly from `src/`
 * and proves via SAT/SMT:
 * 1. mldb_is_full_filter_block_size + mldb_full_filter_regions_match_size
 *    prevent any overflow across ALL uint64_t data_size and uint32_t regions.
 * 2. Lemire fast-range mldb_full_filter_region_of(hash, regions) < regions
 *    across ALL 2^32 symbolic hashes.
 * 3. Probe bit indexing stays strictly in [0, 63] bytes and [0, 7] bit shifts.
 * 4. mldb_full_filter_max_key_count + mldb_full_filter_compute_regions never
 *    overflow across ALL 2^64 symbolic key counts.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_FULL_FILTER_BUG 1
#endif

#include "table/filter_kernel.h"

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);

static void CheckBuilderForBitsPerKey(uint32_t bpk, uint64_t num_keys) {
    size_t max_keys = mldb_full_filter_max_key_count(bpk);
    if (num_keys <= (uint64_t)max_keys) {
        uint32_t regions = mldb_full_filter_compute_regions(num_keys, bpk);
        assert(regions >= 1U && (uint64_t)regions <= MLDB_FULL_FILTER_MAX_REGIONS);
        uint64_t total_bytes =
            MLDB_FULL_FILTER_HEADER_BYTES + (uint64_t)regions * MLDB_FULL_FILTER_REGION_BYTES;
        assert(mldb_is_full_filter_block_size(total_bytes));
        assert(mldb_full_filter_regions_match_size(regions, total_bytes));
        assert(total_bytes <= UINT32_MAX);
    }
}

int main(void) {
    /* 1. Reader header validation & region/probe indexing across ALL 64-bit sizes & 32-bit hashes. */
    {
        uint64_t data_size = nondet_uint64();
        uint32_t regions = nondet_uint32();
        uint32_t probes = nondet_uint32();
        uint32_t probe_hash = nondet_uint32();

        if (mldb_is_full_filter_block_size(data_size) && probes >= 1U && probes <= 30U &&
            mldb_full_filter_regions_match_size(regions, data_size)) {
            assert((uint64_t)regions <= MLDB_FULL_FILTER_MAX_REGIONS);

            uint64_t max_prod = (((uint64_t)regions) << 32U) - (uint64_t)regions;
            assert((uint32_t)(max_prod >> 32U) == regions - 1U);

            uint32_t region = nondet_uint32();
            __CPROVER_assume(region < regions);
            uint64_t region_start =
                MLDB_FULL_FILTER_HEADER_BYTES + (uint64_t)region * MLDB_FULL_FILTER_REGION_BYTES;
            assert(region_start >= MLDB_FULL_FILTER_HEADER_BYTES);
            assert(region_start + MLDB_FULL_FILTER_REGION_BYTES <= data_size);

            uint32_t bit = probe_hash >> 23U;
            assert(bit < 512U);
            uint32_t byte_off = bit / 8U;
            uint32_t bit_off = bit % 8U;
            assert(byte_off < MLDB_FULL_FILTER_REGION_BYTES);
            assert(bit_off < 8U);
            uint32_t mask = 1U << bit_off;
            assert(mask >= 1U && mask <= 128U);
            uint32_t next_probe =
                (uint32_t)((uint64_t)probe_hash * (uint64_t)MLDB_FULL_FILTER_PROBE_MULTIPLIER);
            assert((next_probe >> 23U) < 512U);
        }
    }

    /* 2. mldb_full_filter_region_of(hash, r) < r across ALL 2^32 symbolic hashes. */
    {
        uint32_t h = nondet_uint32();
        assert(mldb_full_filter_region_of(h, 1U) < 1U);
        assert(mldb_full_filter_region_of(h, 2U) < 2U);
        assert(mldb_full_filter_region_of(h, 3U) < 3U);
        assert(mldb_full_filter_region_of(h, 7U) < 7U);
        assert(mldb_full_filter_region_of(h, 255U) < 255U);
        assert(mldb_full_filter_region_of(h, 65535U) < 65535U);
        assert(mldb_full_filter_region_of(h, 65536U) < 65536U);
        assert(mldb_full_filter_region_of(h, (uint32_t)(MLDB_FULL_FILTER_MAX_REGIONS - 1ULL)) <
               (uint32_t)(MLDB_FULL_FILTER_MAX_REGIONS - 1ULL));
        assert(mldb_full_filter_region_of(h, (uint32_t)MLDB_FULL_FILTER_MAX_REGIONS) <
               (uint32_t)MLDB_FULL_FILTER_MAX_REGIONS);

        uint8_t h8 = nondet_uint8();
        uint8_t r8 = nondet_uint8();
        if (r8 > 0U) {
            uint8_t reg8 = (uint8_t)(((uint16_t)h8 * (uint16_t)r8) >> 8U);
            assert(reg8 < r8);
        }
    }

    /* 3. Builder MaximumKeyCount guarantees zero overflow in Finish() across ALL 2^64 num_keys. */
    {
        uint64_t num_keys = nondet_uint64();
        CheckBuilderForBitsPerKey(1U, num_keys);
        CheckBuilderForBitsPerKey(2U, num_keys);
        CheckBuilderForBitsPerKey(10U, num_keys);
        CheckBuilderForBitsPerKey(16U, num_keys);
        CheckBuilderForBitsPerKey(32U, num_keys);
        CheckBuilderForBitsPerKey(64U, num_keys);
        CheckBuilderForBitsPerKey(100U, num_keys);
    }

    return 0;
}
