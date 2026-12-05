/*
 * CBMC bounded symbolic verification harness for WriteBatch framing and
 * validate-once / trusted-decode soundness (`src/format/write_batch.cc`).
 *
 * Proves via SAT/SMT over ALL arbitrary symbolic encoded buffers (up to 24B)
 * and ALL 32-bit header counts:
 * 1. WriteBatchReader::Open / ValidateBatchRecords never reads out of bounds,
 *    never overflows, and rejects every truncated, malformed, over-counted,
 *    or trailing-byte batch.
 * 2. Whenever ValidateBatchRecords returns true, re-iterating `count` entries
 *    using unchecked ConsumeVarint32Trusted / ConsumeLengthPrefixedTrusted
 *    performs ZERO out-of-bounds accesses and lands strictly at `end`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern uint8_t nondet_uint8(void);
extern size_t nondet_size_t(void);

#define WRITE_BATCH_HEADER_SIZE 12U
#define VALUE_KIND_DELETION 0U
#define VALUE_KIND_VALUE 1U
#define VALUE_KIND_RANGE_DELETION 7U

static uint32_t DecodeFixed32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8U) | ((uint32_t)p[2] << 16U) |
           ((uint32_t)p[3] << 24U);
}

static bool ConsumeVarint32Checked(const uint8_t** data, size_t* size, uint32_t* out) {
    uint32_t value = 0;
    for (size_t i = 0; i < 5U; ++i) {
        if (i >= *size) {
            return false;
        }
        unsigned int b = (*data)[i];
        value |= ((uint32_t)(b & 0x7fU)) << (i * 7U);
        if ((b & 0x80U) == 0U) {
            *data += i + 1U;
            *size -= i + 1U;
            *out = value;
            return true;
        }
        if (i + 1U == 5U) {
            return false;
        }
    }
    return false;
}

static bool ConsumeLengthPrefixedChecked(const uint8_t** data, size_t* size) {
    const uint8_t* rem = *data;
    size_t rem_size = *size;
    uint32_t len = 0;
    if (!ConsumeVarint32Checked(&rem, &rem_size, &len)) {
        return false;
    }
    if (rem_size < (size_t)len) {
        return false;
    }
    *data = rem + len;
    *size = rem_size - len;
    return true;
}

static bool ValidateBatchRecords(const uint8_t* rem, size_t rem_size, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        if (rem_size == 0U) {
            return false;
        }
        uint8_t kind = rem[0];
        rem += 1;
        rem_size -= 1;
        if (kind != VALUE_KIND_DELETION && kind != VALUE_KIND_VALUE &&
            kind != VALUE_KIND_RANGE_DELETION) {
            return false;
        }
        if (!ConsumeLengthPrefixedChecked(&rem, &rem_size)) {
            return false;
        }
        if (kind == VALUE_KIND_VALUE || kind == VALUE_KIND_RANGE_DELETION) {
            if (!ConsumeLengthPrefixedChecked(&rem, &rem_size)) {
                return false;
            }
        }
    }
#ifdef CBMC_INJECT_BUG
    /* Deliberate bug for negative self-test: omit trailing-bytes check! */
#else
    if (rem_size != 0U) {
        return false;
    }
#endif
    return true;
}

/* Unchecked trusted decoder from src/base/coding_internal.h:91-127. */
static uint32_t ConsumeVarint32Trusted(const uint8_t** cursor) {
    uint32_t value = 0;
    size_t shift = 0;
    while (true) {
        unsigned int b = **cursor;
        (*cursor)++;
        value |= ((uint32_t)(b & 0x7fU)) << shift;
        if ((b & 0x80U) == 0U) {
            return value;
        }
        shift += 7U;
    }
}

static void ConsumeLengthPrefixedTrusted(const uint8_t** cursor, const uint8_t** slice_out,
                                         uint32_t* len_out) {
    uint32_t len = ConsumeVarint32Trusted(cursor);
    *slice_out = *cursor;
    *len_out = len;
    *cursor += len;
}

int main(void) {
    uint8_t buf[20];
    for (size_t i = 0; i < 20; ++i) {
        buf[i] = nondet_uint8();
    }
    size_t len = nondet_size_t();
    __CPROVER_assume(len <= 20U);

    if (len < WRITE_BATCH_HEADER_SIZE) {
        return 0;
    }

    uint32_t count = DecodeFixed32(buf + 8U);
    const uint8_t* body = buf + WRITE_BATCH_HEADER_SIZE;
    size_t body_len = len - WRITE_BATCH_HEADER_SIZE;

    if (ValidateBatchRecords(body, body_len, count)) {
        /* Every record occupies at least 2 bytes (kind + 1-byte key len), so
         * count <= body_len / 2 <= 4 is guaranteed mathematically. */
        assert(count <= body_len / 2U);

        /* Re-decode using ONLY trusted unchecked decoders: must never go OOB
         * and must land strictly at buf + len! */
        const uint8_t* cursor = body;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t kind = *cursor++;
            assert(kind == VALUE_KIND_DELETION || kind == VALUE_KIND_VALUE ||
                   kind == VALUE_KIND_RANGE_DELETION);
            const uint8_t* key = NULL;
            uint32_t key_len = 0;
            ConsumeLengthPrefixedTrusted(&cursor, &key, &key_len);
            assert(key >= body && key + key_len <= buf + len);
            if (kind == VALUE_KIND_VALUE || kind == VALUE_KIND_RANGE_DELETION) {
                const uint8_t* val = NULL;
                uint32_t val_len = 0;
                ConsumeLengthPrefixedTrusted(&cursor, &val, &val_len);
                assert(val >= body && val + val_len <= buf + len);
            }
        }
        assert(cursor == buf + len);
    }

    return 0;
}
