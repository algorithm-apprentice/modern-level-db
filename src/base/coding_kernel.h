#ifndef MODERN_LEVELDB_BASE_CODING_KERNEL_H_
#define MODERN_LEVELDB_BASE_CODING_KERNEL_H_

/*
 * Shared C11 / C++23 binary-coding core kernel.
 *
 * Included directly by both production C++ (`src/base/coding.cc`,
 * `src/base/coding_internal.h`) and CBMC bounded symbolic verification
 * harnesses (`formal/cbmc/coding_check.c`, `write_batch_check.c`,
 * `table_format_and_internal_key_check.c`) to eliminate model-to-code drift.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef MLDB_CAST
#ifdef __cplusplus
#define MLDB_CAST(T, expr) static_cast<T>(expr)
#else
#define MLDB_CAST(T, expr) ((T)(expr))
#endif
#endif

enum mldb_coding_status {
    MLDB_CODING_OK = 0,
    MLDB_CODING_TRUNCATED = 1,
    MLDB_CODING_OVERFLOW = 2,
    MLDB_CODING_TRUNCATED_PAYLOAD = 3
};

static inline void mldb_encode_fixed32(uint8_t out[4], uint32_t value) {
    out[0] = MLDB_CAST(uint8_t, value & 0xffU);
    out[1] = MLDB_CAST(uint8_t, (value >> 8U) & 0xffU);
    out[2] = MLDB_CAST(uint8_t, (value >> 16U) & 0xffU);
    out[3] = MLDB_CAST(uint8_t, (value >> 24U) & 0xffU);
}

static inline uint32_t mldb_decode_fixed32(const uint8_t in[4]) {
    return MLDB_CAST(uint32_t, in[0]) | (MLDB_CAST(uint32_t, in[1]) << 8U) |
           (MLDB_CAST(uint32_t, in[2]) << 16U) | (MLDB_CAST(uint32_t, in[3]) << 24U);
}

static inline void mldb_encode_fixed64(uint8_t out[8], uint64_t value) {
    out[0] = MLDB_CAST(uint8_t, value & 0xffULL);
    out[1] = MLDB_CAST(uint8_t, (value >> 8U) & 0xffULL);
    out[2] = MLDB_CAST(uint8_t, (value >> 16U) & 0xffULL);
    out[3] = MLDB_CAST(uint8_t, (value >> 24U) & 0xffULL);
    out[4] = MLDB_CAST(uint8_t, (value >> 32U) & 0xffULL);
    out[5] = MLDB_CAST(uint8_t, (value >> 40U) & 0xffULL);
    out[6] = MLDB_CAST(uint8_t, (value >> 48U) & 0xffULL);
    out[7] = MLDB_CAST(uint8_t, (value >> 56U) & 0xffULL);
}

static inline uint64_t mldb_decode_fixed64(const uint8_t in[8]) {
    return MLDB_CAST(uint64_t, in[0]) | (MLDB_CAST(uint64_t, in[1]) << 8U) |
           (MLDB_CAST(uint64_t, in[2]) << 16U) | (MLDB_CAST(uint64_t, in[3]) << 24U) |
           (MLDB_CAST(uint64_t, in[4]) << 32U) | (MLDB_CAST(uint64_t, in[5]) << 40U) |
           (MLDB_CAST(uint64_t, in[6]) << 48U) | (MLDB_CAST(uint64_t, in[7]) << 56U);
}

static inline size_t mldb_varint_length_u64(uint64_t value) {
    size_t length = 1;
    while (value >= 0x80U) {
        value >>= 7U;
        ++length;
    }
    return length;
}

static inline size_t mldb_encode_varint32(uint8_t* out, uint32_t value) {
    size_t pos = 0;
    while (value >= 0x80U) {
        out[pos++] = MLDB_CAST(uint8_t, (value & 0x7fU) | 0x80U);
        value >>= 7U;
    }
    out[pos++] = MLDB_CAST(uint8_t, value);
    return pos;
}

static inline size_t mldb_encode_varint64(uint8_t* out, uint64_t value) {
    size_t pos = 0;
    while (value >= 0x80U) {
        out[pos++] = MLDB_CAST(uint8_t, (value & 0x7fU) | 0x80U);
        value >>= 7U;
    }
    out[pos++] = MLDB_CAST(uint8_t, value);
    return pos;
}

static inline enum mldb_coding_status mldb_consume_varint32(const uint8_t** data, size_t* size,
                                                            uint32_t* out) {
    uint32_t value = 0;
    for (size_t index = 0; index < 5U; ++index) {
        if (index >= *size) {
            return MLDB_CODING_TRUNCATED;
        }
        unsigned int byte = (*data)[index];
        value |= MLDB_CAST(uint32_t, byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            *data += index + 1U;
            *size -= index + 1U;
            *out = value;
            return MLDB_CODING_OK;
        }
    }
    return MLDB_CODING_OVERFLOW;
}

static inline enum mldb_coding_status mldb_consume_varint64(const uint8_t** data, size_t* size,
                                                            uint64_t* out) {
    uint64_t value = 0;
    for (size_t index = 0; index < 10U; ++index) {
        if (index >= *size) {
            return MLDB_CODING_TRUNCATED;
        }
        unsigned int byte = (*data)[index];
        value |= MLDB_CAST(uint64_t, byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            *data += index + 1U;
            *size -= index + 1U;
            *out = value;
            return MLDB_CODING_OK;
        }
    }
    return MLDB_CODING_OVERFLOW;
}

static inline enum mldb_coding_status mldb_consume_length_prefixed(const uint8_t** data,
                                                                   size_t* size,
                                                                   const uint8_t** payload_out,
                                                                   size_t* payload_len_out) {
    const uint8_t* rem_data = *data;
    size_t rem_size = *size;
    uint32_t length = 0;
    enum mldb_coding_status st = mldb_consume_varint32(&rem_data, &rem_size, &length);
    if (st != MLDB_CODING_OK) {
        return st;
    }
#ifdef MLDB_CBMC_INJECT_CODING_BUG
    /* Negative self-test fault: omit remaining-size bounds check. */
#else
    if (rem_size < MLDB_CAST(size_t, length)) {
        return MLDB_CODING_TRUNCATED_PAYLOAD;
    }
#endif
    *payload_out = rem_data;
    *payload_len_out = MLDB_CAST(size_t, length);
    *data = rem_data + length;
    *size = rem_size - MLDB_CAST(size_t, length);
    return MLDB_CODING_OK;
}

static inline uint32_t mldb_consume_varint32_trusted(const uint8_t** cursor) {
    uint32_t value = 0;
    size_t shift = 0;
    while (true) {
        unsigned int byte = **cursor;
        (*cursor)++;
        value |= MLDB_CAST(uint32_t, byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0U) {
            return value;
        }
        shift += 7U;
    }
}

static inline uint64_t mldb_consume_varint64_trusted(const uint8_t** cursor) {
    uint64_t value = 0;
    size_t shift = 0;
    while (true) {
        unsigned int byte = **cursor;
        (*cursor)++;
        value |= MLDB_CAST(uint64_t, byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0U) {
            return value;
        }
        shift += 7U;
    }
}

static inline void mldb_consume_length_prefixed_trusted(const uint8_t** cursor,
                                                        const uint8_t** slice_out,
                                                        uint32_t* len_out) {
    uint32_t len = mldb_consume_varint32_trusted(cursor);
    *slice_out = *cursor;
    *len_out = len;
    *cursor += len;
}

#endif  // MODERN_LEVELDB_BASE_CODING_KERNEL_H_
