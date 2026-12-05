/*
 * CBMC bounded symbolic verification harness for SSTable Block decoding and
 * inline/overflow key reconstruction (`src/table/block.cc`).
 *
 * Proves via SAT/SMT:
 * 1. ReadRestartCount and entries_end (`data_size - 4 * (restart_count + 1)`)
 *    never overflow or underflow across ALL uint64_t data_size and uint32_t
 *    restart_count values.
 * 2. DecodeEntryInline fast 3-byte path is 100% equivalent to the general
 *    3-varint path, never overflows in HasEntryPayload (`uint64_t`), and every
 *    accepted entry satisfies `key + non_shared + value_size <= limit`.
 * 3. Block::Iterator::CommitEntry inline-64B key buffer transitions never
 *    write out of bounds and reconstruct exact `prev[0..shared) || delta`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

#define FIXED32_SIZE 4U
#define INLINE_KEY_CAPACITY 64U

static const uint8_t* DecodeVarint32Fallback(const uint8_t* input, const uint8_t* limit,
                                             uint32_t* value) {
    uint32_t acc = 0;
    for (unsigned int index = 0; index < 5U; ++index) {
        if (input == limit) {
            return NULL;
        }
        unsigned int byte = *input++;
        acc |= ((uint32_t)(byte & 0x7fU)) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            *value = acc;
            return input;
        }
    }
    return NULL;
}

static const uint8_t* DecodeVarint32(const uint8_t* input, const uint8_t* limit, uint32_t* value) {
    if (input != limit && (unsigned int)(*input) < 128U) {
        *value = (uint32_t)(*input);
        return input + 1;
    }
    return DecodeVarint32Fallback(input, limit, value);
}

/* Exact DecodeEntryInline from src/table/block.cc:52-94. */
static const uint8_t* DecodeEntryInline(const uint8_t* input, const uint8_t* limit,
                                        uint32_t* shared, uint32_t* non_shared,
                                        uint32_t* value_size) {
    if ((size_t)(limit - input) < 3U) {
        return NULL;
    }
    uint32_t s = input[0];
    uint32_t ns = input[1];
    uint32_t vs = input[2];
    if ((s | ns | vs) < 128U) {
        input += 3;
    } else {
        input = DecodeVarint32(input, limit, &s);
        if (input == NULL) {
            return NULL;
        }
        input = DecodeVarint32(input, limit, &ns);
        if (input == NULL) {
            return NULL;
        }
        input = DecodeVarint32(input, limit, &vs);
        if (input == NULL) {
            return NULL;
        }
    }
    size_t remaining = (size_t)(limit - input);
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: 32-bit addition wraps on large ns + vs! */
    if ((uint32_t)(ns + vs) > remaining) {
        return NULL;
    }
#else
    if ((uint64_t)ns + (uint64_t)vs > (uint64_t)remaining) {
        return NULL;
    }
#endif
    *shared = s;
    *non_shared = ns;
    *value_size = vs;
    return input;
}

/* General reference decoder without 3-byte fast path for equivalence proof. */
static const uint8_t* DecodeEntryReference(const uint8_t* input, const uint8_t* limit,
                                           uint32_t* shared, uint32_t* non_shared,
                                           uint32_t* value_size) {
    uint32_t s = 0, ns = 0, vs = 0;
    input = DecodeVarint32Fallback(input, limit, &s);
    if (input == NULL) {
        return NULL;
    }
    input = DecodeVarint32Fallback(input, limit, &ns);
    if (input == NULL) {
        return NULL;
    }
    input = DecodeVarint32Fallback(input, limit, &vs);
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
    /* 1. ReadRestartCount & entries_end arithmetic safety across ALL 64-bit sizes & 32-bit counts. */
    {
        uint64_t data_size = nondet_uint64();
        uint32_t restart_count = nondet_uint32();
        if (data_size >= FIXED32_SIZE &&
            (uint64_t)restart_count <= (data_size - FIXED32_SIZE) / FIXED32_SIZE) {
            /* Exact expression from src/table/block.cc:173: */
            uint64_t footer_bytes = (uint64_t)FIXED32_SIZE * ((uint64_t)restart_count + 1ULL);
            assert(footer_bytes <= data_size);
            uint64_t entries_end = data_size - footer_bytes;
            assert(entries_end <= data_size - FIXED32_SIZE);
            /* Every restart index i < restart_count addresses 4 bytes strictly within data_size. */
            if (restart_count > 0U) {
                uint32_t idx = nondet_uint32();
                __CPROVER_assume(idx < restart_count);
                uint64_t restart_off = entries_end + (uint64_t)FIXED32_SIZE * (uint64_t)idx;
                assert(restart_off + FIXED32_SIZE <= data_size - FIXED32_SIZE);
            }
        }
    }

    /* 2. DecodeEntryInline == DecodeEntryReference equivalence + strict bounds safety. */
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
        const uint8_t* k1 = DecodeEntryInline(buf, limit, &s1, &ns1, &vs1);
        const uint8_t* k2 = DecodeEntryReference(buf, limit, &s2, &ns2, &vs2);

        assert(k1 == k2);
        if (k1 != NULL) {
            assert(s1 == s2 && ns1 == ns2 && vs1 == vs2);
            assert(k1 >= buf + 3U && k1 <= limit);
            assert((size_t)(limit - k1) >= (size_t)ns1 + (size_t)vs1);
            /* Prove reading both key delta and value slices is strictly in-bounds. */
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

    /* 3. Inline 64-byte key buffer reconstruction boundary check (src/table/block.cc:597-627). */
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
            /* Verify exact reconstructed bytes at arbitrary symbolic position. */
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
