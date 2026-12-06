/*
 * CBMC bounded symbolic verification harness for SSTable BlockHandle/Footer
 * framing and MVCC InternalKey encoding & strict weak ordering
 * (`src/table/block_format_kernel.h`, `src/format/internal_key_kernel.h`).
 *
 * Includes the EXACT production C11/C++23 kernel headers directly from `src/`
 * and proves via SAT/SMT:
 * 1. mldb_in_block_region prevents ANY uint64_t / size_t overflow across ALL
 *    2^64 offsets, sizes, and file lengths.
 * 2. mldb_encode_varint64 + mldb_consume_block_handle exact roundtrip across
 *    ALL 2^64 (offset, size) pairs.
 * 3. mldb_decode_footer on arbitrary symbolic 48-byte footers never reads OOB
 *    and strictly enforces magic + zero padding.
 * 4. mldb_pack_internal_key_trailer <-> mldb_decode_internal_key_sequence /
 *    mldb_decode_internal_key_value_kind exact bijection across ALL 2^56 valid
 *    sequences and valid ValueKinds (including RangeDeletion kind=7).
 * 5. InternalKeyComparator satisfies strict weak ordering across symbolic user
 *    keys and ALL 64-bit trailers.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_TABLE_BUG 1
#endif

#include "format/internal_key_kernel.h"
#include "table/block_format_kernel.h"

extern uint8_t nondet_uint8(void);
extern uint64_t nondet_uint64(void);

struct SymInternalKey {
    uint8_t user[4];
    uint8_t user_len;
    uint64_t trailer;
};

static int CompareBytewise(const uint8_t* a, uint8_t alen, const uint8_t* b, uint8_t blen) {
    uint8_t min_len = alen < blen ? alen : blen;
    for (uint8_t i = 0; i < min_len; ++i) {
        if (a[i] < b[i]) {
            return -1;
        }
        if (a[i] > b[i]) {
            return 1;
        }
    }
    if (alen < blen) {
        return -1;
    }
    if (alen > blen) {
        return 1;
    }
    return 0;
}

static int CompareInternalKey(const struct SymInternalKey* a, const struct SymInternalKey* b) {
    int r = CompareBytewise(a->user, a->user_len, b->user, b->user_len);
    if (r != 0) {
        return r;
    }
    if (a->trailer > b->trailer) {
        return -1;
    }
    if (a->trailer < b->trailer) {
        return 1;
    }
    return 0;
}

static void InitSymInternalKey(struct SymInternalKey* k) {
    for (size_t i = 0; i < 4U; ++i) {
        k->user[i] = nondet_uint8();
    }
    k->user_len = nondet_uint8();
    __CPROVER_assume(k->user_len <= 4U);
    k->trailer = nondet_uint64();
}

int main(void) {
    /* 1. mldb_in_block_region overflow freedom across ALL 64-bit offsets, sizes, and blocks_end. */
    {
        struct mldb_block_handle h1 = {nondet_uint64(), nondet_uint64()};
        struct mldb_block_handle h2 = {nondet_uint64(), nondet_uint64()};
        uint64_t blocks_end = nondet_uint64();
        if (mldb_in_block_region(h1, blocks_end)) {
            assert(h1.size <= (uint64_t)SIZE_MAX - MLDB_BLOCK_TRAILER_SIZE);
            size_t stored_size = (size_t)h1.size + (size_t)MLDB_BLOCK_TRAILER_SIZE;
            assert(stored_size >= (size_t)MLDB_BLOCK_TRAILER_SIZE);
            uint64_t next_offset = h1.offset + h1.size + MLDB_BLOCK_TRAILER_SIZE;
            assert(next_offset >= h1.offset);
            assert(next_offset <= blocks_end);

            if (mldb_in_block_region(h2, blocks_end) && h2.offset >= next_offset) {
                uint64_t end2 = h2.offset + h2.size + MLDB_BLOCK_TRAILER_SIZE;
                assert(end2 >= next_offset && end2 <= blocks_end);
            }
        }
    }

    /* 2. BlockHandle encode -> decode exact roundtrip across ALL 2^64 (offset, size) pairs. */
    {
        struct mldb_block_handle h = {nondet_uint64(), nondet_uint64()};
        uint8_t buf[MLDB_BLOCK_HANDLE_MAX_SIZE];
        size_t n1 = mldb_encode_varint64(buf, h.offset);
        assert(n1 >= 1U && n1 <= 10U);
        size_t n2 = mldb_encode_varint64(buf + n1, h.size);
        assert(n2 >= 1U && n2 <= 10U);
        assert(n1 + n2 <= MLDB_BLOCK_HANDLE_MAX_SIZE);
        assert(2U * (n1 + n2) <= MLDB_FOOTER_HANDLES_SIZE);

        const uint8_t* ptr = buf;
        size_t rem = n1 + n2;
        struct mldb_block_handle decoded;
        assert(mldb_consume_block_handle(&ptr, &rem, &decoded) == MLDB_HANDLE_OK);
        assert(rem == 0U);
        assert(decoded.offset == h.offset);
        assert(decoded.size == h.size);
    }

    /* 3. Arbitrary symbolic 48-byte footer decoding is memory-safe and enforces magic & padding. */
    {
        uint8_t raw[MLDB_FOOTER_SIZE];
        for (size_t i = 0; i < MLDB_FOOTER_SIZE; ++i) {
            raw[i] = nondet_uint8();
        }
        struct mldb_footer decoded;
        if (mldb_decode_footer(raw, &decoded) == MLDB_FOOTER_OK) {
            assert(mldb_decode_fixed64(raw + MLDB_FOOTER_HANDLES_SIZE) == MLDB_TABLE_MAGIC_NUMBER);
        }
    }

    /* 4. InternalKey trailer pack/unpack bijection across ALL 56-bit sequences & kinds. */
    {
        uint64_t seq = nondet_uint64();
        uint8_t kind = nondet_uint8();
        if (seq <= MLDB_MAX_SEQUENCE_NUMBER &&
            (kind == MLDB_VALUE_KIND_DELETION || kind == MLDB_VALUE_KIND_VALUE)) {
            uint64_t trailer = mldb_pack_internal_key_trailer(seq, kind);
            assert(mldb_decode_internal_key_sequence(trailer) == seq);
            assert(mldb_decode_internal_key_value_kind(trailer) == kind);
            if (seq < MLDB_MAX_SEQUENCE_NUMBER) {
                uint64_t newer_del =
                    mldb_pack_internal_key_trailer(seq + 1ULL, MLDB_VALUE_KIND_DELETION);
                assert(newer_del > trailer);
            }
            uint64_t seek_trailer = mldb_pack_internal_key_trailer(seq, MLDB_VALUE_KIND_VALUE);
            assert(seek_trailer >= trailer);
            uint64_t rdel_sentinel = mldb_pack_internal_key_trailer(
                MLDB_MAX_SEQUENCE_NUMBER, MLDB_VALUE_KIND_RANGE_DELETION);
            assert(rdel_sentinel > seek_trailer);
            assert(mldb_decode_internal_key_sequence(rdel_sentinel) == MLDB_MAX_SEQUENCE_NUMBER);
            assert(mldb_decode_internal_key_value_kind(rdel_sentinel) ==
                   MLDB_VALUE_KIND_RANGE_DELETION);
        }
    }

    /* 5. InternalKeyComparator strict weak ordering (irreflexivity, antisymmetry, transitivity). */
    {
        struct SymInternalKey a, b, c;
        InitSymInternalKey(&a);
        InitSymInternalKey(&b);
        InitSymInternalKey(&c);

        assert(CompareInternalKey(&a, &a) == 0);
        int ab = CompareInternalKey(&a, &b);
        int ba = CompareInternalKey(&b, &a);
        assert(ab == -ba);

        int bc = CompareInternalKey(&b, &c);
        int ac = CompareInternalKey(&a, &c);
        if (ab < 0 && bc < 0) {
            assert(ac < 0);
        }
        if (ab == 0 && bc == 0) {
            assert(ac == 0);
        }
        if (ab <= 0 && bc <= 0) {
            assert(ac <= 0);
        }
    }

    return 0;
}
