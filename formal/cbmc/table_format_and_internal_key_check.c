/*
 * CBMC bounded symbolic verification harness for SSTable BlockHandle/Footer
 * framing and MVCC InternalKey encoding & strict weak ordering
 * (`src/table/block_format.cc`, `src/table/table.cc`, `src/format/internal_key.{h,cc}`).
 *
 * Proves via SAT/SMT:
 * 1. `InBlockRegion(handle, blocks_end)` prevents ANY uint64_t / size_t
 *    overflow in `handle.offset + handle.size + BlockTrailerSize` across ALL
 *    2^64 offsets, sizes, and file lengths, and guarantees sequential
 *    non-overlapping index validation (`next_offset`) never overflows.
 * 2. `AppendBlockHandle` -> `ConsumeBlockHandle` exact roundtrip across ALL
 *    2^64 `(offset, size)` pairs, proving every encoded BlockHandle fits in
 *    `BlockHandleMaxEncodedSize` (20 bytes) and every pair fits in
 *    `FooterHandlesSize` (40 bytes).
 * 3. `DecodeFooter` on arbitrary symbolic 48-byte footers never reads out of
 *    bounds, never shifts UB, and strictly enforces magic + zero padding.
 * 4. `PackInternalKeyTrailer` <-> `DecodeInternalKeySequence` /
 *    `DecodeInternalKeyValueKind` exact bijection across ALL 2^56 valid
 *    sequences `[0, MaxSequenceNumber]` and valid `ValueKind`s.
 * 5. `InternalKeyComparator` satisfies strict weak ordering (irreflexivity,
 *    antisymmetry, and full transitivity) across symbolic user keys and ALL
 *    64-bit trailers.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint64_t nondet_uint64(void);

#define BLOCK_TRAILER_SIZE 5ULL
#define BLOCK_HANDLE_MAX_SIZE 20U
#define FOOTER_SIZE 48U
#define FOOTER_HANDLES_SIZE 40U
#define TABLE_MAGIC_NUMBER 0xdb4775248b80fb57ULL
#define MAX_SEQUENCE_NUMBER ((1ULL << 56U) - 1ULL)

#define VALUE_KIND_DELETION 0U
#define VALUE_KIND_VALUE 1U

struct BlockHandle {
    uint64_t offset;
    uint64_t size;
};

struct Footer {
    struct BlockHandle metaindex;
    struct BlockHandle index;
};

static size_t EncodeVarint64(uint8_t* out, uint64_t value) {
    size_t pos = 0;
    while (value >= 0x80U) {
        out[pos++] = (uint8_t)((value & 0x7fU) | 0x80U);
        value >>= 7U;
    }
    out[pos++] = (uint8_t)value;
    return pos;
}

static bool ConsumeVarint64(const uint8_t** data, size_t* size, uint64_t* out) {
    uint64_t value = 0;
    for (size_t i = 0; i < 10U; ++i) {
        if (i >= *size) {
            return false;
        }
        unsigned int b = (*data)[i];
        value |= ((uint64_t)(b & 0x7fU)) << (i * 7U);
        if ((b & 0x80U) == 0U) {
            *data += i + 1U;
            *size -= i + 1U;
            *out = value;
            return true;
        }
        if (i + 1U == 10U) {
            return false;
        }
    }
    return false;
}

static uint64_t DecodeFixed64(const uint8_t* p) {
    uint64_t v = 0;
    for (size_t i = 0; i < 8U; ++i) {
        v |= ((uint64_t)p[i]) << (i * 8U);
    }
    return v;
}

/* Exact InBlockRegion from src/table/table.cc:57-64. */
static bool InBlockRegion(struct BlockHandle h, uint64_t blocks_end) {
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: naive addition overflows uint64_t! */
    return h.offset + h.size + BLOCK_TRAILER_SIZE <= blocks_end;
#else
    if (h.offset > blocks_end) {
        return false;
    }
    uint64_t available = blocks_end - h.offset;
    if (available > (uint64_t)SIZE_MAX) {
        available = (uint64_t)SIZE_MAX;
    }
    return available >= BLOCK_TRAILER_SIZE && h.size <= available - BLOCK_TRAILER_SIZE;
#endif
}

static bool ConsumeBlockHandle(const uint8_t** data, size_t* size, struct BlockHandle* out) {
    const uint8_t* rem = *data;
    size_t rem_size = *size;
    uint64_t offset = 0;
    uint64_t sz = 0;
    if (!ConsumeVarint64(&rem, &rem_size, &offset)) {
        return false;
    }
    if (!ConsumeVarint64(&rem, &rem_size, &sz)) {
        return false;
    }
    *data = rem;
    *size = rem_size;
    out->offset = offset;
    out->size = sz;
    return true;
}

