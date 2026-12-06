#ifndef MODERN_LEVELDB_TABLE_BLOCK_FORMAT_KERNEL_H_
#define MODERN_LEVELDB_TABLE_BLOCK_FORMAT_KERNEL_H_

/*
 * Shared C11 / C++23 SSTable BlockHandle, Footer, and Block entry-decoder kernel.
 *
 * Included directly by production C++ (`src/table/block_format.cc`,
 * `src/table/block.cc`, `src/table/table.cc`) and CBMC harnesses
 * (`formal/cbmc/block_decoder_check.c`, `table_format_and_internal_key_check.c`,
 * `partitioned_index_filter_check.c`).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/coding_kernel.h"

#define MLDB_BLOCK_TRAILER_SIZE 5ULL
#define MLDB_BLOCK_HANDLE_MAX_SIZE 20U
#define MLDB_FOOTER_HANDLES_SIZE 40U
#define MLDB_FOOTER_SIZE 48U
#define MLDB_TABLE_MAGIC_NUMBER 0xdb4775248b80fb57ULL
#define MLDB_BLOCK_FIXED32_SIZE 4U

struct mldb_block_handle {
    uint64_t offset;
    uint64_t size;
};

struct mldb_footer {
    struct mldb_block_handle metaindex;
    struct mldb_block_handle index;
};

enum mldb_block_handle_status {
    MLDB_HANDLE_OK = 0,
    MLDB_HANDLE_BAD_OFFSET = 1,
    MLDB_HANDLE_BAD_SIZE = 2
};

enum mldb_footer_status {
    MLDB_FOOTER_OK = 0,
    MLDB_FOOTER_BAD_MAGIC = 1,
    MLDB_FOOTER_BAD_OFFSET = 2,
    MLDB_FOOTER_BAD_SIZE = 3,
    MLDB_FOOTER_NONZERO_PADDING = 4
};

enum mldb_restart_status {
    MLDB_RESTART_OK = 0,
    MLDB_RESTART_TOO_SHORT = 1,
    MLDB_RESTART_INVALID_COUNT = 2
};

static inline bool mldb_in_block_region(struct mldb_block_handle h, uint64_t blocks_end) {
#ifdef MLDB_CBMC_INJECT_TABLE_BUG
    /* Negative self-test fault: naive addition overflows uint64_t. */
    return h.offset + h.size + MLDB_BLOCK_TRAILER_SIZE <= blocks_end;
#else
    if (h.offset > blocks_end) {
        return false;
    }
    uint64_t available = blocks_end - h.offset;
    if (available > MLDB_CAST(uint64_t, SIZE_MAX)) {
        available = MLDB_CAST(uint64_t, SIZE_MAX);
    }
    return available >= MLDB_BLOCK_TRAILER_SIZE && h.size <= available - MLDB_BLOCK_TRAILER_SIZE;
#endif
}

static inline enum mldb_block_handle_status mldb_consume_block_handle(
    const uint8_t** data, size_t* size, struct mldb_block_handle* out) {
    const uint8_t* rem = *data;
    size_t rem_size = *size;
    uint64_t offset = 0;
    uint64_t sz = 0;
    if (mldb_consume_varint64(&rem, &rem_size, &offset) != MLDB_CODING_OK) {
        return MLDB_HANDLE_BAD_OFFSET;
    }
    if (mldb_consume_varint64(&rem, &rem_size, &sz) != MLDB_CODING_OK) {
        return MLDB_HANDLE_BAD_SIZE;
    }
    *data = rem;
    *size = rem_size;
    out->offset = offset;
    out->size = sz;
    return MLDB_HANDLE_OK;
}

