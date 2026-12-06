#ifndef MODERN_LEVELDB_FORMAT_INTERNAL_KEY_KERNEL_H_
#define MODERN_LEVELDB_FORMAT_INTERNAL_KEY_KERNEL_H_

/*
 * Shared C11 / C++23 InternalKey trailer and WriteBatch validation kernel.
 *
 * Included directly by production C++ (`src/format/internal_key.h`,
 * `src/format/write_batch.cc`) and CBMC harnesses (`formal/cbmc/write_batch_check.c`,
 * `formal/cbmc/table_format_and_internal_key_check.c`).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/coding_kernel.h"

#ifdef __cplusplus
#define MLDB_KERNEL_CONSTEXPR static constexpr inline
#else
#define MLDB_KERNEL_CONSTEXPR static inline
#endif

#define MLDB_MAX_SEQUENCE_NUMBER ((1ULL << 56U) - 1ULL)
#define MLDB_INTERNAL_KEY_TRAILER_SIZE 8U
#define MLDB_WRITE_BATCH_HEADER_SIZE 12U

#define MLDB_VALUE_KIND_DELETION 0U
#define MLDB_VALUE_KIND_VALUE 1U
#define MLDB_VALUE_KIND_RANGE_DELETION 7U

enum mldb_write_batch_validation_status {
    MLDB_WB_OK = 0,
    MLDB_WB_COUNT_EXCEEDS = 1,
    MLDB_WB_UNKNOWN_KIND = 2,
    MLDB_WB_TRUNCATED_VARINT = 3,
    MLDB_WB_OVERFLOW_VARINT = 4,
    MLDB_WB_TRUNCATED_PAYLOAD = 5,
    MLDB_WB_TRAILING_BYTES = 6
};

MLDB_KERNEL_CONSTEXPR bool mldb_is_valid_value_kind(uint8_t kind) {
    return kind == MLDB_VALUE_KIND_DELETION || kind == MLDB_VALUE_KIND_VALUE ||
           kind == MLDB_VALUE_KIND_RANGE_DELETION;
}

MLDB_KERNEL_CONSTEXPR bool mldb_value_kind_has_payload(uint8_t kind) {
    return kind == MLDB_VALUE_KIND_VALUE || kind == MLDB_VALUE_KIND_RANGE_DELETION;
}

MLDB_KERNEL_CONSTEXPR uint64_t mldb_pack_internal_key_trailer(uint64_t sequence, uint8_t kind) {
    return (sequence << 8U) | MLDB_CAST(uint64_t, kind);
}

MLDB_KERNEL_CONSTEXPR uint64_t mldb_decode_internal_key_sequence(uint64_t trailer) {
    return trailer >> 8U;
}

MLDB_KERNEL_CONSTEXPR uint8_t mldb_decode_internal_key_value_kind(uint64_t trailer) {
    return MLDB_CAST(uint8_t, trailer & 0xffULL);
}

static inline enum mldb_write_batch_validation_status mldb_map_coding_status(
    enum mldb_coding_status status) {
    if (status == MLDB_CODING_TRUNCATED) {
        return MLDB_WB_TRUNCATED_VARINT;
    }
    if (status == MLDB_CODING_OVERFLOW) {
        return MLDB_WB_OVERFLOW_VARINT;
    }
    return MLDB_WB_TRUNCATED_PAYLOAD;
}

static inline enum mldb_write_batch_validation_status mldb_validate_write_batch_records(
    const uint8_t* rem, size_t rem_size, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        if (rem_size == 0U) {
            return MLDB_WB_COUNT_EXCEEDS;
        }
        uint8_t kind = rem[0];
        rem += 1;
        rem_size -= 1;
        if (!mldb_is_valid_value_kind(kind)) {
            return MLDB_WB_UNKNOWN_KIND;
        }
        const uint8_t* slice = NULL;
        size_t slice_len = 0;
        enum mldb_coding_status key_st =
            mldb_consume_length_prefixed(&rem, &rem_size, &slice, &slice_len);
        if (key_st != MLDB_CODING_OK) {
            return mldb_map_coding_status(key_st);
        }
        if (mldb_value_kind_has_payload(kind)) {
            enum mldb_coding_status val_st =
                mldb_consume_length_prefixed(&rem, &rem_size, &slice, &slice_len);
            if (val_st != MLDB_CODING_OK) {
                return mldb_map_coding_status(val_st);
            }
        }
    }
#ifdef MLDB_CBMC_INJECT_WRITE_BATCH_BUG
    /* Negative self-test fault: omit trailing-bytes check. */
#else
    if (rem_size != 0U) {
        return MLDB_WB_TRAILING_BYTES;
    }
#endif
    return MLDB_WB_OK;
}

#endif  // MODERN_LEVELDB_FORMAT_INTERNAL_KEY_KERNEL_H_
