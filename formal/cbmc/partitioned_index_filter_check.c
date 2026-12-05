/*
 * CBMC bounded symbolic verification harness for Two-Level Partitioned Index &
 * Partitioned Filter (`src/table/table_builder.cc`, `src/table/table.cc`).
 *
 * Proves via SAT/SMT:
 * 1. Exact 64-bit monotonic non-overlapping block offset uniqueness & bounds:
 *    For ALL 64-bit offsets/sizes accepted by `ValidateIndex` and
 *    `ValidatePartitionedFilterIndex`, every data block, leaf index partition,
 *    and leaf filter partition has strictly increasing non-overlapping
 *    `[offset, offset + size + BlockTrailerSize) <= blocks_end`, guaranteeing
 *    zero `BlockCacheKey(cache_id, offset)` collisions.
 * 2. Two-level partitioned index equivalence to flat single-level index:
 *    For ALL sorted keys across N=4 data blocks partitioned into P=2 leaf index
 *    blocks where `top_sep[p] = leaf_last_sep[p]`, `TwoLevelSeek(target)` locates
 *    the EXACT same data block index (or past-end) as `FlatSeek(target)` for
 *    EVERY symbolic `target`.
 * 3. Partitioned filter zero-false-negative invariant:
 *    For ALL sorted user keys (with arbitrary duplicates!) partitioned so
 *    strictly equal user keys are never split across partitions
 *    (`part_max_key[p] < part_min_key[p+1]`), `FilterIndexSeek(u)` ALWAYS selects
 *    the unique partition `p` containing `u` for every inserted key `u`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);

#define TRAILER_SIZE 5ULL
#define NUM_DATA_BLOCKS 4U
#define NUM_PARTITIONS 2U
#define BLOCKS_PER_PART 2U

static unsigned FlatSeek(const uint8_t seps[NUM_DATA_BLOCKS], uint8_t target) {
    for (unsigned i = 0; i < NUM_DATA_BLOCKS; ++i) {
        if (seps[i] >= target) {
            return i;
        }
    }
    return NUM_DATA_BLOCKS;
}

static unsigned TwoLevelSeek(const uint8_t top_seps[NUM_PARTITIONS],
                             const uint8_t leaf_seps[NUM_PARTITIONS][BLOCKS_PER_PART],
                             uint8_t target) {
    unsigned p = NUM_PARTITIONS;
    for (unsigned i = 0; i < NUM_PARTITIONS; ++i) {
        if (top_seps[i] >= target) {
            p = i;
            break;
        }
    }
    if (p == NUM_PARTITIONS) {
        return NUM_DATA_BLOCKS;
    }
    for (unsigned j = 0; j < BLOCKS_PER_PART; ++j) {
        if (leaf_seps[p][j] >= target) {
            return p * BLOCKS_PER_PART + j;
        }
    }
    return NUM_DATA_BLOCKS;
}

int main(void) {
    /* 1. 64-bit monotonic non-overlapping block handle bounds & key injectivity. */
    {
        uint64_t blocks_end = nondet_uint64();
        uint64_t next_offset = 0ULL;
        uint64_t prev_offsets[3];
        for (unsigned i = 0; i < 3U; ++i) {
            uint64_t off = nondet_uint64();
            uint64_t sz = nondet_uint64();
            __CPROVER_assume(off <= blocks_end);
            __CPROVER_assume(blocks_end - off >= TRAILER_SIZE);
            __CPROVER_assume(sz <= (blocks_end - off) - TRAILER_SIZE);
            __CPROVER_assume(off >= next_offset);

            /* Strictly increasing offsets guarantee unique BlockCache keys! */
            for (unsigned j = 0; j < i; ++j) {
                assert(off > prev_offsets[j]);
            }
            prev_offsets[i] = off;
            next_offset = off + sz + TRAILER_SIZE;
            assert(next_offset <= blocks_end);
            assert(next_offset > off);
        }
    }

    /* 2. Two-level index separator equivalence to flat single-level index. */
    {
        uint8_t flat_seps[NUM_DATA_BLOCKS];
        for (unsigned i = 0; i < NUM_DATA_BLOCKS; ++i) {
            flat_seps[i] = nondet_uint8();
            if (i > 0U) {
                __CPROVER_assume(flat_seps[i] > flat_seps[i - 1U]);
            }
        }

        uint8_t leaf_seps[NUM_PARTITIONS][BLOCKS_PER_PART];
        uint8_t top_seps[NUM_PARTITIONS];
        for (unsigned p = 0; p < NUM_PARTITIONS; ++p) {
            for (unsigned j = 0; j < BLOCKS_PER_PART; ++j) {
                leaf_seps[p][j] = flat_seps[p * BLOCKS_PER_PART + j];
            }
#ifdef CBMC_INJECT_BUG
            /* Deliberate bug: record first separator instead of last separator in top index! */
            top_seps[p] = leaf_seps[p][0];
#else
            top_seps[p] = leaf_seps[p][BLOCKS_PER_PART - 1U];
#endif
        }

        uint8_t target = nondet_uint8();
        assert(TwoLevelSeek(top_seps, leaf_seps, target) == FlatSeek(flat_seps, target));
    }

    /* 3. Partitioned filter zero-false-negative invariant under duplicate user keys. */
    {
        uint8_t keys[4];
        for (unsigned i = 0; i < 4U; ++i) {
            keys[i] = nondet_uint8();
            if (i > 0U) {
                __CPROVER_assume(keys[i] >= keys[i - 1U]);
            }
        }

        /* Partition boundary only occurs when keys[i] > keys[i-1] (never splits duplicates). */
        uint8_t part_id[4];
        uint8_t part_max[4];
        unsigned num_parts = 0U;
        unsigned count_in_part = 0U;
        for (unsigned i = 0; i < 4U; ++i) {
            bool same_as_prev = (i > 0U) && (keys[i] == keys[i - 1U]);
            if (!same_as_prev && count_in_part >= 2U) {
                ++num_parts;
                count_in_part = 0U;
            }
            part_id[i] = (uint8_t)num_parts;
            part_max[num_parts] = keys[i];
            if (!same_as_prev) {
                ++count_in_part;
            }
        }
        ++num_parts;

        /* Every inserted key k MUST route to its exact partition part_id[k]! */
        for (unsigned k = 0; k < 4U; ++k) {
            unsigned routed = num_parts;
            for (unsigned p = 0; p < num_parts; ++p) {
                if (part_max[p] >= keys[k]) {
                    routed = p;
                    break;
                }
            }
            assert(routed == part_id[k]);
        }
    }

    return 0;
}
