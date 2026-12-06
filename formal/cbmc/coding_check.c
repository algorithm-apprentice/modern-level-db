/*
 * CBMC bounded symbolic verification harness for Modern LevelDB binary coding
 * (`src/base/coding_kernel.h`, `src/base/coding.cc`, `src/base/coding_internal.h`).
 *
 * Includes the EXACT production C11/C++23 kernel header directly from `src/`
 * (zero model-to-code duplication) and proves via SAT/SMT over ALL 2^32 / 2^64
 * symbolic integers and arbitrary symbolic byte buffers:
 * 1. Fixed32 and Fixed64 little-endian encode -> decode exact roundtrip.
 * 2. Varint32 (all 2^32 values) and Varint64 (all 2^64 values) exact roundtrip,
 *    exact mldb_varint_length_u64 match, zero shift UB, and exact loop bounds.
 * 3. mldb_consume_varint32 / mldb_consume_varint64 on arbitrary symbolic buffers:
 *    zero OOB access, zero shift UB, clean rejection without advancing input.
 * 4. mldb_consume_length_prefixed on arbitrary symbolic buffers: zero integer
 *    overflow or OOB slicing even when decoded length == UINT32_MAX.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_CODING_BUG 1
#endif

#include "base/coding_kernel.h"

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

int main(void) {
    /* 1. Fixed32 and Fixed64 roundtrip across ALL 2^32 / 2^64 values. */
    {
        uint32_t v32 = nondet_uint32();
        uint8_t b32[4];
        mldb_encode_fixed32(b32, v32);
        assert(mldb_decode_fixed32(b32) == v32);

        uint64_t v64 = nondet_uint64();
        uint8_t b64[8];
        mldb_encode_fixed64(b64, v64);
        assert(mldb_decode_fixed64(b64) == v64);
    }

    /* 2. Varint32 exact roundtrip & length across ALL 2^32 values. */
    {
        uint32_t v = nondet_uint32();
        uint8_t buf[5];
        size_t len = mldb_encode_varint32(buf, v);
        assert(len >= 1U && len <= 5U);
        assert(len == mldb_varint_length_u64(v));

        const uint8_t* ptr = buf;
        size_t rem = len;
        uint32_t decoded = 0;
        assert(mldb_consume_varint32(&ptr, &rem, &decoded) == MLDB_CODING_OK);
        assert(decoded == v);
        assert(rem == 0U);
        assert(ptr == buf + len);

        const uint8_t* tptr = buf;
        assert(mldb_consume_varint32_trusted(&tptr) == v);
        assert(tptr == buf + len);
    }

    /* 3. Varint64 exact roundtrip & length across ALL 2^64 values. */
    {
        uint64_t v = nondet_uint64();
        uint8_t buf[10];
        size_t len = mldb_encode_varint64(buf, v);
        assert(len >= 1U && len <= 10U);
        assert(len == mldb_varint_length_u64(v));

        const uint8_t* ptr = buf;
        size_t rem = len;
        uint64_t decoded = 0;
        assert(mldb_consume_varint64(&ptr, &rem, &decoded) == MLDB_CODING_OK);
        assert(decoded == v);
        assert(rem == 0U);
        assert(ptr == buf + len);

        const uint8_t* tptr = buf;
        assert(mldb_consume_varint64_trusted(&tptr) == v);
        assert(tptr == buf + len);
    }

    /* 4. Arbitrary symbolic buffers for ConsumeVarint32 / ConsumeVarint64 / ConsumeLengthPrefixed. */
    {
        uint8_t raw[12];
        for (size_t i = 0; i < 12; ++i) {
            raw[i] = nondet_uint8();
        }
        size_t len = nondet_size_t();
        __CPROVER_assume(len <= 12U);

        const uint8_t* p1 = raw;
        size_t r1 = len;
        uint32_t out32 = 0;
        if (mldb_consume_varint32(&p1, &r1, &out32) == MLDB_CODING_OK) {
            assert(p1 > raw && p1 <= raw + len);
            assert(r1 + (size_t)(p1 - raw) == len);
        } else {
            assert(p1 == raw && r1 == len);
        }

        const uint8_t* p2 = raw;
        size_t r2 = len;
        uint64_t out64 = 0;
        if (mldb_consume_varint64(&p2, &r2, &out64) == MLDB_CODING_OK) {
            assert(p2 > raw && p2 <= raw + len);
            assert(r2 + (size_t)(p2 - raw) == len);
        } else {
            assert(p2 == raw && r2 == len);
        }

        const uint8_t* p3 = raw;
        size_t r3 = len;
        const uint8_t* payload = NULL;
        size_t payload_len = 0;
        if (mldb_consume_length_prefixed(&p3, &r3, &payload, &payload_len) == MLDB_CODING_OK) {
            assert(payload >= raw && payload <= raw + len);
            assert(payload_len <= len);
            assert(payload + payload_len == p3);
            assert(p3 <= raw + len);
            assert(r3 + (size_t)(p3 - raw) == len);
            if (payload_len > 0U) {
                uint8_t first = payload[0];
                uint8_t last = payload[payload_len - 1U];
                (void)first;
                (void)last;
            }
        } else {
            assert(p3 == raw && r3 == len);
        }
    }

    return 0;
}
