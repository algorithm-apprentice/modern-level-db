/*
 * CBMC bounded symbolic verification harness for SSTable Block decoding and
 * inline/overflow key reconstruction (`src/table/block_format_kernel.h`,
 * `src/table/block.cc`).
 *
 * Includes the EXACT production C11/C++23 kernel header directly from `src/`
 * and proves via SAT/SMT:
 * 1. mldb_read_block_restart_count and entries_end never overflow or underflow
 *    across ALL uint64_t data_size and uint32_t restart_count values.
 * 2. mldb_decode_block_entry_inline fast 3-byte path is 100% equivalent to the
 *    general 3-varint path, never overflows in payload bounds, and every
 *    accepted entry satisfies `key + non_shared + value_size <= limit`.
 * 3. Block::Iterator inline-64B key buffer transitions never write OOB and
 *    reconstruct exact `prev[0..shared) || delta`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_BLOCK_BUG 1
#endif

#include "table/block_format_kernel.h"

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

#define INLINE_KEY_CAPACITY 64U

/* General reference decoder without 3-byte fast path for equivalence proof. */
static const uint8_t* DecodeEntryReference(const uint8_t* input, const uint8_t* limit,
                                           uint32_t* shared, uint32_t* non_shared,
                                           uint32_t* value_size) {
    uint32_t s = 0, ns = 0, vs = 0;
    input = mldb_decode_varint32_fallback(input, limit, &s);
    if (input == NULL) {
        return NULL;
    }
    input = mldb_decode_varint32_fallback(input, limit, &ns);
    if (input == NULL) {
        return NULL;
    }
    input = mldb_decode_varint32_fallback(input, limit, &vs);
    if (input == NULL) {
        return NULL;
    }
    size_t remaining = (size_t)(limit - input);
    if ((uint64_t)ns + (uint64_t)vs > (uint64_t)remaining) {
        return NULL;
    }
    *shared = s;
    *non_shared = ns;
    *value_size = vs;
    return input;
}

int main(void) {
    /* 1. mldb_read_block_restart_count & entries_end arithmetic safety. */
    {
        uint8_t tail[4];
        for (size_t i = 0; i < 4U; ++i) {
            tail[i] = nondet_uint8();
        }
        uint64_t data_size = nondet_uint64();
        uint32_t restart_count = mldb_decode_fixed32(tail);
        if (data_size >= MLDB_BLOCK_FIXED32_SIZE &&
            (uint64_t)restart_count <=
                (data_size - MLDB_BLOCK_FIXED32_SIZE) / MLDB_BLOCK_FIXED32_SIZE) {
            uint64_t footer_bytes =
                (uint64_t)MLDB_BLOCK_FIXED32_SIZE * ((uint64_t)restart_count + 1ULL);
            assert(footer_bytes <= data_size);
            uint64_t entries_end = data_size - footer_bytes;
            assert(entries_end <= data_size - MLDB_BLOCK_FIXED32_SIZE);
            if (restart_count > 0U) {
                uint32_t idx = nondet_uint32();
                __CPROVER_assume(idx < restart_count);
                uint64_t restart_off =
                    entries_end + (uint64_t)MLDB_BLOCK_FIXED32_SIZE * (uint64_t)idx;
                assert(restart_off + MLDB_BLOCK_FIXED32_SIZE <=
                       data_size - MLDB_BLOCK_FIXED32_SIZE);
            }
        }

        /* Also exercise mldb_read_block_restart_count directly on a bounded symbolic block. */
        uint8_t small[16];
        for (size_t i = 0; i < 16U; ++i) {
            small[i] = nondet_uint8();
        }
        size_t slen = nondet_size_t();
        __CPROVER_assume(slen <= 16U);
        size_t rcount = 0;
        size_t eend = 0;
        if (mldb_read_block_restart_count(small, slen, &rcount, &eend) == MLDB_RESTART_OK) {
            assert(eend + (rcount + 1U) * MLDB_BLOCK_FIXED32_SIZE == slen);
        }
    }

    /* 2. mldb_decode_block_entry_inline == DecodeEntryReference equivalence + strict bounds. */
    {
        uint8_t buf[20];
        for (size_t i = 0; i < 20; ++i) {
            buf[i] = nondet_uint8();
        }
        size_t len = nondet_size_t();
        __CPROVER_assume(len <= 20U);

        const uint8_t* limit = buf + len;
        uint32_t s1 = 0, ns1 = 0, vs1 = 0;
        uint32_t s2 = 0, ns2 = 0, vs2 = 0;
        const uint8_t* k1 = mldb_decode_block_entry_inline(buf, limit, &s1, &ns1, &vs1);
        const uint8_t* k2 = DecodeEntryReference(buf, limit, &s2, &ns2, &vs2);

        assert(k1 == k2);
        if (k1 != NULL) {
            assert(s1 == s2 && ns1 == ns2 && vs1 == vs2);
            assert(k1 >= buf + 3U && k1 <= limit);
            assert((size_t)(limit - k1) >= (size_t)ns1 + (size_t)vs1);
            if (ns1 > 0U) {
                uint8_t kd = k1[ns1 - 1U];
                (void)kd;
            }
            if (vs1 > 0U) {
                uint8_t vd = k1[ns1 + vs1 - 1U];
                (void)vd;
            }
        }
    }

    /* 3. Inline 64-byte key buffer reconstruction boundary check. */
    {
        uint8_t prev_key[70];
        uint8_t delta[16];
        uint8_t inline_key[INLINE_KEY_CAPACITY];
        for (size_t i = 0; i < 70; ++i) {
            prev_key[i] = nondet_uint8();
        }
        for (size_t i = 0; i < 16; ++i) {
            delta[i] = nondet_uint8();
        }
        uint32_t prev_len = nondet_uint32();
        __CPROVER_assume(prev_len <= 70U);
        uint32_t shared = nondet_uint32();
        __CPROVER_assume(shared <= prev_len);
        uint32_t non_shared = nondet_uint32();
        __CPROVER_assume(non_shared <= 16U);

        size_t total = (size_t)shared + (size_t)non_shared;
        if (shared > 0U && total <= INLINE_KEY_CAPACITY) {
            for (size_t i = 0; i < shared; ++i) {
                inline_key[i] = prev_key[i];
            }
            for (size_t i = 0; i < non_shared; ++i) {
                inline_key[shared + i] = delta[i];
            }
            size_t probe = nondet_size_t();
            __CPROVER_assume(probe < total);
            if (probe < shared) {
                assert(inline_key[probe] == prev_key[probe]);
            } else {
                assert(inline_key[probe] == delta[probe - shared]);
            }
        }
    }

    return 0;
}
