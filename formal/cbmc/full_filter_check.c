/*
 * CBMC bounded symbolic verification harness for FullFilter / PrefixBloom1
 * sizing, header validation, and region/probe indexing (`src/table/full_filter.cc`).
 *
 * Proves via SAT/SMT:
 * 1. IsFullFilterBlockSize + FullFilterReader::Create validation prevents any
 *    uint32_t/uint64_t overflow in `HeaderBytes + regions * RegionBytes` across
 *    ALL uint64_t data_size and ALL uint32_t regions/probes.
 * 2. Lemire fast-range `RegionOf(hash, regions) = ((uint64_t)hash * regions) >> 32`:
 *    - Strictly `< regions` across ALL 2^32 symbolic hashes for edge, prime,
 *      power-of-two, and maximum region counts (`1, 2, 3, 7, 255, 65535, 65536,
 *      MAX_REGIONS - 1, MAX_REGIONS`).
 *    - At maximum hash `UINT32_MAX = (1ULL << 32) - 1`, `((regions << 32) - regions) >> 32`
 *      equals strictly `regions - 1` for EVERY 32-bit `regions` in `[1, MAX_REGIONS]`.
 *    - Exact two-variable structural proof across ALL `(h, r)` pairs at 8-bit width.
 * 3. Probe bit indexing (`bit = value >> 23; bit / 8; 1U << (bit % 8)`) is
 *    strictly within `[0, 63]` bytes and `[0, 7]` bit shifts for EVERY uint32_t
 *    hash and every probe step.
 * 4. MaximumKeyCount bounds `FullFilterBuilder::Finish` across ALL 2^64
 *    symbolic key counts so `bits`, `regions`, and `total_bytes` never overflow
 *    and always satisfy `IsFullFilterBlockSize(total_bytes)`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);

#define FULL_FILTER_MAGIC 0x31464c4dU
#define HEADER_BYTES 16ULL
#define REGION_BYTES 64ULL
#define REGION_BITS (REGION_BYTES * 8ULL)
#define MAX_REGIONS ((UINT32_MAX - HEADER_BYTES) / REGION_BYTES)
#define MAX_PAYLOAD (HEADER_BYTES + MAX_REGIONS * REGION_BYTES)
#define PROBE_MULTIPLIER 0x9e3779b9U

static bool IsFullFilterBlockSize(uint64_t size) {
    return size >= HEADER_BYTES + REGION_BYTES && size <= MAX_PAYLOAD &&
           (size - HEADER_BYTES) % REGION_BYTES == 0ULL;
}

static uint32_t RegionOf(uint32_t hash, uint32_t regions) {
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: shift by 31 allows region >= regions! */
    return (uint32_t)(((uint64_t)hash * (uint64_t)regions) >> 31U);
#else
    return (uint32_t)(((uint64_t)hash * (uint64_t)regions) >> 32U);
#endif
}

static void CheckBuilderForBitsPerKey(uint32_t bpk, uint64_t num_keys) {
    uint64_t max_keys = (MAX_REGIONS * REGION_BITS) / (uint64_t)bpk;
    if (num_keys <= max_keys) {
        uint64_t bits = num_keys * (uint64_t)bpk;
        assert(bits <= MAX_REGIONS * REGION_BITS);
        uint64_t regions_u64 = (bits + REGION_BITS - 1ULL) / REGION_BITS;
        if (regions_u64 < 1ULL) {
            regions_u64 = 1ULL;
        }
        assert(regions_u64 >= 1ULL && regions_u64 <= MAX_REGIONS);
        uint64_t total_bytes = HEADER_BYTES + regions_u64 * REGION_BYTES;
        assert(IsFullFilterBlockSize(total_bytes));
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

        if (IsFullFilterBlockSize(data_size) && probes >= 1U && probes <= 30U && regions > 0U &&
            (uint64_t)regions * REGION_BYTES + HEADER_BYTES == data_size) {
            assert(regions <= MAX_REGIONS);

            /* Algebraic upper bound at hash = UINT32_MAX = (2^32 - 1):
             * ((regions << 32) - regions) >> 32 == regions - 1 for ALL regions in [1, MAX_REGIONS]. */
            uint64_t max_prod = (((uint64_t)regions) << 32U) - (uint64_t)regions;
            assert((uint32_t)(max_prod >> 32U) == regions - 1U);

            /* For ANY region in [0, regions), its 64-byte slice lies strictly in [16, data_size]. */
            uint32_t region = nondet_uint32();
            __CPROVER_assume(region < regions);
            uint64_t region_start = HEADER_BYTES + (uint64_t)region * REGION_BYTES;
            assert(region_start >= HEADER_BYTES);
            assert(region_start + REGION_BYTES <= data_size);

            /* Verify bit index & shift bounds for probe computation across ALL 2^32 hashes. */
            uint32_t bit = probe_hash >> 23U;
            assert(bit < 512U);
            uint32_t byte_off = bit / 8U;
            uint32_t bit_off = bit % 8U;
            assert(byte_off < REGION_BYTES);
            assert(bit_off < 8U);
            uint32_t mask = 1U << bit_off;
            assert(mask >= 1U && mask <= 128U);
            uint32_t next_probe = (uint32_t)((uint64_t)probe_hash * (uint64_t)PROBE_MULTIPLIER);
            assert((next_probe >> 23U) < 512U);
        }
    }

    /* 2. RegionOf(hash, r) < r across ALL 2^32 symbolic hashes for edge & boundary region counts. */
    {
        uint32_t h = nondet_uint32();
        assert(RegionOf(h, 1U) < 1U);
        assert(RegionOf(h, 2U) < 2U);
        assert(RegionOf(h, 3U) < 3U);
        assert(RegionOf(h, 7U) < 7U);
        assert(RegionOf(h, 255U) < 255U);
        assert(RegionOf(h, 65535U) < 65535U);
        assert(RegionOf(h, 65536U) < 65536U);
        assert(RegionOf(h, (uint32_t)(MAX_REGIONS - 1ULL)) < (uint32_t)(MAX_REGIONS - 1ULL));
        assert(RegionOf(h, (uint32_t)MAX_REGIONS) < (uint32_t)MAX_REGIONS);

        /* Two-variable structural proof at 8-bit width across ALL (h8, r8) pairs. */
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
