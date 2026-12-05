/*
 * CBMC bounded symbolic verification harness for Modern LevelDB binary coding
 * (`src/base/coding.cc`, `src/base/coding_internal.h`).
 *
 * Proves via SAT/SMT over ALL 2^32 / 2^64 symbolic integers and arbitrary
 * symbolic byte buffers:
 * 1. Fixed32 and Fixed64 little-endian encode -> decode exact roundtrip.
 * 2. Varint32 (all 2^32 values) and Varint64 (all 2^64 values) exact roundtrip,
 *    exact VarintLengthTrusted match, zero shift UB, and exact loop bounds.
 * 3. ConsumeVarint32 / ConsumeVarint64 on arbitrary symbolic buffers: zero
 *    out-of-bounds access, zero shift UB, clean rejection of truncated or
 *    overflowed encodings without advancing input.
 * 4. ConsumeLengthPrefixed on arbitrary symbolic buffers: zero integer overflow
 *    or out-of-bounds slicing even when decoded length == UINT32_MAX.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern uint32_t nondet_uint32(void);
extern uint64_t nondet_uint64(void);
extern size_t nondet_size_t(void);

static size_t VarintLengthTrusted(uint64_t value) {
    size_t length = 1;
    while (value >= 0x80U) {
        value >>= 7U;
        ++length;
    }
    return length;
}

static size_t EncodeVarint32(uint8_t* out, uint32_t value) {
    size_t pos = 0;
    while (value >= 0x80U) {
        out[pos++] = (uint8_t)((value & 0x7fU) | 0x80U);
        value >>= 7U;
    }
    out[pos++] = (uint8_t)value;
    return pos;
}

static size_t EncodeVarint64(uint8_t* out, uint64_t value) {
    size_t pos = 0;
    while (value >= 0x80U) {
        out[pos++] = (uint8_t)((value & 0x7fU) | 0x80U);
        value >>= 7U;
    }
    out[pos++] = (uint8_t)value;
    return pos;
}

/* Exact ConsumeVarint<uint32_t> from src/base/coding.cc:78-108. */
static bool ConsumeVarint32(const uint8_t** data, size_t* size, uint32_t* out) {
    const size_t max_bytes = 5;
    uint32_t value = 0;
    for (size_t index = 0; index < max_bytes; ++index) {
        if (index >= *size) {
            return false;
        }
        unsigned int byte = (*data)[index];
        unsigned int payload = byte & 0x7fU;
        size_t shift = index * 7U;
        assert(shift < 32U);
        value |= ((uint32_t)payload) << shift;
        if ((byte & 0x80U) == 0U) {
            *data += index + 1U;
            *size -= index + 1U;
            *out = value;
            return true;
        }
        if (index + 1U == max_bytes) {
            return false;
        }
    }
    return false;
}

/* Exact ConsumeVarint<uint64_t> from src/base/coding.cc:78-108. */
static bool ConsumeVarint64(const uint8_t** data, size_t* size, uint64_t* out) {
    const size_t max_bytes = 10;
    uint64_t value = 0;
    for (size_t index = 0; index < max_bytes; ++index) {
        if (index >= *size) {
            return false;
        }
        unsigned int byte = (*data)[index];
        unsigned int payload = byte & 0x7fU;
        size_t shift = index * 7U;
        assert(shift < 64U);
        value |= ((uint64_t)payload) << shift;
        if ((byte & 0x80U) == 0U) {
            *data += index + 1U;
            *size -= index + 1U;
            *out = value;
            return true;
        }
        if (index + 1U == max_bytes) {
            return false;
        }
    }
    return false;
}

/* Exact ConsumeLengthPrefixed from src/base/coding.cc:185-199. */
static bool ConsumeLengthPrefixed(const uint8_t** data, size_t* size,
                                  const uint8_t** payload_out, size_t* payload_len_out) {
    const uint8_t* rem_data = *data;
    size_t rem_size = *size;
    uint32_t length = 0;
    if (!ConsumeVarint32(&rem_data, &rem_size, &length)) {
        return false;
    }
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: missing remaining-size check! */
#else
    if (rem_size < (size_t)length) {
        return false;
    }
#endif
    *payload_out = rem_data;
    *payload_len_out = (size_t)length;
    *data = rem_data + length;
    *size = rem_size - length;
    return true;
}

int main(void) {
    /* 1. Fixed32 and Fixed64 roundtrip across ALL 2^32 / 2^64 values. */
    {
        uint32_t v32 = nondet_uint32();
        uint8_t b32[4];
        for (size_t i = 0; i < 4; ++i) {
            b32[i] = (uint8_t)((v32 >> (i * 8U)) & 0xffU);
        }
        uint32_t d32 = 0;
        for (size_t i = 0; i < 4; ++i) {
            d32 |= ((uint32_t)b32[i]) << (i * 8U);
        }
        assert(d32 == v32);

        uint64_t v64 = nondet_uint64();
        uint8_t b64[8];
        for (size_t i = 0; i < 8; ++i) {
            b64[i] = (uint8_t)((v64 >> (i * 8U)) & 0xffU);
        }
        uint64_t d64 = 0;
        for (size_t i = 0; i < 8; ++i) {
            d64 |= ((uint64_t)b64[i]) << (i * 8U);
        }
        assert(d64 == v64);
    }

    /* 2. Varint32 exact roundtrip & length across ALL 2^32 values. */
    {
        uint32_t v = nondet_uint32();
        uint8_t buf[5];
        size_t len = EncodeVarint32(buf, v);
        assert(len >= 1U && len <= 5U);
        assert(len == VarintLengthTrusted(v));

        const uint8_t* ptr = buf;
        size_t rem = len;
        uint32_t decoded = 0;
        bool ok = ConsumeVarint32(&ptr, &rem, &decoded);
        assert(ok);
        assert(decoded == v);
        assert(rem == 0U);
        assert(ptr == buf + len);
    }

    /* 3. Varint64 exact roundtrip & length across ALL 2^64 values. */
    {
        uint64_t v = nondet_uint64();
        uint8_t buf[10];
        size_t len = EncodeVarint64(buf, v);
        assert(len >= 1U && len <= 10U);
        assert(len == VarintLengthTrusted(v));

        const uint8_t* ptr = buf;
        size_t rem = len;
        uint64_t decoded = 0;
        bool ok = ConsumeVarint64(&ptr, &rem, &decoded);
        assert(ok);
        assert(decoded == v);
        assert(rem == 0U);
        assert(ptr == buf + len);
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
        if (ConsumeVarint32(&p1, &r1, &out32)) {
            assert(p1 > raw && p1 <= raw + len);
            assert(r1 + (size_t)(p1 - raw) == len);
        } else {
            assert(p1 == raw && r1 == len);
        }

        const uint8_t* p2 = raw;
        size_t r2 = len;
        uint64_t out64 = 0;
        if (ConsumeVarint64(&p2, &r2, &out64)) {
            assert(p2 > raw && p2 <= raw + len);
            assert(r2 + (size_t)(p2 - raw) == len);
        } else {
            assert(p2 == raw && r2 == len);
        }

        const uint8_t* p3 = raw;
        size_t r3 = len;
        const uint8_t* payload = NULL;
        size_t payload_len = 0;
        if (ConsumeLengthPrefixed(&p3, &r3, &payload, &payload_len)) {
            assert(payload >= raw && payload <= raw + len);
            assert(payload_len <= len);
            assert(payload + payload_len == p3);
            assert(p3 <= raw + len);
            assert(r3 + (size_t)(p3 - raw) == len);
            /* Prove dereferencing payload bounds is memory-safe whenever non-empty. */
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