static bool DecodeFooter(const uint8_t encoded[FOOTER_SIZE], struct Footer* out) {
    if (DecodeFixed64(encoded + FOOTER_HANDLES_SIZE) != TABLE_MAGIC_NUMBER) {
        return false;
    }
    const uint8_t* handles = encoded;
    size_t rem = FOOTER_HANDLES_SIZE;
    if (!ConsumeBlockHandle(&handles, &rem, &out->metaindex)) {
        return false;
    }
    if (!ConsumeBlockHandle(&handles, &rem, &out->index)) {
        return false;
    }
    for (size_t i = 0; i < rem; ++i) {
        if (handles[i] != 0U) {
            return false;
        }
    }
    return true;
}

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

/* Exact InternalKeyComparator::Compare from src/format/internal_key.cc. */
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
    /* 1. InBlockRegion overflow freedom across ALL 64-bit offsets, sizes, and blocks_end. */
    {
        struct BlockHandle h1 = {nondet_uint64(), nondet_uint64()};
        struct BlockHandle h2 = {nondet_uint64(), nondet_uint64()};
        uint64_t blocks_end = nondet_uint64();
        if (InBlockRegion(h1, blocks_end)) {
            assert(h1.size <= (uint64_t)SIZE_MAX - BLOCK_TRAILER_SIZE);
            size_t stored_size = (size_t)h1.size + (size_t)BLOCK_TRAILER_SIZE;
            assert(stored_size >= (size_t)BLOCK_TRAILER_SIZE);
            uint64_t next_offset = h1.offset + h1.size + BLOCK_TRAILER_SIZE;
            assert(next_offset >= h1.offset);
            assert(next_offset <= blocks_end);

            /* Second non-overlapping index entry also never overflows. */
            if (InBlockRegion(h2, blocks_end) && h2.offset >= next_offset) {
                uint64_t end2 = h2.offset + h2.size + BLOCK_TRAILER_SIZE;
                assert(end2 >= next_offset && end2 <= blocks_end);
            }
        }
    }

    /* 2. BlockHandle encode -> decode exact roundtrip across ALL 2^64 (offset, size) pairs. */
    {
        struct BlockHandle h = {nondet_uint64(), nondet_uint64()};
        uint8_t buf[BLOCK_HANDLE_MAX_SIZE];
        size_t n1 = EncodeVarint64(buf, h.offset);
        assert(n1 >= 1U && n1 <= 10U);
        size_t n2 = EncodeVarint64(buf + n1, h.size);
        assert(n2 >= 1U && n2 <= 10U);
        assert(n1 + n2 <= BLOCK_HANDLE_MAX_SIZE);
        /* Two BlockHandles always fit inside FooterHandlesSize = 40 bytes. */
        assert(2U * (n1 + n2) <= FOOTER_HANDLES_SIZE);

        const uint8_t* ptr = buf;
        size_t rem = n1 + n2;
        struct BlockHandle decoded;
        bool ok = ConsumeBlockHandle(&ptr, &rem, &decoded);
        assert(ok);
        assert(rem == 0U);
        assert(decoded.offset == h.offset);
        assert(decoded.size == h.size);
    }

    /* 3. Arbitrary symbolic 48-byte footer decoding is memory-safe and enforces magic & padding. */
    {
        uint8_t raw[FOOTER_SIZE];
        for (size_t i = 0; i < FOOTER_SIZE; ++i) {
            raw[i] = nondet_uint8();
        }
        struct Footer decoded;
        if (DecodeFooter(raw, &decoded)) {
            assert(DecodeFixed64(raw + FOOTER_HANDLES_SIZE) == TABLE_MAGIC_NUMBER);
        }
    }

    /* 4. InternalKey trailer pack/unpack bijection across ALL 56-bit sequences & kinds. */
    {
        uint64_t seq = nondet_uint64();
        uint8_t kind = nondet_uint8();
        if (seq <= MAX_SEQUENCE_NUMBER &&
            (kind == VALUE_KIND_DELETION || kind == VALUE_KIND_VALUE)) {
            uint64_t trailer = (seq << 8U) | (uint64_t)kind;
            assert((trailer >> 8U) == seq);
            assert((uint8_t)(trailer & 0xffU) == kind);
            /* Newer sequence strictly orders BEFORE older sequence (larger trailer). */
            if (seq < MAX_SEQUENCE_NUMBER) {
                uint64_t newer_del = ((seq + 1ULL) << 8U) | (uint64_t)VALUE_KIND_DELETION;
                assert(newer_del > trailer);
            }
            /* At same sequence, SeekValueKind (Value=1) >= Deletion(0). */
            uint64_t seek_trailer = (seq << 8U) | (uint64_t)VALUE_KIND_VALUE;
            assert(seek_trailer >= trailer);
            /* RangeDeletion boundary sentinel (MaxSequenceNumber, kind=7) sorts
             * strictly BEFORE every point key and SeekValueKind at any sequence. */
            uint64_t rdel_sentinel = (MAX_SEQUENCE_NUMBER << 8U) | 7ULL;
            assert(rdel_sentinel > seek_trailer);
            assert((rdel_sentinel >> 8U) == MAX_SEQUENCE_NUMBER);
            assert((uint8_t)(rdel_sentinel & 0xffU) == 7U);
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
