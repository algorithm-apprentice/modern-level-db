#ifndef MODERN_LEVELDB_FORMAT_WAL_FORMAT_KERNEL_H_
#define MODERN_LEVELDB_FORMAT_WAL_FORMAT_KERNEL_H_

/*
 * Shared C11 / C++23 WAL fragmentation and physical-header core kernel.
 *
 * Included directly by both `src/format/wal_format.cc` and
 * `formal/cbmc/wal_format_check.c` to eliminate model-to-code drift.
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

#define MLDB_WAL_BLOCK_SIZE 32768U
#define MLDB_WAL_HEADER_SIZE 7U
#define MLDB_MAX_WAL_PAYLOAD (MLDB_WAL_BLOCK_SIZE - MLDB_WAL_HEADER_SIZE)

enum mldb_wal_record_type {
    MLDB_WAL_ZERO = 0,
    MLDB_WAL_FULL = 1,
    MLDB_WAL_FIRST = 2,
    MLDB_WAL_MIDDLE = 3,
    MLDB_WAL_LAST = 4
};

enum mldb_wal_payload_status {
    MLDB_WAL_PAYLOAD_OK = 0,
    MLDB_WAL_PAYLOAD_TRUNCATED_HEADER = 1,
    MLDB_WAL_PAYLOAD_TOO_LARGE = 2,
    MLDB_WAL_PAYLOAD_TRUNCATED_BODY = 3
};

static inline enum mldb_wal_record_type mldb_wal_select_fragment_type(bool begin, bool end) {
    if (begin && end) {
        return MLDB_WAL_FULL;
    }
    if (begin) {
        return MLDB_WAL_FIRST;
    }
    if (end) {
        return MLDB_WAL_LAST;
    }
    return MLDB_WAL_MIDDLE;
}

static inline size_t mldb_wal_take_padding(size_t* block_offset) {
    size_t bytes_left = MLDB_WAL_BLOCK_SIZE - *block_offset;
    if (bytes_left >= MLDB_WAL_HEADER_SIZE) {
        return 0U;
    }
    *block_offset = 0U;
    return bytes_left;
}

static inline size_t mldb_wal_fragment_payload_size(size_t block_offset, size_t remaining) {
    size_t available = MLDB_WAL_BLOCK_SIZE - block_offset - MLDB_WAL_HEADER_SIZE;
    return remaining < available ? remaining : available;
}

static inline size_t mldb_wal_advance_block_offset(size_t block_offset, size_t fragment_size) {
    return (block_offset + MLDB_WAL_HEADER_SIZE + fragment_size) % MLDB_WAL_BLOCK_SIZE;
}

static inline enum mldb_wal_payload_status mldb_wal_read_payload_size(const uint8_t* encoded,
                                                                      size_t encoded_len,
                                                                      size_t* payload_out) {
    if (encoded_len < MLDB_WAL_HEADER_SIZE) {
        return MLDB_WAL_PAYLOAD_TRUNCATED_HEADER;
    }
    size_t payload_size = MLDB_CAST(size_t, encoded[4]) | (MLDB_CAST(size_t, encoded[5]) << 8U);
#ifdef MLDB_CBMC_INJECT_WAL_BUG
    /* Negative self-test fault: skip MLDB_MAX_WAL_PAYLOAD upper bound check. */
#else
    if (payload_size > MLDB_MAX_WAL_PAYLOAD) {
        return MLDB_WAL_PAYLOAD_TOO_LARGE;
    }
#endif
    if (encoded_len < MLDB_WAL_HEADER_SIZE + payload_size) {
        return MLDB_WAL_PAYLOAD_TRUNCATED_BODY;
    }
    *payload_out = payload_size;
    return MLDB_WAL_PAYLOAD_OK;
}

#endif  // MODERN_LEVELDB_FORMAT_WAL_FORMAT_KERNEL_H_
