/*
 * CBMC bounded symbolic verification harness for WriteBatch framing and
 * validate-once / trusted-decode soundness (`src/format/internal_key_kernel.h`,
 * `src/base/coding_kernel.h`, `src/format/write_batch.cc`).
 *
 * Includes the EXACT production C11/C++23 kernel headers directly from `src/`
 * and proves via SAT/SMT over ALL arbitrary symbolic encoded buffers (up to 20B)
 * and ALL 32-bit header counts:
 * 1. mldb_validate_write_batch_records never reads OOB, never overflows, and
 *    rejects every truncated, malformed, over-counted, or trailing-byte batch.
 * 2. Whenever validation returns MLDB_WB_OK, re-iterating `count` entries using
 *    unchecked mldb_consume_length_prefixed_trusted performs ZERO OOB accesses
 *    and lands strictly at `end`.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef CBMC_INJECT_BUG
#define MLDB_CBMC_INJECT_WRITE_BATCH_BUG 1
#endif

#include "format/internal_key_kernel.h"

extern uint8_t nondet_uint8(void);
extern size_t nondet_size_t(void);

int main(void) {
    uint8_t buf[20];
    for (size_t i = 0; i < 20; ++i) {
        buf[i] = nondet_uint8();
    }
    size_t len = nondet_size_t();
    __CPROVER_assume(len <= 20U);

    if (len < MLDB_WRITE_BATCH_HEADER_SIZE) {
        return 0;
    }

    uint32_t count = mldb_decode_fixed32(buf + 8U);
    const uint8_t* body = buf + MLDB_WRITE_BATCH_HEADER_SIZE;
    size_t body_len = len - MLDB_WRITE_BATCH_HEADER_SIZE;

    if (mldb_validate_write_batch_records(body, body_len, count) == MLDB_WB_OK) {
        /* Every record occupies at least 2 bytes (kind + 1-byte key len), so
         * count <= body_len / 2 <= 4 is guaranteed mathematically. */
        assert(count <= body_len / 2U);

        /* Re-decode using ONLY trusted unchecked production decoders: must never
         * go OOB and must land strictly at buf + len. */
        const uint8_t* cursor = body;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t kind = *cursor++;
            assert(mldb_is_valid_value_kind(kind));
            const uint8_t* key = NULL;
            uint32_t key_len = 0;
            mldb_consume_length_prefixed_trusted(&cursor, &key, &key_len);
            assert(key >= body && key + key_len <= buf + len);
            if (mldb_value_kind_has_payload(kind)) {
                const uint8_t* val = NULL;
                uint32_t val_len = 0;
                mldb_consume_length_prefixed_trusted(&cursor, &val, &val_len);
                assert(val >= body && val + val_len <= buf + len);
            }
        }
        assert(cursor == buf + len);
    }

    return 0;
}