static inline enum mldb_footer_status mldb_decode_footer(const uint8_t encoded[MLDB_FOOTER_SIZE],
                                                         struct mldb_footer* out) {
    if (mldb_decode_fixed64(encoded + MLDB_FOOTER_HANDLES_SIZE) != MLDB_TABLE_MAGIC_NUMBER) {
        return MLDB_FOOTER_BAD_MAGIC;
    }
    const uint8_t* p = encoded;
    size_t rem = MLDB_FOOTER_HANDLES_SIZE;
    enum mldb_block_handle_status meta_st = mldb_consume_block_handle(&p, &rem, &out->metaindex);
    if (meta_st != MLDB_HANDLE_OK) {
        return meta_st == MLDB_HANDLE_BAD_OFFSET ? MLDB_FOOTER_BAD_OFFSET : MLDB_FOOTER_BAD_SIZE;
    }
    enum mldb_block_handle_status idx_st = mldb_consume_block_handle(&p, &rem, &out->index);
    if (idx_st != MLDB_HANDLE_OK) {
        return idx_st == MLDB_HANDLE_BAD_OFFSET ? MLDB_FOOTER_BAD_OFFSET : MLDB_FOOTER_BAD_SIZE;
    }
    for (size_t i = 0; i < rem; ++i) {
        if (p[i] != 0U) {
            return MLDB_FOOTER_NONZERO_PADDING;
        }
    }
    return MLDB_FOOTER_OK;
}

static inline const uint8_t* mldb_decode_varint32_fallback(const uint8_t* input,
                                                           const uint8_t* limit, uint32_t* value) {
    uint32_t acc = 0;
    for (unsigned int index = 0; index < 5U; ++index) {
        if (input == limit) {
            return NULL;
        }
        unsigned int byte = *input++;
        acc |= MLDB_CAST(uint32_t, byte & 0x7fU) << (index * 7U);
        if ((byte & 0x80U) == 0U) {
            *value = acc;
            return input;
        }
    }
    return NULL;
}

static inline const uint8_t* mldb_decode_varint32_ptr(const uint8_t* input, const uint8_t* limit,
                                                      uint32_t* value) {
    if (input != limit && MLDB_CAST(unsigned int, *input) < 128U) {
        *value = MLDB_CAST(uint32_t, *input);
        return input + 1;
    }
    return mldb_decode_varint32_fallback(input, limit, value);
}

static inline const uint8_t* mldb_decode_block_entry_inline(const uint8_t* input,
                                                            const uint8_t* limit, uint32_t* shared,
                                                            uint32_t* non_shared,
                                                            uint32_t* value_size) {
    if (MLDB_CAST(size_t, limit - input) < 3U) {
        return NULL;
    }
    uint32_t s = input[0];
    uint32_t ns = input[1];
    uint32_t vs = input[2];
    if ((s | ns | vs) < 128U) {
        input += 3;
    } else {
        input = mldb_decode_varint32_ptr(input, limit, &s);
        if (input == NULL) {
            return NULL;
        }
        input = mldb_decode_varint32_ptr(input, limit, &ns);
        if (input == NULL) {
            return NULL;
        }
        input = mldb_decode_varint32_ptr(input, limit, &vs);
        if (input == NULL) {
            return NULL;
        }
    }
    size_t remaining = MLDB_CAST(size_t, limit - input);
#ifdef MLDB_CBMC_INJECT_BLOCK_BUG
    /* Negative self-test fault: 32-bit addition wraps on large ns + vs. */
    if (MLDB_CAST(uint32_t, ns + vs) > remaining) {
        return NULL;
    }
#else
    if (MLDB_CAST(uint64_t, ns) + MLDB_CAST(uint64_t, vs) > MLDB_CAST(uint64_t, remaining)) {
        return NULL;
    }
#endif
    *shared = s;
    *non_shared = ns;
    *value_size = vs;
    return input;
}

static inline enum mldb_restart_status mldb_read_block_restart_count(const uint8_t* data,
                                                                     size_t data_size,
                                                                     size_t* restart_count_out,
                                                                     size_t* entries_end_out) {
    if (data_size < MLDB_BLOCK_FIXED32_SIZE) {
        return MLDB_RESTART_TOO_SHORT;
    }
    size_t restart_count =
        MLDB_CAST(size_t, mldb_decode_fixed32(data + (data_size - MLDB_BLOCK_FIXED32_SIZE)));
    if (restart_count > (data_size - MLDB_BLOCK_FIXED32_SIZE) / MLDB_BLOCK_FIXED32_SIZE) {
        return MLDB_RESTART_INVALID_COUNT;
    }
    *restart_count_out = restart_count;
    *entries_end_out = data_size - (restart_count + 1U) * MLDB_BLOCK_FIXED32_SIZE;
    return MLDB_RESTART_OK;
}

#endif  // MODERN_LEVELDB_TABLE_BLOCK_FORMAT_KERNEL_H_
